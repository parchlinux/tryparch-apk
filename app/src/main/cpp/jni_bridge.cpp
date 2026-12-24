// SPDX-License-Identifier: GPL-3.0-or-later
//
// JNI bridge between the Kotlin host (MainActivity / TryParchService /
// NativeZstd) and the native Wayland host + parch-shim session process.
//
// Session spawn model (chosen here, documented in docs/ANDROID.md):
// native code fork/execs the shim from nativeLibraryDir as
//   libparch-shim.so --rootfs <files/r> --runtime-dir <files/run>
//       --preload /usr/lib/parch/libparch_exec_preload.so
//       -- /usr/local/bin/parch-session-init
// in its own session/process group, so shutdown is a group SIGTERM.
// The Wayland host socket (wayland-host) is bound in <files/run> before
// the shim starts; parch-shim maps guest /run/user/1000/* AF_UNIX paths
// onto that directory.

#include <jni.h>

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "android_presenter.h"
#include "parch/wayland_host.h"

#ifdef TRYPARCH_HAVE_ZSTD
#include <zstd.h>
#endif

#define LOG_TAG "tryparch-jni"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

JavaVM* g_vm = nullptr;
std::mutex g_mutex;
std::unique_ptr<parch::host::WaylandHost> g_host;
parch::android::AndroidPresenter g_presenter;
pid_t g_session_pid = -1;
int g_session_exit_status = -1;  // waitpid status of last exited session
pid_t g_gpu_pid = -1;
int g_top_inset_px = 0;  // panel pixels
int g_panel_width = 0;
int g_panel_height = 0;
int g_width = 0;   // render pixels (<= panel in performance mode)
int g_height = 0;
double g_scale = 1.0;  // render scale (fractional in performance mode)
int g_max_fps = 60;
bool g_performance_mode = true;
std::string g_runtime_dir;

// Derive render geometry from panel geometry.  Performance mode
// renders at 75% linear resolution (56% of the pixels) with a
// proportionally smaller output scale, so the logical size Phosh
// sees is unchanged and SurfaceFlinger upscales the result.  Frame
// pacing caps at 60 fps in performance mode, 90 fps otherwise, and
// never above the panel refresh rate.
void ComputeGeometryLocked(int panel_width, int panel_height, int panel_scale,
                           bool performance_mode, int refresh_rate_hz) {
  g_panel_width = panel_width;
  g_panel_height = panel_height;
  g_performance_mode = performance_mode;
  const double factor = performance_mode ? 0.75 : 1.0;
  auto scaled_even = [factor](int value) {
    const int scaled = static_cast<int>(std::lround(value * factor));
    return std::max(2, scaled & ~1);
  };
  g_width = scaled_even(panel_width);
  g_height = scaled_even(panel_height);
  g_scale = std::max(0.25, panel_scale * factor);
  const int refresh = refresh_rate_hz > 0 ? refresh_rate_hz : 60;
  g_max_fps = std::min(refresh, performance_mode ? 60 : 90);
  LOGI("geometry panel=%dx%d scale=%d render=%dx%d scale=%.3f "
       "max_fps=%d performance_mode=%d",
       panel_width, panel_height, panel_scale, g_width, g_height, g_scale,
       g_max_fps, performance_mode ? 1 : 0);
}

std::string FormatScale(double scale) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.3f", scale);
  std::string out(buf);
  while (!out.empty() && out.back() == '0') out.pop_back();
  if (!out.empty() && out.back() == '.') out.pop_back();
  return out;
}

int RenderTopInsetPxLocked() {
  if (g_panel_height <= 0) return g_top_inset_px;
  return static_cast<int>(std::lround(
      g_top_inset_px * static_cast<double>(g_height) / g_panel_height));
}

std::string JStringToStd(JNIEnv* env, jstring value) {
  if (value == nullptr) return {};
  const char* chars = env->GetStringUTFChars(value, nullptr);
  if (chars == nullptr) return {};
  std::string result(chars);
  env->ReleaseStringUTFChars(value, chars);
  return result;
}

