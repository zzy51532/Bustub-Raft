#!/usr/bin/env bash
# 故障注入实验：故意制造 8 类故障，观察系统行为
# 用法（需要 root：tc / gdb / lsof）：
#   bash fault_lab.sh [报告路径]
set -u

REPORT="${1:-/tmp/linux-lab/fault-report.md}"
WORK="/tmp/fault-lab"
mkdir -p "$(dirname "$REPORT")" "$WORK"
: > "$REPORT"

cleanup() {
  tc qdisc del dev lo root 2>/dev/null || true
  pkill -f 'http.server 18090' 2>/dev/null || true
  pkill -f 'term_demo.sh' 2>/dev/null || true
  rm -rf "$WORK"
}
trap cleanup EXIT

PASS=0
log() { printf '%s\n' "$*" >> "$REPORT"; }
h1() { printf '\n# %s\n' "$*" >> "$REPORT"; echo; echo "== $* =="; }
h2() { printf '\n## %s\n\n' "$*" >> "$REPORT"; }

check() {
  local name="$1" cmd="$2" out
  out=$(bash -c "$cmd" 2>&1 | head -18)
  log "### $name"
  log '```bash'
  log "\$ $cmd"
  log '```'
  log '```'
  log "$out"
  log '```'
  PASS=$((PASS + 1))
  printf '  %-44s | %s\n' "$name" "$(printf '%s' "$out" | head -1 | cut -c1-70)"
}

h1 "Linux 故障注入实验"
log "> 每条 = 故意制造的故障 + 真实命令输出 + 观察结论。脚本：\`scripts/linux/labs/fault_lab.sh\`。"
log ""
log "| 项 | 值 |"
log "|---|---|"
log "| 发行版 | $(. /etc/os-release; echo "$PRETTY_NAME") |"
log "| 内核 | $(uname -r) |"
log "| 用户 | $(id -un) |"
log "| 时间 | $(date '+%F %T %Z') |"

# ============================================================ 1 删文件不释放
h1 "一、文件删了，空间没回来"
log "场景：服务还在写日志，运维把日志文件 \`rm\` 了，\`df\` 却不降。"
log ""

h2 "1.1 造一个 512MB 文件并占住 fd"
cat > "$WORK/delfile.sh" <<'EOS'
#!/usr/bin/env bash
set -u
fallocate -l 512M /tmp/fault-lab/big.bin
before=$(df --output=used -B1 /tmp | tail -1)
tail -f /tmp/fault-lab/big.bin >/dev/null 2>&1 &
holder=$!
sleep 0.3
rm -f /tmp/fault-lab/big.bin
after=$(df --output=used -B1 /tmp | tail -1)
echo "df used before: $before"
echo "df used after rm (fd still open): $after"
echo "delta MB: $(( (after - before) / 1024 / 1024 ))"
lsof +L1 2>/dev/null | grep big.bin | head -2
kill "$holder" 2>/dev/null || true
wait "$holder" 2>/dev/null || true
sleep 1
released=$(df --output=used -B1 /tmp | tail -1)
echo "after holder exits, used drops by MB: $(( (after - released) / 1024 / 1024 ))"
EOS
check "删除后空间仍被占用（df 不降）" "bash $WORK/delfile.sh"

log ""
log "**结论**：\`rm\` 只是去掉目录项；inode 和数据块要等最后一个 fd 关闭才释放。"
log "用 \`lsof +L1\` 能看到 \`(deleted)\`；处理方式是重启/停止该进程，或 \`: > /proc/PID/fd/N\` 清空。"

# ============================================================ 2 SIGTERM vs SIGKILL
h1 "二、SIGTERM 能收尾，SIGKILL 不能"
log "场景：优雅停服 vs 强杀。"
log ""

cat > "$WORK/term_demo.sh" <<'EOF'
trap 'echo "[child] got SIGTERM, flushing..."; echo flushed > /tmp/fault-lab/flushed.txt; exit 0' TERM
echo "[child] started pid=$$"
while :; do sleep 0.1; done
EOF

h2 "2.1 kill -TERM：进程收到信号后清理并退出"
check "SIGTERM 触发 trap 并写出 flushed.txt" \
  "rm -f $WORK/flushed.txt; bash $WORK/term_demo.sh > $WORK/term.log 2>&1 & p=\$!; sleep 0.5; kill -TERM \$p; wait \$p; echo \"wait exit=\$?\"; cat $WORK/term.log; ls -l $WORK/flushed.txt 2>&1 | awk '{print \$5, \$9}'"

