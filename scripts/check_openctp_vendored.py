#!/usr/bin/env python3
"""check_openctp_vendored.py — 校验 openctp TTS vendored 二进制与 VENDORED.md 记录一致（#764）

## 为什么需要

`third_party/openctp/tts/` 下的 11 个文件是**随部署物分发**的厂商二进制与头文件（ADR 0081），
它们唯一的机械记录是同目录的 `VENDORED.md`。没有校验器时，几种失真都不会被构建或运行时发现：

  - 文件被手改、记录没更新 → vendored 内容的来源不再可追溯（升级纪律：文件 + 记录同一次提交）；
  - 记录被改（为了让手改过的文件「通过」）→ 记录失去可信度，守卫必须证明「文件字节 = 记录」，
    而不是反过来；
  - 清单格式漂移（markers / 必需字段行 / 表格行格式）→ 机器读不到条目时会「无违例」放过一切，
    这是静默假绿，所以 R3 必须自己红；
  - 行情库误入库（`thostmduserapi_se*`）→ 只有交易侧要 vendor（ADR 0081 决策 6），必须给明示错误。
  - 头文件编码漂移（GB18030 / BOM / CRLF）→ Linux 全绿、Windows Release 的 `/utf-8 /W4 /WX`
    才报 MSVC C4828（#766 实测：发布包原始字节是 GB18030 + CRLF，入库须 UTF-8 + LF）。

## 规则

R1–R3 与 `VENDORED.md`「校验规则（R1–R3）」一一对应；R4 是本检查器新增的机械守卫，
依据是 `VENDORED.md` 的「编码事实（#766 收口）」与「已知偏离 1」（该文件的规则清单本票未改）。

  - **R1 集合一致**：目录下全部文件（递归，排除 `VENDORED.md` 本身）= 清单条目 = 固定 11 个文件。
    多一个少一个都红；出现行情库时消息追加 `(market-data library must not be vendored)`。
  - **R2 逐文件 SHA-256**：11 个文件的 sha256 与清单逐条比对（64 位小写 hex）。
  - **R3 记录格式**：清单 markers 存在且顺序正确；清单表格行格式合法、路径不重复；
    `版本` / `发布包文件` / `发布包 SHA-256` 三个字段行合法。`VENDORED.md` 缺失或非 UTF-8 也是 R3
    （记录违例，退出码 1，不是 2）。
  - **R4 文本编码**：`EXPECTED_FILES` 里的 8 个 `.h`（文本文件；3 个 `.so/.dll/.lib` 二进制豁免，
    `VENDORED.md` 自身由 R3 管）必须能按 UTF-8 解码、无 BOM、无 CR（LF 行尾）。三类违例各一条：
    非法 UTF-8 / UTF-8 BOM / CR。现实动因见上「为什么需要」最后一条（#766→MSVC C4828）。

违例按规则号排序输出（R1 在前，规则内按消息排序）。

**只读、纯标准库**：哈希只用 `hashlib.sha256` 读字节，不调用任何外部命令或子进程
（不拉起平台工具、不 shell out），因此 Windows 也能跑。

## 用法

  python3 scripts/check_openctp_vendored.py --check                     # 校验默认根
  python3 scripts/check_openctp_vendored.py --check --root <dir>        # 校验指定扫描根
  python3 scripts/check_openctp_vendored.py --selftest                  # 临时目录自测，不碰工作区

成功时 stdout 一行 `OK: 11 vendor files match <root>/VENDORED.md`；失败时每条违例一行到 stderr，
末行 `FAIL: N violation(s) in <root>`。`--selftest` 在 `tempfile.TemporaryDirectory()` 里合成 fixture
并注入各类违例（含 R4 编码：非法 UTF-8 / BOM / CRLF 三类 + 合法负例），不依赖真实仓库内容
（任意 cwd 都能跑）。

退出码: 0=通过（check 无违例 / selftest 全部检出）, 1=有违例 / selftest 有未检出或异常,
        2=参数或环境错误（如 root 不存在或不是目录）。
"""

