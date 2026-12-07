@echo off
rem Removes ac-fsrfg from the game folder it was installed into (asks for the folder
rem unless -GameDir is given). The copy in <game>\ac-fsrfg\uninstall.bat does the same.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\uninstall.ps1" %*
exit /b %ERRORLEVEL%