h2 "2.2 kill -9：直接消失，没有收尾机会"
check "SIGKILL 不触发 trap" \
  "bash $WORK/term_demo.sh > $WORK/kill.log 2>&1 & p=\$!; sleep 0.5; kill -9 \$p; wait \$p; echo \"wait exit=\$?\"; cat $WORK/kill.log; rm -f $WORK/flushed.txt; ls $WORK/flushed.txt 2>&1 | head -1"

log ""
log "**结论**：TERM（15）可捕获，能刷盘、能解锁；KILL（9）不可捕获，内核直接回收。线上顺序永远是先 15、等几秒、再 9。"

# ============================================================ 3 进程 STOP + gdb
h1 "三、把进程 STOP 住，看它卡在哪"
log "场景：怀疑进程死锁，先看状态和内核等待点，再用 gdb 看用户态栈。"
log ""

h2 "3.1 ps / wchan / gdb 三层观察"
check "STOP 后的状态、内核等待点、gdb 栈" \
  "python3 -c 'import time; time.sleep(120)' & p=\$!; sleep 0.4; kill -STOP \$p; ps -o pid,stat,wchan:24,comm -p \$p | tail -1; gdb -p \$p -batch -ex 'bt' 2>/dev/null | grep -E '^#[0-9]' | head -4; kill -CONT \$p; kill -9 \$p"

log ""
log "**结论**：\`STAT=T\` 是被暂停；\`wchan=do_signal_stop\` 说明停在信号处理；gdb 栈会显示 \`nanosleep\`。"
log "真实死锁的情形是 \`wchan=futex_wait\` + 栈里全是 \`pthread_mutex_lock\`。"

# ============================================================ 4 fd 耗尽
h1 "四、文件描述符耗尽（Too many open files）"
log "场景：连接泄漏，服务跑一段时间后所有请求失败。"
log ""

check "ulimit -n 64，循环打开直到失败" \
  "( ulimit -n 64; n=0; while [ \$n -lt 100 ]; do exec {fd}>/dev/null 2>/dev/null || { echo \"failed at open #\$n\"; break; }; n=\$((n+1)); done; echo \"opened=\$n\"; echo \"fd count=\$(ls /proc/\$\$/fd | wc -l)\"; ulimit -n )"

log ""
log "**结论**：\`ulimit -n\` 是每进程 fd 上限；报错是 \`EMFILE: Too many open files\`。"
log "排查：\`lsof -p PID | wc -l\` 看趋势，\`cat /proc/PID/limits\` 看上限。"

# ============================================================ 5 写失败（配额的近似）
h1 "五、写入失败：文件大小限制"
log "场景：磁盘满时 \`write\` 返回 \`ENOSPC\`。这里用 \`ulimit -f\` 近似复现'写不进去'。"
log ""

check "ulimit -f 1MB，写 4MB 会怎样" \
  "( ulimit -f 1024; dd if=/dev/zero of=$WORK/limit.bin bs=1M count=4 2>&1; echo \"dd exit=\$?\"; ls -l $WORK/limit.bin 2>/dev/null | awk '{print \$5}' )"

log ""
log "**结论**：超过限制时进程收到 \`SIGXFSZ\`，写操作失败。真正磁盘满时是 \`write\` 返回 -1、\`errno=ENOSPC\`。"
log "数据库要处理的就是这个分支：日志写失败必须让事务失败，不能假装成功。"

# ============================================================ 6 网络延迟注入
h1 "六、注入 100ms 网络延迟"
log "场景：跨机房 RTT 变大，看服务延迟怎么变。用 \`tc netem\` 在 loopback 上加延迟。"
log ""

h2 "6.1 基线：无延迟时 curl 的耗时"
check "基线耗时（3 次）" \
  "cd $WORK && (python3 -m http.server 18090 >/dev/null 2>&1 &) ; sleep 1; for i in 1 2 3; do curl -s -o /dev/null -w '%{time_total}\\n' http://127.0.0.1:18090/; done"

h2 "6.2 加 100ms 延迟后再测"
check "tc netem delay 100ms + 重测" \
  "tc qdisc add dev lo root netem delay 100ms 2>$WORK/tc.err || { echo 'netem 不可用：'; cat $WORK/tc.err; exit 0; }; echo 'qdisc:'; tc qdisc show dev lo | head -1; for i in 1 2 3; do curl -s -o /dev/null -w '%{time_total}\\n' http://127.0.0.1:18090/; done; tc qdisc del dev lo root; echo 'qdisc cleared'"

