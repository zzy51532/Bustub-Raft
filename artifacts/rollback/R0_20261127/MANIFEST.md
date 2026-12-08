# R0 回滚基线 MANIFEST — R0_20261127

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `R0_20261127` |
| 创建时间 | 2026-11-27 00:21（Asia/Shanghai，CST +0800） |
| 仓库根目录 | `C:\Users\Administrator\Desktop\bustub-master`（WSL 视角 `/mnt/c/Users/Administrator/Desktop/bustub-master`；Git Bash 视角 `/c/Users/Administrator/Desktop/bustub-master`） |
| 基线目录 | `artifacts/rollback/R0_20261127/` |
| 用途 | 改造前只读快照 / 回滚点 R0：覆盖复制层（replication）关键路径——TCP 传输、Raft 节点与状态、快照服务、状态机宿主，以及 replication 构建清单和 Linux CI 脚本。后续若改造导致构建或回归测试失败，可按本文档恢复这 11 个文件。 |
| 文件数 | 11 个源文件副本 + 本 MANIFEST（共 12 个文件） |
| 目录结构 | 镜像仓库相对路径（如 `src/include/replication/tcp_transport.h`），恢复时按相同相对路径复制回仓库根即可。 |
| 校验结果 | 11/11 副本与源文件逐字节一致（SHA256 全部匹配，`cp -p` 保留 mtime）。 |

### 约束与状态说明

- **只读快照**：创建过程未修改任何源码、构建配置或 `build/`；仅从源文件复制。
- **无 git 仓库**：`git rev-parse` 报 `not a git repository`，按要求**未执行 `git init`**，回滚完全依赖本目录副本。
- **未包含构建产物**：基线不含 `build/`（Windows）与 `build-linux/`（WSL）；恢复后需重新构建，见第 4 节。
- **路径说明**：任务清单中写作 `src/replication/tcp_transport.h` 等，实际头文件位于 `src/include/replication/`，基线按真实路径保存（其余 `.cpp`、`CMakeLists.txt`、`ci.sh` 路径与清单一致）。
- **artifacts 约定例外**：`artifacts/README.md` 约定 artifacts 不放源码；本目录是按任务要求建立的回滚基线，属显式例外，清理演示产物时勿删除。

## 2. 文件清单与 SHA256

基线内路径 = `artifacts/rollback/R0_20261127/` + 下表“仓库相对路径”。

| # | 仓库相对路径（= 基线内相对路径） | 字节数 | SHA256 |
|---|---|---|---|
| 1 | `src/include/replication/tcp_transport.h` | 26864 | `a9f5256a84206f70c3cf317820aa85a217a3164c73e0bac75742afedddeae15c` |
| 2 | `src/include/replication/raft_node.h` | 7383 | `fa87a9a24487e837eecf28c973ad50f3505821daabb6183976a6cba0e80a90ac` |
| 3 | `src/include/replication/raft_state.h` | 2950 | `54f61c16afc447e34ec0c3d89e1e69e94d4212a52e6454d4e0a33ca0048e68f0` |
| 4 | `src/include/replication/snapshot_service.h` | 3594 | `ae132f3edb8478245377c0473012a1f6f51e180ebf8a53d87885905362a6b98b` |
| 5 | `src/include/replication/state_machine_host.h` | 1442 | `33c0b463ed4af7a6ee6a33e511d442f5a0c27f68b9a42cb47866dca39fa9b8b1` |
| 6 | `src/replication/tcp_transport.cpp` | 126243 | `3b89d2597e7e2f8839a46bd107099aaa3a9ac2810ab491a73ccdcaac40bd1c53` |
| 7 | `src/replication/raft_node.cpp` | 4848 | `7945c25447001c0bfed01941e0c6c4910243f73078835ddaec485f7e019f44d6` |
| 8 | `src/replication/snapshot_service.cpp` | 12779 | `20bb925e626e28794e7e4da17070b58937cfe1b0516639705f3c4155730e2572` |
| 9 | `src/replication/state_machine_host.cpp` | 1811 | `22eae658f0891f68d7049dcc019d5240fea06f4c46d6332e723b456a7651c818` |
| 10 | `src/replication/CMakeLists.txt` | 474 | `61d73da7c7cb4e46ac10404d4b0371a0be6a39ae85c910c6917b52d54e03a79d` |
| 11 | `scripts/linux/ci.sh` | 9257 | `0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051` |

## 3. 如何恢复（Windows 侧）

### 3.1 全部恢复（推荐）

PowerShell（在仓库根目录）：

