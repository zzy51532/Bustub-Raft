# P3 (S3 可选真实适配) 验证证据

本目录是 Phase 7 / P3 的验证日志（生成时间：2026-11-28，WSL Ubuntu，CMake 4.2.3，g++，
无 docker / 无系统 AWS SDK / 无系统 curl 开发包）。复现命令见
[`docs/整合/29_Phase7_P3_S3真实适配.md`](../../../docs/整合/29_Phase7_P3_S3真实适配.md)。

## 结论摘要

| 检查 | 结果 | 日志 |
|---|---|---|
| 默认 `build-linux`（BUSTUB_ENABLE_S3=OFF）配置 | PASS | `off_configure.log` |
| OFF 构建 `object_store_test` + 3 个 S3 测试目标 | PASS | `off_build.log` |
| OFF `object_store_test` | **27/27 PASS** | `off_object_store_test.log` |
| OFF `s3_sigv4_test` / `s3_internal_test` | **7/7 / 13/13 PASS** | `off_sigv4_test.log` / `off_internal_test.log` |
| OFF e2e（无 endpoint/凭据） | **5/5 GTEST_SKIP**（不伪造通过） | `off_e2e_skip.log` |
| ON 但无 SDK/curl | 配置阶段 **FATAL_ERROR，退出码 1**，提示需要 SDK 并可回退 OFF | `on_missing_final.log` |
| ON + libcurl 后端（本地提取 curl 8.18 头 + 系统 libcurl） | 配置/全量编译 PASS | `on_curl_configure.log` / `on_curl_build.log` |
| ON `object_store_test` | **27/27 PASS**（真实后端 `Kind()=="s3"`） | `on_object_store_test.log` |
| ON e2e 无 endpoint/凭据 | **5/5 GTEST_SKIP** | `e2e_skip.log` |
| ON e2e 对严格 SigV4 校验的本地 S3 mock | **5/5 PASS** | `e2e_mock.log` |
| 负向：错误 secret 必然失败（HTTP 403 SignatureDoesNotMatch） | 按预期非 0 | `e2e_wrong_secret.log` |
| ON + aws-sdk-cpp 1.11.212 头文件编译路径（本机 Anaconda SDK，仅头） | 配置选 AWSSDK 后端 + `s3_object_store_aws.cpp` 编译 PASS | `on_aws_configure.log` / `on_aws_build.log` |
| 失败恢复：ON 失败目录改 OFF 后配置/编译/测试 | **27/27 PASS** | `recovery_off_*.log` |
| Phase 6 静态门禁（S1/S2/A2/A3/S4/S5） | S4 等 PASS；S2/C1 因并行工作区 `wal_*.h` 基线变化 FAIL（**非 P3 改动**） | `phase6_static_gate_final.log` |

## 说明 / 残留

- `verification_only_s3_mock_server.py`：**仅用于本环境验证**的严格 SigV4 S3 mock（无 docker 时
  替代 MinIO 跑 e2e）；不属于产品代码，也不替代 `scripts/linux/run_s3_e2e_minio.sh`
  （有 docker 的环境应跑 MinIO 脚本）。
- aws-sdk-cpp 后端**未在 Linux 链接/运行**（本机只有 Windows 版 Anaconda SDK）；
  仅用真实 1.11.212 头文件完成了项目内编译验证。详见文档 §7。
- 本机无 docker，MinIO e2e 脚本未实际执行；curl 后端的真实网络行为用严格验签 mock 验证。
