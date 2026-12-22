@echo off
setlocal EnableExtensions DisableDelayedExpansion
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0HexEn.ps1" --check %*
set "HEXEN_RC=%ERRORLEVEL%"
:check_args
if "%~1"=="" goto check_pause
if /I "%~1"=="--json" exit /b %HEXEN_RC%
if /I "%~1"=="--forum" exit /b %HEXEN_RC%
if /I "%~1"=="--community-report" exit /b %HEXEN_RC%
shift
goto check_args
:check_pause
setlocal EnableDelayedExpansion
set "HEXEN_CMD=!CMDCMDLINE:"=!"
if /I not "!HEXEN_CMD:/c=!"=="!HEXEN_CMD!" (
    echo.
    echo Press any key to close...
    pause >nul
)
exit /b %HEXEN_RC%
