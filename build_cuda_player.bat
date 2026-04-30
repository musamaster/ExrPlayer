@echo off
setlocal

set "ROOT=%~dp0"
set "ROOT=%ROOT:~0,-1%"
set "BUILD_DIR=%ROOT%\build"
set "VCPKG_PREFIX=%ROOT%\vcpkg_installed\x64-windows"
set "OPENEXR_CORE_INTERNAL=%ROOT%\vcpkg_installed\vcpkg\blds\openexr\src\v3.4.10-b0f6f6113a.clean\src\lib\OpenEXRCore"
set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
if not defined CUDA_PATH set "CUDA_PATH=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v13.0"

call "%VCVARS%" || exit /b 1
if not exist "%BUILD_DIR%" mkdir "%BUILD_DIR%" || exit /b 1

set COMMON_DEFINES=/DNOMINMAX /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DIMATH_DLL /DOPENEXR_DLL /DEXR_PLAYER_HAS_CUDA=1
set COMMON_INCLUDES=/I "%ROOT%\native_player\src" /I "%VCPKG_PREFIX%\include" /I "%VCPKG_PREFIX%\include\OpenEXR" /I "%VCPKG_PREFIX%\include\Imath" /I "%OPENEXR_CORE_INTERNAL%"
set CUDA_DEFINES=-DNOMINMAX -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DIMATH_DLL -DOPENEXR_DLL -DEXR_PLAYER_HAS_CUDA=1
set CUDA_INCLUDES=-I "%ROOT%\native_player\src" -I "%VCPKG_PREFIX%\include" -I "%VCPKG_PREFIX%\include\OpenEXR" -I "%VCPKG_PREFIX%\include\Imath" -I "%OPENEXR_CORE_INTERNAL%"
set COMMON_LIBPATHS=/LIBPATH:"%VCPKG_PREFIX%\lib" /LIBPATH:"%CUDA_PATH%\lib\x64"
set COMMON_LIBS=OpenEXR-3_4.lib OpenEXRCore-3_4.lib OpenEXRUtil-3_4.lib Iex-3_4.lib IlmThread-3_4.lib Imath-3_2.lib deflate.lib openjph.0.27.lib user32.lib gdi32.lib winmm.lib advapi32.lib d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib cudart.lib

cl /nologo /EHsc /std:c++20 /O2 /MD %COMMON_DEFINES% %COMMON_INCLUDES% /c ^
  "%ROOT%\native_player\src\d3d11_renderer.cpp" ^
  "%ROOT%\native_player\src\d3d12_shared_ring.cpp" ^
  "%ROOT%\native_player\src\minimal_player_simple.cpp" ^
  "%ROOT%\native_player\src\streamer_stress.cpp" ^
  "%ROOT%\native_player\src\dwab_stream_inspect.cpp" ^
  "%ROOT%\native_player\src\dwab_d3d12_stream_verify.cpp" ^
  "%ROOT%\native_player\src\dwab_d3d12_stream_player.cpp" ^
  "%ROOT%\native_player\src\dwab_d3d12_streamer.cpp" ^
  "%ROOT%\native_player\src\dwab_native_runtime.cpp" ^
  "%ROOT%\native_player\src\playback_core.cpp" ^
  "%ROOT%\native_player\src\exr_loader.cpp" ^
  "%ROOT%\native_player\src\exr_core_loader.cpp" ^
  "%ROOT%\native_player\src\sequence_probe.cpp" ^
  /Fo"%BUILD_DIR%\\" || exit /b 1

cl /nologo /O2 /MD %COMMON_DEFINES% %COMMON_INCLUDES% /c ^
  "%OPENEXR_CORE_INTERNAL%\internal_huf.c" ^
  "%OPENEXR_CORE_INTERNAL%\memory.c" ^
  /Fo"%BUILD_DIR%\\" || exit /b 1

"%CUDA_PATH%\bin\nvcc.exe" --allow-unsupported-compiler -std=c++17 -O2 ^
  -Xcompiler "/EHsc /MD" %CUDA_DEFINES% %CUDA_INCLUDES% ^
  -c "%ROOT%\native_player\src\cuda_tonemap.cu" ^
  -o "%BUILD_DIR%\cuda_tonemap.obj" || exit /b 1

"%CUDA_PATH%\bin\nvcc.exe" --allow-unsupported-compiler -std=c++17 -O2 ^
  -Xcompiler "/EHsc /MD" %CUDA_DEFINES% %CUDA_INCLUDES% ^
  -c "%ROOT%\native_player\src\cuda_dwab_decoder.cu" ^
  -o "%BUILD_DIR%\cuda_dwab_decoder.obj" || exit /b 1

link /nologo /OUT:"%BUILD_DIR%\minimal_player_simple.exe" /SUBSYSTEM:WINDOWS ^
  "%BUILD_DIR%\d3d11_renderer.obj" ^
  "%BUILD_DIR%\minimal_player_simple.obj" ^
  "%BUILD_DIR%\playback_core.obj" ^
  "%BUILD_DIR%\exr_loader.obj" ^
  "%BUILD_DIR%\exr_core_loader.obj" ^
  "%BUILD_DIR%\sequence_probe.obj" ^
  "%BUILD_DIR%\cuda_tonemap.obj" ^
  "%BUILD_DIR%\cuda_dwab_decoder.obj" ^
  "%BUILD_DIR%\internal_huf.obj" ^
  "%BUILD_DIR%\memory.obj" ^
  %COMMON_LIBPATHS% %COMMON_LIBS% || exit /b 1

