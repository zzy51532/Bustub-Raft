# 项目函数说明

> 目标：接手项目时，先按模块找到文件，再按函数名知道它“做什么、输入输出是什么、失败时怎样”。
> 覆盖范围：`src/` + `tools/` 下**有函数体的定义**（含头文件 inline 定义）；不包含 `test/` 测试代码。
> 复核状态：**3,176 / 3,176** 条已由 6 组子代理逐条核对签名/行号并重写 `**作用**`；其中 **2,748** 条有输出的函数补充了 `**输入**` / `**输出**`；空泛描述 0 条。

## 文件

| 文件 | 内容 |
|---|---|
| `00_总索引.md` | 模块统计 + 使用方式 |
| `01a_复制实现.md` | `src/replication/*.cpp`：Raft、WAL、快照、网络、服务端 |
| `01a2_复制接口.md` | `src/include/replication/*.h`：复制层公开/内部接口 |
| `01b_SQL复制层.md` | `src/bustub_replica/*`：SQL 命令、状态机、存储引擎适配 |
| `01c_legacy.md` | `src/legacy/*`：legacy in-process Raft harness |
| `02_存储与恢复.md` | buffer/storage/recovery/concurrency/catalog/container |
| `03_查询执行.md` | binder/planner/optimizer/execution/type |
| `04_公共基础.md` | common/primer |
| `05_工具与命令行.md` | tools |
| `06_面试重点分类.md` | 结合简历的 S/A/B/C 分级与 8 条必会执行链 |
| `函数清单.tsv` | 机器可读索引：模块/文件/行号/类/函数/签名/作用/输入/输出 |

## 生成与维护

首次生成（骨架）：

```bash
python scripts/docs/gen_function_docs.py
```

复核后同步机器索引：

```bash
python scripts/docs/sync_function_docs.py
python scripts/docs/sync_function_docs.py --check
```

生成器是**骨架生成器**：优先取函数上方注释的第一句；没有注释时按函数名/返回类型推断。  
因此生成后需要人工/子代理复核，尤其是：

- 注释缺失的 BusTub 上游函数；
- `Get/Set/Is` 之外、名字无法表达语义的函数；
- Raft/WAL/快照/恢复等有失败语义的函数。

复核后的文档是**手工维护的真相**；重新运行生成器会覆盖人工修改，重跑前先备份。

## 写法约定

每个函数条目：

```markdown
### `Class::Function`（第 N 行）

```cpp
signature
```

**作用**：一句话说明做什么。

**输入**：关键参数 + 前置条件（仅“有输出”的函数）。
**输出**：返回值/输出参数/失败语义/可观察副作用（仅“有输出”的函数）。
```

“有输出”指：非 void 返回、输出参数、或明确可观察副作用（落盘/RPC/状态推进/CLI 退出码等）。
构造函数、析构函数、纯 void 无输出函数不补 `**输入**`/`**输出**`。

要求：

- 不删条目、不改函数顺序；
- 签名只修正明显的提取错误，不改变源码事实；
- 行号以当前工作树为准，函数名是稳定锚点；
- 核心链路的详细顺序见 `docs/整合/52_关键执行链逐行分析.md`。
