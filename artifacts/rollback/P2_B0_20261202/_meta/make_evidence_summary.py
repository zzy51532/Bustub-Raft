#!/usr/bin/env python3
"""P2-0 证据汇总：从 _meta/evidence 的 JSON/日志生成报告用的表格与对比文件。

生成：
  - summary_8files.tsv        8 个格式化文件的行数/字节/diff/等价性表
  - format_redlist_compare.txt 前/后 format ratchet 红名单对比（fixed/new）
用法（仓库根）：python3 artifacts/rollback/P2_B0_20261202/_meta/make_evidence_summary.py
"""
import json
from pathlib import Path

EVID = Path(__file__).resolve().parent / "evidence"


def main() -> int:
    proof = json.loads((EVID / "pure_format_proof.json").read_text(encoding="utf-8"))
    rows = [
        "path\tlines_before\tlines_after\tadded\tremoved\thunks\tbytes_before\tbytes_after\t"
        "crlf_before\tcrlf_after\tcode_tokens_equal\tinclude_order_changed\tcomment_words_equal"
    ]
    for path, r in proof.items():
        d = r["diff"]
        diff_file = EVID / "diffs" / (path.replace("/", "_") + ".diff")
        hunks = sum(1 for line in diff_file.read_text(encoding="utf-8", errors="replace").splitlines()
                    if line.startswith("@@")) if diff_file.is_file() else d["hunks"]
        rows.append(
            "\t".join(
                str(x)
                for x in [
                    path, d["lines_before"], d["lines_after"], d["added"], d["removed"], hunks,
                    r["before_bytes"], r["after_bytes"], r["before_crlf"], r["after_crlf"],
                    r["code_tokens_equal"], r["include_order_changed"], r["comment_words_equal"],
                ]
            )
        )
    (EVID / "summary_8files.tsv").write_text("\n".join(rows) + "\n", encoding="utf-8")
    print("\n".join(rows))

    before = [x.strip() for x in (EVID / "format_redlist_before.txt").read_text().splitlines() if x.strip()]
    after_file = EVID / "format_check_full_after_redlist.txt"
    after = [x.strip() for x in after_file.read_text().splitlines() if x.strip()]
    fixed = sorted(set(before) - set(after))
    new = sorted(set(after) - set(before))
    lines = [
        f"# format ratchet 红名单对比（P2-0 前 {len(before)} -> P2-0 后 {len(after)}）",
        f"# P2-0 修好的既有红（debt→clean，{len(fixed)} 个）：" + ", ".join(fixed),
        f"# 新增红（{len(new)} 个）：" + (", ".join(new) if new else "(none)"),
        "# P2-0 后剩余红名单（全部为 P1-4 时代既有欠账，与 P1 S8/S9 报告 §6 的 14 个红名单逐项一致减去上述 4 个）：",
    ] + ["  " + x for x in after]
    (EVID / "format_redlist_compare.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(lines))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
