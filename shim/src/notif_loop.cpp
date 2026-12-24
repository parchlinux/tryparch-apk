// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors

#include "parch/notif_loop.h"

#include <asm/unistd.h>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <linux/seccomp.h>
#include <map>
#include <poll.h>
#include <string>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "parch/bpf_filter.h"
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

  bool id_valid(const struct seccomp_notif& req) const {
    __u64 id = req.id;
    return ::ioctl(listener_fd_, SECCOMP_IOCTL_NOTIF_ID_VALID, &id) == 0;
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
    (void)::ioctl(listener_fd_, SECCOMP_IOCTL_NOTIF_SEND, &resp);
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

  bool read_guest(pid_t pid, __u64 addr, void* buf, std::size_t len) const {
    if (addr == 0) return false;
    struct iovec local { buf, len };
    struct iovec remote { reinterpret_cast<void*>(static_cast<uintptr_t>(addr)),
                          len };
    std::size_t done = 0;
    while (done < len) {
      const ssize_t n = ::process_vm_readv(pid, &local, 1, &remote, 1, 0);
      if (n <= 0) return false;
      done += static_cast<std::size_t>(n);
      local.iov_base = static_cast<char*>(local.iov_base) + n;
      local.iov_len -= static_cast<std::size_t>(n);
      remote.iov_base = static_cast<char*>(remote.iov_base) + n;
      remote.iov_len -= static_cast<std::size_t>(n);
    }
    return true;
  }

  bool write_guest(pid_t pid, __u64 addr, const void* buf,
                   std::size_t len) const {
    if (addr == 0) return false;
    struct iovec local { const_cast<void*>(buf), len };
    struct iovec remote { reinterpret_cast<void*>(static_cast<uintptr_t>(addr)),
                          len };
    std::size_t done = 0;
    while (done < len) {
      const ssize_t n = ::process_vm_writev(pid, &local, 1, &remote, 1, 0);
      if (n <= 0) return false;
      done += static_cast<std::size_t>(n);
      local.iov_base = static_cast<char*>(local.iov_base) + n;
      local.iov_len -= static_cast<std::size_t>(n);
      remote.iov_base = static_cast<char*>(remote.iov_base) + n;
      remote.iov_len -= static_cast<std::size_t>(n);
    }
    return true;
  }

  // Read a NUL-terminated guest string.  Returns 0 or an errno.
  int read_guest_string(pid_t pid, __u64 addr, std::string& out) const {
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
      const std::size_t want = sizeof(chunk);
      struct iovec local { chunk, want };
      struct iovec remote {
        reinterpret_cast<void*>(static_cast<uintptr_t>(addr + out.size())),
        want
      };
      const ssize_t n = ::process_vm_readv(pid, &local, 1, &remote, 1, 0);
      if (n <= 0) return EFAULT;
      for (ssize_t i = 0; i < n; ++i) {
        if (chunk[i] == '\0') return 0;
        out.push_back(chunk[i]);
      }
      // A short read at a page boundary with no NUL yet: keep going;
      // the next read faults if the string really is unterminated.
      if (static_cast<std::size_t>(n) < want) {
        // process_vm_readv may stop at an unmapped page; try one byte
        // at the boundary before declaring EFAULT.
        char one = 0;
        if (!read_guest(pid, addr + out.size(), &one, 1)) return EFAULT;
        if (one == '\0') return 0;
        out.push_back(one);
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
    const int host_fd = ::open(host_path.c_str(), flags, mode);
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
    // ADDFD+ SEND atomically installs the fd in the guest and answers
    // the notification with it as the return value.
    (void)::ioctl(listener_fd_, SECCOMP_IOCTL_NOTIF_ADDFD, &addfd);
    ::close(host_fd);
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
    respond_result(req, ::faccessat(AT_FDCWD, host_path.c_str(), mode, flags));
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
    return respond_errno(req, errno);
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
    // Add the watch on a pidfd_getfd duplicate of the guest's inotify
    // instance (same technique as bind/connect): the watch descriptor
    // is valid in the guest because it is the same instance.
    const int pidfd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
    if (pidfd < 0) return respond_errno(req, errno);
    const int dup_fd =
        static_cast<int>(::syscall(SYS_pidfd_getfd, pidfd, guest_fd, 0));
    const int dup_errno = errno;
    ::close(pidfd);
    if (dup_fd < 0) return respond_errno(req, dup_errno);
    const int wd = ::inotify_add_watch(dup_fd, host_path.c_str(), mask);
    const int e = errno;
    ::close(dup_fd);
    if (wd < 0) return respond_errno(req, e);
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

    // Fallback: rewrite the guest sockaddr in place and continue, when
    // the host path fits the buffer the guest actually passed.
    if (path_offset + host_path.size() + 1 > addrlen)
      return respond_errno(req, ENAMETOOLONG);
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
  // Guest cwd per guest tid, for chdir() calls the supervisor answers
  // itself (see handle_chdir).  Bounded; cleared wholesale if it ever
  // grows past a sane session size (pid reuse makes stale entries a
  // correctness risk, so this is a cache, not a registry).
  std::map<pid_t, std::string> tracked_cwd_;
};

}  // namespace

int run_notif_loop(int listener_fd, const NotifConfig& config,
                   const std::atomic<bool>* stop) {
  Supervisor supervisor(listener_fd, config);
  while (true) {
    if (stop && stop->load(std::memory_order_relaxed)) return 0;
    struct pollfd pfd {};
    pfd.fd = listener_fd;
    pfd.events = POLLIN;
    const int poll_result = ::poll(&pfd, 1, 100);
    if (poll_result < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (poll_result == 0) continue;  // timeout: re-check stop flag
    if (pfd.revents & (POLLERR | POLLNVAL)) return 0;
    if (!(pfd.revents & (POLLIN | POLLHUP))) continue;

    struct seccomp_notif req {};
    if (::ioctl(listener_fd, SECCOMP_IOCTL_NOTIF_RECV, &req) != 0) {
      if (errno == EINTR || errno == EAGAIN) continue;
      // ENOENT/EINVAL here typically means the last guest process is
      // gone; that is a clean end of session, not a supervisor error.
      return 0;
    }
    supervisor.handle(req);
  }
}

}  // namespace parch::shim
