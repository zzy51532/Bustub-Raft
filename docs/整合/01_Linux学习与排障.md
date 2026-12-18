# Linux 学习与排障（整合版）

> **这份文档是什么**：把分散在 8 份面试资料 + 2 份项目文档里的 Linux 内容，重组成一条可以**顺序学**的路径：
> 基础 → 系统层 → 存储/网络 → 项目实战 → 排障 → 面试题 → 7 天计划。
>
> **它不是什么**：不是命令大全的堆叠，也不是把源文件拼起来。每一节都回答三个问题：
> *这条命令在说什么机制？这个机制在这套复制代码的哪里出现？面试被追问时下一句说什么？*
>
> **读者**：要过实习/校招 Linux 面，同时要把本仓库（BusTub + 复制 WAL + SQL 复制 MVP）在 Linux/WSL 上跑通、讲清的人。
>
> **环境基线**（源材料与实验报告均为 2026-11 实测，见 `面试资料/08_实习面试专项/13_Linux实操报告.md`）：

| 项 | 值 |
|---|---|
| 发行版 / 内核 | Ubuntu 26.04.1 LTS / `6.18.40.1-microsoft-standard-WSL2` |
| CPU / 内存 | 16 核 / 15 GiB |
| 根文件系统 | ext4；**`/tmp` 是 tmpfs**（内存盘） |
| 初始化 / cgroup | systemd 是 PID 1；cgroup v2 |
| coreutils | **uutils 0.10.0**（`cat` 走 `splice`，不产生 `write`） |
| 块设备调度器 | `[none]`（WSL 虚拟盘） |
| ptrace / core | `kernel.yama.ptrace_scope=1` / `kernel.core_pattern=core` |
| 工具链 | GCC 15.2.0、CMake 4.2.3、Ninja 1.13.2 |
| 构建目录 | Linux `build-linux/`；Windows MinGW `build/` |
| 受限项 | `perf`/`ftrace`/eBPF 不可用；`iostat` 的 `%util`/`await` 在虚拟盘恒为 0 |

---

## 0. 使用说明（先读这 5 分钟）

### 0.1 执行位置约定

同一台机器上有三个执行面，混用是新手最常见的浪费。本文每个代码块首行都写明位置：

| 标记 | 含义 | 典型特征 |
|---|---|---|
| `# [PS]` | Windows PowerShell（宿主） | 路径 `C:\...`、`.\build\...`、`wsl -d Ubuntu --` |
| `# [WSL]` | WSL2 Ubuntu 里的 bash | 路径 `/home/...`、`$(nproc)`、`ss`/`strace`/`gdb` |
| `# [容器]` | Linux 容器内 | 与 WSL 相同语法，差异在 cgroup 限额和 `--metrics-bind` |

> 经验规则：**编辑在 Windows，构建与观测在 WSL**。在 `/mnt/c` 下编译又慢又乱，项目文档也明确建议项目放 `~`。

### 0.2 一次性准备（约 40 分钟，只做一次）

```powershell
# [PS] 1) 确认是 WSL2，并列出已安装发行版
wsl --status
wsl -l -v
```

```bash
# [WSL] 2) 装齐工具链与观测工具（本项目 + 全部实验需要的）
sudo apt update
sudo apt install -y build-essential cmake ninja-build git gdb libc6-dbg \
  strace ltrace sysstat lsof tcpdump inotify-tools tmux vim ripgrep \
  fio linux-tools-common iperf3 dnsutils mtr-tiny netcat-openbsd smem numactl
```

```bash
# [WSL] 3) 自检四条：任何一条不通过，先修环境再往下学
cd ~/bustub                              # 没同步过就先跑 4.1 的 sync_to_wsl.ps1
strace -c true
gdb -q --batch -ex 'b main' -ex run /bin/true
iostat -x 1 2 | tail -3
lsof -p $$ | head -3
bash scripts/linux/tools_inventory.sh    # 仓库自带：盘点 gdb/strace/perf/valgrind/fio 是否真的可用
```

```bash
# [WSL] 4) 可选：编译"每日 30 分钟"配套小程序到 ~/drills（mycat/heap_grow/mmap_demo/crash_demo…）
bash /mnt/c/Users/Administrator/Desktop/bustub-master/面试资料/06_分布式系统与论文/近年论文_分布式存储方向/09_drills/setup.sh
```

> `scripts/linux/tools_inventory.sh` 会实测 `perf stat` 与三种 sanitizer 是否真的能跑，比 `command -v perf` 可靠——本机 `perf` 存在但**跑不起来**。`~/drills` 也是本文 IO / 内存 / core 实验统一的数据目录。

### 0.3 三条安全红线

1. **不要在 WSL 根盘造超大文件**：WSL 的 `ext4.vhdx` 只会长不会自动缩，写满后 Windows 侧也要清理。
2. **`/tmp` 是 tmpfs**：往里写 2 GB 等于吃 2 GB 内存，而且测不到"脏页回写"。所有 IO 实验写 `~/drills`。
3. **`rm -rf` 前先 `pwd` + `ls`**；不要在变量为空时执行 `rm -rf $VAR/`；`chmod -R` 永远别对家目录做。

### 0.4 来源映射：每份材料去哪了

| 源文件（只读） | 主要内容 | 落点 |
|---|---|---|
| `面试资料/08_实习面试专项/07_Linux排障5场景.md` | 五大场景命令链、60 秒叙事 | 第 5 章 |
| `面试资料/08_实习面试专项/10_Linux基本操作速查.md` | 命令与参数、三层分级 | 第 1 章 |
| `面试资料/08_实习面试专项/11_Linux面试题44问.md` | 机制类问答 | 第 2、6 章 |
| `面试资料/08_实习面试专项/12_项目追问_Linux系统层.md` | 项目 → 系统调用 → 内核行为 | 第 3、6 章 |
| `面试资料/08_实习面试专项/13_Linux实操报告.md` | 真实命令输出（53 项） | 第 1、2、5 章例证 |
| `面试资料/08_实习面试专项/14_Linux故障注入实验.md` | 8 类人为故障 + 输出 | 第 5 章、4.8 |
| `面试资料/06_分布式系统与论文/近年论文_分布式存储方向/08_Linux每日30分钟.md` | 9 模块 30 天课表、练习设计 | 第 7 章 |
| `面试资料/06_分布式系统与论文/近年论文_分布式存储方向/11_命令总表_30天.md` | 30 天逐日命令 + 本机坑 | 第 1、4、5 章 |
| [跨平台运行验证-Windows与Linux.md](../跨平台运行验证-Windows与Linux.md) | 两端构建/运行证据 | 4.1、4.11 |
| [SQL复制MVP实现说明.md](../SQL复制MVP实现说明.md) | SQL 复制链路、fence、指标 | 4.9、3.2 |

### 0.5 材料 vs 当前代码：6 处偏差（先看，别背错）

源材料是**某个时间点的快照**，代码一直在演进。下面 6 处已按当前代码核对，面试时请说"现在的实现是……"：

| # | 材料里的说法 | 当前代码 | 依据 |
|---|---|---|---|
| 1 | 组提交"1ms 窗口" | **0.5 ms**（`kGroupCommitWindowUs = 500`） | `src/replication/wal_writer.cpp` |
| 2 | "我没显式关 Nagle" | 连接建立后**显式设 `TCP_NODELAY`** | `SetNoDelay()`，`src/replication/tcp_transport.cpp` |
| 3 | "没有最大帧长检查" | 已有上限：帧体 8 MiB、单请求 4096 条、单 payload 1 MiB、快照块 64 KiB | `kMaxBodyBytes` 等常量，同上文件 |
| 4 | "用 `shutdown`+`close` 唤醒 `accept`" | 现在改为 **20 ms 超时轮询 `accept`**（`kAcceptPollMs = 20`），`stop_` 置位后 join，再关 fd；`shutdown` 仍用于关闭连接 | `ServeLoop()` 与 `Stop()` |
| 5 | "`_commit` 就是 `fsync`" | 对：`file::SyncFile` 按平台走 `_commit` / `::fsync` | `src/replication/file_util.cpp` |
| 6 | SQL 文档用 `build-linux-debug`，快速上手用 `build-linux` | 两者都是构建目录名，脚本用 `BUILD_DIR` 覆盖，不矛盾 | `scripts/linux/*.sh` |

> 这 6 条本身就是很好的面试素材：**"我知道材料写的是旧版，因为我把代码翻到了那一行。"**

### 0.6 学习法：先猜 → 再验 → 写一行

| 时间 | 做什么 |
|---|---|
| 5 min | **先猜**：写下"我认为会发生什么"（几次系统调用？几次 IO？大概多少 ms？） |
| 20–35 min | **动手**：跑、看、改**一个**参数再跑（对照实验） |
| 5 min | **落笔**：三行以内——现象 → 机制 → 数字 |

> 没有对照组就没有结论。`fsync` 慢不慢，取决于你和不加 `fsync` 的那次比。

### 0.7 本文不覆盖（先认账，别硬撑）

- 物理机/云盘的多盘、RAID、NUMA 实测：本机是 WSL 虚拟盘，`iostat` 的 `%util`/`await` 恒 0，只能看吞吐与趋势。
- 真正的线上排障：所有场景都是 WSL 里**人为复现**的，面试时应说"我在 WSL 里复现过"。
- 内核源码级细节（VFS 路径、TCP 状态机实现）：只到"知道名字、知道去哪查"。
- Kubernetes：仓库只有 `scripts/linux/Dockerfile` 与 `/healthz`、`/readyz` 探针语义，未跑过 k8s。
- cgroup 限额实验：WSL 受限，只能部分验证。
- `perf`/eBPF 火焰图：本机不可用，采样靠 `pidstat` + `/proc/<PID>/stack` + `gdb`。

---

## 1. 基础：把命令练成条件反射

### 1.1 三层分级（先分清"必须会"和"会查就行"）

| 层 | 数量 | 标准 | 命令 |
|---|---|---|---|
| 第一层 | 20 | 不查手册能写出来 | `cd ls pwd cat less tail -f grep find ps top kill df du free ss lsof chmod chown tar ssh scp vim` |
| 第二层 | 60+ | 知道名字，会查参数 | `stat sed awk sort uniq cut tr xargs iostat vmstat pidstat sar tcpdump curl rsync systemctl journalctl crontab mount` |
| 第三层 | 若干 | 听说过，用时再学 | `ethtool nmcli firewall-cmd auditd strace ltrace bpftrace` |

> 面试只考第一层的手速 + 第二层的判断力。第三层写简历可以，别在面试里主动提。

### 1.2 文件、目录、查找

```bash
# [WSL] 日常高频（下面整节都是 bash）
pwd; cd -; ls -lht; ls -la; stat somefile; file somefile
cp -a src dst; mv a b; mkdir -p a/b/c; ln -s /abs/path link; readlink -f link
less somefile; head -n 20 somefile; tail -n 20 somefile; tail -F app.log
wc -l somefile; nl somefile; hexdump -C somefile
```

```bash
# [WSL] find：按名字/时间/大小/权限
find . -name "*.cpp"
find . -iname "*.CPP"                     # 忽略大小写
find /var -type f -size +100M
find . -mtime -7                          # 7 天内改过
find . -type f -name "*.log" -delete      # 危险：先换成 -print 看一遍
find . -name "*.o" -exec rm {} +          # 批量传参，比 \; 快
find . -type f -printf '%s %p\n' | sort -rn | head   # 最大的 10 个文件
which python3; type ls; grep -rn --include=*.cpp "TODO" src/
```

**两个真坑**：
- 软链接用相对路径时，是**相对于链接所在目录**，不是当前目录——这是"链接失效"最常见原因。
- `rm -rf` 前先 `pwd` + `ls`；写脚本时用 `set -euo pipefail`，别让空变量进 `rm`。

### 1.3 权限与属主

```bash
# [WSL]
chmod 755 f; chmod u+x,g-w f; chmod -R u+rwX dir  # 递归用大写 X：只给目录补 x
chown user:group f; chgrp group f; umask          # 022 → 新文件 644、新目录 755
chmod 4755 f      # setuid：以文件属主身份运行（/usr/bin/passwd）
chmod 2755 d      # setgid：目录下新建文件继承目录的组
chmod 1777 /tmp   # sticky：只能删自己的文件
getfacl f; setfacl -m u:alice:rw f
```

| 位 | 含义 | 例子 |
|---|---|---|
| 4 | 读 | 文件可读 / 目录可列 |
| 2 | 写 | 文件可改 / 目录可增删 |
| 1 | 执行 | 文件可执行 / **目录可进入** |

> 目录的 `x` 是"能进/能遍历"：有 `r` 没 `x` 时 `ls` 能看到名字但 `cd` 不进去、也 `stat` 不到内容。`13_Linux实操报告.md` 里有这条的真实复现。

### 1.4 进程与信号

```bash
# [WSL]
ps aux; ps -ef
ps -eo pid,ppid,stat,pcpu,pmem,cmd --sort=-pcpu | head
ps -T -p PID                  # 线程视图
ps -o stat,wchan:24,cmd -p PID
pgrep -af "python app"; pkill -f "python app"
top -H -p PID                 # 线程级 CPU

kill PID            # 15 = SIGTERM，可捕获，能收尾
kill -9 PID         # 9 = SIGKILL，不可捕获，最后手段
kill -HUP PID       # 守护进程重读配置
kill -STOP PID; kill -CONT PID
kill -l
```

