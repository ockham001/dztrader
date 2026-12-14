#!/usr/bin/env python3
"""test_export_product_id_oracle.py — oracle fixture 导出脚本回归（#815）

守什么：fixture 是 `instruments.product_id` 原生值的**机械导出**，CI 没有开发库，只能靠
它当回归 oracle（契约：重建值必须与库内原生值零不匹配，见
docs/frame_contracts/instrument.md §5.2）。所以导出环节必须自证四件事：

1. **不丢行**：`source_rows` 与数据行数一致，行按 `instrument_id` 升序、无重复；
2. **不错列**：8 行元数据键齐全、列头固定、`class_counts` 与实际数据一致，
   `option_type` NULL→空串、`call` / `put` 原样，值不做任何改写；
3. **可复现**：同一命令跑两次输出字节相同（同库 + 同 `--date`）；库不存在 / 表不存在 /
   字段含 CSV 分隔符时非零退出，且不留下半截文件；
4. **可复核**：`--check` 能机械回答「入库 fixture 是否仍是当前库的忠实快照」——一致退 0，
   库改行 / 删行 / 加行退 1 并打印差异定位，fixture 或库缺失退 2，且 `--check` 不写文件。

用例全部在 `tempfile.TemporaryDirectory()` 的小 sqlite 库里构造，经真实 subprocess 跑
`scripts/export_product_id_oracle.py`——不依赖开发库、不依赖 cwd、不写死 `/tmp`，
Linux / Windows 都能跑。

跑法：
    python3 -m unittest discover -s scripts/tests -k export_product_id_oracle
    python3 scripts/tests/test_export_product_id_oracle.py -v
"""

from __future__ import annotations

import csv
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "export_product_id_oracle.py"

BANNER = "# instruments product_id oracle fixture (#815 / #812)"
EXPORT_COMMAND = "python3 scripts/export_product_id_oracle.py"
EXPORT_DATE = "2026-01-02"
COLUMNS = ("instrument_id", "exchange_id", "product_class", "product_id", "option_type")
HEADER = ",".join(COLUMNS)
METADATA_KEYS = (
    "exported_at",
    "source_db",
    "export_command",
    "source_rows",
    "class_counts",
    "excluded_product_classes",
    "columns",
)

# 覆盖：期货 / 期权 call / 期权 put / option_type NULL（NULL→空串）/ spread / unknown /
# tas，以及含空格、`&`、`-`、`_` 的普通字符值——这些在无引号 CSV 里合法，必须原样保留。
SOURCE_ROWS = (
    ("AP612", "CZCE", "futures", "AP", None),
    ("CF703MSP14600", "CZCE", "option", "CFP", "put"),
    ("IPS CF701&CY701", "CZCE", "spread", "IPS CF&CY", None),
    ("ZZ999", "DCE", "unknown", "ZZ", None),
    ("c2703-MS-C-2080", "DCE", "option", "c_o", "call"),
    ("sc2701TAS", "INE", "tas", "sc_tas", None),
    ("v2702F", "DCE", "futures", "v_f", None),
)


def create_source_db(path: Path, rows=SOURCE_ROWS) -> None:
    """建一个与 market.db 同列形状的最小 instruments 表并插入样本行。"""
    path.parent.mkdir(parents=True, exist_ok=True)
    connection = sqlite3.connect(str(path))
    try:
        connection.execute(
            "CREATE TABLE instruments ("
            "instrument_id TEXT PRIMARY KEY NOT NULL, "
            "exchange_id TEXT NOT NULL, "
            "product_class TEXT NOT NULL, "
            "product_id TEXT, "
            "option_type TEXT)"
        )
        connection.executemany(
            "INSERT INTO instruments "
            "(instrument_id, exchange_id, product_class, product_id, option_type) "
            "VALUES (?, ?, ?, ?, ?)",
            rows,
        )
        connection.commit()
    finally:
        connection.close()


def run_export(
    db: Path,
    out: Path,
    *,
    date: str = EXPORT_DATE,
    cwd: Path | None = None,
    check: bool = False,
) -> subprocess.CompletedProcess[str]:
    command = [sys.executable, str(SCRIPT), "--db", str(db), "--out", str(out), "--date", date]
    if check:
        command.append("--check")
    return subprocess.run(
        command,
        capture_output=True,
        text=True,
        cwd=str(cwd) if cwd is not None else None,
    )


