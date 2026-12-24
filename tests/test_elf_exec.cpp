// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for parch::shim exec planning (ELF PT_INTERP + shebang).

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "parch/elf_exec.h"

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

static bool argv_contains(const std::vector<std::string>& argv,
                          const std::string& needle) {
  for (const auto& a : argv) {
    if (a == needle) return true;
  }
  return false;
}

int main() {
  // A real dynamically linked ELF from the host to plan against.
  std::string host_true;
  for (const char* candidate : {"/bin/true", "/usr/bin/true"}) {
    if (fs::exists(candidate)) {
      host_true = candidate;
      break;
    }
  }
  if (host_true.empty()) {
    std::fprintf(stderr, "no /bin/true on this host; skipping\n");
    return 0;
  }
  std::string error;
  auto elf = parse_elf_file(host_true, &error);
  CHECK(elf.has_value());
  if (!elf) return 1;
  CHECK(elf->is_elf);
  CHECK(elf->machine == 62 || elf->machine == 183);  // x86_64 or aarch64
  CHECK(elf->interp.has_value());
  if (!elf->interp) return 1;
  const std::string guest_loader = *elf->interp;

  char tmpl[] = "/tmp/parch-test-exec-XXXXXX";
  const char* made = mkdtemp(tmpl);
  if (!made) {
    std::perror("mkdtemp");
    return 1;
  }
  const std::string rootfs = made;

  // Rootfs: usr/bin/true (copy), the loader at its guest path,
  // bin/sh (copy), a shebang script, and a fake static ELF.
  fs::create_directories(rootfs + "/usr/bin");
  fs::create_directories(rootfs + "/bin");
  fs::copy_file(host_true, rootfs + "/usr/bin/true");
  fs::copy_file(host_true, rootfs + "/bin/sh");
  const std::string loader_host = rootfs + guest_loader;
  fs::create_directories(fs::path(loader_host).parent_path());
  std::ofstream(loader_host) << "fake loader\n";
  fs::permissions(loader_host, fs::perms::owner_all);

  {
    std::ofstream script(rootfs + "/usr/bin/hello");
    script << "#!/bin/sh -e\necho hello\n";
  }
  fs::permissions(rootfs + "/usr/bin/hello", fs::perms::owner_all);

  {
    // Minimal ELF64 header with no program headers => static binary.
    std::ofstream out(rootfs + "/usr/bin/static-tool", std::ios::binary);
    unsigned char ehdr[64] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0};
    ehdr[18] = 183;  // e_machine = AArch64 (little-endian low byte)
    out.write(reinterpret_cast<const char*>(ehdr), sizeof(ehdr));
  }
  fs::permissions(rootfs + "/usr/bin/static-tool", fs::perms::owner_all);

  const std::vector<std::string> env = {"PATH=/usr/bin:/bin", "HOME=/home/parch"};

  // Dynamically linked binary: loader invocation with --library-path
  // and --argv0 preserving the original argv[0].
  {
    auto result = plan_exec(rootfs, "/usr/bin/true", {"true", "--help"}, env);
    CHECK(result.plan.has_value());
    if (result.plan) {
      const ExecPlan& plan = *result.plan;
      CHECK(plan.used_loader);
      CHECK(!plan.used_shebang);
      CHECK_EQ(plan.host_executable, loader_host);
      CHECK_EQ(plan.guest_path, "/usr/bin/true");
      CHECK(argv_contains(plan.host_argv, "--library-path"));
      CHECK(argv_contains(plan.host_argv, rootfs + "/usr/lib:" + rootfs +
                                              "/lib:" + rootfs + "/usr/lib64"));
      CHECK(argv_contains(plan.host_argv, "--argv0"));
      CHECK(argv_contains(plan.host_argv, "true"));
      CHECK(argv_contains(plan.host_argv, rootfs + "/usr/bin/true"));
      CHECK(argv_contains(plan.host_argv, "--help"));
    } else {
      std::fprintf(stderr, "plan_exec(true): %s\n", result.error.c_str());
    }
  }

  // Bare name: guest PATH search.
  {
    auto result = plan_exec(rootfs, "true", {"true"}, env);
    CHECK(result.plan.has_value());
    if (result.plan) CHECK_EQ(result.plan->guest_path, "/usr/bin/true");
  }

  // Shebang script: interpreter planned recursively, optional argument
  // preserved, guest script path passed as the argument.
  {
    auto result = plan_exec(rootfs, "/usr/bin/hello", {"hello", "world"}, env);
    CHECK(result.plan.has_value());
    if (result.plan) {
      const ExecPlan& plan = *result.plan;
      CHECK(plan.used_shebang);
      CHECK(plan.used_loader);  // /bin/sh is dynamically linked
      CHECK_EQ(plan.guest_path, "/usr/bin/hello");
      CHECK(argv_contains(plan.host_argv, "-e"));
      CHECK(argv_contains(plan.host_argv, "/usr/bin/hello"));
      CHECK(argv_contains(plan.host_argv, "world"));
      CHECK(argv_contains(plan.host_argv, rootfs + "/bin/sh"));
    } else {
      std::fprintf(stderr, "plan_exec(hello): %s\n", result.error.c_str());
    }
    Shebang shebang;
    CHECK(read_shebang(rootfs + "/usr/bin/hello", shebang));
    CHECK_EQ(shebang.interpreter, "/bin/sh");
    CHECK(shebang.argument.has_value() && *shebang.argument == "-e");
  }

  // Static ELF: direct host execution, argv[0] preserved.
  {
    auto result =
        plan_exec(rootfs, "/usr/bin/static-tool", {"static-tool", "x"}, env);
    CHECK(result.plan.has_value());
    if (result.plan) {
      CHECK(!result.plan->used_loader);
      CHECK_EQ(result.plan->host_executable, rootfs + "/usr/bin/static-tool");
      CHECK_EQ(result.plan->host_argv.at(0), "static-tool");
      CHECK_EQ(result.plan->host_argv.at(1), "x");
    }
  }

  // Errors: missing program, non-ELF non-script file.
  {
    auto result = plan_exec(rootfs, "/usr/bin/nope", {"nope"}, env);
    CHECK(!result.plan.has_value());
    CHECK(!result.error.empty());
  }
  {
    std::ofstream(rootfs + "/usr/bin/not-a-program") << "just text\n";
    fs::permissions(rootfs + "/usr/bin/not-a-program", fs::perms::owner_all);
    auto result =
        plan_exec(rootfs, "/usr/bin/not-a-program", {"not-a-program"}, env);
    CHECK(!result.plan.has_value());
  }

  fs::remove_all(rootfs);
  std::printf("test_elf_exec: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
