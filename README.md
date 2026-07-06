# XRoboToolkit-Orin-Video-Sender
Video Previewer/Encoder/Sender on Nvidia Jetson Orin Platform

![Screenshot](Docs/screenshot.png)
> Sender (Webcam): `./OrinVideoSender --preview --send --server 192.168.1.176 --port 12345`

> Receiver (Video-Viewer): TCP - 192.168.1.176 - 12345 - 1280x720

## Features

- Support Webcam, ZED, and Intel RealSense D435i cameras
- Preview
- H264 Encoding (via GStreamer)
- TCP/UDP sending w/ and w/o ASIO


## How to

- Setup necessary environment on Orin

- Build
```
# Update `Makefile` to choose the protocol [TCP/UDP], camera type [Webcam/ZED], w/ or w/o ASIO.
# Default: TCP w/o asio.

# install optional dependencies
sudo apt-get install libzmq3-dev
# D435i support also requires librealsense2 development headers/libraries.
# Follow Intel RealSense installation instructions for Jetson/Ubuntu, then verify:
pkg-config --modversion realsense2

make

# Build a D435i/G1 sender without ZED SDK dependencies
make clean
make CAMERA_BACKENDS=realsense

# Build a GR00T camera bridge. This avoids direct RealSense SDK access and
# subscribes to the existing GR00T ZMQ camera server instead.
make clean
make CAMERA_BACKENDS=groot_zmq

# Build both ZED and D435i support into one binary
make clean
make CAMERA_BACKENDS="zed realsense"

./OrinVideoSender --help

# Listen to coming command from VR, 192.168.1.153 is the Orin IP address
# Add `--preview` to show the video on Orin if necessary 
./OrinVideoSender --listen 192.168.1.153:13579

# send the video stream to both VR via TCP and my own ubuntu via ZMQ
./OrinVideoSender --listen 192.168.1.153:13579 --zmq tcp://*:5555

# Direct send the video stream # 192.168.1.176 is the VR headset IP
# Add `--preview` to show the video on Orin if necessary 
./OrinVideoSender --send --server 192.168.1.176 --port 12345

# Direct send a D435i stream. This publishes 1280x480 side-by-side video:
# infrared left/right by default, with duplicated RGB fallback if IR stereo
# cannot be opened.
./OrinVideoSender --send --camera D435I --server 192.168.1.176 --port 12345

# In the XRoboToolkit Unity/PICO app, select the `D435I` video source. The
# headset sends the same OPEN_CAMERA protocol as ZED, with camera type `D435I`.

# Bridge the existing Nvidia GR00T camera server to the headset. When built with
# CAMERA_BACKENDS=groot_zmq, stock Pico app `ZED`/ZEDMINI requests and custom
# `D435I` requests are routed to this bridge by default.
./OrinVideoSender --listen 192.168.1.153:13579 --groot-zmq tcp://127.0.0.1:5555

# Direct-send the GR00T camera bridge without waiting for a headset request.
./OrinVideoSender --send --camera GROOT_ZMQ --groot-zmq tcp://127.0.0.1:5555 --server 192.168.1.176 --port 12345
```

## One More Thing 

- For software encoding ffmpeg, please refer to [RobotVisionTest](https://github.com/XR-Robotics/RobotVision-PC/tree/main/VideoTransferPC/RobotVisionTest).

> Note: Hardware ffmpeg encoding is not availalbe yet.

> Note: Jetson Multimedia API is not in use yet.

- For encoded h264 stream receiver, please refer to [VideoPlayer](https://github.com/XR-Robotics/RobotVision-PC/tree/main/VideoTransferPC/VideoPlayer) [TCP Only].

- For a general video player, please refer to [Video-Viewer](https://github.com/XR-Robotics/XRoboToolkit-Native-Video-Viewer) [TCP/UDP].

- The encoded h264 stream can be also played in [Unity-Client](https://github.com/XR-Robotics/XRoboToolkit-Unity-Client) [TCP Only].
