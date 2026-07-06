#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <cstdint>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <opencv2/opencv.hpp>
#include <openssl/md5.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef WITH_ZED
#define WITH_ZED 1
#endif

#ifndef WITH_REALSENSE
#define WITH_REALSENSE 0
#endif

#ifndef WITH_GROOT_ZMQ
#define WITH_GROOT_ZMQ 0
#endif

#if WITH_ZED
#include <sl/Camera.hpp>
#endif

#if WITH_REALSENSE
#include <librealsense2/rs.hpp>
#endif

#if WITH_GROOT_ZMQ
#include <zmq.h>
#endif

#include "network_helper.hpp"

// Network Protocol Structures
struct CameraRequestData {
  int width;
  int height;
  int fps;
  int bitrate;
  int enableMvHevc;
  int renderMode;
  int port;
  std::string camera;
  std::string ip;

  CameraRequestData()
      : width(0), height(0), fps(0), bitrate(0), enableMvHevc(0), renderMode(0),
        port(0) {}
};

struct NetworkDataProtocol {
  std::string command;
  int length;
  std::vector<uint8_t> data;

  NetworkDataProtocol() : length(0) {}
  NetworkDataProtocol(const std::string &cmd, const std::vector<uint8_t> &d)
      : command(cmd), data(d), length(d.size()) {}
};

// Deserialization functions
class CameraRequestDeserializer {
public:
  static CameraRequestData deserialize(const std::vector<uint8_t> &data) {
    if (data.size() < 10) {
      throw std::invalid_argument("Data is too small for valid camera request");
    }

    size_t offset = 0;

    // Check magic bytes (0xCA, 0xFE)
    if (data[offset] != 0xCA || data[offset + 1] != 0xFE) {
      throw std::invalid_argument("Invalid magic bytes");
    }
    offset += 2;

    // Check protocol version
    uint8_t version = data[offset++];
    if (version != 1) {
      throw std::invalid_argument("Unsupported protocol version");
    }

    CameraRequestData result;

    // Read integer fields (7 * 4 bytes)
    if (offset + 28 > data.size()) {
      throw std::invalid_argument("Data too small for integer fields");
    }

    result.width = readInt32(data, offset);
    result.height = readInt32(data, offset + 4);
    result.fps = readInt32(data, offset + 8);
    result.bitrate = readInt32(data, offset + 12);
    result.enableMvHevc = readInt32(data, offset + 16);
    result.renderMode = readInt32(data, offset + 20);
    result.port = readInt32(data, offset + 24);
    offset += 28;

    // Read strings with compact encoding
    result.camera = readCompactString(data, offset);
    result.ip = readCompactString(data, offset);

    return result;
  }

private:
  static int32_t readInt32(const std::vector<uint8_t> &data, size_t offset) {
    if (offset + 4 > data.size()) {
      throw std::out_of_range("Not enough data to read int32");
    }

    // Little-endian format (matching C# BitConverter default)
    return static_cast<int32_t>((data[offset]) | (data[offset + 1] << 8) |
                                (data[offset + 2] << 16) |
                                (data[offset + 3] << 24));
  }

  static std::string readCompactString(const std::vector<uint8_t> &data,
                                       size_t &offset) {
    if (offset >= data.size()) {
      throw std::out_of_range("Not enough data to read string length");
    }

    uint8_t length = data[offset++];
    if (length == 0) {
      return std::string();
    }

    if (offset + length > data.size()) {
      throw std::out_of_range("Not enough data to read string content");
    }

    std::string result(reinterpret_cast<const char *>(&data[offset]), length);
    offset += length;
    return result;
  }
};

class NetworkDataProtocolDeserializer {
public:
  static NetworkDataProtocol deserialize(const std::vector<uint8_t> &buffer) {
    if (buffer.size() <
        8) { // Minimum: 4 bytes command length + 4 bytes data length
      throw std::invalid_argument("Buffer too small for valid protocol data");
    }

    size_t offset = 0;

    // Read command length
    int32_t commandLength = readInt32(buffer, offset);
    offset += 4;

    if (commandLength < 0 || offset + commandLength > buffer.size()) {
      throw std::invalid_argument("Invalid command length");
    }

    // Read command
    std::string command;
    if (commandLength > 0) {
      command = std::string(reinterpret_cast<const char *>(&buffer[offset]),
                            commandLength);
      // Remove any null terminators
      size_t nullPos = command.find('\0');
      if (nullPos != std::string::npos) {
        command = command.substr(0, nullPos);
      }
    }
    offset += commandLength;

    if (offset + 4 > buffer.size()) {
      throw std::invalid_argument("Buffer too small for data length");
    }

    // Read data length
    int32_t dataLength = readInt32(buffer, offset);
    offset += 4;

    if (dataLength < 0 || offset + dataLength > buffer.size()) {
      throw std::invalid_argument("Invalid data length");
    }

    // Read data
    std::vector<uint8_t> data;
    if (dataLength > 0) {
      data.assign(buffer.begin() + offset,
                  buffer.begin() + offset + dataLength);
    }

    return NetworkDataProtocol(command, data);
  }

private:
  static int32_t readInt32(const std::vector<uint8_t> &data, size_t offset) {
    if (offset + 4 > data.size()) {
      throw std::out_of_range("Not enough data to read int32");
    }

    // Little-endian format
    return static_cast<int32_t>((data[offset]) | (data[offset + 1] << 8) |
                                (data[offset + 2] << 16) |
                                (data[offset + 3] << 24));
  }
};

// Global camera configuration
CameraRequestData current_camera_config;

// Thread-safe global state
std::atomic<bool> stop_requested{false};
std::atomic<bool> streaming_active{false};
std::atomic<bool> encoding_enabled{false};
std::atomic<bool> send_enabled{false};
std::atomic<bool> preview_enabled{false};

// Thread management
std::unique_ptr<std::thread> listen_thread;
std::unique_ptr<std::thread> streaming_thread;
std::mutex config_mutex;
std::condition_variable streaming_cv;
std::mutex streaming_mutex;

// Network components
std::unique_ptr<TCPClient> sender_ptr;
std::unique_ptr<TCPServer> server_ptr;
std::string send_to_server = "";
int send_to_port = 0;
std::string direct_camera_type = "ZED";
std::string groot_zmq_endpoint = "tcp://127.0.0.1:5555";

std::string uppercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return std::toupper(c); });
  return value;
}

bool isZedCamera(const std::string &camera) {
  const std::string normalized = uppercase(camera);
  return normalized == "ZED" || normalized == "ZEDMINI" ||
         normalized == "ZED_MINI";
}

