#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Integration test for parch-shim: build a fake rootfs from the current
# system's binaries and run guest programs under the seccomp supervisor.
#
# Usage: tests/integration_shim.sh [BUILD_DIR]   (default ./build)
#
# Run this in the environment whose binaries the guest should execute:
# on the x86_64 host with an x86_64 build, or inside the plain Arch
# Linux aarch64 rootfs (qemu-user on x86_64, native on Android) with an
# aarch64 build.  The script copies /bin/sh, coreutils and their shared
# libraries into a temp rootfs, so no root and no network are needed.
set -u

BUILD_DIR="${1:-./build}"
SHIM=""
PRELOAD=""
for candidate in "$BUILD_DIR/shim/parch-shim" "$BUILD_DIR/parch-shim"; do
    [ -x "$candidate" ] && SHIM="$candidate" && break
done
for candidate in "$BUILD_DIR/shim/libparch_exec_preload.so" \
                 "$BUILD_DIR/libparch_exec_preload.so"; do
    [ -f "$candidate" ] && PRELOAD="$candidate" && break
done
if [ -z "$SHIM" ] || [ -z "$PRELOAD" ]; then
    echo "FAIL: parch-shim / libparch_exec_preload.so not found under $BUILD_DIR"
    exit 1
fi
# Absolute paths: the guest child chdirs into the rootfs.
SHIM="$(cd "$(dirname "$SHIM")" && pwd)/$(basename "$SHIM")"
PRELOAD="$(cd "$(dirname "$PRELOAD")" && pwd)/$(basename "$PRELOAD")"

ROOTFS="$(mktemp -d /tmp/parch-integration-rootfs-XXXXXX)"
trap 'rm -rf "$ROOTFS"' EXIT INT TERM

PASS=0
FAIL=0
check() { # check <name> <expected-substring> <actual-output>
    if printf '%s' "$3" | grep -qF "$2"; then
        echo "PASS: $1"
        PASS=$((PASS + 1))
    else
        echo "FAIL: $1 (want substring '$2', got '$3')"
        FAIL=$((FAIL + 1))
    fi
}
check_status() { # check_status <name> <expected> <actual>
    if [ "$2" -eq "$3" ]; then
        echo "PASS: $1"
        PASS=$((PASS + 1))
    else
        echo "FAIL: $1 (want status $2, got $3)"
        FAIL=$((FAIL + 1))
    fi
}

# --- build the fake rootfs -------------------------------------------
mkdir -p "$ROOTFS/etc" "$ROOTFS/usr/bin" "$ROOTFS/usr/lib/parch" \
         "$ROOTFS/run/shm" "$ROOTFS/home/parch" "$ROOTFS/tmp"
printf 'parch-ok\n' > "$ROOTFS/etc/parch-marker"
ln -s /etc/parch-marker "$ROOTFS/etc/marker-link"
ln -s usr/bin "$ROOTFS/bin"
cp "$PRELOAD" "$ROOTFS/usr/lib/parch/libparch_exec_preload.so"

# Copy a host binary and its shared libraries (ldd) into the rootfs at
# their guest paths, including the PT_INTERP loader.
copy_with_libs() {
    src="$1"
    guest="$2"
    mkdir -p "$ROOTFS$(dirname "$guest")"
    cp -L "$src" "$ROOTFS$guest"
    chmod +x "$ROOTFS$guest"
    # ldd lines: "libfoo.so => /usr/lib/libfoo.so (0x...)" and the
    # loader line "/lib64/ld-linux-x86-64.so.2 (0x...)".
    ldd "$src" 2>/dev/null | awk '{for (i=1;i<=NF;i++) if ($i ~ /^\//) print $i}' |
    while read -r lib; do
        [ -f "$lib" ] || continue
        mkdir -p "$ROOTFS$(dirname "$lib")"
        [ -e "$ROOTFS$lib" ] || cp -L "$lib" "$ROOTFS$lib"
    done
}

