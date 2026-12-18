# 在 Linux 上跑这个项目（已完成）

> 只想快速跑起来？看仓库根目录的 [HOW_TO_RUN.md](../../HOW_TO_RUN.md)（配置 → 编译 → 测试 → demo → SQL shell）。

> 状态：**已在本机 WSL2 + Ubuntu 26.04 上编译通过、单测通过、多进程 demo PASS。**
> 环境：WSL 2.7.14 / Ubuntu 26.04.1 LTS / GCC 15.2.0 / CMake 4.2.3 / Ninja 1.13.2 / 16 核。

---

## 一、最终结果

| 项目 | 结果 |
|---|---|
| 全量编译（142 个目标） | ✅ 通过 |
| 复制层单测 `LogReplicationTest` | ✅ **9/9**（含两个 TCP 用例：1.68s / 17.52s） |
| 冒烟单测（BPM / B+Tree / Trie / LRU-K） | ✅ **22/22** |
| 多进程 demo（1 leader + 3 follower） | ✅ **PASS**，70/70 × 3，杀掉 follower 仍提交，重启追平 |
| Windows 侧回归 | ✅ demo 仍 PASS（70/70 × 3） |

---

## 二、为了让它在 Linux 上跑，改了 5 处

### 1. `tools/replication-demo/replication-demo.cpp`：进程编排加 POSIX 分支

| 动作 | Windows | Linux |
|---|---|---|
| 取自身路径 | `GetModuleFileNameA` | `readlink("/proc/self/exe")` |
| 起进程 | `CreateProcessA` | `fork` + `execv` |
| 停进程 | `TerminateProcess` | `kill(SIGTERM)` + `waitpid(WNOHANG)` 轮询 3s，再 `SIGKILL` |
| 守护进程名 | `replicationd.exe` | `replicationd` |

### 2. 子进程 stdio 重定向（Linux 特有坑）

`fork` 出来的子进程默认继承父进程的 stdout。父进程退出后，**管道仍被 3 个 daemon 持有**，导致 `cmd | tail` 永远不返回。
修法：exec 前把子进程的 stdin 接到 `/dev/null`、stdout/stderr 接到 `replicationd-<id>.log`。

### 3. SIGPIPE（Linux 特有坑）

场景 B 杀掉 follower 后，leader 再往这个 socket 写会触发 `SIGPIPE`，**默认动作是终止进程**——demo 直接 `exit_code=141`（128+13）。
修法：
- `tcp_transport.cpp` 的 `SendAll` 用 `send(..., MSG_NOSIGNAL)`，返回 `EPIPE` 而不是信号；
- demo 里再 `signal(SIGPIPE, SIG_IGN)` 兜一层。

### 4. `ReplicaServer::Stop()`：`close()` 唤醒不了 `accept()`

单测卡在 `thread_.join()`。gdb 抓栈发现：3 个 server 线程都在 `inet_csk_accept`，主线程在 `futex`。
原因：Linux 上**关闭监听 fd 不会打断另一个线程里阻塞的 `accept()`**（Windows 的 `closesocket` 会）。
修法：先 `shutdown(listener, SHUT_RDWR)` 再 `close`，accept 立即返回错误，循环看到 `stop_` 就退出。

### 5. `src/include/common/util/string_util.h` 少了 `<cstdint>`

GCC 15 报 `‘uint64_t’ has not been declared`——MinGW 下是别的头文件间接带进来的，Linux 下没有。
修法：显式 `#include <cstdint>`。

---

## 三、怎么用

### 在 WSL 里

```bash
wsl -d Ubuntu
cd ~/bustub
bash scripts/linux/build.sh              # 编译 + 复制层单测 + demo
bash scripts/linux/build.sh --no-test    # 只编译（增量）
bash scripts/linux/run_demo.sh 18301     # 只跑 demo，换端口
```

### 从 Windows 直接调

```powershell
wsl -d Ubuntu -- bash -lc "cd /home/administrator/bustub && bash scripts/linux/build.sh --no-test"
```

### 重建环境（换机器时）

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\windows\enable_wsl.ps1   # 启用功能（需重启）
powershell -ExecutionPolicy Bypass -File .\scripts\windows\after_reboot.ps1 # 装 Ubuntu + 编译
```

> 本机已装好，这两步只在新机器上需要。Ubuntu 是用 `ubuntu.exe install --root` 装的，root 直接可用。

---

## 四、脚本清单

| 脚本 | 作用 |
|---|---|
| `scripts/linux/build.sh` | 环境检查 + cmake/ninja 编译 + ctest + demo |
| `scripts/linux/run_demo.sh` | 只跑 demo（可换端口） |
| `scripts/linux/provision_and_build.sh` | 全新 Ubuntu 上：换镜像源 + 装工具链 + 编译 |
| `scripts/linux/run_smoke.sh` | 冒烟测试（BPM / B+Tree / Trie / LRU-K） |
| `scripts/linux/diag_threads.sh` | 排查挂起：打印线程 wchan 和端口连接 |
| `scripts/linux/backtrace.sh` | 挂起时用 gdb 抓所有线程栈 |
| `scripts/windows/enable_wsl.ps1` | 启用 WSL / VM 平台 |
| `scripts/windows/after_reboot.ps1` | 重启后一键装 Ubuntu + 编译 + 跑测 |
| `scripts/linux/Dockerfile` | 容器方式（可选） |

---

## 五、测试验证怎么讲（这是加分项，不是补丁）

> "项目一开始在 Windows + MinGW 上做，后来我把它移到 Linux 上跑。移的过程里修了五个平台问题：进程创建从 `CreateProcess` 换成 `fork`+`execv`；`SIGPIPE` 会杀掉进程，所以 `send` 带 `MSG_NOSIGNAL`；最麻烦的一个是 `close()` 唤不醒阻塞在 `accept()` 的线程，得先 `shutdown()`——这个是我用 gdb 抓线程栈定位的。"

一句话价值：**"我不仅写了协议，还把它跑在了两个平台上，并知道为什么另一个平台会挂。"**
