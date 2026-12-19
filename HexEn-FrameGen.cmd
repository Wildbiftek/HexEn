@echo off
setlocal
if not exist "%~dp0bin\universal_hexagon_overlay.exe" goto source
"%~dp0bin\universal_hexagon_overlay.exe" --frame-gen-only %*
exit /b %ERRORLEVEL%
:source
call "%~dp0HexEn.cmd" --frame-gen-only %*
exit /b %ERRORLEVEL%
