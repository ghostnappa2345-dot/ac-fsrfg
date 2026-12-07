@echo off
rem Collects ac-fsrfg's logs and system facts into a zip on the Desktop.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\collect-logs.ps1" %*
exit /b %ERRORLEVEL%
