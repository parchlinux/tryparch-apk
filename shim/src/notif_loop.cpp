// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors

#include "parch/notif_loop.h"

#include <algorithm>
#include <asm/termbits.h>
#include <asm/unistd.h>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <linux/elf.h>
#include <linux/seccomp.h>
#include <map>
#include <poll.h>
#include <string>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "parch/bpf_filter.h"
#include "parch/elf_exec.h"
#include "parch/path_resolver.h"

// pidfd syscalls (generic numbers, same on aarch64 and x86_64).
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_getfd
#define SYS_pidfd_getfd 438
#endif
#ifndef SYS_renameat2
#if defined(__aarch64__)
#define SYS_renameat2 276
#elif defined(__x86_64__)
#define SYS_renameat2 316
#endif
#endif
// SECCOMP_ADDFD_FLAG_SETFD (Linux 5.9) installs the fd at a chosen
// number in the guest, atomically closing whatever was there.  It is
// the fallback for bind/connect/inotify when pidfd_getfd is blocked
// by Android's zygote seccomp filter (see handle_bind_connect).
#ifndef SECCOMP_ADDFD_FLAG_SETFD
#define SECCOMP_ADDFD_FLAG_SETFD (1UL << 0)
#endif

namespace parch::shim {
namespace {

class Supervisor {
 public:
  Supervisor(int listener_fd, const NotifConfig& config)
      : listener_fd_(listener_fd), config_(config) {}

  void handle(struct seccomp_notif& req) {
    const int nr = req.data.nr;
    const pid_t pid = static_cast<pid_t>(req.pid);
    const __u64* args = req.data.args;

    switch (nr) {
      case __NR_ioctl: return handle_termios2(req, pid, args);
#ifdef __NR_openat
      case __NR_openat: return handle_openat(req, pid, args);
#endif
#ifdef __NR_openat2
      case __NR_openat2:
        // Deliberate: openat2's struct open_how (RESOLVE_* flags) has no
        // faithful supervisor-side equivalent, and glibc/coreutils fall
        // back to openat on ENOSYS.  Documented v0.1 behaviour.
        log(pid, nr, "-> ENOSYS (caller falls back to openat)");
        return respond_errno(req, ENOSYS);
#endif
#ifdef __NR_faccessat
      case __NR_faccessat: return handle_faccessat(req, pid, args);
#endif
#ifdef __NR_faccessat2
      case __NR_faccessat2: return handle_faccessat(req, pid, args);
#endif
#ifdef __NR_newfstatat
      case __NR_newfstatat: return handle_newfstatat(req, pid, args);
#endif
#ifdef __NR_statx
      case __NR_statx: return handle_statx(req, pid, args);
#endif
#ifdef __NR_readlinkat
      case __NR_readlinkat: return handle_readlinkat(req, pid, args);
#endif
#ifdef __NR_getcwd
      case __NR_getcwd: return handle_getcwd(req, pid, args);
#endif
#ifdef __NR_execve
      case __NR_execve:
        return handle_exec(req, pid, args[0], args[2]);
#endif
#ifdef __NR_execveat
      case __NR_execveat:
        return handle_exec(req, pid, args[1], args[3]);
#endif
#ifdef __NR_bind
      case __NR_bind: return handle_bind_connect(req, pid, args, true);
#endif
#ifdef __NR_connect
      case __NR_connect: return handle_bind_connect(req, pid, args, false);
#endif
#ifdef __NR_getuid
      case __NR_getuid: return handle_getid(req);
#endif
#ifdef __NR_geteuid
      case __NR_geteuid: return handle_getid(req);
#endif
#ifdef __NR_getgid
      case __NR_getgid: return handle_getid(req);
#endif
#ifdef __NR_getegid
      case __NR_getegid: return handle_getid(req);
#endif
#ifdef __NR_chown
      case __NR_chown: return handle_chown(req, pid, args);
#endif
#ifdef __NR_fchown
      case __NR_fchown:
        // fd-based: the fd already names a host file.
        if (config_.fake_root) return respond(req, 0, 0);
        return respond_continue(req);
#endif
#ifdef __NR_fchownat
      case __NR_fchownat: return handle_fchownat(req, pid, args);
#endif
#ifdef __NR_chmod
      case __NR_chmod: return handle_chmod(req, pid, args);
#endif
#ifdef __NR_fchmodat
      case __NR_fchmodat: return handle_fchmodat(req, pid, args);
#endif
#ifdef __NR_mkdirat
      case __NR_mkdirat: return handle_mkdirat(req, pid, args);
#endif
#ifdef __NR_unlinkat
      case __NR_unlinkat: return handle_unlinkat(req, pid, args);
#endif
#ifdef __NR_renameat
      case __NR_renameat: return handle_renameat(req, pid, args, 0);
#endif
#ifdef __NR_renameat2
      case __NR_renameat2:
        return handle_renameat(req, pid, args,
                               static_cast<unsigned int>(args[4]));
#endif
#ifdef __NR_symlinkat
      case __NR_symlinkat: return handle_symlinkat(req, pid, args);
#endif
#ifdef __NR_linkat
      case __NR_linkat: return handle_linkat(req, pid, args);
#endif
#ifdef __NR_truncate
      case __NR_truncate: return handle_truncate(req, pid, args);
#endif
#ifdef __NR_utimensat
      case __NR_utimensat: return handle_utimensat(req, pid, args);
#endif
#ifdef __NR_mknodat
      case __NR_mknodat: return handle_mknodat(req, pid, args);
#endif
#ifdef __NR_chdir
      case __NR_chdir: return handle_chdir(req, pid, args);
#endif
#ifdef __NR_fchdir
      case __NR_fchdir: return handle_fchdir(req, pid, args);
#endif
#ifdef __NR_statfs
      case __NR_statfs: return handle_statfs(req, pid, args);
#endif
#ifdef __NR_inotify_add_watch
      case __NR_inotify_add_watch:
        return handle_inotify_add_watch(req, pid, args);
#endif
      // Legacy non-*at calls (x86_64 glibc; absent on aarch64) mapped
      // onto the *at handlers with AT_FDCWD.
#ifdef __NR_open
      case __NR_open: {
        const __u64 mapped[4] = {static_cast<__u64>(AT_FDCWD), args[0],
                                 args[1], args[2]};
        return handle_openat(req, pid, mapped);
      }
#endif
#ifdef __NR_creat
      case __NR_creat: {
        const __u64 mapped[4] = {
            static_cast<__u64>(AT_FDCWD), args[0],
            static_cast<__u64>(O_CREAT | O_WRONLY | O_TRUNC), args[1]};
        return handle_openat(req, pid, mapped);
      }
#endif
#ifdef __NR_access
      case __NR_access: {
        const __u64 mapped[4] = {static_cast<__u64>(AT_FDCWD), args[0],
                                 args[1], 0};
        return handle_faccessat(req, pid, mapped);
      }
#endif
#ifdef __NR_stat
      case __NR_stat: {
        const __u64 mapped[4] = {static_cast<__u64>(AT_FDCWD), args[0],
                                 args[1], 0};
        return handle_newfstatat(req, pid, mapped);
      }
#endif
#ifdef __NR_lstat
      case __NR_lstat: {
        const __u64 mapped[4] = {static_cast<__u64>(AT_FDCWD), args[0],
                                 args[1],
                                 static_cast<__u64>(AT_SYMLINK_NOFOLLOW)};
        return handle_newfstatat(req, pid, mapped);
      }
#endif
#ifdef __NR_readlink
      case __NR_readlink: {
        const __u64 mapped[4] = {static_cast<__u64>(AT_FDCWD), args[0],
                                 args[1], args[2]};
        return handle_readlinkat(req, pid, mapped);
      }
#endif
#ifdef __NR_mkdir
      case __NR_mkdir: {
        const __u64 mapped[3] = {static_cast<__u64>(AT_FDCWD), args[0],
                                 args[1]};
        return handle_mkdirat(req, pid, mapped);
      }
#endif
#ifdef __NR_rmdir
      case __NR_rmdir: {
        const __u64 mapped[3] = {static_cast<__u64>(AT_FDCWD), args[0],
                                 static_cast<__u64>(AT_REMOVEDIR)};
        return handle_unlinkat(req, pid, mapped);
      }
#endif
#ifdef __NR_unlink
      case __NR_unlink: {
        const __u64 mapped[3] = {static_cast<__u64>(AT_FDCWD), args[0], 0};
        return handle_unlinkat(req, pid, mapped);
      }
#endif
#ifdef __NR_rename
      case __NR_rename: {
        const __u64 mapped[4] = {static_cast<__u64>(AT_FDCWD), args[0],
                                 static_cast<__u64>(AT_FDCWD), args[1]};
        return handle_renameat(req, pid, mapped, 0);
      }
#endif
#ifdef __NR_symlink
      case __NR_symlink: {
        const __u64 mapped[3] = {args[0], static_cast<__u64>(AT_FDCWD),
                                 args[1]};
        return handle_symlinkat(req, pid, mapped);
      }
#endif
#ifdef __NR_link
      case __NR_link: {
        const __u64 mapped[5] = {static_cast<__u64>(AT_FDCWD), args[0],
                                 static_cast<__u64>(AT_FDCWD), args[1], 0};
        return handle_linkat(req, pid, mapped);
      }
#endif
#ifdef __NR_mknod
      case __NR_mknod: {
        const __u64 mapped[4] = {static_cast<__u64>(AT_FDCWD), args[0],
                                 args[1], args[2]};
        return handle_mknodat(req, pid, mapped);
      }
#endif
#ifdef __NR_utime
      case __NR_utime: return handle_utime(req, pid, args, false);
#endif
#ifdef __NR_utimes
      case __NR_utimes: return handle_utime(req, pid, args, true);
#endif
      default:
        log(pid, nr, "-> ENOSYS (unhandled trapped syscall)");
        return respond_errno(req, ENOSYS);
    }
  }

 private:
  // ---- low-level helpers -------------------------------------------------

  void log(pid_t pid, int nr, const std::string& detail) const {
    if (!config_.verbose) return;
    std::fprintf(stderr, "[parch-shim] pid=%d %s %s\n", static_cast<int>(pid),
                 syscall_name(nr).c_str(), detail.c_str());
  }

  int ioctl_retry(unsigned long request, void* arg) const {
    int rc;
    do {
      rc = ::ioctl(listener_fd_, request, arg);
    } while (rc < 0 && errno == EINTR);
    return rc;
  }

  bool id_valid(const struct seccomp_notif& req) const {
    __u64 id = req.id;
    return ioctl_retry(SECCOMP_IOCTL_NOTIF_ID_VALID, &id) == 0;
  }

  void respond(struct seccomp_notif& req, long long val, int error,
               unsigned int flags = 0) {
    if (!id_valid(req)) return;  // guest died or was interrupted
    struct seccomp_notif_resp resp {};
    resp.id = req.id;
    resp.val = val;
    resp.error = error;
    resp.flags = flags;
    // A failed SEND almost always means the guest exited meanwhile;
    // there is nobody left to report it to.
    (void)ioctl_retry(SECCOMP_IOCTL_NOTIF_SEND, &resp);
  }

  void respond_errno(struct seccomp_notif& req, int e) {
    if (e != ENOENT)
      log(static_cast<pid_t>(req.pid), req.data.nr,
          std::string("-> ") + std::strerror(e));
    respond(req, 0, -e);
  }

  void respond_continue(struct seccomp_notif& req) {
    respond(req, 0, 0, SECCOMP_USER_NOTIF_FLAG_CONTINUE);
  }

  // Respond with the result of a host operation: 0 or -errno.
  void respond_result(struct seccomp_notif& req, int host_result) {
    if (host_result == 0) {
      respond(req, 0, 0);
    } else {
      respond_errno(req, errno);
    }
  }

  // ---- guest memory access ---------------------------------------------
  //
  // Primary path is /proc/<pid>/mem with pread64/pwrite64: openat,
  // pread and pwrite are all on Android's zygote seccomp allowlist
  // (bionic exposes them), while process_vm_readv/writev are not and
  // get SIGSYS-TRAPped there.  /proc/<pid>/mem needs ptrace_may_access
  // on the guest: same uid, descendant of the supervisor, dumpable --
  // all true for guest processes.  process_vm_* remains as a fallback
  // for hosts where /proc/<pid>/mem is unavailable; the SIGSYS guard
  // (sigsys_guard.h) turns a trap there into -ENOSYS instead of a
  // dead supervisor.  Mem fds are cached per guest pid; a stale fd
  // (guest exited, pid reused) fails with ESRCH/EIO and is reopened
  // once before falling back, so it can never read the wrong process.

