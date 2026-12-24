// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors
//
// Guest -> host path resolution for parch-shim.
//
// The guest (Parch/Arch aarch64 rootfs) believes it lives at "/", while on
// the host the rootfs is a plain directory inside the Android app's private
// storage (e.g. /data/data/com.parchlinux.tryparch/files/r) or, in tests, a
// plain Arch Linux rootfs directory.  This module is pure path logic: it
// performs no seccomp work and is unit-testable on any Linux host.
//
// Rules:
//   * Guest absolute paths are re-rooted under `rootfs`.
//   * Guest relative paths are resolved against a guest cwd (itself an
//     absolute guest path, "/" by default).
//   * "." and ".." are handled component-wise during the walk, so ".."
//     can never escape above the guest root -- including via symlinks.
//   * Symlink components are resolved manually against the rootfs:
//     absolute symlink targets are re-rooted into the rootfs (so a rootfs
//     symlink /etc/mtab -> /proc/self/mounts is the one exception, see
//     passthrough below), relative targets are resolved in place.
//     A loop limit (default 40, like the kernel) applies.
//   * Passthrough prefixes /proc, /sys and /dev are NOT re-rooted: the
//     guest must see the host kernel's procfs/sysfs and the few device
//     nodes Android exposes to unprivileged apps (/dev/null, /dev/pts/*,
//     /dev/ptmx, ...).  Exception: /dev/shm is mapped to
//     <rootfs>/run/shm, because Android has no writable /dev/shm for apps
//     and guest software (Chromium, Mesa, POSIX shm) expects one; the
//     session init creates <rootfs>/run/shm mode 1777.
//   * A guest path that already starts with the host rootfs path is
//     returned unchanged.  This makes resolution idempotent, which the
//     design relies on: ld-linux is invoked with a host --library-path,
//     LD_PRELOAD may name a host path, and a sockaddr_un rewritten by the
//     supervisor may be presented again on a retried connect().  The
//     trade-off is that a guest file literally at <rootfs-host-path>
//     inside the rootfs is shadowed; that path (an Android app-data path)
//     does not exist in a sane guest namespace.
//   * Exact host paths listed in ResolveOptions::exact_passthrough are
//     returned unchanged (used for the exec-preload .so when it lives
//     outside the rootfs during host testing).

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace parch::shim {

struct ResolveOptions {
  // Follow a symlink in the final component.  Callers pass false for
  // lstat/readlink/unlink/rename-source/open(O_NOFOLLOW) semantics.
  bool follow_final = true;
  int max_symlinks = 40;
  // Exact host paths that must pass through untouched (see header note).
  std::vector<std::string> exact_passthrough;
};

struct ResolvedPath {
  // Host path to actually operate on.
  std::string host_path;
  // True when host_path is a host passthrough path (/proc, /sys, /dev)
  // rather than a path inside the rootfs.  Callers must then consider
  // /proc/self-style references, which name the *guest* process, not the
  // supervisor performing the operation.
  bool is_passthrough = false;
};

// True for /proc, /sys, /dev and anything below them, except /dev/shm
// (and below), which is rootfs-backed.  `guest_path` must be absolute;
// relative paths are never passthrough by themselves.
bool is_passthrough(std::string_view guest_path);

// Lexically normalize an absolute guest path: collapse "//", "." and
// ".." (clamped at "/").  Does not touch the filesystem or symlinks.
std::string normalize_guest_path(std::string_view guest_path);

// Resolve `guest_path` (absolute, or relative to absolute guest `cwd`)
// to a host path.  Returns std::nullopt and sets *error on failure
// (empty path, symlink loop, unreadable symlink, ...).  A non-existent
// final component is not an error: O_CREAT-style callers need the host
// path of a file that does not exist yet; existing parent symlinks are
// still resolved.
std::optional<ResolvedPath> resolve_guest_path_ex(
    std::string_view rootfs, std::string_view guest_path,
    std::string_view cwd = "/", const ResolveOptions& options = {},
    std::string* error = nullptr);

// Convenience wrapper returning only the host path.
std::optional<std::string> resolve_guest_path(
    std::string_view rootfs, std::string_view guest_path,
    std::string_view cwd = "/", const ResolveOptions& options = {},
    std::string* error = nullptr);

// Inverse mapping for getcwd()/readlink() results: turn a host path
// inside the rootfs back into the canonical guest path.  Host paths
// outside the rootfs are returned unchanged (passthrough paths, and the
// "guest did a raw chdir() to a guest path" case, where the host cwd
// literally spells the intended guest cwd).
std::string strip_rootfs_prefix(std::string_view rootfs,
                                std::string_view host_path);

// True when `host_path` is the rootfs itself or below it.
bool is_within_rootfs(std::string_view rootfs, std::string_view host_path);

}  // namespace parch::shim