| 状态 | 含义 | 项目里什么时候见 |
|---|---|---|
| `R` | 运行 / 可运行 | 日志 IO 线程、Raft 线程 |
| `S` | 可中断睡眠（等事件） | 等心跳、等条件变量 |
| `D` | 不可中断睡眠（卡在 IO） | `fsync` 等设备、NFS 卡死 |
| `T` | 停止（`Ctrl+Z` 或 `SIGSTOP`） | 调试 gdb 挂起 |
| `Z` | 僵尸（已退出、父进程没回收） | demo 里 `fork` 后没 `waitpid` |

**后台与脱离终端**：

```bash
# [WSL]
cmd &                        # 放后台
nohup cmd > out.log 2>&1 &   # 退出终端不挂
disown -h %1                 # 从 shell 任务表移除
setsid cmd                   # 新会话，彻底脱离终端
```

### 1.5 文本三件套与 10 个一行命令

```bash
# [WSL] grep / sed / awk
grep -n "err" app.log
grep -c "err" app.log
grep -i -v "debug" app.log
grep -A3 -B3 "panic" app.log
grep -E "a|b" file
grep -rn --include=*.cpp "TODO" src/

sed -n '10,20p' file
sed 's/foo/bar/g' file
sed -i.bak 's/foo/bar/g' file      # 原地改，留 .bak
sed '/^#/d' file

awk '{print $1}' file
awk -F: '{print $1, $3}' /etc/passwd
awk '$3 > 100 {print $0}' file
awk '{s+=$1} END{print s}' file
```

```bash
# [WSL] 十个能直接用的一行命令
awk '{print $1}' access.log | sort | uniq -c | sort -rn | head      # 1 top10 IP
lsof -p PID | wc -l                                                 # 2 单进程 fd 数
find . -type f -printf '%s %p\n' | sort -rn | head                  # 3 最大的文件
du -sh * | sort -rh | head                                          # 4 目录占用
find . -name '*.cpp' | xargs wc -l | tail -1                        # 5 代码行数
find . -type f -mtime -7 -size +10M                                 # 6 七天内大文件
ss -lntp | grep 8080                                                # 7 谁占端口
tail -F app.log | grep --line-buffered ERROR                        # 8 盯错误
for f in *.jpeg; do mv "$f" "${f%.jpeg}.jpg"; done                  # 9 批量改名
find /var/log -name '*.log' -mtime +30 -delete                      # 10 清旧日志
```

### 1.6 其余常用（表格速查，全部在 `[WSL]` 执行）

| 主题 | 命令 |
|---|---|
| 磁盘 | `df -h`、`df -i`、`du -sh *`、`lsblk`、`mount \| column -t`、`lsof +L1`（已删但被占用的文件） |
| 网络 | `ip a`、`ip r`、`ss -lntp`、`ss -tnp`、`ss -s`、`ping`、`mtr -r -c 20`、`dig +short`、`curl -v`、`nc -zv host 9000`、`tcpdump -i lo -nn -s0 -w /tmp/x.pcap` |
| 服务/日志 | `systemctl status/start/stop/restart`、`journalctl -u nginx -f`、`journalctl -p err -b`、`dmesg -T \| tail -50` |
| 压缩 | `tar -czf a.tar.gz dir/`、`tar -xzf a.tar.gz -C /tmp`、`tar -tzf a.tar.gz \| head` |
| 软件包 | `apt update && apt install -y pkg`、`dpkg -l \| grep pkg`、`dpkg -S /usr/bin/ls` |
| SSH | `ssh user@host`、`ssh-keygen -t ed25519`、`ssh-copy-id user@host`、`scp -r dir user@host:/tmp/`、`rsync -avz --progress src/ user@host:/dst/` |
| vim | `i` 插入、`Esc`、`:wq`、`:q!`、`dd`/`yy`/`p`、`u`、`/word` + `n`、`:set nu`、`gg`/`G`、`:%s/a/b/g` |

> `rsync src/ dst/` 复制**目录内容**；`rsync src dst/` 复制**目录本身**。差一个斜杠，行为不同。

### 1.7 20 个必须条件反射

```bash
# [WSL] 面试前闭卷默写一遍
pwd
cd - && ls -lht
cat / less / tail -F
grep -rn "x" .
find . -name "*.log" -mtime -7
ps -eo pid,stat,wchan:20,cmd | head
top -H -p PID
kill -15 PID
df -h && df -i
du -sh * | sort -rh | head
free -h
vmstat 1
iostat -x 1
ss -lntp
lsof -i:8080
chmod 755 f && chown u:g f
tar -czf / -xzf
ssh user@host
scp file user@host:/tmp/
vim file → i … Esc → :wq
```

### 1.8 十分钟复现（没有服务器也能练）

| 场景 | 复现命令（`[WSL]`） | 看什么 |
|---|---|---|
| CPU | `yes > /dev/null &`（开 4 个） | `top -1`、`pidstat -t -p <PID>` |
| IO | `dd if=/dev/zero of="$HOME/drills/x" bs=1M count=2000 oflag=direct` | 另一个窗口 `iostat -x 1` |
| 网络 | `python3 -m http.server 8000 &`，再 `curl localhost:8000` | `ss -tnp`、`ss -s` |
| 进程卡住 | `kill -STOP <PID>` | `ps -o stat,wchan`、`cat /proc/<PID>/wchan` |
| 句柄 | `ulimit -n 64` 后在子 shell 里开文件 | `lsof -p`、`cat /proc/<PID>/limits` |

> 完整版：`bash scripts/linux/labs/linux_lab.sh ~/linux-lab-report.md` 会把这 53 项全跑一遍并生成带真实输出的报告；故障版是 `fault_lab.sh`。用法见 `scripts/linux/labs/README.md`。

---

## 2. 系统层：进程、内存、文件系统、IO

### 2.1 一个"进程"在 Linux 里是什么

- 内核里统一用 `task_struct` 表示。**线程 = 共享地址空间/文件表的 task**（`clone` 带 `CLONE_VM` 等标志），所以 `ps -L` 能看到一个进程多个 LWP。
- `fork()` 复制页表但**写时复制**：父子共享只读页，谁写谁复制。所以 fork 快，代价在写时。子进程通常紧接着 `exec` 换掉整个地址空间。
- 返回值：父进程拿到子 PID，子进程拿到 0，失败 -1。**回收**：父进程 `wait()/waitpid()`；没回收就是僵尸。
- 守护进程传统做法：fork 两次 → `setsid` 脱离终端 → 重定向标准 IO → `chdir("/")`。现在直接交给 systemd。

> 项目落点：`replication-demo` 在 Linux 上用 `fork`+`execv` 起 3 个 `replicationd`，父进程用 `kill(SIGTERM)` + `waitpid(WNOHANG)` 轮询 3 秒，再 `SIGKILL` 兜底。

### 2.2 `/proc`：内核的窗口

| 路径 | 看什么 |
|---|---|
| `/proc/<PID>/status` | `State`、`Threads`、`VmRSS`、`SigQ` |
| `/proc/<PID>/wchan` | 一个词的内核等待点（`futex_wait`、`inet_csk_accept`） |
| `/proc/<PID>/stack` | 内核态栈（需 root） |
| `/proc/<PID>/fd/` | 该进程打开的所有 fd（`ls -l` 能看到指向哪） |
| `/proc/<PID>/smaps_rollup` | 进程内存明细（内核 4.14+，PSS 比 RSS 准） |
| `/proc/meminfo` | `MemAvailable`、`Dirty`、`Writeback` |
| `/proc/sys/...` | 可调参数，用 `sysctl` 改 |
| `/proc/<PID>/limits` | 该进程的 `ulimit` 实际上限 |

```bash
# [WSL]
cat /proc/$$/status | head
ls -l /proc/$$/fd
cat /proc/meminfo | egrep 'MemAvailable|Dirty|Writeback'
```

### 2.3 信号与优雅停机

| 信号 | 编号 | 行为 | 用途 |
|---|---|---|---|
| `SIGTERM` | 15 | 可捕获 | **首选**：让进程收尾、落盘、关连接 |
| `SIGKILL` | 9 | 不可捕获 | 最后手段：内核直接回收，没有收尾机会 |
| `SIGINT` | 2 | 可捕获 | 等价 `Ctrl+C` |
| `SIGHUP` | 1 | 可捕获 | 守护进程重读配置 |
| `SIGSTOP`/`SIGCONT` | 19/18 | 不可捕获/可捕获 | 暂停/继续（调试） |
| `SIGPIPE` | 13 | 默认终止进程 | 往已关闭 socket 写触发，必须忽略或 `MSG_NOSIGNAL` |
| `SIGXFSZ` | 25 | 默认终止 | 超过 `ulimit -f` 文件大小限制 |
| `SIGCHLD` | 17 | 可捕获 | 子进程退出通知，处理里用 `waitpid(-1, ..., WNOHANG)` 循环 |

```bash
# [WSL] 实测：TERM 能收尾，KILL 不能（另一个终端观察）
bash -c 'trap "echo got TERM; echo done > /tmp/flushed" TERM; sleep 30' &
p=$!; kill -TERM $p; wait $p; echo "exit=$?"; cat /tmp/flushed
```

**项目落点（这是很好的一道面试题）**：`replicationd` 只装了 `std::signal(SIGINT/SIGTERM)` 置 `volatile sig_atomic_t` 标志，真正的收尾在主循环里做——**信号处理函数里不能做复杂操作**。`verify_p4.sh` 会验证 `SIGTERM` 后退出码为 0 且已 ACK 的写入重启后还在。

**一个真实的坑**：Linux 上**关闭监听 fd 唤不醒另一个线程里阻塞的 `accept()`**。项目为此改了两轮：先 `shutdown()` 再 `close()`；后来发现另一个线程可能正拿着同一 fd 号 `accept`（use-after-close，TSan 报的竞争），最终改成 `accept` 前 `poll` 20 ms 超时轮询 + `stop_` 标志，`join` 之后才关 fd。

### 2.4 fd 与 ulimit

- fd 是进程 fd 表的下标：0 stdin、1 stdout、2 stderr。`ulimit -n` 是单进程上限。
- 泄漏表现：`lsof -p PID | wc -l` 或 `ls /proc/PID/fd | wc -l` 单调上涨，最后报 `Too many open files`（`EMFILE`）。
- 系统级上限：`cat /proc/sys/fs/file-nr`（已分配/空闲/上限）。

```bash
# [WSL] 把上限压到 64，看第几次失败（实测第 53 次）
( ulimit -n 64; n=0; while [ $n -lt 100 ]; do
    exec {fd}>/dev/null 2>/dev/null || { echo "failed at #$n"; break; }; n=$((n+1)); done )
```

```bash
# [WSL] 查一个进程的 fd 与上限
lsof -p PID | wc -l
cat /proc/PID/limits | grep 'open files'
```

> `fork`+`exec` 会把 fd 带到子进程，除非设了 `FD_CLOEXEC`。项目 demo 起子进程前把不需要的 fd 关掉、把 stdio 重定向到日志，正是这个原因。

### 2.5 内存与 page cache

**三个数别混**：

| 字段 | 含义 |
|---|---|
| `free` | 完全没用到的内存 |
| `available` | 估算"还能给应用用多少"，**包含可回收的 cache —— 看这个** |
| `buff/cache` | 块设备元数据 + 页缓存，可回收 |

```bash
# [WSL]
free -h
vmstat 1 5                                   # 重点：si/so 是否持续非 0、cs、wa
cat /proc/meminfo | egrep 'MemAvailable|Dirty|Writeback|SwapCached'
ps aux --sort=-rss | head -10
smem -r -k                                   # PSS，比 RSS 准（共享库只算一次）
dmesg -T | grep -i -E 'oom|killed process'
cat /proc/PID/smaps_rollup
```

| 现象 | 指向 |
|---|---|
| `MemAvailable` 低 + `si/so` 持续非 0 | 真不足，已经在换页 |
| `MemAvailable` 低但 `si/so` 为 0 | 可能只是 page cache，不算问题（`Dirty` 太多才是） |
| `dmesg` 有 `Out of memory: Killed process` | 被 OOM killer 杀了 |
| RSS 持续涨不回落 | 泄漏 |

**OOM 与保护**：内核按 `oom_score` 挑进程杀；数据库进程应调 `oom_score_adj` 或用 cgroup `memory.max` 限制，让它在限额内失败而不是被整体杀掉。

```bash
# [WSL] cgroup v2 限额（本机可用；PID 1 是 systemd，systemd-run 最省事）
stat -fc %T /sys/fs/cgroup
sudo systemd-run --scope -p MemoryMax=200M ~/drills/heap_grow
cat /sys/fs/cgroup/<路径>/memory.events       # 看 oom / oom_kill 计数
```

> **page cache 是性能来源，不是问题**。数据库的 buffer pool 与内核 page cache 是两套缓存（double buffering），生产上用 `O_DIRECT` 绕过，代价是失去内核预读与合并写。

### 2.6 文件系统语义