  int guest_mem_fd(pid_t pid, bool force_reopen) {
    auto it = mem_fds_.find(pid);
    if (it != mem_fds_.end()) {
      if (!force_reopen) return it->second;
      ::close(it->second);
      mem_fds_.erase(it);
    }
    if (mem_fds_.size() > 256) {
      for (auto& [cached_pid, fd] : mem_fds_) {
        (void)cached_pid;
        ::close(fd);
      }
      mem_fds_.clear();
    }
    const std::string path = "/proc/" + std::to_string(pid) + "/mem";
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      if (!logged_proc_mem_failure_) {
        logged_proc_mem_failure_ = true;
        std::fprintf(stderr,
                     "[parch-shim] cannot open %s: %s (falling back to "
                     "process_vm_readv/writev for guest memory)\n",
                     path.c_str(), std::strerror(errno));
      }
      return -1;
    }
    mem_fds_[pid] = fd;
    return fd;
  }

  // One guest-memory read attempt sequence; returns bytes read or -1.
  ssize_t guest_pread(pid_t pid, __u64 addr, void* buf, std::size_t len) {
    for (int attempt = 0; attempt < 2; ++attempt) {
      const int fd = guest_mem_fd(pid, attempt > 0);
      if (fd < 0) break;
      const ssize_t n =
          ::pread(fd, buf, len, static_cast<off_t>(addr));
      if (n > 0) return n;
      // n == 0 with len > 0 means the cached fd pins a dead mm: a
      // /proc/<pid>/mem fd captures the mm at open time, so after the
      // guest execve()s it reads the old image and returns 0.  Treat
      // as failure and reopen (attempt 2), which captures the new mm.
      last_guest_mem_errno_ = n == 0 ? ESRCH : errno;
      if (n < 0 && errno == EINTR) {
        --attempt;
        continue;
      }
      // Stale cached fd or unmapped guest address: reopen once (in
      // case the pid was reused), then fall through to process_vm.
    }
    struct iovec local { buf, len };
    struct iovec remote { reinterpret_cast<void*>(static_cast<uintptr_t>(addr)),
                          len };
    const ssize_t n = ::process_vm_readv(pid, &local, 1, &remote, 1, 0);
    if (n < 0) last_guest_mem_errno_ = errno;
    return n;
  }

  ssize_t guest_pwrite(pid_t pid, __u64 addr, const void* buf,
                       std::size_t len) {
    for (int attempt = 0; attempt < 2; ++attempt) {
      const int fd = guest_mem_fd(pid, attempt > 0);
      if (fd < 0) break;
      const ssize_t n =
          ::pwrite(fd, buf, len, static_cast<off_t>(addr));
      if (n > 0) return n;
      last_guest_mem_errno_ = n == 0 ? ESRCH : errno;
      if (n < 0 && errno == EINTR) {
        --attempt;
        continue;
      }
    }
    struct iovec local { const_cast<void*>(buf), len };
    struct iovec remote { reinterpret_cast<void*>(static_cast<uintptr_t>(addr)),
                          len };
    return ::process_vm_writev(pid, &local, 1, &remote, 1, 0);
  }

  bool read_guest(pid_t pid, __u64 addr, void* buf, std::size_t len) {
    if (addr == 0) return false;
    std::size_t done = 0;
    while (done < len) {
      const ssize_t n = guest_pread(pid, addr + done,
                                    static_cast<char*>(buf) + done, len - done);
      if (n <= 0) return false;
      done += static_cast<std::size_t>(n);
    }
    return true;
  }

  bool write_guest(pid_t pid, __u64 addr, const void* buf, std::size_t len) {
    if (addr == 0) return false;
    std::size_t done = 0;
    while (done < len) {
      const ssize_t n = guest_pwrite(pid, addr + done,
                                     static_cast<const char*>(buf) + done,
                                     len - done);
      if (n <= 0) return false;
      done += static_cast<std::size_t>(n);
    }
    return true;
  }

  // Read a NUL-terminated guest string.  Returns 0 or an errno.
  int read_guest_string(pid_t pid, __u64 addr, std::string& out) {
    // NULL path: report as empty and let the caller decide.  Several
    // glibc fd-based wrappers arrive this way, e.g. futimens(fd, NULL)
    // is utimensat(fd, NULL, NULL, 0); path-required callers turn the
    // empty string into ENOENT.
    if (addr == 0) {
      out.clear();
      return 0;
    }
    out.clear();
    char chunk[256];
    while (out.size() <= PATH_MAX) {
      const ssize_t n =
          guest_pread(pid, addr + out.size(), chunk, sizeof(chunk));
      if (n <= 0) {
        // Chunk read hit an unmapped page (string near a page end):
        // try single bytes before declaring EFAULT.
        char one = 0;
        if (guest_pread(pid, addr + out.size(), &one, 1) != 1) {
          std::fprintf(stderr,
                       "[parch-shim] guest string read failed: pid=%d "
                       "addr=%#llx offset=%zu errno=%s\n",
                       static_cast<int>(pid),
                       static_cast<unsigned long long>(addr), out.size(),
                       std::strerror(last_guest_mem_errno_));
          return EFAULT;
        }
        if (one == '\0') return 0;
        out.push_back(one);
        continue;
      }
      for (ssize_t i = 0; i < n; ++i) {
        if (chunk[i] == '\0') return 0;
        out.push_back(chunk[i]);
      }
    }
    return ENAMETOOLONG;
  }

  static std::string readlink_host(const std::string& path) {
    char buf[PATH_MAX];
    const ssize_t n = ::readlink(path.c_str(), buf, sizeof(buf) - 1);
    if (n < 0) return {};
    return std::string(buf, static_cast<std::size_t>(n));
  }

  // Guest directory that relative paths against `dirfd` are relative
  // to.  Derived from the host cwd / fd target: inside the rootfs it is
  // stripped to the guest spelling; outside the rootfs the host path
  // itself is the guest spelling (passthrough dirs, and the case where
  // guest code did a raw chdir() to a guest path -- chdir is not
  // trapped, so the host cwd then literally spells the intended guest
  // cwd, and relative lookups still land in the rootfs).
  // Host path -> guest spelling, honouring the runtime-dir override
  // before the rootfs prefix.
  // (guest prefix, host dir) overrides: runtime dir + shared folder.
  std::vector<std::pair<std::string, std::string>> dir_mappings() const {
    std::vector<std::pair<std::string, std::string>> mappings;
    if (!config_.runtime_dir.empty())
      mappings.emplace_back(config_.runtime_guest_dir, config_.runtime_dir);
    if (!config_.shared_dir.empty())
      mappings.emplace_back(config_.shared_guest_dir, config_.shared_dir);
    return mappings;
  }

  bool is_mapped_host_path(const std::string& host_path) const {
    for (const auto& [guest_dir, host_dir] : dir_mappings()) {
      (void)guest_dir;
      if (host_path == host_dir) return true;
      if (host_path.size() > host_dir.size() &&
          host_path.compare(0, host_dir.size(), host_dir) == 0 &&
          host_path[host_dir.size()] == '/')
        return true;
    }
    return false;
  }

  std::string strip_host_prefix(const std::string& host_path) const {
    for (const auto& [guest_dir, host_dir] : dir_mappings()) {
      if (host_path == host_dir) return guest_dir;
      if (host_path.size() > host_dir.size() &&
          host_path.compare(0, host_dir.size(), host_dir) == 0 &&
          host_path[host_dir.size()] == '/') {
        return guest_dir + host_path.substr(host_dir.size());
      }
    }
    return strip_rootfs_prefix(config_.rootfs, host_path);
  }

  int guest_dir_for(pid_t pid, int dirfd, std::string& guest_dir) {
    if (dirfd == AT_FDCWD) {
      // A cwd the supervisor itself granted via handle_chdir wins: the
      // guest's host cwd deliberately never moved in that case.
      auto tracked = tracked_cwd_.find(pid);
      if (tracked != tracked_cwd_.end()) {
        guest_dir = tracked->second;
        return 0;
      }
      // Inherit from the parent guest process when known (fork after
      // chdir is the common shell pattern).
      if (FILE* f = std::fopen(
              ("/proc/" + std::to_string(pid) + "/stat").c_str(), "r")) {
        char buf[512];
        const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
        std::fclose(f);
        if (n > 0) {
          buf[n] = '\0';
          // Format: pid (comm) state ppid ...; comm may contain
          // spaces/parens, so parse after the last ')'.
          if (const char* close = std::strrchr(buf, ')')) {
            char state = 0;
            long ppid = 0;
            if (std::sscanf(close + 1, " %c %ld", &state, &ppid) == 2 &&
                ppid > 0) {
              auto parent = tracked_cwd_.find(static_cast<pid_t>(ppid));
              if (parent != tracked_cwd_.end()) {
                guest_dir = parent->second;
                tracked_cwd_[pid] = guest_dir;
                return 0;
              }
            }
          }
        }
      }
    }
    std::string host_dir;
    if (dirfd == AT_FDCWD) {
      host_dir = readlink_host("/proc/" + std::to_string(pid) + "/cwd");
      if (host_dir.empty()) return ESRCH;
    } else {
      host_dir = readlink_host("/proc/" + std::to_string(pid) + "/fd/" +
                               std::to_string(dirfd));
      if (host_dir.empty()) return EBADF;
    }
    const std::string deleted = " (deleted)";
    if (host_dir.size() > deleted.size() &&
        host_dir.compare(host_dir.size() - deleted.size(), deleted.size(),
                         deleted) == 0) {
      host_dir.resize(host_dir.size() - deleted.size());
    }
    guest_dir = strip_host_prefix(host_dir);
    return 0;
  }

  // /proc/self & friends in a passthrough path name the guest, not the
  // supervisor performing the operation.  Substitute the guest tid.
  static std::string substitute_self(pid_t pid, const std::string& path) {
    const std::string pid_str = std::to_string(pid);
    auto replace_prefix = [&path](const std::string& prefix,
                                  const std::string& replacement,
                                  std::string& out) {
      if (path == prefix ||
          (path.size() > prefix.size() &&
           path.compare(0, prefix.size(), prefix) == 0 &&
           path[prefix.size()] == '/')) {
        out = replacement + path.substr(prefix.size());
        return true;
      }
      return false;
    };
    std::string out;
    if (replace_prefix("/proc/thread-self",
                       "/proc/" + pid_str + "/task/" + pid_str, out))
      return out;
    if (replace_prefix("/proc/self", "/proc/" + pid_str, out)) return out;
    if (path == "/dev/stdin") return "/proc/" + pid_str + "/fd/0";
    if (path == "/dev/stdout") return "/proc/" + pid_str + "/fd/1";
    if (path == "/dev/stderr") return "/proc/" + pid_str + "/fd/2";
    if (replace_prefix("/dev/fd", "/proc/" + pid_str + "/fd", out)) return out;
    return path;
  }

  // Resolve one guest path argument to the host path to operate on.
  // Returns 0 or an errno.
  int resolve_arg(pid_t pid, int dirfd, const std::string& guest_path,
                  bool follow_final, std::string& host_path) {
    std::string cwd = "/";
    if (guest_path.empty() || guest_path.front() != '/') {
      const int e = guest_dir_for(pid, dirfd, cwd);
      if (e != 0) return e;
    }
    // Directory overrides (runtime dir, shared folder): guest paths
    // at or below the guest prefix resolve into the host directory
    // for *every* path syscall, so sockets/files agree between host
    // and guest.  Symlink components inside are left for the host
    // kernel (plain host directories, not guest namespaces).
    if (!guest_path.empty() && !is_within_rootfs(config_.rootfs, guest_path)) {
      const std::string absolute =
          guest_path.front() == '/'
              ? normalize_guest_path(guest_path)
              : normalize_guest_path(cwd + "/" + guest_path);
      for (const auto& [prefix, host_dir] : dir_mappings()) {
        if (absolute == prefix) {
          host_path = host_dir;
          return 0;
        }
        if (absolute.size() > prefix.size() &&
            absolute.compare(0, prefix.size(), prefix) == 0 &&
            absolute[prefix.size()] == '/') {
          host_path = host_dir + absolute.substr(prefix.size());
          return 0;
        }
      }
    }
    ResolveOptions options;
    options.follow_final = follow_final;
    options.exact_passthrough = config_.exact_passthrough;
    std::string error;
    auto resolved =
        resolve_guest_path_ex(config_.rootfs, guest_path, cwd, options, &error);
    if (!resolved) {
      if (error.find("symbolic links") != std::string::npos) return ELOOP;
      return EINVAL;
    }
    host_path = resolved->is_passthrough
                    ? substitute_self(pid, resolved->host_path)
                    : resolved->host_path;
    return 0;
  }

