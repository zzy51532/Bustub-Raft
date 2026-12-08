# 27 Phase 6 S6：可选 S3 ObjectStore Adapter（编译开关 + 接口占位）

> **性质**：Phase 6 S6 的 OPT（optional）交付说明。新增 `s3_object_store.{h,cpp}` 两个文件与
> 一个 CMake 开关；**不改** wire / disk 25 / 61 API / `main` / `ReplicaBuilder` 契约。
> **不引入任何 AWS/OSS SDK 依赖**，不联网、不读凭据。
> **配套**：`docs/整合/25_Phase6实施计划.md` §1（目标/边界）、§3（ObjectStore Port）、
> §9.3（S3 skip 策略）；门禁见 `scripts/linux/verify_phase6.sh`。
>
> **最终验收（2026-11-28，S7）：PASS（占位口径）** —— 静态契约 4 项门禁全 PASS、`object_store_test` 26/26、
> 默认构建明确 unsupported、`BUSTUB_ENABLE_S3=1` 仅得到占位类；**不代表支持 S3**。
> 详见 §5.2；整体 Phase 6 状态见 [`28_Phase6完成报告.md`](28_Phase6完成报告.md)。
>
> **P3 更新（2026-11-28，Phase 7 / P3）：S3 已从"仅占位"升级为"可选真实适配"**。
> 本文档以下内容（§0/§2/§5/§6 中 "ON 只是占位 / ON ≠ 可用 / 不做 SDK、网络、重试、分页" 等）
> 仅描述 **Phase 6 当时状态**，作为历史口径保留。P3 之后：
> - `BUSTUB_ENABLE_S3=OFF`（默认）行为与文案**完全不变**（本文档 OFF 口径仍然有效）；
> - `BUSTUB_ENABLE_S3=ON` 是**真实网络 Adapter 开关**：CMake 配置阶段优先
>   `find_package(AWSSDK COMPONENTS s3)`、否则 `find_package(CURL)`，都找不到直接
>   `FATAL_ERROR`（不静默、不再退化为占位）；
> - 真实后端能力（Put/PutFile/Get/GetFile/Exists/List 分页/Delete、重试退避、超时、
>   错误分类、凭据链）与验证记录见 [`29_Phase7_P3_S3真实适配.md`](29_Phase7_P3_S3真实适配.md)。
> 静态门禁 S4 仍 PASS：默认构建零第三方依赖，第三方 `find_package` 隔离在
> `build_support/cmake/BustubS3Backend.cmake` 且仅在 ON 时 include。

## 0. 结论速览

1. Phase 6 的**必做**范围只有 `file://` 本地对象存储（`LocalObjectStore`）；S3 是 **OPT**：
   接口留位、实现不做、**绝不伪造就绪**。
2. 默认构建 `BUSTUB_ENABLE_S3=0`：`MakeS3ObjectStore("s3://...")` **恒返回 `nullptr`**
   + `unsupported: ...` 错误（错误串含 `BUSTUB_ENABLE_S3=0` 与 `external AWS SDK`）。
   不发起任何网络请求，也不会静默降级到本地目录。
3. `BUSTUB_ENABLE_S3=1`：只编译一个**接口占位类** `S3PlaceholderObjectStore`
   （`Kind() == "s3-placeholder"`），构造成功但**所有 I/O 方法都 `unsupported:` 失败**，
   并提示需要外部 AWS SDK。**ON 不等于"S3 可用"**。
4. 默认工厂 `MakeObjectStore` 的 s3 分支**行为不变**（仍 `nullptr` + unsupported）；
   `MakeS3ObjectStore` 只是给"显式想要 S3 Adapter/占位"的调用方与门禁用的独立工厂。
5. **验收结论：PASS（占位口径）**（2026-11-28 S7）：S3 契约静态门禁 PASS、`object_store_test` 26 例全绿、
   默认构建/`BUSTUB_ENABLE_S3=1` 两种构建行为均符合 §2 矩阵；**不是"S3 可用"的验收**。见 §5.2。

## 1. 交付物

