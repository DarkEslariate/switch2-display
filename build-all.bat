@echo off
setlocal
set "ROOT=%~dp0"
set "MINGW_BASH=C:\devkitPro\msys2\usr\bin\bash.exe"

echo [1/2] Building Windows host...
pushd "%ROOT%app\windows"
call build.bat
if errorlevel 1 (
    popd
    echo Windows build failed.
    exit /b 1
)
popd

echo [2/2] Building Switch 2 NRO...
if not exist "%MINGW_BASH%" (
    echo devkitPro bash not found at "%MINGW_BASH%".
    exit /b 1
)
set "SW2WIN=%ROOT%app\switch2"
set "SW2DIR=%SW2WIN:\=/%"
"%MINGW_BASH%" -lc "cd '%SW2DIR%' && make"
if errorlevel 1 (
    echo Switch 2 build failed.
    exit /b 1
)

echo.
echo Build complete:
echo   %ROOT%app\windows\switch2-display-host.exe
echo   %ROOT%app\switch2\switch2-display.nro
endlocal
