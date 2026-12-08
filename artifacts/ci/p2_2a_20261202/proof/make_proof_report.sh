#!/usr/bin/env bash
# P2-2a 自证报告生成脚本（只读；输出 artifacts/ci/p2_2a_20261202/proof/proof_report.txt）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
BASE="$ROOT/artifacts/rollback/P2_2a_20261202"
OUT="$ROOT/artifacts/ci/p2_2a_20261202/proof/proof_report.txt"
cd "$ROOT" || exit 1

exec >"$OUT" 2>&1
echo "P2-2a 自证报告（49c §3 方案 A2：friend 探针 → replica_probe.h/.cpp）"
echo "生成时间：$(date '+%F %T %z')"
echo "仓库根：$ROOT"
echo

echo "== A. 文件白名单：16 个基线副本 vs 当前（6 改动 + 10 冻结）=="
while IFS=$'\t' read -r path bytes mtime sha; do
  [[ "$path" == "path" || -z "$path" ]] && continue
  cur=$(sha256sum "$ROOT/$path")
  cur_sha="${cur%% *}"
  if [[ "$cur_sha" == "$sha" ]]; then
    echo "SAME  $path"
  else
    echo "DIFF  $path  (baseline=$sha current=$cur_sha)"
  fi
done <"$BASE/FILELIST.tsv"
echo
echo "-- 本批新建文件（基线中不存在）--"
for f in src/include/replication/replica_probe.h src/replication/replica_probe.cpp; do
  printf '%s  %s\n' "$(sha256sum "$ROOT/$f" | sed 's/ .*//')" "$f"
done
echo
echo "-- 预期改动之外的新增/修改扫描（2026-12-02 08:55 之后；排除 build/artifacts）--"
find src test tools scripts docs CMakeLists.txt -type f -newermt '2026-12-02 08:55:00' 2>/dev/null |
  grep -v -E '^(build|artifacts)/' | sort | sed 's/^/  /'
echo "  [说明] 其中 scripts/linux/ci.sh、scripts/readability/* 属于并行任务 P2-5a（非本批），其余 8 个为本批白名单文件。"
echo

echo "== B. friend 面收敛：tcp_transport.h 只保留 1 个 friend class、探针类型/函数已迁出 =="
echo "-- grep -n 'friend class' src/include/replication/tcp_transport.h（期望仅 1 行）--"
grep -n "friend class" src/include/replication/tcp_transport.h || echo "  (none)"
echo "-- grep -n 'friend auto' src/include/replication/tcp_transport.h（期望空）--"
grep -n "friend auto" src/include/replication/tcp_transport.h || echo "  (empty: OK)"
echo "-- grep -nE 'ProbeReplicaServer|ReplicaProbeResult' src/include/replication/tcp_transport.h（期望空）--"
grep -nE "ProbeReplicaServer|ReplicaProbeResult" src/include/replication/tcp_transport.h || echo "  (empty: OK)"
echo "-- grep -n 'readiness.h' src/include/replication/tcp_transport.h（期望空）--"
grep -n "readiness.h" src/include/replication/tcp_transport.h || echo "  (empty: OK)"
echo "-- grep -n '#include \"replication/tcp_transport.h\"' src/replication/readiness.cpp（期望空）--"
grep -n '#include "replication/tcp_transport.h"' src/replication/readiness.cpp || echo "  (empty: OK)"
echo "-- grep -rn 'ProbeReplicaServer' src test（只剩 probe 文件 + 1 调用点 + 1 测试）--"
grep -rn "ProbeReplicaServer" src test | sed 's/^/  /'
echo

echo "== C. 依赖方向：readiness.cpp 纯判定、probe 文件是唯一 include tcp_transport.h 的探针 TU =="
echo "-- readiness.cpp includes --"
grep -n '^#include' src/replication/readiness.cpp | sed 's/^/  /'
echo "-- replica_probe.cpp includes --"
grep -n '^#include' src/replication/replica_probe.cpp | sed 's/^/  /'
echo "-- replica_readiness.cpp includes --"
grep -n '^#include' src/bustub_replica/replica_readiness.cpp | sed 's/^/  /'
echo

echo "== D. 61 兼容 API：dir1 S4b/S4c + phase6 A2/A3（公有段零改动）=="
grep -E "S4b|S4c" artifacts/ci/p2_2a_20261202/after/dir1_static.log | sed 's/^/  /'
grep -E "A2 |A3 " artifacts/ci/p2_2a_20261202/after/phase6_static.log | sed 's/^/  /'
echo "-- 公有段逐字节对比（备份副本 vs 当前；class ReplicaServer { → \" private:\"）--"
python3 - "$BASE/files/src/include/replication/tcp_transport.h" "src/include/replication/tcp_transport.h" <<'PY' | sed 's/^/  /'
import sys
from pathlib import Path


