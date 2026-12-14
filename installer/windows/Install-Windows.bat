@echo off
setlocal
echo ====================================================
echo   React Video Loader - Windows Installer
echo ====================================================
echo.

set "SRC=%~dp0obs-ram-react"
set "DST=%ProgramData%\obs-studio\plugins\obs-ram-react"

if not exist "%SRC%\obs-ram-react.dll" (
    echo ERROR: Could not find obs-ram-react\obs-ram-react.dll next to this script.
    echo Please extract the entire ZIP folder first before running this installer.
    pause
    exit /b 1
)

echo Installing to: %DST%
if not exist "%DST%\data\locale" mkdir "%DST%\data\locale"
if not exist "%DST%\data\tools" mkdir "%DST%\data\tools"

copy /Y "%SRC%\obs-ram-react.dll" "%DST%\obs-ram-react.dll" >nul
if errorlevel 1 (
    echo.
    echo Could not overwrite obs-ram-react.dll. Please close OBS Studio first, or right-click this file and choose "Run as administrator".
    pause
    exit /b 1
)

copy /Y "%SRC%\data\locale\en-US.ini" "%DST%\data\locale\en-US.ini" >nul
if exist "%SRC%\data\tools\yt-dlp.exe" copy /Y "%SRC%\data\tools\yt-dlp.exe" "%DST%\data\tools\yt-dlp.exe" >nul
if exist "%SRC%\data\tools\deno.exe" copy /Y "%SRC%\data\tools\deno.exe" "%DST%\data\tools\deno.exe" >nul

echo.
echo Done! Restart OBS Studio and open Docks -^> React Video Loader.
echo.
pause