for tool in sh cat ls pwd stat readlink id true env mkdir touch rm; do
    # Prefer real paths: `command -v pwd`/`true` in sh prints the bare
    # builtin name, not a path to copy.
    src=""
    for candidate in "/usr/bin/$tool" "/bin/$tool"; do
        [ -x "$candidate" ] && src="$candidate" && break
    done
    if [ -z "$src" ]; then
        found="$(command -v "$tool" || true)"
        case "$found" in */*) src="$found" ;; esac
    fi
    [ -n "$src" ] || { echo "FAIL: host tool $tool not found"; exit 1; }
    copy_with_libs "$src" "/usr/bin/$tool"
done
mkdir -p "$ROOTFS/home/parch/sub"

run_guest() {
    timeout 30 "$SHIM" --rootfs "$ROOTFS" -- "$@"
}

# --- tests -------------------------------------------------------------
out="$(run_guest /bin/cat /etc/parch-marker 2>&1)"
check "cat guest marker via absolute path" "parch-ok" "$out"

out="$(run_guest /bin/sh -c 'cat /etc/marker-link' 2>&1)"
check "absolute symlink inside rootfs re-rooted" "parch-ok" "$out"

out="$(run_guest /bin/sh -c 'cd /etc && cat parch-marker && pwd' 2>&1)"
check "relative open after cd" "parch-ok" "$out"
check "pwd reports guest cwd" "/etc" "$out"

out="$(run_guest /bin/sh -c '/bin/cat /etc/parch-marker; exec /bin/true' 2>&1)"
status=$?
check "shell execs another guest binary (preload transform)" "parch-ok" "$out"
check_status "exec /bin/true exit status" 0 "$status"

out="$(run_guest /bin/sh -c 'cat /etc/parch-marker | cat' 2>&1)"
check "pipeline (fork + execvp-style spawn)" "parch-ok" "$out"

out="$(run_guest /bin/sh -c 'stat -c %s /etc/parch-marker; readlink /etc/marker-link' 2>&1)"
check "statx/newfstatat size" "9" "$out"
check "readlink returns guest target verbatim" "/etc/parch-marker" "$out"

# Supervisor/preload log lines share stderr with the guest; strip them
# before judging what the guest itself printed.
out="$(run_guest /bin/sh -c 'readlink /proc/self/exe' 2>&1 | grep -v '^\[parch-')"
case "$out" in
    *"$ROOTFS"*) echo "FAIL: /proc/self/exe leaks host rootfs path: $out"; FAIL=$((FAIL + 1)) ;;
    /*) echo "PASS: /proc/self/exe in guest spelling ($out)"; PASS=$((PASS + 1)) ;;
    *) echo "FAIL: /proc/self/exe unexpected: $out"; FAIL=$((FAIL + 1)) ;;
esac

out="$(run_guest /bin/sh -c 'mkdir -p /tmp/work && touch /tmp/work/file && ls /tmp/work && rm /tmp/work/file' 2>&1)"
check "mkdir/touch/ls/rm inside rootfs" "file" "$out"
if [ -e "$ROOTFS/tmp/work/file" ]; then
    echo "FAIL: rm did not remove rootfs file"; FAIL=$((FAIL + 1))
else
    echo "PASS: rm removed rootfs file"; PASS=$((PASS + 1))
fi

out="$(timeout 30 "$SHIM" --rootfs "$ROOTFS" --fake-root -- /usr/bin/id -u 2>&1)"
check "fake-root getuid reports 0" "0" "$out"

# Guest must not see the host /etc: a host-only file stays invisible.
if [ -f /etc/hostname ]; then
    out="$(run_guest /bin/sh -c 'cat /etc/hostname 2>&1; echo status:$?' 2>&1)"
    check "host /etc not visible in guest" "status:1" "$out"
fi

# /dev/null passthrough and /dev/shm rootfs backing.
out="$(run_guest /bin/sh -c 'echo x > /dev/null && echo devnull-ok; echo y > /dev/shm/seg && cat /dev/shm/seg' 2>&1)"
check "/dev/null passthrough" "devnull-ok" "$out"
check "/dev/shm backed by rootfs/run/shm" "y" "$out"

# chdir to a directory that exists only in the guest.
out="$(run_guest /bin/sh -c 'cd /home/parch/sub && pwd && cat ../../../etc/parch-marker' 2>&1)"
check "cd to guest-only dir + pwd" "/home/parch/sub" "$out"
check "relative open from guest-only cwd" "parch-ok" "$out"

# --runtime-dir: guest /run/user/1000 is one coherent host directory
# for every path syscall, not only AF_UNIX bind/connect.
RUNTIME_DIR="$(mktemp -d /tmp/parch-integration-run-XXXXXX)"
printf 'host-runtime-file\n' > "$RUNTIME_DIR/host-file"
run_runtime() {
    # Host XDG_RUNTIME_DIR deliberately points elsewhere (GitHub
    # runners use /run/user/1001): the guest runtime dir is fixed at
    # /run/user/1000 and must not be inherited from the host env.
    XDG_RUNTIME_DIR=/run/user/1001 timeout 30 "$SHIM" \
        --rootfs "$ROOTFS" --runtime-dir "$RUNTIME_DIR" \
        --preload /usr/lib/parch/libparch_exec_preload.so -- "$@"
}
# shellcheck disable=SC2016 # $XDG_RUNTIME_DIR must expand in the guest
out="$(run_runtime /bin/sh -c 'echo "xdg=$XDG_RUNTIME_DIR"' 2>&1)"
check "guest XDG_RUNTIME_DIR ignores host env" "xdg=/run/user/1000" "$out"
out="$(run_runtime /bin/sh -c 'cat /run/user/1000/host-file; stat -c %s /run/user/1000/host-file; ls /run/user/1000' 2>&1)"
check "guest cat of host runtime-dir file" "host-runtime-file" "$out"
check "guest stat of host runtime-dir file" "18" "$out"
check "guest ls of runtime dir" "host-file" "$out"
out="$(run_runtime /bin/sh -c 'echo guest-made > /run/user/1000/guest-file && mkdir /run/user/1000/subdir' 2>&1)"
if [ -f "$RUNTIME_DIR/guest-file" ] && [ -d "$RUNTIME_DIR/subdir" ]; then
    echo "PASS: guest-created file+dir appear in host runtime dir"
    PASS=$((PASS + 1))
else
    echo "FAIL: guest-created file+dir missing in host runtime dir ($out)"
    FAIL=$((FAIL + 1))
fi
# Other /run paths stay rootfs-backed.
out="$(run_runtime /bin/sh -c 'echo rootfs-run > /run/rootfs-file' 2>&1)"
if [ -f "$ROOTFS/run/rootfs-file" ] && [ ! -e "$RUNTIME_DIR/rootfs-file" ]; then
    echo "PASS: /run outside runtime prefix stays in rootfs"
    PASS=$((PASS + 1))
else
    echo "FAIL: /run rootfs backing broken ($out)"
    FAIL=$((FAIL + 1))
fi

# AF_UNIX bind/connect through the runtime dir, if a C compiler is
# available to build the guest helper.
if command -v cc >/dev/null 2>&1; then
    HELPER_SRC="$(mktemp /tmp/parch-sock-helper-XXXXXX.c)"
    cat > "$HELPER_SRC" <<'EOF'
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
int main(int argc, char **argv) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, "/run/user/1000/test.sock", sizeof(addr.sun_path) - 1);
    if (argc > 1 && strcmp(argv[1], "bind") == 0) {
        unlink(addr.sun_path);
        if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("bind"); return 1; }
        if (listen(fd, 1) != 0) { perror("listen"); return 1; }
        int client = accept(fd, NULL, NULL);
        if (client < 0) { perror("accept"); return 1; }
        char buf[64] = {0};
        ssize_t n = read(client, buf, sizeof(buf) - 1);
        printf("server got: %s\n", n > 0 ? buf : "?");
        return 0;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("connect"); return 1; }
    if (write(fd, "ping", 4) != 4) return 1;
    printf("client sent ping\n");
    return 0;
}
EOF
    if cc -O2 -o /tmp/parch-sock-helper "$HELPER_SRC" 2>/dev/null; then
        copy_with_libs /tmp/parch-sock-helper /usr/bin/sock-helper
        run_runtime /usr/bin/sock-helper bind > /tmp/parch-sock-server.log 2>&1 &
        server_pid=$!
        sleep 1
        if [ -S "$RUNTIME_DIR/test.sock" ]; then
            echo "PASS: guest-bound socket appears in host runtime dir"
            PASS=$((PASS + 1))
        else
            echo "FAIL: guest-bound socket not in host runtime dir"
            FAIL=$((FAIL + 1))
        fi
        out="$(run_runtime /usr/bin/sock-helper connect 2>&1)"
        check "guest connect via runtime-dir socket" "client sent ping" "$out"
        wait "$server_pid" 2>/dev/null
        out="$(cat /tmp/parch-sock-server.log)"
        check "guest socket server received data" "server got: ping" "$out"
    fi
    rm -f "$HELPER_SRC" /tmp/parch-sock-helper /tmp/parch-sock-server.log
fi
rm -rf "$RUNTIME_DIR"

# --shared-dir: guest /home/parch/Shared is a host directory.
SHARED_DIR="$(mktemp -d /tmp/parch-integration-shared-XXXXXX)"
printf 'host-shared-file\n' > "$SHARED_DIR/from-host.txt"
run_shared() {
    timeout 30 "$SHIM" --rootfs "$ROOTFS" --shared-dir "$SHARED_DIR" \
        --preload "$PRELOAD" -- "$@"
}
out="$(run_shared /bin/sh -c 'cat /home/parch/Shared/from-host.txt; cd /home/parch/Shared && pwd; echo from-guest > /home/parch/Shared/from-guest.txt' 2>&1)"
check "guest cat of host shared file" "host-shared-file" "$out"
check "guest pwd in shared dir" "/home/parch/Shared" "$out"
if [ -f "$SHARED_DIR/from-guest.txt" ]; then
    echo "PASS: guest-created file appears in host shared dir"
    PASS=$((PASS + 1))
else
    echo "FAIL: guest-created shared file missing ($out)"
    FAIL=$((FAIL + 1))
fi
rm -rf "$SHARED_DIR"

# --- Android zygote-seccomp simulation --------------------------------
# Android app processes inherit a seccomp allowlist that TRAPs
# (SIGSYS) syscalls bionic does not expose -- process_vm_readv/writev
# and pidfd_open/pidfd_getfd in the supervisor, openat2/faccessat2/
# close_range in the guest.  (clone3 is deliberately not trapped:
# bionic's SECCOMP_ALLOWLIST_COMMON.TXT allowlists it, and glibc
# pthread_create issues it with SIGSYS blocked, which no handler can
# convert -- trapping it here would simulate a filter Android does
# not ship.)  TRAP outranks the shim's
# USER_NOTIF, so this wrapper filter (installed around the whole
# shim, inherited by supervisor and guest alike) reproduces the
# on-device failure mode: without the SIGSYS guard + /proc/<pid>/mem
# + SETFD fallbacks, the supervisor dies on its first guest-memory
# read and the guest hangs in a notification forever.
if command -v cc >/dev/null 2>&1; then
    TRAP_SRC="$(mktemp /tmp/parch-trap-wrapper-XXXXXX.c)"
    cat > "$TRAP_SRC" <<'EOF'
#define _GNU_SOURCE
#include <stddef.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <asm/unistd.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#if defined(__x86_64__)
#define TRAP_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define TRAP_ARCH AUDIT_ARCH_AARCH64
#else
#error unsupported arch
#endif
static const int trapped[] = {
#ifdef __NR_process_vm_readv
    __NR_process_vm_readv,
#endif
#ifdef __NR_process_vm_writev
    __NR_process_vm_writev,
#endif
#ifdef __NR_pidfd_open
    __NR_pidfd_open,
#endif
#ifdef __NR_pidfd_getfd
    __NR_pidfd_getfd,
#endif
#ifdef __NR_openat2
    __NR_openat2,
#endif
#ifdef __NR_faccessat2
    __NR_faccessat2,
#endif
#ifdef __NR_close_range
    __NR_close_range,
#endif
#ifdef GUEST_TRAP_EARLY_GLIBC
#ifdef __NR_set_robust_list
    __NR_set_robust_list,
#endif
#ifdef __NR_rseq
    __NR_rseq,
#endif
#endif
};
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    struct sock_filter filter[64];
    int n = 0;
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
        offsetof(struct seccomp_data, arch));
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
        TRAP_ARCH, 1, 0);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K,
        SECCOMP_RET_KILL_PROCESS);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
        offsetof(struct seccomp_data, nr));
    for (unsigned i = 0; i < sizeof(trapped) / sizeof(trapped[0]); i++) {
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
            trapped[i], 0, 1);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K,
            SECCOMP_RET_TRAP);
    }
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K,
        SECCOMP_RET_ALLOW);
    struct sock_fprog prog = { .len = (unsigned short)n, .filter = filter };
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog) != 0) {
        perror("trap-wrapper seccomp");
        return 1;
    }
    execvp(argv[1], argv + 1);
    perror("trap-wrapper exec");
    return 127;
}
EOF
    HELPER2_SRC="$(mktemp /tmp/parch-seccomp-helper-XXXXXX.c)"
    cat > "$HELPER2_SRC" <<'EOF'
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
#include <asm/unistd.h>
static int expect_enosys(const char *name, long r) {
    if (r == -1 && errno == ENOSYS) { printf("%s: ENOSYS\n", name); return 0; }
    printf("%s: r=%ld errno=%d\n", name, r, errno);
    return 1;
}
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    if (strcmp(argv[1], "enosys") == 0) {
        int bad = 0;
#ifdef __NR_openat2
        bad |= expect_enosys("openat2",
            syscall(__NR_openat2, AT_FDCWD, "/etc/parch-marker", 0, 0));
#endif
#ifdef __NR_close_range
        bad |= expect_enosys("close_range",
            syscall(__NR_close_range, 100, 101, 0));
#endif
#ifdef __NR_faccessat2
        bad |= expect_enosys("faccessat2",
            syscall(__NR_faccessat2, AT_FDCWD, "/etc/parch-marker", F_OK, 0));
#endif
        if (!bad) printf("enosys-ok\n");
        return bad;
    }
    if (strcmp(argv[1], "inotify") == 0) {
        int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd < 0) { perror("inotify_init1"); return 1; }
        int wd1 = inotify_add_watch(fd, "/tmp", IN_CREATE);
        int wd2 = inotify_add_watch(fd, "/etc", IN_ATTRIB);
        printf("wd1=%d wd2=%d\n", wd1, wd2);
        if (wd1 < 0 || wd2 < 0) { perror("inotify_add_watch"); return 1; }
        int out = open("/tmp/inotify-test-file", O_CREAT | O_WRONLY, 0644);
        if (out < 0) { perror("open"); return 1; }
        close(out);
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        if (poll(&pfd, 1, 5000) <= 0) { printf("inotify: no event\n"); return 1; }
        char buf[4096];
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) { perror("read inotify"); return 1; }
        printf("inotify-ok\n");
        return 0;
    }
    if (strcmp(argv[1], "dgram-server") == 0 ||
        strcmp(argv[1], "dgram-client") == 0) {
        int server = strcmp(argv[1], "dgram-server") == 0;
        int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
        struct sockaddr_un addr = {0};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path,
                server ? "/run/user/1000/dgram-server.sock"
                       : "/run/user/1000/dgram-client.sock",
                sizeof(addr.sun_path) - 1);
        unlink(addr.sun_path);
        if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            perror("dgram bind"); return 1;
        }
        if (server) {
            char buf[64] = {0};
            ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
            printf("dgram server got: %s\n", n > 0 ? buf : "?");
            return n > 0 ? 0 : 1;
        }
        struct sockaddr_un peer = {0};
        peer.sun_family = AF_UNIX;
        strncpy(peer.sun_path, "/run/user/1000/dgram-server.sock",
                sizeof(peer.sun_path) - 1);
        if (connect(fd, (struct sockaddr *)&peer, sizeof(peer)) != 0) {
            perror("dgram connect"); return 1;
        }
        if (send(fd, "ping", 4, 0) != 4) { perror("dgram send"); return 1; }
        printf("dgram client sent ping\n");
        return 0;
    }
    return 2;
}
EOF
    if cc -O2 -o /tmp/parch-trap-wrapper "$TRAP_SRC" 2>/dev/null &&
       cc -O2 -o /tmp/parch-seccomp-helper "$HELPER2_SRC" 2>/dev/null; then
        copy_with_libs /tmp/parch-seccomp-helper /usr/bin/seccomp-helper
        run_trapped() {
            timeout 30 /tmp/parch-trap-wrapper "$SHIM" \
                --rootfs "$ROOTFS" -- "$@"
        }
        out="$(run_trapped /bin/cat /etc/parch-marker 2>&1)"
        check "Android-seccomp sim: cat via /proc/pid/mem" "parch-ok" "$out"

        # Simulate Android blocking set_robust_list/rseq in the *guest*
        # only (real Android's host parch-shim uses Bionic, which does
        # not call them during ld.so startup; glibc in the guest does,
        # before libparch_exec_preload.so constructors can run).
        if cc -O2 -DGUEST_TRAP_EARLY_GLIBC -o /tmp/parch-guest-trap-wrapper "$TRAP_SRC" 2>/dev/null; then
            copy_with_libs /tmp/parch-guest-trap-wrapper /usr/bin/guest-trap-wrapper
            out="$(run_trapped /usr/bin/guest-trap-wrapper /bin/cat /etc/parch-marker 2>&1)"
            status=$?
            check "Android-seccomp sim: early-glibc set_robust_list/rseq trapped" "parch-ok" "$out"
            check_status "Android-seccomp sim: early-glibc exit status" 0 "$status"
            check "Android-seccomp sim: ptrace SIGSYS logged" "outer seccomp SIGSYS" "$out"
            rm -f /tmp/parch-guest-trap-wrapper
        fi
        out="$(run_trapped /bin/sh -c 'cat /etc/parch-marker | cat; exec /bin/true' 2>&1)"
        status=$?
        check "Android-seccomp sim: pipeline + exec" "parch-ok" "$out"
        check_status "Android-seccomp sim: exec status" 0 "$status"
        out="$(run_trapped /usr/bin/seccomp-helper enosys 2>&1)"
        check "Android-seccomp sim: guest traps become ENOSYS" "enosys-ok" "$out"
        check "Android-seccomp sim: SIGSYS trap logged" "SIGSYS seccomp trap" "$out"
        out="$(run_trapped /usr/bin/seccomp-helper inotify 2>&1)"
        check "Android-seccomp sim: inotify via SETFD instance" "inotify-ok" "$out"

        TRAP_RUNTIME_DIR="$(mktemp -d /tmp/parch-integration-trap-run-XXXXXX)"
        run_trapped_runtime() {
            XDG_RUNTIME_DIR=/run/user/1001 timeout 30 \
                /tmp/parch-trap-wrapper "$SHIM" --rootfs "$ROOTFS" \
                --runtime-dir "$TRAP_RUNTIME_DIR" \
                --preload /usr/lib/parch/libparch_exec_preload.so -- "$@"
        }
        if [ -x "$ROOTFS/usr/bin/sock-helper" ]; then
            run_trapped_runtime /usr/bin/sock-helper bind \
                > /tmp/parch-trap-sock-server.log 2>&1 &
            server_pid=$!
            sleep 1
            out="$(run_trapped_runtime /usr/bin/sock-helper connect 2>&1)"
            check "Android-seccomp sim: stream connect via SETFD" \
                "client sent ping" "$out"
            wait "$server_pid" 2>/dev/null
            out="$(cat /tmp/parch-trap-sock-server.log)"
            check "Android-seccomp sim: stream server via SETFD" \
                "server got: ping" "$out"
            check "Android-seccomp sim: SETFD fallback logged" \
                "SECCOMP_ADDFD_FLAG_SETFD" "$out"
            rm -f /tmp/parch-trap-sock-server.log
        fi
        run_trapped_runtime /usr/bin/seccomp-helper dgram-server \
            > /tmp/parch-trap-dgram-server.log 2>&1 &
        server_pid=$!
        sleep 1
        out="$(run_trapped_runtime /usr/bin/seccomp-helper dgram-client 2>&1)"
        check "Android-seccomp sim: bound dgram client connect" \
            "dgram client sent ping" "$out"
        wait "$server_pid" 2>/dev/null
        out="$(cat /tmp/parch-trap-dgram-server.log)"
        check "Android-seccomp sim: dgram server received" \
            "dgram server got: ping" "$out"
        rm -f /tmp/parch-trap-dgram-server.log
        rm -rf "$TRAP_RUNTIME_DIR"
    else
        echo "FAIL: could not build Android-seccomp simulation helpers"
        FAIL=$((FAIL + 1))
    fi
    rm -f "$TRAP_SRC" "$HELPER2_SRC" \
        /tmp/parch-trap-wrapper /tmp/parch-seccomp-helper
fi

# --- app-launch regression: posix_spawn file-actions/setsid (GLib
# g_spawn style), fork+exec, dbus-style double-fork, env-clear exec.
# Phosh app launching uses all of these; each must work under the
# ptrace/seccomp supervisor and log its exec decision.
if command -v cc >/dev/null 2>&1; then
    SPAWN_SRC="$(mktemp /tmp/parch-spawntest-XXXXXX.c)"
    cat > "$SPAWN_SRC" <<'SPAWN_EOF'
#define _GNU_SOURCE
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
extern char **environ;
static void waitp(pid_t p) {
    int st; while (waitpid(p, &st, 0) < 0 && errno == EINTR) {}
}
int main(void) {
    posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/tmp/spawn-out.txt",
                                     O_WRONLY|O_CREAT|O_TRUNC, 0644);
    posix_spawnattr_t at; posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID);
    char *a1[] = {"/bin/sh", "-c", "echo SPAWN_OK", NULL};
    pid_t p; int r = posix_spawn(&p, "/bin/sh", &fa, &at, a1, environ);
    if (r != 0) { printf("posix_spawn failed %d\n", r); return 1; }
    waitp(p);
    int fd = open("/tmp/spawn-out.txt", O_RDONLY);
    char buf[128] = {0};
    if (fd >= 0) { ssize_t n = read(fd, buf, 127); (void)n; close(fd); }
    printf("spawn-out: %s", buf);
    p = fork();
    if (p == 0) { execl("/bin/sh", "/bin/sh", "-c",
                        "echo FORKEXEC_OK", NULL); _exit(127); }
    waitp(p);
    p = fork();
    if (p == 0) {
        if (fork() == 0) {
            setsid();
            execl("/bin/sh", "/bin/sh", "-c",
                  "echo DBLFORK_OK > /tmp/dbl.txt", NULL);
            _exit(127);
        }
        _exit(0);
    }
    waitp(p);
    for (int i = 0; i < 50 && access("/tmp/dbl.txt", F_OK) != 0; i++)
        usleep(100000);
    fd = open("/tmp/dbl.txt", O_RDONLY);
    memset(buf, 0, sizeof(buf));
    if (fd >= 0) { ssize_t n = read(fd, buf, 127); (void)n; close(fd); }
    printf("dbl-out: %s", buf);
    p = fork();
    if (p == 0) {
        char *e[] = {"PATH=/usr/bin:/bin", NULL};
        char *a[] = {"/bin/sh", "-c",
                     "echo ENVI_OK; /bin/cat /etc/parch-marker", NULL};
        execve("/bin/sh", a, e);
        _exit(127);
    }
    waitp(p);
    printf("ALL_DONE\n");
    return 0;
}
SPAWN_EOF
    if cc -O1 -o /tmp/parch-spawntest "$SPAWN_SRC" 2>/dev/null; then
        copy_with_libs /tmp/parch-spawntest /usr/bin/spawntest
        out="$(run_guest /usr/bin/spawntest 2>&1)"
        check "app launch: posix_spawn file-actions+setsid" \
            "spawn-out: SPAWN_OK" "$out"
        check "app launch: fork+exec" "FORKEXEC_OK" "$out"
        check "app launch: dbus-style double-fork" \
            "dbl-out: DBLFORK_OK" "$out"
        check "app launch: env-clear exec" "ENVI_OK" "$out"
        check "app launch: exec decisions logged" \
            "preload-transformed" "$out"
        check "app launch: completed" "ALL_DONE" "$out"
    else
        echo "FAIL: could not build spawntest helper"
        FAIL=$((FAIL + 1))
    fi
    rm -f "$SPAWN_SRC" /tmp/parch-spawntest
fi

# --- terminals --------------------------------------------------------
# isatty(), tcgetattr() and tcsetattr() in glibc 2.42+ use the termios2
# ioctls, which the shim handles for the slave side.  Uses the raw
# requests so the result does not depend on the libc version.
if command -v cc >/dev/null 2>&1; then
    TTY_DIR="$(mktemp -d /tmp/parch-ttytest-XXXXXX)"
    cat > "$TTY_DIR/ttytest.c" <<'TTY_EOF'
#include <asm/termbits.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>
int main(void) {
    int unlock = 0, n = -1, fds[2];
    char path[32];
    struct termios2 a, b;
    fds[0] = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (fds[0] < 0 || ioctl(fds[0], TIOCSPTLCK, &unlock) ||
        ioctl(fds[0], TIOCGPTN, &n)) { perror("ptmx"); return 1; }
    snprintf(path, sizeof(path), "/dev/pts/%d", n);
    fds[1] = open(path, O_RDWR | O_NOCTTY);
    if (fds[1] < 0) { perror(path); return 1; }
    if (ioctl(fds[1], TCGETS2, &a)) { perror("TCGETS2"); return 1; }
    printf("TTY_GET speed=%u\n", a.c_ospeed);
    a.c_lflag &= ~ECHO;
    a.c_cc[VMIN] = 7;
    if (ioctl(fds[1], TCSETSW2, &a)) { perror("TCSETSW2"); return 1; }
    /* Read back through the master: it is the same terminal. */
    if (ioctl(fds[0], TCGETS2, &b)) { perror("master"); return 1; }
    printf("TTY_SET echo=%d vmin=%d\n", !!(b.c_lflag & ECHO), b.c_cc[VMIN]);
    n = open("/dev/null", O_RDWR);
    printf("TTY_NULL %d\n", ioctl(n, TCGETS2, &b));
    return 0;
}
TTY_EOF
    if cc -O1 -o "$TTY_DIR/ttytest" "$TTY_DIR/ttytest.c"; then
        copy_with_libs "$TTY_DIR/ttytest" /usr/bin/ttytest
        out="$(run_guest /usr/bin/ttytest 2>&1)"
        check "terminal: TCGETS2 on a pts" "TTY_GET speed=38400" "$out"
        check "terminal: TCSETSW2 reaches the pts" \
            "TTY_SET echo=0 vmin=7" "$out"
        check "terminal: non-tty is still refused" "TTY_NULL -1" "$out"
    else
        echo "FAIL: could not build ttytest helper"
        FAIL=$((FAIL + 1))
    fi
    rm -rf "$TTY_DIR"
fi

echo "integration_shim: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
