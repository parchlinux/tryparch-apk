// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors
//
// parch-shim CLI launcher.
//
//   parch-shim --rootfs DIR [--fake-root] [--cwd GUESTDIR] [--verbose]
//              [--runtime-dir HOSTDIR] [--runtime-guest-dir GUESTDIR]
//              [--preload GUESTPATH] -- GUEST_CMD [ARGS...]
//
// --runtime-dir HOSTDIR (Android: <files>/run) backs the guest runtime
// dir (--runtime-guest-dir, default /run/user/1000; exported to the
// guest as $XDG_RUNTIME_DIR) for every path
// syscall, so the host-created wayland-host socket and guest-created
// D-Bus/PipeWire sockets share one coherent directory.  The directory
// is created (mode 0700) if needed.  --preload PATH sets LD_PRELOAD to
// that guest path (the JNI bridge passes
// /usr/lib/parch/libparch_exec_preload.so); a host path outside the
// rootfs is registered as an exact passthrough for host testing.
//
// Forks a guest child that installs the seccomp filter, hands the
// listener fd to the parent over a socketpair (SCM_RIGHTS), waits for
// the parent's supervisor to be running, then execs the planned
// host invocation (rootfs ld-linux + guest binary; see elf_exec.h).
// The parent services notifications on its main thread, forwards
// termination signals to the child, and exits with the child's
// status (128+signal when the child is killed).  No supervisor
// thread: glibc pthread_create issues clone3 with all signals
// blocked, and a seccomp-trapped syscall with SIGSYS blocked kills
// the process before any handler can convert it to ENOSYS -- the
// supervisor must not depend on thread creation surviving an outer
// seccomp filter.  The supervisor also stays the guest's ancestor,
// which /proc/<pid>/mem access requires under yama ptrace_scope=1.
//
// Environment given to the guest:
//   PARCH_ROOTFS   host path of the rootfs (the preload interposer
//                  needs it to transform exec paths)
//   LD_PRELOAD     guest path of libparch_exec_preload.so when the
//                  rootfs provides one at /usr/lib/parch/ (the normal
//                  case: the preload must be built against the guest
//                  glibc, so it ships inside the rootfs, not the APK).
//                  $PARCH_PRELOAD overrides; as a host-testing fallback
//                  a preload .so sitting next to this executable is
//                  used via its host path and registered as an exact
//                  passthrough with the supervisor.
// PARCH_EXEC_BYPASS is intentionally NOT set here: the supervisor
// allows the initial child's first (launcher-planned) exec by pid, and
// the preload sets/removes the marker around each transformed exec, so
// the marker never sits in the session environment.

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

#include "parch/bpf_filter.h"
#include "parch/elf_exec.h"
#include "parch/notif_loop.h"
#include "parch/path_resolver.h"
#include "parch/sigsys_guard.h"

namespace {

std::atomic<pid_t> g_child_pid{0};
std::atomic<bool> g_child_exited{false};
std::atomic<bool> g_ptrace_active{false};

void forward_signal(int sig) {
  const pid_t child = g_child_pid.load(std::memory_order_relaxed);
  if (child > 0) ::kill(child, sig);
}

void note_child_exited(int /*sig*/) {
  // When ptrace is active, SIGCHLD fires on every ptrace stop (not
  // just exit); run_notif_loop drains waitpid(__WALL | WNOHANG) and
  // tracks actual exit of the root child.
  if (!g_ptrace_active.load(std::memory_order_relaxed)) {
    g_child_exited.store(true, std::memory_order_relaxed);
  }
}

std::string dirname_of(const std::string& path) {
  const std::size_t slash = path.rfind('/');
  if (slash == std::string::npos) return ".";
  if (slash == 0) return "/";
  return path.substr(0, slash);
}

std::string exe_dir() {
  char buf[4096];
  const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n < 0) return ".";
  buf[n] = '\0';
  return dirname_of(buf);
}

bool file_exists(const std::string& path) {
  return ::access(path.c_str(), F_OK) == 0;
}

