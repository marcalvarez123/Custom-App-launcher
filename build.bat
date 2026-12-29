@echo off
set SDL=SDL3-3.4.22\x86_64-w64-mingw32

rem The search stays running in the background, so close it before rebuilding.
taskkill /IM main.exe /F >nul 2>&1
timeout /t 1 /nobreak >nul

gcc main.c -o main.exe -O2 -Wall -Wextra -mwindows -I%SDL%\include -L%SDL%\lib -lSDL3 -lshell32 -lgdi32 -luser32 -lole32 -ladvapi32
if errorlevel 1 exit /b 1

copy /Y %SDL%\bin\SDL3.dll . >nul
start "" main.exe