bool SessionRunningLocked() {
  if (g_session_pid <= 0) return false;
  int status = 0;
  const pid_t result = waitpid(g_session_pid, &status, WNOHANG);
  if (result == g_session_pid) {
    LOGI("parch-shim session exited, status=%d", status);
    g_session_exit_status = status;
    g_session_pid = -1;
    return false;
  }
  return true;
}

// Caller must hold g_mutex. Builds argv/envp before fork(); the child
// only calls async-signal-safe functions before execle().
pid_t SpawnSessionLocked(const std::string& runtime_dir,
                         const std::string& rootfs_dir,
                         const std::string& shim_path) {
  const std::string log_path = runtime_dir + "/session.log";
  const std::vector<std::string> env_strings = {
      "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
      "HOME=/home/parch",
      "USER=parch",
      "LOGNAME=parch",
      "LANG=C.UTF-8",
      "TERM=xterm-256color",
      // Guest-visible runtime dir; parch-shim maps its AF_UNIX sockets
      // onto TRYPARCH_RUNTIME_DIR on the host side.
      "XDG_RUNTIME_DIR=/run/user/1000",
      "WAYLAND_DISPLAY=wayland-host",
      "WLR_BACKENDS=wayland",
      "WLR_NO_HARDWARE_CURSORS=1",
      "TRYPARCH_RUNTIME_DIR=" + runtime_dir,
      "TRYPARCH_ROOTFS=" + rootfs_dir,
      "PARCH_TOP_INSET_PX=" + std::to_string(RenderTopInsetPxLocked()),
      // Render geometry: parch-session-init writes it into phoc.ini
      // ([output:WL-1] mode/scale); the wlroots Wayland backend
      // otherwise defaults to 1280x720 regardless of configure size.
      "TRYPARCH_WIDTH=" + std::to_string(g_width),
      "TRYPARCH_HEIGHT=" + std::to_string(g_height),
      "TRYPARCH_SCALE=" + FormatScale(g_scale),
  };
  std::vector<char*> envp;
  envp.reserve(env_strings.size() + 1);
  for (const auto& entry : env_strings) {
    envp.push_back(const_cast<char*>(entry.c_str()));
  }
  envp.push_back(nullptr);

  // Shared folder: <files>/shared (sibling of the rootfs) mapped to
  // /home/parch/Shared in the guest by parch-shim.
  std::string shared_dir = rootfs_dir;
  const size_t rootfs_slash = shared_dir.find_last_of('/');
  if (rootfs_slash != std::string::npos) {
    shared_dir = shared_dir.substr(0, rootfs_slash) + "/shared";
  }
  const std::vector<std::string> argv_strings = {
      shim_path,
      "--rootfs", rootfs_dir,
      "--runtime-dir", runtime_dir,
      "--shared-dir", shared_dir,
      "--preload", "/usr/lib/parch/libparch_exec_preload.so",
      "--", "/usr/local/bin/parch-session-init",
  };
  std::vector<char*> argv;
  for (const auto& entry : argv_strings) {
    argv.push_back(const_cast<char*>(entry.c_str()));
  }
  argv.push_back(nullptr);

  // Session header in the log so the boot overlay's log tail shows
  // where this attempt began (the file is append-only across runs).
  if (const int fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
      fd >= 0) {
    const char header[] = "\n=== tryparch session start ===\n";
    const ssize_t ignored = write(fd, header, sizeof(header) - 1);
    (void)ignored;
    close(fd);
  }
  const pid_t pid = fork();
  if (pid < 0) {
    LOGE("fork for parch-shim failed: %s", std::strerror(errno));
    return -1;
  }
  if (pid == 0) {
    setsid();
    const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (log_fd >= 0) {
      dup2(log_fd, STDOUT_FILENO);
      dup2(log_fd, STDERR_FILENO);
      if (log_fd > STDERR_FILENO) close(log_fd);
    }
    const int null_fd = open("/dev/null", O_RDONLY);
    if (null_fd >= 0) {
      dup2(null_fd, STDIN_FILENO);
      if (null_fd > STDERR_FILENO) close(null_fd);
    }
    chdir(rootfs_dir.c_str());
    execve(shim_path.c_str(), argv.data(), envp.data());
    // stderr is session.log: never die silently with a bare 127.
    dprintf(STDERR_FILENO, "tryparch: execve(%s) failed: %s\n",
            shim_path.c_str(), std::strerror(errno));
    _exit(127);
  }
  LOGI("spawned parch-shim session pid=%d", static_cast<int>(pid));
  return pid;
}

