@echo off
setlocal EnableExtensions DisableDelayedExpansion
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0HexEn.ps1" --onboard %*
set "HEXEN_RC=%ERRORLEVEL%"
if /I "%~1"=="--tray-import" if "%HEXEN_RC%"=="3" exit /b 3
if /I "%~1"=="--tray-import" if "%HEXEN_RC%"=="4" exit /b 4
setlocal EnableDelayedExpansion
set "HEXEN_CMD=!CMDCMDLINE:"=!"
if not "%HEXEN_RC%"=="0" (
    if /I not "!HEXEN_CMD:/c=!"=="!HEXEN_CMD!" (
        echo.
        echo [HexEn] Onboarding exited with code %HEXEN_RC%. Press any key to close...
        pause >nul
    )
)
exit /b %HEXEN_RC%
