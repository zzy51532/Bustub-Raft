# VS Code 调试操作手册（复制层）

> 目标：不敲 gdb 命令也能在 VS Code 里 **F5 启动 → 断点停在函数内部 → 看变量/调用栈 → 单步**。
>
> 仓库已带：
> - [`.vscode/launch.json`](../.vscode/launch.json)：Linux/WSL2 与 Windows 两套启动配置；
> - [`.vscode/tasks.json`](../.vscode/tasks.json)：两个构建任务（F5 前自动执行）。
>
> 已实测：
> - WSL2：gdb 在 `ReplicaServer::StartElection` 命中 `tcp_transport.cpp:1952`；
> - Windows：MinGW gdb 在同一行命中。
>
> 推荐：**WSL2 + Remote - WSL + `build-linux-debug`**，能稳定看到局部变量；
> Windows 原生可用现有 `build`，但 `-O2` 会让部分局部变量显示 `<optimized out>`。

---

## 0. 一页流程图

```text
装扩展 → 打开正确目录 → Ctrl+Shift+B 构建（或直接 F5 自动构建）
  → 选 "Debug replicationd (Linux/WSL2, ...)" → F5
  → Ctrl+P 打开 tcp_transport.cpp → 函数行 F9
  → 另一个终端执行 raftctl --propose k=v
  → 断点命中 → 看 Variables / Call Stack / Watch
  → F10/F11/Shift+F11 单步 → F5 继续
```

---

## 1. 安装扩展与打开目录

### 1.1 必装扩展

| 扩展 | ID | 用途 |
|---|---|---|
| C/C++ | `ms-vscode.cpptools` | cppdbg 调试、断点、变量、调用栈 |
| Remote - WSL（仅 WSL 方案） | `ms-vscode-remote.remote-wsl` | 在 WSL 里打开项目、用 Linux gdb |
| CMake Tools（可选） | `ms-vscode.cmake-tools` | 状态栏选择 build 目录，非必需 |

安装方式：VS Code 左侧扩展图标 → 搜索名称/ID → Install。

### 1.2 打开正确目录

- **Windows 原生**：`File → Open Folder → C:\Users\Administrator\Desktop\bustub-master`
- **WSL2**：
  ```powershell
  wsl.exe
  cd /home/administrator/bustub
  code .
  ```
  或 VS Code 左下角 `><` → `Connect to WSL` → Open Folder `/home/administrator/bustub`。
  确认左下角显示 `WSL: Ubuntu`，终端是 bash（不是 PowerShell）。

> 不要用 Windows VS Code 打开 `\\wsl$\...` 却选 Linux 配置；要么 Remote-WSL，要么 Windows 原生。

---

## 2. 准备带符号的二进制

### 2.1 WSL2（推荐，局部变量完整）

终端（WSL）执行：

```bash
cd /home/administrator/bustub
cmake -S . -B build-linux-debug -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O0 -g -fno-omit-frame-pointer"
cmake --build build-linux-debug --target replicationd raftctl -j"$(nproc)"
file build-linux-debug/bin/replicationd
# 期待：ELF ... with debug_info, not stripped
```

> 不要用 `CMAKE_BUILD_TYPE=Debug`：本仓库 Debug 会强制 `-fsanitize=address` + `-Werror`，
> BusTub 部分告警会导致构建失败。`RelWithDebInfo + -O0 -g` 是实测可用的组合。

### 2.2 Windows 原生

现有 `build/` 是 `RelWithDebInfo`（`-O2 -g`），够断点/调用栈：

```powershell
cmake --build build --target replicationd raftctl -j 8
```

确认 gdb 路径（当前 MinGW 为 32 位 PE）：

```powershell
Test-Path "C:\mingw\gdb-i686\mingw32\bin\gdb.exe"   # True
```

> Windows 想看完整局部变量：用 WSL 方案；或自行把 `build-debug` 配成
> `RelWithDebInfo + -O0 -g`（要复用现有 Ninja/编译器路径）。

### 2.3 或直接让 VS Code 构建

- `Ctrl+Shift+B` → 选择：
  - `build: replicationd (Linux/WSL2 debug)`
  - `build: replicationd (Windows)`
- `launch.json` 已给两套配置加了 `preLaunchTask`，直接 F5 也会先构建。
- 如果 Windows 的 CMake 路径不是 VS 2022 Community，修改 `.vscode/tasks.json` 里的
  `C:/Program Files/Microsoft Visual Studio/2022/Community/.../cmake.exe`。