  // Read + resolve a path argument in one step.
  int resolve_path_arg(pid_t pid, int dirfd, __u64 addr, bool follow_final,
                       std::string& guest_path, std::string& host_path) {
    const int e = read_guest_string(pid, addr, guest_path);
    if (e != 0) return e;
    if (guest_path.empty()) return ENOENT;
    return resolve_arg(pid, dirfd, guest_path, follow_final, host_path);
  }

  static std::string proc_fd_path(pid_t pid, int fd) {
    return "/proc/" + std::to_string(pid) + "/fd/" + std::to_string(fd);
  }

  // ---- guest fd introspection (for the SETFD fallbacks) ---------------
  //
  // When pidfd_getfd is blocked by the outer seccomp filter, the
  // supervisor cannot duplicate a guest fd.  Instead it creates a
  // replacement object (socket / inotify instance), performs the
  // operation on it, and installs it into the guest at the same fd
  // number with SECCOMP_ADDFD_FLAG_SETFD.  To make the replacement
  // indistinguishable we need the guest fd's flags and, for sockets,
  // its type and bound state -- all readable from /proc without
  // ptrace: fdinfo carries flags (octal, including O_NONBLOCK and
  // O_CLOEXEC) and ino; /proc/net/unix lists every AF_UNIX socket
  // (bound or not) with type, state, inode and bound path.  Trapping
  // socket() to record types instead was rejected: the supervisor
  // cannot know which fd number the guest will be assigned, and fd
  // reuse would make the records unreliable.

  bool guest_fd_info(pid_t pid, int fd, long* flags,
                     unsigned long long* ino) const {
    const std::string path = "/proc/" + std::to_string(pid) + "/fdinfo/" +
                             std::to_string(fd);
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return false;
    char line[256];
    bool found = false;
    while (std::fgets(line, sizeof(line), f)) {
      long value = 0;
      unsigned long long inode = 0;
      if (flags && std::sscanf(line, "flags:\t%lo", &value) == 1) {
        *flags = value;
        found = true;
      } else if (ino && std::sscanf(line, "ino:\t%llu", &inode) == 1) {
        *ino = inode;
        found = true;
      }
    }
    std::fclose(f);
    return found;
  }

  struct UnixSocketInfo {
    int type = SOCK_STREAM;   // SOCK_STREAM / SOCK_DGRAM / SOCK_SEQPACKET
    int state = 0;            // 1 unconnected, 3 connected (see unix_diag)
    std::string bound_path;   // empty when unbound (or abstract)
    bool found = false;
  };

  UnixSocketInfo guest_unix_socket_info(pid_t pid, int fd) const {
    UnixSocketInfo info;
    unsigned long long ino = 0;
    if (!guest_fd_info(pid, fd, nullptr, &ino) || ino == 0) return info;
    FILE* f = std::fopen("/proc/net/unix", "r");
    if (!f) return info;
    char line[512];
    // Header: Num RefCount Protocol Flags Type St Inode Path
    if (!std::fgets(line, sizeof(line), f)) { std::fclose(f); return info; }
    for (int scanned = 0; scanned < 100000 && std::fgets(line, sizeof(line), f);
         ++scanned) {
      unsigned int type = 0;
      unsigned int state = 0;
      unsigned long long inode = 0;
      int path_offset = 0;
      if (std::sscanf(line, "%*s %*x %*x %*x %x %x %llu %n", &type, &state,
                      &inode, &path_offset) < 3)
        continue;
      if (inode != ino) continue;
      info.found = true;
      info.type = static_cast<int>(type);
      info.state = static_cast<int>(state);
      if (path_offset > 0) {
        std::string path(line + path_offset);
        while (!path.empty() &&
               (path.back() == '\n' || path.back() == '\r'))
          path.pop_back();
        info.bound_path = path;
      }
      break;
    }
    std::fclose(f);
    return info;
  }

  // Install `srcfd` (supervisor-owned) into the guest at `guest_fd`,
  // atomically replacing whatever was there.  Deliberately NOT
  // SECCOMP_ADDFD_FLAG_SEND: SEND would answer the notification with
  // the fd number as the syscall return value, but bind/connect must
  // return 0 and inotify_add_watch a watch descriptor.  The guest is
  // still blocked in the trapped syscall, so answering separately
  // with NOTIF_SEND right after is race-free for the calling thread.
  bool install_guest_fd(struct seccomp_notif& req, int srcfd, int guest_fd,
                        bool cloexec) {
    if (!id_valid(req)) return false;
    struct seccomp_notif_addfd addfd {};
    addfd.id = req.id;
    addfd.flags = SECCOMP_ADDFD_FLAG_SETFD;
    addfd.srcfd = static_cast<__u32>(srcfd);
    addfd.newfd = static_cast<__u32>(guest_fd);
    addfd.newfd_flags = cloexec ? O_CLOEXEC : 0;
    return ioctl_retry(SECCOMP_IOCTL_NOTIF_ADDFD, &addfd) >= 0;
  }

  void log_once(bool& flag, const std::string& message) {
    if (flag) return;
    flag = true;
    std::fprintf(stderr, "[parch-shim] %s\n", message.c_str());
  }

  // Android's SELinux policy denies apps /proc/stat, and libgtop
  // abort()s the calling program without it (GNOME Console).  Hand out
  // a well-formed file with the real CPU count and boot time but zero
  // counters.  Returns an fd or -1.
  static int open_synthetic_proc_stat() {
    const int fd = static_cast<int>(
        ::syscall(SYS_memfd_create, "proc-stat", MFD_CLOEXEC));
    if (fd < 0) return -1;
    const std::string zeros = " 0 0 0 0 0 0 0 0 0 0\n";
    std::string text = "cpu " + zeros;
    const long cpus = std::max(1L, ::sysconf(_SC_NPROCESSORS_CONF));
    for (long i = 0; i < cpus; ++i)
      text += "cpu" + std::to_string(i) + zeros;
    struct timespec up {};
    ::clock_gettime(CLOCK_BOOTTIME, &up);
    text += "intr 0\nctxt 0\nbtime " +
            std::to_string(static_cast<long long>(::time(nullptr)) -
                           static_cast<long long>(up.tv_sec)) +
            "\nprocesses 0\nprocs_running 1\nprocs_blocked 0\n";
    if (::write(fd, text.data(), text.size()) !=
            static_cast<ssize_t>(text.size()) ||
        ::lseek(fd, 0, SEEK_SET) != 0) {
      ::close(fd);
      return -1;
    }
    return fd;
  }

  // ---- syscall handlers --------------------------------------------------

  void handle_openat(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    const int dirfd = static_cast<int>(args[0]);
    const int flags = static_cast<int>(args[2]);
    const mode_t mode = static_cast<mode_t>(args[3]);
    std::string guest_path, host_path;
    const bool follow = !(flags & O_NOFOLLOW) &&
                        !((flags & O_CREAT) && (flags & O_EXCL));
    if (const int e = resolve_path_arg(pid, dirfd, args[1], follow, guest_path,
                                       host_path)) {
      return respond_errno(req, e);
    }
    int host_fd;
    do {
      host_fd = ::open(host_path.c_str(), flags, mode);
    } while (host_fd < 0 && errno == EINTR);
    if (host_fd < 0 && errno == EACCES && host_path == "/proc/stat" &&
        (flags & O_ACCMODE) == O_RDONLY) {
      host_fd = open_synthetic_proc_stat();
      if (host_fd < 0) errno = EACCES;
    }
    if (host_fd < 0) {
      const int e = errno;
      log(pid, req.data.nr, guest_path + " -> " + host_path + " : " +
                                std::strerror(e));
      return respond_errno(req, e);
    }
    log(pid, req.data.nr, guest_path + " -> " + host_path);
    if (!id_valid(req)) {
      ::close(host_fd);
      return;
    }
    struct seccomp_notif_addfd addfd {};
    addfd.id = req.id;
    addfd.flags = SECCOMP_ADDFD_FLAG_SEND;
    addfd.srcfd = static_cast<__u32>(host_fd);
    addfd.newfd = 0;
    addfd.newfd_flags = (flags & O_CLOEXEC) ? O_CLOEXEC : 0;
    // ADDFD+SEND atomically installs the fd in the guest and answers
    // the notification with it as the return value.
    if (ioctl_retry(SECCOMP_IOCTL_NOTIF_ADDFD, &addfd) < 0) {
      int e = errno;
      ::close(host_fd);
      // EINPROGRESS / ENOENT mean the notification is already handled,
      // in progress, or cancelled (e.g. guest exited); never overwrite
      // it with respond_errno.
      if (e == EINPROGRESS || e == ENOENT) return;
      // Linux kernels through 6.1 (including Android 6.1 GKI) reject
      // O_PATH fds in SECCOMP_IOCTL_NOTIF_ADDFD.  Retry without O_PATH
      // using O_RDONLY so directory/metadata fds still succeed instead
      // of failing or deadlocking the guest.
      if (flags & O_PATH) {
        const int fallback_flags =
            O_RDONLY | (flags & (O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW |
                                 O_NONBLOCK));
        int rd_fd;
        do {
          rd_fd = ::open(host_path.c_str(), fallback_flags);
        } while (rd_fd < 0 && errno == EINTR);
        if (rd_fd >= 0) {
          addfd.srcfd = static_cast<__u32>(rd_fd);
          const int rc = ioctl_retry(SECCOMP_IOCTL_NOTIF_ADDFD, &addfd);
          e = errno;
          ::close(rd_fd);
          if (rc >= 0 || e == EINPROGRESS || e == ENOENT) return;
        }
      }
      std::fprintf(stderr,
                   "[parch-shim] pid=%d openat ADDFD failed for %s "
                   "(flags=0x%x newfd_flags=0x%x): %s\n",
                   static_cast<int>(pid), host_path.c_str(), flags,
                   static_cast<unsigned int>(addfd.newfd_flags),
                   std::strerror(e));
      return respond_errno(req, e);
    }
    ::close(host_fd);
  }

  // Speed in baud for the CBAUD bits of c_cflag.
  static speed_t baud_from_cflag(tcflag_t cflag) {
    static constexpr struct {
      tcflag_t bits;
      speed_t baud;
    } kBauds[] = {
        {B0, 0},           {B50, 50},         {B75, 75},
        {B110, 110},       {B134, 134},       {B150, 150},
        {B200, 200},       {B300, 300},       {B600, 600},
        {B1200, 1200},     {B1800, 1800},     {B2400, 2400},
        {B4800, 4800},     {B9600, 9600},     {B19200, 19200},
        {B38400, 38400},   {B57600, 57600},   {B115200, 115200},
        {B230400, 230400}, {B460800, 460800}, {B921600, 921600},
    };
    for (const auto& b : kBauds)
      if ((cflag & CBAUD) == b.bits) return b.baud;
    return 38400;  // the kernel's default for a new terminal
  }

