@echo off
setlocal

where g++ >nul 2>nul
if %errorlevel%==0 (
    echo Building with g++...
    g++ -std=c++17 -O2 -Wall -Wextra -mwindows -municode virtualmicrophoneserver.cpp -o virtualmicrophoneserver.exe -lws2_32 -lwinmm -lcomctl32 -lgdi32
    if %errorlevel%==0 (
        echo OK: virtualmicrophoneserver.exe built successfully!
    )
    exit /b %errorlevel%
)

where cl >nul 2>nul
if %errorlevel%==0 (
    echo Building with MSVC cl...
    cl /std:c++17 /O2 /EHsc /DUNICODE /D_UNICODE virtualmicrophoneserver.cpp /link /SUBSYSTEM:WINDOWS /OUT:virtualmicrophoneserver.exe ws2_32.lib winmm.lib comctl32.lib gdi32.lib user32.lib
    exit /b %errorlevel%
)

echo No C++ compiler (g++ or MSVC cl) found in PATH.
exit /b 1
