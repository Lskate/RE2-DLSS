@echo off
setlocal
rem Builds REFramework with the RE2 DLSS changes: build\REFramework\bin\REFramework\dinput8.dll.
rem Needs src\REFramework (scripts\get_sources.ps1), Visual Studio 2022 and CMake 3.x. Log: build\build_ref.log.
for %%i in ("%~dp0..") do set "ROOT=%%~fi"
call "%~dp0find_tools.cmd" || exit /b 1
rem DirectXTK's shader step runs "CompileShaders.cmd" from its own folder by bare name
set NoDefaultCurrentDirectoryInExePath=
if not defined BUILD set "BUILD=%ROOT%\build\REFramework"
set "LOG=%ROOT%\build\build_ref.log"
if not exist "%ROOT%\build" mkdir "%ROOT%\build"
if not exist "%BUILD%\CMakeCache.txt" (
  call "%CMAKE%" -S "%ROOT%\src\REFramework" -B "%BUILD%" -G "Visual Studio 17 2022" -A x64 -DCMAKE_BUILD_TYPE=Release -DDEVELOPER_MODE=OFF > "%LOG%" 2>&1
  if errorlevel 1 (
    echo CONFIGURE FAILED >> "%LOG%"
    echo CONFIGURE FAILED, see %LOG%
    exit /b 1
  )
)
call "%CMAKE%" --build "%BUILD%" --config Release --target REFramework --parallel >> "%LOG%" 2>&1
set RESULT=%ERRORLEVEL%
echo EXIT: %RESULT% >> "%LOG%"
if not "%RESULT%"=="0" (
  echo BUILD FAILED, see %LOG%
  exit /b 1
)
echo OK: %BUILD%\bin\REFramework\dinput8.dll
