// SPDX-License-Identifier: GPL-3.0-or-later
//
// PipeWire -> AAudio bridge (v0.2, spec section 6.3).
//
// Guest side: parch-audio-forwarder captures the monitor of the
// virtual PipeWire sink "tryparch" as 48 kHz stereo s16le PCM and
// streams it to $XDG_RUNTIME_DIR/audio.sock.  This native side
// listens on <runtime>/audio.sock, accepts the forwarder, and feeds
// the PCM into a low-latency AAudio output stream.  Audio focus is
// handled in Kotlin (AudioBridge), which calls nativePause/Resume.
#include <jni.h>

#include <aaudio/AAudio.h>
#include <android/log.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define LOG_TAG "tryparch-audio"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
constexpr int kFrameBytes = kChannels * 2;  // s16le stereo

std::mutex g_mutex;
std::thread g_thread;
std::atomic<bool> g_running{false};
std::atomic<bool> g_paused{false};
int g_listen_fd = -1;
int g_client_fd = -1;
AAudioStream* g_stream = nullptr;

bool OpenStreamLocked() {
  if (g_stream != nullptr) return true;
  AAudioStreamBuilder* builder = nullptr;
  if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK) return false;
  AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
  AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setSampleRate(builder, kSampleRate);
  AAudioStreamBuilder_setChannelCount(builder, kChannels);
  AAudioStreamBuilder_setPerformanceMode(
      builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
  AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_MEDIA);
  AAudioStreamBuilder_setContentType(builder, AAUDIO_CONTENT_TYPE_MUSIC);
  const aaudio_result_t result = AAudioStreamBuilder_openStream(builder, &g_stream);
  AAudioStreamBuilder_delete(builder);
  if (result != AAUDIO_OK) {
    LOGE("AAudio openStream failed: %s", AAudio_convertResultToText(result));
    g_stream = nullptr;
    return false;
  }
  AAudioStream_requestStart(g_stream);
  LOGI("AAudio stream open: %d Hz, %d ch, burst=%d frames", kSampleRate,
       kChannels, AAudioStream_getFramesPerBurst(g_stream));
  return true;
}

void CloseStreamLocked() {
  if (g_stream == nullptr) return;
  AAudioStream_requestStop(g_stream);
  AAudioStream_close(g_stream);
  g_stream = nullptr;
}

// Write all PCM, reopening the stream once on disconnect (route
// change, e.g. Bluetooth headset connect).
bool WritePcm(const uint8_t* data, size_t length) {
  size_t frames = length / kFrameBytes;
  const uint8_t* cursor = data;
  while (frames > 0 && g_running) {
    if (g_paused) {
      // Drain silently while audio focus is lost (incoming call):
      // guest apps keep playing into the void instead of stalling.
      return true;
    }
    AAudioStream* stream = nullptr;
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      if (!OpenStreamLocked()) return false;
      stream = g_stream;
    }
    const aaudio_result_t written = AAudioStream_write(
        stream, cursor, static_cast<int32_t>(frames), 100 * 1000 * 1000);
    if (written < 0) {
      LOGE("AAudio write failed: %s", AAudio_convertResultToText(written));
      std::lock_guard<std::mutex> lock(g_mutex);
      CloseStreamLocked();
      if (written == AAUDIO_ERROR_DISCONNECTED) continue;
      return false;
    }
    cursor += static_cast<size_t>(written) * kFrameBytes;
    frames -= static_cast<size_t>(written);
  }
  return true;
}

// Create the listening socket synchronously in nativeStart so a
// nativeStop that races thread startup can always shutdown() it and
// wake accept(); otherwise join() could block forever.
int CreateListenSocket(const std::string& socket_path) {
  unlink(socket_path.c_str());
  const int listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listen_fd < 0) {
    LOGE("audio socket() failed: %s", std::strerror(errno));
    return -1;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (socket_path.size() >= sizeof(addr.sun_path)) {
    LOGE("audio socket path too long: %s", socket_path.c_str());
    close(listen_fd);
    return -1;
  }
  std::strncpy(addr.sun_path, socket_path.c_str(), sizeof(addr.sun_path) - 1);
  if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      listen(listen_fd, 1) != 0) {
    LOGE("audio bind/listen failed: %s", std::strerror(errno));
    close(listen_fd);
    return -1;
  }
  return listen_fd;
}

