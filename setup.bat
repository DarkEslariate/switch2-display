@echo off
setlocal
title Switch 2 Display Setup
cd /d "%~dp0"

set "EXE=%~dp0Switch2Display.exe"
if not exist "%EXE%" (
    echo Switch2Display.exe was not found next to setup.bat.
    echo Run setup.bat from the extracted Switch2Display release folder.
    echo.
    pause
    exit /b 1
)

net session >nul 2>&1
if errorlevel 1 (
    echo Requesting Administrator permission...
    set "S2D_SELF=%~f0"
    powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath $env:S2D_SELF -Verb RunAs"
    if errorlevel 1 (
        echo Could not start elevated setup. Right-click setup.bat and choose "Run as administrator".
        echo.
        pause
    )
    exit /b
)

"%EXE%" --setup --elevated
set "RC=%ERRORLEVEL%"
echo.
if "%RC%"=="0" (
    echo Setup completed successfully.
) else if "%RC%"=="2" (
    echo Setup completed, but the Switch 2 USB driver needs attention.
    echo Connect the Switch 2, launch switch2-display.nro, then run setup.bat again.
) else (
    echo Setup did not finish successfully ^(exit code %RC%^).
    echo See the messages above, then try again as administrator.
)
echo.
pause
exit /b %RC%
