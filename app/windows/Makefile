CXX      := g++
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -I../common -DWIN32_LEAN_AND_MEAN -DNOMINMAX
LDFLAGS  := -static -static-libgcc -static-libstdc++
LIBS     := -lole32 -ld3d11 -ldxgi -lwinusb -lsetupapi -lws2_32 -liphlpapi -lgdi32 -luser32 -lshell32 -lmfplat -lmfuuid -lwinmm -luuid

TARGET   := switch2-display-host.exe
SRCS     := src/main.cpp src/capture.cpp src/transport_win.cpp src/h264_enc.cpp src/audio_capture.cpp src/setup_win.cpp src/display_win.cpp
WINDRES  := windres
RC       := app.rc
RES      := app.res

all: $(TARGET)

$(RES): $(RC) app.ico src/resource.h
	$(WINDRES) $(RC) -O coff -o $@

$(TARGET): $(SRCS) $(RES) ../common/protocol.h ../common/lz4_tiny.h src/capture.hpp src/transport_win.hpp src/h264_enc.hpp src/audio_capture.hpp src/setup_win.hpp src/display_win.hpp src/resource.h
	$(CXX) $(CXXFLAGS) $(SRCS) $(RES) -o $@ $(LDFLAGS) $(LIBS)

clean:
	rm -f $(TARGET) $(RES)

.PHONY: all clean
