#!/usr/bin/env bash
# 用与 build-linux 相同的编译命令 + -Wall -Wextra -Werror 做纯语法/告警检查（不写产物）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$ROOT" || exit 1
OUT="$ROOT/artifacts/ci/dir1_c6_rpc_version/logs/werror_check.log"
: > "$OUT"
fail=0
check() {
  local obj="$1" src="$2" tag="$3"
  local cmd
  cmd="$(ninja -C build-linux -t commands "$obj" 2>/dev/null | tail -1)"
  if [[ -z "$cmd" ]]; then
    echo "MISSING compile command for $obj" >> "$OUT"
    fail=1
    return
  fi
  # 去掉 -o <obj> -c <src>，换成 -fsyntax-only -Wall -Wextra -Werror；
  # 同时去掉依赖文件参数（-fsyntax-only 下 -MF 会要求目录存在）。
  cmd="$(printf '%s' "$cmd" | sed -E 's/ -MD//; s/ -MT [^ ]+//; s/ -MF [^ ]+//')"
  cmd="${cmd%% -o *} -fsyntax-only -Wall -Wextra -Werror -Wno-deprecated-declarations \
       -Wno-comment -Wno-unused-parameter -Wno-unused-but-set-variable $src"
  echo "== [$tag] $src" >> "$OUT"
  if bash -c "$cmd" >> "$OUT" 2>&1; then
    echo "PASS $tag" >> "$OUT"
  else
    echo "FAIL $tag" >> "$OUT"
    fail=1
  fi
}
check "src/replication/CMakeFiles/bustub_replication.dir/tcp_transport.cpp.o" \
      "src/replication/tcp_transport.cpp" "tcp_transport.cpp"
check "test/CMakeFiles/sql_rpc_version_test.dir/replica/sql_rpc_version_test.cpp.o" \
      "test/replica/sql_rpc_version_test.cpp" "sql_rpc_version_test.cpp"
echo "WERROR_FAIL=$fail" >> "$OUT"
tail -8 "$OUT"
exit "$fail"
