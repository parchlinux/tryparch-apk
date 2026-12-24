// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors

#include "parch/sigsys_guard.h"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif

namespace parch::shim {
namespace {

// Previous disposition, chained for non-seccomp SIGSYS.
struct sigaction g_previous {};
bool g_previous_valid = false;

// One bit per syscall number already logged (numbers are < 1024 on
// both supported architectures).
std::atomic<std::uint64_t> g_logged[16];

bool first_time_logged(int nr) {
  if (nr < 0 || nr >= 1024) return true;
  const std::uint64_t bit = 1ull << (nr % 64);
  return (g_logged[nr / 64].fetch_or(bit, std::memory_order_relaxed) &
          bit) == 0;
}

// Async-signal-safe stderr log: manual formatting + write(2).
void log_trap(int nr) {
  char buf[128];
  std::size_t len = 0;
  auto append = [&buf, &len](const char* s) {
    while (*s && len < sizeof(buf) - 1) buf[len++] = *s++;
  };
  append("[parch-shim] SIGSYS seccomp trap: syscall ");
  char digits[16];
  int ndigits = 0;
  int value = nr;
  if (value == 0) digits[ndigits++] = '0';
  while (value > 0 && ndigits < static_cast<int>(sizeof(digits))) {
    digits[ndigits++] = static_cast<char>('0' + value % 10);
    value /= 10;
  }
  while (ndigits > 0 && len < sizeof(buf) - 1) buf[len++] = digits[--ndigits];
  append(" blocked by outer seccomp filter -> returning ENOSYS\n");
  const ssize_t ignored = ::write(STDERR_FILENO, buf, len);
  (void)ignored;
}

void sigsys_handler(int sig, siginfo_t* info, void* context) {
  const int saved_errno = errno;
  if (info != nullptr && info->si_code == SYS_SECCOMP) {
    if (first_time_logged(info->si_syscall)) log_trap(info->si_syscall);
    // The kernel leaves pc/rip past the syscall instruction (see
    // sigsys_guard.h); only the return register needs faking.
    auto* uc = static_cast<ucontext_t*>(context);
#if defined(__aarch64__)
    uc->uc_mcontext.regs[0] =
        static_cast<unsigned long long>(-static_cast<long long>(ENOSYS));
#elif defined(__x86_64__)
    uc->uc_mcontext.gregs[REG_RAX] = -static_cast<long long>(ENOSYS);
#else
#error "parch-shim supports aarch64 (Android guest) and x86_64 (host tests)"
#endif
    errno = saved_errno;
    return;
  }

  // Not a seccomp trap: preserve the previous disposition's semantics.
  if (g_previous_valid && (g_previous.sa_flags & SA_SIGINFO) &&
      g_previous.sa_sigaction != nullptr) {
    g_previous.sa_sigaction(sig, info, context);
    errno = saved_errno;
    return;
  }
  if (g_previous_valid && g_previous.sa_handler != SIG_DFL &&
      g_previous.sa_handler != SIG_IGN && g_previous.sa_handler != nullptr) {
    g_previous.sa_handler(sig);
    errno = saved_errno;
    return;
  }
  if (g_previous_valid && g_previous.sa_handler == SIG_IGN) {
    errno = saved_errno;
    return;
  }
  // Default disposition: reset, unblock (the signal is blocked while
  // its handler runs), and re-raise so the process dies by SIGSYS as
  // it would have without the guard.
  struct sigaction action {};
  action.sa_handler = SIG_DFL;
  sigemptyset(&action.sa_mask);
  ::sigaction(SIGSYS, &action, nullptr);
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGSYS);
  ::sigprocmask(SIG_UNBLOCK, &set, nullptr);
  ::raise(SIGSYS);
  errno = saved_errno;
}

}  // namespace

void install_sigsys_guard() {
  struct sigaction action {};
  action.sa_sigaction = sigsys_handler;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_SIGINFO | SA_RESTART;
  struct sigaction previous {};
  if (::sigaction(SIGSYS, &action, &previous) != 0) return;
  // Idempotent: a second install must not chain to ourselves.
  const bool was_ours = (previous.sa_flags & SA_SIGINFO) &&
                        previous.sa_sigaction == sigsys_handler;
  if (!was_ours) {
    g_previous = previous;
    g_previous_valid = true;
  }
}

}  // namespace parch::shim
