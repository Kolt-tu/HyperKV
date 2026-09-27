#!/usr/bin/env bash
# 增量持久化（journal + io_uring）测试
# 用法：在项目根目录执行  bash tests/test_journal.sh
# 依赖：已编译好的 ./kvstore，以及 redis-cli / redis-benchmark（sudo apt install -y redis-tools）
# 测试使用 2200 / 2250 端口，不影响正在 2000 端口运行的 kvstore

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
PORT=2200
PASS=0
FAIL=0

pass() { echo -e "  \033[32mPASS\033[0m  $*"; PASS=$((PASS+1)); }
fail() { echo -e "  \033[31mFAIL\033[0m  $*"; FAIL=$((FAIL+1)); }
check() { if [ "$1" = "$2" ]; then pass "$3"; else fail "$3（实际: '$1'，期望: '$2'）"; fi; }

[ -x "$ROOT/kvstore" ] || { echo "找不到 $ROOT/kvstore，请先 make"; exit 1; }
command -v redis-cli >/dev/null || { echo "需要 redis-cli：sudo apt install -y redis-tools"; exit 1; }

cp "$ROOT/kvstore" "$WORK/kvstore_bin"
KV="$WORK/kvstore_bin"
cd "$WORK"
trap 'pkill -9 -f "$WORK/kvstore_bin" 2>/dev/null; rm -rf "$WORK"' EXIT

R() { redis-cli -p $PORT "$@"; }
info() { R info | tr -d '\r' | grep "^$1:" | cut -d: -f2; }

conf() {  # conf <fsync策略>
    printf 'bind 127.0.0.1\nport %d\nrepl_port 2250\nloglevel info\nlogfile server.log\npersistence journal\njournal_file journal.aof\njournal_fsync %s\n' $PORT "$1" > j.conf
}
start() {
    ( "$KV" j.conf > /dev/null 2>&1 & )
    for i in $(seq 1 100); do R ping >/dev/null 2>&1 && return 0; sleep 0.1; done
    echo "  服务启动失败"; cat server.log; return 1
}
stop_graceful() { pkill -INT -f "$WORK/kvstore_bin"; for i in $(seq 1 50); do pgrep -f "$WORK/kvstore_bin" >/dev/null || return 0; sleep 0.1; done; }
stop_crash()    { pkill -9 -f "$WORK/kvstore_bin"; sleep 0.3; }

# 用 redis-cli --pipe 批量写入 n 条 SET kN vN（一次性发出，测试批量落盘）
bulk_set() {  # bulk_set <前缀> <条数>
    for i in $(seq 1 $2); do printf 'SET %s%d v%d\r\n' "$1" $i $i; done | R --pipe > /dev/null 2>&1
}
# 检查 n 条数据是否都在
count_present() {  # count_present <前缀> <条数>
    local ok=0
    for i in $(seq 1 $2); do printf 'GET %s%d\r\n' "$1" $i; done | R > got.txt 2>&1
    for i in $(seq 1 $2); do echo "v$i"; done > expect.txt
    if cmp -s got.txt expect.txt; then echo $2; else grep -c . got.txt; fi
}

echo "[1] everysec：io_uring 已启用，批量写入后正常退出，重启全部恢复"
rm -f journal.aof; conf everysec; start
check "$(info journal_io_uring)" "1" "io_uring 初始化成功"
bulk_set a 5000
check "$(info journal_commands)" "5000" "5000 条写命令都进入 journal"
w=$(info journal_writes)
[ "$w" -lt 5000 ] && pass "批量写入：5000 条命令只用了 $w 次 writev" || fail "writev 次数 $w 没有少于命令数"
stop_graceful
[ -s journal.aof ] && pass "退出时 journal.aof 已写入 $(stat -c %s journal.aof) 字节" || fail "journal.aof 为空"
start
check "$(count_present a 5000)" "5000" "重启回放后 5000 条数据全部恢复"
stop_graceful

echo "[2] everysec：没有新请求时，1 秒内也会自动 fsync（定时器生效）"
rm -f journal.aof; conf everysec; start
R set idle_key idle_value > /dev/null
sleep 1.5
check "$(info journal_unsynced_bytes)" "0" "空闲 1.5 秒后没有未 fsync 的数据"
f=$(info journal_fsyncs)
[ "$f" -ge 1 ] && pass "发生了 $f 次 fsync" || fail "没有发生 fsync"
stop_graceful

