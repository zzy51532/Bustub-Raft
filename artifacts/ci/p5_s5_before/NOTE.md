# P5-S5 回滚点：main.cpp 收缩 + options.{h,cpp}（Phase 5）

> 依据：`docs/整合/22_Phase5实施计划.md` §7 / §9 S5；变更时点 2026-11-28 00:13–00:41（Asia/Shanghai）。
> 本目录只含**回滚所需源码**（pre-S5 状态）；新状态在 `artifacts/ci/p5_s5_acceptance/`。

## 1. 回滚方法

```bash
# 1) 恢复 6 个被改源码（逐文件覆盖；哈希见 SHA256SUMS）
cp artifacts/ci/p5_s5_before/files/main.cpp              tools/bustub-replica/main.cpp
cp artifacts/ci/p5_s5_before/files/CMakeLists.tools.txt  tools/bustub-replica/CMakeLists.txt
cp artifacts/ci/p5_s5_before/files/replica_app.cpp       src/bustub_replica/replica_app.cpp
cp artifacts/ci/p5_s5_before/files/replica_builder.cpp   src/bustub_replica/replica_builder.cpp
cp artifacts/ci/p5_s5_before/files/replica_app.h         src/include/bustub_replica/replica_app.h
cp artifacts/ci/p5_s5_before/files/replica_builder.h     src/include/bustub_replica/replica_builder.h

# 2) 删除 S5 新增文件
rm -f tools/bustub-replica/options.h tools/bustub-replica/options.cpp

# 3) 重配 + 重建（build-linux；不要动 build/）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
ninja -C build-linux -j"$(nproc)" bustub-replica replicationd

# 4) 校验（应回到 pre-S5 树）
sha256sum tools/bustub-replica/main.cpp   # 期望 7814104e…（430 行）
sha256sum tools/bustub-replica/CMakeLists.txt # 期望 0b2731c8…
```

## 2. pre-S5 二进制（golden，供 S5 契约回归）

| 项 | 值 |
|---|---|
| 文件 | `%TEMP%\p5_s5_backup\pkg\p5_pre_s5_bin`（WSL 侧 `/mnt/c/Users/ADMINI~1/AppData/Local/Temp/p5_s5_backup/pkg/p5_pre_s5_bin`） |
| SHA256 | `eb278d1bcb829203db932a0e91d72697d50a1298b5e07720c75ef35dd7294237` |
| 复现 | 用本目录 `files/` 覆盖源码并删除 options.* 后重建，得到同一哈希（本次已验证两次构建一致） |

S5 后二进制：`build-linux/bin/bustub-replica`，SHA256 `b513cd1ee51925fcc87f2fc2a66eb9d37572889e5480f08e4dba3e2cea00be4c`。

## 3. 备注

- 本目录**不含** build 产物（`build/` 全程未触碰；`build-linux/` 为 Linux 构建目录，可重建）。
- `tools/bustub-replica/options.{h,cpp}` 在 pre-S5 树中不存在，回滚时删除即可。
