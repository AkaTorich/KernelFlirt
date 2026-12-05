@echo off
rem Builds retdec-decompiler.exe for KernelFlirt with Visual Studio 2026 (x64, Release,
rem static CRT, no OpenSSL) and copies it to ..\retdec-bin\bin.
rem Usage: build-windows.cmd [jobs]   (default: 4 parallel jobs)
setlocal
cd /d "%~dp0"

set JOBS=%1
if "%JOBS%"=="" set JOBS=4

set "VSDIR=C:\Program Files\Microsoft Visual Studio\18\Insiders"
set "CMAKE=%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
rem Dependencies (LLVM, YARA, ...) still declare cmake_minimum_required < 3.5.
set CMAKE_POLICY_VERSION_MINIMUM=3.5
rem MSBuild inside external projects: limit parallel compilers too.
set CL=/MP%JOBS%

if not exist build mkdir build
cd build

"%CMAKE%" .. -G "Visual Studio 18 2026" -A x64 ^
  -DCMAKE_GENERATOR_INSTANCE="%VSDIR:\=/%" ^
  -DCMAKE_INSTALL_PREFIX="%~dp0install" ^
  -DRETDEC_ENABLE_RETDEC_DECOMPILER=ON ^
  -DRETDEC_MSVC_STATIC_RUNTIME=ON ^
  -DRETDEC_COMPILE_YARA=OFF ^
  -DRETDEC_TESTS=OFF ^
  -DRETDEC_DOC=OFF
if errorlevel 1 exit /b 1

"%CMAKE%" --build . --config Release --target retdec-decompiler -- /m:%JOBS% /v:minimal
if errorlevel 1 exit /b 1

for /r src\retdec-decompiler %%f in (retdec-decompiler.exe) do (
  if exist "%%f" copy /y "%%f" "%~dp0..\retdec-bin\bin\retdec-decompiler.exe" >nul && echo Copied %%f
)
endlocal