| 概念 | 要点 |
|---|---|
| inode | 存权限、属主、大小、三种时间、数据块指针、链接数；**文件名不在 inode 里**，在目录项（dentry）里 |
| 硬链接 | 指向同一 inode，链接数 +1；不能跨文件系统、不能链目录 |
| 软链接 | 独立小文件，内容是目标路径；可跨文件系统、可失效 |
| 三种时间 | `atime` 访问（默认 `relatime`，不每次都写）、`mtime` 内容改、`ctime` 元数据改（**改不了**，只能被连带改） |
| 稀疏文件 | `truncate -s 1G` 逻辑 1 GB、`du` 显示 0；`fallocate -l 1G` 才真分配块 |
| `df` vs `du` | `df` 读超级块统计；`du` 遍历目录累加。差异常见于"已删但被占用"、挂载覆盖、稀疏文件 |
| VFS | 内核抽象层：`super_block`/`inode`/`dentry`/`file` 四类对象统一不同文件系统；`mount --bind` 把目录挂到目录（容器/chroot 常用） |

```bash
# [WSL] 硬/软链接对照（实测：硬链接 inode 相同，软链接不同）
echo data > ~/drills/hard_src
ln ~/drills/hard_src ~/drills/hard_link
ln -s ~/drills/hard_src ~/drills/soft_link
stat -c '%n inode=%i links=%h type=%F' ~/drills/hard_src ~/drills/hard_link ~/drills/soft_link
rm ~/drills/hard_src
cat ~/drills/hard_link          # 还能读
cat ~/drills/soft_link          # No such file or directory
```

```bash
# [WSL] "删了文件但空间没回来"
lsof +L1
lsof | grep deleted
# 解法：停/重启占用进程；或（谨慎）: > /proc/PID/fd/N 清空
```

```bash
# [WSL] 稀疏文件 vs 真分配
truncate -s 1G ~/drills/sp
ls -l ~/drills/sp; du -h ~/drills/sp
fallocate -l 1G ~/drills/fa
du -h ~/drills/fa
stat -c '%s %b %B' ~/drills/sp ~/drills/fa   # %b 是块数，sp 的 %b=0
```

> 文件系统选型：ext4 成熟、工具全、支持收缩；xfs 大文件与高并发元数据更好但不能缩容。**本机根 fs 是 ext4，但 `stat -fc %T /` 会显示 `ext2/ext3`（0xEF53 的老名字），用 `findmnt -no FSTYPE /` 才准。**

### 2.7 IO 栈：从 write 到设备

**关键指标**：

| 指标 | 怎么读 |
|---|---|
| `%util` 接近 100 + `await` 高 | 盘被打满，IO 排队 |
| `%util` 不高但 `await` 很高 | 单次 IO 慢：坏盘 / 网络存储抖动 / RAID 缓存策略 |
| `aqu-sz` 上升 | 队列变长，尾延迟涨 |
| `df -h` 有空间但写失败 | 先看 `df -i`（inode 满） |

```bash
# [WSL]
iostat -x 1 5                 # %util await aqu-sz r/s w/s
iotop -oP                     # 谁在写（需 root）
pidstat -d 1                  # 按进程看读写
df -h && df -i
dmesg -T | grep -i -E 'I/O error|timeout|reset'
lsblk -o NAME,ROTA,SCHED,SIZE
```

**fsync / fdatasync**：
- `write` 只把数据拷进 page cache，掉电就没了；`fsync` 才把数据和元数据刷到持久介质；`fdatasync` 只刷数据，少一次元数据写。
- 文件大小变化时必须 `fsync`（否则崩溃后可能读不到新追加的部分）；预分配好大小的日志文件用 `fdatasync` 通常就够。
- **rename/新建文件后要 `fsync` 父目录**，否则"新文件"这件事本身可能没落盘。项目里 `file_util.cpp` 就做了这个。

**O_DIRECT**：绕过 page cache，必须自己对齐（长度/偏移/地址）；地址不对齐在较新内核会被 bounce buffer 兜住，但长度/偏移不对齐仍返回 `EINVAL`。代价是失去内核的预读与合并写。

**脏页回写**（`/proc/sys/vm/dirty_*`）：脏页攒到阈值才批量回写，所以 `vmstat` 的 `bo` 会呈锯齿状。

```bash
# [WSL] 看三个回写阈值（单位：百分比 / 百分之一秒）
cat /proc/sys/vm/dirty_ratio /proc/sys/vm/dirty_background_ratio /proc/sys/vm/dirty_expire_centisecs
watch -n0.5 'grep -E "^Dirty|^Writeback" /proc/meminfo'
```

**队列深度与尾延迟**（这是存储岗最爱问的）：

```bash
# [WSL] 同一个盘，只改 iodepth；注意写 ~/drills，别写 /tmp
cd ~/drills
fio --name=r --rw=randread --bs=4k --iodepth=1  --ioengine=libaio --direct=1 --size=512M --runtime=10 --time_based
fio --name=r --rw=randread --bs=4k --iodepth=32 --ioengine=libaio --direct=1 --size=512M --runtime=10 --time_based
```

> IOPS 随队列深度上去，**p99 延迟同时上去**——"吞吐"和"尾延迟"是排队的两端。WSL 虚拟盘的绝对值不可信，只看趋势；`libaio` 不可用就换 `--ioengine=psync`。

**IO 调度器**：`cat /sys/block/<dev>/queue/scheduler`，方括号是当前。本机 WSL 只有 `[none] mq-deadline kyber`，且改不动——**"改不动"本身就是结论**：虚拟盘上 `ionice` 基本无效。

### 2.8 线程、锁与 NUMA

- **线程模型**：BusTub 用线程是因为要共享 buffer pool、页表、索引；复制层用多进程是为了模拟"独立节点"——进程崩了是真崩，线程崩了整进程都没了。
- **锁内不做 IO**：临界区从微秒级拉到毫秒级，一个慢节点能卡住整个复制层。正确做法：把要发的数据拷出来、放锁、再发；或独立发送队列。
- **条件变量**：`cv.wait_for(lock, timeout, pred)` 要处理超时分支；可能虚假唤醒，必须带谓词或 `while` 循环。
- **锁顺序**：项目约定"先日志后复制"，不反向持有，避免循环等待。调试期用 `-fsanitize=thread`（TSan）或并发测试台 + 不变式断言。
- **NUMA**：多路机器上，跨 socket 访问内存延迟高。生产数据库会绑 NUMA 节点、用大页、按物理内存百分比配 buffer pool；`numactl --hardware` 看拓扑，`taskset -c` / `numactl --cpunodebind` 绑核。**WSL 里 16 个"核"是虚拟的，没有真实 NUMA 拓扑**，只能验证 `taskset` 的调度行为，验证不了跨节点访存。

```bash
# [WSL] 看物理核/超线程映射（项目 run_pinned_cluster.sh 用它做绑核）
lscpu -p=CPU,CORE,SOCKET | grep -v '^#' | head
nproc
```

> 项目里的 `scripts/linux/run_pinned_cluster.sh` 把 N 个节点分别绑到不同物理核，避免调度器把多个节点塞到同一颗核上造成时序抖动——这是"分布式测试也要控制变量"的例子。

---

## 3. 存储与网络：把数据库行为接到内核上

### 3.1 一次写入的完整路径

```text
应用缓冲区
  → write()：拷进内核 page cache（此刻"写成功"≠"落盘"）
  → fsync()：发起刷盘，等设备确认（SSD 0.1–1 ms，机械盘几 ms–几十 ms）
  → 设备缓存：部分盘还有写缓存，掉电仍可能丢（企业盘靠电容/关缓存）
  → 才敢回 ACK
```

数据库的 durable 是**两层**保证：本地 `fsync` + **多副本确认**。本项目的多数派确认就在 `fsync` 之上再加一层。

### 3.2 WAL 的 Linux 视角（项目主战场）

| 问题 | 当前实现 | 追问会问什么 |
|---|---|---|
| 打开方式 | `fopen("r+b")`，不存在则 `"w+b"`；**自己维护 offset，不用 `O_APPEND`** | 为什么不用 `O_APPEND`？→ LSN 与 offset 要自己算，显式写更可控；`O_APPEND` 适合多进程写同一文件 |
| 刷盘 | `fflush` + `file::SyncFile`（`::fsync`），**每次 ACK 前必须 fsync 成功** | fsync 一次多久？失败怎么办？ |
| 组提交 | 专用 IO 线程 + 队列，**500 µs 窗口**内到达的任务合并成**一次 write + 一次 fsync** | 窗口调大调小的代价？→ 大=合并多但延迟高，小=退化成逐条 |
| 半条记录 | 记录头 24 字节（magic4 + version1 + reserved3 + term4 + lsn8 + len4），记录尾再加 4 字节 CRC；重放时校验长度与 CRC，不够/不对就截断到上一条完整记录 | 为什么整批一次 write？→ 避免"头对上了、体是垃圾" |
| 磁盘满 | `write` 返回 -1 / `errno=ENOSPC`；`AppendLogRecord` 返回 `INVALID_LSN`，**不能回 ACK**；`raft_persist_errors` 指标会涨 | 部分写怎么办？→ 循环写并检查返回字节数 |
| 日志增长 | 分段 WAL（`--segment-bytes` 默认 64 MiB）+ 快照后整段回收（`raft_wal_base_index` 前进、`wal_segments` 下降） | 什么时候能删旧段？→ cut-off LSN 之前且对应数据页已落盘 |
| 目录持久化 | `rename` 后 `fsync` 父目录 | 为什么？→ "新文件"这件事本身也要落盘 |

```bash
# [WSL] 观察组提交是否生效：attach 到 leader 的 replicationd，期间压一批写
pgrep -af 'replicationd --id 0'
sudo strace -f -c -e trace=write,fsync -p <leader PID>      # Ctrl-C 前先做下一步
./build-linux/bin/raftctl --port 23000 --port 23010 --port 23020 --propose k1 --count 100
# fsync 次数应远小于记录条数（还包含心跳/快照的少量 fsync）
```

> 如果 `fsync` 次数 ≈ 记录数，说明批量没生效——这就是一条能讲三分钟的定位故事。

### 3.3 mmap / pread-pwrite / O_DIRECT 的取舍

| 方式 | 优点 | 代价 | 适用 |
|---|---|---|---|
| `read`/`write` | 简单、内核帮忙合并/预读 | 一次拷贝、double buffering | 教学项目、日志 |
| `mmap` | 省一次拷贝 | 缺页时机不可控、`SIGBUS` 难处理、回收策略在内核 | 只读大文件、索引 |
| `pread`/`pwrite` | 无共享偏移、可并发 | 仍走 page cache | 数据库 buffer pool 读页 |
| `O_DIRECT` | 绕过 page cache，内存可控 | 必须自己对齐、失去预读/合并 | 生产数据库 |

> 数据库更愿意自己管 buffer pool，所以用 `pread`/`pwrite`；`mmap` 的错误处理（写时磁盘满 → `SIGBUS`）在生产上很难受。

### 3.4 TCP 的七个机制（复制层全靠它）

| 机制 | 一句话 | 项目落点 |
|---|---|---|
| 三次握手 / 四次挥手 | 建连至少 1 个 RTT；关闭 4 次挥手 | `Warmup()` 预热连接，避免把握手算进性能数字 |
| `TIME_WAIT` / 2MSL | 主动关闭方等 2MSL（Linux 60 s） | 短连接多 → `TIME_WAIT` 堆积；长连接 + 连接池是首选解法 |
| 半包 / 粘包 | TCP 是字节流，没有消息边界 | 长度前缀帧 + CRC；有最大帧长 |
| backlog | `listen(fd, N)` 的 N；`ss -lnt` 的 `Send-Q` 列就是它 | 连接队列满会丢握手，客户端看到超时而非 refused |
| BDP | 吞吐 ≤ 窗口 / RTT；带宽 × RTT = 在途字节 | `tc netem delay` 一加，吞吐立刻掉 |
| Nagle / `TCP_NODELAY` | 小包攒着等 ACK，和延迟 ACK 撞会抖几十 ms | **本项目显式关 Nagle**（复制请求都很小） |
| `SIGPIPE` / `EPIPE` | 往已关闭 socket 写会收到 `SIGPIPE`，默认杀进程 | `SendAll` 用 `MSG_NOSIGNAL`；demo 再 `signal(SIGPIPE, SIG_IGN)` 兜底 |

**超时设计**（项目里都是常量，面试可以直接报数）：

| 场景 | 值 | 为什么 |
|---|---|---|
| 连接超时 | 500 ms | 对端掉电时别卡在 SYN 重试（默认约 2 分钟） |
| 复制 RPC 超时 | 500 ms | 一个挂掉的 follower 不能把一轮复制拖到 3 s |
| 投票 RPC 超时 | 200 ms | 拉票要快，慢 follower 不能把选举拖过 election timeout |
| 收发超时 | 3 s | 对端连上却不回时，线程不永久阻塞 |
| 监听 accept 轮询 | 20 ms | 让 `Stop()` 能 join，避免 close 与 accept 的 use-after-close |

**连接断开的三种表现**：`recv` 返回 0 = 对端正常关闭；返回 -1 且 `errno=ECONNRESET` = 被重置；写触发 `EPIPE` = 对端已关。**对端机器断电时不写数据是发现不了的**——这就是心跳存在的原因。

### 3.5 网络观测与故障注入

```bash
# [WSL] 连接与端口
ss -s
ss -lntp
ss -tnp state established | head -20
ss -tan state time-wait | wc -l
netstat -s | egrep -i 'retrans|drop|overflow|reset'
```

```bash
# [WSL] 抓包（本机回环）
sudo tcpdump -i lo -nn -s0 'port 8080' -w /tmp/x.pcap
sudo tcpdump -nn -r /tmp/x.pcap
sudo tcpdump -nn -i lo 'tcp[tcpflags] & tcp-syn != 0'   # 只看 SYN
```