bool isD435iCamera(const std::string &camera) {
  const std::string normalized = uppercase(camera);
  return normalized == "D435I" || normalized == "D435I_IR" ||
         normalized == "D435I_STEREO" || normalized == "D435I_COLOR" ||
         normalized == "REALSENSE" || normalized == "REALSENSE_D435I" ||
         normalized == "REALSENSE_COLOR";
}

bool isD435iColorMode(const std::string &camera) {
  const std::string normalized = uppercase(camera);
  return normalized.find("COLOR") != std::string::npos ||
         normalized.find("RGB") != std::string::npos;
}

bool isGrootZmqCamera(const std::string &camera) {
  const std::string normalized = uppercase(camera);
  return normalized == "GROOT" || normalized == "GROOT_ZMQ" ||
         normalized == "GR00T" || normalized == "GR00T_ZMQ";
}

bool shouldUseGrootZmqCamera(const std::string &camera) {
#if WITH_GROOT_ZMQ
  if (isGrootZmqCamera(camera)) {
    return true;
  }
#if !WITH_REALSENSE
  // Keep the existing Pico-side D435I source usable when this binary is built
  // as a GR00T camera bridge instead of a direct RealSense client.
  if (isD435iCamera(camera)) {
    return true;
  }
#endif
#if !WITH_ZED
  // The stock Pico app's ZEDMINI source sends camera type "ZED". In a
  // GR00T-only build, treat that request as the ego-camera bridge.
  if (isZedCamera(camera)) {
    return true;
  }
#endif
#endif
  return false;
}

bool isSupportedCamera(const std::string &camera) {
#if WITH_ZED
  if (isZedCamera(camera)) {
    return true;
  }
#endif
#if WITH_REALSENSE
  if (isD435iCamera(camera)) {
    return true;
  }
#endif
#if WITH_GROOT_ZMQ
  if (isGrootZmqCamera(camera) || isD435iCamera(camera)) {
    return true;
  }
#if !WITH_ZED
  if (isZedCamera(camera)) {
    return true;
  }
#endif
#endif
  return false;
}

std::string supportedCameraNames() {
  std::string names;
#if WITH_ZED
  names += "ZED";
#endif
#if WITH_REALSENSE
  if (!names.empty()) {
    names += ", ";
  }
  names += "D435I";
#endif
#if WITH_GROOT_ZMQ
  if (!names.empty()) {
    names += ", ";
  }
  names += "GROOT_ZMQ";
#endif
  if (names.empty()) {
    names = "none";
  }
  return names;
}

void applyDefaultCameraConfig(CameraRequestData &config,
                              const std::string &camera_type) {
  config.camera = camera_type;
  config.enableMvHevc = 0;
  config.renderMode = 0;
  config.ip = send_to_server;
  config.port = send_to_port;

  if (isD435iCamera(camera_type) || isGrootZmqCamera(camera_type)) {
    config.width = 1280;
    config.height = 480;
    config.fps = 30;
    config.bitrate = 4000000;
    return;
  }

  config.width = 2560;
  config.height = 720;
  config.fps = 60;
  config.bitrate = 4000000;
}

bool initialize_sender() {
  int retry = 10;
  while (retry > 0 && !sender_ptr && !stop_requested.load()) {
    try {
      sender_ptr = std::unique_ptr<TCPClient>(
          new TCPClient(send_to_server, send_to_port));
      std::cout << "Attempting to connect to " << send_to_server << ":"
                << send_to_port << std::endl;
      sender_ptr->connect();
      return true;
    } catch (const TCPException &e) {
      std::cerr << "Failed to connect to server: " << e.what() << std::endl;
      sender_ptr = nullptr;
    }
    // Sleep for 1 second
    std::this_thread::sleep_for(std::chrono::seconds(1));
    retry--;
  }
  return false;
}

// Template helper for C++11 make_unique replacement
template <typename T, typename... Args>
std::unique_ptr<T> make_unique_helper(Args &&...args) {
  return std::unique_ptr<T>(new T(std::forward<Args>(args)...));
}

// Forward declarations
void handleOpenCamera(const std::vector<uint8_t> &data);
void handleCloseCamera(const std::vector<uint8_t> &data);
void startStreamingThread();
void stopStreamingThread();
void streamingThreadFunction();
void listenThreadFunction(const std::string &listen_address);

void onDataCallback(const std::string &command) {
  // Convert string to binary data for protocol parsing
  std::vector<uint8_t> binaryData(command.begin(), command.end());

  for (size_t i = 0; i < std::min(binaryData.size(), size_t(32)); ++i) {
    std::cout << std::hex << std::setfill('0') << std::setw(2)
              << static_cast<unsigned int>(binaryData[i]) << " ";
  }
  std::cout << std::dec << std::endl;

  // First, extract the actual protocol data from the 4-byte wrapper
  if (binaryData.size() < 4) {
    std::cerr << "Data too small to contain length header" << std::endl;
    return;
  }

  // Read the 4-byte header (big-endian format) to get the actual data length
  uint32_t bodyLength = (static_cast<uint32_t>(binaryData[0]) << 24) |
                        (static_cast<uint32_t>(binaryData[1]) << 16) |
                        (static_cast<uint32_t>(binaryData[2]) << 8) |
                        static_cast<uint32_t>(binaryData[3]);

  if (4 + bodyLength > binaryData.size()) {
    std::cerr << "Data too small for declared body length. Expected: "
              << (4 + bodyLength) << ", got: " << binaryData.size()
              << std::endl;
    return;
  }

  // Extract the actual protocol data (skip the 4-byte header)
  std::vector<uint8_t> protocolData(binaryData.begin() + 4,
                                    binaryData.begin() + 4 + bodyLength);

  for (size_t i = 0; i < std::min(protocolData.size(), size_t(32)); ++i) {
    std::cout << std::hex << std::setfill('0') << std::setw(2)
              << static_cast<unsigned int>(protocolData[i]) << " ";
  }
  std::cout << std::dec << std::endl;

  // Now try to parse as NetworkDataProtocol format (with length prefixes)
  try {
    // Debug: Print first few fields of the protocol data
    if (protocolData.size() >= 8) {
      int32_t cmdLen = (protocolData[0]) | (protocolData[1] << 8) |
                       (protocolData[2] << 16) | (protocolData[3] << 24);
      int32_t dataLenPos = 4 + cmdLen;
      std::cout << "Command length: " << cmdLen << std::endl;
      if (static_cast<size_t>(dataLenPos + 4) <= protocolData.size()) {
        int32_t dataLen = (protocolData[dataLenPos]) |
                          (protocolData[dataLenPos + 1] << 8) |
                          (protocolData[dataLenPos + 2] << 16) |
                          (protocolData[dataLenPos + 3] << 24);
        std::cout << "Data length: " << dataLen << std::endl;
      }
    }

    NetworkDataProtocol protocol =
        NetworkDataProtocolDeserializer::deserialize(protocolData);

    std::cout << "Received protocol command: '" << protocol.command
              << "' (length: " << protocol.command.length() << ")" << std::endl;

    // Handle the protocol commands
    if (protocol.command == "OPEN_CAMERA") {
      handleOpenCamera(protocol.data);
    } else if (protocol.command == "CLOSE_CAMERA") {
      handleCloseCamera(protocol.data);
    } else {
      std::cout << "Unknown protocol command: " << protocol.command
                << std::endl;
    }
    return;
  } catch (const std::exception &e) {
    // If NetworkDataProtocol parsing fails, try simple command format
    std::cout << "Failed to parse as NetworkDataProtocol: " << e.what()
              << std::endl;
  }
}

