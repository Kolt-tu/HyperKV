#!/usr/bin/env bash
# 配置文件 + 日志级别 测试
# 用法：在项目根目录执行  bash tests/test_config.sh
# 依赖：已编译好的 ./kvstore，以及 redis-cli（sudo apt install -y redis-tools）
# 测试使用 2100~2199 端口，不影响正在 2000 端口运行的 kvstore

KV="$(cd "$(dirname "$0")/.." && pwd)/kvstore"
WORK="$(mktemp -d)"
PASS=0
FAIL=0

pass() { echo -e "  \033[32mPASS\033[0m  $*"; PASS=$((PASS+1)); }
fail() { echo -e "  \033[31mFAIL\033[0m  $*"; FAIL=$((FAIL+1)); }
check() { if [ "$1" = "$2" ]; then pass "$3"; else fail "$3（实际: '$1'，期望: '$2'）"; fi; }

cleanup() { pkill -f "$WORK" 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT

[ -x "$KV" ] || { echo "找不到 $KV，请先 make"; exit 1; }
command -v redis-cli >/dev/null || { echo "需要 redis-cli：sudo apt install -y redis-tools"; exit 1; }
cd "$WORK"

# 生成配置文件：write_conf 文件名 [额外配置行...]
write_conf() {
    local f=$1; shift
    {
        echo "bind 127.0.0.1"
        echo "port 2100"
        echo "loglevel info"
        echo "logfile \"\""
        echo "persistence snapshot"
        echo "repl_port 2150"
        for line in "$@"; do echo "$line"; done
    } > "$f"
}

# 启动服务并等待端口可用：start 端口 参数...
start() {
    local port=$1; shift
    ( "$KV" "$@" > "$WORK/stdout_$port.log" 2>&1 & )   # 子 shell 启动，kill -9 时不会打印 "Killed"
    for i in $(seq 1 50); do
        redis-cli -p "$port" ping >/dev/null 2>&1 && return 0
        sleep 0.1
    done
    return 1
}

# 为了能按配置文件名精确停止进程，把 kvstore 复制到临时目录里运行
cp "$KV" "$WORK/kvstore_bin"
KV="$WORK/kvstore_bin"
stop_all() { pkill -INT -f "$WORK/kvstore_bin" 2>/dev/null; sleep 0.5; }

echo "[1] 基本配置：bind / port / CONFIG GET"
write_conf c1.conf
start 2100 c1.conf || fail "服务未能在 2100 端口启动"
check "$(redis-cli -p 2100 ping)" "PONG" "监听配置的端口 2100"
check "$(redis-cli -p 2100 config get port | tail -1)" "2100" "CONFIG GET port"
check "$(redis-cli -p 2100 config get bind | tail -1)" "127.0.0.1" "CONFIG GET bind"
check "$(redis-cli -p 2100 config get persistence | tail -1)" "snapshot" "CONFIG GET persistence"
check "$(redis-cli -p 2100 config get loglevel | tail -1)" "info" "CONFIG GET loglevel"
check "$(redis-cli -p 2100 config get no_such_item)" "" "CONFIG GET 不存在的配置项返回空"
stop_all

echo "[2] 持久化模式 journal + 自定义文件名，重启后数据恢复"
write_conf c2.conf "persistence journal" "journal_file my_journal.aof"
start 2100 c2.conf
redis-cli -p 2100 set jkey jvalue >/dev/null
redis-cli -p 2100 hset hkey hvalue >/dev/null
[ -s my_journal.aof ] && pass "写入自定义 journal 文件 my_journal.aof" || fail "my_journal.aof 不存在或为空"
stop_all
start 2100 c2.conf
check "$(redis-cli -p 2100 get jkey)" "jvalue" "重启后 journal 回放恢复 SET 数据"
check "$(redis-cli -p 2100 hget hkey)" "hvalue" "重启后 journal 回放恢复 HSET 数据"
stop_all

echo "[3] 持久化模式 snapshot + 自定义文件名"
write_conf c3.conf "persistence snapshot" "snapshot_file my_dump.rdb"
start 2100 c3.conf
redis-cli -p 2100 rset rkey rvalue >/dev/null
check "$(redis-cli -p 2100 save)" "OK" "SAVE 命令"
[ -s my_dump.rdb ] && pass "写入自定义快照文件 my_dump.rdb" || fail "my_dump.rdb 不存在或为空"
pkill -9 -f "$WORK/kvstore_bin"; sleep 0.3          # kill -9 模拟崩溃，不走退出保存
start 2100 c3.conf
check "$(redis-cli -p 2100 rget rkey)" "rvalue" "崩溃重启后快照数据还在"
stop_all

echo "[4] 日志级别与日志文件"
write_conf c4.conf "loglevel debug" "logfile debug.log"
start 2100 c4.conf
redis-cli -p 2100 ping >/dev/null
stop_all
grep -q "\[DEBUG\].*client connected" debug.log && pass "loglevel debug：记录连接建立" || fail "debug.log 中没有 DEBUG 连接日志"
grep -q "\[INFO \].*kvstore starting" debug.log && pass "logfile：日志写入 debug.log" || fail "debug.log 中没有启动日志"
[ ! -s stdout_2100.log ] || ! grep -q "kvstore starting" stdout_2100.log && pass "配置 logfile 后终端不再输出日志" || fail "终端仍有日志输出"

write_conf c5.conf "loglevel info" "logfile info.log"
start 2100 c5.conf
for i in $(seq 1 20); do redis-cli -p 2100 set k$i v$i >/dev/null; done
stop_all
grep -q "\[DEBUG\]" info.log && fail "loglevel info 时不应该有 DEBUG 日志" || pass "loglevel info：不输出 DEBUG 日志（20 次连接无日志）"
grep -q "\[INFO \]" info.log && pass "loglevel info：输出 INFO 日志" || fail "info.log 中没有 INFO 日志"

write_conf c6.conf "loglevel error" "logfile error.log"
start 2100 c6.conf
stop_all
[ ! -s error.log ] && pass "loglevel error：正常运行时没有任何日志" || fail "error.log 不为空：$(head -1 error.log)"

echo "[5] 错误的配置文件：报出行号并拒绝启动"
write_conf bad1.conf "port 99999"
"$KV" bad1.conf > bad1.out 2>&1; rc=$?
[ $rc -ne 0 ] && grep -q "第 7 行" bad1.out && pass "端口越界 -> 报第 7 行并退出" || fail "端口越界未正确报错：$(cat bad1.out)"
write_conf bad2.conf "no_such_option 1"
"$KV" bad2.conf > bad2.out 2>&1; rc=$?
[ $rc -ne 0 ] && grep -q "未知的配置项" bad2.out && pass "未知配置项 -> 报错并退出" || fail "未知配置项未正确报错：$(cat bad2.out)"
write_conf bad3.conf "loglevel verbose"
"$KV" bad3.conf > bad3.out 2>&1; rc=$?
[ $rc -ne 0 ] && pass "非法日志级别 -> 报错并退出" || fail "非法日志级别未报错"
write_conf bad4.conf "bind 999.1.1.1"
"$KV" bad4.conf > bad4.out 2>&1; rc=$?
[ $rc -ne 0 ] && pass "非法 IP -> 报错并退出" || fail "非法 IP 未报错"
"$KV" not_exist.conf > bad5.out 2>&1; rc=$?
[ $rc -ne 0 ] && pass "配置文件不存在 -> 报错并退出" || fail "配置文件不存在未报错"

echo "[6] 兼容旧的启动方式 ./kvstore <port> <mode>"
( "$KV" 2101 1 > legacy.log 2>&1 & )
for i in $(seq 1 50); do redis-cli -p 2101 ping >/dev/null 2>&1 && break; sleep 0.1; done
check "$(redis-cli -p 2101 config get persistence | tail -1)" "journal" "./kvstore 2101 1 -> journal 模式"
stop_all

echo
if [ $FAIL -eq 0 ]; then
    echo -e "\033[32m全部通过：$PASS 项\033[0m"
else
    echo -e "\033[31m失败 $FAIL 项，通过 $PASS 项\033[0m"
fi
exit $FAIL
