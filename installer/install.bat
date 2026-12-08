@echo off
rem RE2 DLSS: installs or updates the mod (runs install.ps1 from this folder)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
