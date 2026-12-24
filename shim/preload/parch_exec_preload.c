/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 tryparch contributors
 *
 * libparch_exec_preload.so -- guest-side exec transformer.
 *
 * Why this exists: seccomp user-notification cannot rewrite the
 * pathname argument of a guest execve() (the supervisor cannot safely
 * grow the guest's string buffer, and the kernel would read PT_INTERP
 * as a host path anyway).  So exec is transformed *before* the syscall,
 * in the guest process, by interposing the exec family:
 *
 *   execve("/usr/bin/foo", argv, envp)
 *     -> execve("<rootfs>/lib/ld-linux-aarch64.so.1",
 *               [loader, --library-path, <rootfs>/usr/lib:...,
 *                --argv0, argv[0], "<rootfs>/usr/bin/foo", argv[1..]],
 *               envp + PARCH_EXEC_BYPASS=1)
 *
 * The supervisor lets marked execve() calls through untouched; the
 * constructor below removes the marker from the new image's environ so
 * it never leaks into the session.  Shebang scripts are transformed
 * recursively through their interpreter, with the guest script path as
 * the argument (the supervisor remaps the interpreter's open()).
 *
 * This library is a *guest* component: it must be built against the
 * guest glibc (aarch64 for Android, x86_64 for host tests) and ships
 * inside the rootfs at /usr/lib/parch/libparch_exec_preload.so.  When
 * PARCH_ROOTFS is unset it is a transparent pass-through, so it is safe
 * (if pointless) to load outside parch-shim.
 *
 * Known limitation: guest code that issues the execve syscall directly,
 * bypassing libc, is not transformed; the supervisor answers EACCES.
 * Static binaries likewise cannot be interposed.  Both are documented
 * v0.1 limitations; glib/GTK/Phosh app launching goes through
 * posix_spawn/execvp and is covered.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

extern char **environ;

#define MAX_SHEBANG_DEPTH 4

/* ------------------------------------------------------------------ */
/* SIGSYS safety net (Android zygote seccomp)                          */
/*                                                                     */
/* The guest inherits Android's zygote seccomp allowlist, which        */
/* SECCOMP_RET_TRAPs syscalls bionic does not expose (clone3,          */
/* openat2, faccessat2, close_range, ...).  TRAP outranks the          */
/* supervisor's USER_NOTIF, so those calls never reach parch-shim;     */
/* without a handler the guest dies with SIGSYS.  Converting the       */
/* trap to -ENOSYS engages the fallback every libc already has        */
/* (clone3 -> clone, openat2 -> openat, faccessat2 -> faccessat).      */
/*                                                                     */
/* Per the kernel seccomp documentation, on SECCOMP_RET_TRAP the       */
/* program counter is already past the syscall instruction, so the    */
/* handler only fakes the return register (aarch64 x0, x86_64 rax).    */
/*                                                                     */
/* Installed from the constructor below -- the earliest point guest    */
/* code controls.  Syscalls glibc's loader issues before that          */
/* (rseq, set_robust_list during TLS setup) cannot be covered this     */
/* way; the launcher disables rseq via GLIBC_TUNABLES, and the rest    */
/* depends on the device allowlist.  A SIGSYS that is not a seccomp    */
/* trap is chained to the previous disposition.                        */

#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif

static struct sigaction parch_prev_sigsys;
static volatile sig_atomic_t parch_prev_sigsys_valid;
static volatile sig_atomic_t parch_sigsys_log_enabled;
/* One bit per syscall number already logged in this process. */
static volatile sig_atomic_t parch_sigsys_logged[1024 / 32];

static void parch_sigsys_log(int nr) {
  char buf[128];
  size_t len = 0;
  const char *prefix = "[parch-preload] SIGSYS seccomp trap: syscall ";
  while (*prefix && len < sizeof(buf) - 1) buf[len++] = *prefix++;
  char digits[16];
  int ndigits = 0;
  int value = nr;
  if (value == 0) digits[ndigits++] = '0';
  while (value > 0 && ndigits < (int)sizeof(digits)) {
    digits[ndigits++] = (char)('0' + value % 10);
    value /= 10;
  }
  while (ndigits > 0 && len < sizeof(buf) - 1) buf[len++] = digits[--ndigits];
  const char *suffix = " blocked by outer seccomp filter -> ENOSYS\n";
  while (*suffix && len < sizeof(buf) - 1) buf[len++] = *suffix++;
  ssize_t ignored = write(STDERR_FILENO, buf, len);
  (void)ignored;
}

static void parch_sigsys_handler(int sig, siginfo_t *info, void *context) {
  int saved_errno = errno;
  if (info && info->si_code == SYS_SECCOMP) {
    int nr = info->si_syscall;
    if (parch_sigsys_log_enabled && nr >= 0 && nr < 1024) {
      volatile sig_atomic_t *word = &parch_sigsys_logged[nr / 32];
      sig_atomic_t bit = (sig_atomic_t)(1u << (nr % 32));
      if (!(*word & bit)) {
        *word |= bit;
        parch_sigsys_log(nr);
      }
    }
    ucontext_t *uc = context;
#if defined(__aarch64__)
    uc->uc_mcontext.regs[0] =
        (unsigned long long)(-(long long)ENOSYS);
#elif defined(__x86_64__)
    uc->uc_mcontext.gregs[REG_RAX] = -(long long)ENOSYS;
#else
#error "parch preload supports aarch64 (Android guest) and x86_64 (host tests)"
#endif
    errno = saved_errno;
    return;
  }
  if (parch_prev_sigsys_valid &&
      (parch_prev_sigsys.sa_flags & SA_SIGINFO) &&
      parch_prev_sigsys.sa_sigaction) {
    parch_prev_sigsys.sa_sigaction(sig, info, context);
    errno = saved_errno;
    return;
  }
  if (parch_prev_sigsys_valid && parch_prev_sigsys.sa_handler &&
      parch_prev_sigsys.sa_handler != SIG_DFL &&
      parch_prev_sigsys.sa_handler != SIG_IGN) {
    parch_prev_sigsys.sa_handler(sig);
    errno = saved_errno;
    return;
  }
  if (parch_prev_sigsys_valid && parch_prev_sigsys.sa_handler == SIG_IGN) {
    errno = saved_errno;
    return;
  }
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = SIG_DFL;
  sigemptyset(&action.sa_mask);
  sigaction(SIGSYS, &action, NULL);
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGSYS);
  sigprocmask(SIG_UNBLOCK, &set, NULL);
  raise(SIGSYS);
  errno = saved_errno;
}

