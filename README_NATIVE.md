# DWAB Player

New native playback tool for high-resolution EXR sequences with a GPU-first bias.

## Current Direction

- native Win32 app
- real OpenEXR dependency
- CUDA-preferred processing path
- sequence probe that explicitly identifies `DWAB`

## Build

Configure in a Visual Studio developer environment and point CMake at the local package tree:

```powershell
cmd /c "\"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat\" && \"C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe\" -S E:\ExrPlayer -B E:\ExrPlayer\build-native -G Ninja -DCMAKE_MAKE_PROGRAM=\"C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe\" -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl -DCMAKE_PREFIX_PATH=E:\ExrPlayer\vcpkg_installed\x64-windows"
cmd /c "\"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat\" && \"C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe\" --build E:\ExrPlayer\build-native -j 8"
```

## Important Reality Check

The current codebase is the first native foundation, not a finished custom DWAB decoder yet.

What it already does:

- avoids Python for playback
- uses native OpenEXR
- tries CUDA first for preview processing
- provides a real shell to build the next stages on

What still needs to happen for the full rethink:

- lower-level chunk indexing
- custom DWAB-oriented decode scheduling
- direct GPU decode/reconstruction path
- persistent cache/ring buffer tuned for realtime playback