void onDisconnectCallback() {
  std::cout << "Client disconnected, stopping streaming" << std::endl;
  stopStreamingThread();
}

void listenThreadFunction(const std::string &listen_address) {
  std::cout << "Listen thread started on " << listen_address << std::endl;

  while (!stop_requested.load()) {
    try {
      // Initialize TCPServer
      server_ptr = make_unique_helper<TCPServer>(listen_address);
      server_ptr->setDataCallback(onDataCallback);
      server_ptr->setDisconnectCallback(onDisconnectCallback);
      server_ptr->start();
      std::cout << "TCPServer is listening on " << listen_address << std::endl;

      // Wait for server to stop (client disconnect or error)
      while (!stop_requested.load() && server_ptr) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }

      if (server_ptr) {
        server_ptr->stop();
        server_ptr = nullptr;
      }

      if (!stop_requested.load()) {
        std::cout << "Waiting for new connection..." << std::endl;
        std::this_thread::sleep_for(std::chrono::seconds(1));
      }

    } catch (const std::exception &e) {
      std::cerr << "Listen thread error: " << e.what() << std::endl;
      if (!stop_requested.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
      }
    }
  }

  std::cout << "Listen thread stopped" << std::endl;
}

void handle_sigint(int) {
  std::cout << "\nSIGINT received. Stopping all threads..." << std::endl;
  stop_requested.store(true);

  // Stop streaming first
  stopStreamingThread();

  // Stop server
  if (server_ptr) {
    server_ptr->stop();
    server_ptr = nullptr;
  }

  // Wake up any waiting threads
  streaming_cv.notify_all();
}

#if WITH_ZED
// Reference:
// https://github.com/stereolabs/zed-sdk/blob/master/object%20detection/birds%20eye%20viewer/cpp/include/utils.hpp#L82-L106
inline cv::Mat slMat2cvMat(sl::Mat &input) {
  // Mapping between MAT_TYPE and CV_TYPE
  int cv_type = -1;
  switch (input.getDataType()) {
  case sl::MAT_TYPE::F32_C1:
    cv_type = CV_32FC1;
    break;
  case sl::MAT_TYPE::F32_C2:
    cv_type = CV_32FC2;
    break;
  case sl::MAT_TYPE::F32_C3:
    cv_type = CV_32FC3;
    break;
  case sl::MAT_TYPE::F32_C4:
    cv_type = CV_32FC4;
    break;
  case sl::MAT_TYPE::U8_C1:
    cv_type = CV_8UC1;
    break;
  case sl::MAT_TYPE::U8_C2:
    cv_type = CV_8UC2;
    break;
  case sl::MAT_TYPE::U8_C3:
    cv_type = CV_8UC3;
    break;
  case sl::MAT_TYPE::U8_C4:
    cv_type = CV_8UC4;
    break;
  default:
    break;
  }

  return cv::Mat(input.getHeight(), input.getWidth(), cv_type,
                 input.getPtr<sl::uchar1>(sl::MEM::CPU));
}
#endif

bool pushFrameToEncoder(GstElement *appsrc, const cv::Mat &frame,
                        int frame_id, int fps) {
  if (!appsrc || frame.empty() || !frame.data) {
    return false;
  }

  cv::Mat bgra_frame;
  if (frame.channels() == 4) {
    bgra_frame = frame;
  } else if (frame.channels() == 3) {
    cv::cvtColor(frame, bgra_frame, cv::COLOR_BGR2BGRA);
  } else if (frame.channels() == 1) {
    cv::cvtColor(frame, bgra_frame, cv::COLOR_GRAY2BGRA);
  } else {
    std::cerr << "Unsupported frame channel count: " << frame.channels()
              << std::endl;
    return false;
  }

  if (!bgra_frame.isContinuous()) {
    bgra_frame = bgra_frame.clone();
  }

  GstBuffer *buffer = gst_buffer_new_allocate(
      nullptr, bgra_frame.total() * bgra_frame.elemSize(), nullptr);
  if (!buffer) {
    std::cerr << "Failed to allocate GStreamer buffer" << std::endl;
    return false;
  }

  GstMapInfo map;
  if (!gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
    std::cerr << "Failed to map GStreamer buffer" << std::endl;
    gst_buffer_unref(buffer);
    return false;
  }

  memcpy(map.data, bgra_frame.data, bgra_frame.total() * bgra_frame.elemSize());
  gst_buffer_unmap(buffer, &map);

  const int stream_fps = fps > 0 ? fps : 30;
  GST_BUFFER_PTS(buffer) =
      gst_util_uint64_scale(frame_id, GST_SECOND, stream_fps);
  GST_BUFFER_DURATION(buffer) =
      gst_util_uint64_scale(1, GST_SECOND, stream_fps);

  GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(appsrc), buffer);
  if (flow != GST_FLOW_OK) {
    std::cerr << "Failed to push frame to encoder, flow=" << flow << std::endl;
    return false;
  }

  return true;
}

cv::Mat resizeImageTo(const cv::Mat &image, int width, int height) {
  if (image.cols == width && image.rows == height) {
    return image;
  }

  cv::Mat resized;
  cv::resize(image, resized, cv::Size(width, height), 0, 0,
             cv::INTER_LINEAR);
  return resized;
}

cv::Mat makeDuplicatedSideBySideFrame(const cv::Mat &image, int output_width,
                                      int output_height) {
  const int eye_width = std::max(1, output_width / 2);
  cv::Mat eye = resizeImageTo(image, eye_width, output_height);

  cv::Mat side_by_side;
  cv::hconcat(eye, eye, side_by_side);

  if (side_by_side.cols != output_width || side_by_side.rows != output_height) {
    return resizeImageTo(side_by_side, output_width, output_height);
  }

  return side_by_side;
}

