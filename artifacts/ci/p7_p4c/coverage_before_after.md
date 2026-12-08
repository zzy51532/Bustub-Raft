# P4c 覆盖率前后对比（WSL build-cov，lcov 2.0 / gcov 15，RelWithDebInfo --coverage）

> 生成：2026-11-28（Asia/Shanghai）。数据文件：`logs_base50/summary.txt`、`logs_base50/*.info`、
> `base50_analysis.txt`（前）、`withp7_analysis2.txt`（后）、`final_*.info`（全量 CI coverage 阶段）。

## 1. 口径说明

| 口径 | 定义 | 历史基线 |
|---|---|---|
| A. `src/replication` | `lcov --extract src/replication/*` | Phase 5 = 83.7%（4625/5527）；Phase 6 = 81.2%（6391/7875） |
| B. `src/bustub_replica` | `lcov --extract src/bustub_replica/*` | Phase 6 补充统计 = 69.8%（1432/2052） |
| C. A+B 合并 | `lcov -a` | 仅报告（Phase 5/6 未作为门禁口径） |
| D. 新增文件 | P6/P7 新增 8 个源文件（不含 P3 S3 后端共享层） | P4c 新设门禁 ≥80% |

D 的文件清单：`object_store.cpp`、`local_object_store.cpp`、`s3_object_store.cpp`、
`snapshot_archiver.cpp`、`wal_archive.cpp`、`wal_timeline.cpp`、`archive_coordinator.cpp`、
`replica_archive_service.cpp`。

## 2. 前：P4c 开始时的现状（ci.sh 既有 50 target，未含 P7 新增测试）

| 口径 | 行覆盖 | 函数 | 分支 |
|---|---|---|---|
| A `src/replication` | **78.7%（6570/8350）** | 90.6%（552/609） | 45.0%（5747/12784） |
| B `src/bustub_replica` | **62.0%（1776/2866）** | 80.7%（163/202） | 32.7%（1435/4390） |
| C 合并 | **74.4%（8346/11216）** | 88.2%（715/811） | 41.8%（7182/17174） |

> 注：50-target 基线下 P7 新增的 `wal_timeline.cpp`（25.3%）、`archive_coordinator.cpp`（36.0%）
> 及 `s3_object_store_common/s3_sigv4`（未链接、不计入）把 A/B 拉低；`src/bustub_replica` 中
> `archive_coordinator.cpp`（新增 722 行可覆盖行）只被 `replica_app` 间接触达。

## 3. 中：只把 P7 新增测试接入 TARGETS（未补新用例）

| 口径 | 行覆盖 | 分支 |
|---|---|---|
| A | 80.7%（7284/9030） | 46.2%（6327/13682） |
| B | 72.9%（2088/2866） | 39.1%（1718/4390） |
| C | 78.8%（9372/11896） | 44.5%（8045/18072） |
| `tools/bustub-pitr`（附加报告） | 83.2%（1071/1288） | 44.1%（1339/3036） |

## 4. 后：P4c 补 33 个错误路径用例 + PITR 2 例后

| 口径 | 行覆盖 | 函数 | 分支 |
|---|---|---|---|
| A `src/replication` | **84.9%（7662/9030）** ✅ ≥83.7% | 93.5%（621/664） | **51.3%（7013/13682）** |
| B `src/bustub_replica` | **76.4%（2190/2866）** | 91.1%（184/202） | **43.1%（1890/4390）** |
| C 合并（报告值） | **82.8%（9852/11896）** | 93.0%（805/866） | **49.3%（8903/18072）** |
| D 新增文件（门禁） | **90.50%（3210/3547）** ✅ ≥80% | — | — |
| `tools/bustub-pitr`（附加报告） | 83.2%（1071/1288） | 97.1%（66/68） | 44.1%（1339/3036） |

相对「中」的增量：A 行 **+378**、分支命中 **+686**（46.2%→51.3%，+5.1 pt）；
B 行 **+102**；C 行 **+480**、分支 **+858**（44.5%→49.3%，+4.8 pt）。

## 5. 新增模块逐文件（前 → 后）

| 文件 | 前（50-target 基线） | 中（P7 测试接入） | 后（P4c） |
|---|---|---|---|
| `local_object_store.cpp` | 68.2%（349/512） | 68.75%（352/512） | **80.66%（413/512）** |
| `snapshot_archiver.cpp` | 70.3%（516/734） | 70.30%（516/734） | **86.24%（633/734）** |
| `wal_archive.cpp` | 76.4%（591/774） | 76.61%（593/774） | **94.32%（730/774）** |
| `wal_timeline.cpp` | 25.3%（82/324） | 83.02%（269/324） | **95.99%（311/324）** |
| `archive_coordinator.cpp` | 36.0%（260/722） | 79.09%（571/722） | **90.72%（655/722）** |
| `object_store.cpp` | 90.6%（270/298） | 90.60%（270/298） | **96.98%（289/298）** |
| `s3_object_store.cpp` | 100%（20/20） | 100%（20/20） | 100%（20/20） |
| `replica_archive_service.cpp` | 85.9%（140/163） | 86.50%（141/163） | **97.55%（159/163）** |
| `s3_object_store_common.cpp`（P3，不计入门禁 D） | —（未链接） | 59.01%（275/466） | 59.01%（275/466） |
| `s3_sigv4.cpp`（P3，不计入门禁 D） | —（未链接） | 94.26%（197/209） | 94.26%（197/209） |

## 6. 现状（前）低覆盖文件 & 未覆盖分支（40 文件口径，按行覆盖升序）

| 排名 | 文件 | 行覆盖（前） | 未覆盖行 | 含未取分支的行 |
|---|---|---|---|---|
| 1 | `wal_timeline.cpp` | 25.3% | 242 | 130 |
| 2 | `archive_coordinator.cpp` | 36.0% | 462 | 288 |
| 3 | `sql_replica_service.cpp` | 42.1% | 153 | 132 |
| 4 | `sql_state_machine.cpp` | 61.8% | 249 | 220 |
| 5 | `fault_injection.cpp` | 64.1% | 14 | 11 |
| 6 | `wal_writer.cpp` | 64.7% | 100 | 98 |
| 7 | `local_object_store.cpp` | 68.2% | 163 | 174 |
| 8 | `snapshot_file.cpp` | 69.7% | 27 | 28 |
| 9 | `replica_app.cpp` | 70.3% | 83 | 81 |
| 10 | `snapshot_archiver.cpp` | 70.3% | 218 | 272 |
| 11 | `hard_state.cpp` | 75.0% | 9 | 6 |
| 12 | `wal_archive.cpp` | 76.4% | 183 | 216 |
| 13 | `snapshot_store.cpp` | 77.0% | 78 | 192 |
| 14 | `wal_file.cpp` | 78.7% | 29 | 45 |
| 15 | `wal_log.cpp` | 80.4% | 75 | 167 |

> P4c 按任务清单集中补 P6/P7 新代码：`object_store → local_object_store →
> snapshot_archiver → wal_archive → wal_timeline → replica_archive_service →
> archive_coordinator → pitr`；旧文件（sql_*、raft_*、tcp_transport 等）不在本次范围。
