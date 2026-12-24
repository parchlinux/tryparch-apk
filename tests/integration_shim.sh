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

out="$(run_guest /bin/sh -c 'readlink /proc/self/exe' 2>&1)"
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

echo "integration_shim: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
