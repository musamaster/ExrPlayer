# DWAB Player Rethink

This tool is not meant to behave like a generic EXR viewer that happens to open a sequence.
It is being shaped around a different assumption:

- `DWAB` sequences are chunked video-like assets.
- The player should treat OpenEXR as a container plus compressed frame blocks.
- Playback should be driven by a scheduler, cache, and GPU pipeline, not by "open image, decode image, draw image" on the UI thread.

## Target Pipeline

1. `Sequence probe`
   Reads only enough header metadata to classify the sequence:
   compression, dimensions, channels, frame count.

2. `Chunk index`
   Builds a fast per-frame view of where data lives on disk.
   This is where a custom DWAB-aware reader should eventually move below the high-level `InputFile` API.

3. `Decode scheduler`
   Maintains a forward-looking ring of work around the playhead.
   Priority order should be:
   current frame, immediate lookahead, reverse scrub window, background fill.

4. `GPU-preferred processing`
   Current foundation uses CUDA for tonemap/packing when available.
   The intended next step is CUDA-based DWAB block reconstruction instead of CPU-side full-frame decode.

5. `Presentation`
   Display should consume already-prepared frame surfaces.
   It should never stall on container I/O or full-frame decode.

## Why This Matters

The Python prototype proved the core bottleneck:

- storage is fast enough
- naive EXR decode is not

For realtime playback, the expensive work has to be split and staged:

- parse/index once
- keep frame requests predictable
- overlap I/O, decode, and presentation
- push as much per-pixel work as possible onto CUDA

## Current Foundation In Repo

- `native_player/src/sequence_probe.*`
  Fast sequence classification, including `DWAB` detection.

- `native_player/src/exr_loader.*`
  Real OpenEXR native decode path plus CUDA-preferred preview conversion.

- `native_player/src/main.cpp`
  Minimal native app shell with folder open, play/pause, timeline, background loading.

- `native_player/src/cuda_tonemap.*`
  First CUDA hook used by default when available.

## Next Custom-DWAB Steps

1. Replace `InputFile` frame decode with lower-level chunk-driven decode built around `OpenEXRCore`.
2. Decode directly into GPU-friendly intermediate surfaces instead of CPU preview buffers.
3. Keep a persistent on-disk sidecar cache for repeated playback sessions.
4. Add timing instrumentation for:
   file read
   chunk parse
   decode
   CUDA processing
   presentation latency