```powershell
cd C:\Users\Administrator\Desktop\bustub-master
Copy-Item -Recurse -Force artifacts\rollback\R0_20261127\src\* src\
Copy-Item -Recurse -Force artifacts\rollback\R0_20261127\scripts\* scripts\
```

Git Bash / WSL bash（等价写法）：

```bash
cd /c/Users/Administrator/Desktop/bustub-master      # WSL 下用 /mnt/c/Users/Administrator/Desktop/bustub-master
cp -a artifacts/rollback/R0_20261127/src/. src/
cp -a artifacts/rollback/R0_20261127/scripts/. scripts/
```

### 3.2 恢复单个文件

```bash
cp -a artifacts/rollback/R0_20261127/src/replication/raft_node.cpp src/replication/raft_node.cpp
```

### 3.3 恢复后校验（在仓库根目录执行，期望 11 行全部 `OK`）

```bash
sha256sum -c <<'EOF'
a9f5256a84206f70c3cf317820aa85a217a3164c73e0bac75742afedddeae15c  src/include/replication/tcp_transport.h
fa87a9a24487e837eecf28c973ad50f3505821daabb6183976a6cba0e80a90ac  src/include/replication/raft_node.h
54f61c16afc447e34ec0c3d89e1e69e94d4212a52e6454d4e0a33ca0048e68f0  src/include/replication/raft_state.h
ae132f3edb8478245377c0473012a1f6f51e180ebf8a53d87885905362a6b98b  src/include/replication/snapshot_service.h
33c0b463ed4af7a6ee6a33e511d442f5a0c27f68b9a42cb47866dca39fa9b8b1  src/include/replication/state_machine_host.h
3b89d2597e7e2f8839a46bd107099aaa3a9ac2810ab491a73ccdcaac40bd1c53  src/replication/tcp_transport.cpp
7945c25447001c0bfed01941e0c6c4910243f73078835ddaec485f7e019f44d6  src/replication/raft_node.cpp
20bb925e626e28794e7e4da17070b58937cfe1b0516639705f3c4155730e2572  src/replication/snapshot_service.cpp
22eae658f0891f68d7049dcc019d5240fea06f4c46d6332e723b456a7651c818  src/replication/state_machine_host.cpp
61d73da7c7cb4e46ac10404d4b0371a0be6a39ae85c910c6917b52d54e03a79d  src/replication/CMakeLists.txt
0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051  scripts/linux/ci.sh
EOF
```

## 4. 同步 WSL 并重建 build-linux

WSL 侧源码副本位于 `/home/administrator/bustub`（Ubuntu 发行版），其构建目录为 `build-linux/`。**基线创建时已核对：WSL 副本中这 11 个文件的 SHA256 与 Windows 侧完全一致。** 因此恢复 Windows 源码后，需要把源码同步过去再重新构建（否则 `build-linux/` 里的二进制定格在旧代码上）。

### 4.1 同步源码到 WSL

仓库自带同步脚本（增量同步 `src test tools scripts CMakeLists.txt` 到 `/home/administrator/bustub`）：

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\windows\sync_to_wsl.ps1
```

### 4.2 重新构建 build-linux

```powershell
wsl -d Ubuntu -u administrator -- bash -lc "cd /home/administrator/bustub && bash scripts/linux/build.sh --no-test"
```

仅需增量构建时：

```powershell
wsl -d Ubuntu -u administrator -- bash -lc "cd /home/administrator/bustub && cmake --build build-linux -j$(nproc)"
```

### 4.3 可选：核对 WSL 侧文件

```powershell
wsl -d Ubuntu -u administrator -- bash -lc "cd /home/administrator/bustub && sha256sum src/include/replication/tcp_transport.h src/include/replication/raft_node.h src/include/replication/raft_state.h src/include/replication/snapshot_service.h src/include/replication/state_machine_host.h src/replication/tcp_transport.cpp src/replication/raft_node.cpp src/replication/snapshot_service.cpp src/replication/state_machine_host.cpp src/replication/CMakeLists.txt scripts/linux/ci.sh"
```

### 4.4 Windows 侧构建（如需要）

恢复后重建 Windows 构建目录（`build/` 未在基线范围内）：

```powershell
cd C:\Users\Administrator\Desktop\bustub-master
cmake --build build -j 8
```

---

基线创建方式：`cp -p` 按原相对路径复制 11 个文件；复制前后逐文件比对 SHA256，全部一致。本 MANIFEST 由基线创建者于 2026-11-27 编写，请勿在恢复前删除或修改基线文件。
