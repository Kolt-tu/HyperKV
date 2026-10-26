#!/usr/bin/env bash
# 全量持久化 10w 条数据演示脚本
# 流程：启动 kvstore -> Testcase 插入 10w 条数据 -> 发送 SAVE 指令 (io_uring 落盘数据集 + CRC32) ->
#       kvstore 宕机 (kill -9) -> 重新启动 kvstore (mmap 加载全量持久化文件并校验 CRC32) ->
#       Testcase 获取 10w 条数据并验证数据一致。
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
PORT=2410
RPORT=2460
COUNT=${1:-100000}

cleanup() {
    pkill -9 -f "$WORK/kvstore_bin" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$ROOT/kvstore" ] && [ -x "$ROOT/Testcase" ] || make -C "$ROOT"
cp "$ROOT/kvstore" "$WORK/kvstore_bin"

cat << CONF > "$WORK/snap.conf"
bind 127.0.0.1
port $PORT
repl_port $RPORT
network ntyco
allocator jemalloc
loglevel info
logfile $WORK/server.log
persistence snapshot
snapshot_file $WORK/snapshot.rdb
CONF

echo ">>> [Step 1] 启动 kvstore (NtyCo 网络层 + 全量持久化模式)..."
"$WORK/kvstore_bin" "$WORK/snap.conf" &
KVPID=$!

echo ">>> [Step 2] 运行 Testcase 插入 ${COUNT} 条数据并发送 SAVE 指令 (io_uring 落盘二进制数据集 + CRC32 校验值)..."
"$ROOT/Testcase" 127.0.0.1 $PORT snap_write "$COUNT"

echo ">>> [Step 3] 模拟 kvstore 宕机 (kill -9 $KVPID)..."
kill -9 $KVPID 2>/dev/null || true
wait $KVPID 2>/dev/null || true
ls -lh "$WORK/snapshot.rdb"

echo ">>> [Step 4] 重新启动 kvstore，通过 mmap 加载全量持久化文件并验证 CRC32 校验值..."
"$WORK/kvstore_bin" "$WORK/snap.conf" &
KVPID=$!

echo ">>> [Step 5] 运行 Testcase 获取 ${COUNT} 条数据并校验一致性..."
"$ROOT/Testcase" 127.0.0.1 $PORT snap_verify "$COUNT"

echo ">>> [服务端持久化与校验日志]："
cat "$WORK/server.log"
