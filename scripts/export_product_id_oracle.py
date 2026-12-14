#!/usr/bin/env python3
"""export_product_id_oracle.py — `instruments.product_id` 原生值 oracle 的机械导出（#815）

## 用途

issue #815 要求以真实开发库 `.dztrader_dev/db/market.db` 里 CTP 柜台原生的
`instruments.product_id` 为 oracle，对第三方导入路径的 `product_id` 重建规则做参数化
回归（判据：重建值必须与库内原生值**零不匹配**，见 docs/frame_contracts/instrument.md
§5.2）。本脚本是**该 oracle 的唯一导出入口**：只读打开库、按 `instrument_id` 导出五列
（排除无 CTP 原生值的证券六类），并附上导出日期 / 行数 / 品类分布元数据。fixture 入库后
不要手写或局部修补。

## 为什么入库

CI 没有开发库（`.dztrader_dev/` 被 gitignore），oracle 必须机械导出成入库 fixture：
`libs/marketstore/tests/data/instruments_product_id_oracle.csv`。所有值都来自真实库；
审计时用同一份库 + 同一 `--date` 即可复现逐字节相同的文件。库行数 / 品类分布写进
元数据，库变化时 fixture 的 diff 会直接显示出来。

## 为什么需要 --check

fixture 是回归的 oracle，所以必须能机械回答一个问题：**入库的这份 fixture 是否仍是
当前开发库的忠实快照？** 只靠「导出器自身可复现」不够——库变了而 fixture 没重导出时，
回归测试会拿过期的 oracle 判绿。`--check` 就是这条复核命令：重新查询 `--db`、重新渲染
表头 + 数据行，与 `--out`（默认即入库 fixture）逐行比对，**不写任何文件**。将来交易所
改编码格式 / 产品代码规则时，一条命令即可判断当前 fixture 是否仍与原生数据一致。

## 用法

    python3 scripts/export_product_id_oracle.py                  # 默认库 → 默认 fixture
    python3 scripts/export_product_id_oracle.py --check          # 只比对，不写文件（0=一致）
    python3 scripts/export_product_id_oracle.py --db <db> --date 2026-01-02 --out <csv>
    python3 scripts/export_product_id_oracle.py --help

`--out` 的父目录不存在时自动创建；写入是原子的（同目录临时文件 + os.replace），
失败不会留下半截文件。输出确定性地为 UTF-8 无 BOM、`\\n` 换行：同库 + 同 `--date`
的两次导出字节完全相同。

## 输出格式

前 8 行是 `# key=value` 元数据（banner / exported_at / source_db / export_command /
source_rows / class_counts / excluded_product_classes / columns），第 9 行是列头
`instrument_id,exchange_id,product_class,product_id,option_type`，之后每个 instrument
一行、5 列、无引号、逗号分隔。`option_type` 保留数据库原值（`call` / `put`），NULL 写
空串。行按 `instrument_id` 升序；字段里一旦出现逗号或换行就拒绝写文件（退出码 1）。

`excluded_product_classes=spread,unknown` 记录的是**回归测试**不参与比较的两类
（契约 §5.2：提供商不提供套利 / 组合）；fixture 本身仍导出它们，不丢数据。
证券六类（`equity` / `etf` / `fund` / `bond` / `cb` / `repo`）**不进 fixture**：它们没有
CTP 原生值、走正常排除（契约 §5.2），导出时过滤掉——否则开发库经第三方导入写入证券行后
重新导出，零不匹配回归会把「没有 oracle 的行」误判成重建失败。

## `--check` 模式（比较口径）

- 用 `--db`（默认同现状）重新查询并渲染，与 `--out` 指向的**现有 fixture** 比较
  「表头 + 数据行」；
- 文件开头连续的 `# ` 行整体忽略（banner / exported_at / source_db / 行数统计都会随导出
  时刻变化，不属于 oracle 内容）；
- 从第一条非注释行（表头）起逐行比较：行序、字段值、行数都参与；fixture 不是合法 UTF-8
  或数据行不是 5 列时同样判不一致；
- 不一致时打印前 10 条差异（`fixture-only` / `db-only` / 字段差异 / 行序），退出码 1；
- `--check` 只读：绝不写 fixture，也不创建目录（fixture 或库不存在 = 退出码 2）。

## 只读保证

始终用 `file:<abs>?mode=ro` URI 打开（WAL 库 busy 时短暂重试），脚本绝不写库。

## 退出码

- 0：导出成功（stdout 打印行数、class_counts、db / out 路径）；或 `--check` 比对一致
- 1：库字段含 CSV 非法字符（逗号 / 换行）拒绝产出坏 CSV；或 `--check` 发现不一致
  （含 fixture 不是本脚本产出的格式）
- 2：环境或输入错误（库不存在、表 / 列缺失、查询失败、写文件失败；`--check` 时
  fixture 不存在 / 不可读）
"""