echo "[3] everysec：进程被 kill -9 杀掉，已回复的数据不丢"
rm -f journal.aof; conf everysec; start
bulk_set b 2000
sleep 0.2
stop_crash
start
check "$(count_present b 2000)" "2000" "kill -9 后重启，2000 条数据全部恢复"
stop_graceful

echo "[4] always：先落盘再回复，回复后立刻 kill -9 也不丢"
rm -f journal.aof; conf always; start
for i in $(seq 1 50); do R set c$i v$i > /dev/null; done
stop_crash
start
check "$(count_present c 50)" "50" "每条命令回复后立即可恢复"
check "$(info journal_fsync)" "always" "CONFIG/INFO 显示 always"
bulk_set d 3000
w=$(info journal_writes); f=$(info journal_fsyncs)
[ "$f" -ge "$w" ] && pass "always：每次写入都 fsync（writes=$w fsyncs=$f）" || fail "always 模式 fsync 次数少于写入次数"
[ "$w" -lt 3000 ] && pass "always 组提交：3000 条 pipeline 命令合并成 $w 次写+fsync" || fail "没有发生组提交"
stop_graceful

echo "[5] no：不主动 fsync"
rm -f journal.aof; conf no; start
bulk_set e 1000
sleep 1.5
check "$(info journal_fsyncs)" "0" "运行期间 fsync 次数为 0"
stop_graceful
start
check "$(count_present e 1000)" "1000" "正常退出时仍会 fsync，重启数据完整"
stop_graceful

echo "[6] SET / MOD / DEL 混合操作回放后状态正确"
rm -f journal.aof; conf everysec; start
R set m1 a > /dev/null; R mod m1 b > /dev/null; R set m1 c > /dev/null
R hset m2 x > /dev/null; R hdel m2 > /dev/null
R sset m3 y > /dev/null; R rset m4 z > /dev/null; R rmod m4 zz > /dev/null
stop_crash
start
check "$(R get m1)" "c" "SET→MOD→SET 回放后为最后的值"
check "$(R hget m2)" "" "HSET→HDEL 回放后不存在"
check "$(R sget m3)" "y" "SSET 回放"
check "$(R rget m4)" "zz" "RSET→RMOD 回放"
stop_graceful

echo "[7] 10MB 大 value 写入 journal 后恢复"
rm -f journal.aof; conf everysec; start
head -c 7500000 /dev/urandom | base64 -w0 > big.txt
R -x set bigkey < big.txt > /dev/null
stop_crash
start
R get bigkey > big_out.txt; truncate -s -1 big_out.txt
cmp -s big.txt big_out.txt && pass "10MB value 恢复后逐字节一致" || fail "10MB value 恢复后不一致"
stop_graceful

echo "[8] io_uring 不可用时自动退化为同步写，功能不变"
rm -f journal.aof; conf everysec
( KVS_DISABLE_IO_URING=1 "$KV" j.conf > /dev/null 2>&1 & )
for i in $(seq 1 100); do R ping >/dev/null 2>&1 && break; sleep 0.1; done
check "$(info journal_io_uring)" "0" "退化模式：journal_io_uring=0"
grep -q "fallback to pwrite" server.log && pass "日志提示已退化为 pwrite+fdatasync" || fail "日志中没有退化提示"
bulk_set f 2000
sleep 1.5
check "$(info journal_unsynced_bytes)" "0" "退化模式下 everysec 定时 fsync 生效"
stop_crash
start
check "$(count_present f 2000)" "2000" "退化模式 kill -9 后数据全部恢复"
stop_graceful

if command -v redis-benchmark >/dev/null; then
    echo "[9] QPS 参考（redis-benchmark SET，本机）"
    for p in always everysec no; do
        rm -f journal.aof; conf $p; start
        q1=$(redis-benchmark -p $PORT -q -t set -n 20000 -c 1 2>&1 | tr '\r' '\n' | grep "per second" | awk '{print $2}')
        q50=$(redis-benchmark -p $PORT -q -t set -n 100000 -c 50 2>&1 | tr '\r' '\n' | grep "per second" | awk '{print $2}')
        printf "        %-9s 1 连接: %10s   50 连接: %10s\n" $p "$q1" "$q50"
        stop_graceful
    done
fi

echo
if [ $FAIL -eq 0 ]; then
    echo -e "\033[32m全部通过：$PASS 项\033[0m"
else
    echo -e "\033[31m失败 $FAIL 项，通过 $PASS 项\033[0m"
    echo "服务端日志："; tail -20 server.log
fi
exit $FAIL
