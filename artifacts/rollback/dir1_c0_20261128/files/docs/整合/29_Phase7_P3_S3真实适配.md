# 29 Phase 7 / P3：可选 S3 ObjectStore Adapter（从占位升级为真实适配）

> **性质**：P3 交付说明。把 Phase 6 S6 的"S3 只做编译开关 + 接口占位"升级为**可选的
> 真实网络 Adapter**：默认 OFF 语义与错误文案保持完全不变；`BUSTUB_ENABLE_S3=ON` 时
> 由 CMake 在**配置阶段**二选一真实后端（aws-sdk-cpp 优先，libcurl + 仓库内 SigV4 回退），
> 两者都找不到直接 `FATAL_ERROR`（不静默、不降级为占位）。
>
> **范围**：只改 `s3_object_store.{h,cpp}`、新增 P3 实现文件/测试/脚本/CMake 模块；
> **不改** wire、disk 25 文件、61 条兼容 API、`main.cpp`、`ReplicaBuilder` 公有 API、
> `object_store.h` 端口契约、`MakeObjectStore` 的 s3 fail-fast 行为。默认工厂与
> `ReplicaConfig` 的 s3 校验仍未改动（真实 S3 走显式 `MakeS3ObjectStore`）。
>
> **配套**：[`27_Phase6_S6_S3可选适配.md`](27_Phase6_S6_S3可选适配.md)（Phase 6 占位口径）、
> [`25_Phase6实施计划.md`](25_Phase6实施计划.md) §9.3（S3 skip 策略）、
> 门禁 [`scripts/linux/verify_phase6.sh`](../../scripts/linux/verify_phase6.sh)。

## 0. 结论速览

1. **OFF（默认，仍是无依赖构建）**：`MakeS3ObjectStore("s3://...")` 恒返回 `nullptr` +
   `unsupported:`（含 `BUSTUB_ENABLE_S3=0` 与 external AWS SDK 提示）；不联网、不读凭据；
   默认工厂 `MakeObjectStore` 的 s3 分支行为/文案不变；`object_store_test` 27/27 通过。
2. **ON**：`BUSTUB_ENABLE_S3=ON` 是"真实网络实现"开关：
   - CMake 先 `find_package(AWSSDK COMPONENTS s3)`；成功则编入 **aws-sdk-cpp 后端**；
   - 否则 `find_package(CURL)`；成功则编入 **libcurl + 仓库内 SigV4 后端**；
   - 两者都失败 => 配置阶段 **`FATAL_ERROR`**，明确列出安装指引（退出码非 0）。
   `MakeS3ObjectStore` 返回 `Kind() == "s3"` 的真实 Adapter；构造只做 URI/环境变量**语法**
   校验，不联网、不读取凭据内容。
3. **真实后端能力**：`Put/PutFile/Get/GetFile/Exists/List/Delete`、ListObjectsV2
   **continuation-token 分页**、**指数退避重试**、**连接/请求超时**、**四类错误前缀映射**、
   **凭据链 env → shared credentials/config 文件 → 容器(ECS) → EC2 IMDSv2**、
   `Delete` 幂等、`GetFile` 先写 `.part` 再原子发布并回填 size+CRC32。
4. **e2e 测试**：新增 `s3_object_store_e2e_test` + `scripts/linux/run_s3_e2e_minio.sh`
   （docker 起 MinIO）；无 endpoint/凭据时 5 个用例全部 `GTEST_SKIP`，**绝不伪造通过**。
5. **日志/错误串不含 secret**：凭据只参与本地签名计算；错误串只含 operation/key/HTTP 状态/
   S3 错误码（`test/replica/s3_sigv4_test.cpp` 断言 Authorization 不含 secret，
   e2e 断言错误串不含环境里的 access key/secret）。
6. **失败可恢复**：ON 配置失败后，同一目录以 `-DBUSTUB_ENABLE_S3=OFF` 重新配置、编译、
   跑 `object_store_test`（本环境已验证 27/27）。

## 1. 行为矩阵（P3 之后）

