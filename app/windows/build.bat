@echo off
setlocal
set PATH=C:\msys64\ucrt64\bin;%PATH%
windres app.rc -O coff -o app.res
if errorlevel 1 exit /b 1
g++ -std=c++17 -O2 -w -Ithird_party\ViGEmClient\include -Ithird_party\ViGEmClient\src -c third_party\ViGEmClient\src\ViGEmClient.cpp -o vigem_client.o
if errorlevel 1 exit /b 1
g++ -std=c++17 -O2 -Wall -Wextra -I..\common -Ithird_party\ViGEmClient\include -DWIN32_LEAN_AND_MEAN -DNOMINMAX ^
    src\main.cpp src\capture.cpp src\transport_win.cpp src\h264_enc.cpp src\audio_capture.cpp src\setup_win.cpp src\display_win.cpp src\input_win.cpp src\logger.cpp ^
    vigem_client.o app.res -o switch2-display-host.exe ^
    -static -static-libgcc -static-libstdc++ ^
    -Wl,--no-as-needed -lole32 -ld3d11 -ldxgi -lwinusb -lsetupapi -lws2_32 -liphlpapi -lgdi32 -luser32 -lshell32 -lmfplat -lmfuuid -lwinmm -luuid
if errorlevel 1 exit /b 1
echo Built switch2-display-host.exe