from __future__ import annotations

import argparse
import os
import sqlite3
import sys
import tempfile
import time
from collections import Counter
from collections.abc import Callable
from datetime import date
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_DB = REPO_ROOT / ".dztrader_dev" / "db" / "market.db"
DEFAULT_OUT = (
    REPO_ROOT / "libs" / "marketstore" / "tests" / "data" / "instruments_product_id_oracle.csv"
)

FIXTURE_BANNER = "# instruments product_id oracle fixture (#815 / #812)"
EXPORT_COMMAND = "python3 scripts/export_product_id_oracle.py"
EXCLUDED_PRODUCT_CLASSES = ("spread", "unknown")
# 无 CTP 原生值的证券品类（契约 instrument §5.2）：不参与重建、没有可比的柜台值，因此不进
# oracle fixture。这条过滤必须与 `derive_product_id` 的正常排除分支保持一致——开发库经第三
# 方导入（#856）写入证券行后重新导出时，别把「无 oracle 的行」带进零不匹配回归。
NO_CTP_NATIVE_PRODUCT_CLASSES = ("equity", "etf", "fund", "bond", "cb", "repo")
COLUMNS = ("instrument_id", "exchange_id", "product_class", "product_id", "option_type")
NULLABLE_AS_EMPTY = ("product_id", "option_type")
SELECT_SQL = (
    "SELECT instrument_id, exchange_id, product_class, product_id, option_type "
    "FROM instruments ORDER BY instrument_id"
)

CONNECT_TIMEOUT_SECONDS = 5.0
BUSY_RETRIES = 5
BUSY_RETRY_DELAY_SECONDS = 0.2
CHECK_DIFF_LIMIT = 10


class OracleExportError(Exception):
    """库内容无法忠实写成 CSV（字段含逗号 / 换行、NOT NULL 列意外为 NULL）。"""


def _readonly_uri(db_path: Path) -> str:
    """构造 SQLite 只读 URI；`?` / `#` 会被 URI 解析器吃掉，这里转义掉。"""
    path = db_path.resolve().as_posix()
    for char, escape in (("%", "%25"), ("?", "%3f"), ("#", "%23")):
        path = path.replace(char, escape)
    return f"file:{path}?mode=ro"


def _is_busy_error(exc: sqlite3.Error) -> bool:
    message = str(exc).lower()
    return "locked" in message or "busy" in message


def fetch_rows(db_path: Path) -> list[sqlite3.Row]:
    """只读抓取 oracle 行（过滤无 CTP 原生值的证券六类）；busy / locked 时短暂重试。"""
    uri = _readonly_uri(db_path)
    connection: sqlite3.Connection | None = None
    for attempt in range(1, BUSY_RETRIES + 1):
        try:
            connection = sqlite3.connect(uri, uri=True, timeout=CONNECT_TIMEOUT_SECONDS)
            connection.row_factory = sqlite3.Row
            rows = connection.execute(SELECT_SQL).fetchall()
            return [
                row for row in rows if row["product_class"] not in NO_CTP_NATIVE_PRODUCT_CLASSES
            ]
        except sqlite3.Error as exc:
            if connection is not None:
                connection.close()
                connection = None
            if not _is_busy_error(exc) or attempt == BUSY_RETRIES:
                raise
            time.sleep(BUSY_RETRY_DELAY_SECONDS * attempt)
        finally:
            if connection is not None:
                connection.close()
    raise AssertionError("busy retry loop exhausted without result")  # pragma: no cover


def display_source_db(db_path: Path) -> str:
    """元数据里的 `source_db`：仓库内用相对仓库根的 POSIX 路径，仓库外用真实绝对路径。"""
    resolved = db_path.resolve()
    try:
        return resolved.relative_to(REPO_ROOT).as_posix()
    except ValueError:
        return str(resolved)


def _csv_field(column: str, value: object) -> str:
    """把一个列值渲染成无引号 CSV 字段；非法内容抛 OracleExportError，不写坏文件。"""
    if value is None:
        if column in NULLABLE_AS_EMPTY:
            return ""
        raise OracleExportError(f"instruments.{column} is null but csv column needs a value")
    text = value if isinstance(value, str) else str(value)
    if any(char in text for char in ",\r\n"):
        raise OracleExportError(f"instruments.{column} value contains comma or newline: {text!r}")
    return text


