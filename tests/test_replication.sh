#!/usr/bin/env bash
# 主从复制测试（单机上启动 1 个主机 + 2 个从机）
# 用法：在项目根目录执行  bash tests/test_replication.sh
# 依赖：已编译好的 ./kvstore，redis-cli / redis-benchmark（sudo apt install -y redis-tools）
# 端口：主机 2300（复制端口 2350），从机 2301 / 2302，不影响正在 2000 端口运行的 kvstore

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
M=2300; MR=2350; S1=2301; S2=2302
PASS=0; FAIL=0

pass() { echo -e "  \033[32mPASS\033[0m  $*"; PASS=$((PASS+1)); }
fail() { echo -e "  \033[31mFAIL\033[0m  $*"; FAIL=$((FAIL+1)); }
check() { if [ "$1" = "$2" ]; then pass "$3"; else fail "$3（实际: '$1'，期望: '$2'）"; fi; }

[ -x "$ROOT/kvstore" ] || { echo "找不到 $ROOT/kvstore，请先 make"; exit 1; }
command -v redis-cli >/dev/null || { echo "需要 redis-cli：sudo apt install -y redis-tools"; exit 1; }

cp "$ROOT/kvstore" "$WORK/kvstore_bin"
KV="$WORK/kvstore_bin"
cd "$WORK"
trap 'pkill -9 -f "$WORK/kvstore_bin" 2>/dev/null; rm -rf "$WORK"' EXIT

R() { local p=$1; shift; redis-cli -p "$p" "$@"; }
info() { R "$1" info | tr -d '\r' | grep "^$2:" | cut -d: -f2-; }
digest() { R "$1" debug digest; }

master_conf() {  # master_conf <persistence>
    printf 'bind 127.0.0.1\nport %d\nrepl_port %d\nloglevel info\nlogfile master.log\npersistence %s\nsnapshot_file m.snap\njournal_file m.aof\n' $M $MR "$1" > master.conf
}
slave_conf() {   # slave_conf <port>
    printf 'bind 127.0.0.1\nport %d\nrole slave\nmaster_ip 127.0.0.1\nmaster_port %d\nloglevel info\nlogfile slave_%d.log\n' $1 $MR $1 > slave_$1.conf
}
start() {        # start <conf> <port>
    ( "$KV" "$1" > /dev/null 2>&1 & )
    for i in $(seq 1 100); do R $2 ping >/dev/null 2>&1 && return 0; sleep 0.1; done
    echo "  $1 启动失败"; return 1
}
stop()  { pkill -INT -f "$WORK/kvstore_bin $1"; for i in $(seq 1 50); do pgrep -f "$WORK/kvstore_bin $1" >/dev/null || return 0; sleep 0.1; done; }
kill9() { pkill -9 -f "$WORK/kvstore_bin $1"; sleep 0.3; }
# 等从机完成全量同步并追上主机（摘要相同）
wait_synced() {  # wait_synced <slave_port> [秒]
    local t=${2:-20}
    for i in $(seq 1 $((t*10))); do
        [ "$(info $1 master_sync_done)" = "1" ] && [ "$(digest $1)" = "$(digest $M)" ] && return 0
        sleep 0.1
    done
    return 1
}
load() {         # load <前缀> <条数>：四个引擎各写 n 条
    for i in $(seq 1 $2); do
        printf 'SET %sa%d v%d\r\nRSET %sr%d v%d\r\nHSET %sh%d v%d\r\nSSET %ss%d v%d\r\n' $1 $i $i $1 $i $i $1 $i $i $1 $i $i
    done | R $M --pipe > /dev/null 2>&1
}

master_conf snapshot; slave_conf $S1; slave_conf $S2

echo "[1] 全量同步：从机启动前主机已有数据"
start master.conf $M
load pre 500
start slave_$S1.conf $S1
wait_synced $S1 && pass "从机全量同步完成，数据摘要与主机一致" || fail "全量同步后数据不一致"
check "$(R $S1 dbsize)" "$(R $M dbsize)" "从机 DBSIZE 与主机相同（$(R $M dbsize) 条）"
check "$(R $S1 rget prer77)" "v77" "从机读取 RSET 数据"
check "$(R $S1 sget pres500)" "v500" "从机读取 SSET 数据"
check "$(info $S1 master_link_status)" "up" "从机 INFO：master_link_status=up"
check "$(info $M connected_slaves)" "1" "主机 INFO：connected_slaves=1"

echo "[2] 实时复制：主机的写命令同步到从机"
R $M set rt_key rt_value > /dev/null
R $M hset rt_h 1 > /dev/null; R $M hset rt_h 2 > /dev/null        # 覆盖
R $M rmod prer1 changed > /dev/null
R $M sdel pres2 > /dev/null
R $M del prea3 > /dev/null
sleep 0.2
check "$(R $S1 get rt_key)" "rt_value" "SET 同步"
check "$(R $S1 hget rt_h)" "2" "HSET 覆盖同步"
check "$(R $S1 rget prer1)" "changed" "RMOD 同步"
check "$(R $S1 sget pres2)" "" "SDEL 同步"
check "$(R $S1 get prea3)" "" "DEL 同步"
check "$(digest $S1)" "$(digest $M)" "实时复制后摘要一致"

