@echo off
cd /d "%~dp0"
if not exist "build\SegaGTOnlineRecomp.exe" (
    echo Building SEGA GT ONLINE RECOMP for Windows...
    call "%~dp0build.bat"
    if errorlevel 1 (
        pause
        exit /b 1
    )
)
start "" /D "%~dp0build" "%~dp0build\SegaGTOnlineRecomp.exe" %*