| 编译开关 / 配置 | `MakeObjectStore("s3://...")` | `MakeS3ObjectStore("s3://...")` | 网络 I/O |
|---|---|---|---|
| `BUSTUB_ENABLE_S3=OFF`（默认） | `nullptr` + unsupported（**未改**） | `nullptr` + unsupported（含 `BUSTUB_ENABLE_S3=0`、external AWS SDK 提示） | 无 |
| `ON` + `find_package(AWSSDK COMPONENTS s3)` 成功 | 同上（未改） | 真实 Adapter，`Kind()=="s3"`，后端 `aws-sdk` | 有（首次 I/O） |
| `ON` + 仅 `find_package(CURL)` 成功 | 同上（未改） | 真实 Adapter，`Kind()=="s3"`，后端 `curl` | 有（首次 I/O） |
| `ON` + 两者都找不到 | — | **配置阶段 FATAL_ERROR**（构建不产生） | — |
| 非法/非 s3 URI | 解析错误 | `nullptr` + 解释性 error（不发网络请求） | 无 |

> `MakeObjectStore` 的 s3 分支**保持 Phase 6 fail-fast 语义不变**：真实 S3 必须显式使用
> `MakeS3ObjectStore`（与 `27_...md` §6 "不改默认工厂 s3 行为与错误文案"一致）。

## 2. 交付物

| 文件 | 内容 |
|---|---|
| `src/include/replication/s3_object_store.h` | 工厂 + `IsS3AdapterCompiledIn()` + `S3AdapterBackendKind()/Name()`（运行时镜像，供测试断言构建形态）+ 环境变量/凭据链契约注释 |
| `src/replication/s3_object_store.cpp` | OFF：明确 unsupported（文案不变）；ON：URI/配置校验后分派真实后端；ON 但无后端宏 => 编译期错误 |
| `src/replication/s3_object_store_internal.h` | 内部共享层声明（配置/错误/key 映射/重试/CRC/落盘/时间/凭据文件/后端工厂） |
| `src/replication/s3_object_store_common.cpp` | 共享层实现（纯标准库；OFF 也编译，便于单测） |
| `src/replication/s3_sigv4.h/.cpp` | 自包含 SHA-256/HMAC-SHA-256 + SigV4 签名（不依赖 OpenSSL 头；有 AWS 官方测试向量单测） |
| `src/replication/s3_object_store_aws.cpp` | **首选后端**：aws-sdk-cpp（S3Client；默认凭据链；自管重试/超时/错误分类/分页） |
| `src/replication/s3_object_store_curl.cpp` | **回退后端**：libcurl 传输 + 仓库内 SigV4；凭据链 env/文件/ECS/IMDSv2；分页/重试/超时/错误分类/原子落盘 |
| `build_support/cmake/BustubS3Backend.cmake` | ON 时后端探测：AWSSDK 优先、CURL 回退、否则 FATAL_ERROR（隔离第三方 find_package，默认构建零依赖） |
| `src/replication/CMakeLists.txt` | option 默认 OFF；OFF 不产生第三方依赖；ON 挂后端源文件/宏/include/链接（经 INTERFACE target 传递） |
| `src/CMakeLists.txt` | 把真实后端链接库挂到 `libbustub` 传递依赖（OFF 为空，行为不变） |
| `test/replica/object_store_test.cpp` | S3 工厂测试改为"两种 build 都成立"（OFF unsupported / ON 真实后端，不联网）+ 后端种类测试 |
| `test/replica/s3_sigv4_test.cpp` | SHA-256/HMAC/SigV4 AWS 官方向量 + 请求头结构 + 不泄露 secret |
| `test/replica/s3_internal_test.cpp` | 共享层纯函数单测（编码/key 映射/重试/CRC/落盘/时间/凭据文件） |
| `test/replica/s3_object_store_e2e_test.cpp` | 真实网络 e2e（MinIO/S3 兼容服务；无 endpoint/凭据 => GTEST_SKIP） |
| `scripts/linux/run_s3_e2e_minio.sh` | docker 起 MinIO → 建 bucket → 跑 e2e；无 docker 打印 SKIP（`BUSTUB_S3_E2E_STRICT=1` 时退出 2） |

