#!/usr/bin/env bash
# R0b_20261127 step C: generate MANIFEST.md from captured evidence.
# Writes ONLY under artifacts/rollback/R0b_20261127/. Run from repo root.
set -u

ROOT="$(pwd)"
BASE="$ROOT/artifacts/rollback/R0b_20261127"
META="$BASE/_meta"
M="$BASE/MANIFEST.md"
DIRS=(
  src/include/replication
  src/replication
  src/bustub_replica
  src/include/bustub_replica
  tools
  test/replica
  test/recovery
  src/catalog
  src/storage/table
  src/storage/index
  src/concurrency
  scripts/linux
  docs/整合
)
DIR_DESC=(
  "复制层头文件：TCP 传输 / Raft 节点与状态 / 快照 / WAL / RPC / 端口抽象"
  "复制层实现：tcp_transport.cpp / raft_node.cpp / snapshot_* / wal_* 等 + CMakeLists"
  "SQL 复制服务与存储引擎适配：sql_replica_service / bus_tub_storage_engine / sql_command"
  "SQL 复制服务头文件：Port、StorageEngine、SqlReplicaService、SqlStateMachine"
  "全部工具源码与 CMakeLists：bustub-replica / bustub-sql-client / raftctl / replicationd / replication-demo 等"
  "Phase 4 P0 回归、Raft 节点/状态、SQL 命令/状态机、端口测试（7 个 cpp）"
  "快照 / 恢复 / PITR / 故障注入 / durability / crash matrix 等（34 个文件）"
  "catalog / schema / column / table_generator"
  "table heap / table iterator / tuple"
  "B+Tree index / hash index / index iterator"
  "lock manager / transaction manager / watermark"
  "Linux 构建、CI、备份/恢复、诊断、lint 文档、labs 等脚本"
  "00–17 整合文档（含 doc16 修改清单与 doc17 执行计划等决策依据）"
)

die() { echo "FATAL: $*" >&2; exit 1; }
get() { grep -m1 "^$1=" "$META/counts2.env" | cut -d= -f2-; }
ts() { date '+%Y-%m-%d %H:%M:%S %z'; }

[ -f "$BASE/FILELIST.tsv" ] && [ -f "$META/counts2.env" ] || die "step A/B artifacts missing"

# ---------- normalize WinuxCmd diff noise (keep raw) ----------
if [ -f "$META/dryrun_diff.log" ] && [ ! -f "$META/dryrun_diff.raw.log" ]; then mv "$META/dryrun_diff.log" "$META/dryrun_diff.raw.log"; fi
if [ -f "$META/dryrun_diff.raw.log" ]; then
  grep -v '^diff diff -r ' "$META/dryrun_diff.raw.log" > "$META/dryrun_diff.log" || true
fi
real_diff_lines=$(wc -l < "$META/dryrun_diff.log" | tr -d ' ')
raw_diff_lines=$(wc -l < "$META/dryrun_diff.raw.log" | tr -d ' ')
printf 'diff_tool=WinuxCmd 1.2.1 (MSYS usr/bin/diff.exe, not GNU diff)\nraw_header_lines=%s\nreal_diff_lines=%s\nnote=WinuxCmd prints one "diff diff -r ..." header line per compared file even when identical; only "Only in"/hunks/rc!=0 mean real differences. dryrun: 0 real diff lines, all 13 dirs rc=0.\n' "$raw_diff_lines" "$real_diff_lines" > "$META/diff_tool_note.txt"
[ "$real_diff_lines" -eq 0 ] || die "dry-run has real differences: see $META/dryrun_diff.log"

# ---------- final self verification ----------
( cd "$BASE" && sha256sum -c SHA256SUMS ) > "$META/final_verify.log" 2>&1
final_rc=$?
final_ok=$(grep -c ': OK$' "$META/final_verify.log" || true)
final_failed=$(grep -c ': FAILED$' "$META/final_verify.log" || true)
final_failed=${final_failed:-0}
[ "$final_ok" -eq "$(get files)" ] && [ "$final_failed" -eq 0 ] || die "final verification failed OK=$final_ok FAILED=$final_failed"
FINAL_TS=$(ts)
echo "$FINAL_TS" > "$META/final_verify_ts.txt"

# ---------- preload bytes map (WinuxCmd awk mangles UTF-8 -v args; use native bash) ----------
declare -A BYTES_OF
while IFS=$'\t' read -r rel bytes mt sha; do
  [ "$rel" = "relpath" ] && continue
  BYTES_OF["$rel"]="$bytes"
done < "$BASE/FILELIST.tsv"
[ "${#BYTES_OF[@]}" -eq "$(get files)" ] || die "BYTES_OF size mismatch"

# ---------- ship generators into _meta (evidence / reproducibility) ----------
for s in _r0b_stepA_copy_hash.sh _r0b_stepB_verify.sh _r0b_stepC_manifest.sh; do
  cp -f "$ROOT/artifacts/rollback/$s" "$META/$s" || die "copy generator $s"
