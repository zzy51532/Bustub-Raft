# 演示脚本（Demo）

> 两个入口：
> - `showcase_system.sh`：5 分钟演示，5 幕；
> - `showcase_full.sh`：全功能模拟，一条命令跑两套（5 幕 + SQL/Raft 专项）。
>
> 只用真实二进制：`bustub-replica` / `bustub-sql-client` / `raftctl` / `bustub-pitr`。
> 运行环境：**Linux / WSL2**；Windows 原生缺 `bustub-pitr` 和 POSIX 信号语义。

## 1. 前置条件

```bash
# WSL2 Ubuntu / Linux
cd /mnt/c/Users/Administrator/Desktop/bustub-master

# 构建
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j"$(nproc)" --target \
  bustub-replica bustub-sql-client raftctl bustub-pitr
```

检查：

```bash
ls build-linux/bin/{bustub-replica,bustub-sql-client,raftctl,bustub-pitr}
```

## 2. 最快跑法

### 5 分钟版（5 幕）

```bash
bash scripts/demo/showcase_system.sh --pace 1
```

覆盖：

1. 启动 3 节点 + 选主；
2. SQL 写入（CREATE/INSERT/COUNT/SUM，commit==applied）；
3. kill follower / kill leader / 重启追平；
4. 快照 + `file://` 归档 + PITR；
5. `/readyz` / `/metrics` / FENCE 负例 / 无残留。

期望：

```text
RESULT: PASS  duration≈11–12s  断言 84/84
```

### 全功能版（5 幕 + SQL/Raft 专项）

```bash
bash scripts/demo/showcase_full.sh --ci --out artifacts/demo_full/run1
```

它依次跑：

1. `showcase_system.sh`：5 幕，84 断言；
2. `sql_raft_checks.sh`：3 幕，27 断言：
   - 事务 `BEGIN → INSERT ×2 → COMMIT`；
   - `BEGIN → INSERT → ABORT` 不留行；
   - read-your-writes；
   - follower read（`--read-follower`）；
   - 三节点 `apply_lag=0`；
   - kill follower / kill leader / 重启追平；
   - 无残留进程。

期望：

```text
result=PASS
base: 84/84
sql:  27/27
合计 111/111
```

## 3. 常用参数

### `showcase_full.sh`

| 参数 | 作用 |
|---|---|
| `--ci` | 无颜色；stdout 只输出一行汇总 JSON |
| `--out <dir>` | 输出目录（默认 `artifacts/demo_full/<时间戳>`） |
| `--keep` | 成功也保留现场 |
| `--base-port <P>` | 固定端口（raft P..P+2，metrics P+100..P+102） |
| `--deadline <秒>` | 每套总时长上限 |
| `--pace <秒>` | 每幕停顿 |
| `--timeout <秒>` | 单步等待超时 |

示例：

```bash
# 保留现场，便于看 node 日志
bash scripts/demo/showcase_full.sh --keep --base-port 27300

# CI 一行 JSON
bash scripts/demo/showcase_full.sh --ci --out artifacts/demo_full/ci1
```

### `showcase_system.sh`

```bash
bash scripts/demo/showcase_system.sh --help
```

常用：

```bash
# 只跑 HA
bash scripts/demo/showcase_system.sh --scenario ha

# 只跑恢复
bash scripts/demo/showcase_system.sh --scenario recovery

# 固定端口 + 保留现场
bash scripts/demo/showcase_system.sh --base-port 27300 --keep
```

### `sql_raft_checks.sh`

```bash
bash scripts/demo/sql_raft_checks.sh --ci --out artifacts/demo_sql_raft/run1
```

单独跑事务/follower read/故障切换，不跑快照/PITR。

## 4. 产物

每次运行会生成：

```text
<out>/base.json          # 5 幕 JSON
<out>/base.log           # 5 幕人类可读日志
<out>/sql.json           # SQL/Raft 专项 JSON
<out>/sql.log
<out>/summary.json       # 汇总
<out>/SUMMARY.md
```

`base.json` / `sql.json` 结构：

```json
{
  "schema": "bustub-demo/1",
  "result": "PASS",
  "assertions_total": 84,
  "assertions_passed": 84,
  "steps": [...],
  "failures": []
}
```

## 5. 失败排查

```bash
# 看哪条断言失败
python3 - <<'PY'
import json
for p in ["<out>/base.json", "<out>/sql.json"]:
    d = json.load(open(p))
    print(p, d["result"], d["assertions_passed"], d["assertions_total"])
    for f in d["failures"]:
        print("  ", f)
PY

# 看节点日志
tail -50 <DEMO_DIR>/node*/node.log

# 看 raft 状态
build-linux/bin/raftctl --status
```

失败/超时/`--keep` 都会保留 `/tmp/bustub-demo-*` 现场。

## 6. 覆盖矩阵

| 能力 | 5 幕 | SQL/Raft 专项 |
|---|---|---|
| 3 节点启动/选主 | ✅ | ✅ |
| SQL DDL/DML | ✅ | ✅ |
| commit==applied | ✅ | ✅ |
| 事务 BEGIN/COMMIT | — | ✅ |
| ABORT | — | ✅ |
| read-your-writes | — | ✅ |
| follower read | — | ✅ |
| kill follower | ✅ | ✅ |
| kill leader | ✅ | ✅ |
| 重启追平 | ✅ | ✅ |
| 快照 + file:// 归档 | ✅ | — |
| PITR | ✅ | — |
| FENCE 负例 | ✅ | — |
| `/readyz` `/metrics` | ✅ | — |
| 无残留 | ✅ | ✅ |

## 7. 注意

- 不要同时跑两个 demo：端口/进程会冲突。
- 失败时先看 `node*.log`，不要先改代码。
- `--ci` 只把 JSON 放 stdout；人类日志在 stderr/`.log`。
- 全功能版约 16s；5 分钟版约 11–12s。