def parse_fixture(path: Path) -> tuple[bytes, list[str], dict[str, str], str, list[list[str]]]:
    """解析 fixture：返回 (原始字节, 8 行注释, 元数据, 列头, 数据行)。"""
    raw = path.read_bytes()
    lines = raw.decode("utf-8").split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    if len(lines) < 9:
        raise AssertionError(f"fixture is too short: {len(lines)} line(s)")
    comments = lines[:8]
    header = lines[8]
    metadata: dict[str, str] = {}
    for line in comments[1:]:
        if not line.startswith("# ") or "=" not in line:
            raise AssertionError(f"malformed metadata line: {line!r}")
        key, _, value = line[2:].partition("=")
        metadata[key] = value
    rows = list(csv.reader(lines[9:]))
    return raw, comments, metadata, header, rows


def expected_data_rows() -> list[list[str]]:
    """按导出口径（instrument_id 升序、NULL→空串）给出期望的数据行。"""
    return [[i, e, c, p or "", o or ""] for i, e, c, p, o in sorted(SOURCE_ROWS)]


class ExportProductIdOracleTest(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="dz_product_id_oracle_test_")
        self.addCleanup(temporary.cleanup)
        self.tmp = Path(temporary.name)
        self.db = self.tmp / "oracle_source.db"
        create_source_db(self.db, SOURCE_ROWS)
        # 嵌套一层输出目录：导出脚本必须先建父目录。
        self.out = self.tmp / "out" / "oracle.csv"

    def export(
        self,
        *,
        db: Path | None = None,
        out: Path | None = None,
        date: str = EXPORT_DATE,
    ) -> subprocess.CompletedProcess[str]:
        # cwd 依赖是 #815 明确排除的回归面：一律在临时目录里跑（脚本自己按 __file__ 找仓库）。
        return run_export(self.db if db is None else db,
                          self.out if out is None else out,
                          date=date, cwd=self.tmp)

    def check(
        self,
        *,
        db: Path | None = None,
        out: Path | None = None,
        date: str = EXPORT_DATE,
    ) -> subprocess.CompletedProcess[str]:
        """--check 只比对不写文件；与 export 用同一组临时路径。"""
        return run_export(self.db if db is None else db,
                          self.out if out is None else out,
                          date=date, cwd=self.tmp, check=True)

    def mutate_db(self, statement: str, parameters: tuple[object, ...] = ()) -> None:
        connection = sqlite3.connect(str(self.db))
        try:
            connection.execute(statement, parameters)
            connection.commit()
        finally:
            connection.close()

    def assert_no_partial_output(self) -> None:
        self.assertFalse(self.out.exists(), "fixture must not be written on failure")
        leftovers = [path.name for path in self.tmp.glob(".*.tmp")]
        self.assertEqual(leftovers, [], f"temporary files left behind: {leftovers}")

    def test_metadata_is_complete(self) -> None:
        result = self.export()
        self.assertEqual(result.returncode, 0, result.stderr)

        _, comments, metadata, header, rows = parse_fixture(self.out)
        self.assertEqual(len(comments), 8)
        self.assertEqual(comments[0], BANNER)
        self.assertEqual(list(metadata), list(METADATA_KEYS), "metadata key order is the format")
        self.assertEqual(metadata["exported_at"], EXPORT_DATE)
        self.assertEqual(metadata["export_command"], EXPORT_COMMAND)
        self.assertEqual(metadata["excluded_product_classes"], "spread,unknown")
        self.assertEqual(metadata["columns"], HEADER)
        self.assertEqual(header, HEADER)
        self.assertTrue(
            metadata["source_db"].endswith("oracle_source.db"),
            f"unexpected source_db: {metadata['source_db']!r}",
        )
        self.assertEqual(metadata["source_rows"], str(len(rows)))
        self.assertEqual(len(rows), len(SOURCE_ROWS))

        counts: dict[str, int] = {}
        for _, _, product_class, _, _ in SOURCE_ROWS:
            counts[product_class] = counts.get(product_class, 0) + 1
        expected_counts = ",".join(f"{name}:{count}" for name, count in sorted(counts.items()))
        self.assertEqual(metadata["class_counts"], expected_counts)
        self.assertEqual(metadata["class_counts"], "futures:2,option:2,spread:1,tas:1,unknown:1")

        # stdout 摘要要能核对导出内容（父会话据此填 issue 的「库行数 / 日期」）。
        self.assertIn(f"rows={len(SOURCE_ROWS)}", result.stdout)
        self.assertIn(f"class_counts={expected_counts}", result.stdout)

    def test_rows_are_sorted_and_values_preserved(self) -> None:
        result = self.export()
        self.assertEqual(result.returncode, 0, result.stderr)

        _, _, _, header, rows = parse_fixture(self.out)
        self.assertEqual(header, HEADER)
        self.assertTrue(all(len(row) == 5 for row in rows), f"not 5 columns: {rows}")
        ids = [row[0] for row in rows]
        self.assertEqual(ids, sorted(ids), "rows must be ordered by instrument_id")
        self.assertEqual(len(set(ids)), len(ids), "instrument_id duplicated")
        self.assertEqual(rows, expected_data_rows(), "values must be exported verbatim")

        by_id = {row[0]: row for row in rows}
        self.assertEqual(by_id["AP612"][4], "", "NULL option_type must become empty string")
        self.assertEqual(by_id["ZZ999"][4], "")
        self.assertEqual(by_id["c2703-MS-C-2080"][4], "call")
        self.assertEqual(by_id["CF703MSP14600"][4], "put")
        self.assertEqual(by_id["sc2701TAS"][3], "sc_tas")
        self.assertEqual(by_id["CF703MSP14600"][3], "CFP")

    def test_output_is_utf8_lf_without_quotes(self) -> None:
        result = self.export()
        self.assertEqual(result.returncode, 0, result.stderr)

        raw = self.out.read_bytes()
        self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), "fixture must not start with a BOM")
        self.assertNotIn(b"\r", raw, "fixture must use LF newlines on every platform")
        self.assertTrue(raw.endswith(b"\n"), "fixture must end with a newline")
        self.assertNotIn(b'"', raw, "unquoted CSV: no field may need quoting")

    def test_export_is_byte_identical_across_runs(self) -> None:
        first = self.export(out=self.tmp / "first.csv")
        second = self.export(out=self.tmp / "second.csv")
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(second.returncode, 0, second.stderr)

        first_bytes = (self.tmp / "first.csv").read_bytes()
        second_bytes = (self.tmp / "second.csv").read_bytes()
        self.assertEqual(first_bytes, second_bytes, "same db + same --date must be reproducible")
        self.assertEqual([path.name for path in self.tmp.glob(".*.tmp")], [])

    def test_missing_database_fails_without_output(self) -> None:
        result = self.export(db=self.tmp / "missing.db")
        self.assertEqual(result.returncode, 2)
        self.assertIn("database not found", result.stderr)
        self.assert_no_partial_output()

    def test_missing_instruments_table_fails_without_output(self) -> None:
        empty_db = self.tmp / "no_instruments.db"
        connection = sqlite3.connect(str(empty_db))
        try:
            connection.execute("CREATE TABLE unrelated (value TEXT)")
            connection.commit()
        finally:
            connection.close()

        result = self.export(db=empty_db)
        self.assertEqual(result.returncode, 2)
        self.assertIn("query failed", result.stderr)
        self.assert_no_partial_output()

    def test_comma_or_newline_in_value_refuses_to_write_bad_csv(self) -> None:
        for name, bad_value in (("comma", "X,1"), ("newline", "X\n1")):
            with self.subTest(field="product_id", value=name):
                db = self.tmp / f"bad_{name}.db"
                out = self.tmp / f"bad_{name}.csv"
                create_source_db(db, [("bad2701", "DCE", "futures", bad_value, None)])

                result = self.export(db=db, out=out)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("comma or newline", result.stderr)
                self.assertFalse(out.exists(), "must not write a malformed fixture")

    def test_security_rows_without_ctp_native_values_are_not_exported(self) -> None:
        # 契约 §5.2：证券六类没有 CTP 原生值（正常排除、不重建）。开发库经第三方导入写入
        # 证券行后重新导出时若把它们带进 fixture，零不匹配回归会把「没有 oracle 的行」误判
        # 成重建失败——导出侧必须过滤，且 `--check` 与导出口径一致。
        securities = [
            ("600000.SSE", "SSE", "equity", None, None),
            ("204001.SSE", "SSE", "repo", None, None),
        ]
        with_securities = self.tmp / "with_securities.db"
        create_source_db(with_securities, [*SOURCE_ROWS, *securities])

        result = self.export(db=with_securities)
        self.assertEqual(result.returncode, 0, result.stderr)
        _, _, metadata, _, rows = parse_fixture(self.out)
        exported_ids = [row[0] for row in rows]
        self.assertNotIn("600000.SSE", exported_ids)
        self.assertNotIn("204001.SSE", exported_ids)
        self.assertEqual(len(rows), len(SOURCE_ROWS))
        self.assertEqual(metadata["source_rows"], str(len(SOURCE_ROWS)))
        self.assertNotIn("equity", metadata["class_counts"])
        self.assertNotIn("repo", metadata["class_counts"])
        # 过滤是导出与复核的同一口径：同一库上 `--check` 仍判一致。
        self.assertEqual(self.check(db=with_securities).returncode, 0)

        # 库里只剩证券行时导出空数据表也不是错误（source_rows=0）。
        only_securities = self.tmp / "only_securities.db"
        create_source_db(only_securities, securities)
        only_securities_out = self.tmp / "only_securities.csv"
        result = self.export(db=only_securities, out=only_securities_out)
        self.assertEqual(result.returncode, 0, result.stderr)
        _, _, empty_metadata, header, empty_rows = parse_fixture(only_securities_out)
        self.assertEqual(header, HEADER)
        self.assertEqual(empty_rows, [])
        self.assertEqual(empty_metadata["source_rows"], "0")
        self.assertEqual(empty_metadata["class_counts"], "")

    def test_check_accepts_consistent_fixture(self) -> None:
        exported = self.export()
        self.assertEqual(exported.returncode, 0, exported.stderr)
        fixture_bytes = self.out.read_bytes()

        # 元数据里的 exported_at 不参与比较：换个 --date 复核仍应一致。
        result = self.check(date="2026-12-12")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("check ok", result.stdout)
        self.assertEqual(self.out.read_bytes(), fixture_bytes, "--check must not rewrite the fixture")

    def test_check_detects_db_row_changes(self) -> None:
        self.assertEqual(self.export().returncode, 0)
        fixture_bytes = self.out.read_bytes()

        # 改一行 product_id：按 instrument_id 定位字段差异。
        self.mutate_db("UPDATE instruments SET product_id = 'v_x' WHERE instrument_id = 'v2702F'")
        changed = self.check()
        self.assertEqual(changed.returncode, 1, changed.stdout)
        self.assertIn("v2702F", changed.stdout)
        self.assertIn("differs", changed.stdout)

        # 删一行：fixture 有、库没有。
        self.mutate_db("DELETE FROM instruments WHERE instrument_id = 'AP612'")
        deleted = self.check()
        self.assertEqual(deleted.returncode, 1, deleted.stdout)
        self.assertIn("AP612", deleted.stdout)
        self.assertIn("fixture-only", deleted.stdout)

        # 加一行：库有、fixture 没有。
        self.mutate_db(
            "INSERT INTO instruments "
            "(instrument_id, exchange_id, product_class, product_id, option_type) "
            "VALUES ('zz2701', 'DCE', 'futures', 'zz', NULL)"
        )
        added = self.check()
        self.assertEqual(added.returncode, 1, added.stdout)
        self.assertIn("zz2701", added.stdout)
        self.assertIn("db-only", added.stdout)
        self.assertEqual(self.out.read_bytes(), fixture_bytes, "--check must never write the fixture")

    def test_check_missing_fixture_or_database_exits_2_without_writing(self) -> None:
        # fixture 不存在：退 2，且不创建目录 / 文件。
        missing_fixture = self.tmp / "absent" / "oracle.csv"
        result = self.check(out=missing_fixture)
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("fixture not found", result.stderr)
        self.assertFalse(missing_fixture.exists())
        self.assertFalse(missing_fixture.parent.exists(), "--check must not create directories")

        # 库不存在：退 2，现有 fixture 保持原样。
        self.assertEqual(self.export().returncode, 0)
        fixture_bytes = self.out.read_bytes()
        result = self.check(db=self.tmp / "missing.db")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("database not found", result.stderr)
        self.assertEqual(self.out.read_bytes(), fixture_bytes)


if __name__ == "__main__":
    unittest.main()
