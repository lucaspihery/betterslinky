@echo off
rem Builds the 64-bit DLL into build\libslinky.dll. Needs the MSVC C++ tools, a JDK and Python.
setlocal
cd /d "%~dp0"
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo The MSVC build tools were not found. & goto :fail)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || goto :fail
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded "-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /EHsc /utf-8 /FIstdlib.h /D__builtin_bswap64=_byteswap_uint64" || goto :fail
cmake --build build --parallel --target slinky betterslinky_inject || goto :fail
echo.
echo OK: %~dp0build\libslinky.dll
echo OK: %~dp0build\betterslinky-inject.exe
if not "%~1"=="--no-pause" pause
exit /b 0
:fail
echo.
echo FAILED. If the error is LNK1104, close Minecraft: it is using the DLL.
if not "%~1"=="--no-pause" pause
exit /b 1