def render_fixture(
    rows: list[sqlite3.Row], *, exported_at: str, source_db: str
) -> tuple[str, dict[str, int]]:
    """把行渲染成完整 fixture 文本（8 行元数据 + 列头 + 数据行），并返回品类计数。"""
    data_lines: list[str] = []
    class_counts: dict[str, int] = {}
    for row in rows:
        fields = [_csv_field(column, row[column]) for column in COLUMNS]
        class_counts[fields[2]] = class_counts.get(fields[2], 0) + 1
        data_lines.append(",".join(fields))
    counts_text = ",".join(f"{name}:{count}" for name, count in sorted(class_counts.items()))
    lines = [
        FIXTURE_BANNER,
        f"# exported_at={exported_at}",
        f"# source_db={source_db}",
        f"# export_command={EXPORT_COMMAND}",
        f"# source_rows={len(rows)}",
        f"# class_counts={counts_text}",
        f"# excluded_product_classes={','.join(EXCLUDED_PRODUCT_CLASSES)}",
        f"# columns={','.join(COLUMNS)}",
        ",".join(COLUMNS),
        *data_lines,
    ]
    return "\n".join(lines) + "\n", class_counts


# ---------------------------------------------------------------------------
# --check：复核入库 fixture 是否仍是当前库的忠实快照
# ---------------------------------------------------------------------------


def split_fixture_section(text: str) -> tuple[list[str], list[str]]:
    """把 fixture 拆成 (开头连续 `# ` 元数据行, 表头+数据行)；元数据不参与 --check。"""
    lines = text.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    index = 0
    while index < len(lines) and lines[index].startswith("# "):
        index += 1
    return lines[:index], lines[index:]


def _parse_fixture_data(
    lines: list[str], label: str, note: Callable[[str], None]
) -> list[list[str]]:
    """按无引号 CSV 解析 fixture 数据行；列数不对只记差异、不中断后续定位。"""
    rows: list[list[str]] = []
    expected = len(COLUMNS)
    for position, line in enumerate(lines, start=1):
        fields = line.split(",")
        if len(fields) != expected:
            note(f"{label} data line {position} has {len(fields)} field(s), expected {expected}")
            continue
        rows.append(fields)
    return rows


def diff_fixture(
    existing_text: str, fresh_text: str, *, limit: int = CHECK_DIFF_LIMIT
) -> tuple[int, list[str]]:
    """比较「表头 + 数据行」，返回 (差异总数, 前 limit 条描述)；0 条 = 一致。

    口径：开头连续的 `# ` 行整体忽略；从第一条非注释行起逐行比较，行序、字段值、行数
    都参与；fixture 结构不合法（非 UTF-8 由调用方判、列数不对、id 重复）也算差异。
    """
    _, existing_lines = split_fixture_section(existing_text)
    _, fresh_lines = split_fixture_section(fresh_text)
    if existing_lines == fresh_lines:
        return 0, []

    total = 0
    shown: list[str] = []

    def note(message: str) -> None:
        nonlocal total
        total += 1
        if len(shown) < limit:
            shown.append(message)

    if not existing_lines:
        note("fixture has no header/data section (empty or metadata-only file)")
        return total, shown

    if existing_lines[0] != fresh_lines[0]:
        note(f"header differs: fixture={existing_lines[0]!r} expected={fresh_lines[0]!r}")

    fixture_rows = _parse_fixture_data(existing_lines[1:], "fixture", note)
    db_rows = _parse_fixture_data(fresh_lines[1:], "db", note)

    fixture_ids = [row[0] for row in fixture_rows]
    db_ids = [row[0] for row in db_rows]
    for label, ids in (("fixture", fixture_ids), ("db", db_ids)):
        duplicates = [iid for iid, count in Counter(ids).items() if count > 1]
        if duplicates:
            note(f"{label} has duplicate instrument_id: {', '.join(duplicates[:5])}")

    fixture_by_id = {row[0]: row for row in fixture_rows}
    db_by_id = {row[0]: row for row in db_rows}
    for row in fixture_rows:
        other = db_by_id.get(row[0])
        if other is None:
            note(f"fixture-only instrument_id {row[0]!r}")
        elif row != other:
            note(f"instrument_id {row[0]!r} differs: fixture={row} db={other}")
    for row in db_rows:
        if row[0] not in fixture_by_id:
            note(f"db-only instrument_id {row[0]!r}")

    if fixture_ids != db_ids:
        # 行集合与字段都一致、只有顺序不同时也必须算差异（逐行比较的口径）。
        for position, (fixture_id, db_id) in enumerate(zip(fixture_ids, db_ids), start=1):
            if fixture_id != db_id:
                note(
                    f"row order differs at position {position}: "
                    f"fixture={fixture_id!r} db={db_id!r}"
                )
                break
        else:
            note(f"row count differs: fixture={len(fixture_ids)} db={len(db_ids)}")

    return total, shown


