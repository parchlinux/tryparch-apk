// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors
//
// Seccomp-BPF filter installation for parch-shim.
//
// The filter is deliberately tiny: it checks the architecture, then
// returns SECCOMP_RET_USER_NOTIF only for path-bearing, exec, AF_UNIX
// socket and privilege-checking syscalls, plus the four termios2 ioctl
// requests.  Everything else -- read, write, mmap, futex, epoll, all
// other ioctls, sendmsg, clock_gettime, ... -- is
// SECCOMP_RET_ALLOW and runs directly on the host (Android) kernel at
// native speed.  That split is the whole performance argument of the
// design versus proot's ptrace-everything approach.

#pragma once

#include <string>
#include <vector>

namespace parch::shim {

// Syscall numbers trapped by the filter on this architecture, in filter
// order.  Exposed for tests, documentation and verbose logging.
std::vector<int> trapped_syscalls();

// Human-readable name for a trapped syscall number, or "syscall_<nr>".
std::string syscall_name(int nr);

// Install the filter in the calling process: PR_SET_NO_NEW_PRIVS, then
// seccomp(SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_NEW_LISTENER).
// Returns the listener fd (to be handed to the supervisor, e.g. via
// SCM_RIGHTS) or -1 with *error set.  Irreversible, as seccomp filters
// are; call it in the guest child right before execve().
int install_seccomp_filter(std::string* error = nullptr);

}  // namespace parch::shim
