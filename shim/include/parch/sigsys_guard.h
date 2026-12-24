// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors
//
// SIGSYS safety net for Android's zygote seccomp filter.
//
// Every Android app process inherits a seccomp-BPF allowlist installed
// by the zygote.  Syscalls outside that allowlist return
// SECCOMP_RET_TRAP, which delivers SIGSYS (si_code == SYS_SECCOMP) and,
// with the default disposition, kills the process.  TRAP has higher
// precedence than our SECCOMP_RET_USER_NOTIF, so it wins over the
// parch-shim filter for any syscall Android blocks -- in the guest
// (clone3, openat2, faccessat2, close_range, ...) and, fatally, in the
// supervisor itself (process_vm_readv/writev, pidfd_open/pidfd_getfd):
// a dead supervisor leaves the guest blocked in a user notification
// forever, which is exactly the "black screen hang" seen on device.
//
// The guard converts a seccomp trap into a plain -ENOSYS syscall
// return, which is what every libc fallback path already handles
// (glibc retries clone3 as clone, openat2 as openat, and so on).
// Per the kernel seccomp documentation, on SECCOMP_RET_TRAP "the
// program counter will be as though the syscall happened (i.e. it
// will not point to the syscall instruction)", so the handler must
// NOT adjust pc/rip; it only sets the return-value register
// (aarch64 x0, x86_64 rax) to -ENOSYS.  Verified experimentally on
// x86_64: returning from the handler resumes after the syscall
// instruction with the faked return value.
//
// A SIGSYS that did not come from seccomp is chained to the previous
// disposition (or re-raised with the default disposition), so real
// SIGSYS delivery keeps its normal semantics.
//
// Note the disposition does not survive execve (caught handlers reset
// to SIG_DFL), so the guest side reinstalls the same guard from the
// exec preload constructor; see shim/preload/parch_exec_preload.c.

#pragma once

namespace parch::shim {

// Install the SIGSYS guard in the calling process.  Idempotent.
// The first trap of each syscall number is logged to stderr (which is
// session.log on Android) so blocked syscalls are diagnosable from
// the boot error panel instead of being silent deaths.
void install_sigsys_guard();

}  // namespace parch::shim
