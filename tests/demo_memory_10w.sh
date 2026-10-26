#!/usr/bin/env bash
# 系统内存 / 内存池 / jemalloc 虚拟内存与物理内存（开始状态、峰值状态、结束状态）测量脚本
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
PORT=2600
RPORT=2650
COUNT=${1:-100000}

cleanup() {
    pkill -9 -f "$WORK/kvstore_bin" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$ROOT/kvstore" ] && [ -x "$ROOT/Testcase" ] || make -C "$ROOT"
cp "$ROOT/kvstore" "$WORK/kvstore_bin"

cat << CONF > "$WORK/mem.conf"
bind 127.0.0.1
port $PORT
repl_port $RPORT
network ntyco
allocator jemalloc
loglevel info
logfile $WORK/mem.log
persistence snapshot
snapshot_file $WORK/mem.rdb
CONF

"$WORK/kvstore_bin" "$WORK/mem.conf" &
"$ROOT/Testcase" 127.0.0.1 $PORT mem "$COUNT"