from __future__ import annotations

import argparse
import hashlib
import re
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ROOT = REPO_ROOT / "third_party" / "openctp" / "tts"

DOC_NAME = "VENDORED.md"

# 固定期望文件集合（11 条，路径相对 root，posix 分隔符）。与 VENDORED.md「文件清单（11）」一致；
# 这里是「多一个少一个都红」的唯一期望侧真相。
EXPECTED_FILES: tuple[str, ...] = (
    "linux/ThostFtdcMdApi.h",
    "linux/ThostFtdcTraderApi.h",
    "linux/ThostFtdcUserApiDataType.h",
    "linux/ThostFtdcUserApiStruct.h",
    "linux/thosttraderapi_se.so",
    "windows/ThostFtdcMdApi.h",
    "windows/ThostFtdcTraderApi.h",
    "windows/ThostFtdcUserApiDataType.h",
    "windows/ThostFtdcUserApiStruct.h",
    "windows/thosttraderapi_se.dll",
    "windows/thosttraderapi_se.lib",
)

# 行情库基名：出现即 AC「目录下不含行情库」违例（消息必须点明，不能只说「多了一个文件」）。
MARKET_DATA_PREFIX = "thostmduserapi_se"

# R4 文本编码规则的适用后缀：11 个 vendored 文件中 8 个 `.h` 是文本，3 个 `.so/.dll/.lib`
# 二进制豁免；`VENDORED.md` 自身由 R3 管，不在 EXPECTED_FILES 里，故不在此集合。
TEXT_SUFFIXES = frozenset({".h"})
UTF8_BOM = b"\xef\xbb\xbf"

MANIFEST_START = "<!-- vendor-openctp-tts:manifest:start -->"
MANIFEST_END = "<!-- vendor-openctp-tts:manifest:end -->"

# 清单表格行：`| `linux/x.h` | `<64 hex>` |`（清单区内，markers 之外的行不参与解析）。
MANIFEST_ROW_RE = re.compile(r"^\|\s*`((?:linux|windows)/[^`]+)`\s*\|\s*`([0-9a-f]{64})`\s*\|$")
MANIFEST_HEADER = "| 文件 | SHA-256 |"
MANIFEST_SEPARATOR_RE = re.compile(r"^\|\s*-+\s*\|\s*-+\s*\|$")

DOC_VERSION_RE = re.compile(r"^\|\s*版本\s*\|\s*\*\*([0-9]+\.[0-9]+\.[0-9]+)\*\*\s*\|$", re.MULTILINE)
DOC_PKG_NAME_RE = re.compile(r"^\|\s*发布包文件\s*\|\s*`([^`]+)`\s*\|$", re.MULTILINE)
DOC_PKG_SHA_RE = re.compile(r"^\|\s*发布包 SHA-256\s*\|\s*`([0-9a-f]{64})`\s*\|$", re.MULTILINE)

# selftest 覆盖语义（写进 stdout 末行；用例被成对删除时靠它而不是计数发现问题）。
SELFTEST_COVERAGE = "missing, extra, sha-mismatch, bad-record, encoding"


@dataclass(frozen=True)
class Violation:
    """一条违例：规则号 + 英文小写开头的消息（仓库日志文本约定）。"""

    rule: str
    message: str

    def render(self) -> str:
        return f"{self.rule}: {self.message}"


# ---- 基础工具 --------------------------------------------------------------


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def encoding_violations(relative: str, path: Path) -> list[Violation]:
    """R4：单个文本文件的编码守卫（UTF-8 可解码 / 无 BOM / 无 CR），最多返回一条违例。"""
    data = path.read_bytes()
    if data.startswith(UTF8_BOM):
        return [Violation("R4", f"{relative} starts with a utf-8 BOM")]
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError as exc:
        return [Violation("R4", f"{relative} is not valid utf-8: {exc.reason}")]
    if "\r" in text:
        return [Violation("R4", f"{relative} contains CR (line endings must be LF)")]
    return []


