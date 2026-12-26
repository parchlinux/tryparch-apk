// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors

#include "parch/bpf_filter.h"

#include <asm/termbits.h>
#include <asm/unistd.h>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace parch::shim {
namespace {

struct TrappedSyscall {
  int nr;
  const char* name;
};

// The trapped set.  Only path-bearing, exec, AF_UNIX-socket and
// privilege-checking calls pay the supervisor round-trip; everything
// else is allowed straight through to the host kernel.  Numbers that do
// not exist on an architecture (aarch64 has no open/access/stat legacy
// calls, and both target arches have all of the *at family) are guarded
// so the same source builds for x86_64 host tests and aarch64 Android.
// The legacy non-*at entries, chdir/fchdir, statfs and
// inotify_add_watch are additions beyond the spec's core list, each
// found necessary in practice: glibc's readlink() on x86_64 issues the
// legacy readlink syscall (aarch64 glibc uses readlinkat), a raw
// chdir("/home/parch") must not fail just because that path does not
// exist on the Android host, and glib file monitoring watches guest
// paths via inotify.
constexpr TrappedSyscall kTrapped[] = {
#ifdef __NR_openat
    {__NR_openat, "openat"},
#endif
#ifdef __NR_openat2
    {__NR_openat2, "openat2"},
#endif
#ifdef __NR_faccessat
    {__NR_faccessat, "faccessat"},
#endif
#ifdef __NR_faccessat2
    {__NR_faccessat2, "faccessat2"},
#endif
#ifdef __NR_newfstatat
    {__NR_newfstatat, "newfstatat"},
#endif
#ifdef __NR_statx
    {__NR_statx, "statx"},
#endif
#ifdef __NR_readlinkat
    {__NR_readlinkat, "readlinkat"},
#endif
#ifdef __NR_getcwd
    {__NR_getcwd, "getcwd"},
#endif
#ifdef __NR_execve
    {__NR_execve, "execve"},
#endif
#ifdef __NR_execveat
    {__NR_execveat, "execveat"},
#endif
#ifdef __NR_bind
    {__NR_bind, "bind"},
#endif
#ifdef __NR_connect
    {__NR_connect, "connect"},
#endif
#ifdef __NR_getuid
    {__NR_getuid, "getuid"},
#endif
#ifdef __NR_geteuid
    {__NR_geteuid, "geteuid"},
#endif
#ifdef __NR_getgid
    {__NR_getgid, "getgid"},
#endif
#ifdef __NR_getegid
    {__NR_getegid, "getegid"},
#endif
#ifdef __NR_chown
    {__NR_chown, "chown"},
#endif
#ifdef __NR_fchown
    {__NR_fchown, "fchown"},
#endif
#ifdef __NR_fchownat
    {__NR_fchownat, "fchownat"},
#endif
#ifdef __NR_chmod
    {__NR_chmod, "chmod"},
#endif
#ifdef __NR_fchmodat
    {__NR_fchmodat, "fchmodat"},
#endif
#ifdef __NR_mkdirat
    {__NR_mkdirat, "mkdirat"},
#endif
#ifdef __NR_unlinkat
    {__NR_unlinkat, "unlinkat"},
#endif
#ifdef __NR_renameat
    {__NR_renameat, "renameat"},
#endif
#ifdef __NR_renameat2
    {__NR_renameat2, "renameat2"},
#endif
#ifdef __NR_symlinkat
    {__NR_symlinkat, "symlinkat"},
#endif
#ifdef __NR_linkat
    {__NR_linkat, "linkat"},
#endif
#ifdef __NR_truncate
    {__NR_truncate, "truncate"},
#endif
    // ftruncate is deliberately NOT trapped: it is fd-based, the fd
    // already names a host file, and it is on hot paths.
#ifdef __NR_utimensat
    {__NR_utimensat, "utimensat"},
#endif
#ifdef __NR_mknodat
    {__NR_mknodat, "mknodat"},
#endif
#ifdef __NR_chdir
    {__NR_chdir, "chdir"},
#endif
#ifdef __NR_fchdir
    {__NR_fchdir, "fchdir"},
#endif
#ifdef __NR_statfs
    {__NR_statfs, "statfs"},
#endif
#ifdef __NR_inotify_add_watch
    {__NR_inotify_add_watch, "inotify_add_watch"},
#endif
    // Legacy non-*at path syscalls.  These do not exist on aarch64
    // (guest glibc there uses the *at family), but x86_64 glibc still
    // issues several of them directly -- readlink(), mkdir(), access()
    // among them -- so host tests need them trapped and mapped onto
    // the *at handlers.
#ifdef __NR_open
    {__NR_open, "open"},
#endif
#ifdef __NR_creat
    {__NR_creat, "creat"},
#endif
#ifdef __NR_access
    {__NR_access, "access"},
#endif
#ifdef __NR_stat
    {__NR_stat, "stat"},
#endif
#ifdef __NR_lstat
    {__NR_lstat, "lstat"},
#endif
#ifdef __NR_readlink
    {__NR_readlink, "readlink"},
#endif
#ifdef __NR_mkdir
    {__NR_mkdir, "mkdir"},
#endif
#ifdef __NR_rmdir
    {__NR_rmdir, "rmdir"},
#endif
#ifdef __NR_unlink
    {__NR_unlink, "unlink"},
#endif
#ifdef __NR_rename
    {__NR_rename, "rename"},
#endif
#ifdef __NR_symlink
    {__NR_symlink, "symlink"},
#endif
#ifdef __NR_link
    {__NR_link, "link"},
#endif
#ifdef __NR_mknod
    {__NR_mknod, "mknod"},
#endif
#ifdef __NR_utime
    {__NR_utime, "utime"},
#endif
#ifdef __NR_utimes
    {__NR_utimes, "utimes"},
#endif
};

// ioctl is far too hot to trap as a whole, so only these request codes
// are sent to the supervisor (see handle_termios2).
constexpr std::uint32_t kTrappedIoctls[] = {
    static_cast<std::uint32_t>(TCGETS2),
    static_cast<std::uint32_t>(TCSETS2),
    static_cast<std::uint32_t>(TCSETSW2),
    static_cast<std::uint32_t>(TCSETSF2),
};

#if defined(__aarch64__)
constexpr std::uint32_t kAuditArch = AUDIT_ARCH_AARCH64;
#elif defined(__x86_64__)
constexpr std::uint32_t kAuditArch = AUDIT_ARCH_X86_64;
#else
#error "parch-shim supports aarch64 (Android guest) and x86_64 (host tests)"
#endif

}  // namespace