#if WITH_GROOT_ZMQ
uint16_t readBigEndian16(const uint8_t *data) {
  return static_cast<uint16_t>((data[0] << 8) | data[1]);
}

uint32_t readBigEndian32(const uint8_t *data) {
  return (static_cast<uint32_t>(data[0]) << 24) |
         (static_cast<uint32_t>(data[1]) << 16) |
         (static_cast<uint32_t>(data[2]) << 8) |
         static_cast<uint32_t>(data[3]);
}

class MsgPackReader {
public:
  MsgPackReader(const uint8_t *data, size_t size)
      : data_(data), size_(size), offset_(0) {}

  bool readMapSize(uint32_t &count) {
    uint8_t code;
    if (!readByte(code)) {
      return false;
    }

    if ((code & 0xF0) == 0x80) {
      count = code & 0x0F;
      return true;
    }
    if (code == 0xDE) {
      if (!require(2)) {
        return false;
      }
      count = readBigEndian16(data_ + offset_);
      offset_ += 2;
      return true;
    }
    if (code == 0xDF) {
      if (!require(4)) {
        return false;
      }
      count = readBigEndian32(data_ + offset_);
      offset_ += 4;
      return true;
    }
    return false;
  }

  bool readString(std::string &value) {
    uint8_t code;
    if (!readByte(code)) {
      return false;
    }

    uint32_t length = 0;
    if ((code & 0xE0) == 0xA0) {
      length = code & 0x1F;
    } else if (code == 0xD9) {
      uint8_t len8;
      if (!readByte(len8)) {
        return false;
      }
      length = len8;
    } else if (code == 0xDA) {
      if (!require(2)) {
        return false;
      }
      length = readBigEndian16(data_ + offset_);
      offset_ += 2;
    } else if (code == 0xDB) {
      if (!require(4)) {
        return false;
      }
      length = readBigEndian32(data_ + offset_);
      offset_ += 4;
    } else if (code == 0xC4) {
      uint8_t len8;
      if (!readByte(len8)) {
        return false;
      }
      length = len8;
    } else if (code == 0xC5) {
      if (!require(2)) {
        return false;
      }
      length = readBigEndian16(data_ + offset_);
      offset_ += 2;
    } else if (code == 0xC6) {
      if (!require(4)) {
        return false;
      }
      length = readBigEndian32(data_ + offset_);
      offset_ += 4;
    } else {
      return false;
    }

    if (!require(length)) {
      return false;
    }
    value.assign(reinterpret_cast<const char *>(data_ + offset_), length);
    offset_ += length;
    return true;
  }

  bool skip() {
    uint8_t code;
    if (!readByte(code)) {
      return false;
    }

    if (code <= 0x7F || code >= 0xE0 || code == 0xC0 || code == 0xC2 ||
        code == 0xC3) {
      return true;
    }

    if ((code & 0xE0) == 0xA0) {
      return skipBytes(code & 0x1F);
    }
    if ((code & 0xF0) == 0x90) {
      return skipArray(code & 0x0F);
    }
    if ((code & 0xF0) == 0x80) {
      return skipMap(code & 0x0F);
    }

    switch (code) {
    case 0xCC:
    case 0xD0:
      return skipBytes(1);
    case 0xCD:
    case 0xD1:
      return skipBytes(2);
    case 0xCE:
    case 0xD2:
    case 0xCA:
      return skipBytes(4);
    case 0xCF:
    case 0xD3:
    case 0xCB:
      return skipBytes(8);
    case 0xC4:
    case 0xD9: {
      uint8_t length;
      return readByte(length) && skipBytes(length);
    }
    case 0xC5:
    case 0xDA: {
      if (!require(2)) {
        return false;
      }
      uint16_t length = readBigEndian16(data_ + offset_);
      offset_ += 2;
      return skipBytes(length);
    }
    case 0xC6:
    case 0xDB: {
      if (!require(4)) {
        return false;
      }
      uint32_t length = readBigEndian32(data_ + offset_);
      offset_ += 4;
      return skipBytes(length);
    }
    case 0xDC: {
      if (!require(2)) {
        return false;
      }
      uint16_t count = readBigEndian16(data_ + offset_);
      offset_ += 2;
      return skipArray(count);
    }
    case 0xDD: {
      if (!require(4)) {
        return false;
      }
      uint32_t count = readBigEndian32(data_ + offset_);
      offset_ += 4;
      return skipArray(count);
    }
    case 0xDE: {
      if (!require(2)) {
        return false;
      }
      uint16_t count = readBigEndian16(data_ + offset_);
      offset_ += 2;
      return skipMap(count);
    }
    case 0xDF: {
      if (!require(4)) {
        return false;
      }
      uint32_t count = readBigEndian32(data_ + offset_);
      offset_ += 4;
      return skipMap(count);
    }
    default:
      return false;
    }
  }

private:
  bool require(size_t bytes) const { return offset_ + bytes <= size_; }

  bool readByte(uint8_t &value) {
    if (!require(1)) {
      return false;
    }
    value = data_[offset_++];
    return true;
  }

  bool skipBytes(size_t bytes) {
    if (!require(bytes)) {
      return false;
    }
    offset_ += bytes;
    return true;
  }

  bool skipArray(uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
      if (!skip()) {
        return false;
      }
    }
    return true;
  }

  bool skipMap(uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
      if (!skip() || !skip()) {
        return false;
      }
    }
    return true;
  }

  const uint8_t *data_;
  size_t size_;
  size_t offset_;
};

bool extractGrootEgoViewBase64(const uint8_t *data, size_t size,
                               std::string &base64_jpeg) {
  MsgPackReader reader(data, size);
  uint32_t top_count = 0;
  if (!reader.readMapSize(top_count)) {
    return false;
  }

  for (uint32_t i = 0; i < top_count; ++i) {
    std::string key;
    if (!reader.readString(key)) {
      return false;
    }

    if (key != "images") {
      if (!reader.skip()) {
        return false;
      }
      continue;
    }

    uint32_t images_count = 0;
    if (!reader.readMapSize(images_count)) {
      return false;
    }

    for (uint32_t j = 0; j < images_count; ++j) {
      std::string image_key;
      if (!reader.readString(image_key)) {
        return false;
      }

      if (image_key == "ego_view") {
        return reader.readString(base64_jpeg);
      }

      if (!reader.skip()) {
        return false;
      }
    }
  }

  return false;
}

