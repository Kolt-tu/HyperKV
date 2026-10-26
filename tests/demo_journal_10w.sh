#!/usr/bin/env bash
# 增量持久化 10w 条数据演示脚本
# 流程：启动 kvstore -> Testcase 插入 10w 条数据 (io_uring 落盘执行命令 + @CRC32 帧校验) ->
#       kvstore 宕机 (kill -9) -> 重新启动 kvstore (mmap 加载增量持久化文件并校验 CRC32) ->
#       Testcase 获取 10w 条数据并验证数据一致。
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
PORT=2420
RPORT=2470
COUNT=${1:-100000}

cleanup() {
    pkill -9 -f "$WORK/kvstore_bin" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$ROOT/kvstore" ] && [ -x "$ROOT/Testcase" ] || make -C "$ROOT"
cp "$ROOT/kvstore" "$WORK/kvstore_bin"

cat << CONF > "$WORK/journal.conf"
bind 127.0.0.1
port $PORT
repl_port $RPORT
network ntyco
allocator jemalloc
loglevel info
logfile $WORK/server.log
persistence journal
journal_file $WORK/journal.aof
journal_fsync everysec
CONF

echo ">>> [Step 1] 启动 kvstore (NtyCo 网络层 + 增量持久化模式)..."
"$WORK/kvstore_bin" "$WORK/journal.conf" &
KVPID=$!

echo ">>> [Step 2] 运行 Testcase 插入 ${COUNT} 条数据 (io_uring 批量异步落盘执行命令 + @CRC32 校验帧)..."
"$ROOT/Testcase" 127.0.0.1 $PORT journal_write "$COUNT"

echo ">>> [Step 3] 模拟 kvstore 突然宕机 (kill -9 $KVPID)..."
kill -9 $KVPID 2>/dev/null || true
wait $KVPID 2>/dev/null || true
ls -lh "$WORK/journal.aof"

echo ">>> [Step 4] 重新启动 kvstore，通过 mmap 加载增量持久化文件并逐帧验证 CRC32..."
"$WORK/kvstore_bin" "$WORK/journal.conf" &
KVPID=$!

echo ">>> [Step 5] 运行 Testcase 获取 ${COUNT} 条数据并校验一致性..."
"$ROOT/Testcase" 127.0.0.1 $PORT journal_verify "$COUNT"

echo ">>> [服务端持久化与校验日志]："
cat "$WORK/server.log"
