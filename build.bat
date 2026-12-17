@echo off
rem Convenience wrapper: this fork is built with MinGW-w64 (see README.md).
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build_mingw.ps1" %*
if errorlevel 1 exit /b 1
endlocal