---

## 3. 第一次 F5：单节点

### 3.1 选择配置

左侧 **Run and Debug**（Ctrl+Shift+D）→ 顶部下拉：

- WSL：`Debug replicationd (Linux/WSL2, build-linux-debug)`
- Windows：`Debug replicationd (Windows, build)`

按 **F5**。

程序参数（已写在 launch.json，单节点）：

```text
--id 0 --port 27000 --peers 0:127.0.0.1:27000
--data-dir ${workspaceFolder}/artifacts/debug/node0/wal
--snapshot-dir ${workspaceFolder}/artifacts/debug/node0/snap
--hard-state ${workspaceFolder}/artifacts/debug/node0/hard_state.bin
--state-machine kv --metrics-port 27001 --log-level warn --idle-ms 0
```

如果端口被占用，改 launch.json 的 `--port/--metrics-port` 和 `--peers` 里的端口。

### 3.2 程序启动后

- 调试工具栏出现（继续/单步/跳出/重启/停止）；
- 程序会打印 `event=listening`、`event=election_win`（`--log-level warn` 时可能看不到 info 日志；
  想看启动日志可改成 `--log-level info`）；
- 单节点会自己当选 leader，并提交 no-op。

### 3.3 让程序真正跑到断点

不要关调试会话。VS Code 里 **Terminal → New Terminal**（WSL 配置下会自动开 WSL 终端），执行：

```bash
build-linux-debug/bin/raftctl --port 27000 --propose k=v
build-linux-debug/bin/raftctl --port 27000 --query k
build-linux-debug/bin/raftctl --port 27000 --snapshot
```

Windows：

```powershell
build\bin\raftctl.exe --port 27000 --propose k=v
```

---

## 4. 打断点（三种方式）

### 4.1 源码行断点（最常用）

1. `Ctrl+P` 输入 `src/replication/tcp_transport.cpp`；
2. 找到函数（可 `Ctrl+F` 搜 `ReplicaServer::Propose`）；
3. 行号左侧点一下（或光标所在行 **F9**）；
4. 红点 = 已设置；空心 = 未绑定（二进制/源码不匹配，见 §9）。

### 4.2 函数断点（不关心行号）

Run and Debug 面板 → **Breakpoints** 区域 → `+` → **Function Breakpoint**，输入：

```text
bustub::replication::ReplicaServer::Propose
```

可一次加多个：

```text
bustub::replication::ReplicaServer::Query
bustub::replication::ReplicaServer::StartElection
bustub::replication::ReplicaServer::ReplicateOnce
bustub::replication::WalWriter::Append
bustub::replication::SnapshotStore::Save
```

### 4.3 条件断点 / 日志点

右键红点 → **Edit Breakpoint**：

- **Expression**（条件）：
  ```text
  this->role_ == 2
  payload == "k=v"
  entry.term == 1
  ```
- **Hit Count**：第 N 次命中才停；
- **Log Message**（日志点，不暂停）：
  ```text
  propose payload={payload} index={reply.index}
  ```
  > 具体表达式名以当前栈帧变量为准；日志点不会中断执行。

### 4.4 从 `--trace-hops` 找行号

先跑：

```bash
python3 scripts/run_project_step_by_step.py --trace-hops --nodes 1 --skip-build
```

看到 `文件:行号` 后，`Ctrl+P` 输入该位置（例如 `src/replication/tcp_transport.cpp:2243`），F9 打断点。

---

## 5. 断点命中后看什么

### 5.1 面板

| 面板 | 用途 |
|---|---|
| **Variables → Locals** | 当前函数局部变量（Windows `-O2` 可能 optimized out） |
| **Variables → this** | 展开看成员：`role_`、`current_term_`、`commit_index_`、`last_applied_`、`lease_expiry_` |
| **Watch** | 手动添加表达式，如 `this->commit_index_`、`entry.payload`、`state.size()` |
| **Call Stack** | 调用链；点帧切换上下文，看上层变量 |
| **Threads** | RaftLoop、worker、IO 线程；切换线程看不同栈 |
| **Breakpoints** | 启用/禁用/删除；红色已绑定、灰色未绑定 |

### 5.2 快捷键

| 操作 | 快捷键 |
|---|---|
| 继续 | `F5` |
| 单步跳过（不进函数） | `F10` |
| 单步进入 | `F11` |
| 跳出当前函数 | `Shift+F11` |
| 重启调试 | `Ctrl+Shift+F5` |
| 停止 | `Shift+F5` |
| 切换断点 | `F9` |
| 打开调试控制台 | `Ctrl+Shift+Y` |

