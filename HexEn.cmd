@echo off
setlocal EnableExtensions DisableDelayedExpansion
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0HexEn.ps1" %*
set "HEXEN_RC=%ERRORLEVEL%"
setlocal EnableDelayedExpansion
set "HEXEN_CMD=!CMDCMDLINE:"=!"
if not "%HEXEN_RC%"=="0" (
    if /I not "!HEXEN_CMD:/c=!"=="!HEXEN_CMD!" (
        echo.
        echo [HexEn] Exited with code %HEXEN_RC%. Press any key to close...
        pause >nul
    )
)
exit /b %HEXEN_RC%
