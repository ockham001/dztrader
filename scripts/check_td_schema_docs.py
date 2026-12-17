#!/usr/bin/env python3
"""check_td_schema_docs.py — 交易库（trade.db）schema 版本/表数文档漂移检查（#952）

## 为什么需要

#933 把 `trade.db` 从 schema v4 / 五张表升到 v5 / 六张表（新增 `transfer_serials`），
改了 `GLOSSARY.md` 的「转账流水」词条，却漏改同文件「交易库」词条（仍写 `schema v4`，
`五张表`）。#933 的 Standards 轴 BLOCKING 与 Spec 轴 AC8 FAIL 同时命中——说明跨文档的
「当前态交易库 schema 版本/表数」此前只靠人肉 grep，没有机械检查。

## 真相源

`libs/tdstore` 是交易库 schema 的唯一真相源，本检查器从源码**机械读取**、不硬编码数字：

- `libs/tdstore/include/dztrader/tdstore/schema_catalog.h` 的 `kTdSchemaVersion = N`；
- `libs/tdstore/src/schema_catalog.cpp` 的 `tables()`（`kAll` 的表数，并核对各表声明名）。

版本/表数变更时检查自动跟随；若真相源解析失败（文件缺失/格式变化）按环境错误 exit 2，
不静默放绿。

## 扫描面

版本控制内的当前态文档：`GLOSSARY.md`、`README.md`、`docs/**`；排除历史/归档目录
`docs/adr/`、`docs/specs/`、`docs/plans/`、`docs/superpowers/`。只扫 tracked 文件
（`git ls-files -z`），天然跳过 build/、.cache/ 等运行产物。

逐行检查，且该行必须含交易库语境（`交易库` / `trade.db` / `tdstore` / `td_schemas`）才进入
匹配，避免把行情库（`market.db`）的 `schema v2` 或交易数据页的「五表」误判为交易库口径。

## 规则（doc 值 vs 真相源）

- 版本形态：`schema vN`、`交易库 vN`、`交易库 = N`（含全角等号）；
- 表数形态：`N 张交易表` / `N 张账户交易表`（N 为阿拉伯数字或中文数字），以及
  `N张表`（只认 `三`–`十`/数字且带「张」字；不带「张」的「五表」是交易数据页五表并集
  等 UI 口径，不在本检查范围）；
- 表格版本列：交易库语境行里的 `| vN（...）` 形态（如 `docs/architecture.md` 的库表行）。

## 豁免（不靠沉默跳过）

1. **历史/归档目录**：`docs/adr/`（ADR 历史原文与 Amend）、`docs/specs/`、`docs/plans/`、
   `docs/superpowers/` 整目录不扫。
2. **历史语境行**：行内明确出现 `当时` / `此前` / `历史上` / `曾经` / `原先` 等历史限定词
   时豁免（如「#802 当时交易库 v4 不变」）。
3. **版本迁移箭头**：形如 `schema v1 → v2` / `交易库 v2 → v3` 的迁移叙述豁免——箭头必须
   **紧跟在该版本号之后**（只允许空白），表示历史变迁而非当前态；行内其它位置的箭头
   （如「降级 → 200」）不豁免本行的版本声明。
4. **显式 allowlist（带理由）**：`ALLOWLIST` 逐条登记 `(相对路径, 行内特征子串, 理由)`——
   用于语义上确实指别的库/表（如 `instruments` 表的 `schema v2`）或无法稳定机械区分的
   历史表述。参照 `scripts/check_docs_links.py` 的 `SYMBOL_ALLOWLIST` 先例：宁可显式
   登记理由，也不放宽成静默跳过。allowlist 未命中任何行时报告 stale 条目并 exit 1。

## 输出与退出码

- 命中：逐行 `file:line: <kind> doc=<值> actual=<真相值> | <修复提示>`；任一命中 exit 1。
- 通过：`OK: <N> current-state doc file(s) scanned, 0 td schema drift hits`，exit 0。
- 参数/环境错误（`--root` 不存在、`git ls-files` 失败、真相源解析失败）：exit 2。

用法:
  python3 scripts/check_td_schema_docs.py                # 扫本仓
  python3 scripts/check_td_schema_docs.py --root <dir>   # 指定仓库根（夹具/手工红绿）
  python3 scripts/check_td_schema_docs.py --selftest     # 临时 git 仓库夹具自测
  python3 scripts/check_td_schema_docs.py --allowlist "PATH|NEEDLE|REASON"
  python3 scripts/check_td_schema_docs.py --no-default-allowlist   # 夹具隔离用
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]

SCHEMA_HEADER = "libs/tdstore/include/dztrader/tdstore/schema_catalog.h"
SCHEMA_SOURCE = "libs/tdstore/src/schema_catalog.cpp"

# 当前态文档扫描面（与 check_docs_links.py / check_glossary_avoid_terms.py 同口径：
# tracked 文件 + 目录过滤）。
SCAN_ROOTS = ("GLOSSARY.md", "README.md", "docs/")
EXCLUDED_PREFIXES = (
    "docs/adr/",
    "docs/specs/",
    "docs/plans/",
    "docs/superpowers/",
)

TRADE_CONTEXT_RE = re.compile(r"交易库|trade\.db|tdstore|td_schemas")
# 「历史库」是 dzsysmon 的领域词（与交易库并列出现在同一行），不能把「历史」整词当历史
# 语境——否则 GLOSSARY 交易库词条里「与 dzsysmon 的『历史库』也是不同文件」会把当前态
# 声明误豁免。因此只认「历史上」/「历史性」等明确的历史限定，以及当时/此前/曾经/原先。
HISTORICAL_RE = re.compile(r"当时|此前|历史上|历史性|曾经|原先|早先")
TRANSITION_RE = re.compile(r"^\s*(?:→|->)\s*v?\d")

VERSION_RE = re.compile(r"kTdSchemaVersion\s*=\s*(\d+)")
TABLES_ARRAY_RE = re.compile(
    r"std::array\s*<\s*dbschema::TableSchema\s*,\s*(\d+)\s*>\s*kAll\s*=\s*\{([^}]*)\}",
    re.DOTALL,
)
TABLE_NAME_RE = re.compile(
    r"constexpr\s+TableSchema\s+(\w+)\s*=\s*\{[^}]*?\.name\s*=\s*\"([^\"]+)\"",
    re.DOTALL,
)

SCHEMA_VERSION_RE = re.compile(r"schema\s+v(\d+)", re.IGNORECASE)
TRADE_VERSION_RE = re.compile(r"交易库\s*v(\d+)", re.IGNORECASE)
TRADE_EQUALS_RE = re.compile(r"交易库\s*[=＝]\s*v?(\d+)")
COUNT_TRADE_RE = re.compile(r"([0-9]+|[一二两三四五六七八九十]+)\s*张(?:账户)?交易表")
COUNT_GENERIC_RE = re.compile(r"([三四五六七八九十]|[0-9]+)\s*张表")
TABLE_VERSION_CELL_RE = re.compile(r"\|\s*v(\d+)\s*[（(]")

CN_NUMBERS = {
    "一": 1,
    "二": 2,
    "两": 2,
    "三": 3,
    "四": 4,
    "五": 5,
    "六": 6,
    "七": 7,
    "八": 8,
    "九": 9,
    "十": 10,
}

# 显式 allowlist：(相对路径, 行内特征子串, 理由)。行号会漂移，所以按路径 + 子串登记。
ALLOWLIST: tuple[tuple[str, str, str], ...] = (
    (
        "docs/components/dztd_ctp.md",
        "schema v3 只把 `instruments` 迁出交易库",
        "描述 v3 的历史变更（#645 / ADR 0073 决策 8），不是当前交易库版本声明",
    ),
    (
        "docs/frame_contracts/instrument.md",
        "schema v2，ADR 0071",
        "指 `instruments` 表 schema v2（ADR 0071），不是交易库版本",
    ),
    (
        "docs/frame_contracts/td-data-sync.md",
        "`instruments` 表 schema v2 随 #626 落地",
        "指 `instruments` 表 schema v2（ADR 0071），不是交易库版本",
    ),
    (
        "docs/unit-test-standard.md",
        "四张表含合约字典",
        "指行情库 market.db 夹具的四张表（instruments + 小节三表），不是交易库表数",
    ),
)


@dataclass(frozen=True)
class Truth:
    """交易库真相源（从 libs/tdstore 源码机械读取）。"""

    version: int
    table_count: int
    table_names: tuple[str, ...]


@dataclass(frozen=True)
class Hit:
    """一处当前态文档漂移。"""

    path: str
    line: int
    kind: str
    doc_value: str
    actual_value: str
    matched: str

    def render(self) -> str:
        hint = (
            f"update to {self.actual_value}"
            if self.kind in ("version", "table-count")
            else "update to match libs/tdstore"
        )
        return (
            f"{self.path}:{self.line}: {self.kind} doc={self.doc_value} "
            f"actual={self.actual_value} ({self.matched!r}) | fix: {hint}"
        )


def read_truth(root: Path) -> Truth:
    """从 libs/tdstore 源码读 kTdSchemaVersion 与 tables() 表数/表名。"""
    header = (root / SCHEMA_HEADER).read_text(encoding="utf-8")
    source = (root / SCHEMA_SOURCE).read_text(encoding="utf-8")
    version_match = VERSION_RE.search(header)
    if not version_match:
        raise ValueError(f"cannot parse kTdSchemaVersion from {SCHEMA_HEADER}")
    array_match = TABLES_ARRAY_RE.search(source)
    if not array_match:
        raise ValueError(f"cannot parse tables() kAll array from {SCHEMA_SOURCE}")
    declared_count = int(array_match.group(1))
    idents = re.findall(r"\b(\w+)\b", array_match.group(2))
    names_by_ident = dict(TABLE_NAME_RE.findall(source))
    names: list[str] = []
    for ident in idents:
        if ident not in names_by_ident:
            raise ValueError(f"table schema {ident} referenced in kAll has no declaration")
        names.append(names_by_ident[ident])
    if declared_count != len(names):
        raise ValueError(
            f"tables() declares {declared_count} tables but kAll lists {len(names)}"
        )
    return Truth(int(version_match.group(1)), len(names), tuple(names))


def tracked_doc_files(root: Path) -> list[str]:
    """当前态文档候选文件（相对路径，稳定排序）。"""
    out = subprocess.run(
        ["git", "-C", str(root), "ls-files", "-z"],
        capture_output=True,
        check=True,
    ).stdout
    rels = [name for name in out.decode("utf-8").split("\0") if name]
    selected: list[str] = []
    for rel in rels:
        if rel.startswith(EXCLUDED_PREFIXES):
            continue
        if any(rel == root_file or rel.startswith(root_file) for root_file in SCAN_ROOTS):
            selected.append(rel)
    return sorted(selected)


def read_text_or_none(path: Path) -> str | None:
    """读 UTF-8 文本；含 NUL 或解码失败的二进制文件返回 None（跳过）。"""
    try:
        data = path.read_bytes()
    except OSError:
        return None
    if b"\x00" in data:
        return None
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        return None


def parse_count(token: str) -> int | None:
    """把阿拉伯数字或中文数字解析成整数。"""
    if token.isdigit():
        return int(token)
    return CN_NUMBERS.get(token)


def allowlisted(rel: str, line: str, allowlist: tuple[tuple[str, str, str], ...]) -> bool:
    """该行是否命中带理由的显式 allowlist。"""
    return any(path == rel and needle in line for path, needle, _reason in allowlist)


def allowlist_hit_indices(
    rel: str, line: str, allowlist: tuple[tuple[str, str, str], ...]
) -> set[int]:
    """该行命中的 allowlist 条目下标（stale 检测按实际进入匹配的行登记）。"""
    return {
        index
        for index, (path, needle, _reason) in enumerate(allowlist)
        if path == rel and needle in line
    }


def line_reaches_matching(line: str) -> bool:
    """该行是否会进入版本/表数匹配（交易库语境、非历史语境、至少一个候选形态）。"""
    if not TRADE_CONTEXT_RE.search(line) or HISTORICAL_RE.search(line):
        return False
    for regex in (SCHEMA_VERSION_RE, TRADE_VERSION_RE, TRADE_EQUALS_RE, TABLE_VERSION_CELL_RE):
        for match in regex.finditer(line):
            if not TRANSITION_RE.search(line[match.end():]):
                return True
    return bool(COUNT_TRADE_RE.search(line) or COUNT_GENERIC_RE.search(line))


def scan_text(
    rel: str,
    text: str,
    truth: Truth,
    allowlist: tuple[tuple[str, str, str], ...] = ALLOWLIST,
) -> list[Hit]:
    """按行扫描当前态文档，返回交易库 schema 版本/表数漂移。"""
    hits: list[Hit] = []
    actual_count = str(truth.table_count)
    for lineno, line in enumerate(text.splitlines(), 1):
        if not TRADE_CONTEXT_RE.search(line):
            continue
        if HISTORICAL_RE.search(line):
            continue
        if allowlisted(rel, line, allowlist):
            continue

        # 版本形态（紧跟版本号的箭头表示迁移叙述，属历史，不报）。
        for kind, regex in (
            ("version", SCHEMA_VERSION_RE),
            ("version", TRADE_VERSION_RE),
            ("version", TRADE_EQUALS_RE),
            ("version", TABLE_VERSION_CELL_RE),
        ):
            for match in regex.finditer(line):
                if TRANSITION_RE.search(line[match.end():]):
                    continue
                doc_value = match.group(1)
                if int(doc_value) != truth.version:
                    hits.append(
                        Hit(rel, lineno, kind, doc_value, str(truth.version), match.group(0))
                    )

        # 表数形态：先查带「交易表」的明确形态，再查带「张」的泛化形态（去重同一跨度）。
        seen_spans: set[tuple[int, int]] = set()
        for regex in (COUNT_TRADE_RE, COUNT_GENERIC_RE):
            for match in regex.finditer(line):
                span = (match.start(), match.end())
                if span in seen_spans:
                    continue
                seen_spans.add(span)
                count = parse_count(match.group(1))
                if count is None:
                    continue
                if count != truth.table_count:
                    hits.append(
                        Hit(
                            rel,
                            lineno,
                            "table-count",
                            str(count),
                            actual_count,
                            match.group(0),
                        )
                    )
    return hits


def scan(
    root: Path,
    allowlist: tuple[tuple[str, str, str], ...] = ALLOWLIST,
) -> tuple[list[Hit], int, list[str]]:
    """扫描 root 当前态文档，返回 (排序后的命中, 扫描文件数, stale allowlist 描述)。"""
    truth = read_truth(root)
    rels = tracked_doc_files(root)
    hits: list[Hit] = []
    scanned = 0
    seen_allowlist: set[int] = set()
    for rel in rels:
        text = read_text_or_none(root / rel)
        if text is None:
            continue
        scanned += 1
        for line in text.splitlines():
            if not line_reaches_matching(line):
                continue
            seen_allowlist |= allowlist_hit_indices(rel, line, allowlist)
        hits.extend(scan_text(rel, text, truth, allowlist))
    hits.sort(key=lambda hit: (hit.path, hit.line, hit.kind, hit.doc_value))
    stale = [
        f"{path}: allowlist entry {needle!r} matched no line"
        for index, (path, needle, _reason) in enumerate(allowlist)
        if index not in seen_allowlist
    ]
    return hits, scanned, stale


def _init_repo(base: Path, files: dict[str, str]) -> Path:
    """在 base 建一个最小 git 仓库并把 files 加入 index（供 selftest 用）。"""
    for rel, content in files.items():
        path = base / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
    subprocess.run(["git", "init", "-q"], cwd=base, check=True)
    subprocess.run(["git", "add", "-A"], cwd=base, check=True)
    return base


def _truth_files(version: int = 5, tables: tuple[str, ...] = (
    "orders",
    "trades",
    "positions",
    "trading_accounts",
    "settlement_statements",
    "transfer_serials",
)) -> dict[str, str]:
    """构造最小 libs/tdstore 真相源夹具。"""
    decls = "\n".join(
        f'constexpr TableSchema k{name.title().replace("_", "")} = {{\n    .name = "{name}",\n}};'
        for name in tables
    )
    idents = ", ".join(f"k{name.title().replace('_', '')}" for name in tables)
    return {
        SCHEMA_HEADER: f"inline constexpr int kTdSchemaVersion = {version};\n",
        SCHEMA_SOURCE: (
            f"{decls}\n\nstd::span<const dbschema::TableSchema> tables() {{\n"
            f"    static const std::array<dbschema::TableSchema, {len(tables)}> kAll = {{\n"
            f"        {idents}}};\n"
            "    return kAll;\n"
            "}\n"
        ),
    }


def _run_checker(root: Path, extra_args: list[str] | None = None) -> subprocess.CompletedProcess[str]:
    """以子进程跑本检查器，拿真实退出码与 stdout/stderr。"""
    return subprocess.run(
        [sys.executable, str(Path(__file__).resolve()), "--root", str(root)]
        + (extra_args or []),
        capture_output=True,
        text=True,
    )


def selftest() -> int:
    """检查器自测：临时 git 仓库夹具，断言真实退出码与输出。

    覆盖：① 当前态 v5/六表绿 ② 旧 v4/五张表红且输出含 文件:行号 + doc vs actual
    ③ ADR 历史文本忽略 ④ allowlist 行忽略 ⑤ 「当时/此前/历史」语境行忽略
    ⑥ 版本迁移箭头忽略 ⑦ 真相源变更后检查自动跟随（v6/七表夹具）⑧ 排除目录
    （specs/plans/superpowers）忽略 ⑨ 行情库 schema v2 / 交易数据页「五表」不误报
    ⑩ stale allowlist 报错。
    """
    failures: list[str] = []
    case_count = 0

    def check(
        name: str,
        files: dict[str, str],
        expected_rc: int,
        expect_contains: list[str] | None = None,
        expect_not_contains: list[str] | None = None,
        extra_args: list[str] | None = None,
    ) -> None:
        nonlocal case_count
        case_count += 1
        with tempfile.TemporaryDirectory() as tmp:
            root = _init_repo(Path(tmp), files)
            proc = _run_checker(root, ["--no-default-allowlist", *(extra_args or [])])
            ok = proc.returncode == expected_rc
            if ok and expect_contains:
                ok = all(fragment in proc.stdout for fragment in expect_contains)
            if ok and expect_not_contains:
                ok = all(fragment not in proc.stdout for fragment in expect_not_contains)
            if not ok:
                failures.append(
                    f"case {case_count} ({name}): expected rc={expected_rc}, "
                    f"contains={expect_contains!r}, not_contains={expect_not_contains!r}; "
                    f"got rc={proc.returncode}, stdout={proc.stdout.strip()!r}, "
                    f"stderr={proc.stderr.strip()!r}"
                )

    # ① 当前态 v5/六表绿（含多种合法形态）。
    check(
        "current v5/six tables green",
        {
            **_truth_files(),
            "GLOSSARY.md": (
                "**交易库**：\n"
                "`$DZTRADER_HOME/db/trade.db`（schema v5，六张表）。\n"
                "行情库 `market.db` schema v2（ADR 0073）。\n"
            ),
            "docs/architecture.md": (
                "| 交易库 | `trade.db` | 六张账户交易表 | v5 |\n"
                "交易库 v5（六张交易表）；交易库 = 5。\n"
            ),
        },
        expected_rc=0,
        expect_contains=["OK: 2 current-state doc file(s) scanned, 0 td schema drift hits"],
    )

    # ② 旧 v4/五张表红：输出含文件:行号、doc vs actual、修复提示。
    check(
        "old v4/five tables red",
        {
            **_truth_files(),
            "GLOSSARY.md": (
                "**交易库**：\n"
                "`$DZTRADER_HOME/db/trade.db`（schema v4，五张表）。\n"
            ),
            "docs/architecture.md": "| 交易库 | `trade.db` | 五张账户交易表 | v4（`libs/tdstore`） |\n",
        },
        expected_rc=1,
        expect_contains=[
            "GLOSSARY.md:2: version doc=4 actual=5",
            "GLOSSARY.md:2: table-count doc=5 actual=6",
            "docs/architecture.md:1: version doc=4 actual=5",
            "docs/architecture.md:1: table-count doc=5 actual=6",
            "fix: update to 5",
            "fix: update to 6",
        ],
    )

    # ③ ADR 历史原文/Amend 忽略（整目录不扫）。
    check(
        "ADR historical text ignored",
        {
            **_truth_files(),
            "docs/adr/0041-sqlite-only-trade-store-schema-v1.md": (
                "交易库 schema v4，五张表。\n"
            ),
        },
        expected_rc=0,
    )

    # ④ allowlist 行忽略（夹具走显式 --allowlist 入口；带理由的条目豁免对应行）。
    check(
        "allowlist line ignored",
        {
            **_truth_files(),
            "docs/components/dztd_ctp.md": (
                "**交易库 `positions` 表只有 `frozen_volume` 单列**"
                "（schema v3 只把 `instruments` 迁出交易库，这张表不变）。\n"
            ),
            "docs/frame_contracts/instrument.md": (
                "交易库文件名（`trade.db`）…（schema v2，ADR 0071）\n"
            ),
        },
        expected_rc=0,
        extra_args=[
            "--allowlist",
            "docs/components/dztd_ctp.md|schema v3 只把 `instruments` 迁出交易库|历史变更",
            "--allowlist",
            "docs/frame_contracts/instrument.md|schema v2，ADR 0071|instruments 表版本",
        ],
    )

    # ⑤ 「当时/此前/历史」语境行忽略。
    check(
        "historical-context line ignored",
        {
            **_truth_files(),
            "docs/components/dztd_ctp.md": (
                "- 不升 schema 版本（#802 当时交易库 v4 不变；后续见 #739 / #933）。\n"
                "- 此前交易库 schema v4，五张表。\n"
            ),
        },
        expected_rc=0,
    )

    # ⑥ 迁移箭头忽略；但行内其它位置的箭头不豁免版本声明（防假绿）。
    check(
        "transition arrow ignored",
        {
            **_truth_files(),
            "docs/frame_contracts/instrument.md": (
                "新旧 td 不得混跑：schema v1 → v2（`instruments` 15 列）与本次分库"
                "（交易库 v2 → v3、行情库从无到 v2）。\n"
            ),
        },
        expected_rc=0,
    )
    check(
        "unrelated arrow later in line does not exempt drift",
        {
            **_truth_files(),
            "GLOSSARY.md": "交易库 schema v4；库不可用 → 200 降级。\n",
        },
        expected_rc=1,
        expect_contains=["GLOSSARY.md:1: version doc=4 actual=5"],
    )

    # ⑦ 真相源变更自动跟随：夹具升到 v6/七表后旧 v5/六表红、新 v6/七表绿。
    check(
        "truth source follows version/table change (old red)",
        {
            **_truth_files(
                version=6,
                tables=(
                    "orders",
                    "trades",
                    "positions",
                    "trading_accounts",
                    "settlement_statements",
                    "transfer_serials",
                    "audit_log",
                ),
            ),
            "GLOSSARY.md": "交易库（schema v5，六张表）。\n",
        },
        expected_rc=1,
        expect_contains=[
            "GLOSSARY.md:1: version doc=5 actual=6",
            "GLOSSARY.md:1: table-count doc=6 actual=7",
        ],
    )
    check(
        "truth source follows version/table change (new green)",
        {
            **_truth_files(
                version=6,
                tables=(
                    "orders",
                    "trades",
                    "positions",
                    "trading_accounts",
                    "settlement_statements",
                    "transfer_serials",
                    "audit_log",
                ),
            ),
            "GLOSSARY.md": "交易库（schema v6，七张表）。\n",
        },
        expected_rc=0,
        expect_contains=["OK: 1 current-state doc file(s) scanned, 0 td schema drift hits"],
    )

    # ⑧ 排除目录（specs/plans/superpowers）忽略。
    check(
        "frozen archive directories ignored",
        {
            **_truth_files(),
            "docs/specs/old.md": "交易库 schema v4，五张表。\n",
            "docs/plans/old.md": "交易库 v4（五张表）。\n",
            "docs/superpowers/old.md": "交易库 = 4，4 张交易表。\n",
        },
        expected_rc=0,
    )

    # ⑨ 行情库 schema v2 与交易数据页「五表」不误报（无交易库语境 / 无「张」字）。
    check(
        "market schema and UI five-table wording not flagged",
        {
            **_truth_files(),
            "GLOSSARY.md": "`market.db` schema v2（ADR 0073）。\n",
            "docs/frame_contracts/rest.md": (
                "交易库五表（`orders` / `trades` / `positions` / `trading_accounts` / "
                "`transfer_serials`）并集。\n"
            ),
            "docs/components/dzweb.md": (
                "五张表（委托 / 成交 / 持仓 / 资金 / 转账流水）全部接入同一入口。\n"
            ),
        },
        expected_rc=0,
    )

    # ⑩ stale allowlist：allowlist 条目在夹具里匹配不到行 → 报错（防死条目静默残留）。
    stale_files = {
        **_truth_files(),
        "GLOSSARY.md": "交易库 schema v5，六张表。\n",
    }
    case_count += 1
    with tempfile.TemporaryDirectory() as tmp:
        root = _init_repo(Path(tmp), stale_files)
        proc = subprocess.run(
            [
                sys.executable,
                str(Path(__file__).resolve()),
                "--root",
                str(root),
                "--no-default-allowlist",
                "--allowlist",
                "GLOSSARY.md|不存在的特征|测试 stale",
            ],
            capture_output=True,
            text=True,
        )
        if proc.returncode != 1 or "stale allowlist" not in proc.stdout.lower():
            failures.append(
                f"case {case_count} (stale allowlist reported): expected rc=1 with stale "
                f"message; got rc={proc.returncode}, stdout={proc.stdout.strip()!r}, "
                f"stderr={proc.stderr.strip()!r}"
            )

    if failures:
        for failure in failures:
            print(f"selftest FAIL: {failure}")
        return 1
    print(
        f"selftest OK: {case_count} cases (current v5/six green / old v4/five red with "
        "file:line+doc vs actual / ADR ignored / allowlist ignored / historical context "
        "ignored / transition arrow ignored / unrelated arrow still red / truth-source "
        "follows change both ways / archives ignored / market schema + UI five-table "
        "wording clean / stale allowlist reported)"
    )
    return 0


def _parse_allowlist_arg(value: str) -> tuple[str, str, str]:
    parts = value.split("|", 2)
    if len(parts) != 3:
        raise ValueError("expected 'path|needle|reason'")
    return parts[0], parts[1], parts[2]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=DEFAULT_ROOT,
                        help="仓库根目录（默认：脚本所在仓库）")
    parser.add_argument("--selftest", action="store_true",
                        help="检查器自测（临时夹具，不碰工作区）")
    parser.add_argument("--allowlist", action="append", default=[],
                        metavar="PATH|NEEDLE|REASON",
                        help="追加 allowlist 条目（可重复；供夹具/手工红绿用）")
    parser.add_argument("--no-default-allowlist", action="store_true",
                        help="不加载内置 ALLOWLIST（selftest 隔离用）")
    args = parser.parse_args(argv)

    if args.selftest:
        return selftest()

    root = args.root.resolve()
    if not root.is_dir():
        print(f"error: root is not a directory: {root}", file=sys.stderr)
        return 2

    allowlist: tuple[tuple[str, str, str], ...] = () if args.no_default_allowlist else ALLOWLIST
    try:
        allowlist = allowlist + tuple(_parse_allowlist_arg(v) for v in args.allowlist)
    except ValueError as exc:
        print(f"error: invalid --allowlist: {exc}", file=sys.stderr)
        return 2

    try:
        hits, scanned, stale = scan(root, allowlist)
    except (OSError, subprocess.CalledProcessError, ValueError) as exc:
        print(f"error: check failed under {root}: {exc}", file=sys.stderr)
        return 2

    for hit in hits:
        print(hit.render())
    for entry in stale:
        print(f"{entry} (stale allowlist: remove or update)")
    if hits or stale:
        return 1
    print(f"OK: {scanned} current-state doc file(s) scanned, 0 td schema drift hits")
    return 0


if __name__ == "__main__":
    sys.exit(main())
