// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors
//
// Exec planning for parch-shim: given a guest program path, work out the
// host executable + argv that actually runs it inside the rootfs.
//
// Why this exists: the kernel reads PT_INTERP (e.g.
// /lib/ld-linux-aarch64.so.1) as a *host* absolute path, and seccomp
// notification cannot rewrite the pathname argument of execve() in the
// guest (the supervisor cannot safely grow the guest's string buffer).
// So every exec is transformed before the syscall: dynamically linked
// guest binaries are run as
//
//   <rootfs>/lib/ld-linux-aarch64.so.1
//       --library-path <rootfs>/usr/lib:<rootfs>/lib:<rootfs>/usr/lib64
//       --argv0 <original argv[0]> <rootfs>/usr/bin/foo <args...>
//
// and the supervisor only lets execve() through when it carries the
// PARCH_EXEC_BYPASS=1 marker that the transformer (launcher or
// LD_PRELOAD interposer) adds.  Shebang scripts are planned recursively
// through their interpreter, with the *guest* script path as the
// argument, so the interpreter's open() is remapped by the supervisor
// like any other guest file access.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace parch::shim {

struct ElfInfo {
  bool is_elf = false;
  // e_machine: 62 = x86-64, 183 = AArch64.  Recorded, not enforced, so
  // the planner can be unit-tested on either host.
  std::uint16_t machine = 0;
  // PT_INTERP contents (guest path of the dynamic loader), if present.
  std::optional<std::string> interp;
};

// Parse an ELF64 little-endian file's program headers for PT_INTERP.
// Returns std::nullopt + *error if the file cannot be read or is a
// malformed ELF; a readable non-ELF file yields ElfInfo{is_elf=false}.
std::optional<ElfInfo> parse_elf_file(const std::string& host_path,
                                      std::string* error = nullptr);

struct Shebang {
  std::string interpreter;              // as written, usually absolute
  std::optional<std::string> argument;  // single optional argument
};

// If the file starts with "#!", fill `out` and return true.  Returns
// false (without setting *error) when there is no shebang; sets *error
// only on read failure.
bool read_shebang(const std::string& host_path, Shebang& out,
                  std::string* error = nullptr);

struct ExecPlan {
  std::string host_executable;            // path for the real execve()
  std::vector<std::string> host_argv;     // full argv for the real execve()
  std::vector<std::string> env;           // environment, passed through
  std::string guest_path;                 // canonical guest program path
  bool used_loader = false;               // PT_INTERP rewriting happened
  bool used_shebang = false;              // script interpreter rewriting
};

// std::expected-like result; no exceptions cross this API.
struct ExecPlanResult {
  std::optional<ExecPlan> plan;
  std::string error;
  explicit operator bool() const { return plan.has_value(); }
};

// Plan execution of `guest_path` with guest `argv` (argv[0] preserved;
// synthesized from guest_path when argv is empty) and `env`
// ("KEY=value" entries; PATH is consulted when guest_path has no '/').
// `guest_cwd` is the absolute guest cwd for relative guest_path.
ExecPlanResult plan_exec(const std::string& rootfs,
                         const std::string& guest_path,
                         const std::vector<std::string>& argv,
                         const std::vector<std::string>& env = {},
                         const std::string& guest_cwd = "/");

}  // namespace parch::shim
