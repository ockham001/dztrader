#!/usr/bin/env python3
"""export_product_id_oracle.py — `instruments.product_id` 原生值 oracle 的机械导出（#815）

## 用途

issue #815 要求以真实开发库 `.dztrader_dev/db/market.db` 里 CTP 柜台原生的
`instruments.product_id` 为 oracle，对第三方导入路径的 `product_id` 重建规则做参数化
回归（判据：重建值必须与库内原生值**零不匹配**，见 docs/frame_contracts/instrument.md
§5.2）。本脚本是**该 oracle 的唯一导出入口**：只读打开库、按 `instrument_id` 全量导出
五列，并附上导出日期 / 行数 / 品类分布元数据。fixture 入库后不要手写或局部修补。

## 为什么入库

CI 没有开发库（`.dztrader_dev/` 被 gitignore），oracle 必须机械导出成入库 fixture：
`libs/marketstore/tests/data/instruments_product_id_oracle.csv`。所有值都来自真实库；
审计时用同一份库 + 同一 `--date` 即可复现逐字节相同的文件。库行数 / 品类分布写进
元数据，库变化时 fixture 的 diff 会直接显示出来。

## 用法

    python3 scripts/export_product_id_oracle.py                  # 默认库 → 默认 fixture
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
（契约 §5.2：提供商不提供套利 / 组合）；fixture 本身仍导出全部行，不丢数据。

## 只读保证

始终用 `file:<abs>?mode=ro` URI 打开（WAL 库 busy 时短暂重试），脚本绝不写库。

## 退出码

- 0：导出成功（stdout 打印行数、class_counts、db / out 路径）
- 1：库里的字段含 CSV 非法字符（逗号 / 换行），拒绝产出坏 CSV
- 2：环境或输入错误（库不存在、表 / 列缺失、查询失败、写文件失败）
"""

from __future__ import annotations

import argparse
import os
import sqlite3
import sys
import tempfile
import time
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
COLUMNS = ("instrument_id", "exchange_id", "product_class", "product_id", "option_type")
NULLABLE_AS_EMPTY = ("product_id", "option_type")
SELECT_SQL = (
    "SELECT instrument_id, exchange_id, product_class, product_id, option_type "
    "FROM instruments ORDER BY instrument_id"
)

CONNECT_TIMEOUT_SECONDS = 5.0
BUSY_RETRIES = 5
BUSY_RETRY_DELAY_SECONDS = 0.2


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
    """只读抓取 oracle 行；WAL 库 busy / locked 时短暂重试，其它 sqlite 错误直接上抛。"""
    uri = _readonly_uri(db_path)
    connection: sqlite3.Connection | None = None
    for attempt in range(1, BUSY_RETRIES + 1):
        try:
            connection = sqlite3.connect(uri, uri=True, timeout=CONNECT_TIMEOUT_SECONDS)
            connection.row_factory = sqlite3.Row
            return connection.execute(SELECT_SQL).fetchall()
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