// Caller must hold g_mutex.  Start the Venus GPU host
// (virgl_test_server --venus, built from virglrenderer with
// -Dvenus=true -Dvulkan-dload=true; see gpu-host/README.md) when it
// is packaged in nativeLibraryDir.  It listens on
// <runtime>/venus.sock; parch-session-init points guest Mesa
// (Zink over Venus, VN_DEBUG=vtest) at it.  Absent binary = software
// rendering, exactly as v0.1.
void StartGpuHostLocked(const std::string& runtime_dir,
                        const std::string& shim_path) {
  if (g_gpu_pid > 0) return;
  const size_t slash = shim_path.find_last_of('/');
  const std::string lib_dir =
      slash == std::string::npos ? "." : shim_path.substr(0, slash);
  const std::string server = lib_dir + "/libvirgl_test_server.so";
  const std::string render_server = lib_dir + "/libvirgl_render_server.so";
  if (access(server.c_str(), X_OK) != 0 ||
      access(render_server.c_str(), X_OK) != 0) {
    // Should not happen in release builds: the workflow fails if
    // either binary is missing from the APK. Software rendering is
    // the fallback, and it must be obvious in the log.
    LOGE("Venus GPU host NOT packaged (server=%s render_server=%s); "
         "falling back to SOFTWARE rendering",
         server.c_str(), render_server.c_str());
    return;
  }
  const std::string socket_path = runtime_dir + "/venus.sock";
  unlink(socket_path.c_str());
  const std::string log_path = runtime_dir + "/gpu-host.log";
  const pid_t pid = fork();
  if (pid < 0) {
    LOGE("fork for Venus GPU host failed: %s", std::strerror(errno));
    return;
  }
  if (pid == 0) {
    setsid();
    const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (log_fd >= 0) {
      dup2(log_fd, STDOUT_FILENO);
      dup2(log_fd, STDERR_FILENO);
      if (log_fd > STDERR_FILENO) close(log_fd);
    }
    const int null_fd = open("/dev/null", O_RDONLY);
    if (null_fd >= 0) {
      dup2(null_fd, STDIN_FILENO);
      if (null_fd > STDERR_FILENO) close(null_fd);
    }
    setenv("RENDER_SERVER_EXEC_PATH", render_server.c_str(), 1);
    execl(server.c_str(), server.c_str(), "--venus", "--socket-path",
          socket_path.c_str(), static_cast<char*>(nullptr));
    dprintf(STDERR_FILENO, "tryparch: exec of Venus GPU host %s failed: %s\n",
            server.c_str(), std::strerror(errno));
    _exit(127);
  }
  g_gpu_pid = pid;
  // Wait briefly for the socket so session-init sees venus.sock and
  // selects Zink/GLES2 instead of Pixman.
  for (int i = 0; i < 40; ++i) {
    if (access(socket_path.c_str(), F_OK) == 0) break;
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) {
      LOGE("Venus GPU host exited early, status=%d (see gpu-host.log)", status);
      g_gpu_pid = -1;
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (access(socket_path.c_str(), F_OK) != 0) {
    LOGE("Venus GPU host pid=%d did not create %s within 2s; guest "
         "will software-render (see gpu-host.log)",
         static_cast<int>(pid), socket_path.c_str());
    return;
  }
  LOGI("Venus GPU host pid=%d socket=%s (GPU rendering via Zink)",
       static_cast<int>(pid), socket_path.c_str());
}

void StopGpuHostLocked() {
  if (g_gpu_pid <= 0) return;
  const pid_t pid = g_gpu_pid;
  g_gpu_pid = -1;
  if (kill(-pid, SIGTERM) != 0) kill(pid, SIGTERM);
  for (int i = 0; i < 20; ++i) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (kill(-pid, SIGKILL) != 0) kill(pid, SIGKILL);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
}

// Caller must hold g_mutex. SIGTERM the session process group, then
// SIGKILL after a grace period. Reaps the shim process.
void StopSessionLocked() {
  if (g_session_pid <= 0) return;
  const pid_t pid = g_session_pid;
  g_session_pid = -1;

  // Negative pid = whole process group (child called setsid()).
  if (kill(-pid, SIGTERM) != 0) kill(pid, SIGTERM);

  for (int i = 0; i < 50; ++i) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  LOGE("session did not exit on SIGTERM; sending SIGKILL");
  if (kill(-pid, SIGKILL) != 0) kill(pid, SIGKILL);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
}

}  // namespace

