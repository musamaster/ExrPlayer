# DWAB D3D12 Stream Player

Realtime-oriented native EXR sequence player focused on high-resolution DWAB playback through a D3D12 sidecar streamer. Built-in custom CUDA exr dwab decoder, that speeds up EXR reads 10x.

## Stable Path

- `dwab_d3d12_stream_player.exe`: fullscreen/minimal viewer that presents prebound D3D12 shared textures.
- `dwab_d3d12_streamer.exe`: sidecar process that probes the EXR sequence, prepares DWAB frames, reconstructs with CUDA, compresses to BC6U, and publishes a GPU-resident ring.
- `dwab_d3d12_stream_verify.exe`: headless verifier for stream ordering and cache behavior.
- `dwab_stream_inspect.exe`: shared-memory stream probe for debugging the process boundary.

The current benchmark path is the D3D12 player plus sidecar. Older D3D11 viewer/stress-test code has been removed to keep the repo focused on the stable playback architecture.

## Build

### Standalone BC6U DDS player

On Windows, install Visual Studio 2022 with Desktop development with C++,
CMake 3.25 or later, and vcpkg. Run these commands from the repository root.

```powershell
vcpkg install --triplet x64-windows
cmake -S . -B build_dds -G "Visual Studio 17 2022" -A x64 `
  -DCMAKE_PREFIX_PATH="$PWD/vcpkg_installed/x64-windows" `
  -DEXR_PLAYER_ENABLE_CUDA=OFF
cmake --build build_dds --config Release --target dds_player
```

The player loads BC6U (`DXGI_FORMAT_BC6H_UF16`) DDS sequences into D3D11 textures
and presents with vsync. Use a folder containing a sequence of your own frames.

```powershell
& ".\build_dds\Release\dds_player.exe" --folder "D:\Sequences\DDS" --preload 16 --workers 8 --no-title
```

Press `D` to toggle the debug overlay or pass `--debug-overlay` to open it at
launch. The ACEScg-to-sRGB display transform uses OpenColorIO from Unreal Engine
5.7. If Unreal is installed outside the default location, set
`EXR_PLAYER_UE_ENGINE_ROOT` to its `Engine` directory when configuring CMake.
With OpenColorIO available, press `O` to toggle the transform or start with
`--display-transform ocio13-srgb`.

### D3D12 EXR and DirectStorage tools

The CUDA DWAB decoder builds independently from [`exr_decoder/`](exr_decoder/README.md).
For CUDA builds that use an external OpenEXR installation, see the module's
`EXR_DECODER_OPENEXR_SOURCE_DIR` setting.

For the optional DirectStorage path, obtain
[Microsoft DirectStorage SDK 1.3.0](https://www.nuget.org/packages/Microsoft.Direct3D.DirectStorage/1.3.0)
from NuGet, extract it locally, and set
`-DEXR_PLAYER_DIRECTSTORAGE_NATIVE_DIR="C:/path/to/extracted/package/native"`
when configuring CMake. The standalone D3D11 DDS player builds independently
of this SDK.

From PowerShell:

```powershell
.\build_cuda_player.bat
```

Or directly:

```powershell
& "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" -S E:\ExrPlayer -B E:\ExrPlayer\build_vs17 -G "Visual Studio 17 2022" -A x64 -DCMAKE_PREFIX_PATH=E:\ExrPlayer\vcpkg_installed\x64-windows -DEXR_PLAYER_ENABLE_CUDA=ON
& "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" --build E:\ExrPlayer\build_vs17 --config Release --target dwab_d3d12_stream_player dwab_d3d12_streamer dwab_d3d12_stream_verify dwab_stream_inspect
```

## Run

```powershell
& "E:\ExrPlayer\build_vs17\Release\dwab_d3d12_stream_player.exe" --folder "E:\ExrPlayer\TestFootage\Front" --bc6u-normal --fullscreen
```

## Known-Good Cached Presenter

This is the current reference command for the stable cached presenter/player path in the `codex/ram-vram-cache` side worktree:

```powershell
E:\ExrPlayer\_side_worktrees\ramcache\build_vs17\Release\dwab_d3d12_stream_player.exe --folder E:\ExrPlayer\TestFootage\exr --disk-bc6-cache --active-window 756 --prepare-workers 4 --prepare-slots 128 --chunk-threads 48 --ram-cache-budget-percent 80
```

Notes:

- `--disk-bc6-cache`: stores decoded/compressed BC6U payloads next to the sequence so later runs skip DWAB reconstruction work.
- `--active-window 756`: uses the tested resident VRAM runway for this large sequence instead of the too-small 96-frame ring.
- `--prepare-workers 4 --prepare-slots 128 --chunk-threads 48`: keeps the sidecar decode/cache path aligned with the current benchmark.
- `--ram-cache-budget-percent 80`: allows the RAM-side BC6 cache to hold enough forward frames without exhausting system memory.
- First launch may build missing cache files. The second launch is the real cached playback test.

Useful flags:

- `--fullscreen`: borderless fullscreen playback.
- `--bc6u-normal`: HDR-ready BC6U resident textures.
- `--active-window 0`: default auto cache sizing from frame count, texture size, and GPU memory budget.
- `--vram-budget-percent 90`: default sidecar resident cache budget, based on currently available local GPU memory.
- `--hybrid-cache` / `--no-hybrid-cache`: experimental RAM/VRAM two-tier cache in the `codex/ram-vram-cache` side worktree. VRAM remains the only presentation path; system RAM stores farther-ahead prepared DWAB frames so they can promote into VRAM without rereading EXRs.
- `--ram-cache-window 0`: default auto system-RAM prepare runway. Set an explicit frame count to cache farther ahead than the VRAM active window.
- `--ram-cache-budget-percent 50`: default percent of currently available system RAM available to the pageable prepared-frame tier.
- `--prepare-ahead 0`: default auto prepare runway based on the active window.
- `--warmup-ms -1`: default auto warmup timeout derived from the dynamic warmup frame count.
- `--display-transform ocio13-srgb`: default OCIO-generated ACEScg to sRGB display preview. The EXR/BC6U cache remains raw linear; this is only the final viewer pass.
- `--display-transform linear`: raw linear debug view with no display transform.
- `--present-log path.csv`: optional timing log.
- `--sidecar-trace-log path.csv`: optional decode/upload trace log.
- `--dxgi-stats`: optional DXGI frame-stat probing when available.

Auto sizing uses the benchmark math from the stable sidecar path: it estimates the producer frame time from resident texture size, computes how many frames must be ready before 60 fps playback can outrun decode, and then clamps the resident ring to the sequence length, protocol limit, and the configured local GPU memory budget.

Controls:

- `Esc`: quit.
- `Space`: play/pause.
- `Left` / `Right`: previous/next frame.

## Verify

```powershell
& "E:\ExrPlayer\build_vs17\Release\dwab_d3d12_stream_player.exe" --folder "E:\ExrPlayer\TestFootage\Front" --bc6u-normal --fullscreen --run-frames 2400
```

## Unreal Plugin

The Unreal integration scaffold lives in `unreal_plugins/DwabMedia`. The intended direction is to keep this standalone sidecar/player path as the benchmark and make Unreal consume the same style of streamed GPU textures without adding decode work to Sequencer playback.
