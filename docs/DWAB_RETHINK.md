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
   Current foundation uses CUDA for DWAB reconstruction and D3D12 compute for BC6U compression.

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

- `native_player/src/cuda_dwab_decoder.*`
  DWAB prepare/reconstruct path with CUDA reconstruction.

- `native_player/src/dwab_d3d12_streamer.cpp`
  Sidecar producer that fills a D3D12 shared texture ring.

- `native_player/src/dwab_d3d12_stream_player.cpp`
  Minimal presentation app that prebinds shared textures and plays from the GPU-resident ring.

- `native_player/src/d3d12_shared_ring.*`
  D3D12 shared texture ring plus BC6U compression/upload path.

## Next Custom-DWAB Steps

1. Keep decode/upload isolated in the sidecar process.
2. Preserve the player hot path as direct texture slot presentation.
3. Move Unreal integration toward importing the same D3D12 shared texture ring.
4. Add better display-level cadence instrumentation without perturbing playback.