  // TCGETS2 / TCSETS2 / TCSETSW2 / TCSETSF2.  glibc 2.42 and later use
  // these for tcgetattr(), tcsetattr() and isatty(), but Android's
  // SELinux policy only lets apps use the original TCGETS family on
  // /dev/pts terminals.  The denial makes isatty() false, so shells
  // start non-interactively: no prompt, line editing or job control.
  // Do the operation here and fall back to the old requests on EACCES.
  void handle_termios2(struct seccomp_notif& req, pid_t pid,
                       const __u64* args) {
    const int guest_fd = static_cast<int>(args[0]);
    const auto request = static_cast<std::uint32_t>(args[1]);
    const std::string fd_path = proc_fd_path(pid, guest_fd);

    // Only the pts side is restricted, and only it can be reopened to
    // reach the same terminal (reopening a master makes a new pty).
    // Everything else runs unmodified in the guest.
    struct stat st {};
    if (::stat(fd_path.c_str(), &st) != 0 || !S_ISCHR(st.st_mode) ||
        major(st.st_rdev) < 136 || major(st.st_rdev) > 143)
      return respond_continue(req);
    const int tty =
        ::open(fd_path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (tty < 0) return respond_continue(req);
    if (!id_valid(req)) {
      ::close(tty);
      return;
    }

    struct termios2 t2 {};
    struct termios t {};
    int error = 0;
    if (request == static_cast<std::uint32_t>(TCGETS2)) {
      if (::ioctl(tty, TCGETS2, &t2) != 0) {
        error = errno;
        if (error == EACCES) {
          error = ::ioctl(tty, TCGETS, &t) != 0 ? errno : 0;
          t2.c_iflag = t.c_iflag;
          t2.c_oflag = t.c_oflag;
          t2.c_cflag = t.c_cflag;
          t2.c_lflag = t.c_lflag;
          t2.c_line = t.c_line;
          std::memcpy(t2.c_cc, t.c_cc, sizeof(t2.c_cc));
          t2.c_ospeed = baud_from_cflag(t.c_cflag);
          // Input speed bits of 0 mean "same as output".
          const tcflag_t in = (t.c_cflag >> IBSHIFT) & CBAUD;
          t2.c_ispeed = in == 0 ? t2.c_ospeed : baud_from_cflag(in);
        }
      }
      if (error == 0 && !write_guest(pid, args[2], &t2, sizeof(t2)))
        error = EFAULT;
    } else if (!read_guest(pid, args[2], &t2, sizeof(t2))) {
      error = EFAULT;
    } else if (::ioctl(tty, static_cast<int>(request), &t2) != 0) {
      error = errno;
      if (error == EACCES) {
        t.c_iflag = t2.c_iflag;
        t.c_oflag = t2.c_oflag;
        t.c_cflag = t2.c_cflag;
        t.c_lflag = t2.c_lflag;
        t.c_line = t2.c_line;
        std::memcpy(t.c_cc, t2.c_cc, sizeof(t.c_cc));
        const int old_request =
            request == static_cast<std::uint32_t>(TCSETS2)    ? TCSETS
            : request == static_cast<std::uint32_t>(TCSETSW2) ? TCSETSW
                                                              : TCSETSF;
        error = ::ioctl(tty, old_request, &t) != 0 ? errno : 0;
      }
    }
    ::close(tty);
    if (error != 0) return respond_errno(req, error);
    respond(req, 0, 0);
  }

  void handle_faccessat(struct seccomp_notif& req, pid_t pid,
                        const __u64* args) {
    const int dirfd = static_cast<int>(args[0]);
    const int mode = static_cast<int>(args[2]);
    const int flags = static_cast<int>(args[3]) &
                      (AT_SYMLINK_NOFOLLOW | AT_EACCESS | AT_EMPTY_PATH);
    std::string guest_path;
    if (const int e = read_guest_string(pid, args[1], guest_path))
      return respond_errno(req, e);
    if (guest_path.empty() && (flags & AT_EMPTY_PATH)) {
      const int fd = ::open(proc_fd_path(pid, dirfd).c_str(),
                            O_PATH | O_CLOEXEC);
      if (fd < 0) return respond_errno(req, errno);
      const int r = ::faccessat(fd, "", mode, flags);
      const int e = errno;
      ::close(fd);
      if (r == 0) return respond(req, 0, 0);
      return respond_errno(req, e);
    }
    std::string host_path;
    if (const int e = resolve_arg(pid, dirfd, guest_path,
                                  !(flags & AT_SYMLINK_NOFOLLOW), host_path))
      return respond_errno(req, e);
    // Bionic's faccessat() rejects AT_EACCESS/AT_SYMLINK_NOFOLLOW with
    // EINVAL on Android (the kernel faccessat(2) has no flags arg, and
    // faccessat2 may be unavailable).  In this single-uid unprivileged
    // sandbox real == effective ids, so retry without AT_EACCESS; for
    // AT_SYMLINK_NOFOLLOW fall back to lstat(F_OK) when applicable.
    int r = ::faccessat(AT_FDCWD, host_path.c_str(), mode, flags);
    if (r != 0 && errno == EINVAL && (flags & AT_EACCESS)) {
      r = ::faccessat(AT_FDCWD, host_path.c_str(), mode, flags & ~AT_EACCESS);
    }
    if (r != 0 && errno == EINVAL && flags == AT_SYMLINK_NOFOLLOW &&
        mode == F_OK) {
      struct stat st {};
      r = ::lstat(host_path.c_str(), &st);
    }
    if (r != 0 && errno == EINVAL && flags != 0) {
      r = ::faccessat(AT_FDCWD, host_path.c_str(), mode, 0);
    }
    respond_result(req, r);
  }

  void handle_newfstatat(struct seccomp_notif& req, pid_t pid,
                         const __u64* args) {
    const int dirfd = static_cast<int>(args[0]);
    const int flags = static_cast<int>(args[3]);
    std::string guest_path;
    if (const int e = read_guest_string(pid, args[1], guest_path))
      return respond_errno(req, e);
    struct stat st {};
    int r;
    if (guest_path.empty() && (flags & AT_EMPTY_PATH)) {
      r = ::fstatat(AT_FDCWD, proc_fd_path(pid, dirfd).c_str(), &st, 0);
    } else {
      std::string host_path;
      if (const int e = resolve_arg(pid, dirfd, guest_path,
                                    !(flags & AT_SYMLINK_NOFOLLOW), host_path))
        return respond_errno(req, e);
      r = ::fstatat(AT_FDCWD, host_path.c_str(), &st,
                    flags & AT_SYMLINK_NOFOLLOW);
    }
    if (r != 0) return respond_errno(req, errno);
    // Guest and host share the architecture, so struct stat layout is
    // identical (aarch64 guest on aarch64 Android; x86_64 in tests).
    if (!write_guest(pid, args[2], &st, sizeof(st)))
      return respond_errno(req, EFAULT);
    respond(req, 0, 0);
  }

  void handle_statx(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    const int dirfd = static_cast<int>(args[0]);
    const int flags = static_cast<int>(args[2]);
    const unsigned int mask = static_cast<unsigned int>(args[3]);
    std::string guest_path;
    if (const int e = read_guest_string(pid, args[1], guest_path))
      return respond_errno(req, e);
    struct statx stx {};
    int r;
    if (guest_path.empty() && (flags & AT_EMPTY_PATH)) {
      const int fd = ::open(proc_fd_path(pid, dirfd).c_str(),
                            O_PATH | O_CLOEXEC);
      if (fd < 0) return respond_errno(req, errno);
      r = ::statx(fd, "", flags | AT_EMPTY_PATH, mask, &stx);
      const int e = errno;
      ::close(fd);
      if (r != 0) return respond_errno(req, e);
    } else {
      std::string host_path;
      if (const int e = resolve_arg(pid, dirfd, guest_path,
                                    !(flags & AT_SYMLINK_NOFOLLOW), host_path))
        return respond_errno(req, e);
      r = ::statx(AT_FDCWD, host_path.c_str(), flags, mask, &stx);
      if (r != 0 && errno == ENOSYS) {
        // statx blocked by the outer seccomp filter: synthesize the
        // basic fields from fstatat (btime/mnt_id stay zero, mask
        // says so).  Better than ENOSYS for callers without fallback.
        struct stat st {};
        if (::fstatat(AT_FDCWD, host_path.c_str(), &st,
                      flags & AT_SYMLINK_NOFOLLOW) != 0)
          return respond_errno(req, errno);
        stx.stx_mask = STATX_BASIC_STATS;
        stx.stx_blksize = static_cast<__u32>(st.st_blksize);
        stx.stx_nlink = static_cast<__u32>(st.st_nlink);
        stx.stx_uid = st.st_uid;
        stx.stx_gid = st.st_gid;
        stx.stx_mode = static_cast<__u16>(st.st_mode);
        stx.stx_ino = st.st_ino;
        stx.stx_size = static_cast<__u64>(st.st_size);
        stx.stx_blocks = static_cast<__u64>(st.st_blocks);
        stx.stx_atime = {st.st_atim.tv_sec,
                         static_cast<__u32>(st.st_atim.tv_nsec), 0};
        stx.stx_mtime = {st.st_mtim.tv_sec,
                         static_cast<__u32>(st.st_mtim.tv_nsec), 0};
        stx.stx_ctime = {st.st_ctim.tv_sec,
                         static_cast<__u32>(st.st_ctim.tv_nsec), 0};
        stx.stx_rdev_major = major(st.st_rdev);
        stx.stx_rdev_minor = minor(st.st_rdev);
        stx.stx_dev_major = major(st.st_dev);
        stx.stx_dev_minor = minor(st.st_dev);
        r = 0;
      }
      if (r != 0) return respond_errno(req, errno);
    }
    if (!write_guest(pid, args[4], &stx, sizeof(stx)))
      return respond_errno(req, EFAULT);
    respond(req, 0, 0);
  }

  void handle_readlinkat(struct seccomp_notif& req, pid_t pid,
                         const __u64* args) {
    const int dirfd = static_cast<int>(args[0]);
    const std::size_t bufsiz = static_cast<std::size_t>(args[3]);
    if (bufsiz == 0) return respond_errno(req, EINVAL);
    std::string guest_path;
    if (const int e = read_guest_string(pid, args[1], guest_path))
      return respond_errno(req, e);
    std::string target;
    if (guest_path.empty()) {
      // readlinkat(fd, "", ...) reads the fd's own target.
      target = readlink_host(proc_fd_path(pid, dirfd));
      if (target.empty()) return respond_errno(req, EBADF);
    } else {
      std::string host_path;
      if (const int e = resolve_arg(pid, dirfd, guest_path,
                                    /*follow_final=*/false, host_path))
        return respond_errno(req, e);
      char buf[PATH_MAX];
      const ssize_t n = ::readlink(host_path.c_str(), buf, sizeof(buf) - 1);
      if (n < 0) return respond_errno(req, errno);
      target.assign(buf, static_cast<std::size_t>(n));
    }
    // Present rootfs-internal targets in guest spelling; symlink
    // contents stored verbatim by the guest pass through unchanged.
    target = strip_host_prefix(target);
    const std::size_t to_write = std::min(bufsiz, target.size());
    if (!write_guest(pid, args[2], target.data(), to_write))
      return respond_errno(req, EFAULT);
    respond(req, static_cast<long long>(to_write), 0);
  }

  void handle_getcwd(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    const std::size_t size = static_cast<std::size_t>(args[1]);
    if (args[0] == 0) return respond_errno(req, EFAULT);
    const std::string host_cwd =
        readlink_host("/proc/" + std::to_string(pid) + "/cwd");
    if (host_cwd.empty()) return respond_errno(req, ESRCH);
    auto tracked = tracked_cwd_.find(pid);
    const std::string guest_cwd =
        tracked != tracked_cwd_.end() ? tracked->second
                                      : strip_host_prefix(host_cwd);
    if (size < guest_cwd.size() + 1) return respond_errno(req, ERANGE);
    if (!write_guest(pid, args[0], guest_cwd.c_str(), guest_cwd.size() + 1))
      return respond_errno(req, EFAULT);
    // Kernel getcwd returns the length including the terminating NUL.
    respond(req, static_cast<long long>(guest_cwd.size() + 1), 0);
  }

  void handle_getid(struct seccomp_notif& req) {
    if (config_.fake_root) return respond(req, 0, 0);
    respond_continue(req);
  }

  void handle_chown(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    if (config_.fake_root) return respond(req, 0, 0);
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, AT_FDCWD, args[0], true,
                                       guest_path, host_path))
      return respond_errno(req, e);
    respond_result(req, ::chown(host_path.c_str(),
                                static_cast<uid_t>(args[1]),
                                static_cast<gid_t>(args[2])));
  }

  void handle_fchownat(struct seccomp_notif& req, pid_t pid,
                       const __u64* args) {
    if (config_.fake_root) return respond(req, 0, 0);
    const int dirfd = static_cast<int>(args[0]);
    const int flags = static_cast<int>(args[4]);
    std::string guest_path;
    if (const int e = read_guest_string(pid, args[1], guest_path))
      return respond_errno(req, e);
    if (guest_path.empty() && (flags & AT_EMPTY_PATH)) {
      const int fd = ::open(proc_fd_path(pid, dirfd).c_str(),
                            O_PATH | O_CLOEXEC);
      if (fd < 0) return respond_errno(req, errno);
      const int r = ::fchownat(fd, "", static_cast<uid_t>(args[2]),
                               static_cast<gid_t>(args[3]), AT_EMPTY_PATH);
      const int e = errno;
      ::close(fd);
      if (r == 0) return respond(req, 0, 0);
      return respond_errno(req, e);
    }
    std::string host_path;
    if (const int e = resolve_arg(pid, dirfd, guest_path,
                                  !(flags & AT_SYMLINK_NOFOLLOW), host_path))
      return respond_errno(req, e);
    respond_result(req, ::fchownat(AT_FDCWD, host_path.c_str(),
                                   static_cast<uid_t>(args[2]),
                                   static_cast<gid_t>(args[3]),
                                   flags & AT_SYMLINK_NOFOLLOW));
  }

