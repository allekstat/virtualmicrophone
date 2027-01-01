# Virtual Microphone — Windows Receiver (C++ GUI + VB-Cable)

Minimal native Win32 desktop app (no external dependencies) that receives raw PCM audio from the Android app and routes it to **VB-Cable** (`CABLE Input`), making your phone work as a microphone on Windows.

## Requirements
- Install **VB-Cable**: https://vb-audio.com/Cable/

## Build
Run `build.bat` (supports MinGW `g++` and MSVC `cl`):
```bat
g++ -std=c++17 -O2 -Wall -Wextra -mwindows -municode virtualmicrophoneserver.cpp -o virtualmicrophoneserver.exe -lws2_32 -lwinmm -lcomctl32 -lgdi32
```

## Usage
1. Launch `virtualmicrophoneserver.exe`. It automatically selects **CABLE Input** and starts listening on port `50005`.
2. In Discord, OBS, Zoom, or Windows Sound Settings, select **`CABLE Output (VB-Audio Virtual Cable)`** as your microphone.
3. In the Android app:
   - **Wi-Fi**: enter the local IP shown in the Windows window (port `50005`) and tap the microphone button.
   - **USB (ADB)**: run on your PC:
     ```bat
     adb reverse tcp:50005 tcp:50005
     ```
     Then enter `127.0.0.1` in the Android app and tap the microphone button.
