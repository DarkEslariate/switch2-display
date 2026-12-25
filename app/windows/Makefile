CXX      := g++
VIGEM_DIR := third_party/ViGEmClient
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -I../common -I$(VIGEM_DIR)/include -DWIN32_LEAN_AND_MEAN -DNOMINMAX
LDFLAGS  := -static -static-libgcc -static-libstdc++
LIBS     := -lole32 -ld3d11 -ldxgi -lwinusb -lsetupapi -lws2_32 -liphlpapi -lgdi32 -luser32 -lshell32 -lmfplat -lmfuuid -lwinmm -luuid

TARGET   := switch2-display-host.exe
SRCS     := src/main.cpp src/capture.cpp src/transport_win.cpp src/h264_enc.cpp src/audio_capture.cpp src/setup_win.cpp src/display_win.cpp src/input_win.cpp
VIGEM_SRC := $(VIGEM_DIR)/src/ViGEmClient.cpp
VIGEM_OBJ := vigem_client.o
WINDRES  := windres
RC       := app.rc
RES      := app.res

all: $(TARGET)

$(RES): $(RC) app.ico src/resource.h
	$(WINDRES) $(RC) -O coff -o $@

$(VIGEM_OBJ): $(VIGEM_SRC)
	$(CXX) -std=c++17 -O2 -w -I$(VIGEM_DIR)/include -I$(VIGEM_DIR)/src -c $< -o $@

$(TARGET): $(SRCS) $(RES) $(VIGEM_OBJ) ../common/protocol.h ../common/lz4_tiny.h src/capture.hpp src/transport_win.hpp src/h264_enc.hpp src/audio_capture.hpp src/setup_win.hpp src/display_win.hpp src/input_win.hpp src/resource.h
	$(CXX) $(CXXFLAGS) $(SRCS) $(VIGEM_OBJ) $(RES) -o $@ $(LDFLAGS) $(LIBS)

clean:
	rm -f $(TARGET) $(RES) $(VIGEM_OBJ)

.PHONY: all clean