  void handle_chmod(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    if (config_.fake_root) return respond(req, 0, 0);
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, AT_FDCWD, args[0], true,
                                       guest_path, host_path))
      return respond_errno(req, e);
    respond_result(
        req, ::chmod(host_path.c_str(), static_cast<mode_t>(args[1])));
  }

  void handle_fchmodat(struct seccomp_notif& req, pid_t pid,
                       const __u64* args) {
    if (config_.fake_root) return respond(req, 0, 0);
    const int flags = static_cast<int>(args[3]);
    if (flags & AT_SYMLINK_NOFOLLOW) return respond_errno(req, EINVAL);
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, static_cast<int>(args[0]), args[1],
                                       true, guest_path, host_path))
      return respond_errno(req, e);
    respond_result(req, ::fchmodat(AT_FDCWD, host_path.c_str(),
                                   static_cast<mode_t>(args[2]), 0));
  }

  void handle_mkdirat(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, static_cast<int>(args[0]), args[1],
                                       /*follow_final=*/false, guest_path,
                                       host_path))
      return respond_errno(req, e);
    respond_result(
        req, ::mkdir(host_path.c_str(), static_cast<mode_t>(args[2])));
  }

  void handle_unlinkat(struct seccomp_notif& req, pid_t pid,
                       const __u64* args) {
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, static_cast<int>(args[0]), args[1],
                                       /*follow_final=*/false, guest_path,
                                       host_path))
      return respond_errno(req, e);
    respond_result(req, ::unlinkat(AT_FDCWD, host_path.c_str(),
                                   static_cast<int>(args[2]) & AT_REMOVEDIR));
  }

  void handle_renameat(struct seccomp_notif& req, pid_t pid, const __u64* args,
                       unsigned int flags) {
    std::string old_guest, old_host, new_guest, new_host;
    if (const int e = resolve_path_arg(pid, static_cast<int>(args[0]), args[1],
                                       /*follow_final=*/false, old_guest,
                                       old_host))
      return respond_errno(req, e);
    if (const int e = resolve_path_arg(pid, static_cast<int>(args[2]), args[3],
                                       /*follow_final=*/false, new_guest,
                                       new_host))
      return respond_errno(req, e);
#ifdef SYS_renameat2
    const long r = ::syscall(SYS_renameat2, AT_FDCWD, old_host.c_str(),
                             AT_FDCWD, new_host.c_str(), flags);
    if (r == 0) return respond(req, 0, 0);
    const int e = errno;
    // renameat2 may be blocked by the outer seccomp filter (SIGSYS
    // guard turns the trap into ENOSYS); plain renameat covers the
    // flagless case, which is what glibc rename() issues.
    if (e == ENOSYS && flags == 0)
      return respond_result(req, ::rename(old_host.c_str(), new_host.c_str()));
    return respond_errno(req, e);
#else
    if (flags != 0) return respond_errno(req, EINVAL);
    respond_result(req, ::rename(old_host.c_str(), new_host.c_str()));
#endif
  }

  void handle_symlinkat(struct seccomp_notif& req, pid_t pid,
                        const __u64* args) {
    std::string target;
    if (const int e = read_guest_string(pid, args[0], target))
      return respond_errno(req, e);
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, static_cast<int>(args[1]), args[2],
                                       /*follow_final=*/false, guest_path,
                                       host_path))
      return respond_errno(req, e);
    // The target is stored verbatim: a guest symlink to /usr/lib/... must
    // keep its guest spelling, and the resolver re-roots it on use.
    respond_result(req, ::symlink(target.c_str(), host_path.c_str()));
  }

  void handle_linkat(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    const int flags = static_cast<int>(args[4]);
    std::string old_guest;
    if (const int e = read_guest_string(pid, args[1], old_guest))
      return respond_errno(req, e);
    std::string old_host;
    int old_flags = 0;
    if (old_guest.empty() && (flags & AT_EMPTY_PATH)) {
      old_host = proc_fd_path(pid, static_cast<int>(args[0]));
      old_flags = AT_SYMLINK_FOLLOW;
    } else if (const int e = resolve_arg(pid, static_cast<int>(args[0]),
                                         old_guest,
                                         (flags & AT_SYMLINK_FOLLOW) != 0,
                                         old_host)) {
      return respond_errno(req, e);
    }
    std::string new_guest, new_host;
    if (const int e = resolve_path_arg(pid, static_cast<int>(args[2]), args[3],
                                       /*follow_final=*/false, new_guest,
                                       new_host))
      return respond_errno(req, e);
    respond_result(req, ::linkat(AT_FDCWD, old_host.c_str(), AT_FDCWD,
                                 new_host.c_str(), old_flags));
  }

  void handle_truncate(struct seccomp_notif& req, pid_t pid,
                       const __u64* args) {
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, AT_FDCWD, args[0], true,
                                       guest_path, host_path))
      return respond_errno(req, e);
    respond_result(req, ::truncate(host_path.c_str(),
                                   static_cast<off_t>(args[1])));
  }

  void handle_utimensat(struct seccomp_notif& req, pid_t pid,
                        const __u64* args) {
    const int dirfd = static_cast<int>(args[0]);
    const int flags = static_cast<int>(args[3]);
    struct timespec times[2];
    const struct timespec* times_ptr = nullptr;
    if (args[2] != 0) {
      if (!read_guest(pid, args[2], times, sizeof(times)))
        return respond_errno(req, EFAULT);
      times_ptr = times;
    }
    std::string guest_path;
    if (const int e = read_guest_string(pid, args[1], guest_path))
      return respond_errno(req, e);
    if (guest_path.empty()) {
      const int fd = ::open(proc_fd_path(pid, dirfd).c_str(),
                            O_PATH | O_CLOEXEC);
      if (fd < 0) return respond_errno(req, errno);
      const int r = ::utimensat(fd, "", times_ptr, AT_EMPTY_PATH);
      const int e = errno;
      ::close(fd);
      if (r == 0) return respond(req, 0, 0);
      return respond_errno(req, e);
    }
    std::string host_path;
    if (const int e = resolve_arg(pid, dirfd, guest_path,
                                  !(flags & AT_SYMLINK_NOFOLLOW), host_path))
      return respond_errno(req, e);
    respond_result(req, ::utimensat(AT_FDCWD, host_path.c_str(), times_ptr,
                                    flags & AT_SYMLINK_NOFOLLOW));
  }

  void handle_mknodat(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, static_cast<int>(args[0]), args[1],
                                       /*follow_final=*/false, guest_path,
                                       host_path))
      return respond_errno(req, e);
    respond_result(req, ::mknodat(AT_FDCWD, host_path.c_str(),
                                  static_cast<mode_t>(args[2]),
                                  static_cast<dev_t>(args[3])));
  }

  void remember_cwd(pid_t pid, const std::string& guest_cwd) {
    if (tracked_cwd_.size() > 8192) tracked_cwd_.clear();
    tracked_cwd_[pid] = guest_cwd;
  }

  void handle_chdir(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    std::string guest_path;
    if (const int e = read_guest_string(pid, args[0], guest_path))
      return respond_errno(req, e);
    if (guest_path.empty()) return respond_errno(req, ENOENT);
    // Already a host path (preload-transformed chdir, or passthrough):
    // let the kernel do it, and remember the guest spelling.
    if (is_within_rootfs(config_.rootfs, guest_path) ||
        is_passthrough(guest_path) ||
        is_mapped_host_path(guest_path)) {
      remember_cwd(pid, strip_host_prefix(normalize_guest_path(guest_path)));
      return respond_continue(req);
    }
    // Guest path: verify the target directory inside the rootfs and
    // record the guest cwd.  The guest's host cwd deliberately does
    // not move (the guest path may not exist on the Android host at
    // all, e.g. /home/parch); relative path syscalls and getcwd()
    // consult tracked_cwd_ instead.  The preload interposer's chdir()
    // takes the host-path branch above and really moves the process,
    // which keeps /proc/<pid>/cwd truthful for fork inheritance.
    std::string host_path;
    if (const int e = resolve_arg(pid, AT_FDCWD, guest_path, true, host_path))
      return respond_errno(req, e);
    struct stat st {};
    if (::stat(host_path.c_str(), &st) != 0) return respond_errno(req, errno);
    if (!S_ISDIR(st.st_mode)) return respond_errno(req, ENOTDIR);
    std::string cwd = "/";
    (void)guest_dir_for(pid, AT_FDCWD, cwd);
    const std::string absolute =
        guest_path.front() == '/'
            ? normalize_guest_path(guest_path)
            : normalize_guest_path(cwd + "/" + guest_path);
    remember_cwd(pid, absolute);
    log(pid, req.data.nr, guest_path + " (tracked guest cwd " + absolute + ")");
    respond(req, 0, 0);
  }

  void handle_fchdir(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    // The fd already names a host directory; let the kernel move the
    // process, and remember the guest spelling for getcwd/relative
    // resolution consistency.
    std::string guest_dir;
    if (guest_dir_for(pid, static_cast<int>(args[0]), guest_dir) == 0)
      remember_cwd(pid, guest_dir);
    respond_continue(req);
  }

  void handle_statfs(struct seccomp_notif& req, pid_t pid, const __u64* args) {
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, AT_FDCWD, args[0], true,
                                       guest_path, host_path))
      return respond_errno(req, e);
    struct statfs st {};
    if (::statfs(host_path.c_str(), &st) != 0) return respond_errno(req, errno);
    if (!write_guest(pid, args[1], &st, sizeof(st)))
      return respond_errno(req, EFAULT);
    respond(req, 0, 0);
  }

  void handle_inotify_add_watch(struct seccomp_notif& req, pid_t pid,
                                const __u64* args) {
    const int guest_fd = static_cast<int>(args[0]);
    const std::uint32_t mask = static_cast<std::uint32_t>(args[2]);
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, AT_FDCWD, args[1], true,
                                       guest_path, host_path))
      return respond_errno(req, e);
    // Preferred: add the watch on a pidfd_getfd duplicate of the
    // guest's inotify instance (same technique as bind/connect): the
    // watch descriptor is valid in the guest because it is the same
    // instance.
    const int pidfd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
    if (pidfd >= 0) {
      const int dup_fd =
          static_cast<int>(::syscall(SYS_pidfd_getfd, pidfd, guest_fd, 0));
      const int dup_errno = errno;
      ::close(pidfd);
      if (dup_fd >= 0) {
        const int wd = ::inotify_add_watch(dup_fd, host_path.c_str(), mask);
        const int e = errno;
        ::close(dup_fd);
        if (wd < 0) return respond_errno(req, e);
        return respond(req, wd, 0);
      }
      log(pid, req.data.nr,
          std::string("pidfd_getfd failed: ") + std::strerror(dup_errno) +
              ", falling back to supervisor inotify instance");
    }

    // Fallback (pidfd blocked by the outer seccomp filter, the
    // Android case): the supervisor owns the inotify instance and
    // installs it into the guest at the same fd number.  Later
    // add_watch calls on that fd reuse the tracked instance, so
    // watches accumulate exactly as the guest expects; the inode
    // check detects the guest closing the fd and reusing the number
    // for a fresh instance.  Known limitation: watches the guest
    // somehow added before the first trapped add_watch (impossible
    // while the filter is installed -- every add_watch is trapped)
    // would be lost when the instance is replaced.
    long fd_flags = 0;
    unsigned long long guest_ino = 0;
    (void)guest_fd_info(pid, guest_fd, &fd_flags, &guest_ino);
    const auto key = std::make_pair(pid, guest_fd);
    auto tracked = inotify_instances_.find(key);
    if (tracked != inotify_instances_.end()) {
      if (guest_ino != 0 && tracked->second.inode == guest_ino) {
        const int wd = ::inotify_add_watch(tracked->second.supervisor_fd,
                                           host_path.c_str(), mask);
        if (wd < 0) return respond_errno(req, errno);
        return respond(req, wd, 0);
      }
      ::close(tracked->second.supervisor_fd);
      inotify_instances_.erase(tracked);
    }
    const bool cloexec = (fd_flags & O_CLOEXEC) != 0;
    const int instance = ::inotify_init1(
        ((fd_flags & O_NONBLOCK) ? IN_NONBLOCK : 0) |
        (cloexec ? IN_CLOEXEC : 0));
    if (instance < 0) return respond_errno(req, errno);
    const int wd = ::inotify_add_watch(instance, host_path.c_str(), mask);
    if (wd < 0) {
      const int e = errno;
      ::close(instance);
      return respond_errno(req, e);
    }
    if (!install_guest_fd(req, instance, guest_fd, cloexec)) {
      const int e = errno;
      ::close(instance);
      return respond_errno(req, e ? e : EIO);
    }
    struct stat st {};
    const unsigned long long inode =
        ::fstat(instance, &st) == 0 ? static_cast<unsigned long long>(st.st_ino)
                                    : 0;
    if (inotify_instances_.size() > 1024) {
      for (auto& [old_key, old] : inotify_instances_) {
        (void)old_key;
        ::close(old.supervisor_fd);
      }
      inotify_instances_.clear();
    }
    inotify_instances_[key] = {instance, inode};
    log_once(logged_setfd_inotify_,
             "inotify_add_watch via supervisor-owned instance installed "
             "with SECCOMP_ADDFD_FLAG_SETFD (pidfd_getfd unavailable)");
    respond(req, wd, 0);
  }

  void handle_utime(struct seccomp_notif& req, pid_t pid, const __u64* args,
                    bool is_utimes) {
    std::string guest_path, host_path;
    if (const int e = resolve_path_arg(pid, AT_FDCWD, args[0], true,
                                       guest_path, host_path))
      return respond_errno(req, e);
    struct timespec times[2];
    const struct timespec* times_ptr = nullptr;
    if (args[1] != 0) {
      if (is_utimes) {
        struct timeval tv[2];
        if (!read_guest(pid, args[1], tv, sizeof(tv)))
          return respond_errno(req, EFAULT);
        for (int i = 0; i < 2; ++i) {
          times[i].tv_sec = tv[i].tv_sec;
          times[i].tv_nsec = tv[i].tv_usec * 1000;
        }
      } else {
        // struct utimbuf { time_t actime; time_t modtime; }
        std::int64_t buf[2];
        if (!read_guest(pid, args[1], buf, sizeof(buf)))
          return respond_errno(req, EFAULT);
        times[0] = {static_cast<time_t>(buf[0]), 0};
        times[1] = {static_cast<time_t>(buf[1]), 0};
      }
      times_ptr = times;
    }
    respond_result(req,
                   ::utimensat(AT_FDCWD, host_path.c_str(), times_ptr, 0));
  }

  void handle_bind_connect(struct seccomp_notif& req, pid_t pid,
                           const __u64* args, bool is_bind) {
    const int sockfd = static_cast<int>(args[0]);
    const socklen_t addrlen = static_cast<socklen_t>(args[2]);
    struct sockaddr_un addr {};
    if (addrlen < sizeof(sa_family_t)) return respond_continue(req);
    const std::size_t to_read = std::min<std::size_t>(addrlen, sizeof(addr));
    if (!read_guest(pid, args[1], &addr, to_read))
      return respond_errno(req, EFAULT);
    if (addr.sun_family != AF_UNIX) {
      // TCP/IP etc. share Android's network namespace: untouched.
      return respond_continue(req);
    }
    const std::size_t path_offset = offsetof(struct sockaddr_un, sun_path);
    if (addrlen <= path_offset) return respond_continue(req);  // unnamed
    if (addr.sun_path[0] == '\0') {
      return respond_continue(req);  // abstract socket: no filesystem path
    }
    const std::size_t max_len =
        std::min<std::size_t>(addrlen - path_offset, sizeof(addr.sun_path));
    std::size_t len = 0;
    while (len < max_len && addr.sun_path[len] != '\0') ++len;
    const std::string guest_path(addr.sun_path, len);

    std::string host_path;
    // bind() creates the socket file (do not follow a final symlink);
    // connect() follows symlinks to the socket.
    if (const int e = resolve_arg(pid, AT_FDCWD, guest_path, !is_bind,
                                  host_path))
      return respond_errno(req, e);
    if (host_path.size() >= sizeof(addr.sun_path))
      return respond_errno(req, ENAMETOOLONG);

    struct sockaddr_un host_addr {};
    host_addr.sun_family = AF_UNIX;
    std::memcpy(host_addr.sun_path, host_path.c_str(), host_path.size() + 1);
    const socklen_t host_len = static_cast<socklen_t>(
        path_offset + host_path.size() + 1);

    // Preferred: perform bind/connect on a pidfd_getfd duplicate of the
    // guest socket.  The duplicate shares the same socket, so the
    // operation takes effect for the guest, and we never have to fit
    // the longer host path into the guest's sockaddr buffer (callers
    // often pass addrlen trimmed to the guest path length, e.g. D-Bus).
    const int pidfd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
    if (pidfd >= 0) {
      const int dup_fd = static_cast<int>(
          ::syscall(SYS_pidfd_getfd, pidfd, sockfd, 0));
      const int dup_errno = errno;
      ::close(pidfd);
      if (dup_fd >= 0) {
        const int r = is_bind
                          ? ::bind(dup_fd,
                                   reinterpret_cast<struct sockaddr*>(&host_addr),
                                   host_len)
                          : ::connect(dup_fd,
                                      reinterpret_cast<struct sockaddr*>(&host_addr),
                                      host_len);
        const int e = errno;
        ::close(dup_fd);
        log(pid, req.data.nr, guest_path + " -> " + host_path);
        if (r == 0) return respond(req, 0, 0);
        return respond_errno(req, e);
      }
      log(pid, req.data.nr,
          std::string("pidfd_getfd failed: ") + std::strerror(dup_errno) +
              ", falling back to sockaddr rewrite");
    }

    // Fallback 1 (the Android case, pidfd_getfd blocked by the outer
    // seccomp filter): create a replacement socket in the supervisor,
    // bind/connect it to the translated host path, and install it
    // into the guest at the same fd number with
    // SECCOMP_ADDFD_FLAG_SETFD.  Socket type and bound state come
    // from /proc/net/unix, O_NONBLOCK/O_CLOEXEC from fdinfo (see
    // guest_unix_socket_info).  Socket options the guest set before
    // bind/connect (timeouts, SO_REUSEADDR, credentials) do not
    // survive replacement; for AF_UNIX session sockets (Wayland,
    // D-Bus, PipeWire) that is acceptable, and it beats not starting.
    const UnixSocketInfo sock_info = guest_unix_socket_info(pid, sockfd);
    const bool already_bound = sock_info.found && !sock_info.bound_path.empty();
    if (is_bind && already_bound) {
      // Kernel semantics: bind on an already-bound socket is EINVAL;
      // a fresh replacement socket would wrongly succeed.
      return respond_errno(req, EINVAL);
    }
    if (!is_bind && sock_info.found && sock_info.state == 3 &&
        sock_info.type != SOCK_DGRAM) {
      return respond_errno(req, EISCONN);
    }
    // A bound datagram client (bind then connect) would lose its
    // bound address on replacement.  Prefer the sockaddr rewrite
    // (fallback 2, preserves the fd) when it fits; otherwise rebind
    // the replacement to the same host path below.
    const bool rewrite_fits =
        path_offset + host_path.size() + 1 <= addrlen;
    if (!(already_bound && rewrite_fits)) {
      long fd_flags = 0;
      (void)guest_fd_info(pid, sockfd, &fd_flags, nullptr);
      const bool cloexec = (fd_flags & O_CLOEXEC) != 0;
      const bool nonblock = (fd_flags & O_NONBLOCK) != 0;
      const int replacement = ::socket(
          AF_UNIX,
          sock_info.type | (cloexec ? SOCK_CLOEXEC : 0) |
              (nonblock ? SOCK_NONBLOCK : 0),
          0);
      if (replacement >= 0) {
        int r = 0;
        int e = 0;
        if (!is_bind && already_bound) {
          // Rebind to the guest's existing bound host path.  The old
          // socket file must go first; datagrams queued on the old
          // socket are lost (documented limitation).
          struct sockaddr_un bound_addr {};
          bound_addr.sun_family = AF_UNIX;
          if (sock_info.bound_path.size() < sizeof(bound_addr.sun_path)) {
            std::memcpy(bound_addr.sun_path, sock_info.bound_path.c_str(),
                        sock_info.bound_path.size() + 1);
            ::unlink(sock_info.bound_path.c_str());
            r = ::bind(replacement,
                       reinterpret_cast<struct sockaddr*>(&bound_addr),
                       static_cast<socklen_t>(path_offset +
                                              sock_info.bound_path.size() + 1));
            e = errno;
          } else {
            r = -1;
            e = ENAMETOOLONG;
          }
        }
        if (r == 0) {
          r = is_bind
                  ? ::bind(replacement,
                           reinterpret_cast<struct sockaddr*>(&host_addr),
                           host_len)
                  : ::connect(replacement,
                              reinterpret_cast<struct sockaddr*>(&host_addr),
                              host_len);
          e = errno;
        }
        if (r != 0 && (is_bind || e != EINPROGRESS)) {
          // Real bind/connect failure: report it, guest fd untouched.
          ::close(replacement);
          log(pid, req.data.nr, guest_path + " -> " + host_path + " : " +
                                    std::strerror(e));
          return respond_errno(req, e);
        }
        if (install_guest_fd(req, replacement, sockfd, cloexec)) {
          ::close(replacement);
          log_once(logged_setfd_socket_,
                   "bind/connect via supervisor-created socket installed "
                   "with SECCOMP_ADDFD_FLAG_SETFD (pidfd_getfd "
                   "unavailable)");
          log(pid, req.data.nr, guest_path + " -> " + host_path);
          if (r == 0) return respond(req, 0, 0);
          return respond_errno(req, EINPROGRESS);
        }
        // Install failed (guest died, or kernel without SETFD): do
        // not leave a bound socket file behind for the rewrite
        // fallback to trip over with EADDRINUSE.
        ::close(replacement);
        if (is_bind) ::unlink(host_path.c_str());
        log(pid, req.data.nr,
            "SECCOMP_ADDFD_FLAG_SETFD install failed, falling back to "
            "sockaddr rewrite");
      }
    }

    // Fallback 2: rewrite the guest sockaddr in place and continue,
    // when the host path fits the buffer the guest actually passed.
    // Preserves the guest fd exactly (options, bound address), at the
    // cost of mutating the guest's sockaddr buffer.
    if (!rewrite_fits) return respond_errno(req, ENAMETOOLONG);
    std::vector<char> rewritten(addrlen, '\0');
    std::memcpy(rewritten.data(), &host_addr,
                path_offset + host_path.size() + 1);
    if (!write_guest(pid, args[1], rewritten.data(), rewritten.size()))
      return respond_errno(req, EFAULT);
    respond_continue(req);
  }

  void handle_exec(struct seccomp_notif& req, pid_t pid, __u64 path_addr,
                   __u64 envp_addr) {
    // The launcher-planned first exec: allowed exactly once, for the
    // initial child only, so the bypass marker never has to live in
    // the session environment.
    if (config_.initial_exec_pid != 0 && pid == config_.initial_exec_pid &&
        !initial_exec_used_) {
      initial_exec_used_ = true;
      log(pid, req.data.nr, "initial planned exec -> CONTINUE");
      return respond_continue(req);
    }
    // Transformed execs (preload interposer) carry the marker in the
    // envp they pass to execve; the preload constructor removes it from
    // the new image's environ, so it does not leak to children.  Note
    // this is a routing marker, not a security boundary against the
    // guest itself: the Android app sandbox still bounds whatever the
    // guest execs.
    if (envp_addr != 0) {
      for (int i = 0; i < 1024; ++i) {
        __u64 entry = 0;
        if (!read_guest(pid, envp_addr + i * sizeof(entry), &entry,
                        sizeof(entry)))
          break;
        if (entry == 0) break;
        std::string var;
        if (read_guest_string(pid, entry, var) == 0 &&
            var == "PARCH_EXEC_BYPASS=1") {
          return respond_continue(req);
        }
      }
    }
    std::string guest_path;
    (void)read_guest_string(pid, path_addr, guest_path);
    log(pid, req.data.nr,
        "untransformed exec of " + guest_path +
            " -> EACCES (direct-syscall exec bypassing the preload "
            "interposer is a documented v0.1 limitation)");
    respond_errno(req, EACCES);
  }

  int listener_fd_;
  NotifConfig config_;
  bool initial_exec_used_ = false;
  // Cached /proc/<pid>/mem fds for guest memory access (see
  // guest_mem_fd).  Supervisor is single-threaded.
  std::map<pid_t, int> mem_fds_;
  int last_guest_mem_errno_ = 0;
  bool logged_proc_mem_failure_ = false;
  bool logged_setfd_socket_ = false;
  bool logged_setfd_inotify_ = false;
  // Guest inotify instances the supervisor created via the SETFD
  // fallback, keyed by (guest pid, guest fd): later add_watch calls
  // on the same fd must add to the same instance or earlier watches
  // would be lost.  Validated against the fd's inode so fd reuse by
  // a new instance is detected.  The supervisor keeps its copy open;
  // bounded, cleared wholesale past a sane session size.
  struct InotifyInstance {
    int supervisor_fd;
    unsigned long long inode;
  };
  std::map<std::pair<pid_t, int>, InotifyInstance> inotify_instances_;
  // Guest cwd per guest tid, for chdir() calls the supervisor answers
  // itself (see handle_chdir).  Bounded; cleared wholesale if it ever
  // grows past a sane session size (pid reuse makes stale entries a
  // correctness risk, so this is a cache, not a registry).
  std::map<pid_t, std::string> tracked_cwd_;
};