def display_root(root: Path) -> str:
    """展示用路径：仓库内给相对路径（与 VENDORED.md 期望输出一致），仓库外给绝对路径。"""
    try:
        return root.relative_to(REPO_ROOT).as_posix()
    except ValueError:
        return root.as_posix()


def manifest_span(doc: str) -> tuple[int, int] | None:
    start = doc.find(MANIFEST_START)
    end = doc.find(MANIFEST_END)
    if start < 0 or end < 0 or end < start:
        return None
    return start, end + len(MANIFEST_END)


def actual_files(root: Path) -> set[str]:
    """递归扫描 root 的全部普通文件（相对 root 的 posix 路径），排除记录文件本身。"""
    found: set[str] = set()
    for path in root.rglob("*"):
        if not path.is_file():
            continue
        relative = path.relative_to(root).as_posix()
        if relative == DOC_NAME:
            continue
        found.add(relative)
    return found


def read_doc(root: Path) -> tuple[str | None, list[Violation]]:
    """读记录文本；缺失 / 非 UTF-8 都是 R3 记录违例（退出码 1），不是环境错误。"""
    path = root / DOC_NAME
    try:
        data = path.read_bytes()
    except OSError:
        return None, [Violation("R3", f"missing or unreadable {DOC_NAME}")]
    try:
        return data.decode("utf-8"), []
    except UnicodeDecodeError as exc:
        return None, [Violation("R3", f"{DOC_NAME} is not valid utf-8: {exc.reason}")]


def parse_manifest(doc: str) -> tuple[dict[str, str], list[str]]:
    """解析清单区，返回 (合法条目, R3 格式错误消息)。

    只扫描两个 markers 之间的表格行；表头与分隔行跳过。不匹配行格式的表格行是 R3
    `malformed manifest row`，同一路径出现两次是 R3 `duplicate manifest entry`。
    """
    span = manifest_span(doc)
    if span is None:
        return {}, []
    entries: dict[str, str] = {}
    errors: list[str] = []
    for raw_line in doc[span[0] : span[1]].splitlines():
        line = raw_line.strip()
        if not line.startswith("|"):
            continue
        if line == MANIFEST_HEADER or MANIFEST_SEPARATOR_RE.match(line):
            continue
        match = MANIFEST_ROW_RE.match(line)
        if match is None:
            errors.append(f"malformed manifest row: {line}")
            continue
        relative, digest = match.group(1), match.group(2)
        if relative in entries:
            errors.append(f"duplicate manifest entry: {relative}")
            continue
        entries[relative] = digest
    return entries, errors


# ---- 校验（R1–R4；R1–R3 说明见 VENDORED.md「校验规则」，R4 见模块 docstring） ----------