h2 "6.3 丢包 10% 会怎样"
check "tc netem loss 10% + 成败统计" \
  "tc qdisc add dev lo root netem loss 10% 2>$WORK/tc2.err || { echo 'netem 不可用'; exit 0; }; ok=0; bad=0; start=\$(date +%s%N); for i in \$(seq 1 20); do if curl -s -m 3 -o /dev/null http://127.0.0.1:18090/; then ok=\$((ok+1)); else bad=\$((bad+1)); fi; done; end=\$(date +%s%N); echo \"success=\$ok fail=\$bad total_ms=\$(( (end-start)/1000000 ))\"; tc qdisc del dev lo root"

log ""
log "**结论**：延迟直接加到每次 RTT 上；丢包会触发 TCP 重传，尾延迟先炸。"
log "如果内核没编译 \`sch_netem\`，这一节会显示'netem 不可用'——这也是真实结论，值得记。"

# ============================================================ 7 端口冲突
h1 "七、端口冲突（Address already in use）"
log "场景：服务重启时旧进程没退干净。"
log ""

check "同一端口起第二个服务" \
  "cd $WORK && (python3 -m http.server 18091 >/dev/null 2>&1 &) ; sleep 1; ss -lntp | grep 18091 | head -1; python3 -m http.server 18091 2>&1 | head -3; pkill -f 'http.server 18091' || true"

log ""
log "**结论**：\`bind\` 返回 \`EADDRINUSE\`。先 \`ss -lntp | grep 端口\` 找占用者；\`SO_REUSEADDR\` 只能救 TIME_WAIT，救不了两个活进程。"

# ============================================================ 8 IO 打满
h1 "八、磁盘 IO 打满后，延迟怎么变"
log "场景：两个大顺序写把盘打满，观察 \`%util\` 与 \`await\`。"
log ""

check "两个 dd 并发：吞吐 + iostat" \
  "start=\$(date +%s%N); dd if=/dev/zero of=$WORK/io1.bin bs=1M count=2048 oflag=direct status=none & dd if=/dev/zero of=$WORK/io2.bin bs=1M count=2048 oflag=direct status=none & wait; end=\$(date +%s%N); ms=\$(( (end-start)/1000000 )); echo \"2 x 2GB in \${ms}ms -> \$(( 4096 * 1000 / (ms + 1) )) MB/s\"; iostat -x -y 1 1 | grep sdd | tail -1 | awk '{print \"util=\" \$NF, \"await=\" \$11}'; ls -lh $WORK/io1.bin $WORK/io2.bin | awk '{print \$5, \$9}'; rm -f $WORK/io1.bin $WORK/io2.bin"

log ""
log "**结论**：\`%util\` 接近 100 表示盘被占满；\`await\` 是单次 IO 平均等待，打满时会显著上升。"
log "判断口诀：**util 高 = 打满；util 低但 await 高 = 单次 IO 慢（坏盘/网络存储）。**"
log ""
log "> 本次在 WSL 虚拟盘上测：\`iostat\` 的 util/await 恒为 0（虚拟设备不上报这些字段），所以用**吞吐**代替观测；同样的命令拿到物理机/云盘上，util 和 await 才有意义。"

# ============================================================ 收尾
h1 "九、总结：这 8 个实验对应的面试题"
log "| 实验 | 面试怎么问 | 一句话答案 |"
log "|---|---|---|"
log "| 删文件不释放 | 删了日志空间没降 | 进程还开着 fd，\`lsof +L1\` 能找 |"
log "| TERM vs KILL | 怎么优雅停服 | 先 15 等待，再 9 |"
log "| STOP + gdb | 进程卡住怎么查 | ps 看 D/T，gdb 看栈，wchan 看内核等待点 |"
log "| fd 耗尽 | Too many open files | \`ulimit -n\` 上限，\`lsof -p\` 看趋势 |"
log "| 写失败 | 磁盘满代码会怎样 | \`write\` 返回 -1、errno=ENOSPC，必须让事务失败 |"
log "| 网络延迟 | 跨机房延迟怎么影响 | 每个 RTT 加固定延迟，尾延迟先炸 |"
log "| 端口冲突 | 服务起不来 | \`ss -lntp\` 找占用者，REUSEADDR 只救 TIME_WAIT |"
log "| IO 打满 | 盘慢怎么判断 | util 高=打满，util 低 await 高=单 IO 慢 |"
log ""
log "> 复跑：\`wsl -d Ubuntu -u root -- bash scripts/linux/labs/fault_lab.sh /root/fault-report.md\`"

echo
echo "报告已生成：$REPORT（共 $PASS 个实验）"
