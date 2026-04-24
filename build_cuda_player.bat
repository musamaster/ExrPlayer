@echo off
setlocal

set "ROOT=%~dp0"
set "ROOT=%ROOT:~0,-1%"
set "BUILD_DIR=%ROOT%\build-cuda"
set "VCPKG_PREFIX=%ROOT%\vcpkg_installed\x64-windows"
set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
set "CMAKE_EXE=C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set "NINJA_EXE=C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"

call "%VCVARS%" || exit /b 1

"%CMAKE_EXE%" ^
  -S "%ROOT%" ^
  -B "%BUILD_DIR%" ^
  -G Ninja ^
  -DCMAKE_MAKE_PROGRAM="%NINJA_EXE%" ^
  -DCMAKE_C_COMPILER=cl ^
  -DCMAKE_CXX_COMPILER=cl ^
  -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_PREFIX_PATH="%VCPKG_PREFIX%" ^
  -DEXR_PLAYER_ENABLE_CUDA=ON || exit /b 1

"%CMAKE_EXE%" --build "%BUILD_DIR%" -j 8 || exit /b 1

echo.
echo Built CUDA player:
echo   %BUILD_DIR%\dwab_player.exe