static void parch_install_sigsys_guard(void) {
  /* Log only inside a parch session; a stray LD_PRELOAD elsewhere
   * should stay silent (the handler itself is harmless either way). */
  const char *rootfs = getenv("PARCH_ROOTFS");
  parch_sigsys_log_enabled = (rootfs && rootfs[0] == '/') ? 1 : 0;
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = parch_sigsys_handler;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_SIGINFO | SA_RESTART;
  struct sigaction previous;
  if (sigaction(SIGSYS, &action, &previous) != 0) return;
  bool was_ours = (previous.sa_flags & SA_SIGINFO) &&
                  previous.sa_sigaction == parch_sigsys_handler;
  if (!was_ours) {
    parch_prev_sigsys = previous;
    parch_prev_sigsys_valid = 1;
  }
}

/* ------------------------------------------------------------------ */
/* small string-vector helper                                          */

struct strvec {
  char **items;
  size_t len;
  size_t cap;
};

static int strvec_push_owned(struct strvec *v, char *s) {
  if (!s) return -1;
  if (v->len + 2 > v->cap) {
    size_t cap = v->cap ? v->cap * 2 : 8;
    char **items = realloc(v->items, cap * sizeof(*items));
    if (!items) {
      free(s);
      return -1;
    }
    v->items = items;
    v->cap = cap;
  }
  v->items[v->len++] = s;
  v->items[v->len] = NULL;
  return 0;
}

static int strvec_push(struct strvec *v, const char *s) {
  return strvec_push_owned(v, strdup(s ? s : ""));
}

static void strvec_free(struct strvec *v) {
  if (!v->items) return;
  for (size_t i = 0; i < v->len; i++) free(v->items[i]);
  free(v->items);
  v->items = NULL;
  v->len = v->cap = 0;
}

/* ------------------------------------------------------------------ */
/* path helpers (C mirror of shim/src/path_resolver.cpp semantics)     */

static bool has_prefix(const char *path, const char *prefix) {
  size_t n = strlen(prefix);
  return strncmp(path, prefix, n) == 0 &&
         (path[n] == '\0' || path[n] == '/');
}