def check_fixture(
    rows: list[sqlite3.Row], *, out_path: Path, exported_at: str, source_db: str
) -> int:
    """--check 主流程：重新渲染并与现有 fixture 比对表头 + 数据行；只读，不写文件。"""
    if not out_path.is_file():
        print(f"product-id oracle: error: fixture not found | out={out_path}", file=sys.stderr)
        return 2
    try:
        existing_bytes = out_path.read_bytes()
    except OSError as exc:
        print(
            f'product-id oracle: error: fixture unreadable | out={out_path} error="{exc}"',
            file=sys.stderr,
        )
        return 2
    try:
        fresh_text, _ = render_fixture(rows, exported_at=exported_at, source_db=source_db)
    except OracleExportError as exc:
        print(f"product-id oracle: check failed | db value is not csv-representable: {exc}")
        return 1
    try:
        existing_text = existing_bytes.decode("utf-8")
    except UnicodeDecodeError as exc:
        print(
            f'product-id oracle: check failed | fixture is not utf-8 | out={out_path} error="{exc}"'
        )
        return 1

    total, differences = diff_fixture(existing_text, fresh_text)
    if total == 0:
        print(f"product-id oracle: check ok | fixture={out_path.resolve()} rows={len(rows)}")
        return 0
    print(
        f"product-id oracle: check failed | fixture={out_path.resolve()} "
        f"db={source_db} differences={total}"
    )
    for difference in differences:
        print(f"  - {difference}")
    if total > len(differences):
        print(f"  ... {total - len(differences)} more difference(s) not shown")
    print("product-id oracle: hint: re-export the fixture if the db is authoritative")
    return 1


def write_atomically(out_path: Path, text: str) -> None:
    """先写同目录临时文件再 os.replace；失败清理临时文件，绝不留下半截 fixture。"""
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(
        prefix=f".{out_path.name}.", suffix=".tmp", dir=out_path.parent
    )
    try:
        # newline="" 关闭平台换行翻译：Windows 上也是确定的 "\n"。
        with os.fdopen(fd, "w", encoding="utf-8", newline="") as handle:
            handle.write(text)
        os.replace(tmp_name, out_path)
    except BaseException:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def _iso_date(value: str) -> str:
    """--date 只接受 ISO 日期并规范成 YYYY-MM-DD（写进 exported_at 元数据）。"""
    try:
        return date.fromisoformat(value).isoformat()
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"invalid date (expected YYYY-MM-DD): {value}") from exc


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "export the in-db `instruments.product_id` native values as the #815 oracle fixture"
        )
    )
    parser.add_argument(
        "--db",
        default=str(DEFAULT_DB),
        metavar="PATH",
        help="path to market.db (default: <repo>/.dztrader_dev/db/market.db)",
    )
    parser.add_argument(
        "--out",
        default=str(DEFAULT_OUT),
        metavar="PATH",
        help=(
            "output csv path "
            "(default: <repo>/libs/marketstore/tests/data/instruments_product_id_oracle.csv)"
        ),
    )
    parser.add_argument(
        "--date",
        type=_iso_date,
        default=date.today().isoformat(),
        metavar="YYYY-MM-DD",
        help="export date recorded in metadata only (default: today; use a fixed date to reproduce)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help=(
            "compare the existing --out fixture's header+data rows against a fresh render of --db "
            "instead of writing anything (0=match, 1=mismatch, 2=input error)"
        ),
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    db_path = Path(args.db)
    out_path = Path(args.out)

    if not db_path.is_file():
        print(f"product-id oracle: error: database not found | db={db_path}", file=sys.stderr)
        return 2
    try:
        rows = fetch_rows(db_path)
    except sqlite3.Error as exc:
        print(
            f'product-id oracle: error: query failed | db={db_path} error="{exc}"',
            file=sys.stderr,
        )
        return 2

    source_db = display_source_db(db_path)
    if "\n" in source_db or "\r" in source_db:
        print(
            f"product-id oracle: error: source path contains newline | db={db_path}",
            file=sys.stderr,
        )
        return 2
    if args.check:
        return check_fixture(rows, out_path=out_path, exported_at=args.date, source_db=source_db)
    try:
        text, class_counts = render_fixture(rows, exported_at=args.date, source_db=source_db)
    except OracleExportError as exc:
        print(f"product-id oracle: error: {exc} | no output written", file=sys.stderr)
        return 1

    try:
        write_atomically(out_path, text)
    except OSError as exc:
        print(
            f'product-id oracle: error: write failed | out={out_path} error="{exc}"',
            file=sys.stderr,
        )
        return 2

    counts_text = ",".join(f"{name}:{count}" for name, count in sorted(class_counts.items()))
    print(f"product-id oracle: rows={len(rows)} class_counts={counts_text}")
    print(f"product-id oracle: db={db_path.resolve()}")
    print(f"product-id oracle: out={out_path.resolve()}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
