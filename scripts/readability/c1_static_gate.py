#!/usr/bin/env python3
"""P2-5c（docs/整合/_drafts/49c_readability_p2.md §6.6 / 方向一 C1）：生产代码静态门禁。

C1 约束（此前只写在注释里，本脚本补成可执行门禁）：
  1) `src/**` 任何 C/C++ 文件不得 `#include` 测试崩溃点头 `test/support/crash_point.h`
     （生产 target 不能依赖测试基础设施）；
  2) `src/**` 任何代码不得引用 crash_point 测试符号（`crash_point::*`、
     `CrashPointId` / `CrashAction` / `ParseCrashPoint` / `kCrashExitCode` 等，
     以及 `bustub::replica::test` 命名空间）；
  3) 只报**代码**：注释里的说明文字（如 "生产代码不 include test/support/crash_point.h"）
     不算违规；字符串字面量里的文本也不算测试符号引用（include 路径本身除外）。

用法：
  python3 scripts/readability/c1_static_gate.py                  # 检查仓库 src/**
  python3 scripts/readability/c1_static_gate.py --root DIR       # 检查 DIR/src/**（自测/夹具用）
  python3 scripts/readability/c1_static_gate.py --self-test      # 自测（临时目录夹具，不写仓库）
  bash scripts/readability/c1_static_gate.sh                     # 薄包装（自动找 python3/python/py -3）

退出码：0 = 通过；1 = 有违规；2 = 参数/扫描错误。
本脚本只读仓库，不写任何文件（--self-test 也只写系统临时目录并在结束后删除）。
"""

from __future__ import annotations

import argparse
import re
import shutil
import sys
import tempfile
from pathlib import Path


CODE_SUFFIXES = (".cpp", ".cc", ".cxx", ".h", ".hpp", ".hh", ".inl")
INCLUDE_RE = re.compile(r"#[ \t]*include[ \t]*[<\"]([^>\"]+)[>\"]")

# 测试侧崩溃点基础设施（test/support/crash_point.h）里的符号；生产代码一律不得引用。
CRASH_POINT_SYMBOL_RE = re.compile(
    r"\b(?:"
    r"crash_point[ \t]*::"
    r"|CrashPointId|CrashAction|CrashPointName|CrashActionName|CrashPointCategory"
    r"|ParseCrashPoint|ParseCrashAction|AllCrashPoints"
    r"|kCrashPointEnv|kCrashActionEnv|kCrashTagEnv|kCrashExitCode|kCrashConfigErrorExitCode"
    r"|kCrashPointCount"
    r"|bustub[ \t]*::[ \t]*replica[ \t]*::[ \t]*test\b"
    r")\b"
)
# 测试头路径（允许 `test/support/crash_point.h` 或直接 `crash_point.h`）
CRASH_POINT_HEADER_BASENAME = "crash_point.h"


def _iter_src_files(root: Path):
    src = root / "src"
    if not src.is_dir():
        return []
    files = []
    for path in src.rglob("*"):
        if path.is_file() and path.suffix.lower() in CODE_SUFFIXES:
            files.append(path)
    return sorted(files)


def strip_comments(text: str, keep_strings: bool = True) -> str:
    """去掉 // 与 /* */ 注释（保留换行与字符位置）；keep_strings=False 时连字符串字面量一起抹掉。"""
    out = []
    i, n = 0, len(text)
    state = "code"  # code | line_comment | block_comment | string | char
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if ch == "/" and nxt == "/":
                state = "line_comment"
                out.append("  ")
                i += 2
                continue
            if ch == "/" and nxt == "*":
                state = "block_comment"
                out.append("  ")
                i += 2
                continue
            if ch == '"':
                state = "string"
                out.append(ch if keep_strings else " ")
                i += 1
                continue
            if ch == "'":
                state = "char"
                out.append(ch if keep_strings else " ")
                i += 1
                continue
            out.append(ch)
            i += 1
            continue
        if state == "line_comment":
            if ch == "\n":
                state = "code"
                out.append("\n")
            else:
                out.append(" ")
            i += 1
            continue
        if state == "block_comment":
            if ch == "*" and nxt == "/":
                state = "code"
                out.append("  ")
                i += 2
                continue
            out.append("\n" if ch == "\n" else " ")
            i += 1
            continue
        if state in ("string", "char"):
            quote = '"' if state == "string" else "'"
            if ch == "\\" and i + 1 < n:
                out.append("  " if not keep_strings else text[i:i + 2])
                i += 2
                continue
            if ch == quote:
                state = "code"
                out.append(ch if keep_strings else " ")
                i += 1
                continue
            if ch == "\n":  # 非法但容错：字符串不跨行（除转义续行）
                state = "code"
                out.append("\n")
                i += 1
                continue
            out.append(ch if (keep_strings and state == "string") else (" " if not keep_strings else ch))
            i += 1
            continue
    return "".join(out)