```bash
# [WSL] 注入 100 ms 延迟 / 10% 丢包，测完必须删规则
sudo tc qdisc add dev lo root netem delay 100ms
for i in 1 2 3; do curl -s -o /dev/null -w '%{time_total}\n' http://127.0.0.1:18090/; done
sudo tc qdisc del dev lo root

sudo tc qdisc add dev lo root netem delay 100ms loss 5%
iperf3 -s &                       # 另开终端：iperf3 -c 127.0.0.1 -t 10 -P 4
sudo tc qdisc del dev lo root
```

> **忘删 `tc` 规则会一直背着延迟**，测完立刻 `del`。`ping`/`mtr` 分段、`ss`/`netstat -s` 看计数、`tcpdump` 看报文——**每层只验证一件事**，别一上来就抓包。

### 3.6 项目映射表：代码 → 系统调用 → 观测点

| 项目动作 | 系统调用 / 内核行为 | 怎么观测 |
|---|---|---|
| 写 WAL + 刷盘 | `write` / `fsync` / page cache / 脏页回写 | `strace -T -e trace=write,fsync`、`/proc/meminfo` 的 `Dirty` |
| 日志分段/回收 | `ftruncate`、`rename` + 目录 `fsync` | `ls -l` 看段文件、`wal_segments` 指标 |
| 起 follower | `fork` + `execv`、`waitpid`、僵尸 | `ps -o pid,ppid,stat`、`pgrep -af replicationd` |
| 端口绑定 | `bind` / `EADDRINUSE` / `SO_REUSEADDR` | `ss -lntp`、退出码 2 |
| 收发包 | `send`/`recv`、`MSG_NOSIGNAL`、`TCP_NODELAY` | `strace -e trace=network`、`ss -tin` |
| 连接断开 | `recv=0`、`ECONNRESET`、`EPIPE` | 日志事件、`netstat -s` |
| 停止服务 | `SIGTERM` → 收尾 → 退出码 0 | `verify_p4.sh`、`kill -TERM` + `wait` |
| 加锁 | `futex` | `strace -c -p`、gdb 栈、TSan |
| 等复制确认 | `LogManager::WaitForReplicated`（deadline 轮询，默认 5 s） | RPC 延迟直方图、`raft_rpc_latency_seconds` |
| buffer pool | `pread`/`pwrite`、page cache | `strace`、`smaps_rollup` |
| 计时 | `CLOCK_MONOTONIC`（不受改时间影响） | `steady_clock`、`clock_gettime` |
| 查 bug | `ptrace`（gdb/strace）、core、sanitizer | 4.7 节 |

---

## 4. 项目实战：这套系统在 Linux 上怎么跑、怎么观察

> 本章所有路径以仓库根目录为准。WSL 里推荐放在 `~/bustub`（`scripts/windows/sync_to_wsl.ps1` 的默认目标），不要放在 `/mnt/c` 下编译。
> 详细的 Windows/Linux 对照证据见 [跨平台运行验证-Windows与Linux.md](../跨平台运行验证-Windows与Linux.md)。

### 4.1 两套构建：`build/`（Windows）与 `build-linux/`（WSL）

```powershell
# [PS] Windows 侧：MinGW 构建 + 3 节点 runtime smoke
cd C:\Users\Administrator\Desktop\bustub-master
cmake --build build -j 8
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/windows/smoke.ps1
```

```powershell
# [PS] 把 Windows 工作区源码增量同步到 WSL 的 ~/bustub
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\windows\sync_to_wsl.ps1
# 需要连 third_party 一起（首次）时加 -Full
```

```powershell
# [PS] 也可以从 Windows 直接驱动 WSL 构建
wsl -d Ubuntu -- bash -lc "cd ~/bustub && bash scripts/linux/build.sh --no-test"
```

```bash
# [WSL] 在 WSL 里：配置 + 全量编译 + 单测 + demo
cd ~/bustub
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j"$(nproc)"
bash scripts/linux/build.sh            # 环境检查 + 编译 + LogReplicationTest + demo
bash scripts/linux/build.sh --no-test  # 只编译
```

**两端差异要点**（详见 4.11）：

| 项目 | Windows | Linux（WSL2） |
|---|---|---|
| 构建目录 | `build/`（MinGW GCC 13.2） | `build-linux/`（GCC 15.2） |
| 进程创建 | `CreateProcessA` | `fork` + `execv` |
| 停止进程 | `TerminateProcess`（无 SIGTERM 语义） | `SIGTERM` → 等 → `SIGKILL` |
| CPU 亲和 | 不支持 `taskset`（`--pin-cpus` 会被忽略） | `taskset` 可用 |
| 集群/崩溃测试 | CI 里 POSIX-only 跳过，仅手工 smoke | 全量 CI 跑 |

### 4.2 目录与脚本地图

| 路径 | 是什么 |
|---|---|
| `src/replication/` | 复制层：`tcp_transport`、`wal_writer`、`wal_log`、`wal_file`、`snapshot_store`、`config`、`metrics`、`log` |
| `src/bustub_replica/` | SQL 复制状态机、SQL/fence envelope |
| `tools/replicationd/` | 每副本一个进程的守护进程 |
| `tools/raftctl/` | 集群命令行（状态/提案/查询/快照/隔离/等待） |
| `tools/bustub-replica/`、`tools/bustub-sql-client/` | SQL 复制的服务端与客户端 |
| `tools/showcase/showcase.py` | 实时控制台 + 无头全剧本 |
| `scripts/linux/*.sh` | build / run_tests / run_demo / ci / verify_p4 / verify_p5 / labs / backtrace / diag_threads |
| `scripts/windows/*.ps1` | WSL 启用、重启后安装、源码同步、3 节点 smoke |
| `docs/` | 项目文档（入口 [README.md](../README.md)，文件级导航 [项目文件地图.md](../项目文件地图.md)） |

### 4.3 15 分钟冷启动（从零到看见复制生效）

```bash
# [WSL] 1) 编译（每次改代码后增量）
cd ~/bustub
cmake --build build-linux -j"$(nproc)"

# [WSL] 2) 复制层单测（脚本会构建并跑 33 个测试目标，最后再跑一次 demo）
bash scripts/linux/run_tests.sh

# [WSL] 3) 多进程复制 demo：1 leader + 3 follower，杀掉一个 follower 仍提交，重启追平
bash scripts/linux/run_demo.sh 18301

# [WSL] 4) BusTub SQL shell（交互式，输入 \q 退出）
./build-linux/bin/bustub-shell

# [WSL] 5) 对称 Raft demo（每个进程都是完整节点，kill -9 后重选）
./build-linux/bin/raft-cluster-demo --base-port 18701

# [WSL] 6) 指标/健康检查（Prometheus / K8s 探针语义）：配置文件起单节点
cat > /tmp/replication.conf <<'EOF'
node_id = 0
port = 19971
peers = 0:19971
wal = /tmp/node.wal
hard_state = /tmp/node.hs
snapshot = /tmp/node.snap
metrics_port = 19972
election_timeout_ms = 200
heartbeat_ms = 50
EOF
./build-linux/bin/replicationd --config /tmp/replication.conf &
curl -s http://127.0.0.1:19972/healthz
curl -s http://127.0.0.1:19972/readyz
curl -s http://127.0.0.1:19972/metrics | head
kill %1
```

跑完本节末尾的 `showcase --scenario` 后，会看到这类真实输出（来自 `docs/跨平台运行验证-Windows与Linux.md`）：

```text
[scenario] ACK 40/40 条，用时 411 ms，log=41
[scenario] snapshot_index=41，WAL base=41，GC 次数=1
[scenario] kill node2 → 新 leader node1 用时 554 ms，node2 追平 201.9 ms
[scenario] 所有节点 SIGTERM 退出 graceful = True
```

> `log=41` 比写入 40 条多 1，是 leader no-op 占了一个下标，正常。

**逐步演示**（面试/录屏很好用，会打印代码跳转地图与节点日志）：

```bash
# [WSL]
python3 scripts/run_project_step_by_step.py --nodes 3
python3 scripts/run_project_step_by_step.py --auto --skip-build
python3 scripts/run_project_step_by_step.py --trace-hops --nodes 1 --skip-build
```

```powershell
# [PS] Windows 侧同样可跑（默认 build\）
python scripts\run_project_step_by_step.py --skip-build
```

详见 [逐行运行项目脚本说明.md](../逐行运行项目脚本说明.md)。

**实时控制台 / 无头全剧本**：

```bash
# [WSL] 控制台（浏览器打开提示的 URL）
bash scripts/linux/showcase.sh
# 无头跑完整剧本 + 生成报告
bash scripts/linux/showcase.sh --scenario
# 透传参数：3 节点、40 次写、快照间隔、段大小
python3 tools/showcase/showcase.py --build-dir build-linux --nodes 3 --scenario \
  --write-count 40 --snapshot-interval-ms 1000 --segment-bytes 1024 \
  --artifacts artifacts/showcase --data-root artifacts/showcase/data
# CPU 绑核版（N 个节点各占一个物理核；需要 taskset）
bash scripts/linux/run_pinned_cluster.sh --nodes 3
```

报告在 `artifacts/showcase/report.md` / `report.json`，包含每节点 role/term/log/commit、WAL/快照指标、动作时间线、线性一致检查。控制台说明见 [展示载体-实时控制台.md](../展示载体-实时控制台.md)。

### 4.4 手工起 3 节点 + `raftctl` 手册

端口规划与 CI 一致：Raft 端口 `23000/23010/23020`，metrics 端口 `23100/23101/23102`（`verify_p4.sh 23000` 就是这套）。

```bash
# [WSL] 一条命令起 3 节点（后台跑，日志分别落 /tmp/practice/node{0,1,2}.log）
# 目录会自动创建；--allow-fault-rpc 只用于后面的分区演练（生产/默认关闭）
cd ~/bustub
for id in 0 1 2; do
  port=$((23000 + id * 10))
  mport=$((23100 + id))
  ./build-linux/bin/replicationd --id "$id" --port "$port" \
    --peers 0:23000,1:23010,2:23020 \
    --data-dir "/tmp/practice/n$id/wal" --snapshot-dir "/tmp/practice/n$id/snap" \
    --hard-state "/tmp/practice/n$id/hs.bin" \
    --state-machine kv --snapshot-interval-ms 1000 --segment-bytes 65536 \
    --metrics-port "$mport" --allow-fault-rpc --log-level info \
    > "/tmp/practice/node$id.log" 2>&1 &
done
sleep 2
pgrep -af replicationd                       # 应该看到 3 个进程
```

> 想开三个终端逐条看日志也行：把循环体拆成三条命令，各自去掉 `> ... &`，`--id`/`--port`/`--metrics-port` 按 0/23000/23100、1/23010/23101、2/23020/23102 填。

```bash
# [WSL] 另开终端：用 raftctl 操作集群
B=./build-linux/bin/raftctl
P="--port 23000 --port 23010 --port 23020"

$B $P --status                                  # 每行：port role leader term log commit
$B $P --leader                                  # 只打印 leader 端口；无 leader 退出码 1
$B $P --propose k=v                             # 多数派提交
$B $P --propose k --count 10                    # 批量写 10 条
$B $P --query k                                 # 线性一致读（kv 状态机）
$B $P --snapshot                                # leader 打快照（备份触发）
$B $P --wait-leader --timeout-ms 15000
$B $P --wait-log 20 --timeout-ms 10000          # 等所有节点日志 >= 20
```

**网络分区演练**（节点必须带 `--allow-fault-rpc` 才能被远程注入故障）：

```bash
# [WSL] 隔离 node1（双向丢包）→ 观察选主 → 恢复
./build-linux/bin/raftctl --port 23000 --port 23010 --port 23020 --isolate 1
./build-linux/bin/raftctl --port 23000 --port 23010 --port 23020 --status
./build-linux/bin/raftctl --port 23000 --port 23010 --port 23020 --heal-all
```

> 不确定参数时：`./build-linux/bin/replicationd --help`、`./build-linux/bin/raftctl --help`。启动前可以先 `replicationd --check-config` 只校验配置与目录（0=ok，2=invalid）。

### 4.5 端口、日志、退出码

| 项 | 约定 |
|---|---|
| Raft 端口 | `--port`（每节点不同），demo 默认从 `18301` 起；CI 用 `23000`（p4）/`24200`（p5）起 |
| metrics 端口 | `--metrics-port`（0 = 关闭）；默认绑定 `127.0.0.1`，容器里要 `--metrics-bind 0.0.0.0` |
| 端口冲突 | 启动报 `bind` 失败 / 退出码 2；`ss -lntp \| grep <端口>` 找占用者，或换端口 |
| 日志 | 默认 stdout/stderr；`--log-json` 每行一个 JSON；`--log-level debug\|info\|warn\|error`（默认 info）；事件字段用 `key=value`，时间戳是 RFC3339 UTC 毫秒 |
| 子进程日志 | `run_demo.sh` 写 `/tmp/replicationd-*.log`；逐步脚本写 `artifacts/step-run/<时间戳>/node*/`；showcase 写 `artifacts/showcase/node*/` |
| 数据目录 | `--data-dir`（分段 WAL）、`--snapshot-dir`（v2 快照）、`--hard-state`（term/votedFor） |
| 退出码 | 0 正常；2 配置/参数错误；`kill -9` 在 bash 里表现为 137（128+9） |

