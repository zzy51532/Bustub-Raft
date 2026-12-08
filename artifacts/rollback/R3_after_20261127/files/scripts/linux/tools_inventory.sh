#!/usr/bin/env bash
# 测试工具盘点：哪些能用、版本、perf 是否真的可跑
echo "== 工具 =="
for t in g++ cmake ninja ctest gdb strace ltrace perf valgrind clang++ \
         cppcheck lcov gcov time fio tcpdump lsof iotop; do
  p=$(command -v "$t" 2>/dev/null || true)
  if [ -n "$p" ]; then
    printf '  %-10s %s\n' "$t" "$p"
  else
    printf '  %-10s MISSING\n' "$t"
  fi
done

echo
echo "== 版本 =="
g++ --version | head -1
cmake --version | head -1
gdb --version 2>/dev/null | head -1
ctest --version | head -1

echo
echo "== perf 实测 =="
perf --version 2>&1 | head -1
perf stat -e cycles true 2>&1 | tail -3

echo
echo "== sanitizer 支持 =="
echo 'int main(){return 0;}' > /tmp/san_probe.c
if g++ -fsanitize=address /tmp/san_probe.c -o /tmp/san_probe 2>/dev/null; then echo "  ASan OK"; else echo "  ASan NO"; fi
if g++ -fsanitize=thread /tmp/san_probe.c -o /tmp/san_probe 2>/dev/null; then echo "  TSan OK"; else echo "  TSan NO"; fi
if g++ -fsanitize=undefined /tmp/san_probe.c -o /tmp/san_probe 2>/dev/null; then echo "  UBSan OK"; else echo "  UBSan NO"; fi
rm -f /tmp/san_probe /tmp/san_probe.c