std::vector<uint8_t> decodeBase64(const std::string &input) {
  static const int8_t table[256] = {
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 62, -1, -1, -1, 63,
      52, 53, 54, 55, 56, 57, 58, 59, 60, 61, -1, -1, -1, -2, -1, -1,
      -1, 0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14,
      15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, -1, -1, -1, -1, -1,
      -1, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40,
      41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};

  std::vector<uint8_t> output;
  output.reserve((input.size() * 3) / 4);

  int value = 0;
  int bits = -8;
  for (unsigned char c : input) {
    if (std::isspace(c)) {
      continue;
    }
    if (c == '=') {
      break;
    }

    int8_t decoded = table[c];
    if (decoded < 0) {
      throw std::runtime_error("Invalid base64 character in GR00T frame");
    }

    value = (value << 6) + decoded;
    bits += 6;
    if (bits >= 0) {
      output.push_back(static_cast<uint8_t>((value >> bits) & 0xFF));
      bits -= 8;
    }
  }

  return output;
}

cv::Mat decodeGrootZmqFrame(const uint8_t *data, size_t size) {
  std::string base64_jpeg;
  if (!extractGrootEgoViewBase64(data, size, base64_jpeg)) {
    throw std::runtime_error("Could not find images.ego_view in GR00T frame");
  }

  std::vector<uint8_t> jpeg_bytes = decodeBase64(base64_jpeg);
  cv::Mat decoded = cv::imdecode(jpeg_bytes, cv::IMREAD_COLOR);
  if (decoded.empty()) {
    throw std::runtime_error("Failed to JPEG-decode GR00T ego_view frame");
  }

  return decoded;
}
#endif

#if WITH_REALSENSE
cv::Mat realSenseFrameToBgra(const rs2::video_frame &frame) {
  const int width = frame.get_width();
  const int height = frame.get_height();
  const int stride = frame.get_stride_in_bytes();
  const rs2_format format = frame.get_profile().format();
  void *data = const_cast<void *>(frame.get_data());

  cv::Mat bgra;
  switch (format) {
  case RS2_FORMAT_Y8: {
    cv::Mat gray(height, width, CV_8UC1, data, stride);
    cv::cvtColor(gray, bgra, cv::COLOR_GRAY2BGRA);
    break;
  }
  case RS2_FORMAT_RGB8: {
    cv::Mat rgb(height, width, CV_8UC3, data, stride);
    cv::cvtColor(rgb, bgra, cv::COLOR_RGB2BGRA);
    break;
  }
  case RS2_FORMAT_BGR8: {
    cv::Mat bgr(height, width, CV_8UC3, data, stride);
    cv::cvtColor(bgr, bgra, cv::COLOR_BGR2BGRA);
    break;
  }
  case RS2_FORMAT_RGBA8: {
    cv::Mat rgba(height, width, CV_8UC4, data, stride);
    cv::cvtColor(rgba, bgra, cv::COLOR_RGBA2BGRA);
    break;
  }
  case RS2_FORMAT_BGRA8: {
    cv::Mat existing_bgra(height, width, CV_8UC4, data, stride);
    bgra = existing_bgra.clone();
    break;
  }
  default:
    throw std::runtime_error("Unsupported RealSense frame format");
  }

  return bgra;
}

cv::Mat resizeForEye(const cv::Mat &image, int eye_width, int height) {
  if (image.cols == eye_width && image.rows == height) {
    return image;
  }

  cv::Mat resized;
  cv::resize(image, resized, cv::Size(eye_width, height), 0, 0,
             cv::INTER_LINEAR);
  return resized;
}

cv::Mat makeSideBySideFrame(const cv::Mat &left, const cv::Mat &right,
                            int output_width, int output_height) {
  const int eye_width = std::max(1, output_width / 2);
  cv::Mat left_resized = resizeForEye(left, eye_width, output_height);
  cv::Mat right_resized = resizeForEye(right, eye_width, output_height);

  cv::Mat side_by_side;
  cv::hconcat(left_resized, right_resized, side_by_side);

  if (side_by_side.cols != output_width || side_by_side.rows != output_height) {
    cv::Mat corrected;
    cv::resize(side_by_side, corrected, cv::Size(output_width, output_height),
               0, 0, cv::INTER_LINEAR);
    return corrected;
  }

  return side_by_side;
}

bool startRealSensePipeline(rs2::pipeline &pipeline,
                            const CameraRequestData &config,
                            bool &color_duplicate_mode) {
  const int output_width = config.width > 0 ? config.width : 1280;
  const int output_height = config.height > 0 ? config.height : 480;
  const int fps = config.fps > 0 ? config.fps : 30;
  const int eye_width = std::max(1, output_width / 2);

  color_duplicate_mode = isD435iColorMode(config.camera);

  if (!color_duplicate_mode) {
    try {
      rs2::config rs_config;
      rs_config.enable_stream(RS2_STREAM_INFRARED, 1, eye_width, output_height,
                              RS2_FORMAT_Y8, fps);
      rs_config.enable_stream(RS2_STREAM_INFRARED, 2, eye_width, output_height,
                              RS2_FORMAT_Y8, fps);
      pipeline.start(rs_config);
      std::cout << "Started D435i infrared stereo stream at " << eye_width
                << "x" << output_height << "@" << fps << " per eye"
                << std::endl;
      return true;
    } catch (const rs2::error &e) {
      std::cerr << "Failed to start D435i infrared stereo stream: "
                << e.what() << ". Falling back to duplicated color stream."
                << std::endl;
      color_duplicate_mode = true;
    }
  }

  try {
    rs2::config rs_config;
    rs_config.enable_stream(RS2_STREAM_COLOR, eye_width, output_height,
                            RS2_FORMAT_RGB8, fps);
    pipeline.start(rs_config);
    std::cout << "Started D435i color stream at " << eye_width << "x"
              << output_height << "@" << fps
              << " duplicated into both eyes" << std::endl;
    return true;
  } catch (const rs2::error &e) {
    std::cerr << "Failed to start D435i color stream: " << e.what()
              << std::endl;
  }

  return false;
}
#endif

