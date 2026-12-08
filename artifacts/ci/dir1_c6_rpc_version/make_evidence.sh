#!/usr/bin/env bash
# 生成 C6 证据：改动清单 / patch / 冻结面核对 / 备份校验日志。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$ROOT" || exit 1
EVID="$ROOT/artifacts/ci/dir1_c6_rpc_version"
BACKUP="/tmp/dir1_c6_backup"
mkdir -p "$EVID/patches"

# 1) 改动文件清单（相对备份基线逐文件 sha256 对比）
{
  echo -e "status\tfile\tsha256_after"
  while IFS= read -r line; do
    f="${line#*  ./}"
    before_hash="${line%%  *}"
    if [ -f "$ROOT/$f" ]; then
      # MSYS 里管道会继承/消费 while 的 stdin，这里显式 </dev/null（否则循环只跑 1 次）。
      after_hash="$(sha256sum "$ROOT/$f" < /dev/null | cut -d' ' -f1)"
      if [ "$before_hash" = "$after_hash" ]; then
        echo -e "UNCHANGED\t$f\t$after_hash"
      else
        echo -e "MODIFIED\t$f\t$after_hash"
      fi
    else
      echo -e "DELETED\t$f\t-"
    fi
  done < "$BACKUP/SHA256SUMS"
  f="test/replica/sql_rpc_version_test.cpp"
  echo -e "ADDED\t$f\t$(sha256sum "$ROOT/$f" < /dev/null | cut -d' ' -f1)"
  echo -e "ADDED\tartifacts/ci/dir1_c6_rpc_version/make_backup.sh\t$(sha256sum "$EVID/make_backup.sh" < /dev/null | cut -d' ' -f1)"
  echo -e "ADDED\tartifacts/ci/dir1_c6_rpc_version/run_regression.sh\t$(sha256sum "$EVID/run_regression.sh" < /dev/null | cut -d' ' -f1)"
} > "$EVID/changed_files.tsv"

# 2) 逐文件 patch（改动文件 + 新文件）
for f in src/include/replication/client_messages.h src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp; do
  out="$EVID/patches/$(echo "$f" | tr '/' '_').patch"
  diff -u "$BACKUP/$f" "$ROOT/$f" > "$out" 2>&1 || true
done
cp -p "$ROOT/test/replica/sql_rpc_version_test.cpp" "$EVID/patches/sql_rpc_version_test.cpp.new"
{
  echo "=== 修改文件：diff -u 基线 → 当前（行数统计）==="
  for p in "$EVID"/patches/*.patch; do
    echo "$(basename "$p"): +$(grep -c '^+' "$p") / -$(grep -c '^-' "$p") lines"
  done
  echo
  echo "=== 新增测试文件 ==="
  wc -l "$ROOT/test/replica/sql_rpc_version_test.cpp"
} > "$EVID/diff_stats.txt"

# 3) 备份校验日志
( cd "$BACKUP" && sha256sum -c SHA256SUMS ) > "$EVID/backup_verify.log" 2>&1
echo "backup_sha256_ok=$?" >> "$EVID/backup_verify.log"

# 4) 冻结面 before/after 对比（expect：只允许 wire 头的 3 个 C6 文件变化）
{
  echo "==== frozen surface before (备份时) ===="
  cat "$BACKUP/frozen_surface_before.txt"
  echo
  echo "==== frozen surface after ===="
  cat "$EVID/frozen_surface_after.txt"
  echo
  echo "==== CMake core / 61 API 基线 / disk 25 manifest 是否逐字未变 ===="
  grep -v '^==' "$BACKUP/frozen_surface_before.txt" | grep -E 'CMake|CMakeLists|public_api_61|disk_format' > /tmp/c6_frozen_before.tsv
  grep -v '^==' "$EVID/frozen_surface_after.txt" | grep -E 'CMake|CMakeLists|public_api_61|disk_format' > /tmp/c6_frozen_after.tsv
  if diff -q /tmp/c6_frozen_before.tsv /tmp/c6_frozen_after.tsv >/dev/null; then
    echo "RESULT: PASS（CMake 核心 / 61 API 基线 / disk 25 manifest hash 全部逐字未变）"
  else
    echo "RESULT: FAIL"
    diff -u /tmp/c6_frozen_before.tsv /tmp/c6_frozen_after.tsv
  fi
} > "$EVID/frozen_surface_compare.txt" 2>&1

# 5) wire 既有字段顺序核对：legacy 编码函数仍只写旧字段（尾部字段只在 >=v2 时写）
{
  echo "==== SqlRequest 编码（C6 后）===="
  sed -n '/auto EncodeSqlRequest/,/^}/p' "$ROOT/src/replication/tcp_transport.cpp"
  echo
  echo "==== SqlReply 编码（C6 后）===="
  sed -n '/auto EncodeSqlReply/,/^}/p' "$ROOT/src/replication/tcp_transport.cpp"
} > "$EVID/wire_field_order_evidence.txt"

# 6) 关键代码位置索引
{
  echo "kProtocolHello/kProtocolReply enum: $(grep -n 'kProtocolHello = 23' src/replication/tcp_transport.cpp)"
  echo "server hello 处理: $(grep -n 'if (type == MsgType::kProtocolHello)' src/replication/tcp_transport.cpp)"
  echo "server SQL 版本判定: $(grep -n 'sql rpc protocol version mismatch' src/replication/tcp_transport.cpp | head -3)"
  echo "client 协商: $(grep -n 'auto TcpTransport::EnsureSqlProtocolVersion' src/replication/tcp_transport.cpp)"
  echo "client 回退点: $(grep -n 'legacy fallback reconnect failed' src/replication/tcp_transport.cpp)"
  echo "client SqlQuery 校验: $(grep -n 'but reply declares v' src/replication/tcp_transport.cpp)"
  echo "SqlRequest 可选尾解码: $(grep -n '缺失 = 1（兼容旧 client' src/replication/tcp_transport.cpp)"
} > "$EVID/code_index.txt"

echo "== evidence generated =="
cat "$EVID/changed_files.tsv"
echo
cat "$EVID/diff_stats.txt"
echo
tail -3 "$EVID/backup_verify.log"
echo
cat "$EVID/frozen_surface_compare.txt" | tail -3
echo
cat "$EVID/code_index.txt"
