@echo off
rem Installs ac-fsrfg (AMD FSR frame generation for Assetto Corsa) into the game folder.
rem Runs scripts\install.ps1 of the folder this file is in. Arguments are passed on,
rem for example: install.bat -GameDir "D:\Games\assettocorsa"
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\install.ps1" %*
exit /b %ERRORLEVEL%