link /nologo /OUT:"%BUILD_DIR%\streamer_stress.exe" /SUBSYSTEM:CONSOLE ^
  "%BUILD_DIR%\streamer_stress.obj" ^
  "%BUILD_DIR%\d3d11_renderer.obj" ^
  "%BUILD_DIR%\sequence_probe.obj" ^
  "%BUILD_DIR%\cuda_tonemap.obj" ^
  "%BUILD_DIR%\cuda_dwab_decoder.obj" ^
  "%BUILD_DIR%\internal_huf.obj" ^
  "%BUILD_DIR%\memory.obj" ^
  %COMMON_LIBPATHS% %COMMON_LIBS% || exit /b 1

link /nologo /OUT:"%BUILD_DIR%\dwab_streamer.exe" /SUBSYSTEM:CONSOLE ^
  "%BUILD_DIR%\streamer_stress.obj" ^
  "%BUILD_DIR%\d3d11_renderer.obj" ^
  "%BUILD_DIR%\sequence_probe.obj" ^
  "%BUILD_DIR%\cuda_tonemap.obj" ^
  "%BUILD_DIR%\cuda_dwab_decoder.obj" ^
  "%BUILD_DIR%\internal_huf.obj" ^
  "%BUILD_DIR%\memory.obj" ^
  %COMMON_LIBPATHS% %COMMON_LIBS% || exit /b 1

link /nologo /OUT:"%BUILD_DIR%\dwab_stream_inspect.exe" /SUBSYSTEM:CONSOLE ^
  "%BUILD_DIR%\dwab_stream_inspect.obj" ^
  %COMMON_LIBPATHS% %COMMON_LIBS% || exit /b 1

link /nologo /OUT:"%BUILD_DIR%\dwab_d3d12_stream_verify.exe" /SUBSYSTEM:CONSOLE ^
  "%BUILD_DIR%\dwab_d3d12_stream_verify.obj" ^
  %COMMON_LIBPATHS% %COMMON_LIBS% || exit /b 1

link /nologo /OUT:"%BUILD_DIR%\dwab_d3d12_stream_player.exe" /SUBSYSTEM:CONSOLE ^
  "%BUILD_DIR%\dwab_d3d12_stream_player.obj" ^
  %COMMON_LIBPATHS% %COMMON_LIBS% || exit /b 1

link /nologo /OUT:"%BUILD_DIR%\dwab_d3d12_streamer.exe" /SUBSYSTEM:CONSOLE ^
  "%BUILD_DIR%\dwab_d3d12_streamer.obj" ^
  "%BUILD_DIR%\d3d12_shared_ring.obj" ^
  "%BUILD_DIR%\sequence_probe.obj" ^
  "%BUILD_DIR%\cuda_tonemap.obj" ^
  "%BUILD_DIR%\cuda_dwab_decoder.obj" ^
  "%BUILD_DIR%\internal_huf.obj" ^
  "%BUILD_DIR%\memory.obj" ^
  %COMMON_LIBPATHS% %COMMON_LIBS% || exit /b 1

link /nologo /DLL /OUT:"%BUILD_DIR%\dwab_native_runtime.dll" /IMPLIB:"%BUILD_DIR%\dwab_native_runtime.lib" ^
  "%BUILD_DIR%\dwab_native_runtime.obj" ^
  "%BUILD_DIR%\exr_loader.obj" ^
  "%BUILD_DIR%\exr_core_loader.obj" ^
  "%BUILD_DIR%\cuda_tonemap.obj" ^
  "%BUILD_DIR%\cuda_dwab_decoder.obj" ^
  "%BUILD_DIR%\internal_huf.obj" ^
  "%BUILD_DIR%\memory.obj" ^
  %COMMON_LIBPATHS% %COMMON_LIBS% || exit /b 1

copy /Y "%VCPKG_PREFIX%\bin\*.dll" "%BUILD_DIR%\" >nul
if exist "%CUDA_PATH%\bin\cudart*.dll" copy /Y "%CUDA_PATH%\bin\cudart*.dll" "%BUILD_DIR%\" >nul

echo.
echo Built CUDA player, stress verifier, and Unreal decode runtime:
echo   %BUILD_DIR%\minimal_player_simple.exe
echo   %BUILD_DIR%\streamer_stress.exe
echo   %BUILD_DIR%\dwab_streamer.exe
echo   %BUILD_DIR%\dwab_stream_inspect.exe
echo   %BUILD_DIR%\dwab_d3d12_stream_verify.exe
echo   %BUILD_DIR%\dwab_d3d12_stream_player.exe
echo   %BUILD_DIR%\dwab_d3d12_streamer.exe
echo   %BUILD_DIR%\dwab_native_runtime.dll