```bash
# [WSL] 日志现场三件套
ss -lntp | grep -E '23|183'                    # 端口在不在听
ls -l /tmp/practice/ artifacts/ 2>/dev/null    # 数据/日志目录（4.4 的节点 vs showcase）
tail -f /tmp/practice/node0.log                # 盯一个节点
```

### 4.6 metrics / healthz / readyz

节点按 4.4 起好之后（metrics 端口 23100/23101/23102）：

```bash
# [WSL] 抓取（Prometheus text 格式）
curl -s http://127.0.0.1:23100/metrics | grep -E 'raft_(role|term|commit_index|apply_lag)'
curl -s -o /dev/null -w 'healthz=%{http_code}\n' http://127.0.0.1:23100/healthz
curl -s -o /dev/null -w 'readyz=%{http_code}\n'  http://127.0.0.1:23100/readyz
```

**最该盯的 8 个指标**（完整定义见 [指标说明.md](../指标说明.md)）：

| 指标 | 含义 | 告警口径 |
|---|---|---|
| `raft_role` | 0 follower / 1 candidate / 2 leader | 长时间无 leader（全为 0/1） |
| `raft_commit_index` / `raft_log_last_index` | 提交点 / 日志尾 | 两者差距长期不收敛 |
| `raft_apply_lag` | `commit - applied` | **持续 > 0 = 状态机落后** |
| `raft_peer_last_ack_seconds` | 距上次收到 peer 回复 | 增长 = follower 失联 |
| `raft_follower_lag_entries` | peer 落后条数 | 持续增长 = 该 peer 跟不上 |
| `raft_rpc_latency_seconds` | RPC 端到端直方图 | `p99 > 0.5s` 复制尾延迟高 |
| `raft_persist_errors` | 持久化错误累计 | **非 0 = 磁盘问题** |
| `wal_fsync_total` / `wal_segments` | fsync 次数 / 段数 | 段数只增不减 = 快照/GC 没跑 |

> 设计原则值得面试时说：**热路径只做原子加减；label 基数固定（node/peer/type 都是小集合），绝不把 key 放进 label。**

### 4.7 gdb / strace / perf / sanitizer 在项目里怎么用

**先分清三个工具回答什么**：`strace` = 它调了什么系统调用；`gdb` = 用户态栈/变量；`/proc` = 内核在等什么。

```bash
# [WSL] 1) 进程挂起：状态 → 内核等待点 → 用户态栈
ps -o pid,stat,wchan:24,cmd -p <PID>
sudo cat /proc/<PID>/stack
sudo gdb -p <PID> -batch -ex 'set pagination off' -ex 'thread apply all bt'
# 项目自带脚本（针对 LogReplicationTest 的挂起，值得改造复用）
bash scripts/linux/diag_threads.sh     # 打印每线程 wchan + 相关端口 + 日志尾部
bash scripts/linux/backtrace.sh        # gdb 抓所有线程栈（head -120）
```

**读法**：`wchan=inet_csk_accept` + 栈停在 `accept` = 卡在等连接；`wchan=futex_wait` + 栈里全是 `pthread_mutex_lock` = 死锁或锁竞争；`strace -p` 没输出但 CPU 100% = 用户态死循环。

```bash
# [WSL] 2) 系统调用：先看分布，再看单次耗时
# 2a. 先按 4.4 起好 3 节点，拿到节点 0 的 PID，再 attach
pgrep -af 'replicationd --id 0'
sudo strace -c -p <节点0 PID>                             # Ctrl-C 出统计表
sudo strace -f -e trace=%network -p <节点0 PID>           # 它收到了哪些网络调用
# 2b. 客户端侧：一次 propose 打了多少系统调用
sudo strace -f -c -e trace=%network ./build-linux/bin/raftctl \
  --port 23000 --port 23010 --port 23020 --propose k=v
# 2c. 压一批写，同时看服务端 write/fsync 次数（验证组提交是否生效）
sudo strace -f -c -e trace=write,fsync,pwrite64 -p <节点0 PID>
./build-linux/bin/raftctl --port 23000 --port 23010 --port 23020 --propose k --count 100
```

> **本机坑**：`ptrace_scope=1`，attach 别的进程要 `sudo`；uutils 的 `cat` 走 `splice`，**别拿 `cat` 当被测对象**（`write` 计数为 0）。要复现教科书里的 read/write 模型，用 `面试资料/.../09_drills` 里的 `mycat`。

```bash
# [WSL] 3) core dump：崩溃现场（先用 ~/drills/crash_demo 练流程，真实项目里换成 ./build-linux/bin/replicationd）
ulimit -c unlimited
cat /proc/sys/kernel/core_pattern        # 本机是 core → 落在当前目录
cd ~/drills && ./crash_demo; ls -l core*
gdb ./crash_demo core -batch -ex bt -ex 'frame 0'
```

```bash
# [WSL] 4) 采样与 sanitizer（perf 不可用时的替代）
pidstat -t -p <PID> 1                    # 每线程 CPU
sudo cat /proc/<PID>/stack               # 正在等的内核点
# ASan / TSan / UBSan：CI 全量阶段会跑；单独复现某次失败：
cd build-tsan && ./test/tcp_robustness_test --gtest_brief=1     # 需先按 ci.sh 的方式配置
```

> 项目 CI 的 sanitizer 阶段是**真跑 33 个测试目标**，不只是编译；TSan 的口径是 `WARNING: ThreadSanitizer` 出现即失败，ASan 抓 `AddressSanitizer`/`LeakSanitizer`。想讲"零数据竞争"，指的是这套流程 0 报告，不是"我觉得没有"。

### 4.8 故障注入与混沌验收（项目级）

| 脚本 | 做了什么 | 适合讲什么 |
|---|---|---|
| `scripts/linux/verify_p4.sh` | `--check-config` 拒绝坏配置、3 节点提交/追平、**SIGTERM 优雅停机退出码 0 且已 ACK 数据仍在**、kill leader 重选并记录不可用时间、滚动重启、备份恢复演练 | "我验证过优雅停机" |
| `scripts/linux/verify_p5.sh` | 故障注入单测、**crash matrix**（fsync 前/后 `_Exit(9)`）、soak：持续写 + 每 6 轮 `kill -9` 一个节点再拉起，最后所有副本追平；RSS > 512 MB 或线程 > 200 判失败 | "我在崩溃与混沌下验证过正确性" |
| `scripts/linux/labs/linux_lab.sh` | 53 项 Linux 基础实验，生成带真实输出的报告 | "命令我都真跑过" |
| `scripts/linux/labs/fault_lab.sh` | 8 类人为故障：删文件不释放、TERM vs KILL、STOP、fd 耗尽、写失败、100 ms 延迟、10% 丢包、IO 打满、端口冲突 | "故障注入" |
| `scripts/linux/verify_chaos.sh` + `scripts/chaos/run_chaos.py` | 3 个真实 `replicationd` + 6 条有向 TCP 代理（7 场景 × seeds）、netns/veth/tc netem（root）、SQL 单行表/dedup、`lincheck` 256 ops | "网络分区/丢包/延迟下的线性一致性" |

```bash
# [WSL] 直接跑验收（CI 全量阶段也会跑）
BUILD_DIR=$PWD/build-linux bash scripts/linux/verify_p4.sh 23000
BUILD_DIR=$PWD/build-linux SOAK_SECONDS=20 bash scripts/linux/verify_p5.sh 24200
```

```powershell
# [PS] 把两份 Linux 实验报告跑到 WSL 里（需要 root：tcpdump/lsof +L1/dmesg）
wsl -d Ubuntu -u root -- bash /mnt/c/Users/Administrator/Desktop/bustub-master/scripts/linux/labs/linux_lab.sh /root/linux-lab-report.md
wsl -d Ubuntu -u root -- bash /mnt/c/Users/Administrator/Desktop/bustub-master/scripts/linux/labs/fault_lab.sh /root/fault-report.md
```

**报告里值得记住的真实数字**（`14_Linux故障注入实验.md`）：`ulimit -n 64` 时第 53 次打开失败；`kill -9` 的 `wait` 退出码 137；`tc netem delay 100ms` 让 curl 从 0.0008 s 变成 0.40 s（约 4 个 RTT）；两个 `dd` 并发写 2 GB × 2 用时 909 ms。

### 4.9 SQL 复制链路的运维视角

```text
bustub-sql-client（leader hint / retry）
  → bustub-replica（ReplicaServer + BusTub）
  → Raft 多数派 commit
  → leader 执行 SQL；follower 按 Raft 顺序执行同一条 SQL
  → 物理快照（catalog + DB 文件 + index root）+ request_id 去重表
  → 新副本 InstallSnapshot 追平
```

```bash
# [WSL] 3 节点 SQL 复制（构建目录按实际改；SQL 文档示例用 build-linux-debug）
BUILD=build-linux-debug
$BUILD/bin/bustub-replica --id 0 --port 27300 --peers 27300,27301,27302 \
  --db artifacts/sql/node0/bustub.db --raft-data artifacts/sql/node0/raft \
  --snapshot-dir artifacts/sql/node0/snap --hard-state artifacts/sql/node0/hs.bin \
  --wait-ms 3000 --serve
# 客户端（交互式才能跨命令保持事务）
$BUILD/bin/bustub-sql-client --ports 27300,27301,27302
# bustub-sql> CREATE TABLE t(id INT, v INT);
# bustub-sql> BEGIN; INSERT INTO t VALUES (1,10); COMMIT; SELECT * FROM t;
```

**fence（防止静默分歧）**：commit 后执行失败 → 本地 `FenceLocked` → 写 `kFence` 日志让 follower 也 fence → 节点拒绝后续读写，`/readyz` 返回 503，客户端收到 `ERROR: node fenced: ...`。设计取舍是**不尝试 undo**（命令级 undo 不可靠），要求从快照/重建恢复。

```bash
# [WSL] fence 后重建一个副本（保留旧数据目录作为证据）
bash scripts/linux/rebuild_sql_replica.sh \
  --node 1 --port 27301 --peers 27300,27301,27302 \
  --metrics-port 27401 --data-root artifacts/sql-replica/node1 \
  --build-dir build-linux-debug --pid <旧 PID>
# 轮询 readyz，看到 FENCE 自动重建（单机演示用，生产应交给 operator）
bash scripts/linux/watch_fenced_sql_replica.sh \
  --node 1 --port 27301 --peers 27300,27301,27302 \
  --metrics-port 27401 --data-root artifacts/sql-replica/node1 --interval 2
```

> 注意：`rebuild_sql_replica.sh` **只负责重建，不判断 quorum**；重建前确认剩余节点仍有多数派。完整实现与缺口见 [SQL复制MVP实现说明.md](../SQL复制MVP实现说明.md)，边界见 [七个缺口-具体解决方案.md](../七个缺口-具体解决方案.md)。

### 4.10 CI：每次提交前跑什么

```bash
# [WSL] 提交前快速自检（构建 + 单测 + 分层/文档/格式 + 在线备份 + 压测，约 1 分钟）
bash scripts/linux/ci.sh --quick
# 全量（再加 p4/p5 演练、ASan、TSan、UBSan、Valgrind、覆盖率，约 8–15 分钟）
bash scripts/linux/ci.sh
```

**14 个阶段**：build → unit → layer → docs → format → online backup → p4 drills → p5 drills → stress ×10 → ASan → TSan → UBSan → Valgrind → coverage。失败阶段会打印 `FAILED` 并以退出码 1 结束；`--no-valgrind`、`--no-coverage` 可裁剪。

**和 Linux 学习的关系**（面试可以主动讲）：

- `docs` 阶段 = `python3 scripts/lint_docs.py`：检查 Markdown 相对链接、代码围栏成对、`符号@行号` 引用是否存在。**这就是本文只链 `docs/` 下真实文件、面试资料用行内代码路径的原因**——否则文档 lint 在 WSL 里会红。
- `format` 阶段 = `clang-format --dry-run --Werror`；本机没装 `clang-format` 时明确 skip，**不阻塞**。
- `stress` 阶段 = `--gtest_repeat=10 --gtest_shuffle`，抓"偶发失败"（端口/状态残留是头号嫌疑）。
- `p4`/`p5` 阶段跑的是**进程外部观察**：端口、退出码、SIGTERM、kill -9、日志、指标——不是单元测试能覆盖的东西。
- 33 个测试目标由 `TARGETS` 数组统一构建与运行，新增测试要登记进去，否则 CI 不会发现。

**GitHub Actions**（`.github/workflows/cmake.yml`）：Ubuntu 24.04 GCC / Ubuntu 24.04 Clang / macOS 14 三矩阵，跑 configure → build → `check-format` → `check-lint` → `check-clang-tidy` → `make build-tests && make check-public-ci-tests`。**Windows 侧的集群/崩溃测试按 POSIX-only 约定跳过**，所以"CI 全绿"≠"集群没问题"，本地 `ci.sh` 才算数。

### 4.11 跨平台差异：Windows 语义 → POSIX 语义

| 代码里的 Windows API | Linux 等价物 | 语义差别 |
|---|---|---|
| `CreateProcessA` | `fork` + `execv` / `posix_spawn` | Windows 没有 fork，创建即加载 |
| `WaitForSingleObject` | `waitpid` | 都是回收子进程 |
| `_commit(fd)` | `fsync(fd)` | 都刷到持久介质 |
| `_chsize_s(fd, n)` | `ftruncate(fd, n)` | 截断文件 |
| `CreateThread` | `pthread_create` | 都是内核线程 |
| `CRITICAL_SECTION` | `pthread_mutex_t` | 前者不可跨进程 |
| `Sleep(ms)` | `nanosleep` | — |
| `GetTickCount64` | `clock_gettime(CLOCK_MONOTONIC)` | 后者不受改时间影响 |
| winsock `send/recv` | BSD `send/recv` | 语义基本一致；**`closesocket` vs `close`、SIGPIPE 只有 POSIX 有** |
| `terminate()` / `Stop-Process -Force` | `SIGTERM` → `SIGKILL` | Windows 没有可捕获的"请你优雅退出"信号 |

