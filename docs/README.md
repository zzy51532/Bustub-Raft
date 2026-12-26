# 文档索引（docs/）

> 技术文档入口。项目总览与构建说明见根 [`README.md`](../README.md)。

## 1. 代码阅读

1. [`全项目代码阅读顺序-BusTub核心+复制层.md`](全项目代码阅读顺序-BusTub核心+复制层.md)——整仓阅读总纲；
2. [`代码阅读顺序-从零复盘.md`](代码阅读顺序-从零复盘.md)——复制层分册；
3. [`代码文件导读-功能串联.md`](代码文件导读-功能串联.md)——按文件查调用关系；
4. [`时序图-Raft操作代码级.md`](时序图-Raft操作代码级.md) / [`时序图-Raft操作代码级-渲染版.md`](时序图-Raft操作代码级-渲染版.md)——函数级时序；
5. [`代码阅读地图.md`](代码阅读地图.md)——按数据流的 10 分钟读法，§0 有 P1 拆分后的"旧文件 → 新文件"去向表。

> **行号口径**：2026-12-02 P1 已把 `tcp_transport.cpp`（2,777→793）与 `raft_node.cpp`（2,167→421）
> 拆成职责文件（`wire_codec.cpp` / `replica_server*.cpp` / `raft_*.cpp`）。`docs/整合/11–31`、
> `docs/bustub-replication-p0-p5-guide-zh.md` 等历史文档的行号/文件名保留写作时点快照，按旧行号找不到时
> 以 [`代码阅读地图.md`](代码阅读地图.md) §0 去向表为准；拆分过程见
> [`整合/50_P1代码拆分完成报告.md`](整合/50_P1代码拆分完成报告.md)、
> [`整合/51_P2完成报告.md`](整合/51_P2完成报告.md)。

## 2. 实现细节

- 全项目函数说明（按模块/文件/函数查作用）：[`函数说明/README.md`](函数说明/README.md)
- BusTub 核心 P0–P4：[`bustub-p0-p4-function-guide-zh.md`](bustub-p0-p4-function-guide-zh.md)
- 复制层主文档：[`bustub-replication-p0-p5-guide-zh.md`](bustub-replication-p0-p5-guide-zh.md)
- SQL 复制实现说明：[`SQL复制MVP实现说明.md`](SQL复制MVP实现说明.md)
- 动态成员变更（M1–M5：learner join / joint consensus / remove / replace / retired / SQL runtime / capability gate / 真进程混沌 / M-1…M-6 真崩与 5 个修复）：[`动态成员变更.md`](动态成员变更.md)
- 代码注释规范：[`程序注释规范.md`](程序注释规范.md)

## 3. 运行、测试与验证

- 构建与运行：[`../HOW_TO_RUN.md`](../HOW_TO_RUN.md)
- 测试教程（单测 / CI / sanitizer / 覆盖率 / 崩溃注入 / e2e / 基准）：[`测试教程_从单测到崩溃注入.md`](测试教程_从单测到崩溃注入.md)
- 成员变更测试与复现命令：[`动态成员变更.md`](动态成员变更.md) §10/§11（2026-12-25 当前默认 77 target / 702 用例；2026-12-18 M5 历史基线 68 target / 639 用例、`ctest -N` 863 例；M5 混沌 `membership-reconfig` 6 seeds PASS）
- 网络混沌与线性一致性：[`混沌测试与线性一致性.md`](混沌测试与线性一致性.md)、[`chaos-v1-contract.md`](chaos-v1-contract.md)、[`chaos-v2-contract.md`](chaos-v2-contract.md)、[`chaos-v3-contract.md`](chaos-v3-contract.md)
- 指标与探针：[`指标说明.md`](指标说明.md)
- Windows / Linux 跨平台：[`跨平台运行验证-Windows与Linux.md`](跨平台运行验证-Windows与Linux.md)
- 调试：[`调试指南-观察函数内部.md`](调试指南-观察函数内部.md)、[`VS-Code调试操作手册.md`](VS-Code调试操作手册.md)
- 脚本逐行说明：[`逐行运行项目脚本说明.md`](逐行运行项目脚本说明.md)
- 门禁修复记录：[`门禁修复记录_2026-12-11.md`](门禁修复记录_2026-12-11.md)

## 4. 设计、报告与改造记录

- 系统总体结构：[`整合/36_系统总体结构.md`](整合/36_系统总体结构.md)
- 文件结构与数据流：[`整合/41_文件结构与数据流图.md`](整合/41_文件结构与数据流图.md)
- SLO 与一致性契约：[`整合/32_系统SLO与一致性契约.md`](整合/32_系统SLO与一致性契约.md)
- B+ 树并发控制（Latch Crabbing 改造、页回收、测试与基准实测）：[`B+树并发控制_LatchCrabbing实践.md`](B+树并发控制_LatchCrabbing实践.md)
- 崩溃矩阵与恢复语义：[`整合/34_崩溃矩阵与恢复语义.md`](整合/34_崩溃矩阵与恢复语义.md)
- 方向一正确性硬化完成报告：[`整合/35_方向一正确性硬化完成报告.md`](整合/35_方向一正确性硬化完成报告.md)
- P2 完成报告：[`整合/51_P2完成报告.md`](整合/51_P2完成报告.md)
- 关键执行链逐行分析：[`整合/52_关键执行链逐行分析.md`](整合/52_关键执行链逐行分析.md)
- 快照/WAL/指标部署设计：[`产品化设计_快照_WAL_指标部署.md`](产品化设计_快照_WAL_指标部署.md)
- 代码整洁度评审：[`优化评审-实际使用与代码整洁度.md`](优化评审-实际使用与代码整洁度.md)
- 可观测性实施方案：[`方案A-整洁度与可观测性实施计划.md`](方案A-整洁度与可观测性实施计划.md)、[`目标B短周期落地-在线备份-认证-ReadIndex.md`](目标B短周期落地-在线备份-认证-ReadIndex.md)
- 版本演进对比：[`代码演进对比-基础replication到当前.md`](代码演进对比-基础replication到当前.md)
- 融合架构与方案：[`架构设计-BusTub与复制层融合方案.md`](架构设计-BusTub与复制层融合方案.md)、[`实施方案-BusTub与复制层融合-Phase0-4.md`](实施方案-BusTub与复制层融合-Phase0-4.md)
- 缺口与改造建议：[`七个缺口-具体解决方案.md`](七个缺口-具体解决方案.md)、[`落地改造建议.md`](落地改造建议.md)
- 完整落地记录：各 Phase 报告（`整合/12`–`整合/51`）

## 5. 维护约定

- 新文档放 `docs/`，并在本索引和 [`项目文件地图.md`](项目文件地图.md) 登记；
- 文档里的源码/产物引用使用相对路径，提交前跑：

```bash
python3 scripts/lint_docs.py
```