extern "C" {

// MainActivity.nativeStart(String, String, String, int, int, int, int,
// boolean, int): Boolean.  width/height/scale are panel geometry;
// performance_mode + refresh_rate_hz derive the render geometry.
JNIEXPORT jboolean JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeStart(
    JNIEnv* env, jclass /*clazz*/, jstring runtime_dir, jstring rootfs_dir,
    jstring shim_path, jint width, jint height, jint scale,
    jint top_inset_px, jboolean performance_mode, jint refresh_rate_hz) {
  const std::string runtime = JStringToStd(env, runtime_dir);
  const std::string rootfs = JStringToStd(env, rootfs_dir);
  const std::string shim = JStringToStd(env, shim_path);

  std::lock_guard<std::mutex> lock(g_mutex);
  g_top_inset_px = top_inset_px;
  ComputeGeometryLocked(width, height, scale, performance_mode == JNI_TRUE,
                        refresh_rate_hz);
  g_runtime_dir = runtime;

  if (g_host != nullptr && SessionRunningLocked()) {
    g_host->set_surface_size(g_width, g_height, g_scale, g_max_fps);
    return JNI_TRUE;
  }

  if (g_host == nullptr) {
    parch::host::Config config;
    config.width = g_width;
    config.height = g_height;
    config.scale = g_scale;
    config.max_fps = g_max_fps;
    config.runtime_dir = runtime;
    config.socket_name = "wayland-host";
    config.on_frame = [](const parch::host::Frame& frame) {
      g_presenter.on_frame(frame);
    };
    config.on_clipboard_text = [](const std::string& text) {
      // Guest selection -> Android clipboard via MainActivity.
      if (g_vm == nullptr) return;
      JNIEnv* env = nullptr;
      bool attached = false;
      if (g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) !=
          JNI_OK) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
      }
      jclass clazz = env->FindClass("com/parchlinux/tryparch/MainActivity");
      if (clazz != nullptr) {
        jmethodID method = env->GetStaticMethodID(
            clazz, "onGuestClipboard", "(Ljava/lang/String;)V");
        if (method != nullptr) {
          jstring value = env->NewStringUTF(text.c_str());
          env->CallStaticVoidMethod(clazz, method, value);
          env->DeleteLocalRef(value);
        }
        env->DeleteLocalRef(clazz);
      }
      if (env->ExceptionCheck()) env->ExceptionClear();
      if (attached) g_vm->DetachCurrentThread();
    };
    g_host = std::make_unique<parch::host::WaylandHost>(std::move(config));
    if (!g_host->start()) {
      LOGE("WaylandHost failed to start (runtime_dir=%s)", runtime.c_str());
      g_host.reset();
      return JNI_FALSE;
    }
  } else {
    g_host->set_surface_size(g_width, g_height, g_scale, g_max_fps);
  }

  StartGpuHostLocked(runtime, shim);
  g_session_exit_status = -1;
  g_session_pid = SpawnSessionLocked(runtime, rootfs, shim);
  if (g_session_pid <= 0) {
    StopGpuHostLocked();
    g_host->stop();
    g_host.reset();
    return JNI_FALSE;
  }
  // Grace check: an exec failure or an immediate seccomp refusal
  // kills the shim within milliseconds. Report that as a failed
  // start (session.log has the reason) instead of "running" forever
  // behind a black surface.
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  if (!SessionRunningLocked()) {
    LOGE("parch-shim exited immediately, status=%d (see session.log)",
         g_session_exit_status);
    StopGpuHostLocked();
    g_host->stop();
    g_host.reset();
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

// MainActivity.nativeStop()
JNIEXPORT void JNICALL Java_com_parchlinux_tryparch_MainActivity_nativeStop(
    JNIEnv* /*env*/, jclass /*clazz*/) {
  std::lock_guard<std::mutex> lock(g_mutex);
  StopSessionLocked();
  StopGpuHostLocked();
  if (g_host != nullptr) {
    g_host->stop();
    g_host.reset();
  }
}

// MainActivity.nativeSetSurface(Surface?, int, int, int, boolean, int)
JNIEXPORT void JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeSetSurface(
    JNIEnv* env, jclass /*clazz*/, jobject surface, jint width, jint height,
    jint scale, jboolean performance_mode, jint refresh_rate_hz) {
  ANativeWindow* window = nullptr;
  if (surface != nullptr) {
    window = ANativeWindow_fromSurface(env, surface);
  }
  g_presenter.set_window(window);
  if (window != nullptr) {
    // set_window took its own reference.
    ANativeWindow_release(window);
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  if (width > 0 && height > 0) {
    ComputeGeometryLocked(width, height, scale,
                          performance_mode == JNI_TRUE, refresh_rate_hz);
    if (g_host != nullptr) {
      g_host->set_surface_size(g_width, g_height, g_scale, g_max_fps);
    }
  }
}

// MainActivity.nativeSetTopInset(int)
// Stored and passed to the *next* session spawn as PARCH_TOP_INSET_PX;
// a running Phosh session is not reconfigured live in v0.1.
JNIEXPORT void JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeSetTopInset(
    JNIEnv* /*env*/, jclass /*clazz*/, jint top_inset_px) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_top_inset_px = top_inset_px;
}

// MainActivity.nativeVsync(long): Choreographer frame time (ns,
// CLOCK_MONOTONIC).  Phase-aligns host frame-callback pacing.
JNIEXPORT void JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeVsync(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong frame_time_ns) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_host == nullptr || frame_time_ns <= 0) return;
  g_host->notify_vsync(static_cast<uint64_t>(frame_time_ns));
}

