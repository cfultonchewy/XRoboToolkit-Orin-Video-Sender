###############################################################################
#
# Standalone Makefile for OrinVideoSender
# Self-contained build configuration
# By liuchuan.yu@bytedance.com
#
###############################################################################

# Compiler settings
CXX = g++
APP := OrinVideoSender
CAMERA_BACKENDS ?= zed
WITH_ZMQ ?= 0
WITH_FFMPEG ?= 0

###############################################################################
# WebCam

# # TCP w/o asio -- pass
# SRCS := \
# 	main_web_gst.cpp
###############################################################################

###############################################################################
# ZED

# TCP w/o asio -- pass
SRCS ?= \
 	main_zed_tcp.cpp

# To use the ZMQ sender variant:
#   make SRCS=main_zed_tcp_zmq.cpp WITH_ZMQ=1

# # TCP with asio -- pass
# SRCS := \
# 	main_zed_asio.cpp

# # UDP w/ asio -- pass
# SRCS:= \
# 	main_zed_asio_udp.cpp

# # [NOT WORKING] Zero Copy - depends on jetson multimedia api
# SRCS := \
# 	main_zed_zero_copy.cpp
###############################################################################

OBJS := $(SRCS:.cpp=.o)

# Include paths
CPPFLAGS := -std=c++11 \
	-I./asio-1.30.2/include \
	-I/usr/include/opencv4 \
	$(shell pkg-config --cflags gstreamer-1.0 gstreamer-app-1.0 glib-2.0 2>/dev/null || echo "")

ifneq (,$(findstring zed,$(CAMERA_BACKENDS)))
CPPFLAGS += -DWITH_ZED=1 \
	-I/usr/local/zed/include \
	-I/usr/local/cuda/include
else
CPPFLAGS += -DWITH_ZED=0
endif

ifneq (,$(findstring realsense,$(CAMERA_BACKENDS)))
CPPFLAGS += -DWITH_REALSENSE=1 \
	$(shell pkg-config --cflags realsense2 2>/dev/null || echo "")
else
CPPFLAGS += -DWITH_REALSENSE=0
endif

ifneq (,$(findstring groot_zmq,$(CAMERA_BACKENDS)))
CPPFLAGS += -DWITH_GROOT_ZMQ=1 \
	$(shell pkg-config --cflags libzmq 2>/dev/null || echo "")
else
CPPFLAGS += -DWITH_GROOT_ZMQ=0
endif

ifneq ($(WITH_ZMQ),0)
CPPFLAGS += $(shell pkg-config --cflags libzmq 2>/dev/null || echo "")
endif

# Compiler flags
CXXFLAGS := -Wall -Wextra -O2 -g

ifeq ($(WITH_FFMPEG),1)
# Optional FFmpeg flags for legacy experimental sources.
CXXFLAGS += $(shell pkg-config --cflags libavcodec libavformat libavutil libswscale libavdevice 2>/dev/null || echo "")
endif

# Library paths and libraries
LDFLAGS :=

ifeq ($(WITH_FFMPEG),1)
# Optional FFmpeg libraries for legacy experimental sources.
LDFLAGS += $(shell pkg-config --libs libavcodec libavformat libavutil libswscale libavdevice 2>/dev/null || echo "")
endif

# Core libraries
LDFLAGS += -lopencv_core -lopencv_imgproc -lopencv_videoio -lopencv_imgcodecs \
	-lssl -lcrypto \
	-lpthread \
	-lstdc++

ifneq (,$(findstring zed,$(CAMERA_BACKENDS)))
LDFLAGS += -L/usr/local/zed/lib \
	-L/usr/local/cuda/lib64 \
	-lsl_zed \
	-lcuda -lcudart
endif

ifneq (,$(findstring realsense,$(CAMERA_BACKENDS)))
LDFLAGS += $(shell pkg-config --libs realsense2 2>/dev/null || echo "-lrealsense2")
endif

ifneq (,$(findstring groot_zmq,$(CAMERA_BACKENDS)))
LDFLAGS += $(shell pkg-config --libs libzmq 2>/dev/null || echo "-lzmq")
endif

# GStreamer libraries
LDFLAGS += $(shell pkg-config --libs gstreamer-1.0 gstreamer-app-1.0 glib-2.0 2>/dev/null || echo "-lgstreamer-1.0 -lgstapp-1.0 -lglib-2.0")

# ZMQ library
ifneq ($(WITH_ZMQ),0)
LDFLAGS += $(shell pkg-config --libs libzmq 2>/dev/null || echo "-lzmq")
endif

all: $(APP)

debug: CXXFLAGS += -DDEBUG -g3 -O0
debug: $(APP)

%.o: %.cpp
	@echo "Compiling: $<"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(APP): $(OBJS)
	@echo "Linking: $@"
	$(CXX) -o $@ $(OBJS) $(LDFLAGS)

clean:
	rm -rf $(APP) $(OBJS)

install: $(APP)
	@echo "Installing $(APP)..."
	install -D $(APP) /usr/local/bin/$(APP)

.PHONY: all debug clean install
