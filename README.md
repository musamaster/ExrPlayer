# DWAB Player

Realtime-oriented native EXR sequence player focused on high-resolution DWAB playback.

## What Stays In This Repo

- `minimal_player_simple.exe`: current viewer/playback app.
- `streamer_stress.exe`: headless render/playback verifier for timing and dropped-frame testing.
- `dwab_streamer.exe`: long-running benchmark streamer process for the Unreal/Rivermax-style architecture.
- `dwab_stream_inspect.exe`: receiver-side shared stream probe for debugging the process boundary.
- CUDA DWAB preparation/reconstruction path.
- D3D11 texture-ring renderer.
- OpenEXR sequence probing and fallback frame types.

## Build

Use the checked-in helper from a normal PowerShell prompt:

```powershell
.\build_cuda_player.bat
```

Or configure manually:

```powershell
cmd /c 'call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" -S E:\ExrPlayer -B E:\ExrPlayer\build -G Ninja -DCMAKE_MAKE_PROGRAM="C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe" -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=E:\ExrPlayer\vcpkg_installed\x64-windows -DEXR_PLAYER_ENABLE_CUDA=ON'
cmd /c 'call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" --build E:\ExrPlayer\build -j 8'
```

## Run

```powershell
.\build\minimal_player_simple.exe E:\ExrPlayer\TestFootage\Front
```

Keyboard controls:

- `Space`: play/stop.
- `Left` / `Right`: previous/next frame.
- `1`, `2`, `3`: 24, 30, 60 fps.
- `C`: cycle temporary display transform: Linear, ACES 1.3 sRGB preview, ACES 2.0 temp sRGB preview.
- `Esc`: quit.

## Verify Playback

```powershell
.\build\streamer_stress.exe E:\ExrPlayer\TestFootage\Front 10 0
.\build\streamer_stress.exe E:\ExrPlayer\TestFootage\Front 10 1
```

The third argument is the display transform mode: `0` linear, `1` ACES 1.3 sRGB preview, `2` ACES 2.0 temp preview.

## Streamer Mode

The streamer mode keeps the latest stable minimal-player playback pipeline as the benchmark, but exposes a separate process boundary for the Unreal plugin work:

```powershell
.\build\dwab_streamer.exe E:\ExrPlayer\TestFootage\Front --serve
.\build\dwab_stream_inspect.exe Front 5
```

The current stream protocol publishes sequence metadata, live frame-slot residency, decode/upload counters, and drop counts through a named shared-memory block such as `Local\DwabStream_Front`. The next Unreal step is importing the actual GPU textures through D3D12 shared resources/fences; the D3D11 streamer remains the speed baseline while that transport layer is built.

## Notes

The display transforms are temporary shader previews, not a full OCIO implementation yet. The intended production path is a GPU LUT/shaper post-process so color management remains a viewport pass and does not touch per-frame decode/cache performance.

## Unreal Plugin

The Unreal integration scaffold lives in `unreal_plugins/DwabMedia`. It is intentionally a separate Media Framework player, not an `ImgMedia` fork, so the plugin can preserve the standalone player's deterministic VRAM cache model.

See `docs/DWAB_UNREAL_PLUGIN.md` for the integration plan.