**统一话术**（别硬装"我在 Linux 上写的"）：

> "我是在 Windows + MinGW 上实现的，用的是 `_commit` 和 winsock；对应到 Linux 就是 `fsync` 和 BSD socket，语义一样。项目同时维护了两套构建，Linux 侧我跑过全量 CI 和 3 节点剧本，您要是问 Linux 下的行为，我按 POSIX 讲。"

**三个只有真正在 Linux 上跑过才会踩的坑**（`scripts/linux/README.md` 记录）：
1. `fork` 出来的子进程继承父进程 stdout，父进程退出后管道仍被 daemon 持有 → `cmd | tail` 永不返回。修法：exec 前把子进程 stdio 重定向。
2. 往已断开的 socket 写触发 `SIGPIPE`，默认杀进程 → demo 直接 `exit_code=141`。修法：`MSG_NOSIGNAL` + `signal(SIGPIPE, SIG_IGN)`。
3. `close()` 唤不醒阻塞的 `accept()`（Windows 的 `closesocket` 会）→ 单测卡在 `thread_.join()`。修法：20 ms 轮询 accept，先 `stop_` 再 join 再关 fd。

---

## 5. 排障：五大场景 + 项目自有故障

### 5.1 方法论（比命令重要）

三句话：**先分类再定位**（`us` 还是 `sy`）、**先拿证据再下结论**（别猜）、**别上来就重启**（证据没了）。

三条追问线（面试官会顺着往下钻）：

```text
你的现象/数字
   ↓ ①怎么测的？背后调了什么？
系统调用（write/fsync/send/recv/futex）
   ↓ ②返回成功就安全吗？
内核行为（page cache、发送缓冲、调度、OOM）
   ↓ ③线上出问题怎么办？
运维与排障（磁盘满、端口冲突、core dump）
```

### 5.2 场景 1 · CPU 打满

```bash
# [WSL] 按顺序，别跳
top -1                       # 先看 us / sy / wa / si 谁高
uptime; nproc                # load average 和核数比
pidstat -u 1 5               # 哪个进程在烧
pidstat -t -p <PID> 1        # 哪个线程在烧
perf top -p <PID>            # 用户态热点（本机 perf 不可用，跳到 gdb 采样）
perf record -F 99 -g -p <PID> -- sleep 30 && perf report
strace -c -p <PID>           # sy 高时：系统调用分布
mpstat -P ALL 1              # 是不是单核打满
vmstat 1                     # cs（上下文切换）、in（中断）
```

| 现象 | 指向 |
|---|---|
| `us` 高 | 用户态计算：死循环、正则回溯、GC、加密 |
| `sy` 高 | 系统调用多、锁竞争、上下文切换频繁（看 `vmstat` 的 `cs`） |
| `si` 高 | 网络软中断打满，通常单核 |
| `wa` 高 | 其实不是 CPU 问题，转场景 3 |
| `load` 高但 CPU 不高 | 大量 D 状态进程（IO 卡住） |

**项目版**：`sy` 高时先怀疑 `fsync`。一次压测里 CPU 打满，`strace -c` 显示 `write`+`fsync` 占绝大多数，根因是"每条记录都单独 fsync"；改成组提交后 `fsync` 次数降了两个数量级。

### 5.3 场景 2 · 内存不足 / OOM

```bash
# [WSL]
free -m
vmstat 1                                   # 重点看 si/so 是否持续非 0
cat /proc/meminfo | egrep 'MemAvailable|Dirty|Writeback|SwapCached'
ps aux --sort=-rss | head -10
smem -r -k                                 # PSS 比 RSS 准
dmesg -T | grep -i -E 'oom|killed process'
cat /proc/<PID>/status | egrep 'VmRSS|VmSwap|VmPeak'
cat /proc/<PID>/smaps_rollup
```

判断与根因见 2.5 节。**常见根因**：内存泄漏、缓存不设上限、容器 cgroup limit 太小、大页配置、`Dirty` 回写不及时。

### 5.4 场景 3 · 磁盘 IO 打满 / 变慢

```bash
# [WSL]
iostat -x 1 5                # %util、await、r/s、w/s、aqu-sz
iotop -oP                    # 谁在写
pidstat -d 1                 # 按进程看读写
df -h && df -i               # 空间 vs inode（inode 满也会写失败）
dmesg -T | grep -i -E 'I/O error|timeout|reset|medium error'
lsblk -o NAME,ROTA,SCHED,SIZE
fio --name=t --rw=randread --bs=4k --iodepth=32 --runtime=30 \
    --filename="$HOME/drills/fio.test" --direct=1   # 复现/验证盘的能力
```

**判断口诀**：`%util` 高 = 打满；`%util` 低但 `await` 高 = 单次 IO 慢（坏盘/网络存储）。**本机 WSL 虚拟盘的 `%util`/`await` 恒为 0，只能看吞吐与趋势**——这本身是个好答案。

**常见根因**：随机小 IO、`fsync` 太频繁、RAID 卡写缓存未开/未充电、磁盘故障、快照/克隆导致写放大。

### 5.5 场景 4 · 网络不通 / 丢包 / 延迟

```bash
# [WSL]
ip a && ip route                 # 本机配置和路由
ping -c 5 <host>
mtr -r -c 20 <host>              # 逐跳丢包，定位是哪一段
ss -s                            # 连接数总览
ss -tnp state established | head -20
ss -lntp                         # 监听端口对不对
netstat -s | egrep -i 'retrans|drop|overflow|reset'
sar -n DEV 1 5                   # 带宽
sar -n TCP,ETCP 1 5              # 重传、连接建立失败
tcpdump -i eth0 -nn -s0 host <ip> and port <port> -w /tmp/x.pcap
ethtool -S eth0 | egrep -i 'err|drop|miss|nobuf'
```

| 现象 | 指向 |
|---|---|
| `retrans` 持续增长 | 丢包或超时，先 `mtr` 看哪一跳 |
| `listen overflows` 增长 | accept 队列满，应用处理不过来 |
| `ss -s` 里 TIME_WAIT 巨多 | 短连接太多，考虑长连接/连接池 |
| 带宽打满 | `sar -n DEV` 的 txkB/s 接近网卡上限 |
| 只有某台机器慢 | 网卡、MTU、路由、对端 |

**排查顺序**：`ip a`/`ip r` → ping 网关 → ping 目标 → 端口（`nc -zv`）→ DNS（`dig`）→ 应用层（`curl -v`）→ 抓包。**每层只验证一件事。**

### 5.6 场景 5 · 进程卡死 / 无响应

```bash
# [WSL]
ps -eo pid,stat,wchan:30,cmd | awk '$2 ~ /D/'     # D = 不可中断，卡在 IO
top -H -p <PID>                                   # 线程谁在跑
cat /proc/<PID>/stack                             # 内核栈（需 root）
gdb -p <PID> -batch -ex 'thread apply all bt'     # 用户态栈，看锁
strace -T -f -p <PID>                             # 卡在哪个系统调用
cat /proc/<PID>/wchan
lsof -p <PID> | wc -l                             # 句柄数
cat /proc/<PID>/limits | grep 'open files'
ss -tnp | grep <PID>                              # 它的连接
```

| 现象 | 指向 |
|---|---|
| 大量 `D` 状态 | 卡在磁盘或网络文件系统 |
| gdb 栈里都在 `pthread_mutex_lock` / `futex_wait` | 死锁或锁竞争 |
| `strace` 无输出、CPU 却 100% | 用户态死循环 |
| 句柄数接近 `limits` | fd 泄漏 |
| 线程数打满 | 线程池耗尽 |

**项目真实案例**（值得背下来）：单测卡在 `thread_.join()`。`diag_threads.sh` 打印出 3 个 server 线程 `wchan=inet_csk_accept`、主线程 `futex`；gdb `thread apply all bt` 确认阻塞在 `accept`；TSan 报 `SocketHandle::Reset` 与 `ServeLoop` 的数据竞争 → 结论是"关闭监听 fd 唤不醒 accept，且另一个线程可能正拿同一 fd 号" → 改成 20 ms 轮询 accept + join 后再关 fd。

### 5.7 附加 · 句柄 / 端口耗尽（5 秒版）

```bash
# [WSL]
cat /proc/sys/fs/file-nr          # 已分配 / 空闲 / 上限
ulimit -n
lsof -p <PID> | wc -l
ss -s
ss -tan state time-wait | wc -l
```

> 端口耗尽：`ss -tan state time-wait | wc -l` 巨多 + 短连接 → 改长连接/连接池；主动改内核参数（`tcp_tw_reuse` 等）是**最后**手段。

### 5.8 项目自有故障链（比通用场景更值钱）

| # | 现象 | 第一步 | 关键判断 | 修法/结论 |
|---|---|---|---|---|
| 1 | 写入吞吐上不去，`sy` 高 | `strace -c` 看 `write`/`fsync` 占比 | `fsync` 次数 ≈ 记录数 = 批量没生效 | 组提交窗口 500 µs；批量后 fsync 降两个数量级 |
| 2 | 某 follower 落后，leader 卡顿 | `raft_follower_lag_entries`、`raft_rpc_latency_seconds` | RPC 超时 500 ms、发送阻塞在慢节点 | **已知债**：锁内/发送线程做网络 IO；改成拷出数据、放锁、独立发送队列 |
| 3 | 启动即失败 | `replicationd --check-config`；`ss -lntp` | 退出码 2 = 配置/端口；`EADDRINUSE` = 端口冲突 | 改端口；`SO_REUSEADDR` 只救 TIME_WAIT，救不了两个活进程 |
| 4 | `kill` 后数据丢了 | 看退出码与日志 | `kill -9` = 没有收尾；`SIGTERM` 才刷盘 | 顺序永远是先 15、等几秒、再 9 |
| 5 | 节点被 fence，`/readyz` 503 | `curl /readyz`、看 `FENCE` 文件 | commit 后执行失败 → 防静默分歧 | 从快照/重建恢复（`rebuild_sql_replica.sh`），不是重启了事 |
| 6 | CI 偶发失败 | 先加 `--gtest_repeat=20 --gtest_shuffle` | 端口/状态残留是头号嫌疑 | 换端口、清 `artifacts/`、看 `/tmp/ci_*.log` |
| 7 | `df` 有空间但写不进去 | `df -i` + `lsof +L1` | inode 满 / 已删但被占用 | 清 inode 或重启占用进程 |
| 8 | `cmd \| tail` 永远不返回 | `ps -eo pid,ppid,cmd` 看残留 daemon | 子进程继承了父进程的 stdout 管道 | exec 前重定向 stdio（项目踩过） |

### 5.9 60 秒叙事模板 + 复现表 + 别踩

> **模板**："有一次压测，机器 CPU 打满。我先 `top` 看，`sy` 高、`us` 不高，所以不是业务逻辑。接着 `pidstat -t` 定位到一个线程，`strace -c` 一看，系统调用里 `write` 和 `fsync` 占了绝大多数。再往下查，发现是每条记录都单独 fsync 了一次。后来改成按窗口批量提交，fsync 次数降了两个数量级。"
>
> **没跑过的场景别编**："这个场景我是在 WSL 里复现过的：用 `yes > /dev/null` 打满一个核，再用 `top`、`pidstat -t`、`gdb` 走一遍。"

| 场景 | 复现命令（`[WSL]`） | 看什么 |
|---|---|---|
| CPU | `yes > /dev/null &`（开 4 个） | `top -1`、`pidstat -t -p` |
| IO | `dd if=/dev/zero of="$HOME/drills/x" bs=1M count=2000 oflag=direct` | 另一个窗口 `iostat -x 1` |
| 网络 | `python3 -m http.server 8000 &`，再 `curl localhost:8000` | `ss -tnp`、`ss -s` |
| 进程卡住 | `kill -STOP <PID>` | `ps -o stat,wchan`、`cat /proc/<PID>/wchan` |
| 句柄 | `ulimit -n 64` 后在子 shell 里开文件 | `lsof -p`、`/proc/<PID>/limits` |
| 删除不释放 | `fallocate -l 512M ~/drills/big.bin` + `tail -f` 占住 + `rm` | `df` 不降、`lsof +L1` 看到 `(deleted)` |
| 优雅停机 | `trap "echo TERM; echo ok > /tmp/f" TERM` 的脚本 + `kill -TERM`/`-9` | TERM 能收尾，KILL 不能 |
| 端口冲突 | 先起 `python3 -m http.server 18091`，再起一次 | `ss -lntp` 找到占用者 |

**别踩**：

| 别说 | 为什么 |
|---|---|
| "重启一下试试" | 证据没了，面试直接结束 |
| "top 看 CPU 高" | 到此为止，没有分类 |
| "`free` 显示内存少就是不够" | 没区分 page cache |
| "`%util` 100% 就是盘坏了" | 是打满，不是坏 |
| "抓包看" | 说不出抓什么、看什么字段 |
| "写文件就是落盘了" | page cache 会说不是 |
| "我在 Linux 上写的"（其实是 MinGW） | 问两个细节就穿 |

