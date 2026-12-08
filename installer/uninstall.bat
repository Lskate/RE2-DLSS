@echo off
rem RE2 DLSS: removes the mod and puts back the files it replaced (runs install.ps1 from this folder)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" -Uninstall %*