static bool is_passthrough(const char *guest) {
  if (guest[0] != '/') return false;
  if (has_prefix(guest, "/dev/shm")) return false; /* rootfs-backed */
  return has_prefix(guest, "/proc") || has_prefix(guest, "/sys") ||
         has_prefix(guest, "/dev");
}

/* Lexically normalize an absolute guest path into a malloc'd string. */
static char *normalize_guest(const char *path) {
  struct strvec stack = {0};
  char *copy = strdup(path);
  if (!copy) return NULL;
  char *save = NULL;
  for (char *tok = strtok_r(copy, "/", &save); tok;
       tok = strtok_r(NULL, "/", &save)) {
    if (strcmp(tok, ".") == 0) continue;
    if (strcmp(tok, "..") == 0) {
      if (stack.len > 0) free(stack.items[--stack.len]);
      continue;
    }
    if (strvec_push(&stack, tok) != 0) break;
  }
  free(copy);
  size_t total = 2;
  for (size_t i = 0; i < stack.len; i++) total += strlen(stack.items[i]) + 1;
  char *out = malloc(total);
  if (!out) {
    strvec_free(&stack);
    return NULL;
  }
  out[0] = '\0';
  if (stack.len == 0) strcpy(out, "/");
  for (size_t i = 0; i < stack.len; i++) {
    strcat(out, "/");
    strcat(out, stack.items[i]);
  }
  strvec_free(&stack);
  return out;
}

static char *join2(const char *a, const char *b) {
  size_t n = strlen(a) + strlen(b) + 2;
  char *out = malloc(n);
  if (!out) return NULL;
  snprintf(out, n, "%s/%s", a, b);
  return out;
}

/* Guest cwd: the supervisor's getcwd() already answers in guest
 * spelling; outside the shim, strip a rootfs prefix if present. */
static char *guest_cwd(const char *rootfs) {
  char buf[PATH_MAX];
  if (!getcwd(buf, sizeof(buf))) return strdup("/");
  if (has_prefix(buf, rootfs)) {
    const char *rest = buf + strlen(rootfs);
    return strdup(rest[0] ? rest : "/");
  }
  return strdup(buf);
}

/*
 * Resolve an absolute guest path to a host path, following symlink
 * components against the rootfs (absolute targets re-rooted, relative
 * targets in place, ".." clamped at the guest root, loop limit 40).
 * Returns a malloc'd host path or NULL with errno set.
 */
static char *resolve_walk(const char *rootfs, const char *guest_abs) {
  struct strvec pending = {0};   /* components still to process */
  struct strvec resolved = {0};  /* guest components settled so far */
  char *result = NULL;
  int symlinks = 0;

  /* Seed pending with the guest components, in order. */
  {
    char *copy = strdup(guest_abs);
    if (!copy) return NULL;
    char *save = NULL;
    for (char *tok = strtok_r(copy, "/", &save); tok;
         tok = strtok_r(NULL, "/", &save)) {
      if (strvec_push(&pending, tok) != 0) break;
    }
    free(copy);
  }

  size_t head = 0; /* index of next pending component */
  while (head < pending.len) {
    char *comp = pending.items[head++];
    if (strcmp(comp, ".") == 0) continue;
    if (strcmp(comp, "..") == 0) {
      if (resolved.len > 0) free(resolved.items[--resolved.len]);
      continue;
    }
    if (strvec_push(&resolved, comp) != 0) goto oom;

    /* Host path of the path resolved so far. */
    char guest_so_far[PATH_MAX] = "";
    for (size_t i = 0; i < resolved.len; i++) {
      strncat(guest_so_far, "/", sizeof(guest_so_far) - strlen(guest_so_far) - 1);
      strncat(guest_so_far, resolved.items[i],
              sizeof(guest_so_far) - strlen(guest_so_far) - 1);
    }
    char *host = join2(rootfs, guest_so_far[0] ? guest_so_far + 1 : ".");
    if (!host) goto oom;
    struct stat st;
    if (lstat(host, &st) != 0 || !S_ISLNK(st.st_mode)) {
      free(host);
      continue;
    }
    char target[PATH_MAX];
    ssize_t n = readlink(host, target, sizeof(target) - 1);
    free(host);
    if (n < 0) continue;
    target[n] = '\0';
    if (++symlinks > 40) {
      errno = ELOOP;
      goto out;
    }
    free(resolved.items[--resolved.len]); /* drop the symlink itself */

    /* Splice the target's components in front of the remaining ones. */
    struct strvec spliced = {0};
    if (target[0] == '/') {
      if (is_passthrough(target)) {
        /* e.g. an interpreter symlink into /proc: hand back the host
         * passthrough path plus any remaining components. */
        char *base = normalize_guest(target);
        result = base;
        for (size_t i = head; result && i < pending.len; i++) {
          char *next = join2(result, pending.items[i]);
          free(result);
          result = next;
        }
        strvec_free(&spliced);
        goto out;
      }
      /* Re-root: discard everything resolved so far. */
      for (size_t i = 0; i < resolved.len; i++) free(resolved.items[i]);
      resolved.len = 0;
      if (resolved.items) resolved.items[0] = NULL;
    }
    {
      char *copy = strdup(target);
      if (!copy) {
        strvec_free(&spliced);
        goto oom;
      }
      char *save = NULL;
      for (char *tok = strtok_r(copy, "/", &save); tok;
           tok = strtok_r(NULL, "/", &save)) {
        if (strvec_push(&spliced, tok) != 0) break;
      }
      free(copy);
    }
    for (size_t i = head; i < pending.len; i++) {
      if (strvec_push(&spliced, pending.items[i]) != 0) break;
    }
    strvec_free(&pending);
    pending = spliced;
    head = 0;
  }

  {
    char guest_final[PATH_MAX] = "";
    for (size_t i = 0; i < resolved.len; i++) {
      strncat(guest_final, "/", sizeof(guest_final) - strlen(guest_final) - 1);
      strncat(guest_final, resolved.items[i],
              sizeof(guest_final) - strlen(guest_final) - 1);
    }
    result = guest_final[0] ? join2(rootfs, guest_final + 1)
                            : strdup(rootfs);
  }
  goto out;

oom:
  errno = ENOMEM;
out:
  strvec_free(&pending);
  /* resolved strings beyond len (after a re-root) were already dropped
   * from len; free the live ones. */
  for (size_t i = 0; i < resolved.len; i++) free(resolved.items[i]);
  free(resolved.items);
  return result;
}