// MainActivity.nativeSetClipboard(String): Android clipboard -> guest.
JNIEXPORT void JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeSetClipboard(
    JNIEnv* env, jclass /*clazz*/, jstring text) {
  const std::string value = JStringToStd(env, text);
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_host != nullptr) g_host->set_clipboard_text(value);
}

// MainActivity.nativeDispatchTouch(int, int, float, float, long)
JNIEXPORT void JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeDispatchTouch(
    JNIEnv* /*env*/, jclass /*clazz*/, jint action, jint pointer_id, jfloat x,
    jfloat y, jlong time_ms) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_host == nullptr) return;
  // Touch arrives in panel pixels; the host works in render pixels.
  const float render_x =
      g_panel_width > 0 ? x * g_width / g_panel_width : x;
  const float render_y =
      g_panel_height > 0 ? y * g_height / g_panel_height : y;
  g_host->dispatch_touch(action, pointer_id, render_x, render_y,
                         static_cast<uint32_t>(time_ms));
}

// MainActivity.nativeDispatchPointer(float, float, int, boolean, long)
// External mouse/stylus: panel pixels, evdev BTN_* button or 0.
JNIEXPORT void JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeDispatchPointer(
    JNIEnv* /*env*/, jclass /*clazz*/, jfloat x, jfloat y, jint button,
    jboolean pressed, jlong time_ms) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_host == nullptr) return;
  const float render_x = g_panel_width > 0 ? x * g_width / g_panel_width : x;
  const float render_y =
      g_panel_height > 0 ? y * g_height / g_panel_height : y;
  g_host->dispatch_pointer(render_x, render_y, button, pressed == JNI_TRUE,
                           static_cast<uint32_t>(time_ms));
}

// MainActivity.nativeDispatchScroll(float, float, long)
JNIEXPORT void JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeDispatchScroll(
    JNIEnv* /*env*/, jclass /*clazz*/, jfloat horizontal, jfloat vertical,
    jlong time_ms) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_host == nullptr) return;
  g_host->dispatch_pointer_axis(horizontal, vertical,
                                static_cast<uint32_t>(time_ms));
}