def _line_of(text: str, pos: int) -> int:
    return text.count("\n", 0, pos) + 1


def scan_file(path: Path, rel: str):
    """检查单个文件，返回违规列表（dict: path/line/kind/detail）。"""
    violations = []
    text = path.read_text(encoding="utf-8", errors="replace")

    # 1) include 检查：只去注释、保留字符串（include 路径在引号里）
    code_with_strings = strip_comments(text, keep_strings=True)
    for m in INCLUDE_RE.finditer(code_with_strings):
        target = m.group(1).strip().replace("\\", "/")
        if target.rsplit("/", 1)[-1] == CRASH_POINT_HEADER_BASENAME:
            violations.append(
                {
                    "path": rel,
                    "line": _line_of(code_with_strings, m.start()),
                    "kind": "c1_include",
                    "detail": (
                        f"生产代码 include 了测试崩溃点头 '{target}'（C1：测试钩子只允许测试装配方设置，"
                        "生产不 include test/support/crash_point.h）"
                    ),
                }
            )

    # 2) 测试符号检查：注释与字符串都抹掉（注释里说明规则不算违规）
    code_only = strip_comments(text, keep_strings=False)
    for m in CRASH_POINT_SYMBOL_RE.finditer(code_only):
        symbol = m.group(0).strip()
        violations.append(
            {
                "path": rel,
                "line": _line_of(code_only, m.start()),
                "kind": "c1_symbol",
                "detail": (
                    f"生产代码引用了测试崩溃点符号 '{symbol}'（C1：crash_point 是测试基础设施，"
                    "生产代码只能通过 RaftTestHooks 等 nullptr 默认的注入面配合测试）"
                ),
            }
        )
    return violations


def collect_violations(root: Path):
    files = _iter_src_files(root)
    violations = []
    for path in files:
        rel = path.relative_to(root).as_posix()
        violations.extend(scan_file(path, rel))
    return files, violations


def format_violation(v) -> str:
    return f"{v['path']}:{v['line']}: {v['kind']}: {v['detail']}"


def cmd_check(root: Path) -> int:
    files, violations = collect_violations(root)
    if not files:
        print(f"[c1] FAILED：没有在 {root / 'src'} 下找到 C/C++ 源文件（目录或仓库根不对？）", file=sys.stderr)
        return 2
    if violations:
        print(f"[c1] FAILED：src 下 {len(violations)} 处 C1 违规（扫描 {len(files)} 个文件）", file=sys.stderr)
        for v in violations:
            print(f"  FAIL {format_violation(v)}", file=sys.stderr)
        print(
            "[c1] 修复：测试崩溃点（crash_point.h / CrashPointId / crash_point::Hit 等）只能出现在 "
            "test/**；生产代码用 nullptr 默认的函数指针注入面（RaftTestHooks），由测试装配方设置。",
            file=sys.stderr,
        )
        return 1
    print(f"[c1] ok：src 下 {len(files)} 个文件，0 处 C1 违规（不 include crash_point.h / 不引用 crash_point 测试符号）")
    return 0


