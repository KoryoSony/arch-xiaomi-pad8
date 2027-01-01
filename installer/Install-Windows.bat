@echo off
rem Arch Linux for Xiaomi Pad 8 - installer for Windows.
rem Put this file in the same folder as the downloaded .img files and double-click it.
setlocal EnableDelayedExpansion
cd /d "%~dp0"
title Arch Linux for Xiaomi Pad 8 - installer
echo.
echo  Arch Linux for Xiaomi Pad 8 - installer
echo  ========================================
echo.

rem 1. fastboot: Google's official tool, downloaded once into this folder.
set FB=platform-tools\fastboot.exe
if not exist "%FB%" (
    echo Downloading Google's fastboot tool...
    powershell -NoProfile -Command "Invoke-WebRequest -Uri 'https://dl.google.com/android/repository/platform-tools-latest-windows.zip' -OutFile 'platform-tools.zip'; Expand-Archive -Force 'platform-tools.zip' '.'; Remove-Item 'platform-tools.zip'"
    if not exist "%FB%" goto :nodl
)

rem 2. The files.
if not exist boot.img goto :missing
if not exist init_boot.img goto :missing
if not exist userdata.part1.img goto :missing
if not exist SHA256SUMS goto :missing
set COUNT=0
for %%f in (userdata.part*.img) do set /a COUNT+=1
for /L %%n in (1,1,!COUNT!) do (
    if not exist userdata.part%%n.img goto :missing
)
powershell -NoProfile -Command "$ErrorActionPreference='Stop'; $expected=@('boot.img','init_boot.img'); for ($i=1; $i -le [int]$env:COUNT; $i++) { $expected += ('userdata.part'+$i+'.img') }; $seen=@{}; Get-Content SHA256SUMS | ForEach-Object { if ($_ -match '^([0-9a-fA-F]{64})\s+\*?(.+)$') { $name=$Matches[2]; if (-not (Test-Path -LiteralPath $name) -or (Get-FileHash -Algorithm SHA256 -LiteralPath $name).Hash -ne $Matches[1]) { throw ('Checksum failed: '+$name) }; $seen[$name]=$true } else { throw ('Invalid checksum line: '+$_) } }; foreach ($name in $expected) { if (-not $seen.ContainsKey($name)) { throw ('Missing checksum: '+$name) } }"
if errorlevel 1 goto :checksumfail

rem 3. The tablet.
echo Now put the tablet in FASTBOOT mode:
echo   1. Turn the tablet OFF.
echo   2. Hold POWER + VOLUME DOWN together until you see the bunny (FASTBOOT).
echo   3. Connect it to this computer with a USB-C cable.
echo.
echo Waiting for the tablet... (if nothing happens, install the Xiaomi USB driver,
echo for example by installing Mi Unlock or Mi Flash, then run this again)
:wait
"%FB%" devices 2>nul | findstr /c:"fastboot" >nul || (timeout /t 1 >nul & goto :wait)

rem Into a file first: FOR /F loses the quotes of a quoted program name in a pipe,
rem and the tablet then looked like another device.
set PRODUCT=
set UNLOCKED=
set "ANSWER=%TEMP%\yupei-getvar.txt"
"%FB%" getvar product > "%ANSWER%" 2>&1
"%FB%" getvar unlocked >> "%ANSWER%" 2>&1
for /f "usebackq tokens=1,2" %%a in ("%ANSWER%") do (
    if /i "%%a"=="product:" set "PRODUCT=%%b"
    if /i "%%a"=="unlocked:" set "UNLOCKED=%%b"
)
if "!PRODUCT!"=="" (
    echo.
    echo Problem: the tablet did not answer. Nothing was changed. Fastboot said:
    type "%ANSWER%"
    echo Try another USB port or cable, then run this again.
    goto :end
)
if not "!PRODUCT!"=="yupei" (
    echo.
    echo Problem: this is not a Xiaomi Pad 8 ^(it says "!PRODUCT!"^). Nothing was changed.
    goto :end
)
if not "!UNLOCKED!"=="yes" (
    echo.
    echo Problem: the bootloader is locked. Unlock it first with Mi Unlock. Nothing was changed.
    goto :end
)

echo.
echo Found your Xiaomi Pad 8.
echo This will ERASE EVERYTHING on the tablet (Android, apps, photos) and install Arch Linux.
set /p OK=Type YES and press Enter to continue: 
if not "!OK!"=="YES" (
    echo You did not type YES. Nothing was changed.
    goto :end
)

echo.
echo Installing... (do not unplug the tablet, this takes a few minutes)
"%FB%" flash boot boot.img || goto :flashfail
"%FB%" flash init_boot init_boot.img || goto :flashfail
for /L %%n in (1,1,!COUNT!) do (
    echo Installing the system, part %%n of !COUNT!...
    "%FB%" flash userdata userdata.part%%n.img || goto :flashfail
)
"%FB%" reboot
echo.
echo Done! The tablet is starting Arch Linux.
echo The first start takes about a minute. Then it asks for your language,
echo Wi-Fi and a name and password for you. Have fun!
goto :end

:nodl
echo Problem: could not download fastboot. Is the internet connected?
goto :end
:missing
echo Problem: missing files or a gap in the numbered userdata parts. Put ALL files in this folder:
echo   boot.img, init_boot.img, userdata.part1.img, userdata.part2.img, ..., SHA256SUMS
goto :end
:checksumfail
echo Problem: an image checksum failed or SHA256SUMS is incomplete. Download the release again.
goto :end
:flashfail
echo.
echo Problem: flashing failed. Keep the tablet in fastboot, unplug and replug the
echo cable, and run this again.
:end
echo.
pause