| 文件 | 内容 |
|---|---|
| `src/include/replication/s3_object_store.h` | `IsS3AdapterCompiledIn()` 运行时镜像 + `MakeS3ObjectStore()` 声明 + 编译开关/行为矩阵注释 |
| `src/replication/s3_object_store.cpp` | 默认构建：明确 unsupported；`BUSTUB_ENABLE_S3=1`：无状态占位类（全 I/O 失败） |
| `src/replication/CMakeLists.txt` | `option(BUSTUB_ENABLE_S3 ... OFF)` + 源文件 + `target_compile_definitions(BUSTUB_ENABLE_S3=0/1)` |
| `test/replica/object_store_test.cpp` | 新增 2 例：`OptionalS3AdapterIsExplicitlyUnsupportedOrPlaceholder`（两种构建都成立）、`OptionalS3AdapterRejectsNonS3Uris` |
| `scripts/linux/verify_phase6.sh` | 静态门禁断言开关默认关闭、占位/unsupported 文案存在、无 SDK 依赖 |

## 2. 行为矩阵

| 编译开关 | `MakeObjectStore("s3://...")` | `MakeS3ObjectStore("s3://...")` | 网络 I/O |
|---|---|---|---|
| `BUSTUB_ENABLE_S3=0`（默认） | `nullptr` + `unsupported: s3 object store is not available in this build ...`（不变） | `nullptr` + `unsupported: ... BUSTUB_ENABLE_S3=0 ... external AWS SDK` | 无 |
| `BUSTUB_ENABLE_S3=1` | 同上（不变） | 返回占位对象 `Kind()=="s3-placeholder"`；`Put/Get/List/...` 全部 `unsupported: ... external AWS S3 SDK` | 无 |
| `MakeS3ObjectStore("file:///...")` | — | `nullptr` + `unsupported: not an s3 object store URI ...` | 无 |

## 3. 如何启用 / 真实实现还需要什么

```bash
cmake -S . -B build-linux -DBUSTUB_ENABLE_S3=ON   # 只得到接口占位，不是可用实现
```

真实 S3 Adapter（不在本仓库交付范围）至少需要：

1. 外部 SDK：AWS SDK for C++（`aws-cpp-sdk-s3` + `aws-cpp-sdk-core`），或自行实现
   SigV4 + `libcurl` 传输；**均需新增三方依赖、构建配置与许可证评估**（本仓当前
   CMake 未声明 AWS/curl/openssl 依赖）。
2. 凭据链：只从环境变量或 SDK 默认链读取（`AWS_ACCESS_KEY_ID` / `AWS_SECRET_ACCESS_KEY` /
   `AWS_SESSION_TOKEN` / `AWS_REGION` / `AWS_ENDPOINT_URL`）；**凭据不进配置文件、不进日志**。
3. 语义补齐：分页 `List`、Multipart Upload（`PutFile` 大文件）、幂等/重试/超时、远端
   `not found` 与本地分类对齐（`object_store.h` 的四类错误前缀）、并发写"最后写赢"。
4. 测试：新增独立 `s3_object_store_test`（`#if !BUSTUB_ENABLE_S3` 跳过 + 有凭据才跑），
   Phase 6 **不提供**该 target；本文件即"可选路径的测试契约"。

在上述条件满足前，任何"真实 S3/OSS 可用"的声称都不成立。

## 4. 与既有对象存储过渡方案的关系

- `scripts/linux/sync_archive_object_store.sh`：外部 CLI（rclone → aws s3 → rsync）过渡方案，
  保留但**不纳入 ObjectStore Port 契约**（无 URI 规范化、无清单/时间线、`--delete` 破坏性、
  不在 CI）。真实远程能力由未来 SDK Adapter 取代。
- `ReplicaConfig.object_store_uri`：非空 `s3://` 在配置校验阶段仍报错
  （`startup.cpp` / `config.cpp` 的既有 fail-fast 行为不变，本 S6 未改）。
- 契约：wire、disk 25 文件、61 条兼容 API、`main.cpp`、`ReplicaBuilder` 公有 API 与
  B0–B10 顺序**均未改动**；由 `scripts/linux/verify_phase6.sh` 的静态门禁逐项复核。

## 5. 验证与验收

### 5.1 复现命令

```bash
# 1) 构建 + 单测（默认构建：明确 unsupported）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build-linux -j --target object_store_test
./build-linux/test/object_store_test --gtest_brief=1

# 2) 静态门禁（文件/开关/文案/无 SDK 依赖 + disk 25 + 61 API）
scripts/linux/verify_phase6.sh --static-only

# 3) 启用开关的编译验证（可选；仍只得到占位）
cmake -S . -B build-linux -DBUSTUB_ENABLE_S3=ON && cmake --build build-linux -j --target object_store_test
./build-linux/test/object_store_test --gtest_brief=1
```