---

## 6. Linux 面试题 27 问（项目优先）

> **用法**：先自己答 30 秒，再看"追问"和"坑"。答不出的标出来，第二天只抽这些。
> 每题都给了**项目落点**——面试官顺着你的项目问下来，正好能接上。

### 6.1 A 组 · 持久化与 page cache（5 问）

**A1 · `write` 返回成功，数据就安全了吗？**
- 30 s：不安全。`write` 只是把数据拷进内核 page cache，掉电就没了。要持久必须 `fsync`（或 `fdatasync`）。数据库的 durable 是"本地 fsync + 多副本确认"两层。
- 追问：`fsync` 之后就一定安全吗？→ 还要看设备写缓存；企业盘靠电容或关闭写缓存。
- 坑：把"写成功"当"落盘"——这题答错等于不懂 durable。
- 项目落点：`wal_file.cpp` 每次 ACK 前 `Sync()`；`raft_persist_errors` 指标。

**A2 · `fsync` 和 `fdatasync` 怎么选？你们用哪个？**
- 30 s：`fsync` 刷数据和元数据（大小、mtime），`fdatasync` 只刷数据。日志文件预分配好大小时 `fdatasync` 通常够；**文件大小变化时必须 `fsync`**，否则崩溃后可能读不到新追加的部分。
- 追问：为什么元数据也要刷？→ 文件长度没落盘，恢复时不知道尾部在哪。
- 坑：以为 `fdatasync` 一定更快——只在"不需要元数据"时快。
- 项目落点：当前实现用 `fflush` + `fsync`（偏保守）；`file_util.cpp` 的 `SyncFile` 分平台。

**A3 · 组提交为什么能把 `fsync` 次数降下来？窗口多大？**
- 30 s：一个专用 IO 线程 + 队列；调用方把"要落盘的记录"扔进队列后阻塞等自己的任务；IO 线程每轮把队列里所有任务合并成**一次 write + 一次 fsync**。窗口 500 µs。
- 追问：窗口调大调小的代价？→ 大 = 合并多但延迟高；小 = 退化成逐条 fsync。0.5 ms 是折中。
- 坑：说成"1 ms"（材料旧写法）；也别说"批量一定更好"——并发低时窗口就是纯延迟。
- 项目落点：`wal_writer.cpp` 的 `kGroupCommitWindowUs = 500`；`--gtest_repeat` 压测；`raft_wal_append_seconds` 直方图。

**A4 · 写到一半崩溃，半条记录怎么办？**
- 30 s：记录有 24 字节头（magic/version/term/lsn/len）+ 4 字节尾部 CRC；重放时先读头、再校验长度和 CRC；不够或校验失败就截断到上一条完整记录。整批一次 `write` 也是为了避免"头对上了、体是垃圾"。
- 追问：新建文件/`rename` 之后呢？→ 要 `fsync` 父目录，否则"新文件"这件事本身没落盘。
- 坑：只说"重放会处理"，说不出靠什么判断残缺。
- 项目落点：`wal_record.cpp` 的编码/CRC、`wal_file.cpp` 的 `TruncateAt`、`crash_matrix_test`（fsync 前/后 `_Exit(9)`）。

**A5 · 磁盘满了，`write` 会怎样？你的代码怎么处理？**
- 30 s：返回 -1，`errno=ENOSPC`；写文件系统预留块用光时可能部分写，所以要循环写并检查返回字节数。日志写失败必须让事务失败，**不能假装成功**。
- 追问：follower 收到写失败怎么办？→ 不回 ACK；leader 侧 `raft_propose_failures_total` 涨。
- 坑："满了就报错呗"——没说清谁报、上层怎么处理。
- 项目落点：`AppendLogRecord` 返回 `INVALID_LSN`、`persist_fail` 事件、`fault_injection_test`。

### 6.2 B 组 · WAL 与磁盘（4 问）

**B1 · fd 泄漏怎么发现？**
- 30 s：`lsof -p PID | wc -l` 或 `ls /proc/PID/fd | wc -l` 看是否单调涨；上限是 `ulimit -n`；报错是 `EMFILE: Too many open files`。
- 追问：怎么预防？→ 日志文件是长期 fd 不泄漏；容易漏的是每连接新建的 socket；`fork`+`exec` 要 `FD_CLOEXEC`。
- 坑：只看 `lsof` 总数不看趋势。
- 项目落点：每连接一个 worker 线程 + socket；`ReapWorkers()` 回收已退出线程。

**B2 · WAL 会无限增长吗？怎么轮转和回收？**
- 30 s：分段 WAL，`--segment-bytes` 默认 64 MiB；快照后 `raft_wal_base_index` 前进，cut-off LSN 之前且数据页已落盘的旧段整段删除。
- 追问：恢复时间为什么随日志变长？→ 要重放更多记录。
- 坑：只说"会删旧日志"，说不出**什么时候才能删**。
- 项目落点：`--snapshot-interval-ms`、`wal_segments`/`raft_wal_compactions_total`、`compaction_test`。

**B3 · 数据库为什么不喜欢 `mmap`？`O_DIRECT` 什么时候用？**
- 30 s：`mmap` 省一次拷贝，但缺页时机不可控、写时磁盘满会 `SIGBUS`、回收策略在内核手里。数据库更愿意自己管 buffer pool，用 `pread`/`pwrite`。`O_DIRECT` 绕过 page cache（避免 double buffering），代价是自己对齐 + 失去预读/合并写。
- 追问：地址不对齐会怎样？→ 较新内核用 bounce buffer 兜住；长度/偏移不对齐仍 `EINVAL`。
- 坑：说"`O_DIRECT` 一定更快"——顺序写/小 IO 下不一定。
- 项目落点：`wal_file.cpp` 用 stdio（未开 `O_DIRECT`）；buffer pool 侧用 `pread`/`pwrite` 的思路。

**B4 · IO 调度器、`ionice`、队列深度，谁真的影响尾延迟？**
- 30 s：调度器决定"多个进程抢盘时谁先发"；`none`/`mq-deadline`/`bfq` 各有取舍，NVMe 常 `none`。`ionice` 只在有调度决策时有效。真正决定尾延迟的是**队列深度 + 单次 IO 延迟**：iodepth 上去 IOPS 上去，p99 同时上去。
- 追问：`%util` 100% 一定是盘慢吗？→ 是打满，不是坏；`%util` 低但 `await` 高才是单次 IO 慢。
- 坑：在虚拟盘上讲 `%util`（本机恒 0）。
- 项目落点：`--segment-bytes` 与顺序写、组提交批量；`iostat`/`fio` 的对照实验。

### 6.3 C 组 · TCP 与网络（5 问）

**C1 · 长连接还是短连接？`TIME_WAIT` 多怎么办？**
- 30 s：长连接，每条记录复用同一个 socket；否则一半往返是握手。短连接会产生大量 `TIME_WAIT`（主动关闭方等 2MSL，Linux 60 s 才释放）。
- 追问：`TIME_WAIT` 为什么必须存在？→ 保证最后一个 ACK 能重发、旧报文在网络里消亡。
- 坑：上来就说"调 `tcp_tw_reuse`"。**解法优先级：长连接/连接池 → 客户端主动关 → 最后才是内核参数。**
- 项目落点：`Warmup()` 预热连接、`tcp_connections` 指标。

**C2 · 一次 `send` 能把整条消息发完吗？**
- 30 s：不保证。`send` 返回的是已拷进内核发送缓冲的字节数，可能小于请求长度，所以要循环发到发完——项目里是 `SendAll`。
- 追问：`EINTR`/`EAGAIN` 怎么处理？→ `EINTR` 重试；非阻塞下 `EAGAIN` 等可写。
- 坑：只调一次 `send` 就当成功。
- 项目落点：`tcp_transport.cpp` 的 `SendAll`、`MSG_NOSIGNAL`。

**C3 · 粘包和半包怎么解决？你们有最大帧长吗？**
- 30 s：长度前缀 + CRC；收端按长度读满一帧再解析。项目有上限：帧体 8 MiB、单请求 4096 条、单 payload 1 MiB、快照块 64 KiB；超限直接拒绝。
- 追问：为什么必须有上限？→ 一个坏的长度字段能让对端按 `INT_MAX` 分配内存（OOM）。
- 坑：说"没有上限"（材料旧说法），或以为 CRC 能替代长度校验。
- 项目落点：`kMaxBodyBytes`/`kMaxEntriesPerRequest`/`kMaxPayloadBytes`、`Wire format v2` 注释。

**C4 · 对端很慢，你的发送会怎样？**
- 30 s：阻塞 socket 会卡在 `send`；非阻塞返回 `EAGAIN`。项目是阻塞 + 循环发送 + 3 s 发送超时，所以**一个慢节点会卡住发送线程**——这是已知债。
- 追问：怎么改？→ 把待发数据拷出来、放锁、再发；或用独立发送队列/无锁队列。
- 坑：说"我们有超时所以没问题"——超时只是止损，不是解决阻塞。
- 项目落点：`kSocketTimeoutMs = 3000`；`raft_rpc_latency_seconds` 尾延迟。

**C5 · `SIGPIPE` 是什么？连接断了怎么发现？**
- 30 s：往已关闭的 socket 写会触发 `SIGPIPE`，默认动作是**终止进程**；所以要 `MSG_NOSIGNAL` 或忽略 `SIGPIPE`，改看 `EPIPE`。`recv` 返回 0 = 对端正常关闭；`ECONNRESET` = 被重置。
- 追问：对端断电怎么发现？→ 不写数据发现不了，这就是心跳/超时的原因。
- 坑：demo 里 `exit_code=141`（128+13）就是 SIGPIPE 杀的。
- 项目落点：`SendAll` 的 `MSG_NOSIGNAL`、demo 的 `signal(SIGPIPE, SIG_IGN)`、`auth_test`/`tcp_robustness_test`。

### 6.4 D 组 · 进程、信号、fd（5 问）

**D1 · 你那 3 个 follower 怎么起的？**
- 30 s：demo 用 `CreateProcessA`（Windows）或 `fork`+`execv`（Linux）起 3 个 `replicationd`，每个带 `--id`、`--port`、`--peers`；父进程负责拉起、等待、回收。
- 追问：`fork` 之后子进程继承什么？→ fd 和内存；`exec` 才换程序，所以 exec 前要关不需要的 fd。
- 坑：`fork` 出来直接 `exec`，把父进程的监听 fd 也带过去了。
- 项目落点：`replication-demo.cpp` 的 POSIX 分支、`--idle-ms`（无变化超时退出）。

**D2 · 子进程退了不 `wait` 会怎样？**
- 30 s：变僵尸，占 PID 和退出码，`ps` 状态 `Z`；`kill -9` 杀不掉（已经死了），要处理父进程的 `waitpid`，或让父进程退出由 init 收养。
- 追问：`SIGCHLD` 处理里怎么写？→ `while (waitpid(-1, &st, WNOHANG) > 0)`，否则多个子进程同时退会漏。
- 坑：用 `kill -9` 杀僵尸。
- 项目落点：demo 的 `waitpid(WNOHANG)` 轮询 3 s + `SIGKILL` 兜底。

**D3 · 怎么优雅停掉一个 follower？为什么先 15 后 9？**
- 30 s：先 `SIGTERM`，让它关连接、把状态刷完再退；等几秒不退再 `SIGKILL`。15 可捕获，9 不可捕获（内核直接回收）。
- 追问：`SIGTERM` 里能做什么？→ 只能置 `sig_atomic_t` 标志，真正收尾在主循环做。
- 坑：在信号处理函数里调 `printf`/`malloc`（不是 async-signal-safe）。
- 项目落点：`replicationd.cpp` 的 `HandleStopSignal` + 主循环检查；`verify_p4.sh` 验证退出码 0 且数据仍在；systemd 的 `TimeoutStopSec` 也是先 TERM 后 KILL。

**D4 · fd 上限、端口耗尽、系统级限制怎么查？**
- 30 s：进程级 `ulimit -n` + `/proc/PID/limits`；系统级 `/proc/sys/fs/file-nr`；端口看 `ss -s` 和 `ss -tan state time-wait | wc -l`。
- 追问：`ulimit -n` 改了为什么没生效？→ soft/hard limit、systemd unit 的 `LimitNOFILE`、容器。
- 坑：只改当前 shell 的 `ulimit`，daemon 由 systemd 拉起时不受影响。
- 项目落点：`--metrics-port` 起的 HTTP server 也占 fd；压测时连接数看 `tcp_connections`。

**D5 · 端口冲突怎么办？`SO_REUSEADDR` 干嘛的？**
- 30 s：`bind` 失败返回 `EADDRINUSE`。`SO_REUSEADDR` 允许绑定处于 `TIME_WAIT` 的端口，服务重启不用等 60 s；但**解决不了两个活进程抢同一个端口**。
- 追问：`SO_REUSEPORT` 呢？→ 允许多进程绑同一端口由内核分流，但不能解决"配置写错"。
- 坑：以为 `SO_REUSEADDR` 能"强制占用"。
- 项目落点：`tcp_transport.cpp` 的 `setsockopt(SO_REUSEADDR)`；排查用 `ss -lntp | grep <端口>`。

### 6.5 E 组 · 线程、锁、内存（4 问）