GstFlowReturn on_new_sample(GstAppSink *sink, gpointer user_data) {
  GstSample *sample = gst_app_sink_pull_sample(sink);
  if (!sample)
    return GST_FLOW_ERROR;

  GstBuffer *buffer = gst_sample_get_buffer(sample);
  GstMapInfo map;
  if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
    const uint8_t *data = map.data;
    gsize size = map.size;

    if (send_enabled.load() && sender_ptr && sender_ptr->isConnected() &&
        data && size > 0) {
      try {
        std::vector<uint8_t> packet(4 + size);
        packet[0] = (size >> 24) & 0xFF;
        packet[1] = (size >> 16) & 0xFF;
        packet[2] = (size >> 8) & 0xFF;
        packet[3] = (size)&0xFF;
        std::copy(data, data + size, packet.begin() + 4);

        sender_ptr->sendData(packet);
      } catch (const TCPException &e) {
        std::cerr << "TCP error in on_new_sample: " << e.what() << std::endl;
        // Don't quit the whole program, just stop streaming
        streaming_active.store(false);
      } catch (const std::exception &e) {
        std::cerr << "Unexpected error in on_new_sample: " << e.what()
                  << std::endl;
        streaming_active.store(false);
      }
    }

    gst_buffer_unmap(buffer, &map);
  }

  if (buffer) {
    GstClockTime timestamp = GST_BUFFER_PTS(buffer);
    // std::cout << "Encoded frame at timestamp: "
    //           << GST_TIME_AS_MSECONDS(timestamp) << " ms" << std::endl;
  }

  gst_sample_unref(sample);
  return GST_FLOW_OK;
}

// Handler function implementations
void handleOpenCamera(const std::vector<uint8_t> &data) {
  std::cout << "Handling OPEN_CAMERA command" << std::endl;

  try {
    // Parse the camera configuration data
    CameraRequestData cameraConfig =
        CameraRequestDeserializer::deserialize(data);

    std::cout << "Camera config - Width: " << cameraConfig.width
              << ", Height: " << cameraConfig.height
              << ", FPS: " << cameraConfig.fps
              << ", Bitrate: " << cameraConfig.bitrate
              << ", IP: " << cameraConfig.ip << ", Port: " << cameraConfig.port
              << ", type: " << cameraConfig.camera << std::endl;
    // Do nothing if this binary was not built with the requested backend.
    if (!isSupportedCamera(cameraConfig.camera)) {
      std::cout << "Unsupported camera type: " << cameraConfig.camera
                << ". Built backends: " << supportedCameraNames() << "."
                << std::endl;
      return;
    }

    // Store the camera configuration globally
    {
      std::lock_guard<std::mutex> lock(config_mutex);
      current_camera_config = cameraConfig;
    }

    // Set the global sender connection parameters from config
    send_to_server = cameraConfig.ip;
    send_to_port = cameraConfig.port;

    std::cout << "Updated sender target to " << send_to_server << ":"
              << send_to_port << std::endl;

    // Start the streaming thread which will use the updated config
    startStreamingThread();

  } catch (const std::exception &e) {
    std::cerr << "Failed to parse camera config: " << e.what() << std::endl;
    // Start with default configuration only if we have valid defaults
    if (!send_to_server.empty() && send_to_port > 0) {
      startStreamingThread();
    } else {
      std::cerr
          << "No valid server configuration available, cannot start streaming"
          << std::endl;
    }
  }
}

void handleCloseCamera(const std::vector<uint8_t> &data) {
  (void)data;
  std::cout << "Handling CLOSE_CAMERA command" << std::endl;
  stopStreamingThread();
}

void startStreamingThread() {
  std::lock_guard<std::mutex> lock(streaming_mutex);
  if (streaming_thread && streaming_thread->joinable()) {
    std::cout << "Streaming thread already running" << std::endl;
    return;
  }

  streaming_active.store(true);
  streaming_thread = make_unique_helper<std::thread>(streamingThreadFunction);
  std::cout << "Started streaming thread" << std::endl;
}

void stopStreamingThread() {
  std::lock_guard<std::mutex> lock(streaming_mutex);

  streaming_active.store(false);
  encoding_enabled.store(false);
  send_enabled.store(false);

  // Disconnect sender if connected
  if (sender_ptr && sender_ptr->isConnected()) {
    sender_ptr->disconnect();
  }
  sender_ptr = nullptr;

  // Wait for streaming thread to finish
  if (streaming_thread && streaming_thread->joinable()) {
    streaming_cv.notify_all();
    streaming_thread->join();
    streaming_thread = nullptr;
    std::cout << "Stopped streaming thread" << std::endl;
  }
}

// Pipeline configuration functions
std::string buildPipelineString(const CameraRequestData &config,
                                bool preview_enabled) {
  std::string pipeline_str = "appsrc name=mysource is-live=true format=time ";

  // Use configuration parameters for caps
  pipeline_str +=
      "caps=video/x-raw,format=BGRA,width=" + std::to_string(config.width) +
      ",height=" + std::to_string(config.height) +
      ",framerate=" + std::to_string(config.fps) + "/1 ! ";

  pipeline_str += "videoconvert ! nvvidconv ! "
                  "video/x-raw(memory:NVMM),format=NV12 ! tee name=t ";

  // Configure encoder based on settings
  std::string encoder = config.enableMvHevc ? "nvv4l2h265enc" : "nvv4l2h264enc";
  std::string parser = config.enableMvHevc ? "h265parse" : "h264parse";

  pipeline_str +=
      "t. ! queue ! " + encoder + " maxperf-enable=1 insert-sps-pps=true ";
  pipeline_str +=
      "idrinterval=15 bitrate=" + std::to_string(config.bitrate) + " ! ";
  pipeline_str +=
      parser + " ! appsink name=mysink emit-signals=true sync=false ";

  if (preview_enabled) {
    pipeline_str +=
        "t. ! queue ! nvvidconv ! videoconvert ! autovideosink sync=false ";
  }

  return pipeline_str;
}

#if WITH_ZED
void updateZedConfiguration(sl::Camera &zed, const CameraRequestData &config) {
  (void)zed;
  // Map resolution
  sl::RESOLUTION resolution = sl::RESOLUTION::HD720; // default
  if (config.width == 1920 && config.height == 1080) {
    resolution = sl::RESOLUTION::HD1080;
  } else if (config.width == 1280 && config.height == 720) {
    resolution = sl::RESOLUTION::HD720;
  } else if (config.width == 2208 && config.height == 1242) {
    resolution = sl::RESOLUTION::HD2K;
  }
  (void)resolution;

  // Note: In a real implementation, you might need to restart the camera
  // with new parameters. For now, this is informational.
  std::cout << "Camera would be configured with:" << std::endl;
  std::cout << "  Resolution: " << config.width << "x" << config.height
            << std::endl;
  std::cout << "  FPS: " << config.fps << std::endl;
  std::cout << "  Bitrate: " << config.bitrate << std::endl;
  std::cout << "  HEVC: " << (config.enableMvHevc ? "enabled" : "disabled")
            << std::endl;
}
#endif