void AudioLoop(std::string socket_path, int listen_fd) {
  LOGI("audio bridge listening on %s", socket_path.c_str());

  uint8_t buffer[48000 * kFrameBytes / 50];  // ~20 ms
  size_t carry = 0;  // partial frame bytes at buffer start
  while (g_running) {
    const int client = accept(listen_fd, nullptr, nullptr);
    if (client < 0) {
      if (g_running) LOGE("audio accept failed: %s", std::strerror(errno));
      break;
    }
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      g_client_fd = client;
    }
    LOGI("guest audio forwarder connected");
    carry = 0;
    while (g_running) {
      const ssize_t read =
          ::read(client, buffer + carry, sizeof(buffer) - carry);
      if (read <= 0) break;
      const size_t total = carry + static_cast<size_t>(read);
      const size_t whole = total - (total % kFrameBytes);
      if (whole > 0 && !WritePcm(buffer, whole)) break;
      carry = total - whole;
      if (carry > 0) std::memmove(buffer, buffer + whole, carry);
    }
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      if (g_client_fd == client) g_client_fd = -1;
    }
    close(client);
    LOGI("guest audio forwarder disconnected");
  }
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_listen_fd == listen_fd) g_listen_fd = -1;
    CloseStreamLocked();
  }
  close(listen_fd);
  unlink(socket_path.c_str());
}

std::string JStringToStd(JNIEnv* env, jstring value) {
  if (value == nullptr) return {};
  const char* chars = env->GetStringUTFChars(value, nullptr);
  if (chars == nullptr) return {};
  std::string result(chars);
  env->ReleaseStringUTFChars(value, chars);
  return result;
}

}  // namespace

extern "C" {

// AudioBridge.nativeStart(String runtimeDir): Boolean
JNIEXPORT jboolean JNICALL
Java_com_parchlinux_tryparch_AudioBridge_nativeStart(
    JNIEnv* env, jclass /*clazz*/, jstring runtime_dir) {
  const std::string runtime = JStringToStd(env, runtime_dir);
  const std::string socket_path = runtime + "/audio.sock";
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_running) return JNI_TRUE;
  const int listen_fd = CreateListenSocket(socket_path);
  if (listen_fd < 0) return JNI_FALSE;
  g_listen_fd = listen_fd;
  g_running = true;
  g_paused = false;
  g_thread = std::thread(AudioLoop, socket_path, listen_fd);
  return JNI_TRUE;
}

// AudioBridge.nativeStop()
JNIEXPORT void JNICALL Java_com_parchlinux_tryparch_AudioBridge_nativeStop(
    JNIEnv* /*env*/, jclass /*clazz*/) {
  std::thread thread;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_running.exchange(false)) return;
    if (g_client_fd >= 0) shutdown(g_client_fd, SHUT_RDWR);
    if (g_listen_fd >= 0) shutdown(g_listen_fd, SHUT_RDWR);
    thread = std::move(g_thread);
  }
  if (thread.joinable()) thread.join();
}

// AudioBridge.nativeSetPaused(boolean)
JNIEXPORT void JNICALL
Java_com_parchlinux_tryparch_AudioBridge_nativeSetPaused(
    JNIEnv* /*env*/, jclass /*clazz*/, jboolean paused) {
  g_paused = paused == JNI_TRUE;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_stream != nullptr) {
    if (g_paused) {
      AAudioStream_requestPause(g_stream);
      AAudioStream_requestFlush(g_stream);
    } else {
      AAudioStream_requestStart(g_stream);
    }
  }
}

}  // extern "C"
