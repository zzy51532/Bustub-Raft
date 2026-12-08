#!/usr/bin/env bash
# 只读诊断 build-linux 归档完整性（P2-3 S0 并发 build 疑似损坏 libbustub.a）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT/build-linux" || exit 1
echo "== date =="; date
echo "== archives =="
for a in lib/*.a; do
  printf '%-45s %12s  ' "$a" "$(stat -c %s "$a")"
  if ar t "$a" >/dev/null 2>/tmp/arerr; then
    echo "OK ($(ar t "$a" | wc -l) members)"
  else
    echo "BAD: $(head -2 /tmp/arerr | tr '\n' ' ')"
  fi
done
echo
echo "== libbustub.a stat =="
stat -c 'size=%s mtime=%y ctime=%z' lib/libbustub.a 2>/dev/null
echo
echo "== ninja log tail =="
tail -5 .ninja_log 2>/dev/null
echo
echo "== 当前是否有 build 进程 =="
ps -eo pid,etime,args | grep -E 'ninja|cc1plus|ld\.bfd|c\+\+ ' | grep -v grep | head -5 || true
