@echo off
setlocal EnableExtensions

echo Mikanitt VI Custom Stations - Installer
echo.

set "SRC=%~dp0Mikanitt-VI-Custom-Stations.asi"
if not exist "%SRC%" (
    echo [ERROR] Mikanitt-VI-Custom-Stations.asi was not found next to this installer.
    if "%~1"=="" pause
    exit /b 1
)

set "DEFAULT_DEST=D:\Juegos\GTA\VI\tequila-win64\native"
set "DEST=%~1"
if "%DEST%"=="" (
    if exist "%DEFAULT_DEST%\vise_core.dll" (
        echo Default VISE folder detected:
        echo   %DEFAULT_DEST%
        echo.
        set /p "USER_DEST=Press Enter to use it, or paste another VISE native path: "
        if defined USER_DEST (
            set "DEST=%USER_DEST%"
        ) else (
            set "DEST=%DEFAULT_DEST%"
        )
    ) else (
        set /p "DEST=Enter your VISE native folder path (containing vise_core.dll): "
    )
)

set "DEST=%DEST:"=%"
if "%DEST:~-1%"=="\" set "DEST=%DEST:~0,-1%"

if not exist "%DEST%\vise_core.dll" (
    echo.
    echo [ERROR] vise_core.dll was not found in "%DEST%".
    echo         Make sure you selected the VISE native directory.
    if "%~1"=="" pause
    exit /b 1
)

echo.
echo [1/2] Installing plugin...
if not exist "%DEST%\plugins" mkdir "%DEST%\plugins"
copy /Y "%SRC%" "%DEST%\plugins\Mikanitt-VI-Custom-Stations.asi" >nul
if errorlevel 1 (
    echo [ERROR] Failed to copy .asi plugin. Close the game if it is running and retry.
    if "%~1"=="" pause
    exit /b 1
)
echo       %DEST%\plugins\Mikanitt-VI-Custom-Stations.asi

echo [2/2] Setting up default station (Kanitt VI Radio)...
set "RADIO_DIR=%DEST%\VICustomStations\stations\Kanitt-VI-Radio"
if not exist "%RADIO_DIR%\songs" mkdir "%RADIO_DIR%\songs"
if not exist "%RADIO_DIR%\bumpers" mkdir "%RADIO_DIR%\bumpers"
if not exist "%RADIO_DIR%\ads" mkdir "%RADIO_DIR%\ads"
if not exist "%DEST%\VICustomStations\ads" mkdir "%DEST%\VICustomStations\ads"
if not exist "%DEST%\VICustomStations\merges" mkdir "%DEST%\VICustomStations\merges"

if not exist "%RADIO_DIR%\metadata.json" (
    if exist "%~dp0default\VICustomStations\stations\Kanitt-VI-Radio\metadata.json" (
        copy /Y "%~dp0default\VICustomStations\stations\Kanitt-VI-Radio\metadata.json" "%RADIO_DIR%\metadata.json" >nul
    )
) else (
    echo       Kept existing metadata.json
)

if not exist "%RADIO_DIR%\logo.png" (
    if exist "%~dp0default\VICustomStations\stations\Kanitt-VI-Radio\logo.png" (
        copy /Y "%~dp0default\VICustomStations\stations\Kanitt-VI-Radio\logo.png" "%RADIO_DIR%\logo.png" >nul
    )
)

echo       %RADIO_DIR%
echo.
echo Done.
echo   1. Add .mp3/.wav/.flac/.ogg/.m4a files to: %RADIO_DIR%\songs
echo   2. Launch tequila-native.exe and open the radio wheel in a vehicle.
echo.
if "%~1"=="" pause