**E1 · BusTub 为什么用线程？复制层为什么用多进程？**
- 30 s：BusTub 要共享 buffer pool、页表、索引，同进程线程共享地址空间，加锁即可；复制层用多进程是要模拟"独立节点"——进程崩了是真崩，线程崩了整进程都没了。
- 追问：多进程共享状态怎么同步？→ 共享内存映射或走网络；本项目干脆走真实 TCP。
- 坑：说"线程更轻所以一定更好"——崩溃隔离和故障语义才是这里的关键。
- 项目落点：BufferPoolManager 用线程；`replicationd` 每节点一进程。

**E2 · 在锁里做网络 IO 有什么问题？**
- 30 s：临界区从微秒级拉到毫秒级，一个慢节点能卡住整个复制层。正确做法：把要发的数据拷出来、放锁、再发；或用无锁队列 + 独立发送线程。
- 追问：怎么发现？→ 压测时 `sy` 高、`raft_rpc_latency_seconds` 尾延迟炸、gdb 看到线程卡在 `send`。
- 坑：说"我们锁粒度很小"——先看临界区里有没有 `send`/`fsync`。
- 项目落点：这条是仓库里明确留的债，主动认比被问出来好。

**E3 · 条件变量怎么带超时？会虚假唤醒吗？锁顺序怎么定？**
- 30 s：`cv.wait_for(lock, timeout, pred)`，超时返回 false 要处理；可能虚假唤醒，所以必须带谓词或 `while`。锁顺序统一（项目约定"先日志后复制"），不反向持有就不会循环等待。
- 追问：怎么验证没有数据竞争？→ TSan（`-fsanitize=thread`）跑多轮；`-race` 类工具只能证明"这次没发生"。
- 坑：用裸 `wait()` 不写 `while`。
- 项目落点：心跳与组提交用 `cv_.wait_for` 带谓词；等复制提交是 `LogManager::WaitForReplicated(lsn, timeout_ms)`（默认 5000 ms，deadline 轮询）；`latch_` 与 WAL 锁的获取顺序；CI 的 TSan 阶段 0 报告。

**E4 · 128 帧 × 8 KB = 1 MB 的 buffer pool，生产上怎么配？NUMA 和 OOM 呢？**
- 30 s：教学项目 1 MB，生产是几十 GB 到 TB 级，通常按物理内存百分比配；还会配大页、绑 NUMA 节点避免跨 socket 访存。OOM 时内核按 `oom_score` 杀进程，数据库要用 `oom_score_adj` 或 cgroup `memory.max` 保护。
- 追问：buffer pool 越大越好吗？→ 不是：换出成本高、checkpoint 脏页多、恢复慢。
- 坑：在 WSL 里讲 NUMA 实测（虚拟化环境没有真实拓扑）。
- 项目落点：`--snapshot-interval-ms` 与脏页/快照频率；`memory.max` 限额实验。

### 6.6 F 组 · 观测与平台（4 问）

**F1 · 进程 hang 住但不崩，你怎么查？**
- 30 s：`ps -o stat,wchan` 看状态和内核等待点 → `cat /proc/PID/stack` → `strace -p` → `gdb -p` + `thread apply all bt`。顺序不能反：先定位是哪个线程，再进 gdb。
- 追问：`D` 状态能 kill 掉吗？→ 不能，信号要等它从内核返回才处理。
- 坑：一上来就 `kill -9`，证据全没了。
- 项目落点：`scripts/linux/diag_threads.sh`、`backtrace.sh`；真实案例是卡在 `inet_csk_accept`。

**F2 · 用 `strace` 跑你们的 demo，会看到什么？**
- 30 s：文件相关 `write`/`fsync`、网络相关 `socket`/`connect`/`sendto`/`recvfrom`、锁相关 `futex`、以及 accept 的 `poll`。`strace -c` 看分布最快。
- 追问：怎么判断批量生效？→ `fsync` 次数应远小于记录数。
- 坑：拿 uutils 的 `cat` 做被测对象（走 `splice`，`write` 计数 0）；`ptrace_scope=1` 要 `sudo`。
- 项目落点：`strace -f -c -e trace=write,fsync raftctl ... --propose k --count 100`。

**F3 · 本机 `perf` 不可用，怎么做 CPU 采样？**
- 30 s：WSL 里 `perf`/`ftrace`/eBPF 通常不可用；替代是 `pidstat -t` 定位线程、`/proc/PID/stack` 看内核等待点、`gdb` 定时 attach 采样、以及程序自己打的耗时直方图（如 RPC 延迟桶）。
- 追问：那怎么证明热点在 `fsync`？→ `strace -T` 的相对耗时 + 指标直方图。
- 坑：硬说"用 perf 分析的"——面试官问一句 `perf record -g` 的参数就穿。
- 项目落点：`tools_inventory.sh` 会实测 `perf stat` 能不能跑；`raft_wal_append_seconds` 是内置直方图。

**F4 · WSL / 容器 / 物理机有什么不一样？**
- 30 s：WSL 是虚拟化环境：`/tmp` 是 tmpfs、块设备是虚拟盘（`iostat` 的 `%util`/`await` 恒 0）、`perf`/`ftrace` 不可用、`systemd` 是 PID 1、`ptrace_scope=1`。容器里额外有 cgroup v2 限额，metrics 要 `--metrics-bind 0.0.0.0` 才能被外部抓。物理机/云盘上 `iostat` 的指标才真正有意义。
- 追问：那你在 WSL 里的实验数字可信吗？→ 看趋势和相对大小，绝对值不承诺；报告里也写明了这一点。
- 坑：把 WSL 的 `%util=0` 当成"盘不忙"。
- 项目落点：`scripts/linux/Dockerfile`；`--metrics-bind` 默认 `127.0.0.1` 的设计。

### 6.7 答题口径（别露馅）

| 他问 | 别硬撑 | 这么说 |
|---|---|---|
| "你在 Linux 上跑的？" | "是" | "Windows + MinGW 做的，WSL2 里也编过、跑过全量 CI；API 对应关系我清楚。" |
| "有 systemd unit 吗？" | "有" | "没有，demo 是脚本拉进程；生产会用 systemd 管，`TimeoutStopSec` 先 TERM 后 KILL。" |
| "分析过 core dump 吗？" | "分析过" | "没分析过线上的，但流程清楚：`ulimit -c unlimited` → `core_pattern` → `gdb ./bin core` + `bt`。" |
| "压过多少并发连接？" | "几千" | "就 3 个 follower，没做过大规模压测；单测里有并发与慢 follower 用例。" |
| "线上排过障吗？" | "排过" | "没有线上经验，WSL 里复现过 CPU/IO/卡死/删文件不释放几类场景，也做过故障注入。" |

> 实习生承认"没做过"不扣分，**编一句会连累整场**。

---

## 7. 7 天学习路径 + 自测清单

### 7.1 7 天课表（每天 30–45 分钟，周末 60 分钟）

| 天 | 主题 | 读 | 动手（`[WSL]` 为主） | 当天产出 |
|---|---|---|---|---|
| **D1** | 基础 + 环境 | 第 0、1 章 | 跑 0.2 自检四条；`linux_lab.sh` 生成报告；默写 20 个反射动作 | 一份带真实输出的实验报告 + 20 条命令闭卷默写 |
| **D2** | 进程/信号/fd/日志 | 2.1–2.4 | `trap` + `kill -TERM/-9/-STOP`；`ulimit -n 64` 耗尽实验；`lsof -p` 看趋势 | 三条命令输出 + "TERM 能收尾、KILL 不能"的一句话 |
| **D3** | 内存/文件系统 | 2.5–2.6 | `free`/`vmstat`/`meminfo`；硬软链接对照；`truncate` vs `fallocate`；`lsof +L1` | 讲清 `available` ≠ `free`；df/du 不一致的 3 种原因 |
| **D4** | 存储 IO + WAL | 2.7、3.1–3.3 | `iostat`/`fio`（只改 iodepth）；`strace -T -e fsync` 看组提交；`dirty_*` 观察 | `fsync` 与 `write` 的耗时数量级 + 组提交前后对比 |
| **D5** | TCP/网络 | 3.4–3.5 | 100 次短连接看 `TIME_WAIT`；`tc netem delay` 前后 curl；`tcpdump` 抓握手 | "延迟如何压吞吐"的一句话 + 一次抓包解读 |
| **D6** | 项目实战 + 排障 | 第 4、5 章 | `run_tests.sh` → `run_demo.sh` → `showcase.sh --scenario` → `ci.sh --quick`；按 5.2–5.6 各复现一次 | 一次全绿 CI + 一份 5 场景复现记录 |
| **D7** | 面试题 + 模拟 | 第 6 章 | 27 问随机抽 10，卡壳不超过 3 秒；录一遍 3 分钟项目讲解 | 录音/笔记 + 自测清单全勾 |

> 时间不够就按"3 天/7 天/14 天"裁剪：3 天 = D1+D4+D5（调用面/IO/网络各一手）；14 天 = D1–D4 各拆两半，加一次完整 CI 与故障注入。

### 7.2 每天 30 分钟怎么切

| 时间 | 做什么 |
|---|---|
| 5 min | **先猜**：写下"我认为会发生什么"（几个调用？几次 IO？多少 ms？） |
| 20–35 min | **动手**：跑、看、改**一个**参数再跑（对照实验） |
| 5 min | **落笔**：现象 → 机制 → 数字，三行以内 |

### 7.3 自测清单

**L1 命令层（能不看资料敲出来）**

- [ ] `ss -lntp` / `lsof -i:端口` 找到谁占了端口
- [ ] `df -h` 与 `df -i` 说清"空间满"和"inode 满"的区别
- [ ] `lsof +L1` 解释"删了文件空间不降"
- [ ] `ps -o stat,wchan:24,cmd -p PID` 读出一个进程在等什么
- [ ] `kill -TERM` / `-KILL` / `-STOP` / `-CONT` 各做什么
- [ ] `free -h` 只看 `available`；`vmstat 1` 读出 `si/so/cs/wa`
- [ ] `iostat -x 1` 用 `%util` + `await` 的组合下结论
- [ ] `strace -c` 与 `strace -T -e trace=write,fsync` 各回答什么问题
- [ ] `gdb -p PID -batch -ex 'thread apply all bt'` 抓一份栈
- [ ] `tcpdump -i lo -nn -s0 port N -w /tmp/x.pcap` 抓包并回读

**L2 机制层（能讲清"为什么"）**

- [ ] `write` 成功 ≠ 落盘；`fsync` vs `fdatasync` 的区别与选择
- [ ] 组提交为什么能降 `fsync` 次数，窗口大小的代价
- [ ] 半条记录怎么判断残缺，为什么还要 `fsync` 父目录
- [ ] page cache 与 buffer pool 是两套缓存；`O_DIRECT` 的取舍
- [ ] `TIME_WAIT` 是谁产生的、为什么是 2MSL、解法优先级
- [ ] 半包/粘包与长度前缀，为什么必须有最大帧长
- [ ] `SIGPIPE`/`EPIPE`、`recv=0`、`ECONNRESET` 各代表什么
- [ ] 僵尸/孤儿/`fork`+`exec`/`waitpid(WNOHANG)`
- [ ] 锁内做 IO 的代价，条件变量为什么要带谓词
- [ ] `D` 状态为什么杀不掉，`load` 高但 CPU 不高说明什么

**L3 项目叙述层（能对着代码讲）**

- [ ] 30 秒讲清一次写入的路径：`raftctl --propose` → Raft 多数派 → WAL `fsync` → ACK → apply
- [ ] 指出组提交在哪个文件、窗口多大、怎么用 `strace` 验证生效
- [ ] 说清 `SIGTERM` 收尾链路，以及 `verify_p4.sh` 验证了什么
- [ ] 说清 `kill -9` 后为什么还能追平（Raft + 持久化 + InstallSnapshot）
- [ ] 说清一个慢 follower 会卡住谁（已知债）以及正确改法
- [ ] 说清一次真实排障：现象 → 命令 → 根因 → 修法（用 `accept` 唤不醒那个案例）
- [ ] 说清 metrics 里哪三个最能反映"复制不健康"
- [ ] 说清 Windows 与 Linux 的三处语义差异（`fork`/`SIGPIPE`/`close` vs `shutdown`）

### 7.4 结束标准

不看资料，能在 3 分钟内完成下面任意三条，这门课就算过：

- [ ] 给一个"CPU 100% 但 QPS 掉了"的场景，说出前 5 条命令和判断逻辑
- [ ] 给一个"`df` 显示有空间但写不进去"，说出 3 种可能和验证命令
- [ ] 给一个"进程 kill 不掉"，说出状态含义和下一步
- [ ] 给一个"服务 p99 抖动"，说清怎么排除内核/IO/网络
- [ ] 给一个 core 文件，说出 `gdb` 怎么看崩在哪一行、哪次调用
- [ ] 用本项目的 `strace` 证据说明"批量提交生效了"

> 全过之后，Linux 这一项可以从"最大缺口"改写成简历上的一行：
> **"能在 Linux 上用 `strace`/`gdb`/`iostat` 定位进程、IO、网络三类问题，并做过故障注入与崩溃恢复验证。"**

---

> **维护提示**：本文源材料是只读快照，代码会继续演进。改代码后请优先核对 0.5 节的 6 处偏差，再在**包含 `docs/` 的仓库根目录**（Windows 工作区，或 WSL 里的 `/mnt/c/Users/Administrator/Desktop/bustub-master`）跑
> `python3 scripts/lint_docs.py`（检查相对链接/代码围栏/符号引用）与 `bash scripts/linux/ci.sh --quick`。
