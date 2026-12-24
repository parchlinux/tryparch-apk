#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Package the tryparch source tree as a reproducible .tar.xz.
# Usage: scripts/package-source.sh [VERSION] [OUT_DIR]
set -eu
VERSION=${1:-0.3.0}
OUT_DIR=${2:-.}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
NAME="tryparch-$VERSION"
mkdir -p "$OUT_DIR"
OUT=$(cd "$OUT_DIR" && pwd)/$NAME.tar.xz
cd "$ROOT"
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime='@0' \
    --exclude='./build' --exclude='./build-aarch64' --exclude='./.git' \
    --exclude='./.gradle' --exclude='./.kotlin' --exclude='./local.properties' \
    --exclude='./app/build' --exclude='./app/.cxx' \
    --exclude='*.tar.xz' --exclude='./phosh-test-out' --exclude='./phosh-test-out-*' \
    --transform "s,^\\.$,$NAME," --transform "s,^\\./,$NAME/," \
    -cJf "$OUT" .
echo "$OUT"
sha256sum "$OUT"