std::vector<int> trapped_syscalls() {
  std::vector<int> out;
  out.reserve(sizeof(kTrapped) / sizeof(kTrapped[0]));
  for (const auto& t : kTrapped) out.push_back(t.nr);
  return out;
}

std::string syscall_name(int nr) {
  for (const auto& t : kTrapped) {
    if (t.nr == nr) return t.name;
  }
  if (nr == __NR_ioctl) return "ioctl";
  return "syscall_" + std::to_string(nr);
}

int install_seccomp_filter(std::string* error) {
  // Filter program:
  //   load arch; if != expected -> KILL_PROCESS (a guest must not be
  //     able to switch ABI, e.g. x86_64 -> i386, to dodge the filter)
  //   load nr;   if nr >= 0x40000000 -> ERRNO(EPERM)
  //     (x32 syscall numbers carry __X32_SYSCALL_BIT; harmless on
  //     aarch64, whose numbers are all small)
  //   for each trapped nr: if equal -> USER_NOTIF
  //   if nr == ioctl and the request is in kTrappedIoctls -> USER_NOTIF
  //   otherwise -> ALLOW
  std::vector<struct sock_filter> filter;
  auto emit = [&filter](std::uint16_t code, std::uint8_t jt, std::uint8_t jf,
                        std::uint32_t k) {
    filter.push_back(BPF_STMT(code, k));
    filter.back().jt = jt;
    filter.back().jf = jf;
  };

  emit(BPF_LD | BPF_W | BPF_ABS, 0, 0,
       static_cast<std::uint32_t>(offsetof(struct seccomp_data, arch)));
  emit(BPF_JMP | BPF_JEQ | BPF_K, 1, 0, kAuditArch);
  emit(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_KILL_PROCESS);
  emit(BPF_LD | BPF_W | BPF_ABS, 0, 0,
       static_cast<std::uint32_t>(offsetof(struct seccomp_data, nr)));
  emit(BPF_JMP | BPF_JGE | BPF_K, 0, 1, 0x40000000u);
  emit(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ERRNO | EPERM);
  for (const auto& t : kTrapped) {
    emit(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, static_cast<std::uint32_t>(t.nr));
    // execve/execveat use SECCOMP_RET_TRACE so the ptrace supervisor
    // can transparently rewrite direct-syscall execs (e.g. Rust
    // std::process::Command in glycin loaders, Go binaries, env -i)
    // that bypass LD_PRELOAD.  Every other trapped syscall stays on
    // USER_NOTIF, and everything else stays SECCOMP_RET_ALLOW.
    const bool is_exec =
#ifdef __NR_execve
        t.nr == __NR_execve ||
#endif
#ifdef __NR_execveat
        t.nr == __NR_execveat ||
#endif
        false;
    emit(BPF_RET | BPF_K, 0, 0,
         is_exec ? SECCOMP_RET_TRACE : SECCOMP_RET_USER_NOTIF);
  }
  // The kernel only looks at the low 32 bits of an ioctl request; both
  // supported architectures are little endian, so they come first.
  constexpr std::uint8_t kIoctlCount =
      sizeof(kTrappedIoctls) / sizeof(kTrappedIoctls[0]);
  emit(BPF_JMP | BPF_JEQ | BPF_K, 0, 2 * kIoctlCount + 1, __NR_ioctl);
  emit(BPF_LD | BPF_W | BPF_ABS, 0, 0,
       static_cast<std::uint32_t>(offsetof(struct seccomp_data, args[1])));
  for (const std::uint32_t request : kTrappedIoctls) {
    emit(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, request);
    emit(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_USER_NOTIF);
  }
  emit(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW);

  struct sock_fprog prog {};
  prog.len = static_cast<unsigned short>(filter.size());
  prog.filter = filter.data();

  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    if (error)
      *error = std::string("prctl(PR_SET_NO_NEW_PRIVS): ") +
               std::strerror(errno);
    return -1;
  }
  const long fd = ::syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                            SECCOMP_FILTER_FLAG_NEW_LISTENER, &prog);
  if (fd < 0) {
    if (error)
      *error = std::string("seccomp(SECCOMP_SET_MODE_FILTER, "
                           "NEW_LISTENER): ") +
               std::strerror(errno) +
               " (kernel needs CONFIG_SECCOMP_FILTER + user notification, "
               "Linux >= 5.0; Android 11+ GKI kernels qualify)";
    return -1;
  }
  return static_cast<int>(fd);
}

}  // namespace parch::shim