def check(root: Path) -> list[Violation]:
    doc, violations = read_doc(root)
    if doc is None:
        return violations

    # R3 记录格式：markers、清单行格式、三个必需字段行。
    record_errors: list[str] = []
    if manifest_span(doc) is None:
        record_errors.append("manifest markers missing or out of order")
    manifest, row_errors = parse_manifest(doc)
    record_errors.extend(row_errors)
    for regex, label in (
        (DOC_VERSION_RE, "版本"),
        (DOC_PKG_NAME_RE, "发布包文件"),
        (DOC_PKG_SHA_RE, "发布包 SHA-256"),
    ):
        if regex.search(doc) is None:
            record_errors.append(f"missing well-formed `{label}` row")
    violations.extend(Violation("R3", message) for message in record_errors)

    expected = set(EXPECTED_FILES)
    actual = actual_files(root)

    # R1 集合一致：期望集合 = 目录实际文件 = 清单条目。
    for relative in sorted(expected - actual):
        violations.append(Violation("R1", f"missing file: {relative}"))
    for relative in sorted(actual - expected):
        message = f"unexpected file: {relative}"
        if Path(relative).name.startswith(MARKET_DATA_PREFIX):
            message += " (market-data library must not be vendored)"
        violations.append(Violation("R1", message))
    for relative in sorted(set(manifest) - expected):
        violations.append(Violation("R1", f"manifest lists unknown file: {relative}"))
    for relative in sorted(expected - set(manifest)):
        violations.append(Violation("R1", f"manifest missing entry: {relative}"))

    # R2 逐文件 SHA-256 与清单一致（只比对期望 ∩ 实际；缺失文件已由 R1 报过）。
    for relative in sorted(expected & actual):
        recorded = manifest.get(relative)
        if recorded is None:
            continue
        actual_sha = sha256_file(root / relative)
        if actual_sha != recorded:
            violations.append(
                Violation(
                    "R2",
                    f"sha256 mismatch: {relative} "
                    f"(manifest={recorded[:12]}… actual={actual_sha[:12]}…)",
                )
            )

    # R4 文本编码：8 个 .h 必须 UTF-8（无 BOM）+ LF；二进制按后缀豁免，缺失文件已由 R1 报过。
    for relative in sorted(expected & actual):
        if Path(relative).suffix not in TEXT_SUFFIXES:
            continue
        violations.extend(encoding_violations(relative, root / relative))

    return sorted(violations, key=lambda violation: (violation.rule, violation.message))


# ---- selftest：临时目录合成 fixture + 各类已知违例（R4 含三类违例 + 合法负例） ----


# selftest fixture 自用的记录字段（与真实 VENDORED.md 无关，形状相同即可）。
EXPECTED_VERSION = "6.7.11"
EXPECTED_PACKAGE = "tts.zip"


def _fixture_file_bytes(relative: str) -> bytes:
    """fixture 文件内容：确定、互不相同、不依赖真实仓库。"""
    return f"{relative}\n".encode()


def _render_fixture_doc(root: Path) -> str:
    rows = "\n".join(f"| `{relative}` | `{sha256_file(root / relative)}` |" for relative in EXPECTED_FILES)
    return "\n".join(
        (
            "# fixture vendored record",
            "",
            "| 项 | 内容 |",
            "|---|---|",
            f"| 版本 | **{EXPECTED_VERSION}** |",
            f"| 发布包文件 | `{EXPECTED_PACKAGE}` |",
            f"| 发布包 SHA-256 | `{'0' * 64}` |",
            "",
            MANIFEST_START,
            MANIFEST_HEADER,
            "|---|---|",
            rows,
            MANIFEST_END,
            "",
        )
    )


def _write_fixture(root: Path) -> None:
    for relative in EXPECTED_FILES:
        target = root / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(_fixture_file_bytes(relative))
    (root / DOC_NAME).write_text(_render_fixture_doc(root), encoding="utf-8")


def _write_text_fixture(root: Path, relative: str, data: bytes) -> None:
    """改写一个 fixture 文件字节并重渲染记录：只让目标规则报错，不牵连 R2 的 sha 对账。"""
    target = root / relative
    target.write_bytes(data)
    (root / DOC_NAME).write_text(_render_fixture_doc(root), encoding="utf-8")


def _mutate_missing(root: Path) -> None:
    (root / "linux" / "ThostFtdcMdApi.h").unlink()


def _mutate_extra(root: Path) -> None:
    (root / "linux" / "extra.txt").write_bytes(b"extra\n")


def _mutate_market_data(root: Path) -> None:
    (root / "windows" / "thostmduserapi_se.dll").write_bytes(b"md\n")


def _mutate_sha_drift(root: Path) -> None:
    target = root / "linux" / "thosttraderapi_se.so"
    target.write_bytes(target.read_bytes() + b"x")


def _mutate_markers(root: Path) -> None:
    path = root / DOC_NAME
    text = path.read_text(encoding="utf-8")
    path.write_text(text.replace(MANIFEST_START, "").replace(MANIFEST_END, ""), encoding="utf-8")