### 5.3 Debug Console（gdb 命令）

在 Debug Console 输入（C++ 扩展通常要加 `-exec`）：

```text
-exec bt
-exec info args
-exec info locals
-exec p this->role_
-exec p this->commit_index_
-exec p entry
-exec info threads
-exec thread apply all bt
-exec p *this
```

也可以直接输入表达式（取决于版本）：

```text
this->current_term_
entry.payload
```

---

## 6. 五个常用调试剧本

### 剧本 A：一条写从 Propose 到 Apply

1. 函数断点：`ReplicaServer::Propose`；
2. 终端执行 `raftctl --propose k=v`；
3. 命中后看：
   ```text
   p this->role_          // 2 = LEADER
   p entry.term
   p entry.lsn
   p entry.payload
   p this->commit_index_
   p this->log_.LastIndex()
   ```
4. `F10` 逐行走到 `wal_writer_->Append`、`ReplicateOnce`、`AdvanceCommitLocked`、`ApplyCommitted`；
5. 在 `ApplyCommitted` 看 `last_applied_` 是否推进到 `commit_index_`；
6. `F5` 继续，终端查询 `--query k` 应能看到值。

### 剧本 B：读为什么走了 lease/ReadIndex 回退

1. 断点 `ReplicaServer::Query`；
2. 终端 `raftctl --query k`；
3. 命中后：
   ```text
   p this->lease_read_enabled_
   p this->lease_term_
   p this->lease_expiry_
   p this->current_term_committed_
   p this->commit_index_
   p this->last_applied_
   ```
4. `F10` 走到 `lease_fast` 分支，看 `p lease_fast`；
5. 如果 `lease_fast=false`，会进入 ReadIndex 心跳轮；`F11` 进入 `ReplicateOnce` 看 `round_acks`。

### 剧本 C：选举/PreVote

1. 断点 `StartElection`、`Vote`；
2. 启动后单节点会自动选举，命中 `StartElection`；
3. 看：
   ```text
   p prevote_term
   p prevotes
   p prevote_quorum
   p votes
   p quorum
   ```
4. `F10` 走两阶段；`Vote` 里看 `p this->voted_for_`、`p this->current_term_`。

### 剧本 D：快照

1. 断点 `ReplicaServer::TakeSnapshot`、`SnapshotStore::Save`；
2. 终端 `raftctl --snapshot`；
3. 看：
   ```text
   p up_to
   p this->last_applied_
   p state.size()
   p this->snapshot_store_->LatestIndex()
   ```
4. `F11` 进入 `Save`，看 `last_index/last_term` 和 tmp→rename。

### 剧本 E：崩溃恢复

1. 先跑一遍写入/快照；
2. 停止调试，再 F5 启动同一数据目录；
3. 断点 `RecoverFromWal`；
4. 看：
   ```text
   p base_index
   p base_term
   p this->commit_index_
   p this->last_applied_
   ```

---

## 7. 多节点调试

单节点已经能看大部分路径。要看 leader 复制/分区/InstallSnapshot，需要 3 节点。

### 7.1 最省事：复制三份配置

在 `.vscode/launch.json` 的 `configurations` 里复制 Linux 配置，改三处：

```json
{
  "name": "Debug replicationd (Linux, node1)",
  "type": "cppdbg",
  "request": "launch",
  "program": "${workspaceFolder}/build-linux-debug/bin/replicationd",
  "args": [
    "--id", "1", "--port", "27001",
    "--peers", "0:127.0.0.1:27000,1:127.0.0.1:27001,2:127.0.0.1:27002",
    "--data-dir", "${workspaceFolder}/artifacts/debug/node1/wal",
    "--snapshot-dir", "${workspaceFolder}/artifacts/debug/node1/snap",
    "--hard-state", "${workspaceFolder}/artifacts/debug/node1/hard_state.bin",
    "--state-machine", "kv", "--metrics-port", "27101",
    "--log-level", "info", "--idle-ms", "0"
  ],
  "cwd": "${workspaceFolder}",
  "MIMode": "gdb",
  "miDebuggerPath": "/usr/bin/gdb"
}
```

node2 同理：`--id 2 --port 27002 --metrics-port 27102 --data-dir .../node2`。
node0 的 `--peers` 也要写成三节点，否则它只认自己。

然后依次启动 node0/1/2（或加 compound，见下）。

### 7.2 Compound：一次 F5 起三个

