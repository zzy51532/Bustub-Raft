#!/usr/bin/env python3
"""P2-5a（docs/整合/49 §6）：复制/副本层"代码形状" ratchet 门禁（纯标准库，只读仓库）。

检查维度（scope 与 scripts/linux/format_check.sh 保持一致，legacy 目录排除）：
  - 函数长度：新/改动文件里的函数超过 120 行           -> 硬失败；
  - 嵌套深度：新/改动文件里的函数体内最大块嵌套 > 3    -> 硬失败；
  - 文件长度：新/改动文件超过 1000 行                   -> 硬失败；
  - 错误 API：`std::string *error` 计数                  -> 只提示不阻断（P2-3 ratchet 观察项）；
  - TODO：计数与清单，新增 TODO 建议带 owner            -> 只提示不阻断。

ratchet 语义（与 format_check.sh 的 clean/debt 同构）：
  - 基线 scripts/readability/code_shape_baseline.json 记录现有债务文件（长函数/深嵌套/长文件/
    错误 API/TODO）及其 sha256；
  - 基线内、内容未变（sha256 相同）的债务文件整文件豁免；
  - 基线内、内容已变的文件逐函数与基线比较：已有长函数只能变短/不变深，新增函数必须
    满足阈值，文件长度不得超过上限（只卡"新增/变差"，不强制一次还清历史债）；
  - 基线外的新文件：完全按阈值检查（从零开始，不得带债）；
  - --update-baseline 只允许减债：任何结构债务增加（新长函数/函数变长/嵌套变深/文件变长）
    都拒绝写入并以退出码 2 结束。

用法：
  python3 scripts/readability/code_shape_check.py --report           # 只读报告：当前排行 + 基线概况（不失败）
  python3 scripts/readability/code_shape_check.py --check            # CI/提交前：只卡新增/变差（默认模式）
  python3 scripts/readability/code_shape_check.py --files FILE...    # 只检查指定文件（可配合 --check/--report）
  python3 scripts/readability/code_shape_check.py --update-baseline  # 维护者重建基线（只减不增）
  python3 scripts/readability/code_shape_check.py --self-test        # 自测：内存样例集 + ratchet 逻辑（不写仓库）
  bash scripts/readability/code_shape_check.sh --check               # 薄包装（自动找 python3/python/py -3）

退出码：0 = 通过/报告完成；1 = 有阻断违规；2 = 参数、基线或扫描错误。
本脚本除 --update-baseline 写基线 JSON 外不写任何文件（--self-test 只在内存里构造样例）。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from pathlib import Path

# ---------------------------------------------------------------------------
# 常量：阈值、scope、基线位置
# ---------------------------------------------------------------------------

SCHEMA_VERSION = 1
BASELINE_REL = Path("scripts/readability/code_shape_baseline.json")

FUNCTION_LINES_MAX = 120  # 新/改动文件函数行数上限
NESTING_MAX = 3  # 新/改动文件函数体内块嵌套上限
FILE_LINES_MAX = 1000  # 新/改动文件行数上限

# scope 与 format_check.sh 相同：只覆盖复制/副本层，不碰全仓。
SCOPE_PATTERNS = (
    "src/replication/**/*.cpp",
    "src/include/replication/**/*.h",
    "src/bustub_replica/**/*.cpp",
    "src/include/bustub_replica/**/*.h",
    "test/replica/**/*.cpp",
    "test/recovery/**/*.cpp",
    "test/support/**/*.cpp",
    "test/support/**/*.h",
)
# 相对路径包含这些片段即排除（P2-4 起 legacy 迁移目录不应再被本门禁计债）。
EXCLUDED_SUBSTRINGS = ("/legacy/",)
CODE_SUFFIXES = (".cpp", ".cc", ".cxx", ".h", ".hpp")

ERROR_API_RE = re.compile(r"std::string\s*\*\s*[A-Za-z_]\w*")
TODO_RE = re.compile(r"(?<![\w])(TODO|FIXME|XXX|HACK)(?![\w])")
TODO_OWNER_RE = re.compile(r"(?:TODO|FIXME|XXX|HACK)\s*\([^()]+\)")

# 函数名位置上出现这些"名字"时说明花括号属于控制流/声明，不是函数体。
CONTROL_NAMES = {
    "if",
    "for",
    "while",
    "switch",
    "catch",
    "return",
    "sizeof",
    "alignof",
    "decltype",
    "static_assert",
    "noexcept",
    "throw",
    "new",
    "delete",
    "typeid",
    "requires",
    "constexpr",
    "consteval",
    "co_await",
    "co_return",
    "co_yield",
    "do",
    "else",
    "assert",
    "defined",
    "alignas",
    "template",
    "void",
    "int",
    "bool",
}

HEADER_LOOKBACK = 4000  # 找函数头时最多回看多少字符（防御性上限）


# ---------------------------------------------------------------------------
# 源码预处理：去注释 / 去字符串字面量（保留换行与其余字符位置）
# ---------------------------------------------------------------------------


def strip_comments_and_strings(text: str) -> str:
    """把注释与字符串/字符字面量替换为空格，保留换行，便于按花括号配对。"""
    out = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        # 行注释
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
            continue
        # 块注释
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            out.append(" ")
            out.append(" ")
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append(" ")
                out.append(" ")
                i += 2
            continue
        # 字符串 / 字符字面量（不含 raw string）
        if ch in ('"', "'"):
            quote = ch
            out.append(" ")
            i += 1
            while i < n:
                cur = text[i]
                if cur == "\\":
                    out.append(" ")
                    i += 1
                    if i < n:
                        out.append("\n" if text[i] == "\n" else " ")
                        i += 1
                    continue
                if cur == "\n":  # 未闭合字面量：保守起见在行尾退出
                    out.append("\n")
                    i += 1
                    break
                if cur == quote:
                    out.append(" ")
                    i += 1
                    break
                out.append(" ")
                i += 1
            continue
        # raw string：R"delim(...)delim"，整体抹掉
        if (
            ch == "R"
            and i + 1 < n
            and text[i + 1] == '"'
            and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_"))
        ):
            j = i + 2
            delim = []
            while j < n and text[j] not in "(\n" and len(delim) < 16:
                delim.append(text[j])
                j += 1
            if j < n and text[j] == "(":
                end_seq = ")" + "".join(delim) + '"'
                close = text.find(end_seq, j + 1)
                end = n if close < 0 else close + len(end_seq)
                for k in range(i, end):
                    out.append("\n" if text[k] == "\n" else " ")
                i = end
                continue
            out.append(" ")
            i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


# ---------------------------------------------------------------------------
# 函数识别：花括号配对 + 函数头启发式
# ---------------------------------------------------------------------------


def _line_of(text: str, pos: int) -> int:
    return text.count("\n", 0, pos) + 1


def _header_start(stripped: str, brace: int) -> int:
    """从花括号向前找到上一条语句/块的边界，返回函数头起点。"""
    lo = max(0, brace - HEADER_LOOKBACK)
    i = brace - 1
    while i >= lo:
        if stripped[i] in ";{}":
            return i + 1
        i -= 1
    return lo


def _cut_initializer_list(header: str) -> str:
    """截掉构造函数初始化列表：参数表右括号之后的第一个顶层 ':' 处截断。"""
    depth = 0
    seen_params_close = False
    i = 0
    while i < len(header):
        ch = header[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                seen_params_close = True
        elif ch == ":" and depth == 0:
            if i + 1 < len(header) and header[i + 1] == ":":
                i += 2
                continue
            if seen_params_close:
                return header[:i]
        i += 1
    return header


def _strip_trailing_suffixes(header: str) -> str:
    """去掉函数头尾部的 const/volatile/noexcept/override/final/属性/尾置返回类型。"""
    s = header.strip()
    while True:
        before = s
        s = re.sub(r"\s*(?:\bconst\b|\bvolatile\b|\boverride\b|\bfinal\b)\s*$", "", s)
        s = re.sub(r"\s*\bnoexcept\s*(?:\([^()]*\))?\s*$", "", s)
        s = re.sub(r"\s*__attribute__\s*\(\([^()]*\)\)\s*$", "", s)
        s = re.sub(r"\s*\[\[[^\]]*\]\]\s*$", "", s)
        s = re.sub(r"\s*->\s*[A-Za-z_][\w:<>,*&\s]*$", "", s)
        s = s.rstrip()
        if s == before:
            return s


def parse_function(stripped: str, start: int, brace: int):
    """判断 stripped[start:brace] 是否函数头；是则返回 (函数名, 名字结束位置)。"""
    header = _cut_initializer_list(re.sub(r"^\s*(?:public|private|protected)\s*:", "", stripped[start:brace]))
    s = _strip_trailing_suffixes(header)
    if not s.endswith(")"):
        return None
    # 从右往左配对这个最后一个 ')'
    depth = 0
    open_idx = None
    for i in range(len(s) - 1, -1, -1):
        ch = s[i]
        if ch == ")":
            depth += 1
        elif ch == "(":
            depth -= 1
            if depth == 0:
                open_idx = i
                break
    if open_idx is None or open_idx == 0:
        return None
    prefix = s[:open_idx]
    tail = prefix.rstrip()
    if not tail:
        return None
    # 赋值/lambda/调用/数组声明等排除
    if tail[-1] in "=,.;([{":
        return None
    if "]" in tail[-2:] or ")" in tail[-2:]:
        return None
    if "#" in prefix or prefix.rstrip().endswith("\\"):
        return None
    name = None
    m = re.search(r"operator\s*([^\s(]+)\s*$", prefix)
    if m:
        name = "operator" + m.group(1)
    else:
        m = re.search(r"([~A-Za-z_]\w*)\s*$", prefix)
        if m:
            name = m.group(1)
    if not name or name in CONTROL_NAMES:
        return None
    return name


def _prev_is_initializer_brace(stripped: str, pos: int) -> bool:
    """判断 pos 处的 '{' 是否是花括号初始化（= {..} / f({..}) / return {..}），不算块嵌套。"""
    i = pos - 1
    while i >= 0 and stripped[i] in " \t\r\n":
        i -= 1
    if i < 0:
        return False
    if stripped[i] in "=(,":
        return True
    word = stripped[max(0, i - 8) : i + 1].rstrip()
    return word.endswith("return") or word.endswith("co_return")


def _max_nesting(stripped: str, open_brace: int, close_brace: int) -> int:
    """函数体内最大块嵌套深度（花括号初始化不计入）。"""
    depth = 0
    mx = 0
    i = open_brace + 1
    while i < close_brace:
        ch = stripped[i]
        if ch == "{":
            if not _prev_is_initializer_brace(stripped, i):
                depth += 1
                if depth > mx:
                    mx = depth
        elif ch == "}":
            if depth > 0:
                depth -= 1
        i += 1
    return mx


def analyze_text(text: str):
    """扫描一段 C++ 源码，返回文件行数与函数/错误 API/TODO 统计。"""
    stripped = strip_comments_and_strings(text)
    file_lines = len(text.splitlines())

    matches = {}
    stack = []
    for idx, ch in enumerate(stripped):
        if ch == "{":
            stack.append(idx)
        elif ch == "}":
            if stack:
                matches[stack.pop()] = idx

    functions = []
    line_to_text = text.splitlines()
    for open_brace in sorted(matches):
        close_brace = matches[open_brace]
        start = _header_start(stripped, open_brace)
        name = parse_function(stripped, start, open_brace)
        if name is None:
            continue
        name_pos = stripped.rfind(name, start, open_brace)
        start_line = _line_of(stripped, name_pos) if name_pos >= 0 else _line_of(stripped, open_brace)
        end_line = _line_of(stripped, close_brace)
        # 函数头指纹：去掉空白后取 sha1 前 16 位。仅用于基线匹配（函数体编辑不受影响，
        # 在长文件/测试文件里插入新函数也不会让同名的既有长函数错位成"新长函数"）。
        header_norm = re.sub(r"\s+", "", stripped[start:open_brace])
        signature = hashlib.sha1(header_norm.encode("utf-8", "replace")).hexdigest()[:16]
        functions.append(
            {
                "name": name,
                "sig": signature,
                "start_line": start_line,
                "lines": end_line - start_line + 1,
                "nesting": _max_nesting(stripped, open_brace, close_brace),
            }
        )

    # 同名函数按出现顺序编号（重载/同名定义靠 index 区分，供基线匹配）。
    seen = {}
    for fn in functions:
        key = fn["name"]
        seen[key] = seen.get(key, 0) + 1
        fn["index"] = seen[key]

    todos = []
    for ln, line in enumerate(line_to_text, start=1):
        if TODO_RE.search(line):
            todos.append({"line": ln, "text": line.strip()})

    return {
        "lines": file_lines,
        "functions": functions,
        "error_api": len(ERROR_API_RE.findall(stripped)),
        "todos": todos,
    }


# ---------------------------------------------------------------------------
# scope / 文件读取 / sha256
# ---------------------------------------------------------------------------


def sha256_of(path: Path) -> str:
    h = hashlib.sha256()
    h.update(path.read_bytes())
    return h.hexdigest()


def iter_scope_files(root: Path):
    """返回 scope 内所有源文件的相对路径（posix 风格，排序去重）。"""
    found = set()
    for pattern in SCOPE_PATTERNS:
        for path in root.glob(pattern):
            if not path.is_file():
                continue
            if path.suffix.lower() not in CODE_SUFFIXES:
                continue
            rel = path.relative_to(root).as_posix()
            if any(seg in "/" + rel for seg in EXCLUDED_SUBSTRINGS):
                continue
            found.add(rel)
    return sorted(found)


def read_source(root: Path, rel: str) -> str:
    return (root / rel).read_text(encoding="utf-8", errors="replace")


# ---------------------------------------------------------------------------
# 基线读写
# ---------------------------------------------------------------------------


class ShapeError(Exception):
    pass


def load_baseline(path: Path):
    if not path.is_file():
        return None
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise ShapeError(f"基线 JSON 读取/解析失败：{path}：{exc}")
    if not isinstance(data, dict) or data.get("schema") != SCHEMA_VERSION:
        raise ShapeError(f"基线 JSON schema 不匹配（期望 {SCHEMA_VERSION}）：{path}")
    if not isinstance(data.get("files"), dict):
        raise ShapeError(f"基线 JSON 缺少 files 字典：{path}")
    return data


def build_file_entry(text: str) -> dict:
    info = analyze_text(text)
    long_functions = [
        {
            "name": fn["name"],
            "index": fn["index"],
            "sig": fn["sig"],
            "start_line": fn["start_line"],
            "lines": fn["lines"],
            "nesting": fn["nesting"],
        }
        for fn in info["functions"]
        if fn["lines"] > FUNCTION_LINES_MAX or fn["nesting"] > NESTING_MAX
    ]
    max_lines = max((fn["lines"] for fn in info["functions"]), default=0)
    max_nesting = max((fn["nesting"] for fn in info["functions"]), default=0)
    entry = {
        "lines": info["lines"],
        "max_function_lines": max_lines,
        "max_nesting": max_nesting,
        "error_api": info["error_api"],
        "todos": len(info["todos"]),
        "long_functions": long_functions,
    }
    return entry


def has_debt(entry: dict) -> bool:
    return bool(entry["long_functions"]) or entry["lines"] > FILE_LINES_MAX or entry["error_api"] > 0 or entry["todos"] > 0


def build_baseline(root: Path, scope, sha_map=None) -> dict:
    files = {}
    for rel in scope:
        text = read_source(root, rel)
        entry = build_file_entry(text)
        if not has_debt(entry):
            continue
        entry["sha256"] = sha_map[rel] if sha_map and rel in sha_map else sha256_of(root / rel)
        files[rel] = entry
    base = {
        "schema": SCHEMA_VERSION,
        "generated_by": "scripts/readability/code_shape_check.py --update-baseline",
        "thresholds": {
            "function_lines": FUNCTION_LINES_MAX,
            "nesting": NESTING_MAX,
            "file_lines": FILE_LINES_MAX,
        },
        "scope": {"patterns": list(SCOPE_PATTERNS), "excluded": list(EXCLUDED_SUBSTRINGS)},
        "files": files,
    }
    base["summary"] = summarize_baseline(base)
    return base


def summarize_baseline(data: dict) -> dict:
    files = data.get("files", {})
    debt_functions = sum(len(v.get("long_functions", [])) for v in files.values())
    long_functions = sum(
        1 for v in files.values() for fn in v.get("long_functions", []) if fn.get("lines", 0) > FUNCTION_LINES_MAX
    )
    deep_functions = sum(
        1 for v in files.values() for fn in v.get("long_functions", []) if fn.get("nesting", 0) > NESTING_MAX
    )
    long_files = sum(1 for v in files.values() if v.get("lines", 0) > FILE_LINES_MAX)
    error_api = sum(v.get("error_api", 0) for v in files.values())
    todos = sum(v.get("todos", 0) for v in files.values())
    return {
        "debt_files": len(files),
        "debt_functions": debt_functions,
        "long_functions": long_functions,
        "deep_functions": deep_functions,
        "long_files": long_files,
        "error_api": error_api,
        "todos": todos,
    }


# ---------------------------------------------------------------------------
# 单文件判定：strict（基线外新文件） / ratchet（基线内已改动文件）
# ---------------------------------------------------------------------------


def _violation(rel: str, line: int, kind: str, detail: str) -> dict:
    return {"path": rel, "line": line, "kind": kind, "detail": detail}


def check_strict(rel: str, info: dict):
    violations = []
    warnings = []
    for fn in info["functions"]:
        if fn["lines"] > FUNCTION_LINES_MAX:
            violations.append(
                _violation(
                    rel,
                    fn["start_line"],
                    "function_lines",
                    f"{fn['name']} 有 {fn['lines']} 行 > {FUNCTION_LINES_MAX} 行（新文件/无基线债务，必须拆分）",
                )
            )
        if fn["nesting"] > NESTING_MAX:
            violations.append(
                _violation(
                    rel,
                    fn["start_line"],
                    "nesting",
                    f"{fn['name']} 嵌套 {fn['nesting']} > {NESTING_MAX}（新文件/无基线债务，必须降嵌套）",
                )
            )
    if info["lines"] > FILE_LINES_MAX:
        violations.append(
            _violation(rel, 1, "file_lines", f"文件 {info['lines']} 行 > {FILE_LINES_MAX} 行（新文件，必须拆分）")
        )
    if info["error_api"] > 0:
        warnings.append(
            _violation(
                rel,
                1,
                "error_api",
                f"新增 std::string *error {info['error_api']} 处（只提示不阻断；P2-3 后新代码应走 Status）",
            )
        )
    for todo in info["todos"]:
        if not TODO_OWNER_RE.search(todo["text"]):
            warnings.append(
                _violation(rel, todo["line"], "todo", "新增 TODO 未标注 owner（建议 TODO(name)）")
            )
    return violations, warnings


def match_debt_functions(current_functions, base_functions):
    """把当前函数与基线债务函数配对。

    第一轮按 (name, sig) 精确匹配（函数体编辑/插入新函数都不影响）；剩下的同名函数按出现
    顺序兜底配对（签名改名等），多出来的当前函数视为新增。返回 (pairs, new_functions)。
    """
    pool = {}
    for idx, base_fn in enumerate(base_functions):
        pool.setdefault((base_fn.get("name"), base_fn.get("sig")), []).append(idx)
    used = set()
    pairs = []
    unmatched_current = []
    for fn in current_functions:
        bucket = pool.get((fn.get("name"), fn.get("sig")))
        if bucket:
            base_idx = bucket.pop(0)
            used.add(base_idx)
            pairs.append((fn, base_functions[base_idx]))
        else:
            unmatched_current.append(fn)
    base_by_name = {}
    for idx, base_fn in enumerate(base_functions):
        if idx not in used:
            base_by_name.setdefault(base_fn.get("name"), []).append(idx)
    current_by_name = {}
    for fn in unmatched_current:
        current_by_name.setdefault(fn.get("name"), []).append(fn)
    leftovers = []
    for name, indices in base_by_name.items():
        candidates = current_by_name.get(name, [])
        for base_idx, fn in zip(indices, candidates):
            pairs.append((fn, base_functions[base_idx]))
        leftovers.extend(candidates[len(indices) :])
    for name, functions in current_by_name.items():
        if name not in base_by_name:
            leftovers.extend(functions)
    return pairs, leftovers


def check_ratchet(rel: str, info: dict, base_entry: dict):
    violations = []
    warnings = []
    pairs, new_functions = match_debt_functions(info["functions"], base_entry.get("long_functions", []))
    for fn, allowed in pairs:
        base_lines = int(allowed.get("lines", 0))
        base_nesting = int(allowed.get("nesting", 0))
        if fn["lines"] > base_lines:
            violations.append(
                _violation(
                    rel,
                    fn["start_line"],
                    "function_lines",
                    f"{fn['name']} 从基线 {base_lines} 行变长到 {fn['lines']} 行"
                    f"（上限 {FUNCTION_LINES_MAX}；债务只减不增）",
                )
            )
        if fn["nesting"] > base_nesting:
            violations.append(
                _violation(
                    rel,
                    fn["start_line"],
                    "nesting",
                    f"{fn['name']} 嵌套从基线 {base_nesting} 变深到 {fn['nesting']}"
                    f"（上限 {NESTING_MAX}；债务只减不增）",
                )
            )
    for fn in new_functions:
        if fn["lines"] > FUNCTION_LINES_MAX:
            violations.append(
                _violation(
                    rel,
                    fn["start_line"],
                    "function_lines",
                    f"新增长函数 {fn['name']} 有 {fn['lines']} 行 > {FUNCTION_LINES_MAX} 行",
                )
            )
        if fn["nesting"] > NESTING_MAX:
            violations.append(
                _violation(
                    rel,
                    fn["start_line"],
                    "nesting",
                    f"新增深嵌套 {fn['name']} 嵌套 {fn['nesting']} > {NESTING_MAX}",
                )
            )
    file_limit = max(FILE_LINES_MAX, int(base_entry.get("lines", 0)))
    if info["lines"] > file_limit:
        violations.append(
            _violation(
                rel,
                1,
                "file_lines",
                f"文件从基线 {base_entry.get('lines', 0)} 行增到 {info['lines']} 行 > 上限 {file_limit}",
            )
        )
    base_error_api = int(base_entry.get("error_api", 0))
    if info["error_api"] > base_error_api:
        warnings.append(
            _violation(
                rel,
                1,
                "error_api",
                f"std::string *error 从基线 {base_error_api} 处增到 {info['error_api']} 处（只提示不阻断）",
            )
        )
    base_todos = int(base_entry.get("todos", 0))
    if len(info["todos"]) > base_todos:
        warnings.append(
            _violation(rel, 1, "todo", f"TODO 从基线 {base_todos} 处增到 {len(info['todos'])} 处（只提示不阻断）")
        )
    return violations, warnings


# ---------------------------------------------------------------------------
# 各模式实现
# ---------------------------------------------------------------------------


def select_files(root: Path, files_arg):
    if files_arg:
        rels = []
        for f in files_arg:
            path = Path(f)
            if path.is_dir():
                raise ShapeError(f"--files 只接受文件：{f}")
            rel = path.resolve().relative_to(root.resolve()).as_posix() if path.is_absolute() else Path(f).as_posix()
            if not (root / rel).is_file():
                raise ShapeError(f"--files 指定的文件不存在：{f}")
            if (root / rel).suffix.lower() not in CODE_SUFFIXES:
                raise ShapeError(f"--files 只接受 C/C++ 源文件：{f}")
            rels.append(rel)
        return sorted(set(rels))
    scope = iter_scope_files(root)
    if not scope:
        raise ShapeError("scope 没有匹配到任何源文件（脚本损坏或工作目录不对？）")
    return scope


def evaluate(root: Path, scope, baseline):
    """对 scope 内文件做一次完整判定，返回统计与违规。"""
    stats = {
        "files": len(scope),
        "exempt": 0,
        "ratcheted": 0,
        "strict": 0,
        "deleted_baseline_files": [],
    }
    violations = []
    warnings = []
    for rel in scope:
        info = analyze_text(read_source(root, rel))
        base_entry = baseline["files"].get(rel) if baseline else None
        if base_entry is not None:
            sha = sha256_of(root / rel)
            if sha == base_entry.get("sha256"):
                stats["exempt"] += 1
                continue
            stats["ratcheted"] += 1
            viol, warn = check_ratchet(rel, info, base_entry)
        else:
            stats["strict"] += 1
            viol, warn = check_strict(rel, info)
        violations.extend(viol)
        warnings.extend(warn)
    if baseline:
        for rel in baseline["files"]:
            if not (root / rel).is_file():
                stats["deleted_baseline_files"].append(rel)
    return stats, violations, warnings


def current_metrics(root: Path, scope):
    rows = []
    for rel in scope:
        info = analyze_text(read_source(root, rel))
        max_lines = max((fn["lines"] for fn in info["functions"]), default=0)
        max_nesting = max((fn["nesting"] for fn in info["functions"]), default=0)
        rows.append((rel, info, max_lines, max_nesting))
    return rows


def format_violation(v: dict) -> str:
    return f"{v['path']}:{v['line']}: {v['kind']}: {v['detail']}"


def print_warnings(warnings, limit=30):
    if not warnings:
        return
    print(f"[shape] WARN：{len(warnings)} 条提示（不阻断）")
    for warn in warnings[:limit]:
        print(f"  WARN {format_violation(warn)}")
    if len(warnings) > limit:
        print(f"  ...（其余 {len(warnings) - limit} 条省略）")


def describe_scope(root: Path, scope) -> str:
    return f"scope {len(scope)} 个文件（复制/副本层 8 组 pattern，legacy 排除）"


def cmd_report(root: Path, scope, baseline) -> int:
    print("[shape] ===== 代码形状报告（只读；存量债务不失败）=====")
    print(f"[shape] {describe_scope(root, scope)}")
    print(
        f"[shape] 阈值：函数 <= {FUNCTION_LINES_MAX} 行 / 嵌套 <= {NESTING_MAX} / "
        f"文件 <= {FILE_LINES_MAX} 行；error API 与 TODO 只提示不阻断"
    )
    baseline_path = root / BASELINE_REL
    if baseline is None:
        print(f"[shape] 基线：不存在（{BASELINE_REL.as_posix()}）；初始化：--update-baseline")
    else:
        summary = baseline.get("summary") or summarize_baseline(baseline)
        print(
            f"[shape] 基线：{BASELINE_REL.as_posix()}（schema={baseline.get('schema')}，"
            f"债务文件 {summary.get('debt_files', 0)} 个：债务函数 {summary.get('debt_functions', 0)}"
            f"（长函数 {summary.get('long_functions', 0)} / 深嵌套 {summary.get('deep_functions', 0)}）/ "
            f"长文件 {summary.get('long_files', 0)} / error API {summary.get('error_api', 0)} / "
            f"TODO {summary.get('todos', 0)}）"
        )

    rows = current_metrics(root, scope)
    total_functions = sum(len(info["functions"]) for _, info, _, _ in rows)
    long_functions = []
    deep_functions = []
    error_api_total = 0
    todos = []
    for rel, info, _, _ in rows:
        error_api_total += info["error_api"]
        todos.extend(
            {"path": rel, "line": t["line"], "text": t["text"]} for t in info["todos"]
        )
        for fn in info["functions"]:
            if fn["lines"] > FUNCTION_LINES_MAX:
                long_functions.append({"path": rel, "fn": fn})
            if fn["nesting"] > NESTING_MAX:
                deep_functions.append({"path": rel, "fn": fn})
    long_files = [{"path": rel, "lines": info["lines"]} for rel, info, _, _ in rows if info["lines"] > FILE_LINES_MAX]

    print(
        f"[shape] 存量总览（扫描 {len(rows)} 文件 / {total_functions} 个函数）："
        f"长函数 {len(long_functions)} / 深嵌套 {len(deep_functions)} / "
        f"长文件 {len(long_files)} / error API {error_api_total} 处 / TODO {len(todos)} 处"
    )

    print("[shape] 当前排行（函数长度 top 20）：")
    long_functions.sort(key=lambda item: (-item["fn"]["lines"], item["path"], item["fn"]["start_line"]))
    for rank, item in enumerate(long_functions[:20], start=1):
        fn = item["fn"]
        print(f"  {rank:>2}. {item['path']}:{fn['start_line']}  {fn['name']}  {fn['lines']} 行  嵌套 {fn['nesting']}")

    print("[shape] 当前排行（嵌套深度 top 10）：")
    deep_functions.sort(key=lambda item: (-item["fn"]["nesting"], item["path"], item["fn"]["start_line"]))
    for rank, item in enumerate(deep_functions[:10], start=1):
        fn = item["fn"]
        print(f"  {rank:>2}. {item['path']}:{fn['start_line']}  {fn['name']}  嵌套 {fn['nesting']}  {fn['lines']} 行")

    print("[shape] 当前排行（文件长度 top 10）：")
    long_files.sort(key=lambda item: (-item["lines"], item["path"]))
    for rank, item in enumerate(long_files[:10], start=1):
        print(f"  {rank:>2}. {item['path']}  {item['lines']} 行")

    error_files = [{"path": rel, "count": info["error_api"]} for rel, info, _, _ in rows if info["error_api"] > 0]
    if error_files:
        error_files.sort(key=lambda item: (-item["count"], item["path"]))
        print(f"[shape] 错误 API 排行（std::string *error，只提示不阻断；共 {len(error_files)} 个文件）：")
        for rank, item in enumerate(error_files[:10], start=1):
            print(f"  {rank:>2}. {item['path']}  {item['count']} 处")

    if todos:
        print(f"[shape] TODO/FIXME/XXX/HACK（{len(todos)} 处，前 10）：")
        for todo in todos[:10]:
            print(f"  {todo['path']}:{todo['line']}  {todo['text']}")

    # 与基线对比（不失败）
    if baseline is not None:
        stats, violations, warnings = evaluate(root, scope, baseline)
        print(
            f"[shape] 与基线对比：豁免（sha 未变）{stats['exempt']} / ratchet 复核（已改）{stats['ratcheted']} / "
            f"全量阈值（新文件）{stats['strict']}"
        )
        if violations:
            print(f"[shape] 预演 --check：{len(violations)} 处新增/变差（--check 会失败）")
            for v in violations[:20]:
                print(f"  FAIL {format_violation(v)}")
        else:
            print("[shape] 预演 --check：0 处新增/变差（--check 会通过）")
        print_warnings(warnings)
        if stats["deleted_baseline_files"]:
            print(
                f"[shape] WARN：基线中有 {len(stats['deleted_baseline_files'])} 个文件已删除"
                "（下次 --update-baseline 清理）"
            )
    print("[shape] 报告结束（--report 只读、不失败）")
    return 0


def cmd_check(root: Path, scope, baseline) -> int:
    if baseline is None:
        print(f"[shape] FAILED：缺少基线 {BASELINE_REL.as_posix()}（ratchet 模式需要）", file=sys.stderr)
        print("[shape] 初始化：python3 scripts/readability/code_shape_check.py --update-baseline", file=sys.stderr)
        return 2
    stats, violations, warnings = evaluate(root, scope, baseline)
    summary = baseline.get("summary") or summarize_baseline(baseline)
    prefix = (
        f"[shape] 检查 {stats['files']} 个文件（豁免债务 {stats['exempt']} / ratchet 复核 {stats['ratcheted']} / "
        f"全量阈值 {stats['strict']}；基线债务文件 {summary.get('debt_files', 0)}）"
    )
    print(prefix)
    if stats["deleted_baseline_files"]:
        print(f"[shape] WARN：基线中有 {len(stats['deleted_baseline_files'])} 个文件已删除（下次 --update-baseline 清理）")
    print_warnings(warnings)
    sys.stdout.flush()
    if violations:
        print(
            f"[shape] FAILED：{len(violations)} 处新增/变差（阈值：函数 <= {FUNCTION_LINES_MAX} 行、"
            f"嵌套 <= {NESTING_MAX}、文件 <= {FILE_LINES_MAX} 行）",
            file=sys.stderr,
        )
        for v in violations:
            print(f"  FAIL {format_violation(v)}", file=sys.stderr)
        print(
            "[shape] 修复：拆分长函数/降低嵌套/拆文件；历史债务只能用 --update-baseline 减少、不能增加。",
            file=sys.stderr,
        )
        return 1
    print(
        f"[shape] ok：0 处新增/变差（存量债务按基线豁免；error API/TODO 提示 {len(warnings)} 条，不阻断）"
    )
    return 0


def find_debt_increases(old: dict, new: dict):
    """返回结构债务增加的明细（空列表 = 只减不增成立）。

    old/new 都是基线结构（files -> long_functions），用与 check 相同的匹配逻辑对比，
    避免"插入新函数导致同名债务函数 index 错位"被误判为新增债务。
    """
    increases = []
    old_files = old.get("files", {})
    for rel in sorted(new.get("files", {})):
        new_entry = new["files"][rel]
        old_entry = old_files.get(rel)
        if old_entry is None:
            if new_entry.get("long_functions") or int(new_entry.get("lines", 0)) > FILE_LINES_MAX:
                increases.append(f"{rel}：新增文件自带结构债务（长函数/深嵌套/长文件）")
            continue
        file_limit = max(FILE_LINES_MAX, int(old_entry.get("lines", 0)))
        if int(new_entry.get("lines", 0)) > file_limit:
            increases.append(
                f"{rel}：文件 {old_entry.get('lines', 0)} -> {new_entry.get('lines', 0)} 行 > 上限 {file_limit}"
            )
        pairs, new_functions = match_debt_functions(
            new_entry.get("long_functions", []), old_entry.get("long_functions", [])
        )
        for cur, prev in pairs:
            if int(cur.get("lines", 0)) > int(prev.get("lines", 0)):
                increases.append(f"{rel}：{cur.get('name')} 行数 {prev.get('lines')} -> {cur.get('lines')}")
            if int(cur.get("nesting", 0)) > int(prev.get("nesting", 0)):
                increases.append(f"{rel}：{cur.get('name')} 嵌套 {prev.get('nesting')} -> {cur.get('nesting')}")
        for cur in new_functions:
            increases.append(
                f"{rel}：新增债务函数 {cur.get('name')}（{cur.get('lines')} 行 / 嵌套 {cur.get('nesting')}）"
            )
    return increases


def debt_counter(data: dict) -> dict:
    summary = data.get("summary") or summarize_baseline(data)
    return {
        "debt_files": summary.get("debt_files", 0),
        "debt_functions": summary.get("debt_functions", 0),
        "long_functions": summary.get("long_functions", 0),
        "deep_functions": summary.get("deep_functions", 0),
        "long_files": summary.get("long_files", 0),
        "error_api": summary.get("error_api", 0),
        "todos": summary.get("todos", 0),
    }


def cmd_update_baseline(root: Path, baseline) -> int:
    scope = iter_scope_files(root)
    if not scope:
        raise ShapeError("scope 没有匹配到任何源文件（脚本损坏或工作目录不对？）")
    new = build_baseline(root, scope)
    if baseline is not None:
        increases = find_debt_increases(baseline, new)
        if increases:
            print("[shape] 拒绝更新基线：结构债务只允许减少、不允许新增/变差", file=sys.stderr)
            for item in increases[:40]:
                print(f"  DEBT+ {item}", file=sys.stderr)
            if len(increases) > 40:
                print(f"  ...（其余 {len(increases) - 40} 条省略）", file=sys.stderr)
            print(
                "[shape] 先偿还上述债务（拆函数/降嵌套/拆文件）再重建基线；"
                "error API 与 TODO 为提示项，不阻止更新。",
                file=sys.stderr,
            )
            return 2
        old_counter = debt_counter(baseline)
        new_counter = debt_counter(new)
        changed = [k for k in new_counter if new_counter[k] != old_counter[k]]
        print(
            f"[shape] 基线只减不增检查通过：债务文件 {old_counter['debt_files']} -> {new_counter['debt_files']}，"
            f"债务函数 {old_counter['debt_functions']} -> {new_counter['debt_functions']}"
            f"（长函数 {old_counter['long_functions']} -> {new_counter['long_functions']}，"
            f"深嵌套 {old_counter['deep_functions']} -> {new_counter['deep_functions']}），"
            f"长文件 {old_counter['long_files']} -> {new_counter['long_files']}"
        )
        for key in changed:
            if key in ("error_api", "todos"):
                print(f"[shape] WARN：{key} 计数 {old_counter[key]} -> {new_counter[key]}（提示项，不阻断基线更新）")
    target = root / BASELINE_REL
    target.parent.mkdir(parents=True, exist_ok=True)
    payload = json.dumps(new, indent=2, sort_keys=True, ensure_ascii=False) + "\n"
    # 显式 newline="\n"（Path.write_text 的 newline 参数要求 Python 3.10+，这里保持 3.8 兼容）。
    with open(target, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(payload)
    summary = new["summary"]
    print(
        f"[shape] 基线已更新：{BASELINE_REL.as_posix()}（{len(new['files'])} 个债务文件；"
        f"债务函数 {summary['debt_functions']}（长函数 {summary['long_functions']} / "
        f"深嵌套 {summary['deep_functions']}）/ 长文件 {summary['long_files']} / "
        f"error API {summary['error_api']} / TODO {summary['todos']}）"
    )
    return 0


# ---------------------------------------------------------------------------
# 自测（内存样例；不写仓库）
# ---------------------------------------------------------------------------


def _selftest_case(name: str, text: str, expect_violations, expect_warnings_min=0, baseline_entry=None):
    info = analyze_text(text)
    if baseline_entry is None:
        violations, warnings = check_strict("selftest.cpp", info)
    else:
        violations, warnings = check_ratchet("selftest.cpp", info, baseline_entry)
    kinds = sorted(v["kind"] for v in violations)
    ok = kinds == sorted(expect_violations) and len(warnings) >= expect_warnings_min
    status = "PASS" if ok else "FAIL"
    print(f"[shape] self-test {status} {name}（functions={len(info['functions'])} kinds={kinds} warnings={len(warnings)}）")
    return ok


def cmd_self_test() -> int:
    print("[shape] self-test：代码形状检测 + ratchet 逻辑（内存样例，不写仓库）")
    results = []

    clean = (
        "namespace demo {\n"
        "int Add(int a, int b) {\n"
        "  if (a > b) {\n"
        "    return a - b;\n"
        "  }\n"
        "  return a + b;\n"
        "}\n"
        "auto Scale(int x) -> int { return x * 2; }\n"
        "}\n"
    )
    results.append(_selftest_case("clean 文件通过", clean, []))

    wrapper = (
        "struct Holder {\n"
        "  int value_;\n"
        "  Holder() : value_(0) {\n"
        "    if (value_ > 0) {\n"
        "      value_ = 1;\n"
        "    }\n"
        "  }\n"
        "};\n"
    )
    results.append(_selftest_case("构造函数初始化列表 / 命名空间不被误判", wrapper, []))

    long_body = "\n".join(f"  // filler line {i}" for i in range(140))
    long_fn = f"int TooLong(int x) {{\n{long_body}\n  return x;\n}}\n"
    results.append(_selftest_case("函数超过 120 行 -> function_lines", long_fn, ["function_lines"]))

    deep = (
        "int TooDeep(int x) {\n"
        "  if (x) {\n"
        "    if (x) {\n"
        "      if (x) {\n"
        "        if (x) {\n"
        "          return 1;\n"
        "        }\n"
        "      }\n"
        "    }\n"
        "  }\n"
        "  return 0;\n"
        "}\n"
    )
    results.append(_selftest_case("嵌套 4 层 -> nesting", deep, ["nesting"]))

    braces_in_string = (
        'const char *kJson = "{ \\"a\\": {1, 2} }"; // } 不是块\n'
        "// { 注释里的花括号也不算\n"
        "int Ok(int x) {\n"
        "  return x;\n"
        "}\n"
    )
    results.append(_selftest_case("字符串/注释里的花括号不影响识别", braces_in_string, []))

    error_api = "bool Load(const char *path, std::string *error) {\n  error->clear();\n  return true;\n}\n"
    results.append(_selftest_case("std::string *error 只提示 -> 0 阻断", error_api, [], expect_warnings_min=1))

    todo = "// TODO: 没有 owner\nint TodoFn() {\n  return 0;\n}\n"
    results.append(_selftest_case("TODO 未标 owner 只提示 -> 0 阻断", todo, [], expect_warnings_min=1))

    big_file = "int Small() {\n  return 0;\n}\n" + "\n".join(f"// filler {i}" for i in range(1100))
    results.append(_selftest_case("文件超过 1000 行 -> file_lines", big_file, ["file_lines"]))

    baseline_entry = {
        "lines": 90,
        "error_api": 0,
        "todos": 0,
        "long_functions": [{"name": "Legacy", "index": 1, "lines": 130, "nesting": 2}],
    }
    legacy_same = "int Legacy(int x) {\n" + "\n".join(f"  // filler {i}" for i in range(128)) + "\n  return x;\n}\n"
    info = analyze_text(legacy_same)
    if info["functions"]:
        baseline_entry["long_functions"][0]["lines"] = info["functions"][0]["lines"]
    results.append(_selftest_case("ratchet：存量长函数未变差 -> 通过", legacy_same, [], baseline_entry=baseline_entry))

    worsened = legacy_same + "\nint NewLong(int x) {\n" + "\n".join(f"  // filler {i}" for i in range(130)) + "\n  return x;\n}\n"
    results.append(
        _selftest_case("ratchet：改动文件新增长函数 -> function_lines", worsened, ["function_lines"], baseline_entry=baseline_entry)
    )

    ok = all(results)
    print(f"[shape] self-test {'PASS' if ok else 'FAIL'}：{sum(1 for r in results if r)}/{len(results)} 通过")
    return 0 if ok else 1


# ---------------------------------------------------------------------------
# 入口
# ---------------------------------------------------------------------------


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        prog="code_shape_check.py",
        description="复制/副本层代码形状 ratchet 门禁（P2-5a）：函数<=120 行 / 嵌套<=3 / 文件<=1000 行 + 错误 API/TODO 提示",
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="只卡新增/变差（默认；CI 使用）")
    mode.add_argument("--report", action="store_true", help="只读报告：当前排行 + 基线概况（不失败）")
    mode.add_argument("--update-baseline", action="store_true", help="维护者重建基线（结构债务只减不增）")
    mode.add_argument("--self-test", action="store_true", help="自测检测与 ratchet 逻辑（不写仓库）")
    parser.add_argument("--files", nargs="+", metavar="FILE", help="只检查指定文件（相对仓库根或绝对路径）")
    parser.add_argument("--root", metavar="DIR", help="扫描根目录（默认仓库根；仅测试/调试用）")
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
        print(f"[shape] FAILED：扫描根目录不存在：{root}", file=sys.stderr)
        return 2
    try:
        baseline = load_baseline(root / BASELINE_REL)
        scope = select_files(root, args.files)
    except ShapeError as exc:
        print(f"[shape] FAILED：{exc}", file=sys.stderr)
        return 2

    try:
        if args.report:
            return cmd_report(root, scope, baseline)
        if args.update_baseline:
            if args.files:
                print("[shape] FAILED：--update-baseline 不接受 --files（基线必须覆盖完整 scope）", file=sys.stderr)
                return 2
            return cmd_update_baseline(root, baseline)
        return cmd_check(root, scope, baseline)
    except ShapeError as exc:
        print(f"[shape] FAILED：{exc}", file=sys.stderr)
        return 2
    except OSError as exc:
        print(f"[shape] FAILED：读取源文件失败：{exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