def _manifest_row_lines(doc: str) -> list[str]:
    span = manifest_span(doc)
    if span is None:
        raise RuntimeError("selftest fixture lost its manifest markers")
    return [line for line in doc[span[0] : span[1]].splitlines() if MANIFEST_ROW_RE.match(line)]


def _mutate_malformed_row(root: Path) -> None:
    path = root / DOC_NAME
    text = path.read_text(encoding="utf-8")
    row = _manifest_row_lines(text)[0]
    digest = MANIFEST_ROW_RE.match(row)
    assert digest is not None
    broken = row.replace(f"`{digest.group(2)}`", f"`{digest.group(2)[:-1]}`", 1)
    if broken == row:
        raise RuntimeError("selftest fixture could not break the first manifest row")
    path.write_text(text.replace(row, broken, 1), encoding="utf-8")


def _mutate_duplicate(root: Path) -> None:
    path = root / DOC_NAME
    text = path.read_text(encoding="utf-8")
    row = _manifest_row_lines(text)[0]
    path.write_text(text.replace(MANIFEST_END, f"{row}\n{MANIFEST_END}", 1), encoding="utf-8")


def _mutate_unknown_manifest_entry(root: Path) -> None:
    path = root / DOC_NAME
    text = path.read_text(encoding="utf-8")
    row = f"| `linux/unknown.h` | `{'1' * 64}` |"
    path.write_text(text.replace(MANIFEST_END, f"{row}\n{MANIFEST_END}", 1), encoding="utf-8")


def _mutate_version_row(root: Path) -> None:
    path = root / DOC_NAME
    text = path.read_text(encoding="utf-8")
    old = f"| 版本 | **{EXPECTED_VERSION}** |"
    if old not in text:
        raise RuntimeError("selftest fixture lost its version row")
    path.write_text(text.replace(old, f"| 版本 | {EXPECTED_VERSION} |", 1), encoding="utf-8")


def _mutate_invalid_utf8_header(root: Path) -> None:
    _write_text_fixture(root, "linux/ThostFtdcMdApi.h", b"\xff\xfe// not utf-8\n")


def _mutate_bom_header(root: Path) -> None:
    _write_text_fixture(root, "windows/ThostFtdcTraderApi.h", b"\xef\xbb\xbf// fixture with bom\n")


def _mutate_crlf_header(root: Path) -> None:
    _write_text_fixture(root, "linux/ThostFtdcUserApiDataType.h", b"// fixture\r\n")


def _mutate_legal_non_ascii_header(root: Path) -> None:
    """负例：合法非 ASCII UTF-8 不得被 R4 误报。"""
    _write_text_fixture(
        root,
        "windows/ThostFtdcUserApiStruct.h",
        "// 中文注释：合法 UTF-8\n".encode("utf-8"),
    )


@dataclass(frozen=True)
class SelftestCase:
    """一类已知违例：注入方式 + 期望精确命中的规则集合 + 必须出现的消息片段。"""

    name: str
    mutate: Callable[[Path], None] | None
    expected_rules: frozenset[str]
    expected_text: tuple[str, ...]