// Runs in the guest child after the seccomp filter is installed but
// before the supervisor services it, so it must not issue any trapped
// syscall: that would block the child forever while the parent waits
// for this very message.  Hence the raw syscall instead of sendmsg():
// on devices with ro.vendor.redirect_socket_calls=true (seen on a
// Galaxy S24 Ultra), bionic routes sendmsg() through libnetd_client,
// which first reads net.redirect_socket_calls.hooked, and the first
// read of a property area is an openat() of /dev/__properties__/....
int send_fd(int sock, int fd) {
  char byte = 'L';
  struct iovec iov { &byte, 1 };
  char control[CMSG_SPACE(sizeof(int))];
  struct msghdr msg {};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof(control);
  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  std::memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
  msg.msg_controllen = cmsg->cmsg_len;
  return ::syscall(SYS_sendmsg, sock, &msg, 0) < 0 ? -1 : 0;
}

int recv_fd(int sock) {
  char byte = 0;
  struct iovec iov { &byte, 1 };
  char control[CMSG_SPACE(sizeof(int))];
  struct msghdr msg {};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof(control);
  if (::recvmsg(sock, &msg, 0) <= 0) return -1;
  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  if (!cmsg || cmsg->cmsg_level != SOL_SOCKET ||
      cmsg->cmsg_type != SCM_RIGHTS)
    return -1;
  int fd = -1;
  std::memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
  return fd;
}

void usage() {
  std::fprintf(stderr,
               "usage: parch-shim --rootfs DIR [--fake-root] "
               "[--cwd GUESTDIR] [--verbose] [--runtime-dir HOSTDIR] "
               "[--runtime-guest-dir GUESTDIR] [--shared-dir HOSTDIR] "
               "[--preload GUESTPATH] -- GUEST_CMD [ARGS...]\n");
}

}  // namespace