#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif

#ifndef PTRACE_EVENT_SECCOMP
#define PTRACE_EVENT_SECCOMP 7
#endif

// Kernel ABI layout for aarch64 user_pt_regs (avoids glibc/bionic
// header differences for PTRACE_GETREGSET / NT_PRSTATUS).
#if defined(__aarch64__)
struct parch_aarch64_pt_regs {
  __u64 regs[31];
  __u64 sp;
  __u64 pc;
  __u64 pstate;
};
#endif

// Read/write guest memory during a PTRACE_EVENT_SECCOMP stop (opens
// /proc/<pid>/mem directly so we never hit a stale cached fd across
// execve).
ssize_t ptrace_mem_read(pid_t pid, __u64 addr, void* buf, std::size_t len) {
  const std::string path = "/proc/" + std::to_string(pid) + "/mem";
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    const ssize_t n = ::pread(fd, buf, len, static_cast<off_t>(addr));
    ::close(fd);
    if (n >= 0) return n;
  }
  struct iovec local { buf, len };
  struct iovec remote { reinterpret_cast<void*>(static_cast<uintptr_t>(addr)),
                        len };
  return ::process_vm_readv(pid, &local, 1, &remote, 1, 0);
}

bool ptrace_mem_write(pid_t pid, __u64 addr, const void* buf, std::size_t len) {
  const std::string path = "/proc/" + std::to_string(pid) + "/mem";
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd >= 0) {
    std::size_t done = 0;
    bool ok = true;
    while (done < len) {
      const ssize_t n = ::pwrite(fd, static_cast<const char*>(buf) + done,
                                 len - done, static_cast<off_t>(addr + done));
      if (n <= 0) {
        if (n < 0 && errno == EINTR) continue;
        ok = false;
        break;
      }
      done += static_cast<std::size_t>(n);
    }
    ::close(fd);
    if (ok) return true;
  }
  struct iovec local { const_cast<void*>(buf), len };
  struct iovec remote { reinterpret_cast<void*>(static_cast<uintptr_t>(addr)),
                        len };
  return ::process_vm_writev(pid, &local, 1, &remote, 1, 0) ==
         static_cast<ssize_t>(len);
}

