@echo off
rem Sets up the tools for build_ref.cmd and build_plugin.cmd: the Visual Studio 2022 x64 environment (vcvars64),
rem CMAKE (CMake 3.x: CMake 4 breaks DirectXTK's shader step) and git on PATH (CMake downloads REFramework's dependencies).
rem Override with the variables VCVARS and CMAKE. Expects ROOT (the repository folder) to be set.
if not defined VCVARS (
  for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -version [17.0^,18.0^) -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
)
if not exist "%VCVARS%" (
  echo Visual Studio 2022 with the C++ tools was not found. Install "Build Tools for Visual Studio 2022" with
  echo "Desktop development with C++", or set VCVARS to the path of vcvars64.bat.
  exit /b 1
)
call "%VCVARS%" >nul
if not defined CMAKE (
  for /d %%d in ("%ROOT%\tools\cmake3_x\cmake-3*") do set "CMAKE=%%d\bin\cmake.exe"
)
if not defined CMAKE set "CMAKE=cmake"
call "%CMAKE%" --version >nul 2>&1 || (
  echo CMake was not found. Install CMake 3.31 ^(not 4.x^) or set CMAKE to the path of cmake.exe.
  exit /b 1
)
if exist "%ROOT%\tools\mingit\cmd\git.exe" set "PATH=%ROOT%\tools\mingit\cmd;%PATH%"
exit /b 0