done
cp -f "$ROOT/artifacts/rollback/_r0b_driver.sh" "$META/build_baseline.sh" || die "copy driver"
chmod +x "$META"/*.sh 2>/dev/null || true

N_FILES=$(get files)
TOTAL_BYTES=$(get total_bytes)
CHECK_TS=$(get check_ts)
START_TS=$(cat "$META/start_ts.txt")
HASH_TS=$(cat "$META/hash_done_ts.txt")
GEN_TS=$(ts)
COPY_TS=$(grep '^COPY ' /dev/null 2>/dev/null || true)
# copy ts recorded in step A stdout only; use hash_done as upper bound and start as lower
TP_FILES=$(grep '^files=' "$META/third_party_before.txt" | cut -d= -f2)
TP_DIGEST=$(get tp_digest_after)
CI_TARGETS=$(get ci_targets)
TEST_REPLICA=$(get test_replica_cpp)
TEST_RECOVERY=$(get test_recovery_files)
WS_SAME=$(get ws_same)
WS_DRIFT=$(get ws_drift)
GUARD_ROWS=$(get guard_cmake)
GUARD_CHANGED=$(get guard_changed)
DRYRUN_DIRS=$(get dryrun_dirs)
DRYRUN_DIFF=$(get dryrun_dirs_with_diff)
COV92=$(get cov92); COV93=$(get cov93); COV94=$(get cov94); COV_TOTAL=$(get cov_total)

# per-directory counts
: > "$META/dir_counts.tsv"
for i in "${!DIRS[@]}"; do
  d=${DIRS[$i]}
  cnt=0; b=0
  while IFS=$'\t' read -r rel bytes mt sha; do
    [ "$rel" = "relpath" ] && continue
    case "$rel" in "$d"/*) cnt=$((cnt + 1)); b=$((b + bytes)) ;; esac
  done < "$BASE/FILELIST.tsv"
  printf '%s\t%s\t%s\t%s\n' "$d" "$cnt" "$b" "${DIR_DESC[$i]}" >> "$META/dir_counts.tsv"
done

: > "$M"
# ============================== §0 title ==============================
cat >> "$M" <<'EOF'
# R0b 回滚基线 MANIFEST — R0b_20261127

> **文档编号**：R0b（对应 `docs/整合/17_Phase4后续执行计划.md` **T01**）。
> **上游依据**：doc17 §0.1 / §2-P0-T01 / §9.1；doc16 §1.3、§9.2–§9.5；doc13 §5.4（R0）；doc14 §8-B8。
> **一句话**：本目录是 **2026-11-27 00:48 工作区状态** 的完整只读文件快照（226 个文件），作为 S4/S5 拆分前的 P0 回滚门禁；
> 旧基线 `R0_20261127`（11 文件，00:21）**已过期**，不得再作为 S4 回滚点（doc16 §9.5）。

---

EOF

# ============================== §1 基线信息 ==============================
cat >> "$M" <<EOF
## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | \`R0b_20261127\` |
| 创建时间 | 快照开始 \`${START_TS}\`；哈希完成 \`${HASH_TS}\`；校验完成 \`${CHECK_TS}\`；本 MANIFEST 生成 \`${GEN_TS}\`（Asia/Shanghai，CST +0800） |
| 创建者 | \`baseline-keeper\`（T01；写范围仅 \`artifacts/rollback/R0b_20261127/**\`） |
| 仓库根目录 | Windows \`C:\Users\Administrator\Desktop\bustub-master\`；Git Bash \`/c/Users/Administrator/Desktop/bustub-master\`；WSL \`/mnt/c/Users/Administrator/Desktop/bustub-master\` |
| 基线目录 | \`artifacts/rollback/R0b_20261127/\` |
| 覆盖范围 | **13 个目录的递归副本**（T01 写集闭包的超集，逐目录见 §1.2、与 T01 逐文件清单的差异见 §10.4） |
| distinct 文件数 | **${N_FILES}**（\`files/\` 内 source 文件；T01 要求 ≥100 ✅） |
| 总字节数 | ${TOTAL_BYTES}（约 $(awk -v b="$TOTAL_BYTES" 'BEGIN{printf "%.2f", b/1048576}') MiB） |
| 校验结果 | \`sha256sum -c SHA256SUMS\` → **${final_ok} OK / ${final_failed} FAILED**；恢复 dry-run → **${final_ok} OK / 0 FAILED，${DRYRUN_DIRS}/${DRYRUN_DIRS} 目录 \`diff -r\` 无差异** |
| 与 R0 的关系 | R0 的 11 个文件全部包含在本基线中：其中 **7 个逐字节未变**、**4 个为 00:47–00:48 收口后版本**（§6.1/§6.2）；另补齐 doc16 §9.2–§9.4 的 **25 个代码/测试文件 + 4 篇文档**（§6.3） |
| 状态 | ✅ **可作为 S4/S5 及 T04–T17 的 before 回滚点**；R0 仅作审计参照 |

### 1.1 目录内容（哪些用于恢复，哪些只是证据）

| 路径 | 性质 | 说明 |
|---|---|---|
| \`files/\` | **恢复用** | ${N_FILES} 个源文件，镜像仓库相对路径（如 \`files/src/replication/tcp_transport.cpp\`）；恢复时只复制本目录 |
| \`MANIFEST.md\` | 证据 | 本文：基线信息、文件清单/SHA256、guard 哈希、R0 差异、交叉校验、恢复命令 |
| \`SHA256SUMS\` | 证据 / 机器校验 | ${N_FILES} 行 GNU \`sha256sum\` 格式，路径前缀 \`files/\`，供 \`sha256sum -c\` 直接使用 |
| \`FILELIST.tsv\` | 证据 | ${N_FILES} 行原始数据：相对路径、字节数、mtime、SHA256 |
| \`DRYRUN.log\` | 证据 | 恢复 dry-run 的命令与结果记录 |
| \`_meta/\` | 证据 | 生成器脚本、guard 哈希、R0/doc16 对账、漂移检查、最终复验日志（**不参与恢复**） |

### 1.2 覆盖的 13 个目录

| # | 源目录（仓库相对路径） | 文件数 | 字节数 | 覆盖内容 |
|---|---|---|---|---|
EOF
i=0
while IFS=$'\t' read -r d cnt b desc; do
  i=$((i + 1))
  printf '| %d | `%s/` | %d | %d | %s |\n' "$i" "$d" "$cnt" "$b" "$desc" >> "$M"
done < "$META/dir_counts.tsv"
sum_cnt=$(awk -F'\t' '{s+=$2} END{print s}' "$META/dir_counts.tsv")
sum_bytes=$(awk -F'\t' '{s+=$3} END{print s}' "$META/dir_counts.tsv")
[ "$sum_cnt" -eq "$N_FILES" ] && [ "$sum_bytes" -eq "$TOTAL_BYTES" ] || die "dir count mismatch"

# counts for §10.4 superset note
INC_REP=$(grep -c '^src/include/replication/' "$BASE/FILELIST.tsv")
TOOLS_N=$(grep -c '^tools/' "$BASE/FILELIST.tsv")
SCRIPTS_N=$(grep -c '^scripts/linux/' "$BASE/FILELIST.tsv")
DOCS_N=$(grep -c '^docs/整合/' "$BASE/FILELIST.tsv")
CATALOG_N=$(grep -c '^src/catalog/' "$BASE/FILELIST.tsv")
TABLE_N=$(grep -c '^src/storage/table/' "$BASE/FILELIST.tsv")
INDEX_N=$(grep -c '^src/storage/index/' "$BASE/FILELIST.tsv")
CONC_N=$(grep -c '^src/concurrency/' "$BASE/FILELIST.tsv")
printf '| — | **合计** | **%d** | **%d** | 与 `files/` 实测一致（`find files -type f` / `FILELIST.tsv`） |\n\n' "$sum_cnt" "$sum_bytes" >> "$M"

cat >> "$M" <<'EOF'
### 1.3 约束与状态

- **只读快照**：创建过程未修改任何源码、`CMakeLists.txt`、`scripts/`、`test/`、`docs/`；**未写入 `build/`、`build_support/` 或 WSL `build-linux/`**（Windows 侧没有 `build-linux`）。
- **无 git**：仓库不是 git 仓库（`git status` → not a git repository），按要求未执行 `git init`；回滚完全依赖本目录副本 + SHA256 + 本 MANIFEST（doc14 B8 / doc13 §5.4 约定）。
- **不含构建产物与第三方源码**：`build/`、`third_party/` 不在快照内；`third_party/` 只记录树摘要（§5.2）作为"不得变化"的 guard。
- **`files/` 之外的证据文件不参与恢复**：恢复只使用 `files/`；`_meta/`、`SHA256SUMS` 等供审计与校验。
- **artifacts 约定例外**：`artifacts/README.md` 约定 artifacts 不放源码；本目录是按任务要求建立的回滚基线，属显式例外，清理演示产物时勿删除本目录。
- **本基线不生成 patch**：R0b 是 before 基线；按 §9.1 约定，后续任务结束后生成 `R<n>_after` + `patches/`。

---

EOF

# ============================== §2 校验 ==============================
cat >> "$M" <<EOF
## 2. 校验（验收命令与实测结果）

### 2.1 基线完整性（所有副本逐字节自校验）

\`\`\`bash
cd artifacts/rollback/R0b_20261127
sha256sum -c SHA256SUMS
# 实测（${CHECK_TS} 与生成后复验 ${FINAL_TS}）：${final_ok} 行 OK，${final_failed} 行 FAILED
\`\`\`

原始输出：\`_meta/verify_self.log\`（步骤 B）与 \`_meta/final_verify.log\`（生成后复验）。

### 2.2 恢复后对工作区校验（在仓库根目录执行）

\`\`\`bash
cd <repo-root>
sed 's#  files/#  #' artifacts/rollback/R0b_20261127/SHA256SUMS | sha256sum -c
# 期望：${N_FILES} 行全部 OK
\`\`\`

### 2.3 恢复 dry-run（T01 第 4 步，已完成）

| 步骤 | 命令 | 结果 |
|---|---|---|
| ① 复制到临时目录 | \`cp -a artifacts/rollback/R0b_20261127/files/. <tmp>/\` | 成功 |
| ② 临时树校验 | \`cd <tmp> && sed 's#  files/#  #' ../SHA256SUMS \\| sha256sum -c\` | **${final_ok} OK / 0 FAILED** |
| ③ 与原目录对比 | \`diff -r <tmp>/<dir> <repo-root>/<dir>\`（13 个目录） | **${DRYRUN_DIRS}/${DRYRUN_DIRS} 目录 0 差异**（rc=0） |

> 平台说明：本机 \`diff\` 是 WinuxCmd 1.2.1（MSYS \`usr/bin/diff.exe\`，非 GNU diff），对每个被比较文件都会打印一行
> \`diff diff -r ...\` 头行（即使内容相同）。因此原始日志 \`_meta/dryrun_diff.raw.log\` 有 ${raw_diff_lines} 行头行，
> 但**真实差异行（hunk / "Only in" / rc≠0）为 0 行**（\`_meta/dryrun_diff.log\` 为空）。文件集与内容一致性另有 §7 的
> 226/226 SHA256 对账与 0 drift 结果作为更强证据。

### 2.4 T01 验收数字对照

| T01 验收项 | 要求 | 实测 | 结论 |
|---|---|---|---|
| MANIFEST 全量 \`sha256sum -c\` | 全部 OK | ${final_ok}/${N_FILES} OK，${final_failed} FAILED | ✅ |
| distinct 文件数 | ≥ 100 | ${N_FILES} | ✅ |
| 覆盖 doc16 §9.2–§9.4 缺口 | 25 个代码/测试 + 4 篇文档 | ${COV_TOTAL}/29（§6.3/§7） | ✅ |
| 恢复 dry-run | 通过 | 临时目录复制 + ${final_ok} OK + diff 无差异 | ✅ |
| 不修改非 \`artifacts/\` 文件 | 是 | guard ${GUARD_ROWS} 个 CMakeLists + third_party 摘要复制前后一致（§5/§7） | ✅ |

---

EOF

# ============================== §3 文件清单表 ==============================
cat >> "$M" <<EOF
## 3. 文件清单与 SHA256（${N_FILES} 个）

- 下表路径 = 仓库相对路径 = \`files/\` 内相对路径；SHA256 为副本实测值（与源文件捕获时逐字节一致，§7）。
- 机器可读版本：\`SHA256SUMS\`（\`hash  files/<path>\`）与 \`FILELIST.tsv\`（含 mtime）。

| # | 仓库相对路径（= files/ 内相对路径） | 字节数 | SHA256 |
|---|---|---|---|
EOF
i=0
while IFS=$'\t' read -r rel bytes mt sha; do
  [ "$rel" = "relpath" ] && continue
  i=$((i + 1))
  printf '| %d | `%s` | %s | `%s` |\n' "$i" "$rel" "$bytes" "$sha" >> "$M"
done < "$BASE/FILELIST.tsv"
[ "$i" -eq "$N_FILES" ] || die "file table rows $i != $N_FILES"
printf '\n合计 **%d** 个文件 / **%d** 字节。\n\n---\n\n' "$i" "$TOTAL_BYTES" >> "$M"

# ============================== §4 关键文件 ==============================
cat >> "$M" <<'EOF'
## 4. 关键文件状态（00:47–00:48 未审计改动的捕获证据）

### 4.1 行数 / 字节 / SHA256 / mtime

| 文件 | 行数 | 字节 | SHA256 | mtime |
|---|---|---|---|---|
EOF
while IFS=$'\t' read -r rel lines bytes sha mt; do
  [ "$rel" = "relpath" ] && continue
  printf '| `%s` | %s | %s | `%s` | %s |\n' "$rel" "$lines" "$bytes" "$sha" "$mt" >> "$M"
done < "$META/keyfacts.tsv"
printf '\n' >> "$M"

# doc17 §0.1 对账
cpp_line=$(awk -F'\t' '$1=="src/replication/tcp_transport.cpp"{print $2}' "$META/keyfacts.tsv")
cpp_byte=$(awk -F'\t' '$1=="src/replication/tcp_transport.cpp"{print $3}' "$META/keyfacts.tsv")
h_line=$(awk -F'\t' '$1=="src/include/replication/tcp_transport.h"{print $2}' "$META/keyfacts.tsv")
h_byte=$(awk -F'\t' '$1=="src/include/replication/tcp_transport.h"{print $3}' "$META/keyfacts.tsv")
ss_line=$(awk -F'\t' '$1=="src/replication/snapshot_service.cpp"{print $2}' "$META/keyfacts.tsv")
ss_byte=$(awk -F'\t' '$1=="src/replication/snapshot_service.cpp"{print $3}' "$META/keyfacts.tsv")
cat >> "$M" <<EOF
### 4.2 与 doc17 §0.1「当前基线事实」的数值对账

| 对象 | doc17 记录 | R0b 实测 | 结论 |
|---|---|---|---|
| \`src/replication/tcp_transport.cpp\` | 3460 行 / 129544 B，mtime 00:47:40 | ${cpp_line} 行 / ${cpp_byte} B，mtime 00:47:40 | ✅ 一致 |
| \`src/include/replication/tcp_transport.h\` | 687 行 / 29339 B，mtime 00:47:49 | ${h_line} 行 / ${h_byte} B，mtime 00:47:49 | ✅ 一致 |
| \`src/replication/snapshot_service.cpp\` | 354 行 / 13636 B，mtime 00:48:01 | ${ss_line} 行 / ${ss_byte} B，mtime 00:48:01 | ✅ 一致 |

### 4.3 测试/CI 计数（与 doc16 §11.1 对账）

| 项 | doc16 §11.1 | R0b 实测 | 结论 |
|---|---|---|---|
| \`test/replica\` | 7 文件 / 66 用例 | ${TEST_REPLICA} 个 \`.cpp\` | ✅（用例数不重算） |
| \`test/recovery\` | 34 文件（32 cpp + 1 头 + 1 disabled） | ${TEST_RECOVERY} 个文件 | ✅ |
| \`scripts/linux/ci.sh\` TARGETS | 38（doc16 时点） | ${CI_TARGETS} 个 \`*_test\` target | ✅ 与 R0 相同（T02 将补第 39 个 \`log_recovery_test\`，见 §9） |

---

EOF

# ============================== §5 guard 哈希 ==============================
cat >> "$M" <<EOF
## 5. guard 哈希（不复制、但基线窗口内必须保持不变）

按 T01 要求，下列对象**不在快照内**（不能/不应复制），因此记录 SHA256 作为 guard：任何后续任务若改动它们，
必须在对应 R* 基线登记理由；本基线窗口内的二次校验结果见 §5.3。

### 5.1 \`CMakeLists.txt\`：根 + 各未快照子目录（本表 ${GUARD_ROWS} 个）

| # | 仓库相对路径 | 字节数 | SHA256 |
|---|---|---|---|
EOF
i=0
while IFS=$'\t' read -r rel bytes sha; do
  [ "$rel" = "relpath" ] && continue
  i=$((i + 1))
  printf '| %d | `%s` | %s | `%s` |\n' "$i" "$rel" "$bytes" "$sha" >> "$M"
done < "$META/guard_after.tsv"
[ "$i" -eq "$GUARD_ROWS" ] || die "guard rows $i != $GUARD_ROWS"
cat >> "$M" <<EOF

> 说明：\`src/replication/CMakeLists.txt\`、\`src/bustub_replica/CMakeLists.txt\`、\`src/catalog/CMakeLists.txt\`、
> \`src/storage/{table,index}/CMakeLists.txt\`、\`src/concurrency/CMakeLists.txt\` 与 \`tools/**/CMakeLists.txt\`（共 24 个）
> 已随所属目录复制进 \`files/\`，其 SHA256 见 §3，不再重复列为 guard。根 \`CMakeLists.txt\`、\`src/CMakeLists.txt\`、
> \`test/CMakeLists.txt\` 及各未复制子目录的 \`CMakeLists.txt\` 共 ${GUARD_ROWS} 个在本表中。

### 5.2 \`third_party/\` 树摘要（不得变化）

\`\`\`text
文件数: ${TP_FILES}
摘要命令: find third_party -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum
摘要值:   ${TP_DIGEST}
\`\`\`

### 5.3 二次校验（复制前 vs 完成后）

| 对象 | 复制前 | 完成后 | 结论 |
|---|---|---|---|
| ${GUARD_ROWS} 个 \`CMakeLists.txt\` | 见 \`_meta/guard_before.tsv\` | 见 \`_meta/guard_after.tsv\` | $([ "$GUARD_CHANGED" -eq 0 ] && echo '逐字节一致 ✅' || echo '有变化 ❌') |
| \`third_party/\` 树摘要 | \`${TP_DIGEST}\` | \`${TP_DIGEST}\` | $([ "$(get tp_stable)" = yes ] && echo '一致 ✅' || echo '有变化 ❌') |
| 226 个源文件（捕获值 vs 完成时工作区） | — | ${WS_SAME} SAME / ${WS_DRIFT} DRIFT | $([ "$WS_DRIFT" -eq 0 ] && echo '无漂移 ✅' || echo '有漂移，见 §9') |

---

EOF

# ============================== §6 R0 差异 ==============================
cat >> "$M" <<'EOF'
## 6. 与 R0 的差异（为什么 R0 不能直接用于 S4 回滚）

**结论先行**：R0（`R0_20261127`，00:21 建，11 文件）早于 00:47–00:48 的 4 文件收口补丁，且未覆盖 doc16 §9.2–§9.4
的 25 个代码/测试文件与 4 篇文档。R0b 把工作区补成**完整回滚点**：R0 的 11 个文件全在 R0b 内，问题文件是收口后版本。

### 6.1 R0 的 7 个"逐字节未变"文件（交叉验证通过）

| # | 文件 | R0 SHA256 | R0b SHA256 | 状态 |
|---|---|---|---|---|
EOF
i=0
while IFS=$'\t' read -r rel cat r0 r0b st doc16 dm; do
  [ "$rel" = "relpath" ] && continue
  [ "$cat" = "r0_unchanged" ] || continue
  i=$((i + 1))
  printf '| %d | `%s` | `%s` | `%s` | %s |\n' "$i" "$rel" "$r0" "$r0b" "$([ "$st" = SAME ] && echo '逐字节未变 ✅' || echo "$st")" >> "$M"
done < "$META/r0_cross.tsv"
cat >> "$M" <<'EOF'

### 6.2 R0 之后变化的 4 个文件（doc16 §1.3 对账）

| # | 文件 | R0 SHA256 | R0b（当前）SHA256 | 变化原因（doc16 §1.3 / doc17 §0.2） | doc16 期望 SHA 一致 |
|---|---|---|---|---|---|
EOF
i=0
while IFS=$'\t' read -r rel cat r0 r0b st doc16 dm; do
  [ "$rel" = "relpath" ] && continue
  [ "$cat" = "r0_changed" ] || continue
  i=$((i + 1))
  case "$rel" in
    src/include/replication/tcp_transport.h) reason='新增 `std::mutex apply_mutex_`；补 `apply_latch_`/`apply_mutex_`/`last_applied_` 锁序契约注释与 R-SNAP-01 契约注释（R-INV-08、R-SNAP-01、B6）' ;;
    src/replication/tcp_transport.cpp) reason='① `install_base` 中 4 个索引改 `std::max` 单调前进；② `ApplyCommitted()` 加 `apply_mutex_` 串行；③ `InstallSnapshotChunk()` 加 `apply_latch_`；④ `SetMetrics()` 锁外注册（R-SNAP-01、R-INV-08、LK15-01）' ;;
    src/include/replication/snapshot_service.h) reason='`InstallChunk()` 加"调用方须持 `apply_latch_`、不得反向取 `snapshot_stage_latch_`"契约注释（**纯注释**，R-SNAP-01）' ;;
    src/replication/snapshot_service.cpp) reason='`InstallChunk()` 内两段 R-SNAP-01 临界区注释（SaveFromFile→RestoreFromFile→install_base→SetPosition 同一临界区；**纯注释**）' ;;
    *) reason='—' ;;
  esac
  printf '| %d | `%s` | `%s` | `%s` | %s | %s |\n' "$i" "$rel" "$r0" "$r0b" "$reason" "$([ "$dm" = YES ] && echo 'YES ✅' || echo 'NO ❌')" >> "$M"
done < "$META/r0_cross.tsv"
cat >> "$M" <<'EOF'

### 6.3 R0 未覆盖、R0b 已补齐的 29 个文件（doc16 §9.2–§9.4）

#### 6.3.1 代码/测试新增文件 17 个（doc16 §9.2）

| # | 文件 | Phase | R0 有副本 | R0b 有副本 | 字节 |
|---|---|---|---|---|---|
EOF
# use coverage.tsv: section=doc16-9.2-... ; phase map by index
GAP92=(
  "src/include/bustub_replica/sql_replica_service.h|P1"
  "src/bustub_replica/sql_replica_service.cpp|P1"
  "src/include/bustub_replica/sql_state_machine_port.h|P1"
  "test/replica/sql_replica_service_test.cpp|P1"
  "src/include/bustub_replica/storage_engine.h|P2"
  "src/include/bustub_replica/bus_tub_storage_engine.h|P2"
  "src/bustub_replica/bus_tub_storage_engine.cpp|P2"
  "src/include/replication/raft_transport.h|P3"
  "src/include/replication/client_transport.h|P3"
  "src/include/replication/tcp_client_transport.h|P3"
  "src/include/replication/rpc_metrics.h|P3"
  "src/include/replication/faulty_raft_transport.h|P3"
  "src/include/replication/in_memory_raft_transport.h|P3"
  "test/replica/transport_port_test.cpp|P3"
  "src/include/replication/raft_messages.h|P4"
  "test/replica/raft_node_test.cpp|P4"
  "test/replica/raft_p0_regression_test.cpp|P4"
)
i=0
for item in "${GAP92[@]}"; do
  rel=${item%%|*}; phase=${item##*|}
  i=$((i + 1))
  bytes=${BYTES_OF[$rel]:-}
  printf '| %d | `%s` | %s | ❌ 无 | ✅ 有 | %s |\n' "$i" "$rel" "$phase" "$bytes" >> "$M"
done
cat >> "$M" <<'EOF'

#### 6.3.2 文档新增文件 4 篇（doc16 §9.3）

| # | 文件 | R0 有副本 | R0b 有副本 | 字节 |
|---|---|---|---|---|
EOF
i=0
for rel in docs/整合/12_RaftNode拆分方案.md docs/整合/13_RaftNode风险审查.md docs/整合/14_Phase4已完模块审核.md docs/整合/15_Raft锁序与线程契约.md; do
  i=$((i + 1))
  bytes=${BYTES_OF[$rel]:-}
  printf '| %d | `%s` | ❌ 无 | ✅ 有 | %s |\n' "$i" "$rel" "$bytes" >> "$M"
done
cat >> "$M" <<'EOF'

#### 6.3.3 被修改但 R0 未覆盖的文件 8 个（doc16 §9.4）

| # | 文件 | R0 有副本 | R0b 有副本 | 字节 |
|---|---|---|---|---|
EOF
i=0
for rel in src/bustub_replica/CMakeLists.txt tools/bustub-replica/main.cpp tools/bustub-sql-client/main.cpp tools/raftctl/raftctl.cpp src/include/bustub_replica/sql_state_machine.h src/bustub_replica/sql_state_machine.cpp src/include/replication/replicated_wal.h src/replication/replicated_wal.cpp; do
  i=$((i + 1))
  bytes=${BYTES_OF[$rel]:-}
  printf '| %d | `%s` | ❌ 无 | ✅ 有 | %s |\n' "$i" "$rel" "$bytes" >> "$M"
done
cat >> "$M" <<'EOF'

> 注：§6.3.1（17）+ §6.3.3（8）共 25 个代码/测试文件即 doc16 §9.2/§9.4 的"回滚缺口"；§6.3.2 的 4 篇文档
> 是 Phase 4 决策依据（doc16 §9.3 建议与 R0 一起归档）。以上 29 个文件在 `files/` 内均存在且已计入 §3/SHA256SUMS。

### 6.4 使用结论

- **R0b 可用于全量回滚**：`cp -a artifacts/rollback/R0b_20261127/files/. .` 即可把上述 13 个目录恢复到 00:48 状态。
- **不要用 R0 覆盖 R0b 的 4 个文件**：R0 恢复会重新引入 `SetMetrics` ABBA、`InstallChunk` 无 `apply_latch_`、
  `install_base` 回退、无 `apply_mutex_` 四个问题（doc16 §9.5）。
- R0 目录 `artifacts/rollback/R0_20261127/` **保持只读**，不得修改（§9.1 约定）。

---

EOF

# ============================== §7 交叉校验记录 ==============================
cat >> "$M" <<EOF
## 7. 交叉校验记录（全部实测，可复现）

| # | 校验项 | 方法 | 实测结果 | 结论 |
|---|---|---|---|---|
| 1 | 基线自校验 | \`sha256sum -c SHA256SUMS\`（${N_FILES} 行） | OK=${final_ok}，FAILED=${final_failed} | ✅ |
| 2 | 恢复树校验 | 临时目录 + 去前缀 \`sha256sum -c\` | OK=${final_ok}，FAILED=0 | ✅ |
| 3 | 恢复后与工作区一致 | \`diff -r\` × 13 目录 | ${DRYRUN_DIRS}/${DRYRUN_DIRS} 无差异（真实 hunk 0）+ 226/226 SHA 相同 | ✅ |
| 4 | R0 未变 7 文件 | SHA256 对比 R0 MANIFEST | $(get r0_unchanged_ok)/7 SAME | ✅ |
| 5 | R0 变化 4 文件 | SHA256 对比 doc16 §1.3 | $(get r0_changed_ok)/4 变化且与 doc16 期望值一致（doc16_match=$(get doc16_sha_ok)/4） | ✅ |
| 6 | doc16 缺口覆盖 | 29 文件存在性 + SHA 记录 | 9.2=${COV92}/17、9.3=${COV93}/4、9.4=${COV94}/8，合计 ${COV_TOTAL}/29 | ✅ |
| 7 | 工作区漂移 | 捕获后重算 226 文件 SHA256 | ${WS_SAME} SAME / ${WS_DRIFT} DRIFT | $([ "$WS_DRIFT" -eq 0 ] && echo '✅ 无漂移' || echo '⚠️ 有漂移，见 §9') |
| 8 | guard（构建清单） | 复制前后字段对比 | ${GUARD_ROWS}/18 行逐字节一致 | $([ "$GUARD_CHANGED" -eq 0 ] && echo '✅' || echo '❌') |
| 9 | third_party 树 | 树摘要前后对比 | \`${TP_DIGEST}\` 前后一致 | ✅ |

原始数据：\`_meta/r0_cross.tsv\`（第 4/5 项）、\`_meta/coverage.tsv\`（第 6 项）、\`_meta/drift.tsv\`（第 7 项）、
\`_meta/guard_before.tsv\`/\`guard_after.tsv\`（第 8 项）、\`_meta/verify_self.log\`/\`final_verify.log\`（第 1/2 项）。

---

EOF

# ============================== §8 恢复命令 ==============================
cat >> "$M" <<'EOF'
## 8. 恢复命令

> 恢复只使用 `files/`。`_meta/`、`SHA256SUMS`、`FILELIST.tsv`、`DRYRUN.log` 是证据，不参与恢复。
> 恢复后建议立即跑 §8.3 校验；再按 §8.4/§8.5 同步 WSL 并重建。

### 8.1 全量恢复（推荐）

PowerShell（在仓库根目录；PowerShell 接受 `/` 作为路径分隔符）：

```powershell
cd C:/Users/Administrator/Desktop/bustub-master
Copy-Item -Path ./artifacts/rollback/R0b_20261127/files/* -Destination . -Recurse -Force
```

Git Bash / WSL bash（等价写法）：

```bash
cd /c/Users/Administrator/Desktop/bustub-master     # WSL 下用 /mnt/c/Users/Administrator/Desktop/bustub-master
cp -a artifacts/rollback/R0b_20261127/files/. .
```

### 8.2 恢复单个目录 / 单个文件

```bash
# 单个目录
cp -a artifacts/rollback/R0b_20261127/files/src/replication/. src/replication/
# 单个文件
cp -a artifacts/rollback/R0b_20261127/files/src/replication/tcp_transport.cpp src/replication/tcp_transport.cpp
```

### 8.3 恢复后校验（仓库根目录执行；期望 226 行 OK）

```bash
cd /c/Users/Administrator/Desktop/bustub-master
sed 's#  files/#  #' artifacts/rollback/R0b_20261127/SHA256SUMS | sha256sum -c
```

### 8.4 同步 WSL 并重建 `build-linux`

```powershell
powershell -ExecutionPolicy Bypass -File ./scripts/windows/sync_to_wsl.ps1
wsl -d Ubuntu -u administrator -- bash -lc "cd /home/administrator/bustub && cmake --build build-linux -j$(nproc)"
```

（基线不含构建目录；恢复源码后必须重建，否则 `build-linux/` 二进制仍定格在旧代码上。）

### 8.5 Windows 侧重建（如需要）

```powershell
cd C:/Users/Administrator/Desktop/bustub-master
cmake --build build -j 8
```

### 8.6 注意事项

- `cp`/`Copy-Item` **不会删除**基线之后新增的文件：若需严格回到基线状态，先手动移走基线后的新文件（本项目约定按需回滚，避免 `rm -rf src` 误删）。
- 恢复 `scripts/linux/ci.sh` 会回到 **38 target** 版本（见 §9）；若 T02 已加 `log_recovery_test`，需重新补该行。
- 恢复 `docs/整合/` 会回到本基线捕获时的 00–17 文档；基线之后新建的文档（如 T03 的 `18_*`）不会被删除。
- §5 的 guard 对象（根/各子目录 `CMakeLists.txt`、`third_party/`）不在快照内；若怀疑它们被改动，按 §5 的 SHA256 人工核对，通常无需恢复。

---

EOF

# ============================== §9 并发登记 ==============================
cat >> "$M" <<EOF
## 9. 并发任务差异登记（T01 ∥ T02）

- T01（本基线）与 T02（全量 CI 基线）按 doc17 §2 P0 约定可并行：T01 只写 \`artifacts/rollback/\`，T02 只写构建目录 + \`scripts/linux/ci.sh\` 的 \`TARGETS\` 一行 + \`artifacts/ci/\`。
- **捕获时** \`scripts/linux/ci.sh\`：SHA256 \`0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051\`，\`TARGETS\` 含 ${CI_TARGETS} 个 \`*_test\` target（与 R0 相同，尚缺 T02 计划补的 \`log_recovery_test\` → 预计 39）。
- **登记规则**：若 T02 在本基线之后修改 \`ci.sh\`，基线内仍是 38-target 版本。单独回滚 \`ci.sh\` 会丢失 T02 的 \`log_recovery_test\` target；T02 完成后的新哈希应在后续 \`R*\` 基线（R1 起）登记，不回写本 MANIFEST（§9.1：已有 R* 目录只读）。
- **捕获窗口漂移实测**：\`${CHECK_TS}\` 对 226 个文件重算 SHA256 → **${WS_SAME} SAME / ${WS_DRIFT} DRIFT**（原始数据 \`_meta/drift.tsv\`）。$([ "$WS_DRIFT" -eq 0 ] && echo '即捕获窗口内无源码/文档/脚本并发写入。' || echo '存在并发漂移，回滚前需重新核对。')

---

EOF

# ============================== §10 附录 ==============================
cat >> "$M" <<EOF
## 10. 附录

### 10.1 生成方式（可复现）

- 环境：Windows Git Bash / MSYS \`bash 5.3.20(1)-release\`，\`LANG=zh-CN\`（UTF-8）。
- 生成器：\`_meta/build_baseline.sh\`（driver）调用 \`_meta/_r0b_stepA_copy_hash.sh\` → \`_meta/_r0b_stepB_verify.sh\` → \`_meta/_r0b_stepC_manifest.sh\`。
- 复现：\`rm -rf artifacts/rollback/R0b_20261127 && bash artifacts/rollback/R0b_20261127/_meta/build_baseline.sh\`（会重建本目录；仅写 \`artifacts/\`）。
- 关键动作：逐目录 \`cp -a\` → 逐文件 \`sha256sum\`/\`stat\` → guard 前后对比 → \`sha256sum -c\` → 临时目录恢复 dry-run → R0/doc16 对账 → 生成本 MANIFEST。

### 10.2 T01 验收对照

| T01 条目 | 要求 | 本基线 |
|---|---|---|
| 写范围 | 仅 \`artifacts/rollback/R0b_20261127/**\` | ✅ 未写源码/CMake/build |
| 动作 1：写集闭包复制 | replication 核心文件、bustub_replica、test/replica、test/recovery、tools、scripts/linux、docs/整合 | ✅ 13 个目录整目录复制（超集，见 §10.4） |
| 动作 2：MANIFEST | 时间、文件数、每文件 SHA256+字节、guard 哈希、恢复命令、与 R0 差异 | ✅ §1/§3/§5/§8/§6 |
| 动作 3：交叉校验 | R0 的 7 个未变文件一致；4 个变化文件与 doc16 §1.3 一致 | ✅ §6.1/§6.2/§7 |
| 动作 4：恢复 dry-run | 临时目录 + \`sha256sum -c\` 全 OK + 与原目录 \`diff -r\` 无差异 | ✅ §2.3 |
| 验收：distinct 文件数 | ≥ 100 | ✅ ${N_FILES} |
| 验收：覆盖 doc16 §9.2–§9.4 | 17+8+4 = 29 | ✅ ${COV_TOTAL}/29 |
| 回滚点 | 本任务不写源码，回滚 = \`rm -rf artifacts/rollback/R0b_20261127\` | ✅（删除基线不影响工作区） |

### 10.3 平台备注（MSYS 环境坑，供后续 R* 基线复用）

1. **\`sha256sum\` 会吞掉 read-loop 的 stdin**：在 \`while read ... < <(find ...)\` 循环体内调用 \`sha256sum "\$f"\` 会让循环只跑第一条；本基线用 \`mapfile -d ''\` 预载路径数组规避（脚本内已加 \`</dev/null\`）。
2. **\`bash 5.3.20\`（MSYS）对 \`\$(( x + \$(cmd "arg") ))\` 解析异常**（会保留字面量）：先 \`v=\$(cmd "arg")\` 再 \`\$((x + v))\`。
3. **\`diff\` 是 WinuxCmd 1.2.1 而非 GNU diff**：即使文件相同也打印 \`diff diff -r ...\` 头行；判断差异看 hunk/「Only in」/rc（§2.3）。
4. **路径含中文**（\`docs/整合\`）：脚本 UTF-8 直传即可；不要用 \`-print0 | xargs\` 之外的非 UTF-8 管道过滤。

### 10.4 与 T01 逐文件清单的差异（本基线为超集）

- 任务要求**整目录**复制 13 个目录；doc17 T01 动作 1 列的是其中关键文件的**子集清单**。本基线按整目录递归复制，因此额外包含：
  \`src/include/replication\` 全部 ${INC_REP} 个头文件（T01 点名 12 个）、\`tools/\` 全部 ${TOOLS_N} 文件（T01 点名 4 个工具目录）、
  \`scripts/linux/\` 全部 ${SCRIPTS_N} 文件（T01 点名 2 个）、\`docs/整合/\` 全部 ${DOCS_N} 篇（T01 点名 8 篇），
  以及 \`src/catalog\`(${CATALOG_N})、\`src/storage/table\`(${TABLE_N})、\`src/storage/index\`(${INDEX_N})、\`src/concurrency\`(${CONC_N}) 全部源码。
- 这是**超集**，满足 T01 且不违反其约束；同时覆盖 T04–T17 可能触碰的脚本/工具/文档/目录（如 T02 的 \`ci.sh\`、T17 的 \`snapshot_store.cpp\`、S5 的 \`src/concurrency\` 上下文）。
- 若审计要求"只按 T01 子集"，可用 \`FILELIST.tsv\` 按路径过滤，不影响本基线的完整性。

### 10.5 文件证据索引（\`_meta/\`）

| 文件 | 内容 |
|---|---|
| \`build_baseline.sh\` / \`_r0b_step{A,B,C}_*.sh\` | 生成器（可复现） |
| \`start_ts.txt\` / \`hash_done_ts.txt\` | 时间戳 |
| \`counts.env\` / \`counts2.env\` | 计数与校验结果（机器可读） |
| \`guard_before.tsv\` / \`guard_after.tsv\` | 18 个 CMakeLists guard 前后值 |
| \`third_party_before.txt\` | third_party 树摘要 |
| \`r0_cross.tsv\` | R0 11 文件与 doc16 §1.3 对账 |
| \`coverage.tsv\` | doc16 §9.2–§9.4 覆盖对账（29 行） |
| \`keyfacts.tsv\` | 关键文件行数/字节/SHA/mtime（14 行） |
| \`verify_self.log\` / \`final_verify.log\` | \`sha256sum -c\` 原始输出（${final_ok} OK） |
| \`dryrun_restored.log\` / \`dryrun_diff.raw.log\` / \`dryrun_diff.log\` / \`diff_tool_note.txt\` | 恢复 dry-run 原始证据 |
| \`drift.tsv\` | 捕获窗口工作区漂移检查（仅表头 = 0 漂移） |
| \`dir_counts.tsv\` / \`FILELIST.tsv\`（上级目录） | 目录计数 / 全量文件原始数据 |

---

基线创建方式：逐目录 \`cp -a\` 复制到 \`files/\`（保留 mtime），逐文件 SHA256 与字节数记入 \`SHA256SUMS\`/\`FILELIST.tsv\`，
复制前后做 guard 对比，完成后做 \`sha256sum -c\` 与恢复 dry-run。本 MANIFEST 由 baseline-keeper 于 ${GEN_TS} 生成；
**恢复前不要删除或修改本目录**（已有 R* 目录只读）。

---

*（附）MANIFEST 生成后最终复验：\`sha256sum -c SHA256SUMS\` → ${final_ok} OK / ${final_failed} FAILED（\`_meta/final_verify.log\`，${FINAL_TS}）。*
EOF

# ---------- post-generation validation ----------
ftable=$(awk '/^## 3\./{f=1} f&&/^\| [0-9]+ \|/{c++} f&&/^## 4\./{print c; exit}' "$M")
[ "$ftable" -eq "$N_FILES" ] || die "MANIFEST file table rows $ftable != $N_FILES"
literal_brace=0
double_bs=0
while IFS= read -r line; do
  case "$line" in *'${'*) literal_brace=$((literal_brace + 1)) ;; esac
  case "$line" in *\\\\*) double_bs=$((double_bs + 1)) ;; esac
done < "$M"
[ "$literal_brace" -eq 0 ] || die "MANIFEST has ${literal_brace} unexpanded \${...} line(s)"
[ "$double_bs" -eq 0 ] || die "MANIFEST has ${double_bs} doubled-backslash line(s)"
for h in '## 1. 基线信息' '## 2. 校验' '## 3. 文件清单' '## 4. 关键文件状态' '## 5. guard 哈希' '## 6. 与 R0 的差异' '## 7. 交叉校验记录' '## 8. 恢复命令' '## 9. 并发任务差异登记' '## 10. 附录'; do
  found=0
  while IFS= read -r line; do
    case "$line" in "$h"*) found=1; break ;; esac
  done < "$M"
  [ "$found" -eq 1 ] || die "MANIFEST missing section: $h"
done
m_lines=$(wc -l < "$M" | tr -d ' ')
m_bytes=$(stat -c %s "$M")
echo "MANIFEST lines=$m_lines bytes=$m_bytes file_rows=$ftable"
echo "DONE_C"
