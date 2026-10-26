#!/usr/bin/env bash
# 主从同步 10w 条数据演示脚本（支持双机跨网演示 & 单机双实例自动演示）
#
# 用法 1（单机自动启动 Master + Slave 双实例演示）：
#   bash tests/demo_replication_10w.sh
#
# 用法 2（两台机器跨网演示）：
#   1) 在主机 (Master, 如 192.168.127.128) 启动：./kvstore master.conf
#   2) 执行阶段1写入前 5w 条：./Testcase 192.168.127.128 2000 repl_write1 50000
#   3) 在从机 (Slave, 如 192.168.127.129) 启动：./kvstore slave.conf
#   4) 执行阶段2写入后 5w 条：./Testcase 192.168.127.128 2000 repl_write2 50000
#   5) 执行阶段3从 Slave 获取 10w 条校验：./Testcase 192.168.127.129 2001 repl_verify 100000
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
[ -x "$ROOT/kvstore" ] && [ -x "$ROOT/Testcase" ] || make -C "$ROOT"

if [ $# -ge 4 ]; then
    MASTER_IP="$1"
    MASTER_PORT="$2"
    SLAVE_IP="$3"
    SLAVE_PORT="$4"
    echo ">>> [双机主从同步验证] Master=${MASTER_IP}:${MASTER_PORT}, Slave=${SLAVE_IP}:${SLAVE_PORT}"
    echo ">>> 请确保 Master 已启动；正在向 Master 插入前 5w 条数据..."
    "$ROOT/Testcase" "$MASTER_IP" "$MASTER_PORT" repl_write1 50000
    echo ">>> 请确认 Slave (${SLAVE_IP}:${SLAVE_PORT}) 已启动并连接 Master..."
    sleep 1
    echo ">>> 继续向 Master 插入后 5w 条数据..."
    "$ROOT/Testcase" "$MASTER_IP" "$MASTER_PORT" repl_write2 50000
    echo ">>> 从 Slave 获取 10w 条数据并匹配一致性..."
    "$ROOT/Testcase" "$SLAVE_IP" "$SLAVE_PORT" repl_verify 100000
    exit 0
fi

WORK="$(mktemp -d)"
MPORT=2500
MRPORT=2550
SPORT=2501

cleanup() {
    pkill -9 -f "$WORK/kvstore_bin" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

cp "$ROOT/kvstore" "$WORK/kvstore_bin"

cat << CONF > "$WORK/master.conf"
bind 127.0.0.1
port $MPORT
repl_port $MRPORT
role master
network ntyco
allocator jemalloc
loglevel info
logfile $WORK/master.log
persistence snapshot
snapshot_file $WORK/master.rdb
CONF

cat << CONF > "$WORK/slave.conf"
bind 127.0.0.1
port $SPORT
role slave
master_ip 127.0.0.1
master_port $MRPORT
network ntyco
allocator jemalloc
loglevel info
logfile $WORK/slave.log
CONF

echo ">>> [Step 1] 先启动 kvstore-master (端口 $MPORT, 复制端口 $MRPORT)..."
"$WORK/kvstore_bin" "$WORK/master.conf" &

echo ">>> [Step 2] Testcase 往 Master 插入前 5w 条数据 (0 ~ 49999)..."
"$ROOT/Testcase" 127.0.0.1 $MPORT repl_write1 50000

echo ">>> [Step 3] 启动 kvstore-slave (端口 $SPORT)，自动连接 Master 拉取前 5w 条全量快照..."
"$WORK/kvstore_bin" "$WORK/slave.conf" &
sleep 0.3

echo ">>> [Step 4] Testcase 再往 Master 插入后 5w 条数据 (50000 ~ 99999)，实时增量同步至 Slave..."
"$ROOT/Testcase" 127.0.0.1 $MPORT repl_write2 50000

echo ">>> [Step 5] Testcase 往 Slave 获取全部 10w 条数据 (0 ~ 99999)，匹配与 Master 插入的 10w 条数据是否一致..."
"$ROOT/Testcase" 127.0.0.1 $SPORT repl_verify 100000

echo ">>> [Master 复制日志]："
cat "$WORK/master.log"
echo ">>> [Slave 复制日志]："
cat "$WORK/slave.log"