SELFTEST_CASES: tuple[SelftestCase, ...] = (
    SelftestCase("clean tree", None, frozenset(), ()),
    SelftestCase("missing file", _mutate_missing, frozenset({"R1"}), ("missing file:",)),
    SelftestCase("extra file", _mutate_extra, frozenset({"R1"}), ("unexpected file:",)),
    SelftestCase(
        "market-data library",
        _mutate_market_data,
        frozenset({"R1"}),
        ("market-data library must not be vendored",),
    ),
    SelftestCase("sha256 mismatch", _mutate_sha_drift, frozenset({"R2"}), ("sha256 mismatch:",)),
    SelftestCase(
        "manifest markers removed",
        _mutate_markers,
        frozenset({"R1", "R3"}),
        ("manifest markers missing or out of order",),
    ),
    SelftestCase(
        "malformed manifest row",
        _mutate_malformed_row,
        frozenset({"R1", "R3"}),
        ("malformed manifest row:",),
    ),
    SelftestCase(
        "duplicate manifest entry",
        _mutate_duplicate,
        frozenset({"R3"}),
        ("duplicate manifest entry:",),
    ),
    SelftestCase(
        "manifest lists unknown file",
        _mutate_unknown_manifest_entry,
        frozenset({"R1"}),
        ("manifest lists unknown file:",),
    ),
    SelftestCase(
        "missing version row",
        _mutate_version_row,
        frozenset({"R3"}),
        ("`版本`",),
    ),
    # R4 文本编码（#780）：三类违例各一例 + 合法非 ASCII UTF-8 负例。
    SelftestCase(
        "invalid utf-8 header",
        _mutate_invalid_utf8_header,
        frozenset({"R4"}),
        ("is not valid utf-8:",),
    ),
    SelftestCase(
        "utf-8 BOM header",
        _mutate_bom_header,
        frozenset({"R4"}),
        ("starts with a utf-8 BOM",),
    ),
    SelftestCase(
        "CRLF header",
        _mutate_crlf_header,
        frozenset({"R4"}),
        ("contains CR (line endings must be LF)",),
    ),
    SelftestCase("legal non-ascii utf-8 header", _mutate_legal_non_ascii_header, frozenset(), ()),
)


def selftest() -> int:
    failures = 0
    total = len(SELFTEST_CASES)
    for case in SELFTEST_CASES:
        with tempfile.TemporaryDirectory(prefix="check_openctp_selftest_") as tmp:
            root = Path(tmp) / "tts"
            root.mkdir()
            _write_fixture(root)
            if case.mutate is not None:
                case.mutate(root)
            violations = check(root)
            rules = frozenset(violation.rule for violation in violations)
            rendered = "\n".join(violation.render() for violation in violations)
            problems: list[str] = []
            if rules != case.expected_rules:
                problems.append(f"expected rules {sorted(case.expected_rules)}, got {sorted(rules)}")
            for fragment in case.expected_text:
                if fragment not in rendered:
                    problems.append(f"missing message {fragment!r}")
            if problems:
                failures += 1
                print(f"selftest FAIL {case.name}: {'; '.join(problems)}", file=sys.stderr)
                if rendered:
                    print(rendered, file=sys.stderr)
            else:
                print(f"selftest ok {case.name}")
    if failures:
        print(f"selftest FAILED: {failures}/{total} case(s)", file=sys.stderr)
        return 1
    print(f"selftest: {total} cases (coverage: {SELFTEST_COVERAGE})")
    return 0


# ---- 入口 ------------------------------------------------------------------


def resolve_root(explicit: str | None) -> Path:
    """`--root` 相对路径按 cwd 解析为绝对路径；缺省用脚本内默认根。"""
    if explicit is None:
        return DEFAULT_ROOT
    return Path(explicit).resolve()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "校验 openctp TTS vendored 二进制与 third_party/openctp/tts/VENDORED.md 记录一致"
            "（记录真相：third_party/openctp/tts/VENDORED.md）"
        )
    )
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--check", action="store_true", help="只读校验文件集合 / SHA-256 / 记录格式 / 编码")
    action.add_argument("--selftest", action="store_true", help="临时目录注入已知违例自测（不碰工作区）")
    parser.add_argument("--root", help="扫描根目录（默认 third_party/openctp/tts，仅 --check 使用）")
    args = parser.parse_args(argv)

    if args.selftest:
        if args.root is not None:
            parser.error("--root is only valid with --check")
        return selftest()

    root = resolve_root(args.root)
    if not root.is_dir():
        print(f"error: root is not a directory: {root}", file=sys.stderr)
        return 2

    violations = check(root)
    for violation in violations:
        print(violation.render(), file=sys.stderr)
    if violations:
        print(f"FAIL: {len(violations)} violation(s) in {display_root(root)}", file=sys.stderr)
        return 1
    print(f"OK: {len(EXPECTED_FILES)} vendor files match {display_root(root)}/{DOC_NAME}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
