#!/usr/bin/env bash
# Linux 实操实验：把 07/10/11 三份材料里的命令与场景在真实 WSL 上跑一遍
# 用法（root 或带 sudo）：
#   bash linux_lab.sh [报告输出路径]
# 产物：默认 /tmp/linux-lab/report.md
set -u

REPORT="${1:-/tmp/linux-lab/report.md}"
WORK="/tmp/linux-lab/work"
mkdir -p "$(dirname "$REPORT")" "$WORK"
: > "$REPORT"

PASS=0
FAIL=0

log() { printf '%s\n' "$*" >> "$REPORT"; }
h1() { printf '\n# %s\n' "$*" >> "$REPORT"; echo; echo "== $* =="; }
h2() { printf '\n## %s\n\n' "$*" >> "$REPORT"; }

# run_check "标题" "shell 命令"
run_check() {
  local name="$1" cmd="$2" out
  out=$(bash -c "$cmd" 2>&1 | head -14)
  log "### $name"
  log '```bash'
  log "\$ $cmd"
  log '```'
  log '```'
  log "$out"
  log '```'
  if [ -n "$out" ]; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
  printf '  %-46s %s\n' "$name" "$(printf '%s' "$out" | head -1 | cut -c1-60)"
}

h1 "Linux 实操记录"
log "> 由 \`scripts/linux/labs/linux_lab.sh\` 自动生成。每条 = 命令 + 真实输出。"
log ""
log "| 项 | 值 |"
log "|---|---|"
log "| 发行版 | $(. /etc/os-release; echo "$PRETTY_NAME") |"
log "| 内核 | $(uname -r) |"
log "| 架构 | $(uname -m) |"
log "| CPU | $(nproc) 核 |"
log "| 内存 | $(free -h | awk '/Mem:/{print $2}') |"
log "| 用户 | $(id -un) |"
log "| 时间 | $(date '+%F %T %Z') |"

# ---------------------------------------------------------------- 1 文件与目录
h1 "一、文件与目录（对应《基本操作》第 1–3 节）"
h2 "1.1 建目录、拷贝、改名、删除"
run_check "mkdir -p 递归建目录" "mkdir -p $WORK/a/b/c && find $WORK/a -type d | sort"
run_check "cp -a 保留属性" "echo hi > $WORK/a/f.txt && cp -a $WORK/a/f.txt $WORK/a/g.txt && ls -l $WORK/a/f.txt $WORK/a/g.txt | awk '{print \$1, \$9}'"
run_check "mv 重命名" "mv $WORK/a/g.txt $WORK/a/h.txt && ls $WORK/a"
run_check "stat 看 inode 与三种时间" "stat -c 'inode=%i links=%h size=%s' $WORK/a/f.txt"

h2 "1.2 硬链接 vs 软链接（面试必考）"
run_check "硬链接与软链接的 inode 对比" \
  "echo data > $WORK/hard_src; ln $WORK/hard_src $WORK/hard_link; ln -s $WORK/hard_src $WORK/soft_link; stat -c '%n inode=%i links=%h type=%F' $WORK/hard_src $WORK/hard_link $WORK/soft_link"
run_check "删除源文件后：硬链接仍可读，软链接失效" \
  "rm $WORK/hard_src; echo -n 'hard: '; cat $WORK/hard_link; echo -n 'soft: '; cat $WORK/soft_link 2>&1 | head -1; ls -l $WORK/soft_link | awk '{print \$9, \$10, \$11}'"

h2 "1.3 find 常用姿势"
run_check "按名字找文件" "touch $WORK/x.cpp $WORK/y.hpp; find $WORK -maxdepth 1 -name '*.cpp'"
run_check "按时间找（1 天内修改）" "find $WORK -maxdepth 1 -name '*.cpp' -mtime -1"
run_check "按大小找（>0M）" "find $WORK -maxdepth 1 -type f -size +0M -printf '%s %p\n' | head -3"

# ---------------------------------------------------------------- 2 权限
h1 "二、权限（对应《基本操作》第 4 节 / 《44 问》卡 13–17）"
h2 "2.1 常用权限位"
run_check "chmod 755 / 644" "echo x > $WORK/bin.sh; chmod 755 $WORK/bin.sh; chmod 644 $WORK/a/f.txt; stat -c '%a %n' $WORK/bin.sh $WORK/a/f.txt"
run_check "umask 决定新建文件默认权限" "umask 022; touch $WORK/umask_test; stat -c '%a %n' $WORK/umask_test; umask"
run_check "setuid / sticky 位长什么样" "chmod 4755 $WORK/bin.sh; mkdir -p $WORK/tmpdir; chmod 1777 $WORK/tmpdir; ls -ld $WORK/bin.sh $WORK/tmpdir | awk '{print \$1, \$9}'"