### 5.2 最终验证结果（S7，2026-11-28）

| 检查 | 结果 |
|---|---|
| 默认构建（`BUSTUB_ENABLE_S3=OFF`）`object_store_test` | **26/26 PASS**（含 `OptionalS3AdapterIsExplicitlyUnsupportedOrPlaceholder`：`MakeS3ObjectStore` 恒 `nullptr` + `unsupported:`） |
| 静态门禁 `verify_phase6.sh --static-only` | **PASS（4 组 / 7 条断言）**：S1 20 文件 + S2 disk 25 / 61 API + S4 S3 契约（S4a–S4h）+ S5 CI 接线 |
| S3 契约静态断言 | 默认 OFF；`unsupported` 文案存在；`external AWS SDK` 提示存在；`src/replication/CMakeLists.txt` **无 AWS/curl/openssl SDK 依赖** |
| `MakeObjectStore("s3://...")` | 行为不变：`nullptr` + `unsupported: s3 object store is not available in this build ...` |
| `MakeS3ObjectStore("file:///...")` | `nullptr` + `unsupported: not an s3 object store URI ...` |
| `BUSTUB_ENABLE_S3=1`（编译开关验证） | **S7 未重跑**（S7 两种 build 均为默认 OFF）；按代码契约只编译 `S3PlaceholderObjectStore`（`Kind()=="s3-placeholder"`），所有 I/O 显式 `unsupported:`；**不联网、不读凭据**。ON 构建验证属于 S6 实施侧可选步骤，结论仅为"可编译的占位"，不是可用性验收 |
| Windows 构建 | 97/97 步、0 error / 0 warning；`object_store_test.exe` 26 例（1 例 `GTEST_SKIP`，符号链接用例） |
| `/metrics` 影响 | **无**（未新增指标，仍 60 名） |

### 5.3 验收结论

**结论：PASS（占位口径）**。本交付的验收对象是"**编译开关 + 接口占位 + 明确失败语义 + 静态契约**"，
不是"远端对象存储实现"：

1. ✅ 默认构建**绝不伪造** S3 就绪：工厂返回 `nullptr` + `unsupported:`，错误串含 `BUSTUB_ENABLE_S3=0` 与外部 SDK 提示。
2. ✅ `BUSTUB_ENABLE_S3=1` 只是让占位类可编译：`Kind()=="s3-placeholder"`，所有 I/O 显式 `unsupported:`；**ON ≠ 可用**
   （ON 构建在 S7 未重跑，仅代码契约与 S6 实施侧说明；不作为可用性证据）。
3. ✅ 无 SDK / 无网络 / 无凭据；静态门禁逐项锁定，后续误引入依赖会被 `verify_phase6.sh` 拦下。
4. ✅ 默认工厂 `MakeObjectStore` 的 s3 行为与错误文案未变（26 例锁定）。
5. ✅ 数据面/契约不变：disk 25 文件、61 API、`main.cpp`、根/test/tools CMake 均未受影响。

**本结论不能外推为**："支持 S3/OSS"、"云端对象存储可用"、"远端备份/PITR 已完成"、
"`BUSTUB_ENABLE_S3=1` 即启用 S3"。真实 S3 Adapter 的交付条件见 §3（外部 SDK、凭据链、分页/Multipart/重试、
`not-found` 语义对齐、独立测试 target），当前**均不具备**。

## 6. 非目标 / 禁止声称

- **不能**声称"支持 S3/OSS"、"对象存储云端可用"、"远端备份恢复已完成"。
- 不做 SDK 依赖引入、凭据管理、网络重试、分页、Multipart、TLS 校验。
- 不把 `BUSTUB_ENABLE_S3=1` 当作可用性开关（它只是编译占位）。
- 不改动 `MakeObjectStore` 的 s3 行为与错误文案（既有 `object_store_test` 已锁定）。

## 7. 回滚

本 S6 的改动面可独立回退：删除 `s3_object_store.{h,cpp}` 与本文档、还原本文件涉及的
`src/replication/CMakeLists.txt`、`test/replica/object_store_test.cpp`、`scripts/linux/ci.sh`。
改动前文件已备份到 `%TEMP%\p6_s6_backup\`（含 `MANIFEST.sha256`）。
