@echo off
setlocal

set "ROOT=%~dp0"
set "ROOT=%ROOT:~0,-1%"
set "BUILD_DIR=%ROOT%\build_vs17"
set "VCPKG_PREFIX=%ROOT%\vcpkg_installed\x64-windows"
set "CMAKE_EXE=C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"

"%CMAKE_EXE%" -S "%ROOT%" -B "%BUILD_DIR%" -G "Visual Studio 17 2022" -A x64 -DCMAKE_PREFIX_PATH="%VCPKG_PREFIX%" -DEXR_PLAYER_ENABLE_CUDA=ON || exit /b 1
"%CMAKE_EXE%" --build "%BUILD_DIR%" --config Release --target dwab_d3d12_stream_player dwab_d3d12_streamer dwab_d3d12_stream_verify dwab_stream_inspect || exit /b 1

echo.
echo Built stable D3D12 sidecar player:
echo   %BUILD_DIR%\Release\dwab_d3d12_stream_player.exe
echo   %BUILD_DIR%\Release\dwab_d3d12_streamer.exe
echo   %BUILD_DIR%\Release\dwab_d3d12_stream_verify.exe
echo   %BUILD_DIR%\Release\dwab_stream_inspect.exe