int main(int argc, char** argv) {
  // Before anything else: on Android this process inherits the
  // zygote seccomp allowlist, which TRAPs (SIGSYS) syscalls the
  // supervisor needs (process_vm_*, pidfd_*).  The guard converts
  // traps to -ENOSYS so the supervisor survives and its fallbacks
  // engage, instead of dying and leaving the guest blocked in a
  // user notification forever.  Installed before fork so the
  // supervisor thread inherits it; the guest child loses it across
  // execve (caught handlers reset) and the exec preload constructor
  // reinstalls it guest-side.
  parch::shim::install_sigsys_guard();

  std::string rootfs;
  std::string runtime_dir_arg;
  std::string runtime_guest_dir = "/run/user/1000";
  std::string shared_dir_arg;
  std::string preload_arg;
  std::string guest_cwd = "/";
  bool fake_root = false;
  bool verbose = false;
  int i = 1;
  for (; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--") {
      ++i;
      break;
    } else if (arg == "--rootfs" && i + 1 < argc) {
      rootfs = argv[++i];
    } else if (arg.rfind("--rootfs=", 0) == 0) {
      rootfs = arg.substr(9);
    } else if (arg == "--cwd" && i + 1 < argc) {
      guest_cwd = argv[++i];
    } else if (arg.rfind("--cwd=", 0) == 0) {
      guest_cwd = arg.substr(6);
    } else if (arg == "--runtime-dir" && i + 1 < argc) {
      runtime_dir_arg = argv[++i];
    } else if (arg.rfind("--runtime-dir=", 0) == 0) {
      runtime_dir_arg = arg.substr(14);
    } else if (arg == "--runtime-guest-dir" && i + 1 < argc) {
      runtime_guest_dir = argv[++i];
    } else if (arg.rfind("--runtime-guest-dir=", 0) == 0) {
      runtime_guest_dir = arg.substr(20);
    } else if (arg == "--shared-dir" && i + 1 < argc) {
      shared_dir_arg = argv[++i];
    } else if (arg.rfind("--shared-dir=", 0) == 0) {
      shared_dir_arg = arg.substr(13);
    } else if (arg == "--preload" && i + 1 < argc) {
      preload_arg = argv[++i];
    } else if (arg.rfind("--preload=", 0) == 0) {
      preload_arg = arg.substr(10);
    } else if (arg == "--fake-root") {
      fake_root = true;
    } else if (arg == "--verbose" || arg == "-v") {
      verbose = true;
    } else {
      std::fprintf(stderr, "parch-shim: unknown option %s\n", arg.c_str());
      usage();
      return 2;
    }
  }
  if (rootfs.empty() || i >= argc) {
    usage();
    return 2;
  }
  // Canonicalize the rootfs so prefix checks are stable.
  if (char* canon = ::realpath(rootfs.c_str(), nullptr)) {
    rootfs = canon;
    std::free(canon);
  } else {
    std::fprintf(stderr, "parch-shim: rootfs %s: %s\n", rootfs.c_str(),
                 std::strerror(errno));
    return 1;
  }
  guest_cwd = parch::shim::normalize_guest_path(guest_cwd);

  std::string runtime_dir;
  if (!runtime_dir_arg.empty()) {
    // mkdir -p, mode 0700 (it holds session sockets).
    std::string partial;
    for (std::size_t pos = 0; pos <= runtime_dir_arg.size(); ++pos) {
      if (pos == runtime_dir_arg.size() || runtime_dir_arg[pos] == '/') {
        partial = runtime_dir_arg.substr(0, pos);
        if (!partial.empty() && partial != "/")
          ::mkdir(partial.c_str(), 0700);
      }
    }
    if (char* canon = ::realpath(runtime_dir_arg.c_str(), nullptr)) {
      runtime_dir = canon;
      std::free(canon);
    } else {
      std::fprintf(stderr, "parch-shim: runtime dir %s: %s\n",
                   runtime_dir_arg.c_str(), std::strerror(errno));
      return 1;
    }
  }

  std::string shared_dir;
  if (!shared_dir_arg.empty()) {
    ::mkdir(shared_dir_arg.c_str(), 0700);
    if (char* canon = ::realpath(shared_dir_arg.c_str(), nullptr)) {
      shared_dir = canon;
      std::free(canon);
    } else {
      std::fprintf(stderr, "parch-shim: shared dir %s: %s\n",
                   shared_dir_arg.c_str(), std::strerror(errno));
      return 1;
    }
  }

  std::vector<std::string> guest_argv(argv + i, argv + argc);
  std::vector<std::string> env;
  for (char** e = environ; e && *e; ++e) env.emplace_back(*e);

  // Guest environment: rootfs location + exec preload (see header).
  auto set_env = [&env](const std::string& key, const std::string& value) {
    const std::string prefix = key + "=";
    for (auto& entry : env) {
      if (entry.rfind(prefix, 0) == 0) {
        entry = prefix + value;
        return;
      }
    }
    env.push_back(prefix + value);
  };
  auto get_env = [&env](const std::string& key) -> std::string {
    const std::string prefix = key + "=";
    for (const auto& entry : env) {
      if (entry.rfind(prefix, 0) == 0) return entry.substr(prefix.size());
    }
    return {};
  };
  set_env("PARCH_ROOTFS", rootfs);
  // Guest glibc registers an rseq area during early TLS setup, before
  // the exec preload constructor can install the SIGSYS guard; if the
  // outer (Android zygote) seccomp filter traps rseq, the guest dies
  // before any handler exists.  Disabling rseq costs a little
  // scalability in glibc internals and removes that failure mode.
  // Only a default: an explicit GLIBC_TUNABLES from the caller wins.
  if (get_env("GLIBC_TUNABLES").empty())
    set_env("GLIBC_TUNABLES", "glibc.pthread.rseq=0");
  // The guest runtime dir spelling must never come from the host
  // environment: on a host where $XDG_RUNTIME_DIR is e.g.
  // /run/user/1001 (CI runner uid), inheriting it would map that
  // prefix instead of the guest's /run/user/1000 and every runtime
  // socket/file lookup would miss the host runtime dir.  The guest
  // user is parch (uid 1000), so the default is fixed; callers that
  // need another spelling pass --runtime-guest-dir explicitly.
  if (runtime_guest_dir.empty() || runtime_guest_dir.front() != '/') {
    std::fprintf(stderr,
                 "parch-shim: --runtime-guest-dir must be an absolute "
                 "guest path\n");
    return 2;
  }
  runtime_guest_dir = parch::shim::normalize_guest_path(runtime_guest_dir);
  if (!runtime_dir.empty())
    set_env("XDG_RUNTIME_DIR", runtime_guest_dir);

  std::vector<std::string> exact_passthrough;
  std::string preload;
  if (!preload_arg.empty()) {
    // Explicit --preload (JNI bridge passes the guest path
    // /usr/lib/parch/libparch_exec_preload.so).  A host path outside
    // the rootfs (host testing) needs exact-passthrough registration
    // so ld-linux can open it through the supervisor.
    preload = preload_arg;
    if (preload.front() == '/' &&
        !parch::shim::is_within_rootfs(rootfs, preload) &&
        file_exists(preload) && !file_exists(rootfs + preload)) {
      exact_passthrough.push_back(preload);
    }
  } else if (const char* override_preload = std::getenv("PARCH_PRELOAD")) {
    preload = override_preload;
  } else if (file_exists(rootfs + "/usr/lib/parch/libparch_exec_preload.so")) {
    preload = "/usr/lib/parch/libparch_exec_preload.so";  // guest path
  } else {
    const std::string beside_exe = exe_dir() + "/libparch_exec_preload.so";
    if (file_exists(beside_exe)) {
      preload = beside_exe;  // host path (host-testing fallback)
      exact_passthrough.push_back(beside_exe);
    }
  }
  if (!preload.empty()) {
    const std::string existing = get_env("LD_PRELOAD");
    if (existing.empty()) {
      set_env("LD_PRELOAD", preload);
    } else if (existing.find(preload) == std::string::npos) {
      set_env("LD_PRELOAD", preload + ":" + existing);
    }
  } else if (verbose) {
    std::fprintf(stderr,
                 "[parch-shim] warning: no exec preload found; guest "
                 "processes will not be able to exec further programs\n");
  }

  // Plan the initial exec before forking so planning errors are
  // reported cleanly by the parent.
  auto planned = parch::shim::plan_exec(rootfs, guest_argv[0], guest_argv, env,
                                        guest_cwd);
  if (!planned) {
    std::fprintf(stderr, "parch-shim: %s\n", planned.error.c_str());
    return 127;
  }

  int sockpair[2];
  if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockpair) != 0) {
    std::perror("parch-shim: socketpair");
    return 1;
  }

  const pid_t child = ::fork();
  if (child < 0) {
    std::perror("parch-shim: fork");
    return 1;
  }

  if (child == 0) {
    // ---- guest child ----
    ::close(sockpair[0]);
    std::string err;
    auto host_cwd = parch::shim::resolve_guest_path(rootfs, guest_cwd);
    if (!host_cwd || ::chdir(host_cwd->c_str()) != 0) {
      std::fprintf(stderr, "parch-shim: chdir to guest cwd %s: %s\n",
                   guest_cwd.c_str(), std::strerror(errno));
      ::_exit(127);
    }
    // From here until the ack below nobody services the filter: only
    // untrapped syscalls, and no libc calls that may hide one (see
    // send_fd).
    const int listener = parch::shim::install_seccomp_filter(&err);
    if (listener < 0) {
      std::fprintf(stderr, "parch-shim: %s\n", err.c_str());
      ::_exit(127);
    }
    if (send_fd(sockpair[1], listener) != 0) {
      std::perror("parch-shim: send listener fd");
      ::_exit(127);
    }
    ::close(listener);
    // Wait for the supervisor thread to be running before exec, so the
    // first trapped syscall (the exec itself, then ld-linux opening
    // libraries) is serviced immediately.
    char ack = 0;
    if (::read(sockpair[1], &ack, 1) != 1) ::_exit(127);
    ::close(sockpair[1]);

    std::vector<char*> host_argv;
    for (auto& a : planned.plan->host_argv) host_argv.push_back(a.data());
    host_argv.push_back(nullptr);
    std::vector<char*> host_env;
    for (auto& e : env) host_env.push_back(e.data());
    host_env.push_back(nullptr);
    ::execve(planned.plan->host_executable.c_str(), host_argv.data(),
             host_env.data());
    std::fprintf(stderr, "parch-shim: exec %s: %s\n",
                 planned.plan->host_executable.c_str(), std::strerror(errno));
    ::_exit(127);
  }

  // ---- supervisor parent ----
  ::close(sockpair[1]);
  g_child_pid.store(child);
  for (int sig : {SIGTERM, SIGINT, SIGHUP}) {
    struct sigaction sa {};
    sa.sa_handler = forward_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // no SA_RESTART: poll must wake up
    ::sigaction(sig, &sa, nullptr);
  }
  {
    struct sigaction sa {};
    sa.sa_handler = note_child_exited;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // interrupt the supervisor poll promptly
    ::sigaction(SIGCHLD, &sa, nullptr);
  }

  const int listener = recv_fd(sockpair[0]);
  if (listener < 0) {
    std::fprintf(stderr, "parch-shim: failed to receive seccomp listener\n");
    ::kill(child, SIGKILL);
    int status = 0;
    ::waitpid(child, &status, 0);
    return 127;
  }

  // Seize the guest child before releasing it into execve so outer
  // Android seccomp SIGSYS traps (e.g. set_robust_list, rseq,
  // close_range) are converted to -ENOSYS even before ld.so runs guest
  // constructors or when SIGSYS is blocked.
  const unsigned long ptrace_opts =
      PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE |
      PTRACE_O_TRACEEXEC | PTRACE_O_TRACESECCOMP | PTRACE_O_EXITKILL;
  const bool ptrace_active =
      (::ptrace(PTRACE_SEIZE, child, nullptr,
                reinterpret_cast<void*>(ptrace_opts)) == 0);
  if (ptrace_active) {
    g_ptrace_active.store(true, std::memory_order_relaxed);
  } else {
    std::fprintf(stderr,
                 "[parch-shim] warning: PTRACE_SEIZE failed (%s); early guest "
                 "seccomp SIGSYS traps cannot be intercepted\n",
                 std::strerror(errno));
  }

  parch::shim::NotifConfig config;
  config.rootfs = rootfs;
  config.fake_root = fake_root;
  config.verbose = verbose;
  config.exact_passthrough = exact_passthrough;
  config.runtime_dir = runtime_dir;
  config.runtime_guest_dir = runtime_guest_dir;
  config.shared_dir = shared_dir;
  config.initial_exec_pid = child;
  config.ptrace_trap_guard = ptrace_active;

  const char ack = 'R';
  const ssize_t ack_written = ::write(sockpair[0], &ack, 1);
  (void)ack_written;
  ::close(sockpair[0]);

  // Supervisor on the main thread (see header comment).  The loop
  // stops when the guest child exits (SIGCHLD flag, or waitpid under
  // ptrace) or the listener reports the last guest process gone.
  int status = 0;
  bool reaped = false;
  parch::shim::run_notif_loop(listener, config, &g_child_exited, &status,
                              &reaped);
  ::close(listener);

  pid_t waited = reaped ? child : ::waitpid(child, &status, WNOHANG);
  if (waited == 0) {
    // Loop ended while the child is still alive (listener error):
    // without a supervisor the guest cannot make progress, so end it
    // rather than hang.
    ::kill(child, SIGTERM);
    do {
      waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
  }

  if (waited < 0) {
    std::perror("parch-shim: waitpid");
    return 1;
  }
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) {
    std::fprintf(stderr,
                 "[parch-shim] guest pid=%d terminated by signal %d (%s)\n",
                 static_cast<int>(child), WTERMSIG(status),
                 ::strsignal(WTERMSIG(status)));
    return 128 + WTERMSIG(status);
  }
  return 1;
}
