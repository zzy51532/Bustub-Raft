#!/usr/bin/env python3
"""P2-5c（docs/整合/_drafts/49c_readability_p2.md §6.5）：复制/副本层"命名" ratchet 门禁。

只卡**新增文件 / 新增符号**，不追历史债（存量违规进基线 allowlist，与 format/code_shape
的 ratchet 语义同构）：
  - 类型名（class/struct/union/enum/enum class/using 别名）：PascalCase（`ReplicaProbeResult`）；
  - 常量名（constexpr / constinit / static const）：kCamel（`kMagic`、`kWireHeaderSize`）；
  - 枚举值：kCamel（`ErrorCode::kIo`；`Role::FOLLOWER` 等旧值在基线 allowlist，本期不改）；
  - 函数/方法名（`auto`/`void` 返回风格；本仓统一风格）：PascalCase（`ProbeReadiness`）；
  - 变量名（局部变量/成员/参数，检测 camelCase 形态）：snake_case（`wal_entry`）；
  - 命名空间：lower_snake（`bustub::replication`）；
  - 文件名：snake_case（`replica_probe.cpp`）。
构造函数/析构函数/operator 重载不检查（与类名/符号一致）；宏不检查。

ratchet 语义：
  - 基线 scripts/readability/naming_baseline.json 记录**现有**违规符号（按文件 + kind + name），
    以及生成时文件 sha256（sha 未变的文件直接豁免，不重复分析）；
  - 基线文件内容已变（sha 变化）：该文件里**基线登记过的旧符号**继续豁免，**新增**违规符号照常失败；
  - 基线外的新文件：严格检查（从零开始，不得带命名债）；
  - --update-baseline 只允许减债：任一文件 allow 条目增加（新文件带债也算增加）即拒绝写入，退出码 2。

用法：
  python3 scripts/readability/naming_check.py --check            # CI/提交前（默认；ratchet）
  python3 scripts/readability/naming_check.py --report           # 只读报告：存量债 + 基线概况
  python3 scripts/readability/naming_check.py --files FILE...    # 只查指定文件
  python3 scripts/readability/naming_check.py --update-baseline  # 维护者重建基线（只减不增）
  python3 scripts/readability/naming_check.py --self-test        # 自测：内存样例 + ratchet 逻辑
  bash scripts/readability/naming_check.sh --check               # 薄包装（自动找 python3/python/py -3）

退出码：0 = 通过/报告完成；1 = 有阻断违规；2 = 参数、基线或扫描错误。
本脚本除 --update-baseline 写基线 JSON 外不写任何文件（--self-test 只在内存里构造样例）。
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

# 复用 code_shape_check.py 的 scope / 去注释 / 读取 / 哈希实现（单一事实源，避免两套 scope 漂移）。
_HERE = Path(__file__).resolve().parent
if str(_HERE) not in sys.path:
    sys.path.insert(0, str(_HERE))
import code_shape_check as shape  # noqa: E402


SCHEMA_VERSION = 1
BASELINE_REL = Path("scripts/readability/naming_baseline.json")

# ---------------------------------------------------------------------------
# 规则常量
# ---------------------------------------------------------------------------

PASCAL_RE = re.compile(r"^[A-Z][A-Za-z0-9]*$")
KCAMEL_RE = re.compile(r"^k[A-Z][A-Za-z0-9]*$")
LOWER_SNAKE_RE = re.compile(r"^[a-z][a-z0-9_]*$")
MACRO_RE = re.compile(r"^[A-Z][A-Z0-9_]*$")
CAMEL_CASE_RE = re.compile(r"^[a-z]\w*[A-Z]\w*$")

FILE_NAME_RE = re.compile(r"^[a-z][a-z0-9_]*\.(?:cpp|cc|cxx|h|hpp)$")

# 类型声明：class/struct/union/enum [class|struct] Name
TYPE_DECL_RE = re.compile(r"\b(?:class|struct|union|enum(?:\s+(?:class|struct))?)\s+([A-Za-z_]\w*)")
# using 别名：using Name = ...
USING_ALIAS_RE = re.compile(r"\busing\s+([A-Za-z_]\w*)\s*=")
# 命名空间（可含 a::b::c 形式）
NAMESPACE_RE = re.compile(r"\b(?:inline\s+)?namespace\s+([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)")
# 枚举定义：enum [class|struct] [Name] [: type] {
ENUM_OPEN_RE = re.compile(r"\benum(?:\s+(?:class|struct))?\s*([A-Za-z_]\w*)?\s*(?::[^{;]*)?\{")
# 常量：constexpr / constinit / static const（不匹配函数：函数名后是 '('，不在终止符集合里）
CONSTEXPR_DECL_RE = re.compile(r"\b(?:constexpr|constinit)\b[^;{}()]*?\b([A-Za-z_]\w*)\s*(?:=|\{|;|\[)")
STATIC_CONST_DECL_RE = re.compile(r"\bstatic\s+const\b[^;{}()]*?\b([A-Za-z_]\w*)\s*(?:=|\{|;|\[)")
# 函数：本仓统一 `auto Name(...) [const] -> Ret {` / `void Name(...) {` 风格
AUTO_FUNC_RE = re.compile(r"\bauto\s+([A-Za-z_]\w*)\s*\(")
VOID_FUNC_RE = re.compile(r"\bvoid\s+([A-Za-z_]\w*)\s*\(")
# 变量声明（行内启发式）：缩进 + 类型序列 + camelCase 名称 + 终止符
CAMEL_VAR_DECL_RE = re.compile(
    r"(?m)^[ \t]*(?:(?:const|static|mutable|inline|constexpr)\s+)*"
    r"(?:[A-Za-z_][\w:<>]*\**&?\s+)+([a-z]\w*[A-Z]\w*)\s*(?:[=;,\[])",
)
# 语句关键字开头的行不是变量声明（`return fooBar;` 等）
STATEMENT_WORDS = {
    "return", "delete", "throw", "goto", "case", "break", "continue", "else", "do", "if", "for",
    "while", "switch", "co_return", "co_yield", "co_await", "sizeof", "static_assert", "assert",
    "using", "typedef", "namespace", "template", "public", "private", "protected",
}

# 函数尾部允许的限定符（用于确认 auto/void 后面跟的确实是函数声明/定义）
FUNC_TAIL_KEYWORDS = ("const", "volatile", "noexcept", "override", "final", "&", "&&", "->", "{", ";", "=")
# 控制流关键字（理论上不会被本规则匹配到，防御性排除）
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


class NamingError(Exception):
    """脚本/参数/基线错误（退出码 2）。"""


# ---------------------------------------------------------------------------
# 基础工具
# ---------------------------------------------------------------------------


def _line_of(code: str, pos: int) -> int:
    return code.count("\n", 0, pos) + 1


def _violation(rel: str, line: int, kind: str, detail: str, name) -> dict:
    return {"path": rel, "line": line, "kind": kind, "detail": detail, "name": name}


def _skip_ws(code: str, pos: int) -> int:
    while pos < len(code) and code[pos] in " \t\r\n":
        pos += 1
    return pos


def _tail_ok(code: str, pos: int) -> bool:
    """判断 pos 之后是否像函数声明/定义的尾部（限定符/{/;/->/= 等）。"""
    pos = _skip_ws(code, pos)
    for kw in FUNC_TAIL_KEYWORDS:
        if code.startswith(kw, pos):
            return True
    return False


def _split_top_level(body: str):
    """按顶层逗号切分（忽略 (), [], {}, <> 内部逗号）。"""
    items, buf, depth = [], [], 0
    for ch in body:
        if ch in "([{<":
            depth += 1
        elif ch in ")]}>":
            depth = max(0, depth - 1)
        if ch == "," and depth == 0:
            items.append("".join(buf))
            buf = []
        else:
            buf.append(ch)
    items.append("".join(buf))
    return items


def _matching_paren(code: str, open_pos: int) -> int:
    depth = 0
    i = open_pos
    while i < len(code):
        if code[i] == "(":
            depth += 1
        elif code[i] == ")":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def _matching_brace(code: str, open_pos: int) -> int:
    depth = 0
    i = open_pos
    while i < len(code):
        if code[i] == "{":
            depth += 1
        elif code[i] == "}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


# ---------------------------------------------------------------------------
# 命名规则分析（纯函数；输入为去注释/去字符串后的代码）
# ---------------------------------------------------------------------------


def check_type_names(code: str, rel: str):
    """类型/别名名 PascalCase。"""
    out = []
    for m in TYPE_DECL_RE.finditer(code):
        name = m.group(1)
        tail = code[_skip_ws(code, m.end()):]
        # 只认"声明"：class/struct/enum 后跟 { ; : final；排除 `struct curl_slist *` 这类
        # elaborate-type-specifier 用法与 `template <class T,` 这类模板参数。
        if not (tail.startswith("final") or (tail and tail[0] in "{;:")):
            continue
        if not PASCAL_RE.match(name):
            out.append(
                _violation(
                    rel,
                    _line_of(code, m.start(1)),
                    "type_name",
                    f"类型/别名 '{name}' 应为 PascalCase（如 ReplicaProbeResult；49c §6.5）",
                    name,
                )
            )
    for m in USING_ALIAS_RE.finditer(code):
        name = m.group(1)
        if not PASCAL_RE.match(name):
            out.append(
                _violation(
                    rel,
                    _line_of(code, m.start(1)),
                    "type_name",
                    f"类型别名 '{name}' 应为 PascalCase（using Name = ...；49c §6.5）",
                    name,
                )
            )
    return out


def check_enum_values(code: str, rel: str):
    """枚举值 kCamel。"""
    out = []
    for m in ENUM_OPEN_RE.finditer(code):
        open_pos = m.end() - 1
        close_pos = _matching_brace(code, open_pos)
        if close_pos < 0:
            continue
        body = code[open_pos + 1:close_pos]
        body_start = open_pos + 1
        for item in _split_top_level(body):
            stripped = item.strip()
            if not stripped:
                continue
            im = re.match(r"(?:\[\[[^\]]*\]\]\s*)*([A-Za-z_]\w*)", stripped)
            if not im:
                continue
            name = im.group(1)
            if name in CONTROL_NAMES:
                continue
            if not KCAMEL_RE.match(name):
                line = _line_of(code, body_start + item.find(name))
                out.append(
                    _violation(
                        rel,
                        line,
                        "enum_value",
                        f"枚举值 '{name}' 应为 kCamel（如 kReady；旧枚举值加基线豁免，49c §6.5）",
                        name,
                    )
                )
    return out


def check_constants(code: str, rel: str):
    """constexpr / constinit / static const 常量 kCamel。"""
    out = []
    for rx in (CONSTEXPR_DECL_RE, STATIC_CONST_DECL_RE):
        for m in rx.finditer(code):
            name = m.group(1)
            if name in CONTROL_NAMES:
                continue
            # 函数（constexpr auto Foo(...)）不会被上面的正则匹配（'(' 不在终止符集合）；
            # 这里再防御性排除一次。
            if code[_skip_ws(code, m.end(1)):].startswith("("):
                continue
            if not KCAMEL_RE.match(name):
                out.append(
                    _violation(
                        rel,
                        _line_of(code, m.start(1)),
                        "constant",
                        f"常量 '{name}' 应为 kCamel（如 kMagic / kWireHeaderSize；49c §6.5）",
                        name,
                    )
                )
    return out


def _iter_functions(code: str):
    """产出 (name, line, params_text, params_open_pos)：本仓 auto/void 返回风格的函数声明/定义。"""
    for rx in (AUTO_FUNC_RE, VOID_FUNC_RE):
        for m in rx.finditer(code):
            name = m.group(1)
            if name in CONTROL_NAMES or MACRO_RE.match(name):
                continue
            # 排除 `auto x(1);` 这类"括号初始化变量"：它没有 ->/ const / override 等函数尾部。
            open_pos = _skip_ws(code, m.end() - 1)
            if open_pos >= len(code) or code[open_pos] != "(":
                continue
            close_pos = _matching_paren(code, open_pos)
            if close_pos < 0:
                continue
            if not _tail_ok(code, close_pos + 1):
                continue
            params = code[open_pos + 1:close_pos]
            yield name, _line_of(code, m.start(1)), params, open_pos


def _split_top_level_with_pos(body: str):
    """按顶层逗号切分，并返回每段的起始偏移（用于定位行号）。"""
    items, buf, depth, start = [], [], 0, 0
    for idx, ch in enumerate(body):
        if ch in "([{<":
            depth += 1
        elif ch in ")]}>":
            depth = max(0, depth - 1)
        if ch == "," and depth == 0:
            items.append(("".join(buf), start))
            buf = []
            start = idx + 1
        else:
            buf.append(ch)
    items.append(("".join(buf), start))
    return items


def check_function_names(code: str, rel: str):
    """函数/方法名 PascalCase（构造函数/析构/operator 不检查）。"""
    out = []
    for name, line, _params, _pos in _iter_functions(code):
        if not PASCAL_RE.match(name):
            out.append(
                _violation(
                    rel,
                    line,
                    "function_name",
                    f"函数/方法 '{name}' 应为 PascalCase（如 ProbeReadiness；本仓统一风格）",
                    name,
                )
            )
    return out


def check_parameters(code: str, rel: str):
    """函数参数名 snake_case（只报 camelCase 形态）。"""
    out = []
    for _fn, _line, params, params_open in _iter_functions(code):
        for item, offset in _split_top_level_with_pos(params):
            decl = item.split("=", 1)[0]
            names = re.findall(r"[A-Za-z_]\w*", decl)
            if not names:
                continue
            name = names[-1]
            if name in CONTROL_NAMES or KCAMEL_RE.match(name) or MACRO_RE.match(name):
                continue
            if not CAMEL_CASE_RE.match(name):
                continue
            pos = decl.rfind(name)
            line = _line_of(code, params_open + 1 + offset + max(pos, 0))
            out.append(
                _violation(
                    rel,
                    line,
                    "parameter",
                    f"参数 '{name}' 应为 snake_case（如 wal_entry）",
                    name,
                )
            )
    return out


def check_variable_names(code: str, rel: str):
    """局部变量/成员名 snake_case（只报 camelCase 形态；kCamel 常量不算变量违规）。"""
    out = []
    for m in CAMEL_VAR_DECL_RE.finditer(code):
        name = m.group(1)
        if KCAMEL_RE.match(name):
            continue
        # 语句关键字开头的行（return fooBar; / delete fooBar; 等）不是声明
        line_text = code[m.start():code.find("\n", m.start()) if code.find("\n", m.start()) >= 0 else len(code)]
        first = re.match(r"[ \t]*(\w+)", line_text)
        if first and first.group(1) in STATEMENT_WORDS:
            continue
        out.append(
            _violation(
                rel,
                _line_of(code, m.start(1)),
                "variable",
                f"变量 '{name}' 应为 snake_case（如 wal_entry；成员需 _ 后缀）",
                name,
            )
        )
    return out


def check_namespaces(code: str, rel: str):
    """命名空间各段 lower_snake。"""
    out = []
    for m in NAMESPACE_RE.finditer(code):
        ns = m.group(1)
        for part in ns.split("::"):
            if not LOWER_SNAKE_RE.match(part):
                out.append(
                    _violation(
                        rel,
                        _line_of(code, m.start(1)),
                        "namespace",
                        f"命名空间 '{ns}' 各段应为 lower_snake（如 bustub::replication）",
                        ns,
                    )
                )
                break
    return out


def analyze_naming(code: str, rel: str = "selftest.cpp"):
    """对去注释/去字符串后的代码做全部命名检查，返回去重后的违规列表（按行排序）。"""
    violations = []
    for fn in (
        check_type_names,
        check_enum_values,
        check_constants,
        check_function_names,
        check_parameters,
        check_variable_names,
        check_namespaces,
    ):
        violations.extend(fn(code, rel))
    # 同一行同名同时被"参数"和"变量"命中时，保留 parameter（更准确）
    param_keys = {(v["line"], v["name"]) for v in violations if v["kind"] == "parameter"}
    dedup = {}
    for v in violations:
        if v["kind"] == "variable" and (v["line"], v["name"]) in param_keys:
            continue
        key = (v["line"], v["kind"], v["name"])
        dedup.setdefault(key, v)
    return sorted(dedup.values(), key=lambda v: (v["line"], v["kind"]))


def check_file_name(rel: str):
    """文件名 snake_case（返回违规列表；构造函数便于自测）。"""
    name = Path(rel).name
    if FILE_NAME_RE.match(name):
        return []
    return [
        {
            "path": rel,
            "line": 1,
            "kind": "file_name",
            "detail": f"文件名 '{name}' 应为 snake_case（如 replica_probe.cpp；49c §6.5）",
            "name": None,
        }
    ]


# ---------------------------------------------------------------------------
# 基线读写
# ---------------------------------------------------------------------------


def load_baseline(path: Path):
    if not path.is_file():
        return None
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise NamingError(f"基线 JSON 读取/解析失败：{path}：{exc}")
    if not isinstance(data, dict) or data.get("schema") != SCHEMA_VERSION:
        raise NamingError(f"基线 JSON schema 不匹配（期望 {SCHEMA_VERSION}）：{path}")
    if not isinstance(data.get("files"), dict):
        raise NamingError(f"基线 JSON 缺少 files 字典：{path}")
    return data


def allow_key(kind: str, name: str) -> tuple:
    return (kind, name)


def allow_set(entry) -> set:
    if not entry:
        return set()
    out = set()
    for item in entry.get("allow", []):
        if isinstance(item, dict) and item.get("kind") and item.get("name"):
            out.add(allow_key(item["kind"], item["name"]))
    return out


def build_baseline(root: Path, scope) -> dict:
    files = {}
    for rel in scope:
        text = shape.read_source(root, rel)
        code = shape.strip_comments_and_strings(text)
        violations = analyze_naming(code, rel)
        if not violations:
            continue
        allow = []
        seen = set()
        for v in violations:
            name = v.get("name")
            if not name:
                # file_name 违规没有"符号名"，用文件名本身当 allow 名（只是为了让 --check 可豁免）
                name = Path(rel).name
            key = allow_key(v["kind"], name)
            if key in seen:
                continue
            seen.add(key)
            allow.append({"kind": v["kind"], "name": name})
        files[rel] = {
            "sha256": shape.sha256_of(root / rel),
            "allow": allow,
        }
    base = {
        "schema": SCHEMA_VERSION,
        "generated_by": "scripts/readability/naming_check.py --update-baseline",
        "rules": {
            "type": "PascalCase",
            "constant": "kCamel",
            "enum_value": "kCamel",
            "function": "PascalCase",
            "variable": "snake_case",
            "namespace": "lower_snake",
            "file_name": "snake_case",
        },
        "scope": {"patterns": list(shape.SCOPE_PATTERNS), "excluded": list(shape.EXCLUDED_SUBSTRINGS)},
        "files": files,
    }
    base["summary"] = summarize_baseline(base)
    return base


def summarize_baseline(data: dict) -> dict:
    files = data.get("files", {})
    allow_total = sum(len(v.get("allow", [])) for v in files.values())
    kinds = {}
    for v in files.values():
        for item in v.get("allow", []):
            kinds[item["kind"]] = kinds.get(item["kind"], 0) + 1
    return {"allow_files": len(files), "allow_total": allow_total, "kinds": dict(sorted(kinds.items()))}


# ---------------------------------------------------------------------------
# 判定：strict（基线外新文件） / ratchet（基线内文件，旧符号豁免、新符号拦截）
# ---------------------------------------------------------------------------


def analyze_file(root: Path, rel: str):
    text = shape.read_source(root, rel)
    code = shape.strip_comments_and_strings(text)
    violations = check_file_name(rel) + analyze_naming(code, rel)
    # 去重后返回；额外携带 name 供基线匹配
    out = []
    seen = set()
    for v in violations:
        name = v.get("name") or (Path(rel).name if v["kind"] == "file_name" else None)
        key = (v["kind"], name)
        if key in seen:
            continue
        seen.add(key)
        item = dict(v)
        item["name"] = name
        out.append(item)
    return out


def evaluate(root: Path, scope, baseline):
    stats = {"files": len(scope), "exempt": 0, "ratcheted": 0, "strict": 0, "allowed_hits": 0}
    violations = []
    debt = []
    deleted = []
    for rel in scope:
        entry = baseline["files"].get(rel) if baseline else None
        if entry is not None and entry.get("sha256") == shape.sha256_of(root / rel):
            stats["exempt"] += 1
            debt.extend(
                {"path": rel, "line": 0, "kind": a["kind"], "name": a["name"], "allowed": True}
                for a in entry.get("allow", [])
            )
            continue
        current = analyze_file(root, rel)
        if entry is None:
            stats["strict"] += 1
            allowed = set()
        else:
            stats["ratcheted"] += 1
            allowed = allow_set(entry)
        for v in current:
            key = allow_key(v["kind"], v["name"])
            if key in allowed:
                stats["allowed_hits"] += 1
                debt.append({"path": rel, "line": v["line"], "kind": v["kind"], "name": v["name"], "allowed": True})
                continue
            violations.append(v)
        # 基线登记但文件里已不存在的旧符号：只提示（下次 --update-baseline 清理）
        current_keys = {allow_key(v["kind"], v["name"]) for v in current}
        for key in allowed - current_keys:
            debt.append({"path": rel, "line": 0, "kind": key[0], "name": key[1], "allowed": False})
    if baseline:
        for rel in baseline["files"]:
            if not (root / rel).is_file():
                deleted.append(rel)
    stats["deleted_baseline_files"] = deleted
    return stats, violations, debt


# ---------------------------------------------------------------------------
# 报告 / 检查 / 更新基线
# ---------------------------------------------------------------------------


def format_violation(v: dict) -> str:
    return f"{v['path']}:{v['line']}: {v['kind']}: {v['detail']}"


def describe_scope(scope) -> str:
    return f"scope {len(scope)} 个文件（与 code_shape 相同 8 组 pattern，legacy 排除）"


def cmd_report(root: Path, scope, baseline) -> int:
    print("[naming] ===== 命名门禁报告（只读；存量债不失败）=====")
    print(f"[naming] {describe_scope(scope)}")
    print(
        "[naming] 规则：类型 PascalCase / 常量 kCamel / 枚举值 kCamel / 函数 PascalCase / "
        "变量 snake_case / 命名空间 lower_snake / 文件名 snake_case（只卡新增文件/新增符号）"
    )
    baseline_path = root / BASELINE_REL
    if baseline is None:
        print(f"[naming] 基线：不存在（{BASELINE_REL.as_posix()}）；--check 将按全新文件严格检查")
    else:
        summary = baseline.get("summary") or summarize_baseline(baseline)
        print(
            f"[naming] 基线：{BASELINE_REL.as_posix()}（schema={baseline.get('schema')}，"
            f"存量债文件 {summary.get('allow_files', 0)} 个 / allow 符号 {summary.get('allow_total', 0)} 个；"
            f"分类 {summary.get('kinds', {})}）"
        )

    rows = []
    for rel in scope:
        for v in analyze_file(root, rel):
            rows.append(v)
    print(f"[naming] 当前存量命名债：{len(rows)} 处（全 scope，静态统计）")
    for v in rows[:30]:
        print(f"  DEBT {format_violation(v)}")
    if len(rows) > 30:
        print(f"  ...（其余 {len(rows) - 30} 处省略）")

    if baseline is not None:
        stats, violations, debt = evaluate(root, scope, baseline)
        print(
            f"[naming] 与基线对比：豁免（sha 未变）{stats['exempt']} / ratchet 复核（已改）{stats['ratcheted']} / "
            f"全新文件 {stats['strict']}；旧符号豁免 {stats['allowed_hits']} 处"
        )
        if violations:
            print(f"[naming] 预演 --check：{len(violations)} 处新增违规（--check 会失败）")
            for v in violations[:20]:
                print(f"  FAIL {format_violation(v)}")
        else:
            print("[naming] 预演 --check：0 处新增违规（--check 会通过）")
        if stats["deleted_baseline_files"]:
            print(f"[naming] WARN：基线中有 {len(stats['deleted_baseline_files'])} 个文件已删除（下次 --update-baseline 清理）")
    print("[naming] 报告结束（--report 只读、不失败）")
    return 0


def cmd_check(root: Path, scope, baseline) -> int:
    stats, violations, debt = evaluate(root, scope, baseline)
    baseline_note = "基线：无（按全新文件严格检查）" if baseline is None else f"基线：{BASELINE_REL.as_posix()}"
    print(
        f"[naming] 检查 {stats['files']} 个文件（{baseline_note}；豁免 {stats['exempt']} / ratchet {stats['ratcheted']} / "
        f"全新 {stats['strict']}）"
    )
    if stats["deleted_baseline_files"]:
        print(f"[naming] WARN：基线中有 {len(stats['deleted_baseline_files'])} 个文件已删除（下次 --update-baseline 清理）")
    sys.stdout.flush()
    if violations:
        print(
            f"[naming] FAILED：{len(violations)} 处命名违规（只卡新增文件/新增符号；"
            "存量债见 naming_baseline.json）",
            file=sys.stderr,
        )
        for v in violations:
            print(f"  FAIL {format_violation(v)}", file=sys.stderr)
        print(
            "[naming] 修复：类型 PascalCase / 常量与枚举值 kCamel / 函数 PascalCase / "
            "变量 snake_case / 命名空间 lower_snake / 文件名 snake_case（49c §6.5）",
            file=sys.stderr,
        )
        return 1
    print("[naming] ok：0 处新增命名违规（存量债按基线豁免；不追历史债）")
    return 0


def cmd_update_baseline(root: Path, baseline) -> int:
    scope = shape.iter_scope_files(root)
    if not scope:
        raise NamingError("scope 没有匹配到任何源文件")
    new = build_baseline(root, scope)
    new_summary = new["summary"]
    if baseline is not None:
        old_files = baseline.get("files", {})
        old_counts = {rel: len(entry.get("allow", [])) for rel, entry in old_files.items()}
        increases = []
        for rel, entry in new["files"].items():
            new_count = len(entry.get("allow", []))
            old_count = old_counts.get(rel, 0)
            if new_count > old_count:
                increases.append((rel, old_count, new_count))
        if increases:
            print("[naming] FAILED：--update-baseline 只允许减债，以下文件 allow 条目增加：", file=sys.stderr)
            for rel, old_count, new_count in increases:
                print(f"  {rel}: {old_count} -> {new_count}", file=sys.stderr)
            print(
                "[naming] 处理：先修命名；确需临时豁免时手改基线并在提交说明里写明理由（与 format 一致）",
                file=sys.stderr,
            )
            return 2
        old_summary = baseline.get("summary") or summarize_baseline(baseline)
        print(
            f"[naming] 收窄检查通过：allow {old_summary.get('allow_total', 0)} -> {new_summary['allow_total']}"
            f"（只减不增），债文件 {old_summary.get('allow_files', 0)} -> {new_summary['allow_files']}"
        )
    else:
        print(f"[naming] 基线不存在：初始化（allow 符号 {new_summary['allow_total']} 个）")

    path = root / BASELINE_REL
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(new, ensure_ascii=False, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"[naming] 已写入 {BASELINE_REL.as_posix()}（{new_summary['allow_files']} 个债文件 / {new_summary['allow_total']} 个 allow 符号）")
    return 0


def select_files(root: Path, files_arg):
    if files_arg:
        rels = []
        for f in files_arg:
            path = Path(f)
            if path.is_dir():
                raise NamingError(f"--files 只接受文件：{f}")
            rel = path.resolve().relative_to(root.resolve()).as_posix() if path.is_absolute() else Path(f).as_posix()
            if not (root / rel).is_file():
                raise NamingError(f"--files 指定的文件不存在：{f}")
            if (root / rel).suffix.lower() not in shape.CODE_SUFFIXES:
                raise NamingError(f"--files 只接受 C/C++ 源文件：{f}")
            rels.append(rel)
        return sorted(set(rels))
    scope = shape.iter_scope_files(root)
    if not scope:
        raise NamingError("scope 没有匹配到任何源文件（脚本损坏或工作目录不对？）")
    return scope


# ---------------------------------------------------------------------------
# 自测（内存样例；不写仓库）
# ---------------------------------------------------------------------------


def _selftest_analyze(name: str, code: str, expect_kinds, rel: str = "selftest.cpp") -> bool:
    violations = check_file_name(rel) + analyze_naming(code, rel)
    kinds = sorted(v["kind"] for v in violations)
    ok = kinds == sorted(expect_kinds)
    status = "PASS" if ok else "FAIL"
    print(f"[naming] self-test {status} {name}（kinds={kinds}）")
    return ok


def cmd_self_test() -> int:
    print("[naming] self-test：命名规则 + ratchet 逻辑（内存样例，不写仓库）")
    results = []

    clean = (
        "namespace demo::replication {\n"
        "enum class ReadinessReason : std::uint8_t { kReady, kFenced, kNotLeader };\n"
        "inline constexpr int kMaxRetries = 3;\n"
        "inline constexpr const char *kMagic = \"MWAL\";\n"
        "struct ReplicaProbeResult {\n"
        "  int ready_count_{0};\n"
        "};\n"
        "auto ProbeReadiness(int wal_entry) -> ReadinessReason {\n"
        "  const int max_bytes = 8;\n"
        "  if (wal_entry > max_bytes) {\n"
        "    return ReadinessReason::kReady;\n"
        "  }\n"
        "  return ReadinessReason::kFenced;\n"
        "}\n"
        "}\n"
    )
    results.append(_selftest_analyze("clean 代码 0 违规", clean, []))

    lower_type = "struct replica_probe_result {\n  int a;\n};\n"
    results.append(_selftest_analyze("类型小写 -> type_name", lower_type, ["type_name"]))

    bad_const = "inline constexpr int MAX_RETRIES = 3;\n"
    results.append(_selftest_analyze("常量无 k -> constant", bad_const, ["constant"]))

    bad_static_const = "static const auto max_attempts = 5;\n"
    results.append(_selftest_analyze("static const 无 k -> constant", bad_static_const, ["constant"]))

    bad_enum = "enum class Role : std::uint8_t { kReady, FOLLOWER };\n"
    results.append(_selftest_analyze("枚举值非 kCamel -> enum_value", bad_enum, ["enum_value"]))

    bad_fn = "auto doWork(int count) -> int {\n  return count;\n}\n"
    results.append(_selftest_analyze("函数 camelCase -> function_name", bad_fn, ["function_name"]))

    bad_var = "int maxCount = 0;\nmaxCount = 1;\n"
    results.append(_selftest_analyze("变量 camelCase -> variable", bad_var, ["variable"]))

    bad_param = "auto DoWork(int maxCount) -> int {\n  return maxCount;\n}\n"
    results.append(_selftest_analyze("参数 camelCase -> parameter", bad_param, ["parameter"]))

    bad_ns = "namespace Replica::Core {\n}\n"
    results.append(_selftest_analyze("命名空间大写 -> namespace", bad_ns, ["namespace"]))

    results.append(_selftest_analyze("文件名非 snake_case -> file_name", "", ["file_name"], rel="ReplicaProbe.h"))

    # ratchet：基线允许旧符号 -> 通过；同文件新增违规 -> 失败
    old_code = "enum class Role : std::uint8_t { FOLLOWER };\n"
    base_entry = {"sha256": "deadbeef", "allow": [{"kind": "enum_value", "name": "FOLLOWER"}]}
    allowed = allow_set(base_entry)
    new_violations = [v for v in analyze_naming(old_code, "f.cpp") if allow_key(v["kind"], v["name"]) not in allowed]
    ok = not new_violations
    print(f"[naming] self-test {'PASS' if ok else 'FAIL'} ratchet：基线旧符号豁免 -> 通过（剩余 {len(new_violations)}）")
    results.append(ok)

    old_plus_new = old_code + "enum class Mode : std::uint8_t { OFF };\n"
    new_violations = [v for v in analyze_naming(old_plus_new, "f.cpp") if allow_key(v["kind"], v["name"]) not in allowed]
    ok = len(new_violations) == 1 and new_violations[0]["name"] == "OFF"
    print(f"[naming] self-test {'PASS' if ok else 'FAIL'} ratchet：新增枚举值仍被拦截（{len(new_violations)} 处）")
    results.append(ok)

    ok_all = all(results)
    print(f"[naming] self-test {'PASS' if ok_all else 'FAIL'}：{sum(1 for r in results if r)}/{len(results)} 通过")
    return 0 if ok_all else 1


# ---------------------------------------------------------------------------
# 入口
# ---------------------------------------------------------------------------


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        prog="naming_check.py",
        description="复制/副本层命名 ratchet 门禁（P2-5c，49c §6.5）：只卡新增文件/新增符号",
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="只卡新增违规（默认；CI 使用）")
    mode.add_argument("--report", action="store_true", help="只读报告：存量债 + 基线概况（不失败）")
    mode.add_argument("--update-baseline", action="store_true", help="维护者重建基线（只减不增）")
    mode.add_argument("--self-test", action="store_true", help="自测命名规则与 ratchet 逻辑（不写仓库）")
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
        print(f"[naming] FAILED：扫描根目录不存在：{root}", file=sys.stderr)
        return 2
    try:
        baseline = load_baseline(root / BASELINE_REL)
        scope = select_files(root, args.files)
    except (NamingError, shape.ShapeError) as exc:
        print(f"[naming] FAILED：{exc}", file=sys.stderr)
        return 2

    try:
        if args.report:
            return cmd_report(root, scope, baseline)
        if args.update_baseline:
            if args.files:
                print("[naming] FAILED：--update-baseline 不接受 --files（基线必须覆盖完整 scope）", file=sys.stderr)
                return 2
            return cmd_update_baseline(root, baseline)
        return cmd_check(root, scope, baseline)
    except (NamingError, shape.ShapeError) as exc:
        print(f"[naming] FAILED：{exc}", file=sys.stderr)
        return 2
    except OSError as exc:
        print(f"[naming] FAILED：读取源文件失败：{exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
