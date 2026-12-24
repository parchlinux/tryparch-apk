// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors

#include "parch/path_resolver.h"

#include <cerrno>
#include <cstring>
#include <deque>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

namespace parch::shim {
namespace {

// Rootfs with no trailing slash ("/" stays "/").
std::string clean_rootfs(std::string_view rootfs) {
  std::string r(rootfs);
  while (r.size() > 1 && r.back() == '/') r.pop_back();
  return r;
}

bool has_prefix(std::string_view path, std::string_view prefix) {
  if (path.size() < prefix.size()) return false;
  if (path.substr(0, prefix.size()) != prefix) return false;
  return path.size() == prefix.size() || path[prefix.size()] == '/';
}

std::vector<std::string> split_components(std::string_view path) {
  std::vector<std::string> out;
  std::size_t i = 0;
  while (i < path.size()) {
    while (i < path.size() && path[i] == '/') ++i;
    std::size_t j = path.find('/', i);
    if (j == std::string_view::npos) j = path.size();
    if (j > i) out.emplace_back(path.substr(i, j - i));
    i = j;
  }
  return out;
}

std::string join_guest(const std::vector<std::string>& components) {
  std::string out;
  for (const auto& c : components) {
    out += '/';
    out += c;
  }
  return out.empty() ? std::string("/") : out;
}

void set_error(std::string* error, const std::string& message) {
  if (error) *error = message;
}

}  // namespace

bool is_passthrough(std::string_view guest_path) {
  if (guest_path.empty() || guest_path.front() != '/') return false;
  // /dev/shm is rootfs-backed (see header); everything else under the
  // three kernel filesystems passes through.
  if (has_prefix(guest_path, "/dev/shm")) return false;
  return has_prefix(guest_path, "/proc") || has_prefix(guest_path, "/sys") ||
         has_prefix(guest_path, "/dev");
}

std::string normalize_guest_path(std::string_view guest_path) {
  std::vector<std::string> stack;
  for (const auto& comp : split_components(guest_path)) {
    if (comp == ".") continue;
    if (comp == "..") {
      if (!stack.empty()) stack.pop_back();
      continue;
    }
    stack.push_back(comp);
  }
  return join_guest(stack);
}

bool is_within_rootfs(std::string_view rootfs, std::string_view host_path) {
  const std::string root = clean_rootfs(rootfs);
  if (root == "/") return !host_path.empty() && host_path.front() == '/';
  return has_prefix(host_path, root);
}

std::string strip_rootfs_prefix(std::string_view rootfs,
                                std::string_view host_path) {
  const std::string root = clean_rootfs(rootfs);
  if (root == "/") return std::string(host_path);
  if (host_path == root) return "/";
  if (has_prefix(host_path, root))
    return std::string(host_path.substr(root.size()));
  return std::string(host_path);
}

std::optional<ResolvedPath> resolve_guest_path_ex(
    std::string_view rootfs, std::string_view guest_path,
    std::string_view cwd, const ResolveOptions& options, std::string* error) {
  const std::string root = clean_rootfs(rootfs);
  if (root.empty() || root.front() != '/') {
    set_error(error, "rootfs must be an absolute host path");
    return std::nullopt;
  }
  if (guest_path.empty()) {
    set_error(error, "empty guest path");
    return std::nullopt;
  }

  // Idempotence / exact passthrough: already a host path.
  for (const auto& exact : options.exact_passthrough) {
    if (guest_path == exact)
      return ResolvedPath{std::string(guest_path), true};
  }
  if (root != "/" && is_within_rootfs(root, guest_path))
    return ResolvedPath{std::string(guest_path), false};

  // Build the absolute guest path to walk.
  std::string absolute;
  if (guest_path.front() == '/') {
    absolute = std::string(guest_path);
  } else {
    std::string base(cwd.empty() ? "/" : cwd);
    if (base.empty() || base.front() != '/') base = "/" + base;
    absolute = base + "/" + std::string(guest_path);
  }

  // /dev/shm -> <rootfs>/run/shm (see header).  Rewrite before the
  // passthrough check so the rest of the walk is ordinary rootfs logic,
  // including symlink resolution of /run/shm itself.
  if (has_prefix(absolute, "/dev/shm")) {
    absolute = "/run/shm" + absolute.substr(std::string_view("/dev/shm").size());
  }

  if (is_passthrough(absolute)) {
    return ResolvedPath{normalize_guest_path(absolute), true};
  }

  // Component walk with manual symlink resolution.  `resolved` holds
  // guest components known not to be symlinks (or the final component
  // when follow_final is false); `pending` holds components still to
  // process, front first.
  std::deque<std::string> pending;
  for (auto& c : split_components(absolute)) pending.push_back(std::move(c));
  std::vector<std::string> resolved;
  int symlinks_followed = 0;

  auto host_of = [&](const std::vector<std::string>& comps) {
    if (root == "/") return join_guest(comps);
    return comps.empty() ? root : root + join_guest(comps);
  };

  while (!pending.empty()) {
    std::string comp = pending.front();
    pending.pop_front();
    if (comp == ".") continue;
    if (comp == "..") {
      // Clamped at the guest root: the guest can never walk out of the
      // rootfs, even through a symlink that points near the top.
      if (!resolved.empty()) resolved.pop_back();
      continue;
    }

    const bool is_final = pending.empty();
    resolved.push_back(comp);

    if (is_final && !options.follow_final) break;

    const std::string host = host_of(resolved);
    struct stat st {};
    if (::lstat(host.c_str(), &st) != 0) {
      // Non-existent (yet) or inaccessible: not a symlink we can follow.
      // Keep walking lexically; the eventual host operation reports the
      // real errno (ENOENT for open, success for O_CREAT, ...).
      continue;
    }
    if (!S_ISLNK(st.st_mode)) continue;

    if (++symlinks_followed > options.max_symlinks) {
      set_error(error, "too many levels of symbolic links: " +
                           std::string(guest_path));
      return std::nullopt;
    }
    char target_buf[PATH_MAX];
    const ssize_t n = ::readlink(host.c_str(), target_buf, sizeof(target_buf) - 1);
    if (n < 0) {
      set_error(error, std::string("readlink ") + host + ": " +
                           std::strerror(errno));
      return std::nullopt;
    }
    const std::string target(target_buf, static_cast<std::size_t>(n));
    resolved.pop_back();  // the symlink component itself

    if (!target.empty() && target.front() == '/') {
      // Absolute symlink target.
      if (has_prefix(target, "/dev/shm")) {
        // Same /dev/shm special case as for direct paths.
        std::string rewritten =
            "/run/shm" + target.substr(std::string_view("/dev/shm").size());
        resolved.clear();
        auto comps = split_components(rewritten);
        pending.insert(pending.begin(), comps.begin(), comps.end());
        continue;
      }
      if (is_passthrough(target)) {
        // e.g. /etc/mtab -> /proc/self/mounts.  The result is a host
        // passthrough path; remaining components append lexically and
        // the kernel resolves any further host symlinks.  Callers use
        // ResolvedPath::is_passthrough to substitute /proc/self with
        // the guest's pid before operating.
        std::vector<std::string> comps = split_components(target);
        while (!pending.empty()) {
          comps.push_back(pending.front());
          pending.pop_front();
        }
        return ResolvedPath{normalize_guest_path(join_guest(comps)), true};
      }
      // Re-root the absolute target inside the rootfs.
      resolved.clear();
      auto comps = split_components(target);
      pending.insert(pending.begin(), comps.begin(), comps.end());
    } else {
      // Relative target: resolved in place, against the symlink's
      // parent directory (already in `resolved`).
      auto comps = split_components(target);
      pending.insert(pending.begin(), comps.begin(), comps.end());
    }
  }

  return ResolvedPath{host_of(resolved), false};
}

std::optional<std::string> resolve_guest_path(std::string_view rootfs,
                                              std::string_view guest_path,
                                              std::string_view cwd,
                                              const ResolveOptions& options,
                                              std::string* error) {
  auto resolved = resolve_guest_path_ex(rootfs, guest_path, cwd, options, error);
  if (!resolved) return std::nullopt;
  return resolved->host_path;
}

}  // namespace parch::shim