def _write(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")


def cmd_self_test() -> int:
    print("[c1] self-test：临时目录夹具（include / 符号 / 注释豁免）")
    results = []
    tmp = Path(tempfile.mkdtemp(prefix="p2_5c_c1_"))
    try:
        # case 1：干净生产代码 + 注释里出现规则说明 -> PASS
        clean = tmp / "clean"
        _write(
            clean / "src/replication/raft_node.cpp",
            '// 生产代码不 include test/support/crash_point.h；也不调用 crash_point::Hit(...)。\n'
            '#include "replication/raft_node.h"\n'
            "auto RaftNode::RecoverFromWal() -> bool { return true; }\n",
        )
        files, violations = collect_violations(clean)
        ok = len(files) == 1 and not violations
        results.append(ok)
        print(f"[c1] self-test {'PASS' if ok else 'FAIL'} 干净代码 + 注释说明不误报（violations={len(violations)}）")

        # case 2：include 测试头 -> 红
        bad_include = tmp / "bad_include"
        _write(
            bad_include / "src/replication/bad.cpp",
            '#include "test/support/crash_point.h"\nint main() { return 0; }\n',
        )
        _files, violations = collect_violations(bad_include)
        ok = any(v["kind"] == "c1_include" for v in violations)
        results.append(ok)
        print(f"[c1] self-test {'PASS' if ok else 'FAIL'} include test/support/crash_point.h -> c1_include")

        # case 3：引用测试符号 -> 红
        bad_symbol = tmp / "bad_symbol"
        _write(
            bad_symbol / "src/replication/bad.cpp",
            "void Probe() {\n  crash_point::Hit(CrashPointId::kP1);\n}\n",
        )
        _files, violations = collect_violations(bad_symbol)
        ok = any(v["kind"] == "c1_symbol" for v in violations)
        results.append(ok)
        print(f"[c1] self-test {'PASS' if ok else 'FAIL'} crash_point::Hit(...) -> c1_symbol")

        # case 4：字符串里出现符号文本 -> 不误报（不是代码引用）
        string_only = tmp / "string_only"
        _write(
            string_only / "src/replication/notes.cpp",
            'const char *kNote = "crash_point::Hit(CrashPointId::kP1) 只允许出现在 test/**";\n',
        )
        _files, violations = collect_violations(string_only)
        ok = not violations
        results.append(ok)
        print(f"[c1] self-test {'PASS' if ok else 'FAIL'} 字符串字面量不误报（violations={len(violations)}）")

        # case 5：test/** 下允许（本门禁不扫 test）
        only_test = tmp / "only_test"
        _write(only_test / "test/support/crash_point.cpp", '#include "test/support/crash_point.h"\n')
        files, violations = collect_violations(only_test)
        ok = not files and not violations
        results.append(ok)
        print(f"[c1] self-test {'PASS' if ok else 'FAIL'} test/** 不在扫描面（files={len(files)}）")

        ok_all = all(results)
        print(f"[c1] self-test {'PASS' if ok_all else 'FAIL'}：{sum(1 for r in results if r)}/{len(results)} 通过")
        return 0 if ok_all else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        prog="c1_static_gate.py",
        description="C1 静态门禁（P2-5c）：src/** 不 include test/support/crash_point.h、不引用 crash_point 测试符号",
    )
    parser.add_argument("--root", metavar="DIR", help="扫描根目录（默认仓库根；会扫 DIR/src/**）")
    parser.add_argument("--self-test", action="store_true", help="自测（临时目录夹具，不写仓库）")
    args = parser.parse_args(argv)

    if hasattr(sys.stdout, "reconfigure"):
        try:
            sys.stdout.reconfigure(encoding="utf-8", errors="replace")
            sys.stderr.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass

    if args.self_test:
        return cmd_self_test()

    root = Path(args.root).resolve() if args.root else Path(__file__).resolve().parents[2]
    if not root.is_dir():
        print(f"[c1] FAILED：扫描根目录不存在：{root}", file=sys.stderr)
        return 2
    try:
        return cmd_check(root)
    except OSError as exc:
        print(f"[c1] FAILED：读取源文件失败：{exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
