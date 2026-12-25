CXX      := g++
PKG_CONFIG ?= pkg-config
PKG_DEPS := libusb-1.0 libavcodec libavutil libdrm libpipewire-0.3 libpulse libpulse-simple dbus-1 libevdev

CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -I../common $(shell $(PKG_CONFIG) --cflags $(PKG_DEPS))
LDFLAGS  := $(shell $(PKG_CONFIG) --libs $(PKG_DEPS)) -pthread
LIBS     := $(LDFLAGS)

TARGET   := switch2-display
SRCS     := src/main.cpp src/capture.cpp src/transport.cpp src/h264_enc.cpp \
            src/audio_capture.cpp src/display.cpp src/input.cpp src/logger.cpp
OBJS     := $(SRCS:.cpp=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) $(OBJS) -o $@ $(LDFLAGS)

src/%.o: src/%.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

src/main.o: src/main.cpp ../common/protocol.h ../common/lz4_tiny.h \
            src/capture.hpp src/transport.hpp src/h264_enc.hpp \
            src/audio_capture.hpp src/display.hpp src/input.hpp src/logger.hpp
src/capture.o: src/capture.cpp src/capture.hpp src/logger.hpp
src/transport.o: src/transport.cpp src/transport.hpp ../common/protocol.h src/logger.hpp
src/h264_enc.o: src/h264_enc.cpp src/h264_enc.hpp src/logger.hpp
src/audio_capture.o: src/audio_capture.cpp src/audio_capture.hpp src/logger.hpp ../common/protocol.h
src/display.o: src/display.cpp src/display.hpp src/logger.hpp
src/input.o: src/input.cpp src/input.hpp ../common/protocol.h src/logger.hpp
src/logger.o: src/logger.cpp src/logger.hpp

clean:
	rm -f $(TARGET) $(OBJS)

.PHONY: all clean
