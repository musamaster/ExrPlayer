# DWAB Unreal Plugin Direction

The standalone player proved the important architecture: playback must be a deterministic texture lookup, never a decode-driven event. The Unreal plugin keeps that rule.

## Integration Shape

The plugin registers a new Media Framework player instead of forking `ImgMedia`, but the target architecture is now Rivermax-style: a dedicated DWAB streamer process owns decode/cache timing, while Unreal receives already-prepared texture frames.

- `UDwabMediaSource` owns sequence path, fps override, cache size, startup cache threshold, loop, and sync mode.
- `FDwabMediaPlayer` implements Unreal media controls/samples/tracks so Sequencer, Media Plate, Media Texture, and nDisplay workflows can drive it normally.
- `FDwabSequenceCache` is the boundary where the current standalone CUDA/DWAB cache will move in.
- `FDwabMediaTextureSample` is intentionally texture-first. It should return an already resident `FRHITexture`; CPU sample memory is only a defensive fallback.

## Streamer Direction

The stable benchmark remains `minimal_player_simple.exe` / `streamer_stress.exe`: playback is a deterministic GPU-resident slot lookup and decode is not allowed to block presentation. `dwab_streamer.exe` is the first process-boundary version of that same pipeline.

- Producer process: `dwab_streamer.exe` scans the EXR folder, prepares DWAB frames through the CUDA path, uploads into a fixed texture ring, and publishes frame-slot state.
- Shared manifest: `dwab_stream_protocol.h` exposes stream metadata, current frame, ready slots, counters, and timing through `Local\DwabStream_<Name>`.
- Receiver probe: `dwab_stream_inspect.exe` validates that a second process can observe stable residency and drop counters without Unreal in the loop.
- Unreal receiver: the plugin should first attach to the shared manifest, then import D3D12 shared textures/fences so `FetchBestVideoSampleForTimeRange` only maps media time to an already-ready texture.

## Timing Rule

Unreal owns presentation time. The player maps requested media time to an exact frame index:

```text
media time / source frame interval -> frame index -> resident RHI texture
```

The cache may decode and upload ahead asynchronously, but `FetchBestVideoSampleForTimeRange` must not block on decode. If the frame is not resident, it returns `NoSample` and the cache is told to prioritize that frame.

## Sync Modes

- `SequencerLocked`: frame selection comes from Sequencer/media time. This is the default for editorial and timeline playback.
- `FrameLocked`: frame selection follows the cluster/render frame counter plus a configured offset. This mirrors nDisplay's frame-locked media style.
- `TimecodeLocked`: frame selection maps engine timecode to source fps.
- `FreeRun`: debug/preview only; not the target for final wall playback.

## Why Not ImgMedia Internals

ImgMedia has useful patterns, but its loader/cache is built around general-purpose image sequence behavior: CPU-ish frame samples, LRU/global cache behavior, cancellation, mips/tiles invalidation, and bandwidth throttling. Those are valuable for generic image sequences, but they conflict with our performance rule.

The plugin should interoperate with the same Unreal systems while keeping our own resident texture-ring cache.

## Next Implementation Steps

1. Add an Unreal stream receiver that reads `dwab_stream_protocol.h` shared memory instead of issuing decode requests from Sequencer.
2. Move the producer from process-local D3D11 textures to D3D12 shared resources plus keyed/shared fences.
3. Import those shared textures on Unreal's render thread and publish `FDwabMediaTextureSample` instances without per-frame CPU upload.
4. Add nDisplay frame-locked mode using the render frame counter and optional latency.
5. Keep the old in-process backend as a fallback/debug path only; the standalone minimal player remains the performance benchmark.

## Current Plugin State

The plugin now has a deterministic Media Framework shell:

- Sequence indexing sorts EXRs by trailing frame number.
- `FDwabMediaPlayer` requests a bounded playback window from Unreal media time and never blocks sample fetch.
- `FDwabSequenceCache` tracks frame state, request epochs, slot ownership, and resident lookup separately.
- `IDwabGpuBackend` is the seam for D3D11, D3D12, and CUDA interop.
- `FDwabRuntimeGpuBackend` dynamically loads `dwab_native_runtime.dll`, decodes with the proven native CUDA-DWAB path on background tasks, uploads linear `PF_FloatRGBA` textures on the render thread, and publishes completed resident textures back to the cache.
- The current backend still copies CUDA output through CPU half buffers before RHI upload. That is intentionally a first bridge; the next performance step is zero-copy CUDA external memory or CUDA-to-RHI buffer upload.

## Build Note

`RunUAT BuildPlugin` currently stops before compiling this plugin because the local UE toolchain is missing a .NET Framework SDK required by `SwarmInterface`:

```text
Could not find NetFxSDK install dir; this will prevent SwarmInterface from installing.
Install a version of .NET Framework SDK at 4.6.0 or higher.
```

Install the Visual Studio `.NET Framework 4.8 SDK` / targeting pack workload component, then rerun `RunUAT BuildPlugin` to get real plugin compiler feedback.