## 3. CMake 契约

```bash
# 默认（OFF）：不需要任何 SDK，行为与 Phase 6 完全一致
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j16 --target object_store_test

# ON：需要 aws-sdk-cpp（优先）或 libcurl 开发包；都没有会在配置阶段明确失败
cmake -S . -B build-linux -DBUSTUB_ENABLE_S3=ON
```

- **AWSSDK 优先**：`find_package(AWSSDK COMPONENTS s3)` 成功（`AWS::aws-cpp-sdk-s3`
  target 或 `AWSSDK_LINK_LIBRARIES`）即选 `aws-sdk` 后端；编译定义
  `BUSTUB_S3_BACKEND_AWSSDK=1`。
- **CURL 回退**：`find_package(CURL)` 成功即选 `curl` 后端；编译定义
  `BUSTUB_S3_BACKEND_CURL=1`；只需 libcurl 开发包（SHA-256/HMAC 由仓库自带）。
- **都找不到**：`message(FATAL_ERROR ...)`，逐条给出两种后端的安装/`CMAKE_PREFIX_PATH`
  /`AWSSDK_DIR`/`CURL_*` 指引，并明确"不要指望 ON 是占位，取消请用 OFF"（退出码 1）。
- **WSL/Windows PATH 隔离**：探测时不使用 PATH 环境变量（WSL 会继承 Windows 的 PATH，
  可能误用 Windows 版 SDK）；显式 `CMAKE_PREFIX_PATH`/`AWSSDK_DIR`/`CURL_*` 仍生效。
- 后端链接库通过 `bustub_s3_backend_deps`（INTERFACE target）从 replication 目录传给
  `src/CMakeLists.txt`，避免 `CURL::libcurl`/`AWS::*` 这类 IMPORTED target 跨目录可见性
  问题；OFF 时该变量为空。

## 4. 运行时配置（全部环境变量；凭据值不进日志）

| 变量 | 默认 | 说明 |
|---|---|---|
| `BUSTUB_S3_ENDPOINT` / `AWS_ENDPOINT_URL` | 空（AWS 默认 endpoint） | 自定义 endpoint，如 `http://127.0.0.1:9000`；空时按 region 走 AWS 虚拟主机 endpoint |
| `AWS_REGION` / `AWS_DEFAULT_REGION` | `us-east-1` | region |
| `BUSTUB_S3_PATH_STYLE` | 自定义 endpoint 时 1，否则 0 | `1`=path-style（MinIO 惯例），`0`=virtual-hosted |
| `BUSTUB_S3_CONNECT_TIMEOUT_MS` | 3000 | TCP 连接超时 |
| `BUSTUB_S3_REQUEST_TIMEOUT_MS` | 30000 | 单次请求总超时 |
| `BUSTUB_S3_MAX_ATTEMPTS` | 4（1..10） | 含首次尝试的总次数 |
| `BUSTUB_S3_INITIAL_RETRY_DELAY_MS` / `BUSTUB_S3_MAX_RETRY_DELAY_MS` | 100 / 5000 | 指数退避 + 抖动 |
| `BUSTUB_S3_LIST_PAGE_SIZE` | 1000（1..1000） | ListObjectsV2 单页 key 数 |
| `BUSTUB_S3_MAX_GET_BYTES` | 256 MiB | `Get` 整对象上限（防 OOM），超限 io 错误 |
| `BUSTUB_S3_MAX_PUT_FILE_BYTES` | 5 GiB | `PutFile` 单次 PUT 上限（S3 协议上限） |

非法取值（非数字/越界/非法 endpoint/非法布尔）会在 `MakeS3ObjectStore` 构造时返回
`io error: object store s3 config: ...`（显式失败，不静默用默认值）。

**凭据链**（两个后端都只读标准 AWS 位置；顺序一致）：

