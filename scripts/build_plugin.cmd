@echo off
setlocal
rem Builds the DLSS backend: build\plugin\Release\PDPerfPlugin.dll.
rem Needs src\DLSS and src\REFramework (scripts\get_sources.ps1), Visual Studio 2022 and CMake 3.x. Log: build\build_plugin.log.
for %%i in ("%~dp0..") do set "ROOT=%%~fi"
call "%~dp0find_tools.cmd" || exit /b 1
if not defined BUILD set "BUILD=%ROOT%\build\plugin"
set "LOG=%ROOT%\build\build_plugin.log"
if not exist "%ROOT%\build" mkdir "%ROOT%\build"
call "%CMAKE%" -S "%ROOT%\plugin" -B "%BUILD%" -G "Visual Studio 17 2022" -A x64 > "%LOG%" 2>&1
if errorlevel 1 (
  echo CONFIGURE FAILED >> "%LOG%"
  echo CONFIGURE FAILED, see %LOG%
  exit /b 1
)
call "%CMAKE%" --build "%BUILD%" --config Release >> "%LOG%" 2>&1
set RESULT=%ERRORLEVEL%
echo EXIT: %RESULT% >> "%LOG%"
if not "%RESULT%"=="0" (
  echo BUILD FAILED, see %LOG%
  exit /b 1
)
echo OK: %BUILD%\Release\PDPerfPlugin.dll
