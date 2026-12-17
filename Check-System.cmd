@echo off
setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0HexEn.ps1" --check %*
set "HEXEN_RC=%ERRORLEVEL%"
set "HEXEN_ARGS=%*"
if defined HEXEN_ARGS (
    echo %HEXEN_ARGS% | find /i "--json" >nul
    if not errorlevel 1 exit /b %HEXEN_RC%
    echo %HEXEN_ARGS% | find /i "--forum" >nul
    if not errorlevel 1 exit /b %HEXEN_RC%
    echo %HEXEN_ARGS% | find /i "--community-report" >nul
    if not errorlevel 1 exit /b %HEXEN_RC%
)
echo %CMDCMDLINE% | find /i "/c" >nul
if not errorlevel 1 (
    echo.
    echo Press any key to close...
    pause >nul
)
exit /b %HEXEN_RC%