1. 环境变量 `AWS_ACCESS_KEY_ID` + `AWS_SECRET_ACCESS_KEY`（+ `AWS_SESSION_TOKEN`）；
2. `AWS_SHARED_CREDENTIALS_FILE`（默认 `~/.aws/credentials`）里的 profile
   （`AWS_PROFILE` / `AWS_DEFAULT_PROFILE`，默认 `default`；兼容 `[profile x]` 写法）；
3. `AWS_CONFIG_FILE`（默认 `~/.aws/config`）内联凭据键；
4. 容器凭据：`AWS_CONTAINER_CREDENTIALS_RELATIVE_URI` / `..._FULL_URI`
   （FULL_URI 只允许回环/ECS 链路本地地址，防 SSRF；支持 `AWS_CONTAINER_AUTHORIZATION_TOKEN`）；
5. EC2 IMDSv2（`PUT /latest/api/token` + 角色凭据；`AWS_EC2_METADATA_DISABLED` 可关闭）。

aws-sdk-cpp 后端直接复用 SDK 的 `DefaultAWSCredentialsProviderChain`（覆盖同一组来源）；
curl 后端自实现上述链，并按凭据 `Expiration` 缓存/提前 60s 刷新。

## 5. 实现要点

- **错误分类**（与 `object_store.h` 前缀一致，调用方可用 `ClassifyObjectStoreError`）：
  - `not found: <key>`：仅 `Get/GetFile` 的 404/NoSuchKey；`Exists` 的 404 = 查询成功
    `*exists=false`；`Delete` 的 404/NoSuchBucket 语义见下；
  - `io error: object store s3 <op> <key>: HTTP 403 AccessDenied: ...` 等：鉴权/参数/
    服务端/网络/凭据缺失（含重试次数说明）；
  - `unsupported:`：仅 OFF/占位语义使用（ON 的真实 I/O 不会返回 unsupported）；
  - `checksum mismatch:`：由 CLI 层 `VerifyObjectFileInfo` 使用（`GetFile` 回填 size/CRC32）。
- **重试**：网络错误 + HTTP 408/425/429/5xx，指数退避 + ±25% 抖动，最多
  `BUSTUB_S3_MAX_ATTEMPTS`；每次重试重建请求（`PutFile` 重新打开文件、重新签名），
  不会带半个 body 的请求重放。`Delete`/`Exists`/`Put`/`Get` 均幂等可安全重试。
- **超时**：连接超时与整请求超时分开；curl 用 `CURLOPT_CONNECTTIMEOUT_MS`/
  `CURLOPT_TIMEOUT_MS`；aws-sdk-cpp 用 `connectTimeoutMs`/`requestTimeoutMs`。
- **List 分页**：ListObjectsV2 + `continuation-token` 循环，合并后按 key 升序返回；
  跳过 root prefix 之外的 key、目录占位对象（尾 `/`）与不满足 `ValidateObjectKey` 的 key。
- **原子发布**：`GetFile` 先写 `<dest>.part` → `fflush`+`fsync` → 原子 rename
  （Windows `MoveFileExW(REPLACE_EXISTING|WRITE_THROUGH)`，失败重试 3×10ms）→ fsync 父目录；
  任一失败清理 `.part`，不破坏已有目标文件。`Put` 由 S3 单对象 PUT 的原子性保证。
- **key/prefix**：URI prefix 是命名空间根；S3 请求 key = `root_prefix + '/' + relative_key`；
  List 返回相对 root 的 key（与 LocalObjectStore 语义一致）。S3 路径/query 按 RFC3986 编码。
- **并发**：同实例可多线程调用；每次请求独立 curl handle / 独立 SDK 请求；凭据缓存有锁。
- **不支持（显式记录）**：bucket 创建、Multipart Upload（`PutFile` 单 PUT ≤5 GiB，超限显式
  io 错误）、STS/AssumeRole、对象版本/ACL/生命周期、TLS 校验关闭开关（自定义
  endpoint 用 `http://` 时无 TLS；https 一律校验证书）、presigned URL。

## 6. 测试与验证

### 6.1 单元测试（默认 OFF 构建也跑，无需 SDK/网络）