h2 "2.2 目录的执行权限 x"
run_check "目录没有 x 就进不去（即使有 r）" \
  "mkdir -p $WORK/nox; echo f > $WORK/nox/f; chmod 644 $WORK/nox; ls -ld $WORK/nox | awk '{print \$1}'; cd $WORK/nox 2>&1 | head -1; chmod 755 $WORK/nox; cd $WORK/nox && echo 'chmod 755 后可进入'"

# ---------------------------------------------------------------- 3 文本处理
h1 "三、文本处理：grep / sed / awk / sort / uniq（对应第 9 节）"
h2 "3.1 造一份访问日志"
run_check "生成 access.log（1000 行）" \
  "for i in \$(seq 1 1000); do echo \"\$((RANDOM%20)).1.1.1 - - [11/Nov/2026] GET /\$((RANDOM%5)) 200\"; done > $WORK/access.log; wc -l < $WORK/access.log"

h2 "3.2 十个一行命令"
run_check "1. 访问日志 top10 IP" "awk '{print \$1}' $WORK/access.log | sort | uniq -c | sort -rn | head"
run_check "2. 统计 ERROR 行数" "echo 'ERROR x' >> $WORK/access.log; grep -c ERROR $WORK/access.log"
run_check "3. 看某关键字前后 2 行" "grep -A2 -B2 ERROR $WORK/access.log | head -6"
run_check "4. sed 替换 + 原地修改" "sed 's/GET/POST/' $WORK/access.log | head -1; sed -i 's/200/OK/g' $WORK/access.log; head -1 $WORK/access.log"
run_check "5. awk 指定分隔符取列" "awk -F: '{print \$1, \$3}' /etc/passwd | head -3"
run_check "6. 按第 2 列数值倒序" "printf 'a 2\nb 10\nc 5\n' | sort -k2 -n -r"
run_check "7. cut 取列" "cut -d: -f1 /etc/passwd | head -3"
run_check "8. tr 删掉 CR" "printf 'a\r\nb\r\n' | tr -d '\r' | od -c | head -2"
run_check "9. xargs 批量" "printf '1\n2\n3\n' | xargs -n1 echo num"
run_check "10. wc 统计" "wc -l $WORK/access.log; wc -w $WORK/access.log"

# ---------------------------------------------------------------- 4 磁盘
h1 "四、磁盘与 inode（对应《44 问》卡 8、卡 9、卡 39）"
run_check "df -h 空间用量" "df -h / | tail -1"
run_check "df -i inode 用量" "df -i / | tail -1"
run_check "du -sh 目录大小" "du -sh $WORK"
run_check "已删除但被进程占用（df/du 对不上的元凶）" \
  "exec 3> $WORK/deleted.bin; rm $WORK/deleted.bin; ls -l /proc/\$\$/fd/3 | awk '{print \$NF}'; lsof +L1 2>/dev/null | grep -c deleted || true; exec 3>&-"

# ---------------------------------------------------------------- 5 进程
h1 "五、进程与信号（对应第 5 节 / 《44 问》卡 18–25）"
run_check "ps 看进程与状态" "ps -eo pid,ppid,stat,comm --sort=-%cpu | head -5"
run_check "僵尸进程长什么样" \
  "python3 -c 'import os,time; pid=os.fork(); os._exit(0) if pid==0 else time.sleep(2)' & sleep 1; ps -eo pid,ppid,stat,comm | awk '\$3 ~ /Z/' | head -3; wait"
run_check "kill -STOP / -CONT" \
  "sleep 30 & p=\$!; kill -STOP \$p; ps -o pid,stat,comm -p \$p | tail -1; kill -CONT \$p; ps -o pid,stat,comm -p \$p | tail -1; kill -9 \$p"
run_check "ulimit 资源限制" "ulimit -n; ulimit -u"
run_check "进程打开了多少 fd" "ls /proc/\$\$/fd | wc -l; ulimit -n"

# ---------------------------------------------------------------- 6 性能
h1 "六、性能观测（对应第 6 节）"
run_check "uptime / load average" "uptime"
run_check "free -h（重点看 available）" "free -h | head -2"
run_check "vmstat（r b si so us sy wa）" "vmstat 1 2 | tail -2"
run_check "mpstat 每核使用率" "mpstat -P ALL 1 1 | tail -5"
run_check "pidstat 每进程 CPU" "pidstat -u -p ALL 1 1 | tail -4"
run_check "iostat 磁盘 %util / await" "iostat -x 1 1 | tail -3"