int main(int argc, char *argv[]) {
  gst_init(&argc, &argv);
  signal(SIGINT, handle_sigint);

  // Parse command line arguments
  bool preview_enabled_local = false;
  bool listen_enabled = false;
  bool send_enabled_mode = false;
  std::string listen_address = "";

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--preview") {
      preview_enabled_local = true;
    } else if (arg == "--listen" && i + 1 < argc) {
      listen_enabled = true;
      listen_address = argv[++i];
    } else if (arg == "--send") {
      send_enabled_mode = true;
    } else if (arg == "--server" && i + 1 < argc) {
      send_to_server = argv[++i];
    } else if (arg == "--port" && i + 1 < argc) {
      send_to_port = std::stoi(argv[++i]);
    } else if (arg == "--camera" && i + 1 < argc) {
      direct_camera_type = argv[++i];
    } else if (arg == "--groot-zmq" && i + 1 < argc) {
      groot_zmq_endpoint = argv[++i];
    } else if (arg == "--help") {
      std::cout << "Usage: " << argv[0] << " [options]\n";
      std::cout << "Options:\n";
      std::cout << "  --preview      Enable video preview\n";
      std::cout << "  --listen ADDR  Listen to control commands on address "
                   "(IP:PORT)\n";
      std::cout << "  --send         Send video stream directly to server\n";
      std::cout << "  --server IP    Server IP address\n";
      std::cout << "  --port PORT    Server port\n";
      std::cout << "  --camera TYPE  Direct-send camera type. Built backends: "
                << supportedCameraNames() << "\n";
      std::cout << "  --groot-zmq ENDPOINT  GR00T ZMQ camera endpoint "
                   "(default: tcp://127.0.0.1:5555)\n";
      std::cout << "  --help         Show this help message\n";
      std::cout << "Examples:\n";
      std::cout << "  " << argv[0]
                << " --listen 192.168.1.153:13579\n";
      std::cout << "  " << argv[0]
                << " --send --camera D435I --server 192.168.1.176 --port 12345\n";
      std::cout << "  " << argv[0]
                << " --send --camera GROOT_ZMQ --groot-zmq tcp://127.0.0.1:5555 "
                   "--server 192.168.1.176 --port 12345\n";
      return 0;
    }
  }

  if (!listen_enabled && !send_enabled_mode) {
    std::cerr << "Error: Either --listen or --send option is required"
              << std::endl;
    std::cerr << "Use --help to see usage options" << std::endl;
    return -1;
  }

  if (send_enabled_mode && (send_to_server.empty() || send_to_port == 0)) {
    std::cerr << "Error: --send mode requires both --server and --port options"
              << std::endl;
    std::cerr << "Use --help to see usage options" << std::endl;
    return -1;
  }

  if (send_enabled_mode && !isSupportedCamera(direct_camera_type)) {
    std::cerr << "Error: camera type '" << direct_camera_type
              << "' is not built into this binary. Built backends: "
              << supportedCameraNames() << "." << std::endl;
    return -1;
  }

  if (send_enabled_mode) {
    std::cout << "Starting direct video streaming to " << send_to_server << ":"
              << send_to_port << "..." << std::endl;

    // Set global preview flag
    preview_enabled.store(preview_enabled_local);

    // Set up default camera configuration for direct streaming
    {
      std::lock_guard<std::mutex> lock(config_mutex);
      applyDefaultCameraConfig(current_camera_config, direct_camera_type);
    }

    // Start streaming directly
    startStreamingThread();

    // Main thread waits for termination signal
    std::cout << "Streaming started. Press Ctrl+C to stop." << std::endl;

    while (!stop_requested.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  } else if (listen_enabled) {
    std::cout << "Starting threaded video streaming server..." << std::endl;

    // Set global preview flag
    preview_enabled.store(preview_enabled_local);

    // Start listening thread
    listen_thread =
        make_unique_helper<std::thread>(listenThreadFunction, listen_address);

    // Main thread waits for termination signal
    std::cout << "Server started. Press Ctrl+C to stop." << std::endl;

    while (!stop_requested.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // Stop listening thread
    if (listen_thread && listen_thread->joinable()) {
      listen_thread->join();
    }
  }

  std::cout << "Shutting down..." << std::endl;

  // Stop streaming thread first
  stopStreamingThread();

  std::cout << "All threads stopped. Exiting." << std::endl;
  return 0;
}

void streamingThreadFunction() {
  std::cout << "Streaming thread started" << std::endl;

  try {
    // Get camera configuration safely
    CameraRequestData config;
    {
      std::lock_guard<std::mutex> lock(config_mutex);
      config = current_camera_config;
    }

    if (!isSupportedCamera(config.camera)) {
      std::cerr << "Cannot stream unsupported camera type '" << config.camera
                << "'. Built backends: " << supportedCameraNames() << "."
                << std::endl;
      return;
    }

    // Initialize sender
    if (!initialize_sender()) {
      std::cerr << "Failed to initialize sender, streaming thread stopping"
                << std::endl;
      return;
    }

    // Enable streaming flags
    encoding_enabled.store(true);
    send_enabled.store(true);

    // Build GStreamer pipeline
    if (config.width <= 0 || config.height <= 0 || config.fps <= 0 ||
        config.bitrate <= 0) {
      applyDefaultCameraConfig(config, config.camera);
    }
    std::string pipeline_str =
        buildPipelineString(config, preview_enabled.load());
    std::cout << "Pipeline from command: " << pipeline_str << std::endl;

    // Launch pipeline
    GError *error = nullptr;
    GstElement *pipeline = gst_parse_launch(pipeline_str.c_str(), &error);
    if (!pipeline) {
      std::cerr << "Failed to create pipeline in streaming thread";
      if (error && error->message) {
        std::cerr << ": " << error->message;
      }
      std::cerr << std::endl;
      if (error) {
        g_clear_error(&error);
      }
      return;
    }

    // Bind appsrc/appsink
    GstElement *appsrc = gst_bin_get_by_name(GST_BIN(pipeline), "mysource");
    GstElement *appsink = gst_bin_get_by_name(GST_BIN(pipeline), "mysink");
    if (!appsrc || !appsink) {
      std::cerr << "Failed to bind GStreamer appsrc/appsink" << std::endl;
      if (appsrc) {
        gst_object_unref(appsrc);
      }
      if (appsink) {
        gst_object_unref(appsink);
      }
      gst_element_set_state(pipeline, GST_STATE_NULL);
      gst_object_unref(pipeline);
      return;
    }

    g_signal_connect(appsink, "new-sample", G_CALLBACK(on_new_sample), nullptr);
    gst_element_set_state(pipeline, GST_STATE_PLAYING);

    int frame_id = 0;
    std::cout << "Starting " << config.camera << " streaming loop..."
              << std::endl;

    if (isZedCamera(config.camera) && !shouldUseGrootZmqCamera(config.camera)) {
#if WITH_ZED
      sl::Camera zed;
      sl::InitParameters init_params;

      if (config.width == 1920 && config.height == 1080) {
        init_params.camera_resolution = sl::RESOLUTION::HD1080;
      } else if (config.width == 1280 && config.height == 720) {
        init_params.camera_resolution = sl::RESOLUTION::HD720;
      } else if (config.width == 2208 && config.height == 1242) {
        init_params.camera_resolution = sl::RESOLUTION::HD2K;
      } else {
        init_params.camera_resolution = sl::RESOLUTION::HD720;
      }
      init_params.camera_fps = config.fps > 0 ? config.fps : 60;

      if (zed.open(init_params) != sl::ERROR_CODE::SUCCESS) {
        std::cerr << "Failed to open ZED camera in streaming thread"
                  << std::endl;
      } else {
        sl::Mat zed_image;
        while (streaming_active.load() && !stop_requested.load()) {
          if (zed.grab() == sl::ERROR_CODE::SUCCESS) {
            zed.retrieveImage(zed_image, sl::VIEW::SIDE_BY_SIDE);
            cv::Mat cv_image = slMat2cvMat(zed_image);

            if (encoding_enabled.load() &&
                pushFrameToEncoder(appsrc, cv_image, frame_id, config.fps)) {
              frame_id++;
            }
          }
        }
        zed.close();
      }
#else
      std::cerr << "ZED support was not compiled into this binary" << std::endl;
#endif
    } else if (shouldUseGrootZmqCamera(config.camera)) {
#if WITH_GROOT_ZMQ
      std::cout << "Routing " << config.camera
                << " request to GR00T ZMQ bridge at " << groot_zmq_endpoint
                << std::endl;

      void *zmq_context = zmq_ctx_new();
      void *zmq_subscriber = nullptr;

      if (!zmq_context) {
        std::cerr << "Failed to create GR00T ZMQ context" << std::endl;
      } else {
        zmq_subscriber = zmq_socket(zmq_context, ZMQ_SUB);
      }

      if (!zmq_subscriber) {
        std::cerr << "Failed to create GR00T ZMQ subscriber" << std::endl;
      } else {
        int conflate = 1;
        int receive_timeout_ms = 1000;
        zmq_setsockopt(zmq_subscriber, ZMQ_SUBSCRIBE, "", 0);
        zmq_setsockopt(zmq_subscriber, ZMQ_CONFLATE, &conflate,
                       sizeof(conflate));
        zmq_setsockopt(zmq_subscriber, ZMQ_RCVTIMEO, &receive_timeout_ms,
                       sizeof(receive_timeout_ms));

        if (zmq_connect(zmq_subscriber, groot_zmq_endpoint.c_str()) != 0) {
          std::cerr << "Failed to connect to GR00T ZMQ endpoint "
                    << groot_zmq_endpoint << ": "
                    << zmq_strerror(zmq_errno()) << std::endl;
        } else {
          std::cout << "Connected to GR00T ZMQ camera stream at "
                    << groot_zmq_endpoint << std::endl;

          while (streaming_active.load() && !stop_requested.load()) {
            zmq_msg_t message;
            zmq_msg_init(&message);
            int received = zmq_msg_recv(&message, zmq_subscriber, 0);

            if (received < 0) {
              zmq_msg_close(&message);
              if (zmq_errno() == EAGAIN) {
                continue;
              }
              std::cerr << "GR00T ZMQ receive error: "
                        << zmq_strerror(zmq_errno()) << std::endl;
              break;
            }

            try {
              cv::Mat ego_view = decodeGrootZmqFrame(
                  static_cast<const uint8_t *>(zmq_msg_data(&message)),
                  zmq_msg_size(&message));
              cv::Mat side_by_side = makeDuplicatedSideBySideFrame(
                  ego_view, config.width, config.height);

              if (encoding_enabled.load() &&
                  pushFrameToEncoder(appsrc, side_by_side, frame_id,
                                     config.fps)) {
                frame_id++;
              }
            } catch (const std::exception &e) {
              std::cerr << "Failed to decode GR00T ZMQ frame: " << e.what()
                        << std::endl;
            }

            zmq_msg_close(&message);
          }
        }
      }

      if (zmq_subscriber) {
        zmq_close(zmq_subscriber);
      }
      if (zmq_context) {
        zmq_ctx_destroy(zmq_context);
      }
#else
      std::cerr << "GR00T ZMQ support was not compiled into this binary"
                << std::endl;
#endif
    } else if (isD435iCamera(config.camera)) {
#if WITH_REALSENSE
      rs2::pipeline rs_pipeline;
      bool color_duplicate_mode = false;

      if (!startRealSensePipeline(rs_pipeline, config, color_duplicate_mode)) {
        std::cerr << "Failed to open D435i camera in streaming thread"
                  << std::endl;
      } else {
        while (streaming_active.load() && !stop_requested.load()) {
          rs2::frameset frames;
          if (!rs_pipeline.poll_for_frames(&frames)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
          }

          cv::Mat side_by_side;
          if (color_duplicate_mode) {
            rs2::video_frame color = frames.get_color_frame();
            if (!color) {
              continue;
            }
            cv::Mat color_bgra = realSenseFrameToBgra(color);
            side_by_side =
                makeSideBySideFrame(color_bgra, color_bgra, config.width,
                                    config.height);
          } else {
            rs2::video_frame left = frames.get_infrared_frame(1);
            rs2::video_frame right = frames.get_infrared_frame(2);
            if (!left || !right) {
              continue;
            }
            cv::Mat left_bgra = realSenseFrameToBgra(left);
            cv::Mat right_bgra = realSenseFrameToBgra(right);
            side_by_side =
                makeSideBySideFrame(left_bgra, right_bgra, config.width,
                                    config.height);
          }

          if (encoding_enabled.load() &&
              pushFrameToEncoder(appsrc, side_by_side, frame_id, config.fps)) {
            frame_id++;
          }
        }
        rs_pipeline.stop();
      }
#else
      std::cerr << "RealSense support was not compiled into this binary"
                << std::endl;
#endif
    }

    std::cout << "Streaming loop ended, cleaning up..." << std::endl;

    // Clean shutdown
    gst_app_src_end_of_stream(GST_APP_SRC(appsrc));
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(appsrc);
    gst_object_unref(appsink);
    gst_object_unref(pipeline);

  } catch (const std::exception &e) {
    std::cerr << "Streaming thread error: " << e.what() << std::endl;
  }

  std::cout << "Streaming thread finished" << std::endl;
}