def public_section(p):
    t = Path(p).read_text(encoding="utf-8", newline="")
    s = t.index("class ReplicaServer {") + len("class ReplicaServer {")
    e = t.index("\n private:", s)
    return t[s:e]


a = public_section(sys.argv[1])
b = public_section(sys.argv[2])
print(f"public section bytes: {len(a)} -> {len(b)}")
print(f"PUBLIC_SECTION_IDENTICAL: {a == b}")
PY
echo

echo "== E. 产物：Linux/Windows 均含 replica_probe 编译产物 =="
ls -l build-linux/src/replication/CMakeFiles/bustub_replication.dir/replica_probe.cpp.o 2>/dev/null | sed 's/^/  /'
ls -l build/src/replication/CMakeFiles/bustub_replication.dir/replica_probe.cpp.obj 2>/dev/null | sed 's/^/  /'
echo

echo "== F. 测试/门禁摘要（详见 artifacts/ci/p2_2a_20261202/after/*.log）=="
grep -E "^\[==========\]|^\[  PASSED  \]|^\[  SKIPPED \] [0-9]+ test" \
  artifacts/ci/p2_2a_20261202/after/{replica_app,replication_protocol,recovery_e2e,metrics}_test.log |
  sed 's/^/  /'
echo "-- gates --"
grep -E "RESULT|static gate PASS|checks:" artifacts/ci/p2_2a_20261202/after/dir1_static.log |
  sed 's/^/  dir1: /'
grep -E "static gate PASS|PASS \(static only" artifacts/ci/p2_2a_20261202/after/phase6_static.log |
  sed 's/^/  phase6: /'
tail -1 artifacts/ci/p2_2a_20261202/after/format_files_7.log | sed 's/^/  format(files): /'
if [[ -s artifacts/ci/p2_2a_20261202/after/format_full_redlist.txt ]]; then
  echo "  format(full) rc=1：既有红名单（均非本批文件；P2-5b 处理）："
  sed 's/^/    /' artifacts/ci/p2_2a_20261202/after/format_full_redlist.txt
else
  echo "  format(full): redlist empty"
fi
tail -1 artifacts/ci/p2_2a_20261202/after/layers.log | sed 's/^/  layers: /'
echo "-- windows --"
grep -E "win-build|Building CXX|no work to do" artifacts/ci/p2_2a_20261202/after/win_bustub_replication.log |
  sed 's/^/  /'
grep -E "EXIT=|no work to do" artifacts/ci/p2_2a_20261202/after/win_bustub_replication_rerun.log 2>/dev/null |
  sed -E 's/^/  rerun: /'
echo

echo "== G. 头文件自足性（新头/改后 readiness 头可单独编译；probe TU 语法检查）=="
if command -v wsl >/dev/null 2>&1; then
  wsl -e bash -lc 'set -e; cd /mnt/c/Users/Administrator/Desktop/bustub-master; d=$(mktemp -d); printf "#include \"replication/replica_probe.h\"\nint main(){return 0;}\n" > "$d/probe_self.cc"; printf "#include \"replication/readiness.h\"\nint main(){return 0;}\n" > "$d/readiness_self.cc"; g++ -std=c++17 -Isrc/include -fsyntax-only "$d/probe_self.cc"; echo "  probe header self-contained: OK"; g++ -std=c++17 -Isrc/include -fsyntax-only "$d/readiness_self.cc"; echo "  readiness header self-contained: OK"; g++ -std=c++17 -Isrc/include -fsyntax-only src/replication/replica_probe.cpp; echo "  replica_probe.cpp syntax: OK"; rm -rf "$d"'
else
  mkdir -p /tmp/p2_2a_selfcheck
  printf '#include "replication/replica_probe.h"\nint main(){return 0;}\n' > /tmp/p2_2a_selfcheck/probe_self.cc
  printf '#include "replication/readiness.h"\nint main(){return 0;}\n' > /tmp/p2_2a_selfcheck/readiness_self.cc
  g++ -std=c++17 -Isrc/include -fsyntax-only /tmp/p2_2a_selfcheck/probe_self.cc &&
    echo "  probe header self-contained: OK"
  g++ -std=c++17 -Isrc/include -fsyntax-only /tmp/p2_2a_selfcheck/readiness_self.cc &&
    echo "  readiness header self-contained: OK"
  g++ -std=c++17 -Isrc/include -fsyntax-only src/replication/replica_probe.cpp &&
    echo "  replica_probe.cpp syntax: OK"
fi
echo
echo "[proof] 完成"