/* ------------------------------------------------------------------ */
/* ELF / shebang inspection                                            */

static uint16_t load_u16(const unsigned char *p) {
  return (uint16_t)(p[0] | (p[1] << 8));
}
static uint32_t load_u32(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static uint64_t load_u64(const unsigned char *p) {
  return (uint64_t)load_u32(p) | ((uint64_t)load_u32(p + 4) << 32);
}

/* Returns malloc'd PT_INTERP, or NULL when static / not ELF. */
static char *elf_interp(const char *host_path, bool *is_elf) {
  *is_elf = false;
  int fd = open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return NULL;
  unsigned char ehdr[64];
  ssize_t n = pread(fd, ehdr, sizeof(ehdr), 0);
  if (n < 4 || ehdr[0] != 0x7f || ehdr[1] != 'E' || ehdr[2] != 'L' ||
      ehdr[3] != 'F') {
    close(fd);
    return NULL;
  }
  if (n < (ssize_t)sizeof(ehdr) || ehdr[4] != 2 || ehdr[5] != 1) {
    close(fd);
    return NULL;
  }
  *is_elf = true;
  uint64_t phoff = load_u64(ehdr + 32);
  uint16_t phentsize = load_u16(ehdr + 54);
  uint16_t phnum = load_u16(ehdr + 56);
  if (phnum > 1024) phnum = 1024;
  char *interp = NULL;
  for (uint16_t i = 0; i < phnum && phoff && phentsize >= 56; i++) {
    unsigned char phdr[56];
    if (pread(fd, phdr, sizeof(phdr), (off_t)(phoff + i * phentsize)) !=
        (ssize_t)sizeof(phdr))
      break;
    if (load_u32(phdr) != 3) continue; /* PT_INTERP */
    uint64_t off = load_u64(phdr + 8);
    uint64_t size = load_u64(phdr + 32);
    if (size == 0 || size > 4096) break;
    interp = malloc(size + 1);
    if (!interp) break;
    if (pread(fd, interp, size, (off_t)off) != (ssize_t)size) {
      free(interp);
      interp = NULL;
      break;
    }
    interp[size] = '\0';
    break;
  }
  close(fd);
  return interp;
}

/* If host_path is a script, fill interp/arg (malloc'd) and return true. */
static bool read_shebang(const char *host_path, char **interp, char **arg) {
  *interp = NULL;
  *arg = NULL;
  int fd = open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[512];
  ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
  close(fd);
  if (n < 2 || buf[0] != '#' || buf[1] != '!') return false;
  buf[n] = '\0';
  char *line = buf + 2;
  char *eol = strchr(line, '\n');
  if (eol) *eol = '\0';
  while (*line == ' ' || *line == '\t') line++;
  char *end = line + strlen(line);
  while (end > line && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'))
    *--end = '\0';
  if (!*line) return false;
  char *split = line;
  while (*split && *split != ' ' && *split != '\t') split++;
  if (*split) {
    *split = '\0';
    char *a = split + 1;
    while (*a == ' ' || *a == '\t') a++;
    if (*a) *arg = strdup(a);
  }
  *interp = strdup(line);
  return *interp != NULL;
}

/* ------------------------------------------------------------------ */
/* exec planning                                                       */

struct plan {
  char *host_path;     /* malloc'd */
  struct strvec argv;  /* NULL-terminated */
};

static void plan_free(struct plan *p) {
  free(p->host_path);
  strvec_free(&p->argv);
  p->host_path = NULL;
}

static const char *env_lookup(char *const *envp, const char *key) {
  size_t klen = strlen(key);
  if (!envp) envp = environ;
  for (size_t i = 0; envp && envp[i]; i++) {
    if (strncmp(envp[i], key, klen) == 0 && envp[i][klen] == '=')
      return envp[i] + klen + 1;
  }
  return NULL;
}

static int build_plan(const char *rootfs, const char *pathname,
                      char *const *argv, char *const *envp, int depth,
                      struct plan *out) {
  memset(out, 0, sizeof(*out));
  if (depth > MAX_SHEBANG_DEPTH) {
    errno = ELOOP;
    return -1;
  }
  char *guest_canonical = NULL;
  char *host_path = NULL;

  if (!strchr(pathname, '/')) {
    /* Bare name: search the guest PATH inside the rootfs. */
    const char *path_env = env_lookup(envp, "PATH");
    if (!path_env) path_env = "/usr/local/bin:/usr/bin:/bin";
    char *copy = strdup(path_env);
    if (!copy) return -1;
    char *save = NULL;
    for (char *dir = strtok_r(copy, ":", &save); dir && !host_path;
         dir = strtok_r(NULL, ":", &save)) {
      char *cwd = NULL;
      const char *base = dir;
      if (!*dir) {
        cwd = guest_cwd(rootfs);
        base = cwd;
      }
      char *joined = join2(base, pathname);
      char *candidate_guest = joined ? normalize_guest(joined) : NULL;
      free(joined);
      free(cwd);
      if (!candidate_guest) continue;
      char *candidate_host = resolve_walk(rootfs, candidate_guest);
      if (candidate_host && access(candidate_host, X_OK) == 0) {
        host_path = candidate_host;
        guest_canonical = candidate_guest;
      } else {
        free(candidate_host);
        free(candidate_guest);
      }
    }
    free(copy);
    if (!host_path) {
      errno = ENOENT;
      return -1;
    }
  } else if (pathname[0] == '/') {
    if (has_prefix(pathname, rootfs)) {
      host_path = strdup(pathname);
      const char *rest = pathname + strlen(rootfs);
      guest_canonical = strdup(rest[0] ? rest : "/");
    } else if (is_passthrough(pathname)) {
      host_path = strdup(pathname);
      guest_canonical = strdup(pathname);
    } else {
      guest_canonical = normalize_guest(pathname);
      host_path = guest_canonical ? resolve_walk(rootfs, guest_canonical)
                                   : NULL;
    }
  } else {
    char *cwd = guest_cwd(rootfs);
    char *joined = cwd ? join2(cwd, pathname) : NULL;
    free(cwd);
    guest_canonical = joined ? normalize_guest(joined) : NULL;
    free(joined);
    host_path = guest_canonical ? resolve_walk(rootfs, guest_canonical) : NULL;
  }
  if (!host_path || !guest_canonical) {
    free(host_path);
    free(guest_canonical);
    if (!errno) errno = ENOMEM;
    return -1;
  }

  const char *argv0 = (argv && argv[0]) ? argv[0] : pathname;

  char *interp = NULL, *interp_arg = NULL;
  if (read_shebang(host_path, &interp, &interp_arg)) {
    struct strvec interp_argv = {0};
    strvec_push(&interp_argv, interp);
    if (interp_arg) strvec_push(&interp_argv, interp_arg);
    /* Guest script path: the interpreter's open() is remapped. */
    strvec_push(&interp_argv, guest_canonical);
    for (size_t i = 1; argv && argv[i]; i++) strvec_push(&interp_argv, argv[i]);
    int r = build_plan(rootfs, interp, interp_argv.items, envp, depth + 1,
                       out);
    int saved = errno;
    strvec_free(&interp_argv);
    free(interp);
    free(interp_arg);
    free(host_path);
    free(guest_canonical);
    errno = saved;
    return r;
  }

  bool is_elf = false;
  char *loader_guest = elf_interp(host_path, &is_elf);
  if (!is_elf) {
    free(host_path);
    free(guest_canonical);
    errno = ENOEXEC;
    return -1;
  }
  if (loader_guest) {
    char *loader_norm = normalize_guest(loader_guest);
    char *loader_host =
        loader_norm ? resolve_walk(rootfs, loader_norm) : NULL;
    free(loader_norm);
    free(loader_guest);
    if (!loader_host) {
      free(host_path);
      free(guest_canonical);
      return -1;
    }
    char libpath[PATH_MAX];
    snprintf(libpath, sizeof(libpath), "%s/usr/lib:%s/lib:%s/usr/lib64",
             rootfs, rootfs, rootfs);
    strvec_push(&out->argv, loader_host);
    strvec_push(&out->argv, "--library-path");
    strvec_push(&out->argv, libpath);
    strvec_push(&out->argv, "--argv0");
    strvec_push(&out->argv, argv0);
    strvec_push(&out->argv, host_path);
    for (size_t i = 1; argv && argv[i]; i++) strvec_push(&out->argv, argv[i]);
    out->host_path = loader_host;
  } else {
    strvec_push(&out->argv, argv0);
    for (size_t i = 1; argv && argv[i]; i++) strvec_push(&out->argv, argv[i]);
    out->host_path = host_path;
    host_path = NULL;
  }
  free(host_path);
  free(guest_canonical);
  return 0;
}

/* Copy envp, replacing/adding the bypass marker. */
static int build_env(char *const *envp, struct strvec *out) {
  memset(out, 0, sizeof(*out));
  if (!envp) envp = environ;
  for (size_t i = 0; envp && envp[i]; i++) {
    if (strncmp(envp[i], "PARCH_EXEC_BYPASS=", 18) == 0) continue;
    if (strvec_push(out, envp[i]) != 0) return -1;
  }
  return strvec_push(out, "PARCH_EXEC_BYPASS=1");
}

/* ------------------------------------------------------------------ */
/* real functions                                                      */

typedef int (*execve_fn)(const char *, char *const *, char *const *);
typedef int (*execveat_fn)(int, const char *, char *const *, char *const *,
                           int);
typedef int (*posix_spawn_fn)(pid_t *, const char *,
                              const posix_spawn_file_actions_t *,
                              const posix_spawnattr_t *, char *const *,
                              char *const *);

static execve_fn real_execve_fn(void) {
  static execve_fn fn;
  if (!fn) fn = (execve_fn)dlsym(RTLD_NEXT, "execve");
  return fn;
}
static execveat_fn real_execveat_fn(void) {
  static execveat_fn fn;
  if (!fn) fn = (execveat_fn)dlsym(RTLD_NEXT, "execveat");
  return fn;
}
static posix_spawn_fn real_posix_spawn_fn(void) {
  static posix_spawn_fn fn;
  if (!fn) fn = (posix_spawn_fn)dlsym(RTLD_NEXT, "posix_spawn");
  return fn;
}

/* Earliest user constructor priority: the SIGSYS guard should be in
 * place before any other preload/library constructor issues a
 * syscall Android might trap. */
__attribute__((constructor(101))) static void parch_preload_init(void) {
  parch_install_sigsys_guard();
  /* The marker that let this image exec must not leak to children:
   * every later exec goes through the interposers again and re-adds
   * it for that call only. */
  unsetenv("PARCH_EXEC_BYPASS");
}

static const char *parch_rootfs(void) {
  const char *rootfs = getenv("PARCH_ROOTFS");
  return (rootfs && rootfs[0] == '/') ? rootfs : NULL;
}

static int do_execve(const char *pathname, char *const *argv,
                     char *const *envp) {
  const char *rootfs = parch_rootfs();
  execve_fn real = real_execve_fn();
  if (!real) {
    errno = ENOSYS;
    return -1;
  }
  if (!rootfs) return real(pathname, argv, envp);

  struct plan plan;
  if (build_plan(rootfs, pathname, argv, envp, 0, &plan) != 0) return -1;
  struct strvec env;
  if (build_env(envp, &env) != 0) {
    plan_free(&plan);
    errno = ENOMEM;
    return -1;
  }
  real(plan.host_path, plan.argv.items, env.items);
  int saved = errno;
  plan_free(&plan);
  strvec_free(&env);
  errno = saved;
  return -1;
}

/* ------------------------------------------------------------------ */
/* interposers                                                         */

int execve(const char *pathname, char *const *argv, char *const *envp) {
  return do_execve(pathname, argv, envp);
}

int execveat(int dirfd, const char *pathname, char *const *argv,
             char *const *envp, int flags) {
  const char *rootfs = parch_rootfs();
  if (!rootfs) {
    execveat_fn real = real_execveat_fn();
    if (!real) {
      errno = ENOSYS;
      return -1;
    }
    return real(dirfd, pathname, argv, envp, flags);
  }
  if (pathname[0] == '\0' && (flags & AT_EMPTY_PATH)) {
    /* Executing an already-open fd: the fd names a host file, so pass
     * through with the marker.  PT_INTERP rewriting is impossible here
     * (documented limitation). */
    execveat_fn real = real_execveat_fn();
    if (!real) {
      errno = ENOSYS;
      return -1;
    }
    struct strvec env;
    if (build_env(envp, &env) != 0) {
      errno = ENOMEM;
      return -1;
    }
    real(dirfd, pathname, argv, env.items, flags);
    int saved = errno;
    strvec_free(&env);
    errno = saved;
    return -1;
  }
  if (pathname[0] != '/' && dirfd != AT_FDCWD) {
    char proc_path[64];
    snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", dirfd);
    char host_dir[PATH_MAX];
    ssize_t n = readlink(proc_path, host_dir, sizeof(host_dir) - 1);
    if (n < 0) return -1;
    host_dir[n] = '\0';
    const char *guest_dir = host_dir;
    if (has_prefix(host_dir, rootfs)) {
      guest_dir = host_dir + strlen(rootfs);
      if (!guest_dir[0]) guest_dir = "/";
    }
    char *joined = join2(guest_dir, pathname);
    if (!joined) {
      errno = ENOMEM;
      return -1;
    }
    int r = do_execve(joined, argv, envp);
    int saved = errno;
    free(joined);
    errno = saved;
    return r;
  }
  return do_execve(pathname, argv, envp);
}

int execv(const char *pathname, char *const *argv) {
  return do_execve(pathname, argv, environ);
}

int execvp(const char *file, char *const *argv) {
  /* PATH search happens in build_plan against the guest PATH. */
  return do_execve(file, argv, environ);
}

int execvpe(const char *file, char *const *argv, char *const *envp) {
  return do_execve(file, argv, envp);
}

static int exec_list(const char *pathname, const char *arg0, va_list ap,
                     bool search_path) {
  (void)search_path; /* build_plan searches PATH for bare names */
  struct strvec argv = {0};
  strvec_push(&argv, arg0 ? arg0 : pathname);
  const char *arg;
  while ((arg = va_arg(ap, const char *)) != NULL) strvec_push(&argv, arg);
  int r = do_execve(pathname, argv.items, environ);
  int saved = errno;
  strvec_free(&argv);
  errno = saved;
  return r;
}

int execl(const char *pathname, const char *arg0, ...) {
  va_list ap;
  va_start(ap, arg0);
  int r = exec_list(pathname, arg0, ap, false);
  va_end(ap);
  return r;
}

int execlp(const char *file, const char *arg0, ...) {
  va_list ap;
  va_start(ap, arg0);
  int r = exec_list(file, arg0, ap, true);
  va_end(ap);
  return r;
}

static int do_posix_spawn(pid_t *pid, const char *pathname,
                          const posix_spawn_file_actions_t *file_actions,
                          const posix_spawnattr_t *attrp, char *const *argv,
                          char *const *envp) {
  const char *rootfs = parch_rootfs();
  posix_spawn_fn real = real_posix_spawn_fn();
  if (!real) return ENOSYS;
  if (!rootfs)
    return real(pid, pathname, file_actions, attrp, argv, envp);

  struct plan plan;
  if (build_plan(rootfs, pathname, argv, envp, 0, &plan) != 0) return errno;
  struct strvec env;
  if (build_env(envp, &env) != 0) {
    plan_free(&plan);
    return ENOMEM;
  }

  int result;
  if (file_actions || attrp) {
    /* File actions / spawn attributes are opaque; the real
     * posix_spawn honours them, and its child execve carries the
     * marker environment, so the supervisor lets it through. */
    result = real(pid, plan.host_path, file_actions, attrp, plan.argv.items,
                  env.items);
  } else {
    /* Plain spawn: fork + transformed exec, reporting exec failure
     * synchronously through a CLOEXEC pipe like glibc does. */
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) {
      result = errno;
      goto out;
    }
    pid_t child = fork();
    if (child < 0) {
      result = errno;
      close(pipefd[0]);
      close(pipefd[1]);
      goto out;
    }
    if (child == 0) {
      close(pipefd[0]);
      execve_fn real_exec = real_execve_fn();
      if (real_exec) real_exec(plan.host_path, plan.argv.items, env.items);
      int e = errno ? errno : ENOEXEC;
      (void)!write(pipefd[1], &e, sizeof(e));
      _exit(127);
    }
    close(pipefd[1]);
    int child_errno = 0;
    ssize_t n;
    do {
      n = read(pipefd[0], &child_errno, sizeof(child_errno));
    } while (n < 0 && errno == EINTR);
    close(pipefd[0]);
    if (n == (ssize_t)sizeof(child_errno)) {
      int status;
      while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
      }
      result = child_errno;
    } else {
      if (pid) *pid = child;
      result = 0;
    }
  }
out:
  plan_free(&plan);
  strvec_free(&env);
  return result;
}

