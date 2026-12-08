# Linux 实操实验（lab）

把三份材料里的命令与场景，在真实 WSL（Ubuntu 26.04）上跑一遍，产出**带真实输出的报告**。

## 跑一次

```powershell
wsl -d Ubuntu -u root -- bash /mnt/c/Users/Administrator/Desktop/bustub-master/scripts/linux/labs/linux_lab.sh /root/linux-lab-report.md
```

或进 WSL 后：

```bash
bash /mnt/c/Users/Administrator/Desktop/bustub-master/scripts/linux/labs/linux_lab.sh ~/linux-lab-report.md
```

> 用 root 是因为 `tcpdump`、`lsof +L1`、`dmesg` 需要权限；普通用户可加 `sudo`。

## 覆盖范围

| 实验段 | 对应材料 |
|---|---|
| 一、文件与目录 | 《10 基本操作》第 1–3 节 |
| 二、权限 | 第 4 节；《44 问》卡 13–17 |
| 三、文本处理（grep/sed/awk + 10 个一行命令） | 第 9 节 |
| 四、磁盘与 inode（含"删了不释放"） | 第 7 节；《44 问》卡 8、9、39 |
| 五、进程与信号（僵尸、STOP、fd） | 第 5 节；《44 问》卡 18–25 |
| 六、性能（load/vmstat/mpstat/pidstat/iostat） | 第 6 节 |
| 七、网络（ss/curl/nc/dig/tcpdump/TIME_WAIT） | 第 8 节；《44 问》卡 33–38 |
| 八、排障 5 场景复现 | 《07 Linux 排障 5 场景》 |
| 九、汇总 | — |

## 故障注入实验（fault_lab.sh）

另一份脚本，故意制造 8 类故障并观察系统反应：

| 实验 | 制造方式 | 观察点 |
|---|---|---|
| 删文件不释放 | `fallocate` + `tail -f` 占住 fd 后 `rm` | `df` 不降、`lsof +L1` 看到 `(deleted)` |
| TERM vs KILL | trap 脚本 + 两种信号 | TERM 能写盘收尾，KILL 不能 |
| 进程 STOP | `kill -STOP` | `STAT=T`、`wchan=do_signal_stop`、gdb 栈在 `nanosleep` |
| fd 耗尽 | `ulimit -n 64` 循环开文件 | 第 53 个失败，`Too many open files` |
| 写失败 | `ulimit -f 1024` 写 4MB | `File size limit exceeded` |
| 网络延迟 | `tc netem delay 100ms` | curl 从 0.0008s → 0.40s（约 4 个 RTT） |
| 丢包 | `tc netem loss 10%` | 20 次请求 19 成功 1 失败、总耗时涨到 4.7s |
| IO 打满 | 两个 `dd` 并发写 2GB | 吞吐 4481 MB/s；WSL 虚拟盘不报 util/await |

```powershell
wsl -d Ubuntu -u root -- bash /mnt/c/Users/Administrator/Desktop/bustub-master/scripts/linux/labs/fault_lab.sh /root/fault-report.md
```

## 报告长什么样

每条 = 标题 + `$ 命令` + 真实输出代码块。最后有"有输出 / 无输出"计数。

示例：

```
### 硬链接与软链接的 inode 对比
$ echo data > .../hard_src; ln .../hard_src .../hard_link; ln -s ...
...hard_src inode=273 links=2 type=regular file
...hard_link inode=273 links=2 type=regular file
...soft_link inode=274 links=1 type=symbolic link
```

## 注意事项

- 实验在 `/tmp/linux-lab/work` 里造数据，结束时删除；报告写到指定路径。
- 会短暂起 `python3 -m http.server`、`yes`、`tcpdump`，结束后统一 `pkill`。
- CPU 打满那项只跑 2 秒，不会影响机器。
- 报告里的用户是 `root`；如果你想看普通用户视角，用 `sudo` 分段跑。