echo "[3] 从机只读"
check "$(R $S1 set x y)" "READONLY You can't write against a read only replica." "从机拒绝 SET"
check "$(R $S1 hdel preh1)" "READONLY You can't write against a read only replica." "从机拒绝 HDEL"
check "$(R $S1 hget preh1)" "v1" "被拒绝的写命令没有改动数据"

echo "[4] 全量同步过程中主机持续写入，写入不丢失（老师要求的场景）"
V=$(head -c 200 /dev/zero | tr '\0' 'x')
for i in $(seq 1 100000); do printf 'HSET big%d %s%d\r\n' $i $V $i; done | R $M --pipe > /dev/null 2>&1
stop "slave_$S1.conf"
if command -v redis-benchmark >/dev/null; then
    redis-benchmark -p $M -q -n 100000 -r 100000 -c 10 RSET w:__rand_int__ __rand_int__ > /dev/null 2>&1 &
    BPID=$!
    sleep 0.3
    start slave_$S1.conf $S1                   # 写入进行中启动从机
    wait $BPID
else
    start slave_$S1.conf $S1
    for i in $(seq 1 3000); do printf 'RSET w%d %d\r\n' $i $i; done | R $M --pipe > /dev/null 2>&1
fi
wait_synced $S1 30 && pass "同步期间持续写入，最终主从摘要一致（$(R $M dbsize) 条）" || fail "同步期间写入后主从不一致"
w=$(R $M info | tr -d '\r' | grep '^slave0:' | sed 's/.*writes_during_sync=//')
[ -n "$w" ] && [ "$w" -gt 0 ] && pass "快照发送期间主机处理了 $w 条写命令，全部同步到从机" \
                              || fail "没有观察到同步期间的写入（writes_during_sync=$w）"

echo "[5] 多个从机"
start slave_$S2.conf $S2
wait_synced $S2 30 && pass "第二个从机同步完成" || fail "第二个从机不一致"
R $M sset multi ok > /dev/null; sleep 0.2
check "$(R $S1 sget multi)/$(R $S2 sget multi)" "ok/ok" "一条写命令同时复制到两个从机"
check "$(info $M connected_slaves)" "2" "主机 INFO：connected_slaves=2"
stop "slave_$S2.conf"

echo "[6] 从机断开期间主机继续写入，从机重启后重新全量同步"
kill9 "slave_$S1.conf"
R $M set after_slave_down 1 > /dev/null
R $M hdel big1 > /dev/null
start slave_$S1.conf $S1
wait_synced $S1 30 && pass "从机重启后数据与主机一致" || fail "从机重启后不一致"
check "$(R $S1 get after_slave_down)" "1" "从机下线期间的写入已同步"

echo "[7] 主机重启，从机自动重连并重新同步"
stop master.conf
sleep 0.5
check "$(info $S1 master_link_status)" "down" "主机下线后从机 master_link_status=down"
check "$(R $S1 get rt_key)" "rt_value" "主机下线期间从机仍可读"
start master.conf $M
R $M set after_master_restart yes > /dev/null
wait_synced $S1 30 && pass "主机重启后从机自动重连并同步（数据来自主机快照）" || fail "主机重启后从机未能同步"
check "$(R $S1 get after_master_restart)" "yes" "重连后的新写入已同步"

echo "[8] 10MB 大 value 复制"
head -c 7500000 /dev/urandom | base64 -w0 > big.txt
R $M -x rset bigvalue < big.txt > /dev/null
for i in $(seq 1 50); do [ "$(R $S1 rget bigvalue | wc -c)" -gt 10000000 ] && break; sleep 0.1; done
R $S1 rget bigvalue > big_out.txt; truncate -s -1 big_out.txt
cmp -s big.txt big_out.txt && pass "10MB value 从机读出与主机写入逐字节一致" || fail "10MB value 不一致"
stop "slave_$S1.conf"; stop master.conf

echo "[9] 主机使用 journal 持久化模式时复制同样生效"
rm -f m.aof m.snap; master_conf journal
start master.conf $M
load jn 200
start slave_$S1.conf $S1
wait_synced $S1 && pass "journal 模式主机全量同步" || fail "journal 模式全量同步不一致"
R $M hset jn_live 1 > /dev/null; sleep 0.2
check "$(R $S1 hget jn_live)" "1" "journal 模式实时复制"
stop "slave_$S1.conf"; stop master.conf

echo
if [ $FAIL -eq 0 ]; then
    echo -e "\033[32m全部通过：$PASS 项\033[0m"
else
    echo -e "\033[31m失败 $FAIL 项，通过 $PASS 项\033[0m"
    echo "主机日志："; tail -15 master.log; echo "从机日志："; tail -15 slave_$S1.log
fi
exit $FAIL