- `object_store_test`：27/27（OFF：S3 明确 unsupported；ON：真实后端 `Kind()=="s3"`、
  后端名、构造不联网、非法 key 本地拒绝）；
- `s3_sigv4_test`：7/7（SHA-256 NIST 向量、HMAC RFC 4231、AWS 签名密钥派生向量、
  AWS 完整 GET 签名向量 `5d672d79...2b5d7`、Authorization 不含 secret、session token 签名）；
- `s3_internal_test`：13/13（编码/key 映射/List 前缀/重试边界/错误前缀/CRC/原子落盘/
  ISO8601/共享凭据文件 profile 解析）。

### 6.2 e2e（ON + 真实 S3 兼容服务）

```bash
# 方式一：docker MinIO（无 docker 则 SKIP，不伪造通过）
cmake -S . -B build-linux -DBUSTUB_ENABLE_S3=ON
scripts/linux/run_s3_e2e_minio.sh

# 方式二：复用已有服务
BUSTUB_S3_E2E_ENDPOINT=http://127.0.0.1:9000 BUSTUB_S3_E2E_BUCKET=bucket \
AWS_ACCESS_KEY_ID=... AWS_SECRET_ACCESS_KEY=... \
  ./build-linux/test/s3_object_store_e2e_test
```

5 个用例：Put/Get/Exists/Delete 往返（覆盖写、幂等删除、not-found 分类、错误串不含凭据）、
空对象、List 前缀过滤 + 强制 page size=2 的分页、PutFile/GetFile（1.5 MiB，size+CRC 回填）、
URL 编码敏感 key。无 endpoint/凭据时全部 `GTEST_SKIP`（输出 `[ SKIPPED ] 5 tests`，退出码 0）。

### 6.3 本环境验证记录（2026-11-28，WSL Ubuntu / CMake 4.2.3 / g++）

| 检查 | 结果 |
|---|---|
| `build-linux` 默认 OFF 配置 + 编译 | PASS（`BUSTUB_ENABLE_S3:BOOL=OFF`） |
| OFF `object_store_test` | **27/27 PASS** |
| OFF `s3_sigv4_test` / `s3_internal_test` | **7/7 / 13/13 PASS** |
| OFF 构建 e2e 目标并运行（无 endpoint） | 编译 PASS；**5/5 GTEST_SKIP**（不伪造通过） |
| ON 但无 SDK/curl（本机无系统 SDK、无 curl 头） | 配置阶段 **FATAL_ERROR，退出码 1**，输出"requires an S3 client SDK ... Reconfigure with -DBUSTUB_ENABLE_S3=OFF" |
| ON + libcurl 后端（本地提取的 curl 8.18 头 + 系统 libcurl） | 配置 PASS（`using libcurl backend`）；全量 205 targets 编译链接 PASS |
| ON `object_store_test` | **27/27 PASS**（真实后端，`Kind()=="s3"`） |
| ON e2e 无 endpoint/凭据 | **5/5 SKIP** |
| ON e2e 对**严格校验 SigV4**的本地 S3 mock 服务 | **5/5 PASS**（PUT/GET/HEAD/DELETE/LIST 分页/文件往返/编码 key；服务端逐请求验签） |
| ON e2e 错误 secret（负向） | 按预期失败：`io error: ... HTTP 403 SignatureDoesNotMatch: signature mismatch`（证明不是"绿着通过"） |
| ON + aws-sdk-cpp 编译路径 | 以本机 Anaconda 的 **aws-sdk-cpp 1.11.212 头文件** + 最小 `AWSSDKConfig.cmake` 验证：CMake 选择 `aws-sdk` 后端、`s3_object_store_aws.cpp` 在本项目编译单元中编译通过（含 `BUSTUB_S3_BACKEND_AWSSDK` 宏与 SDK include） |
| 失败恢复 | 前述 ON 失败目录改 `-DBUSTUB_ENABLE_S3=OFF` 重新配置/编译/测试：**27/27 PASS** |
| Phase 6 静态门禁 S4（S3 契约） | **PASS**（默认 OFF、unsupported 文案、replication CMakeLists 无 SDK 依赖） |
| Phase 6 静态门禁 S2 | FAIL（**与本 P3 无关**：并行工作区里 `wal_log.h`/`wal_storage.h`/`wal_writer.h` 的 sha256 基线变化；P3 未改这 3 个文件）；A2/A3（61 API）PASS |