// MainActivity.nativeDispatchKey(int, boolean, long)
JNIEXPORT void JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeDispatchKey(
    JNIEnv* /*env*/, jclass /*clazz*/, jint linux_keycode, jboolean pressed,
    jlong time_ms) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_host == nullptr) return;
  g_host->dispatch_key(linux_keycode, pressed == JNI_TRUE,
                       static_cast<uint32_t>(time_ms));
}

// MainActivity.nativeSessionPid(): int
JNIEXPORT jint JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeSessionPid(
    JNIEnv* /*env*/, jclass /*clazz*/) {
  std::lock_guard<std::mutex> lock(g_mutex);
  return SessionRunningLocked() ? static_cast<jint>(g_session_pid) : -1;
}

// MainActivity.nativeStopSession()
JNIEXPORT void JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeStopSession(
    JNIEnv* /*env*/, jclass /*clazz*/) {
  std::lock_guard<std::mutex> lock(g_mutex);
  StopSessionLocked();
}

// MainActivity.nativeFramesPosted(): long
JNIEXPORT jlong JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeFramesPosted(
    JNIEnv* /*env*/, jclass /*clazz*/) {
  return static_cast<jlong>(g_presenter.frames_posted());
}

// MainActivity.nativeSessionExitStatus(): int
// waitpid status of the last exited session, or -1 if none/running.
JNIEXPORT jint JNICALL
Java_com_parchlinux_tryparch_MainActivity_nativeSessionExitStatus(
    JNIEnv* /*env*/, jclass /*clazz*/) {
  std::lock_guard<std::mutex> lock(g_mutex);
  SessionRunningLocked();  // reap + record status if it just exited
  return g_session_exit_status;
}

// NativeZstd.nativeDecompressFile(String, String): Boolean
// Real streaming decompression when libzstd was linked at build time
// (TRYPARCH_ZSTD_PREBUILT_DIR); otherwise returns false and the Kotlin
// caller surfaces a clear "no libzstd in this build" error.
JNIEXPORT jboolean JNICALL
Java_com_parchlinux_tryparch_NativeZstd_nativeDecompressFile(
    JNIEnv* env, jclass /*clazz*/, jstring input_path, jstring output_path) {
  const std::string input = JStringToStd(env, input_path);
  const std::string output = JStringToStd(env, output_path);
#ifdef TRYPARCH_HAVE_ZSTD
  FILE* in = std::fopen(input.c_str(), "rb");
  if (in == nullptr) return JNI_FALSE;
  FILE* out = std::fopen(output.c_str(), "wb");
  if (out == nullptr) {
    std::fclose(in);
    return JNI_FALSE;
  }
  ZSTD_DStream* stream = ZSTD_createDStream();
  if (stream == nullptr) {
    std::fclose(in);
    std::fclose(out);
    return JNI_FALSE;
  }
  ZSTD_initDStream(stream);
  std::vector<char> in_buffer(ZSTD_DStreamInSize());
  std::vector<char> out_buffer(ZSTD_DStreamOutSize());
  bool ok = true;
  size_t read = 0;
  while (ok && (read = std::fread(in_buffer.data(), 1, in_buffer.size(), in)) > 0) {
    ZSTD_inBuffer in_buf{in_buffer.data(), read, 0};
    while (in_buf.pos < in_buf.size) {
      ZSTD_outBuffer out_buf{out_buffer.data(), out_buffer.size(), 0};
      const size_t result = ZSTD_decompressStream(stream, &out_buf, &in_buf);
      if (ZSTD_isError(result)) {
        LOGE("zstd decompression failed: %s", ZSTD_getErrorName(result));
        ok = false;
        break;
      }
      if (out_buf.pos > 0 &&
          std::fwrite(out_buffer.data(), 1, out_buf.pos, out) != out_buf.pos) {
        ok = false;
        break;
      }
    }
  }
  if (std::ferror(in)) ok = false;
  ZSTD_freeDStream(stream);
  std::fclose(in);
  if (std::fclose(out) != 0) ok = false;
  return ok ? JNI_TRUE : JNI_FALSE;
#else
  LOGE("nativeDecompressFile called but libzstd is not linked in this build "
       "(input=%s)", input.c_str());
  (void)output;
  return JNI_FALSE;
#endif
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
  g_vm = vm;
  return JNI_VERSION_1_6;
}

}  // extern "C"
