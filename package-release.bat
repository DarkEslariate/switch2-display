@echo off
setlocal
set "ROOT=%~dp0"
set "OUT=%ROOT%Switch2Display-Release"
set "ZIP=%ROOT%Switch2Display-Release.zip"

call "%ROOT%build-all.bat"
if errorlevel 1 (
    echo Build failed.
    exit /b 1
)

echo [1/3] Preparing release folder...
if exist "%OUT%" rmdir /s /q "%OUT%"
mkdir "%OUT%"
if errorlevel 1 exit /b 1

echo [2/3] Copying release files...
copy /y "%ROOT%app\switch2\switch2-display.nro" "%OUT%\switch2-display.nro" >nul
if errorlevel 1 exit /b 1
copy /y "%ROOT%app\windows\switch2-display-host.exe" "%OUT%\Switch2Display.exe" >nul
if errorlevel 1 exit /b 1
copy /y "%ROOT%setup.bat" "%OUT%\setup.bat" >nul
if errorlevel 1 exit /b 1
copy /y "%ROOT%setup.ps1" "%OUT%\setup.ps1" >nul
if errorlevel 1 exit /b 1
copy /y "%ROOT%release-README.md" "%OUT%\README.md" >nul
if errorlevel 1 exit /b 1
copy /y "%ROOT%LICENSE" "%OUT%\LICENSE" >nul
if errorlevel 1 exit /b 1
if not exist "%ROOT%drivers" (
    echo drivers folder not found.
    exit /b 1
)
xcopy /e /i /y "%ROOT%drivers" "%OUT%\drivers" >nul
if errorlevel 1 exit /b 1

echo [3/3] Creating Switch2Display-Release.zip...
set "S2D_OUT=%OUT%"
set "S2D_ZIP=%ZIP%"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference='Stop'; if (Test-Path -LiteralPath $env:S2D_ZIP) { Remove-Item -LiteralPath $env:S2D_ZIP -Force }; Compress-Archive -Path (Join-Path $env:S2D_OUT '*') -DestinationPath $env:S2D_ZIP -Force"
if errorlevel 1 (
    echo Failed to create ZIP archive.
    exit /b 1
)

echo.
echo Done.
echo Release folder: "%OUT%"
echo Release archive: "%ZIP%"
echo.
dir /b "%OUT%"
endlocal
