// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for parch::shim path resolution against a temp fake rootfs.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "parch/path_resolver.h"

namespace fs = std::filesystem;
using namespace parch::shim;

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                     \
  do {                                                                  \
    ++checks;                                                           \
    if (!(cond)) {                                                      \
      ++failures;                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    }                                                                   \
  } while (0)

#define CHECK_EQ(actual, expected)                                       \
  do {                                                                   \
    ++checks;                                                            \
    const std::string a_ = (actual);                                     \
    const std::string e_ = (expected);                                   \
    if (a_ != e_) {                                                      \
      ++failures;                                                        \
      std::fprintf(stderr, "FAIL %s:%d: got '%s', want '%s'\n", __FILE__, \
                   __LINE__, a_.c_str(), e_.c_str());                    \
    }                                                                    \
  } while (0)

static std::string resolve_or_empty(const std::string& rootfs,
                                    const std::string& guest,
                                    const std::string& cwd = "/",
                                    const ResolveOptions& options = {}) {
  std::string error;
  auto resolved = resolve_guest_path(rootfs, guest, cwd, options, &error);
  if (!resolved) {
    std::fprintf(stderr, "resolve(%s) failed: %s\n", guest.c_str(),
                 error.c_str());
    return {};
  }
  return *resolved;
}

int main() {
  char tmpl[] = "/tmp/parch-test-rootfs-XXXXXX";
  const char* made = mkdtemp(tmpl);
  if (!made) {
    std::perror("mkdtemp");
    return 1;
  }
  const std::string rootfs = made;

  // Fake rootfs layout:
  //   etc/parch-marker, etc/mtab -> /proc/self/mounts (absolute, passthrough)
  //   usr/bin/tool, usr/lib/libfoo.so
  //   bin -> usr/bin                (relative symlink)
  //   lib -> /usr/lib               (absolute symlink, re-rooted)
  //   home/parch/link -> ../../etc/parch-marker (relative, escaping up)
  //   loop-a -> loop-b -> loop-a    (symlink loop)
  //   run/shm/                      (/dev/shm target)
  fs::create_directories(rootfs + "/etc");
  fs::create_directories(rootfs + "/usr/bin");
  fs::create_directories(rootfs + "/usr/lib");
  fs::create_directories(rootfs + "/home/parch");
  fs::create_directories(rootfs + "/run/shm");
  std::ofstream(rootfs + "/etc/parch-marker") << "parch-ok\n";
  std::ofstream(rootfs + "/usr/bin/tool") << "tool\n";
  std::ofstream(rootfs + "/usr/lib/libfoo.so") << "lib\n";
  fs::create_directory_symlink("usr/bin", rootfs + "/bin");
  fs::create_directory_symlink("/usr/lib", rootfs + "/lib");
  fs::create_symlink("/proc/self/mounts", rootfs + "/etc/mtab");
  fs::create_symlink("../../etc/parch-marker", rootfs + "/home/parch/link");
  fs::create_symlink("loop-b", rootfs + "/loop-a");
  fs::create_symlink("loop-a", rootfs + "/loop-b");

  // Basic absolute / relative resolution.
  CHECK_EQ(resolve_or_empty(rootfs, "/etc/parch-marker"),
           rootfs + "/etc/parch-marker");
  CHECK_EQ(resolve_or_empty(rootfs, "parch-marker", "/etc"),
           rootfs + "/etc/parch-marker");
  CHECK_EQ(resolve_or_empty(rootfs, "/"), rootfs);
  CHECK_EQ(resolve_or_empty(rootfs, ".", "/etc"), rootfs + "/etc");
  // Non-existent final component (O_CREAT) still resolves.
  CHECK_EQ(resolve_or_empty(rootfs, "/etc/new-file"), rootfs + "/etc/new-file");

  // ".." cannot escape the rootfs.
  CHECK_EQ(resolve_or_empty(rootfs, "/etc/../../etc/parch-marker"),
           rootfs + "/etc/parch-marker");
  CHECK_EQ(resolve_or_empty(rootfs, "../../../etc/parch-marker", "/home/parch"),
           rootfs + "/etc/parch-marker");
  CHECK_EQ(normalize_guest_path("/a/b/../../c"), "/c");
  CHECK_EQ(normalize_guest_path("/../../"), "/");

  // Symlinks: relative, absolute re-rooted, escaping-relative.
  CHECK_EQ(resolve_or_empty(rootfs, "/bin/tool"), rootfs + "/usr/bin/tool");
  CHECK_EQ(resolve_or_empty(rootfs, "/lib/libfoo.so"),
           rootfs + "/usr/lib/libfoo.so");
  CHECK_EQ(resolve_or_empty(rootfs, "/home/parch/link"),
           rootfs + "/etc/parch-marker");

  // follow_final=false keeps the final symlink itself (lstat/readlink).
  ResolveOptions no_follow;
  no_follow.follow_final = false;
  CHECK_EQ(resolve_or_empty(rootfs, "/bin", "/", no_follow), rootfs + "/bin");
  CHECK_EQ(resolve_or_empty(rootfs, "/home/parch/link", "/", no_follow),
           rootfs + "/home/parch/link");
  // ...but intermediate symlinks are still followed.
  CHECK_EQ(resolve_or_empty(rootfs, "/bin/tool", "/", no_follow),
           rootfs + "/usr/bin/tool");

  // Symlink loop is an error, not a hang.
  {
    std::string error;
    auto resolved = resolve_guest_path(rootfs, "/loop-a", "/", {}, &error);
    CHECK(!resolved.has_value());
    CHECK(error.find("symbolic links") != std::string::npos);
  }

  // Passthrough prefixes.
  CHECK(is_passthrough("/proc/self/cmdline"));
  CHECK(is_passthrough("/sys/kernel"));
  CHECK(is_passthrough("/dev/null"));
  CHECK(is_passthrough("/dev/pts/0"));
  CHECK(!is_passthrough("/dev/shm"));
  CHECK(!is_passthrough("/etc/passwd"));
  CHECK(!is_passthrough("proc/self"));
  CHECK_EQ(resolve_or_empty(rootfs, "/proc/self/cmdline"),
           "/proc/self/cmdline");
  CHECK_EQ(resolve_or_empty(rootfs, "/dev/null"), "/dev/null");
  // /dev/shm is rootfs-backed.
  CHECK_EQ(resolve_or_empty(rootfs, "/dev/shm/segment"),
           rootfs + "/run/shm/segment");
  // Absolute symlink into passthrough stays passthrough, flagged as such.
  {
    auto resolved = resolve_guest_path_ex(rootfs, "/etc/mtab");
    CHECK(resolved.has_value());
    if (resolved) {
      CHECK_EQ(resolved->host_path, "/proc/self/mounts");
      CHECK(resolved->is_passthrough);
    }
  }

  // Idempotence: already-host rootfs paths pass through unchanged
  // (ld-linux --library-path, rewritten sockaddrs).
  CHECK_EQ(resolve_or_empty(rootfs, rootfs + "/usr/lib/libfoo.so"),
           rootfs + "/usr/lib/libfoo.so");
  // Exact passthrough list (preload .so outside the rootfs).
  {
    ResolveOptions options;
    options.exact_passthrough = {"/opt/host/libparch_exec_preload.so"};
    CHECK_EQ(resolve_or_empty(rootfs, "/opt/host/libparch_exec_preload.so",
                              "/", options),
             "/opt/host/libparch_exec_preload.so");
  }

  // strip_rootfs_prefix / is_within_rootfs.
  CHECK_EQ(strip_rootfs_prefix(rootfs, rootfs + "/etc/parch-marker"),
           "/etc/parch-marker");
  CHECK_EQ(strip_rootfs_prefix(rootfs, rootfs), "/");
  CHECK_EQ(strip_rootfs_prefix(rootfs, "/proc/self/exe"), "/proc/self/exe");
  CHECK(is_within_rootfs(rootfs, rootfs + "/usr/bin/tool"));
  CHECK(!is_within_rootfs(rootfs, "/usr/bin/tool"));
  // Prefix must be a whole component, not a string prefix.
  CHECK(!is_within_rootfs(rootfs, rootfs + "-other/file"));

  fs::remove_all(rootfs);
  std::printf("test_path_resolver: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