bool ptrace_read_cstr(pid_t pid, __u64 addr, std::string& out) {
  out.clear();
  if (addr == 0) return false;
  char chunk[256];
  while (out.size() <= PATH_MAX * 2) {
    const ssize_t n = ptrace_mem_read(pid, addr + out.size(), chunk,
                                      sizeof(chunk));
    if (n <= 0) {
      char one = 0;
      if (ptrace_mem_read(pid, addr + out.size(), &one, 1) != 1) return false;
      if (one == '\0') return true;
      out.push_back(one);
      continue;
    }
    for (ssize_t i = 0; i < n; ++i) {
      if (chunk[i] == '\0') return true;
      out.push_back(chunk[i]);
    }
  }
  return false;
}

bool ptrace_read_strvec(pid_t pid, __u64 arr_addr,
                        std::vector<std::string>& out, std::size_t max_items) {
  out.clear();
  if (arr_addr == 0) return true;
  for (std::size_t i = 0; i < max_items; ++i) {
    __u64 ptr = 0;
    if (ptrace_mem_read(pid, arr_addr + i * sizeof(ptr), &ptr, sizeof(ptr)) !=
        static_cast<ssize_t>(sizeof(ptr))) {
      return false;
    }
    if (ptr == 0) return true;
    std::string s;
    if (!ptrace_read_cstr(pid, ptr, s)) return false;
    out.push_back(std::move(s));
  }
  return true;
}

// Rewrite a direct-syscall execve/execveat (one that bypassed
// libparch_exec_preload.so, such as Rust std::process::Command in
// glycin loaders) into a host ld-linux invocation by placing the new
// argv/envp/strings below the guest's current stack pointer.
void handle_exec_trace(pid_t pid, const NotifConfig& config,
                       bool& initial_exec_used) {
#if defined(__aarch64__)
  parch_aarch64_pt_regs regs {};
  struct iovec iov { &regs, sizeof(regs) };
  if (::ptrace(PTRACE_GETREGSET, pid,
               reinterpret_cast<void*>(static_cast<uintptr_t>(NT_PRSTATUS)),
               &iov) != 0) {
    std::fprintf(stderr,
                 "[parch-shim] exec pid=%d DENIED GETREGSET failed "
                 "errno=%s\n",
                 static_cast<int>(pid), std::strerror(errno));
    return;
  }
  const int nr = static_cast<int>(regs.regs[8]);
#ifdef __NR_execveat
  const bool is_execveat = (nr == __NR_execveat);
#else
  const bool is_execveat = false;
#endif
  const __u64 path_addr = is_execveat ? regs.regs[1] : regs.regs[0];
  const __u64 argv_addr = is_execveat ? regs.regs[2] : regs.regs[1];
  const __u64 envp_addr = is_execveat ? regs.regs[3] : regs.regs[2];
  const __u64 sp = regs.sp;
#elif defined(__x86_64__)
  struct user_regs_struct regs {};
  struct iovec iov { &regs, sizeof(regs) };
  if (::ptrace(PTRACE_GETREGSET, pid,
               reinterpret_cast<void*>(static_cast<uintptr_t>(NT_PRSTATUS)),
               &iov) != 0) {
    std::fprintf(stderr,
                 "[parch-shim] exec pid=%d DENIED GETREGSET failed "
                 "errno=%s\n",
                 static_cast<int>(pid), std::strerror(errno));
    return;
  }
  const int nr = static_cast<int>(regs.orig_rax);
#ifdef __NR_execveat
  const bool is_execveat = (nr == __NR_execveat);
#else
  const bool is_execveat = false;
#endif
  const __u64 path_addr = is_execveat ? regs.rsi : regs.rdi;
  const __u64 argv_addr = is_execveat ? regs.rdx : regs.rsi;
  const __u64 envp_addr = is_execveat ? regs.r10 : regs.rdx;
  const __u64 sp = regs.rsp;
#else
#error "parch-shim supports aarch64 (Android guest) and x86_64 (host tests)"
#endif

  if (config.initial_exec_pid != 0 && pid == config.initial_exec_pid &&
      !initial_exec_used) {
    initial_exec_used = true;
    std::fprintf(stderr, "[parch-shim] exec pid=%d initial planned exec\n",
                 static_cast<int>(pid));
    return;
  }

  std::string guest_path;
  const bool have_path =
      ptrace_read_cstr(pid, path_addr, guest_path) && !guest_path.empty();
  std::vector<std::string> env;
  if (!ptrace_read_strvec(pid, envp_addr, env, 1024)) {
    std::fprintf(stderr,
                 "[parch-shim] exec pid=%d path=%s DENIED-UNREADABLE-ENV "
                 "(exec proceeds unrewritten and will likely fail)\n",
                 static_cast<int>(pid),
                 have_path ? guest_path.c_str() : "(unreadable)");
    return;
  }
  for (const auto& e : env) {
    if (e == "PARCH_EXEC_BYPASS=1") {
      std::fprintf(stderr,
                   "[parch-shim] exec pid=%d path=%s preload-transformed\n",
                   static_cast<int>(pid),
                   have_path ? guest_path.c_str() : "(unreadable)");
      return;
    }
  }

  if (!have_path) {
    std::fprintf(stderr,
                 "[parch-shim] exec pid=%d DENIED-UNREADABLE-PATH "
                 "(exec proceeds unrewritten and will likely fail)\n",
                 static_cast<int>(pid));
    return;
  }
  std::vector<std::string> guest_argv;
  (void)ptrace_read_strvec(pid, argv_addr, guest_argv, 1024);

  // Determine guest cwd from /proc/<pid>/cwd (best-effort).
  std::string guest_cwd = "/";
  char cwd_buf[PATH_MAX];
  const ssize_t cwd_len =
      ::readlink(("/proc/" + std::to_string(pid) + "/cwd").c_str(), cwd_buf,
                 sizeof(cwd_buf) - 1);
  if (cwd_len > 0) {
    cwd_buf[cwd_len] = '\0';
    guest_cwd = strip_rootfs_prefix(config.rootfs, cwd_buf);
  }

  auto planned =
      plan_exec(config.rootfs, guest_path, guest_argv, env, guest_cwd);
  if (!planned) {
    std::fprintf(stderr,
                 "[parch-shim] exec pid=%d path=%s DENIED plan failed: %s "
                 "(exec proceeds unrewritten and will likely fail)\n",
                 static_cast<int>(pid), guest_path.c_str(),
                 planned.error.c_str());
    return;
  }

  // Ensure bypass marker is present; also restore PARCH_ROOTFS and
  // LD_PRELOAD if the caller cleared env (e.g. glycin's env_clear()).
  auto has_env_key = [&env](const std::string& key) {
    const std::string prefix = key + "=";
    for (const auto& e : env) {
      if (e.rfind(prefix, 0) == 0) return true;
    }
    return false;
  };
  env.push_back("PARCH_EXEC_BYPASS=1");
  if (!has_env_key("PARCH_ROOTFS")) {
    env.push_back("PARCH_ROOTFS=" + config.rootfs);
  }
  if (!has_env_key("LD_PRELOAD") &&
      ::access((config.rootfs + "/usr/lib/parch/libparch_exec_preload.so")
                   .c_str(),
               F_OK) == 0) {
    env.push_back("LD_PRELOAD=/usr/lib/parch/libparch_exec_preload.so");
  }

  // Serialize into a single buffer written below guest sp (past the
  // 128-byte red zone, 16-byte aligned).
  const std::vector<std::string>& new_argv = planned.plan->host_argv;
  const std::size_t ptr_table_size =
      (new_argv.size() + 1 + env.size() + 1) * sizeof(__u64);
  std::size_t str_size = planned.plan->host_executable.size() + 1;
  for (const auto& a : new_argv) str_size += a.size() + 1;
  for (const auto& e : env) str_size += e.size() + 1;
  const std::size_t total = (ptr_table_size + str_size + 15) & ~std::size_t{15};
  if (sp < total + 256 || total > 1024 * 1024) return;

  const __u64 base = (sp - 128 - total) & ~__u64{15};
  std::vector<char> blob(total, 0);
  std::size_t str_off = ptr_table_size;
  auto push_str = [&](const std::string& s) -> __u64 {
    std::memcpy(blob.data() + str_off, s.c_str(), s.size() + 1);
    const __u64 addr = base + str_off;
    str_off += s.size() + 1;
    return addr;
  };
  const __u64 new_path_addr = push_str(planned.plan->host_executable);
  auto* ptrs = reinterpret_cast<__u64*>(blob.data());
  std::size_t pidx = 0;
  const __u64 new_argv_addr = base + pidx * sizeof(__u64);
  for (const auto& a : new_argv) ptrs[pidx++] = push_str(a);
  ptrs[pidx++] = 0;
  const __u64 new_envp_addr = base + pidx * sizeof(__u64);
  for (const auto& e : env) ptrs[pidx++] = push_str(e);
  ptrs[pidx++] = 0;

  if (!ptrace_mem_write(pid, base, blob.data(), blob.size())) {
    std::fprintf(stderr,
                 "[parch-shim] exec pid=%d path=%s DENIED stack rewrite "
                 "mem-write failed errno=%s\n",
                 static_cast<int>(pid), guest_path.c_str(),
                 std::strerror(errno));
    return;
  }

#if defined(__aarch64__)
  if (is_execveat) {
    regs.regs[0] = static_cast<__u64>(AT_FDCWD);
    regs.regs[1] = new_path_addr;
    regs.regs[2] = new_argv_addr;
    regs.regs[3] = new_envp_addr;
    regs.regs[4] = 0;
  } else {
    regs.regs[0] = new_path_addr;
    regs.regs[1] = new_argv_addr;
    regs.regs[2] = new_envp_addr;
  }
#elif defined(__x86_64__)
  if (is_execveat) {
    regs.rdi = static_cast<decltype(regs.rdi)>(AT_FDCWD);
    regs.rsi = static_cast<decltype(regs.rsi)>(new_path_addr);
    regs.rdx = static_cast<decltype(regs.rdx)>(new_argv_addr);
    regs.r10 = static_cast<decltype(regs.r10)>(new_envp_addr);
    regs.r8 = 0;
  } else {
    regs.rdi = static_cast<decltype(regs.rdi)>(new_path_addr);
    regs.rsi = static_cast<decltype(regs.rsi)>(new_argv_addr);
    regs.rdx = static_cast<decltype(regs.rdx)>(new_envp_addr);
  }
#endif
  if (::ptrace(PTRACE_SETREGSET, pid,
               reinterpret_cast<void*>(static_cast<uintptr_t>(NT_PRSTATUS)),
               &iov) == 0) {
    std::fprintf(stderr,
                 "[parch-shim] exec pid=%d path=%s trace-rewritten -> %s\n",
                 static_cast<int>(pid), guest_path.c_str(),
                 planned.plan->host_executable.c_str());
  } else {
    std::fprintf(stderr,
                 "[parch-shim] exec pid=%d path=%s DENIED SETREGSET "
                 "failed errno=%s\n",
                 static_cast<int>(pid), guest_path.c_str(),
                 std::strerror(errno));
  }
}