在 `.vscode/launch.json` 顶层加：

```json
"compounds": [
  {
    "name": "Debug Linux 3-node cluster",
    "configurations": [
      "Debug replicationd (Linux/WSL2, build-linux-debug)",
      "Debug replicationd (Linux, node1)",
      "Debug replicationd (Linux, node2)"
    ]
  }
]
```

> 三个配置都有 `preLaunchTask` 时可能重复构建；可只给 node0 留 `preLaunchTask`，
> 或先手动 `Ctrl+Shift+B` 构建，再启动 compound。

### 7.3 断点只停 leader

三个进程都会命中函数断点。右键断点 → Expression：

```text
this->id_ == 0
```

或按端口/任期：

```text
this->current_term_ == 2
```

### 7.4 附加到已有集群

不想让 VS Code 启动进程，可以：

1. 手动/脚本启动 3 节点；
2. `raftctl --leader` 找到 leader 端口；
3. 找 PID：
   - Linux：`pgrep -af replicationd`
   - Windows：`Get-Process replicationd`
4. VS Code → Run and Debug → 选择 `attach` 配置（或 `gdb -p <pid>`）。

---

## 8. 推荐练习顺序

1. **单节点**：F5 → 断 `StartElection` → `bt`/`p prevotes`；
2. **写路径**：断 `Propose` → 终端 `--propose k=v` → 单步到 `ApplyCommitted`；
3. **读路径**：断 `Query` → 终端 `--query k` → 看 `lease_fast`/`read_index`；
4. **快照**：断 `TakeSnapshot` → 终端 `--snapshot` → 看 `up_to`/`state.size()`；
5. **恢复**：停掉再 F5 → 断 `RecoverFromWal`；
6. **3 节点**：compound 起三个 → 断 `ReplicateOnce` → 看 `round_acks`/`match_index_`。

---

## 9. 常见问题

| 现象 | 原因 | 解决 |
|---|---|---|
| `Unable to start debugging. Unexpected GDB output` | `miDebuggerPath` 错/含空格未引 | 填完整路径；Windows 用 `C:/mingw/gdb-i686/mingw32/bin/gdb.exe` |
| 扩展提示 “Cannot find gdb” | 未装 C/C++ 扩展或 gdb 不在 | 装 `ms-vscode.cpptools`；WSL `sudo apt install gdb` |
| 红点变空心/未绑定 | 二进制不是这次源码构建的 | 重新构建；确认 launch 指向 `build-linux-debug` / `build` |
| 断点命中但行号错位 | 源码改过/二进制旧 | 用函数断点；重新构建 |
| Locals 全是 `<optimized out>` | Windows `-O2` | 用 WSL `build-linux-debug`（`-O0 -g`） |
| 程序启动后立刻退出 | 参数错/目录不可写/端口占用 | 看 Debug Console/Terminal；换端口；检查 `artifacts` 权限 |
| 启动报 “No such file” | CMake 未构建/路径写错 | `Ctrl+Shift+B` 构建；确认 `build*/bin/replicationd` 存在 |
| WSL 里 F5 报 Windows 路径 | 用了 Windows 配置 | Remote-WSL 下选 `Linux/WSL2` 配置 |
| 断点只在 node0 停 | 条件 `this->id_==0` | 按需改条件/禁用 |
| 调试时终端命令卡住 | 单节点程序在调试会话里，`raftctl` 要另开终端 | `Terminal → New Terminal` |

---

## 10. 最小检查清单

- [ ] VS Code 左下角是 `WSL: Ubuntu`（WSL 方案）或打开的是 `bustub-master`（Windows 方案）
- [ ] 已安装 `ms-vscode.cpptools`
- [ ] `build-linux-debug/bin/replicationd` 或 `build/bin/replicationd.exe` 存在
- [ ] `.vscode/launch.json` 中 `miDebuggerPath` 与机器一致
- [ ] `27000/27001` 没被占用
- [ ] 断点打在 `src/replication/tcp_transport.cpp` 的 `ReplicaServer::Propose`
- [ ] 另开终端执行 `raftctl --propose k=v`

---

## 11. 相关文件

- 启动配置：[`.vscode/launch.json`](../.vscode/launch.json)
- 构建任务：[`.vscode/tasks.json`](../.vscode/tasks.json)
- gdb 命令行版：[`调试指南-观察函数内部.md`](调试指南-观察函数内部.md)
- 逐行运行脚本：[`逐行运行项目脚本说明.md`](逐行运行项目脚本说明.md)