h2 "6.1 人为打满 CPU，观察 us 高"
run_check "yes 打满 4 核 + top 分类" \
  "for i in 1 2 3 4; do yes > /dev/null & done; sleep 2; top -bn1 | head -12 | tail -5; pkill -f '^yes' || true"

# ---------------------------------------------------------------- 7 网络
h1 "七、网络（对应第 8 节 / 《44 问》卡 33–38）"
run_check "ip a / ip r" "ip -brief a | head -3; ip route | head -3"
run_check "ss -lntp 看监听端口" "ss -lntp | head -5"

h2 "7.1 起一个本地 HTTP 服务并连它"
run_check "python http.server + curl + ss" \
  "cd $WORK && (python3 -m http.server 18080 >/dev/null 2>&1 &) ; sleep 1; curl -s -o /dev/null -w 'HTTP %{http_code}\\n' http://127.0.0.1:18080/; ss -tnp | grep 18080 | head -2; nc -zv 127.0.0.1 18080 2>&1 | tail -1"

h2 "7.2 TIME_WAIT"
run_check "制造短连接后统计 TIME_WAIT" \
  "for i in \$(seq 1 20); do exec 3<>/dev/tcp/127.0.0.1/18080; exec 3<&-; done; sleep 1; ss -tan state time-wait | wc -l"

h2 "7.3 抓包"
run_check "tcpdump 抓 3 个包" \
  "timeout 6 tcpdump -i lo -nn -c 3 port 18080 2>/dev/null & sleep 1; curl -s http://127.0.0.1:18080/ > /dev/null; sleep 1; wait"

run_check "DNS 解析" "timeout 5 dig +short example.com | head -3 || echo 'dig timeout'"
run_check "关闭本地服务" "pkill -f 'http.server 18080' || true; sleep 0.5; ss -lntp | grep 18080 || echo 'port released'"

# ---------------------------------------------------------------- 8 排障场景
h1 "八、排障 5 场景复现（对应《07_Linux排障5场景》）"

h2 "8.1 场景一：CPU 打满，先分类"
run_check "us 高：top + pidstat -t 定位线程" \
  "yes > /dev/null & sleep 1; top -bn1 | sed -n '1,3p'; pidstat -t -p \$(pgrep -f '^yes' | head -1) 1 1 | tail -2; pkill -f '^yes'"

h2 "8.2 场景二：内存"
run_check "MemAvailable / Dirty / swap" "egrep 'MemAvailable|Dirty|Writeback|SwapFree' /proc/meminfo"
run_check "dmesg 里有没有 OOM" "dmesg -T 2>/dev/null | grep -ci 'out of memory' || echo 0"

h2 "8.3 场景三：磁盘 IO"
run_check "dd 顺序写 + iostat 观察" \
  "dd if=/dev/zero of=$WORK/io.bin bs=1M count=256 oflag=direct status=none & sleep 0.3; iostat -x -y 1 1 | tail -3; wait; ls -lh $WORK/io.bin | awk '{print \$5, \$9}'; rm -f $WORK/io.bin"

h2 "8.4 场景四：进程卡住"
run_check "D/T 状态与 wchan" \
  "sleep 30 & p=\$!; kill -STOP \$p; ps -o pid,stat,wchan:20,comm -p \$p | tail -1; kill -9 \$p"

h2 "8.5 场景五：端口被占用"
run_check "同一端口再 bind 会失败" \
  "cd $WORK && (python3 -m http.server 18081 >/dev/null 2>&1 &) ; sleep 1; ss -lntp | grep 18081 | head -1; python3 -m http.server 18081 2>&1 | head -2; pkill -f 'http.server 18081' || true"

# ---------------------------------------------------------------- 9 收尾
h1 "九、结果汇总"
log "| 指标 | 值 |"
log "|---|---|"
log "| 有输出的检查项 | $PASS |"
log "| 无输出的检查项 | $FAIL |"
log "| 报告路径 | $REPORT |"
log ""
log "> 复跑：\`wsl -d Ubuntu -u root -- bash scripts/linux/labs/linux_lab.sh\`"

# 清理后台进程
pkill -f 'http.server 1808' 2>/dev/null || true
pkill -f '^yes$' 2>/dev/null || true
rm -rf "$WORK"

echo
echo "报告已生成：$REPORT"
echo "检查项：有输出 $PASS / 无输出 $FAIL"