bool handle_sigsys_ptrace(pid_t pid, std::uint64_t logged[16]) {
  siginfo_t info {};
  if (::ptrace(PTRACE_GETSIGINFO, pid, nullptr, &info) != 0) return false;
  if (info.si_code != SYS_SECCOMP) return false;

  const int nr = info.si_syscall;
  if (nr >= 0 && nr < 1024) {
    const std::uint64_t bit = 1ull << (nr % 64);
    if ((logged[nr / 64] & bit) == 0) {
      logged[nr / 64] |= bit;
      std::fprintf(stderr,
                   "[parch-shim] outer seccomp SIGSYS in pid=%d: syscall %d "
                   "(%s) -> ENOSYS\n",
                   static_cast<int>(pid), nr, syscall_name(nr).c_str());
    }
  } else {
    std::fprintf(stderr,
                 "[parch-shim] outer seccomp SIGSYS in pid=%d: syscall %d -> "
                 "ENOSYS\n",
                 static_cast<int>(pid), nr);
  }

  // On SECCOMP_RET_TRAP, the kernel already advanced pc/rip past the
  // syscall instruction; only the return register needs -ENOSYS.
#if defined(__aarch64__)
  parch_aarch64_pt_regs regs {};
  struct iovec iov { &regs, sizeof(regs) };
  if (::ptrace(PTRACE_GETREGSET, pid,
               reinterpret_cast<void*>(static_cast<uintptr_t>(NT_PRSTATUS)),
               &iov) != 0) {
    return false;
  }
  regs.regs[0] = static_cast<__u64>(-static_cast<long long>(ENOSYS));
  return ::ptrace(PTRACE_SETREGSET, pid,
                  reinterpret_cast<void*>(static_cast<uintptr_t>(NT_PRSTATUS)),
                  &iov) == 0;
#elif defined(__x86_64__)
  struct user_regs_struct regs {};
  struct iovec iov { &regs, sizeof(regs) };
  if (::ptrace(PTRACE_GETREGSET, pid,
               reinterpret_cast<void*>(static_cast<uintptr_t>(NT_PRSTATUS)),
               &iov) != 0) {
    return false;
  }
  regs.rax = static_cast<decltype(regs.rax)>(-static_cast<long long>(ENOSYS));
  return ::ptrace(PTRACE_SETREGSET, pid,
                  reinterpret_cast<void*>(static_cast<uintptr_t>(NT_PRSTATUS)),
                  &iov) == 0;
#else
#error "parch-shim supports aarch64 (Android guest) and x86_64 (host tests)"
#endif
}

void drain_ptrace_events(const NotifConfig& config, int* child_status,
                         bool* child_reaped, std::uint64_t logged[16],
                         bool& initial_exec_used) {
  const pid_t root_pid = config.initial_exec_pid;
  while (true) {
    int status = 0;
    const pid_t pid = ::waitpid(-1, &status, __WALL | WNOHANG);
    if (pid < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pid == 0) break;

    if (WIFEXITED(status) || WIFSIGNALED(status)) {
      if (WIFSIGNALED(status) && pid != root_pid) {
        // App launches that die by signal (SIGSYS/SIGSEGV/SIGABRT)
        // must be visible in session.log without --verbose.
        std::fprintf(stderr,
                     "[parch-shim] guest pid=%d terminated by signal %d "
                     "(%s)\n",
                     static_cast<int>(pid), WTERMSIG(status),
                     ::strsignal(WTERMSIG(status)));
      }
      if (pid == root_pid) {
        if (child_status) *child_status = status;
        if (child_reaped) *child_reaped = true;
      }
      continue;
    }
    if (WIFSTOPPED(status)) {
      const int sig = WSTOPSIG(status);
      const int event = (status >> 16) & 0xffff;
      if (event == PTRACE_EVENT_SECCOMP) {
        handle_exec_trace(pid, config, initial_exec_used);
        (void)::ptrace(PTRACE_CONT, pid, nullptr, nullptr);
      } else if (event != 0) {
        // PTRACE_EVENT_FORK / VFORK / CLONE / EXEC / STOP / EXIT.
        (void)::ptrace(PTRACE_CONT, pid, nullptr, nullptr);
      } else if (sig == SIGSYS && handle_sigsys_ptrace(pid, logged)) {
        (void)::ptrace(PTRACE_CONT, pid, nullptr, nullptr);
      } else if (sig == SIGTRAP) {
        // Suppress ptrace-synthetic SIGTRAP (e.g. legacy post-execve stop).
        (void)::ptrace(PTRACE_CONT, pid, nullptr, nullptr);
      } else {
        (void)::ptrace(PTRACE_CONT, pid, nullptr,
                       reinterpret_cast<void*>(static_cast<uintptr_t>(sig)));
      }
    }
  }
}

}  // namespace

int run_notif_loop(int listener_fd, const NotifConfig& config,
                   const std::atomic<bool>* stop, int* child_status,
                   bool* child_reaped) {
  // Always logged (session.log on Android): proves the supervisor is
  // up, and the first-notification line below proves the guest is
  // actually issuing trapped syscalls -- the two facts that split
  // "guest never started" from "supervisor died" in a bug report.
  std::fprintf(stderr,
               "[parch-shim] supervisor ready: rootfs=%s runtime_dir=%s "
               "shared_dir=%s fake_root=%d ptrace_trap_guard=%d\n",
               config.rootfs.c_str(),
               config.runtime_dir.empty() ? "(none)"
                                          : config.runtime_dir.c_str(),
               config.shared_dir.empty() ? "(none)"
                                         : config.shared_dir.c_str(),
               config.fake_root ? 1 : 0, config.ptrace_trap_guard ? 1 : 0);
  if (child_reaped) *child_reaped = false;
  Supervisor supervisor(listener_fd, config);
  std::uint64_t logged_sigsys[16] {};
  bool first_notification = true;
  bool root_reaped = false;
  bool initial_exec_used = false;
  // Block SIGCHLD outside ppoll() so ptrace stops and sibling exits
  // never interrupt SECCOMP_IOCTL_NOTIF_ADDFD / SEND / open().
  sigset_t chld_mask {};
  sigset_t orig_mask {};
  sigemptyset(&chld_mask);
  sigaddset(&chld_mask, SIGCHLD);
  const bool sigchld_masked =
      (::sigprocmask(SIG_BLOCK, &chld_mask, &orig_mask) == 0);
  auto restore_mask = [&]() {
    if (sigchld_masked) (void)::sigprocmask(SIG_SETMASK, &orig_mask, nullptr);
  };
  struct timespec poll_timeout { 0, 100 * 1000 * 1000 };
  while (true) {
    if (config.ptrace_trap_guard) {
      drain_ptrace_events(config, child_status, &root_reaped, logged_sigsys,
                          initial_exec_used);
      if (root_reaped) {
        if (child_reaped) *child_reaped = true;
        restore_mask();
        return 0;
      }
    } else if (stop && stop->load(std::memory_order_relaxed)) {
      restore_mask();
      return 0;
    }
    struct pollfd pfd {};
    pfd.fd = listener_fd;
    pfd.events = POLLIN;
    const int poll_result =
        sigchld_masked ? ::ppoll(&pfd, 1, &poll_timeout, &orig_mask)
                       : ::poll(&pfd, 1, 100);
    if (poll_result < 0) {
      if (errno == EINTR) continue;
      std::fprintf(stderr,
                   "[parch-shim] notif loop poll failed: %s\n",
                   std::strerror(errno));
      restore_mask();
      return -1;
    }
    if (poll_result == 0) continue;  // timeout: re-check stop/ptrace
    if (pfd.revents & POLLNVAL) {
      std::fprintf(stderr,
                   "[parch-shim] notif loop poll POLLNVAL; exiting\n");
      restore_mask();
      return 0;
    }
    if ((pfd.revents & POLLERR) && !(pfd.revents & (POLLIN | POLLHUP))) {
      // On Android Linux 6.1 GKI, seccomp_notify_poll can report
      // POLLERR (0x8) while the guest tree is still alive.  Only exit
      // once the root guest process has actually exited.
      static bool logged_pollerr = false;
      if (!logged_pollerr) {
        logged_pollerr = true;
        std::fprintf(stderr,
                     "[parch-shim] notif loop poll revents=0x%x (ignoring "
                     "while guest root is alive)\n",
                     static_cast<unsigned int>(pfd.revents));
      }
      if (config.ptrace_trap_guard) {
        drain_ptrace_events(config, child_status, &root_reaped, logged_sigsys,
                            initial_exec_used);
        if (root_reaped) {
          if (child_reaped) *child_reaped = true;
          restore_mask();
          return 0;
        }
      }
      // Also attempt a non-blocking NOTIF_RECV below in case the poll
      // event flags a pending/aborted notification.
    } else if (!(pfd.revents & (POLLIN | POLLHUP))) {
      continue;
    }

    struct seccomp_notif req {};
    if (::ioctl(listener_fd, SECCOMP_IOCTL_NOTIF_RECV, &req) != 0) {
      const int e = errno;
      if (e == EINTR || e == EAGAIN) continue;
      if (config.ptrace_trap_guard) {
        drain_ptrace_events(config, child_status, &root_reaped, logged_sigsys,
                            initial_exec_used);
        if (root_reaped) {
          if (child_reaped) *child_reaped = true;
          restore_mask();
          return 0;
        }
        // Per seccomp_unotify(2), ENOENT from NOTIF_RECV means a
        // queued notification was aborted by a signal in a guest
        // thread -- NOT that the session ended.
        if (e == ENOENT) {
          if (pfd.revents & POLLERR) ::usleep(1000);
          continue;
        }
      }
      std::fprintf(stderr,
                   "[parch-shim] NOTIF_RECV failed: %s; exiting\n",
                   std::strerror(e));
      restore_mask();
      return 0;
    }
    if (first_notification) {
      first_notification = false;
      std::fprintf(stderr,
                   "[parch-shim] first guest syscall notification: "
                   "pid=%d nr=%d (%s)\n",
                   static_cast<int>(req.pid), req.data.nr,
                   syscall_name(req.data.nr).c_str());
    }
    supervisor.handle(req);
  }
}

}  // namespace parch::shim