int posix_spawn(pid_t *pid, const char *pathname,
                const posix_spawn_file_actions_t *file_actions,
                const posix_spawnattr_t *attrp, char *const *argv,
                char *const *envp) {
  return do_posix_spawn(pid, pathname, file_actions, attrp, argv, envp);
}

int posix_spawnp(pid_t *pid, const char *file,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *attrp, char *const *argv,
                 char *const *envp) {
  /* Guest PATH search happens in build_plan. */
  return do_posix_spawn(pid, file, file_actions, attrp, argv, envp);
}

/* chdir/fchdir: a raw chdir("/home/parch") would fail on the Android
 * host, where that path does not exist.  Transform to the host path so
 * the process really moves (keeping /proc/<pid>/cwd truthful for fork
 * inheritance); the supervisor recognises host rootfs paths and lets
 * them through, and answers untransformed guest chdir syscalls itself
 * by tracking the guest cwd. */
typedef int (*chdir_fn)(const char *);
typedef int (*fchdir_fn)(int);

int chdir(const char *path) {
  static chdir_fn real;
  if (!real) real = (chdir_fn)dlsym(RTLD_NEXT, "chdir");
  if (!real) {
    errno = ENOSYS;
    return -1;
  }
  const char *rootfs = parch_rootfs();
  if (!rootfs) return real(path);
  if (has_prefix(path, rootfs) || is_passthrough(path)) return real(path);

  char *guest_abs;
  if (path[0] == '/') {
    guest_abs = normalize_guest(path);
  } else {
    char *cwd = guest_cwd(rootfs);
    char *joined = cwd ? join2(cwd, path) : NULL;
    free(cwd);
    guest_abs = joined ? normalize_guest(joined) : NULL;
    free(joined);
  }
  if (!guest_abs) {
    errno = ENOMEM;
    return -1;
  }
  /* The guest runtime dir may be backed by a host directory outside
   * the rootfs (--runtime-dir); only the supervisor knows where, so
   * hand it the guest path and let it track the cwd. */
  const char *xdg = getenv("XDG_RUNTIME_DIR");
  if ((xdg && has_prefix(guest_abs, xdg)) ||
      has_prefix(guest_abs, "/run/user/1000")) {
    int r = real(guest_abs);
    int saved = errno;
    free(guest_abs);
    errno = saved;
    return r;
  }
  char *host = resolve_walk(rootfs, guest_abs);
  free(guest_abs);
  if (!host) return -1;
  int r = real(host);
  int saved = errno;
  free(host);
  errno = saved;
  return r;
}

int fchdir(int fd) {
  static fchdir_fn real;
  if (!real) real = (fchdir_fn)dlsym(RTLD_NEXT, "fchdir");
  if (!real) {
    errno = ENOSYS;
    return -1;
  }
  /* The fd already names a host directory. */
  return real(fd);
}
