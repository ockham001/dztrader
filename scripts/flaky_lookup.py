#!/usr/bin/env python3
"""flaky_lookup.py — docs/agents/flaky-tests.md 登记表的只读紧凑检索入口（#1402）

## 为什么需要

`docs/agents/flaky-tests.md` 的「登记表」一节约 70 KB，每行是一条 1–4 KB 的长行
（症状 / 两次 attempt 证据 / 处置）。flake 相关票读规则之外通常只需要看同文件或同族
的几条登记，但 `sed` / `grep` / `contract_slice.py … 登记表` 都会把整行或整表灌进
上下文（实测单次 35–70 KB，甚至被宿主截尾）。本脚本按测试名 / 测试文件 / 关键字过滤，
**每命中行只输出一行 ≤240 字符摘要**；需要原文时再用 `--full <行号>` 取整行。

只读入口：不改登记表内容 / 行序 / 锚点，不新建门禁（flaky-tests 规则 5 仍非门禁）。

## 用法

    python3 scripts/flaky_lookup.py '<测试名|测试文件|关键字>' [<模式> ...]
    python3 scripts/flaky_lookup.py --full <行号>
    python3 scripts/flaky_lookup.py --help
    python3 scripts/flaky_lookup.py --selftest
    python3 scripts/flaky_lookup.py --file <路径> ...   # 自测 / 自定义路径（默认 docs/agents/flaky-tests.md）

- 过滤：大小写不敏感的子串，匹配整条登记行；多个模式为 AND（都命中的行才输出）。
- `--full <行号>`：原样打印该行（不截断 / 不改写）；行号就是摘要行首的 `L<表行号>`。
- `--selftest`：只跑内置夹具（命中 / 不命中 / 长行截断 / `--full` / 空表），不读真实登记表。

## 输出格式

过滤命中时每行一条摘要（硬上限 240 字符，截断用 `…`）：

    L<表行号> | <测试名（首格，截断 ~120 字符）> | <平台 / 分片（截断 ~34 字符）> | <处置摘要（截断 ~80 字符）>

- 表行号 = `docs/agents/flaky-tests.md` 中的物理行号（1 起）。
- 处置摘要优先抽 `已修：#N` 短标记（即使它埋在处置列后段也抽出来，N 可回原行核对）；
  没有该标记时取处置列起始文本（其中通常就是 `rerun 绿 = flake 确认` / `观察` / `待办`
  等短标记）；若 `待办` / `观察` 标记位于截断点之后则改从该标记处截取。
- 不命中时 stdout 为空（不打印占位行）。

## 退出码

    0  命中至少一条 / --full 打印成功 / --help / --selftest 通过
    1  无命中（stdout 为空）/ --selftest 失败
    2  参数或环境错误（缺 / 空过滤模式、未知参数、文件不可读、缺 `## 登记表` 小节、
       表行损坏、`--full` 指向非数据行等）

脚本只读打开登记表，不产生任何写操作（不产生 git 脏改动）。
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_LEDGER = REPO_ROOT / "docs" / "agents" / "flaky-tests.md"

TABLE_HEADING = "## 登记表"
MAX_SUMMARY_CHARS = 240
TEST_NAME_BUDGET = 120
PLATFORM_BUDGET = 34
DISPOSITION_BUDGET = 76
SEPARATOR = " | "
ELLIPSIS = "…"

# 处置列短标记（按优先级）：`已修：#N` 最有用（可回原行核对 N），其次 `已开 … #N`；
# `待办` / `观察` 只在被截断点挡住时才改从标记处起截（前导的规则 1 确认等语境尽量保留）。
RE_FIXED = re.compile(r"已修\s*[：:]\s*#\d+")
RE_OPEN_BUG = re.compile(r"已开[^；;。，,]{0,16}#\d+")
RE_PENDING = re.compile(r"待办|待修|待观察|待确认|待处理|待定")
RE_OBSERVE = re.compile(r"登记观察|观察")


class LookupError(Exception):
    """登记表 / 查询输入问题（对应退出码 2）。"""


@dataclass(frozen=True)
class Row:
    """登记表的一条数据行（lineno 为文件物理行号，1 起）。"""

    lineno: int
    raw: str
    test: str
    platform: str
    disposition: str


def _split_cells(raw: str) -> list[str]:
    """按未转义的 `|` 切 Markdown 表格行（登记表内 `|` 写作 `\\|`）。"""
    stripped = raw.strip()
    if not stripped.startswith("|"):
        raise LookupError(f"not a table row: {stripped[:40]!r}")
    parts = re.split(r"(?<!\\)\|", stripped)
    if parts and parts[0] == "":
        parts = parts[1:]
    if parts and parts[-1] == "":
        parts = parts[:-1]
    return [part.strip() for part in parts]


def _is_separator(cells: list[str]) -> bool:
    return bool(cells) and all(
        re.fullmatch(r":?-{3,}:?", cell.replace(" ", "")) for cell in cells
    )


def parse_ledger_lines(lines: list[str]) -> list[Row]:
    """解析 `## 登记表` 小节的数据行；空表返回 []，缺表 / 坏行抛 LookupError。"""
    heading_idx = None
    for idx, line in enumerate(lines):
        if line.strip() == TABLE_HEADING:
            heading_idx = idx
            break
    if heading_idx is None:
        raise LookupError(f"missing table heading: {TABLE_HEADING}")

    idx = heading_idx + 1
    while idx < len(lines) and lines[idx].strip() == "":
        idx += 1
    if idx >= len(lines) or not lines[idx].strip().startswith("|"):
        raise LookupError(f"missing table under heading: {TABLE_HEADING}")
    header_cells = _split_cells(lines[idx])
    idx += 1
    if idx >= len(lines) or not lines[idx].strip().startswith("|"):
        raise LookupError("missing table separator row")
    separator_cells = _split_cells(lines[idx])
    if not _is_separator(separator_cells):
        raise LookupError("missing table separator row")
    if len(separator_cells) != len(header_cells):
        raise LookupError(
            f"table separator has {len(separator_cells)} columns, header has {len(header_cells)}"
        )
    expected_columns = len(header_cells)
    if expected_columns != 5:
        raise LookupError(
            f"unexpected table shape: expected 5 columns, header has {expected_columns}"
        )

    idx += 1
    rows: list[Row] = []
    while idx < len(lines):
        raw = lines[idx]
        if not raw.strip().startswith("|"):
            break
        cells = _split_cells(raw)
        if len(cells) != expected_columns:
            raise LookupError(
                f"malformed table row at line {idx + 1}: "
                f"expected {expected_columns} columns, got {len(cells)}"
            )
        rows.append(
            Row(
                lineno=idx + 1,
                raw=raw,
                test=cells[0],
                platform=cells[1],
                disposition=cells[4],
            )
        )
        idx += 1
    return rows


def load_rows(path: Path) -> list[Row]:
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise LookupError(f"cannot read ledger: {path}: {exc}") from exc
    return parse_ledger_lines(text.splitlines())


def _clean(text: str) -> str:
    """摘要显示用的轻清洗：去加粗 / 反引号并折叠空白（保留 `__tests__` 里的下划线）。"""
    text = text.replace("**", "").replace("`", "")
    return re.sub(r"\s+", " ", text).strip()


def clip_text(text: str, budget: int) -> str:
    if len(text) <= budget:
        return text
    if budget <= 1:
        return text[: max(0, budget)]
    return text[: budget - 1] + ELLIPSIS


def summarize_disposition(cell: str, budget: int = DISPOSITION_BUDGET) -> str:
    """处置摘要：优先 `已修：#N`，其次 `待办` / `观察` 等短标记，截断到 budget。"""
    text = _clean(cell)
    for pattern in (RE_FIXED, RE_OPEN_BUG):
        match = pattern.search(text)
        if match:
            return clip_text(text[match.start() :], budget)
    head = clip_text(text, budget)
    if len(text) > budget:
        for pattern in (RE_PENDING, RE_OBSERVE):
            match = pattern.search(text)
            if match and match.start() >= budget - 1:
                return clip_text(text[match.start() :], budget)
    return head


def format_summary(row: Row) -> str:
    """把一条登记行压成 ≤240 字符单行摘要。"""
    label = f"L{row.lineno}"
    content_budget = MAX_SUMMARY_CHARS - len(label) - 3 * len(SEPARATOR)
    # 平台 ~34、处置 ~80（76），余下给测试名（~120）；行号异常长时按比例压缩仍守住 240
    platform_budget = min(PLATFORM_BUDGET, max(0, content_budget // 3))
    disposition_budget = min(DISPOSITION_BUDGET, max(0, content_budget // 3))
    remaining = max(0, content_budget - platform_budget - disposition_budget)
    test_budget = min(TEST_NAME_BUDGET, remaining)
    fields = (
        label,
        clip_text(_clean(row.test), test_budget),
        clip_text(_clean(row.platform), platform_budget),
        summarize_disposition(row.disposition, disposition_budget),
    )
    return clip_text(SEPARATOR.join(fields), MAX_SUMMARY_CHARS)


def filter_rows(rows: list[Row], patterns: list[str]) -> list[Row]:
    folded = [pattern.casefold() for pattern in patterns]
    return [row for row in rows if all(pattern in row.raw.casefold() for pattern in folded)]


def find_full_row(rows: list[Row], lineno: int) -> Row:
    for row in rows:
        if row.lineno == lineno:
            return row
    raise LookupError(f"line {lineno} is not a table data row")


SELFTEST_HEADER = [
    "# Flaky 测试登记",
    "",
    "## 登记表",
    "",
    "| 测试 | 平台 / 分片 | 症状 | 证据（两次 attempt） | 处置 |",
    "|---|---|---|---|---|",
]
SELFTEST_ALPHA = (
    "| `SelfTest.Alpha`（`apps/demo/tests/self_test.cpp:1`）"
    " | Windows / `ctp-master` | SYMPTOM_TOKEN | EVIDENCE_TOKEN"
    " | **已修：#321**——示例处置 |"
)
SELFTEST_LONG = (
    "| `SelfTest.Long" + "Y" * 140 + "`（`apps/demo/tests/self_long_test.cpp:2`）"
    " | Linux / `libs-rest`（`C++ Tests (shard)`）"
    " | SYMPTOM_TOKEN | EVIDENCE_TOKEN"
    " | rerun 绿 = flake 确认（规则 1）；" + "丙" * 120
    + "；**已修：#654**——" + "丁" * 100 + " |"
)


def selftest() -> tuple[bool, str]:
    """内置夹具自测：不读真实登记表，覆盖命中 / 不命中 / 长行截断 / --full / 空表。"""
    failures: list[str] = []

    def check(name: str, condition: bool, detail: str) -> None:
        if not condition:
            failures.append(f"{name}: {detail}")

    lines = SELFTEST_HEADER + [SELFTEST_ALPHA, SELFTEST_LONG]
    rows = parse_ledger_lines(lines)
    check("row count", len(rows) == 2, f"got {len(rows)}")
    check("line numbers", [row.lineno for row in rows] == [7, 8], str([r.lineno for r in rows]))

    alpha_hits = filter_rows(rows, ["SelfTest.Alpha"])
    check("hit by test name", len(alpha_hits) == 1, str(len(alpha_hits)))
    if alpha_hits:
        summary = format_summary(alpha_hits[0])
        check(
            "alpha summary",
            summary.startswith("L7 | ")
            and "已修：#321" in summary
            and "Windows / ctp-master" in summary
            and len(summary) <= MAX_SUMMARY_CHARS,
            summary,
        )
        check(
            "summary omits symptom/evidence columns",
            "SYMPTOM_TOKEN" not in summary and "EVIDENCE_TOKEN" not in summary,
            summary,
        )

    check("hit by file", len(filter_rows(rows, ["self_test.cpp"])) == 1, "file filter")
    check("hit by keyword", len(filter_rows(rows, ["EVIDENCE_TOKEN"])) == 2, "keyword filter")
    check("case-insensitive", len(filter_rows(rows, ["selftest.alpha"])) == 1, "case filter")
    check("and semantics", len(filter_rows(rows, ["SelfTest", "Alpha"])) == 1, "and filter")
    check("no hit", filter_rows(rows, ["NoSuchSelfTest"]) == [], "expected empty")
    boundary = summarize_disposition("丙" * 75 + "观察二次复发按规则 3 开票", 76)
    check("observe marker at clip boundary", boundary.startswith("观察"), boundary)

    long_hits = filter_rows(rows, ["SelfTest.Long"])
    check("long hit", len(long_hits) == 1, str(len(long_hits)))
    if long_hits:
        summary = format_summary(long_hits[0])
        parts = summary.split(SEPARATOR)
        check(
            "long summary budget",
            len(summary) <= MAX_SUMMARY_CHARS
            and len(parts) == 4
            and len(parts[1]) <= 120
            and len(parts[2]) <= 40
            and len(parts[3]) <= 80
            and parts[3].endswith(ELLIPSIS)
            and ELLIPSIS in summary,
            f"len={len(summary)} summary={summary!r}",
        )
        check(
            "buried 已修：#N extracted",
            "已修：#654" in summary and "已修：#321" not in summary,
            summary,
        )

    full = find_full_row(rows, 8)
    check("--full returns verbatim row", full.raw == SELFTEST_LONG, full.raw[:60])
    try:
        find_full_row(rows, 5)
        check("--full rejects non-data line", False, "line 5 accepted")
    except LookupError:
        check("--full rejects non-data line", True, "")

    empty_rows = parse_ledger_lines(lines[:6])
    check("empty table", empty_rows == [] and filter_rows(empty_rows, ["x"]) == [], str(empty_rows))

    try:
        parse_ledger_lines(["# Flaky 测试登记", "", "没有登记表"])
        check("missing heading errors", False, "missing heading accepted")
    except LookupError:
        check("missing heading errors", True, "")

    if failures:
        return False, "\n".join(f"FAIL {failure}" for failure in failures)
    return True, (
        "selftest OK: 命中 / 不命中 / 长行截断 / --full / 空表 / 缺表报错"
    )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="flaky_lookup.py",
        description=(
            "docs/agents/flaky-tests.md 登记表的只读紧凑检索入口（#1402）。\n"
            "按测试名 / 测试文件 / 关键字过滤；不整表 dump、不宽 grep 整行。"
        ),
        epilog=(
            "输出格式：每命中行一行摘要 ≤240 字符\n"
            "    L<表行号> | <测试名截断 ~120> | <平台截断 ~34> | <处置摘要截断 ~80>\n"
            "  --full <行号> 才原样打印完整行；不命中 stdout 为空。\n"
            "\n"
            "退出码：\n"
            "    0  命中至少一条 / --full 成功 / --help / --selftest 通过\n"
            "    1  无命中（stdout 为空）/ --selftest 失败\n"
            "    2  参数或环境错误（缺 / 空过滤模式、未知参数、文件不可读、缺 `## 登记表`、\n"
            "       表行损坏、--full 指向非数据行）\n"
            "\n"
            "示例：\n"
            "    python3 scripts/flaky_lookup.py StrategyControllerTest\n"
            "    python3 scripts/flaky_lookup.py strategy_controller_test.cpp\n"
            "    python3 scripts/flaky_lookup.py '已修：#1394'\n"
            "    python3 scripts/flaky_lookup.py --full 79\n"
            "    python3 scripts/flaky_lookup.py --selftest"
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "patterns",
        nargs="*",
        metavar="模式",
        help="大小写不敏感的原子串，匹配整条登记行；多个模式为 AND（都命中的行才输出）",
    )
    parser.add_argument(
        "--full",
        type=int,
        metavar="行号",
        help="原样打印指定表行（不截断）；行号取自摘要行首的 L<行号>",
    )
    parser.add_argument(
        "--file",
        type=Path,
        default=DEFAULT_LEDGER,
        metavar="路径",
        help="登记表路径（默认 docs/agents/flaky-tests.md；自测 / 自定义时用）",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="只跑内置夹具自测（不读真实登记表）",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    if args.selftest:
        if args.patterns or args.full is not None:
            parser.error("--selftest takes no other arguments")
        ok, message = selftest()
        if not ok:
            print(message, file=sys.stderr)
            return 1
        print(message)
        return 0

    if args.full is not None and args.patterns:
        parser.error("--full cannot be combined with filter patterns")
    if args.full is None and not args.patterns:
        parser.error("missing filter pattern (or use --full <line>)")
    if any(not pattern.strip() for pattern in args.patterns):
        parser.error("empty filter pattern")

    try:
        rows = load_rows(args.file)
        if args.full is not None:
            print(find_full_row(rows, args.full).raw)
            return 0
    except LookupError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    matched = filter_rows(rows, args.patterns)
    for row in matched:
        print(format_summary(row))
    return 0 if matched else 1


if __name__ == "__main__":
    sys.exit(main())
