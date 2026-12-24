// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 tryparch contributors

#include "parch/elf_exec.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "parch/path_resolver.h"

namespace parch::shim {
namespace {

constexpr int kMaxShebangDepth = 4;

void set_error(std::string* error, const std::string& message) {
  if (error) *error = message;
}

std::string clean_rootfs(const std::string& rootfs) {
  std::string r = rootfs;
  while (r.size() > 1 && r.back() == '/') r.pop_back();
  return r;
}

// Read up to `count` bytes at `offset`; returns bytes read or -1.
ssize_t read_at(int fd, void* buf, std::size_t count, off_t offset) {
  std::size_t done = 0;
  while (done < count) {
    const ssize_t n = ::pread(fd, static_cast<char*>(buf) + done,
                              count - done, offset + static_cast<off_t>(done));
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) break;
    done += static_cast<std::size_t>(n);
  }
  return static_cast<ssize_t>(done);
}

std::uint16_t load_u16(const unsigned char* p) {
  return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
std::uint32_t load_u32(const unsigned char* p) {
  return static_cast<std::uint32_t>(p[0]) |
         (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) |
         (static_cast<std::uint32_t>(p[3]) << 24);
}
std::uint64_t load_u64(const unsigned char* p) {
  return static_cast<std::uint64_t>(load_u32(p)) |
         (static_cast<std::uint64_t>(load_u32(p + 4)) << 32);
}

std::string env_value(const std::vector<std::string>& env,
                      const std::string& key, const std::string& fallback) {
  const std::string prefix = key + "=";
  for (const auto& entry : env) {
    if (entry.rfind(prefix, 0) == 0) return entry.substr(prefix.size());
  }
  return fallback;
}

ExecPlanResult plan_exec_depth(const std::string& rootfs,
                               const std::string& guest_path,
                               const std::vector<std::string>& argv,
                               const std::vector<std::string>& env,
                               const std::string& guest_cwd, int depth) {
  ExecPlanResult result;
  const std::string root = clean_rootfs(rootfs);
  if (depth > kMaxShebangDepth) {
    result.error = "too many levels of shebang interpreters: " + guest_path;
    return result;
  }
  if (guest_path.empty()) {
    result.error = "empty program path";
    return result;
  }

  // Locate the program: PATH search for bare names, otherwise resolve
  // the path as given.  Track the canonical guest path alongside the
  // host path (scripts need the guest path as their argument).
  std::string host_path;
  std::string guest_canonical;
  if (guest_path.find('/') == std::string::npos) {
    const std::string path_env =
        env_value(env, "PATH", "/usr/local/bin:/usr/bin:/bin");
    std::size_t i = 0;
    while (i <= path_env.size() && host_path.empty()) {
      std::size_t j = path_env.find(':', i);
      if (j == std::string::npos) j = path_env.size();
      std::string dir = path_env.substr(i, j - i);
      if (dir.empty()) dir = guest_cwd;  // empty PATH entry means cwd
      const std::string candidate_guest =
          normalize_guest_path(dir + "/" + guest_path);
      std::string err;
      auto candidate_host =
          resolve_guest_path(root, candidate_guest, "/", {}, &err);
      if (candidate_host && ::access(candidate_host->c_str(), X_OK) == 0) {
        host_path = *candidate_host;
        guest_canonical = candidate_guest;
      }
      i = j + 1;
    }
    if (host_path.empty()) {
      result.error = "program not found in guest PATH: " + guest_path;
      return result;
    }
  } else {
    std::string err;
    auto resolved = resolve_guest_path(root, guest_path, guest_cwd, {}, &err);
    if (!resolved) {
      result.error = err;
      return result;
    }
    host_path = *resolved;
    guest_canonical = (guest_path.front() == '/')
                          ? normalize_guest_path(guest_path)
                          : normalize_guest_path(guest_cwd + "/" + guest_path);
    // If the caller handed us an already-host path, the guest spelling
    // is its stripped form.
    if (is_within_rootfs(root, guest_path))
      guest_canonical = strip_rootfs_prefix(root, guest_path);
  }

  struct stat st {};
  if (::stat(host_path.c_str(), &st) != 0) {
    result.error = "cannot execute " + guest_canonical + " (" + host_path +
                   "): " + std::strerror(errno);
    return result;
  }
  if (!S_ISREG(st.st_mode)) {
    result.error = "cannot execute " + guest_canonical + ": not a regular file";
    return result;
  }

  const std::string argv0 = argv.empty() ? guest_path : argv[0];
  std::vector<std::string> rest;
  if (argv.size() > 1) rest.assign(argv.begin() + 1, argv.end());

  // Shebang script: plan the interpreter, passing the guest script path
  // so the interpreter's open() is remapped by the supervisor.
  Shebang shebang;
  std::string shebang_error;
  if (read_shebang(host_path, shebang, &shebang_error)) {
    std::vector<std::string> interp_argv;
    interp_argv.push_back(shebang.interpreter);
    if (shebang.argument) interp_argv.push_back(*shebang.argument);
    interp_argv.push_back(guest_canonical);
    interp_argv.insert(interp_argv.end(), rest.begin(), rest.end());
    ExecPlanResult inner = plan_exec_depth(root, shebang.interpreter,
                                           interp_argv, env, guest_cwd,
                                           depth + 1);
    if (!inner) {
      result.error = "interpreter for " + guest_canonical + ": " + inner.error;
      return result;
    }
    inner.plan->used_shebang = true;
    inner.plan->guest_path = guest_canonical;
    return inner;
  }
  if (!shebang_error.empty()) {
    result.error = shebang_error;
    return result;
  }

  std::string elf_error;
  auto elf = parse_elf_file(host_path, &elf_error);
  if (!elf) {
    result.error = elf_error;
    return result;
  }
  if (!elf->is_elf) {
    result.error = "cannot execute " + guest_canonical +
                   ": Exec format error (not ELF, no shebang)";
    return result;
  }

  ExecPlan plan;
  plan.env = env;
  plan.guest_path = guest_canonical;
  if (elf->interp) {
    std::string err;
    auto loader_host = resolve_guest_path(root, *elf->interp, "/", {}, &err);
    if (!loader_host) {
      result.error = "dynamic loader " + *elf->interp + ": " + err;
      return result;
    }
    if (::access(loader_host->c_str(), X_OK) != 0) {
      result.error = "dynamic loader " + *elf->interp + " (" + *loader_host +
                     "): " + std::strerror(errno);
      return result;
    }
    plan.used_loader = true;
    plan.host_executable = *loader_host;
    plan.host_argv = {
        *loader_host,
        "--library-path",
        root + "/usr/lib:" + root + "/lib:" + root + "/usr/lib64",
        "--argv0",
        argv0,
        host_path,
    };
    plan.host_argv.insert(plan.host_argv.end(), rest.begin(), rest.end());
  } else {
    // Static binary: no PT_INTERP for the kernel to mis-resolve.
    plan.host_executable = host_path;
    plan.host_argv.push_back(argv0);
    plan.host_argv.insert(plan.host_argv.end(), rest.begin(), rest.end());
  }
  result.plan = std::move(plan);
  return result;
}

}  // namespace

std::optional<ElfInfo> parse_elf_file(const std::string& host_path,
                                      std::string* error) {
  const int fd = ::open(host_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    set_error(error, "open " + host_path + ": " + std::strerror(errno));
    return std::nullopt;
  }
  unsigned char ehdr[64];
  const ssize_t n = read_at(fd, ehdr, sizeof(ehdr), 0);
  if (n < 0) {
    set_error(error, "read " + host_path + ": " + std::strerror(errno));
    ::close(fd);
    return std::nullopt;
  }
  ElfInfo info;
  if (n < 4 || ehdr[0] != 0x7f || ehdr[1] != 'E' || ehdr[2] != 'L' ||
      ehdr[3] != 'F') {
    ::close(fd);
    return info;  // readable, but not ELF
  }
  if (n < static_cast<ssize_t>(sizeof(ehdr))) {
    set_error(error, "truncated ELF header: " + host_path);
    ::close(fd);
    return std::nullopt;
  }
  // EI_CLASS=ELFCLASS64, EI_DATA=ELFDATA2LSB.  Guest binaries are
  // aarch64 (Android) or x86_64 (host tests), both ELF64-LE.
  if (ehdr[4] != 2 || ehdr[5] != 1) {
    set_error(error, "unsupported ELF class/data encoding: " + host_path);
    ::close(fd);
    return std::nullopt;
  }
  info.is_elf = true;
  info.machine = load_u16(ehdr + 18);
  const std::uint64_t phoff = load_u64(ehdr + 32);
  const std::uint16_t phentsize = load_u16(ehdr + 54);
  std::uint16_t phnum = load_u16(ehdr + 56);
  if (phoff == 0 || phnum == 0) {
    ::close(fd);
    return info;  // no program headers: treat as static
  }
  if (phentsize < 56) {
    set_error(error, "bad ELF program header size: " + host_path);
    ::close(fd);
    return std::nullopt;
  }
  // PN_XNUM (0xffff) stores the real count in section header 0; guest
  // binaries never have that many program headers, cap defensively.
  if (phnum > 1024) phnum = 1024;
  for (std::uint16_t i = 0; i < phnum; ++i) {
    unsigned char phdr[56];
    const off_t off = static_cast<off_t>(phoff + i * phentsize);
    if (read_at(fd, phdr, sizeof(phdr), off) !=
        static_cast<ssize_t>(sizeof(phdr))) {
      set_error(error, "truncated ELF program headers: " + host_path);
      ::close(fd);
      return std::nullopt;
    }
    const std::uint32_t type = load_u32(phdr);
    if (type != 3) continue;  // PT_INTERP
    const std::uint64_t p_offset = load_u64(phdr + 8);
    const std::uint64_t p_filesz = load_u64(phdr + 32);
    if (p_filesz == 0 || p_filesz > 4096) {
      set_error(error, "bad PT_INTERP size: " + host_path);
      ::close(fd);
      return std::nullopt;
    }
    std::string interp(static_cast<std::size_t>(p_filesz), '\0');
    if (read_at(fd, interp.data(), interp.size(),
                static_cast<off_t>(p_offset)) !=
        static_cast<ssize_t>(interp.size())) {
      set_error(error, "truncated PT_INTERP: " + host_path);
      ::close(fd);
      return std::nullopt;
    }
    while (!interp.empty() && interp.back() == '\0') interp.pop_back();
    info.interp = interp;
    break;
  }
  ::close(fd);
  return info;
}

bool read_shebang(const std::string& host_path, Shebang& out,
                  std::string* error) {
  const int fd = ::open(host_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    set_error(error, "open " + host_path + ": " + std::strerror(errno));
    return false;
  }
  char buf[512];
  const ssize_t n = read_at(fd, buf, sizeof(buf) - 1, 0);
  ::close(fd);
  if (n < 0) {
    set_error(error, "read " + host_path + ": " + std::strerror(errno));
    return false;
  }
  if (n < 2 || buf[0] != '#' || buf[1] != '!') return false;
  buf[n] = '\0';
  std::string line(buf + 2);
  const std::size_t eol = line.find('\n');
  if (eol != std::string::npos) line.resize(eol);
  // Trim whitespace and CR.
  const std::size_t first = line.find_first_not_of(" \t\r");
  if (first == std::string::npos) return false;  // "#!" alone: not usable
  const std::size_t last = line.find_last_not_of(" \t\r");
  line = line.substr(first, last - first + 1);
  const std::size_t split = line.find_first_of(" \t");
  if (split == std::string::npos) {
    out.interpreter = line;
    out.argument.reset();
  } else {
    out.interpreter = line.substr(0, split);
    const std::size_t arg_first = line.find_first_not_of(" \t", split);
    if (arg_first != std::string::npos)
      out.argument = line.substr(arg_first);
    else
      out.argument.reset();
  }
  return !out.interpreter.empty();
}

ExecPlanResult plan_exec(const std::string& rootfs,
                         const std::string& guest_path,
                         const std::vector<std::string>& argv,
                         const std::vector<std::string>& env,
                         const std::string& guest_cwd) {
  return plan_exec_depth(rootfs, guest_path, argv, env, guest_cwd, 0);
}

}  // namespace parch::shim