## 7. 未验证项 / 残留（必须明确）

1. **aws-sdk-cpp 后端没有在 Linux 上链接/运行过**（本环境没有 Linux 版 aws-sdk-cpp 库）：
   - 尝试过的获取方式：GitHub tarball（经 codeload/代理）中 1.11.692 / 1.9.379 需要
     AWS Common Runtime 子模块（tarball 不含子模块），1.8.186 的 core 又 `find_package(aws-c-event-stream REQUIRED)`；
   - 本机 Anaconda 里有 aws-sdk-cpp 1.11.212，但只有 **Windows DLL/.lib**，无法用于 WSL 链接；
   - 因此只做到"**用真实 1.11.212 头文件 + 本项目编译选项编译通过**"，**运行时语义未验证**。
     风险点：`S3Client` legacy 构造函数、`endpointOverride` 完整 URI（1.11+ 分支）、
     SDK 默认 checksum 行为、错误码到四类前缀的映射。
2. **docker/MinIO e2e 脚本未在本机实际执行**（无 docker）：e2e 的"真实网络"验证是在
   **严格 SigV4 校验的本地 mock S3 服务**上完成的（curl 后端）；脚本逻辑本身只做
   "起容器→建 bucket→跑 gtest"，仍需有 docker 的环境跑一次。
3. **凭据链的 ECS/EC2 IMDSv2 分支未在真实元数据服务上验证**（本机无 IMDS；e2e 用 env 凭据）；
   env/共享凭据文件路径有单测覆盖（文件解析）与 e2e 覆盖（env）。
4. **未实现 Multipart Upload**：`PutFile` 是单次 PUT（上限 5 GiB，超限显式报错）；
   大文件分片上传是明确的后续项。
5. **aws-sdk-cpp 版本兼容**：代码使用 legacy 构造函数（1.8+ 均存在）并在
   `AWS_SDK_VERSION_MAJOR/MINOR >= 1.11` 时对 `endpointOverride` 传完整 URI；1.8–1.10
   的运行时行为未验证（本环境也没有这些版本）。
6. **并发/长稳**：e2e 是单线程顺序用例；同实例并发正确性依赖"每请求独立 handle/请求"
   的设计与凭据缓存锁，但未做压测。

## 8. Secret 处理

- 凭据只出现在内存中的签名计算（`Authorization` 头）与 SDK/curl 内部；
  `Authorization` 头仅在请求对象内使用，不打印、不进错误串、不落盘；
- 错误串只包含 operation、相对 key、HTTP 状态、S3 `<Code>/<Message>`（截断）；
  不含 `Authorization`/access key/secret/session token；
- `GTEST_SKIP` 原因只给**环境变量名**，不含值；
- `scripts/linux/run_s3_e2e_minio.sh` 中的 MinIO 账号是**一次性本机测试凭据**，非真实 secret；
- 单测断言：`SignS3Request` 的 Authorization 不含 secret；e2e 断言错误串不含环境 access/secret key。

## 9. 回滚

改动面可独立回退：删除新增的 P3 文件（`s3_object_store_common.cpp`、`s3_sigv4.*`、
`s3_object_store_aws.cpp`、`s3_object_store_curl.cpp`、`s3_object_store_internal.h`、
`build_support/cmake/BustubS3Backend.cmake`、3 个新测试、e2e 脚本、本文档），
用 `src/CMakeLists.txt` / `src/replication/CMakeLists.txt` 的改动点恢复；`s3_object_store.{h,cpp}`
与 `test/replica/object_store_test.cpp` 回退到 `%TEMP%\p7_p3_backup\` 的备份即可回到
Phase 6 占位口径（备份含 MANIFEST.sha256）。
