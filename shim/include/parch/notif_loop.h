// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors
//
// Seccomp user-notification supervisor loop for parch-shim.
//
// One supervisor thread services the listener fd for the whole guest
// session (the filter is inherited across fork/exec, so every guest
// process reports to the same listener).  For each notification the
// supervisor reads the guest's path arguments out of guest memory
// (/proc/<pid>/mem; process_vm_readv is blocked by Android's zygote
// seccomp filter), resolves them against the rootfs, performs the
// operation itself on the host path, and answers with the result --
// for openat() by injecting the opened fd into the guest with
// SECCOMP_IOCTL_NOTIF_ADDFD, which avoids both TOCTOU races and writing
// into guest memory.  A path syscall is never continued with an
// untranslated guest path; SECCOMP_USER_NOTIF_FLAG_CONTINUE is used
// only where the original arguments are already correct: non-AF_UNIX
// and abstract-socket bind/connect, getuid-family when fake-root is
// off, fchown on an already-host fd, and execve carrying the
// PARCH_EXEC_BYPASS marker (i.e. already transformed by the launcher /
// preload interposer into a host loader invocation).

#pragma once

#include <atomic>
#include <string>
#include <sys/types.h>
#include <vector>

namespace parch::shim {

struct NotifConfig {
  std::string rootfs;
  // Report uid/gid 0 and fake success for chown/chmod.  Needed for
  // pacman and package hooks, which insist on running as root; the
  // normal Phosh session runs unprivileged (fake_root = false).
  bool fake_root = false;
  bool verbose = false;
  // Exact host paths that pass through resolution untouched (exec
  // preload .so living outside the rootfs during host testing).
  std::vector<std::string> exact_passthrough;
  // Host runtime directory (Android: <files>/run) backing the guest
  // runtime dir.  Guest paths at or below runtime_guest_dir resolve
  // into runtime_dir instead of the rootfs, for bind/connect and for
  // every other path operation (stat/unlink/mkdir of socket files must
  // agree with bind/connect).  This is how phoc reaches the
  // host-created wayland-host socket while guest-created sockets
  // (D-Bus, PipeWire) land in the same host directory.  Empty disables
  // the override (guest runtime dir lives in the rootfs).
  std::string runtime_dir;
  // Guest spelling of the runtime dir, normally $XDG_RUNTIME_DIR.
  std::string runtime_guest_dir = "/run/user/1000";
  // Host shared directory (Android: <files>/shared, SAF-mirrored)
  // backing shared_guest_dir in the guest, same mapping rules as
  // the runtime dir.  Empty disables the override.
  std::string shared_dir;
  std::string shared_guest_dir = "/home/parch/Shared";
  // PID allowed exactly one un-marked execve: the initial guest child,
  // whose first exec is the launcher-planned host loader invocation
  // (it cannot carry the bypass marker in its environment without
  // leaking the marker to the whole session).  0 disables.
  pid_t initial_exec_pid = 0;
  // When true, the supervisor seized the guest tree with PTRACE_SEIZE
  // (tracing fork/vfork/clone).  run_notif_loop drains ptrace events
  // via waitpid(-1, ..., __WALL | WNOHANG), converts outer seccomp
  // SIGSYS traps (si_code == SYS_SECCOMP) into -ENOSYS even before
  // guest constructors run (covering ld.so/glibc set_robust_list and
  // rseq), and records initial_exec_pid's wait status in
  // *child_status / *child_reaped.
  bool ptrace_trap_guard = false;
};

// Service notifications on `listener_fd` until it is closed, the last
// guest process exits and the fd reports POLLHUP, or *stop (when given)
// becomes true.  Returns 0 on clean shutdown, -1 on a fatal listener
// error.  Guest death mid-notification is normal and handled silently.
int run_notif_loop(int listener_fd, const NotifConfig& config,
                   const std::atomic<bool>* stop = nullptr,
                   int* child_status = nullptr,
                   bool* child_reaped = nullptr);

}  // namespace parch::shim
