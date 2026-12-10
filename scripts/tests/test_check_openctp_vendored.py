#!/usr/bin/env python3
"""test_check_openctp_vendored.py — openctp TTS vendored 记录校验器的守卫（#764）

为什么需要：`third_party/openctp/tts/` 下的 11 个文件是**随部署物分发**的厂商二进制与头文件，
`VENDORED.md` 是它们唯一的机械记录。记录会以五种方式静默失真，而失真后编译器/运行时都不会报错：

1. **记录被改**：有人为了让一个手改过的文件「校验通过」，直接改清单里的 SHA-256——校验器必须
   证明「文件字节 = 记录」，而不是反过来。
2. **文件被手改**：升级纪律要求「人工替换文件 + 人工更新记录」；只做一半（换了文件、没更新清单）
   必须红，否则 vendored 内容的来源不可追溯。
3. **清单格式漂移**：markers / `版本` / `发布包文件` / `发布包 SHA-256` / 表格行格式是**机器接口**；
   格式漂移时校验器读不到条目就会「无违例」地放过一切（静默假绿），所以 R3 必须自己红。
4. **行情库误入库**：只有交易侧要 vendor（ADR 0081 决策 6）；`thostmduserapi_se*` 出现必须给
   明示错误，不能只报一句「多了一个文件」让人猜。
5. **编码漂移**：vendored `.h` 必须是 UTF-8（无 BOM）+ LF。发布包原始字节是 GB18030 + CRLF
   （#766 实测），转码漏跑 / 编辑器存成 BOM / CRLF 时 Linux 全绿，Windows Release
   `/utf-8 /W4 /WX` 才报 MSVC C4828——所以必须在入库侧机械拦截。

本文件就是「守卫的守卫」：进程级跑 CLI 锁退出码与文案，fixture 的 11 个路径在测试里**独立硬编码
一份**（不复用被测实现的常量），防止实现与测试一起错。

跑法（被 preflight 的 unittest discovery 自动收集）：
    python3 -m unittest discover -s scripts/tests -k openctp -v
    python3 scripts/tests/test_check_openctp_vendored.py -v

退出码：0=通过，1=有失败。
"""

from __future__ import annotations

import hashlib
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
CHECKER = REPO_ROOT / "scripts" / "check_openctp_vendored.py"
PREFLIGHT = REPO_ROOT / "scripts" / "preflight.sh"

# 独立硬编码的期望集合（不是 import 被测实现的常量）：实现把某个路径写错/写漏时，
# 这里的 oracle 仍然按 issue #764 的契约判红。
EXPECTED_FILES = (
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

DOC_NAME = "VENDORED.md"
MANIFEST_START = "<!-- vendor-openctp-tts:manifest:start -->"
MANIFEST_END = "<!-- vendor-openctp-tts:manifest:end -->"
SELFTEST_COVERAGE = "missing, extra, sha-mismatch, bad-record, encoding"

PREFLIGHT_TEXT = PREFLIGHT.read_text(encoding="utf-8") if PREFLIGHT.is_file() else ""


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _file_bytes(rel: str) -> bytes:
    """fixture 文件内容：确定、互不相同，且不依赖真实仓库。"""
    return f"{rel}\n".encode()


def _render_doc(root: Path) -> str:
    """用 fixture 文件的真实 sha256 生成一份合法记录（含 markers 与三个必需字段行）。"""
    rows = []
    for rel in EXPECTED_FILES:
        digest = _sha256_bytes((root / rel).read_bytes())
        rows.append(f"| `{rel}` | `{digest}` |")
    return "\n".join(
        [
            "# fixture vendored record",
            "",
            "| 项 | 内容 |",
            "|---|---|",
            "| 版本 | **6.7.11** |",
            "| 发布包文件 | `tts.zip` |",
            f"| 发布包 SHA-256 | `{'0' * 64}` |",
            "",
            MANIFEST_START,
            "| 文件 | SHA-256 |",
            "|---|---|",
            *rows,
            MANIFEST_END,
            "",
        ]
    )


def write_fixture(root: Path) -> None:
    """写 11 个文件 + 合法 VENDORED.md（只允许在临时目录里调用）。"""
    for rel in EXPECTED_FILES:
        target = root / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(_file_bytes(rel))
    (root / DOC_NAME).write_text(_render_doc(root), encoding="utf-8")


def read_doc(root: Path) -> str:
    return (root / DOC_NAME).read_text(encoding="utf-8")


def write_doc(root: Path, text: str) -> None:
    (root / DOC_NAME).write_text(text, encoding="utf-8")


def rewrite_fixture_file(root: Path, rel: str, data: bytes) -> None:
    """改一个 fixture 文件的字节并重写记录（否则 R2 的 sha 对账会抢先报错）。"""
    (root / rel).write_bytes(data)
    write_doc(root, _render_doc(root))


def run_checker(*args: str, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(CHECKER), *args],
        capture_output=True,
        text=True,
        cwd=cwd or REPO_ROOT,
        timeout=120,
        check=False,
    )


class OpenctpVendoredCliTest(unittest.TestCase):
    """进程级契约：退出码 + stdout/stderr 文案 + 各类违例（含 R4 编码）的检出。"""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="dz_openctp_checker_")
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name) / "tts"
        self.root.mkdir()
        write_fixture(self.root)

    def check_root(self) -> subprocess.CompletedProcess[str]:
        return run_checker("--check", "--root", str(self.root))

    def test_real_repo_check_passes(self) -> None:
        """issue AC：真实仓库上 `--check` 退出码 0（无 --root，走脚本内默认根）。"""
        result = run_checker("--check")
        self.assertTrue(
            result.returncode == 0 and "OK: 11 vendor files match" in result.stdout,
            "真实仓库 --check 必须退出码 0 且打印 `OK: 11 vendor files match`："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )

    def test_clean_fixture_passes(self) -> None:
        result = self.check_root()
        self.assertTrue(
            result.returncode == 0 and "OK: 11 vendor files match" in result.stdout,
            "干净 fixture 必须退出码 0 且打印 OK 行："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )

    def test_missing_file_is_r1(self) -> None:
        (self.root / "linux" / "ThostFtdcMdApi.h").unlink()
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1 and "R1" in result.stderr and "missing file:" in result.stderr,
            "文件缺失必须报 R1 `missing file:` 且退出码 1："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_extra_file_is_r1(self) -> None:
        (self.root / "linux" / "extra.txt").write_bytes(b"extra\n")
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1 and "R1" in result.stderr and "unexpected file:" in result.stderr,
            "多出文件必须报 R1 `unexpected file:` 且退出码 1："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_market_data_library_is_rejected_explicitly(self) -> None:
        """AC「目录下不含行情库」：消息必须点明行情库，不能只说「多了一个文件」。"""
        (self.root / "windows" / "thostmduserapi_se.dll").write_bytes(b"md\n")
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1
            and "R1" in result.stderr
            and "market-data library must not be vendored" in result.stderr,
            "行情库误入库必须报 R1 并含 `market-data library must not be vendored`："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_sha256_mismatch_is_r2(self) -> None:
        target = self.root / "linux" / "thosttraderapi_se.so"
        target.write_bytes(target.read_bytes() + b"x")  # 清单不变，文件变一个字节
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1 and "R2" in result.stderr and "sha256 mismatch:" in result.stderr,
            "文件字节与清单不一致必须报 R2 `sha256 mismatch:` 且退出码 1："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    # ---- R4 文本编码（#780）：8 个 .h 必须 UTF-8（无 BOM）+ LF，二进制豁免 ----

    def test_non_utf8_header_is_r4(self) -> None:
        rewrite_fixture_file(self.root, "linux/ThostFtdcMdApi.h", b"\xff\xfe// not utf-8\n")
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1 and "R4" in result.stderr and "is not valid utf-8" in result.stderr,
            "非 UTF-8 头文件必须报 R4 `is not valid utf-8` 且退出码 1："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_bom_header_is_r4(self) -> None:
        rewrite_fixture_file(
            self.root, "windows/ThostFtdcTraderApi.h", b"\xef\xbb\xbf// fixture with bom\n"
        )
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1
            and "R4" in result.stderr
            and "starts with a utf-8 BOM" in result.stderr,
            "UTF-8 BOM 头文件必须报 R4 `starts with a utf-8 BOM` 且退出码 1："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_crlf_header_is_r4(self) -> None:
        rewrite_fixture_file(self.root, "linux/ThostFtdcUserApiDataType.h", b"// fixture\r\n")
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1 and "R4" in result.stderr and "contains CR" in result.stderr,
            "CRLF 头文件必须报 R4 `contains CR` 且退出码 1："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_legal_non_ascii_utf8_header_passes(self) -> None:
        rewrite_fixture_file(
            self.root,
            "windows/ThostFtdcUserApiStruct.h",
            "// 中文注释：合法 UTF-8 不应被 R4 误报\n".encode("utf-8"),
        )
        result = self.check_root()
        self.assertTrue(
            result.returncode == 0 and "OK: 11 vendor files match" in result.stdout,
            "合法非 ASCII UTF-8 头文件必须退出码 0（R4 不得误报非 ASCII）："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )

    def test_binary_files_are_exempt_from_encoding(self) -> None:
        """`.so/.dll/.lib` 豁免 R4：任意字节都不许报编码违例。"""
        rewrite_fixture_file(
            self.root, "linux/thosttraderapi_se.so", b"\xff\xfe\x00binary\r\nbytes"
        )
        result = self.check_root()
        self.assertTrue(
            result.returncode == 0 and "OK: 11 vendor files match" in result.stdout,
            "二进制文件必须豁免 R4（不得按 UTF-8 / BOM / CRLF 检查）："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )

    def test_missing_manifest_markers_is_r3(self) -> None:
        text = read_doc(self.root)
        text = text.replace(MANIFEST_START, "").replace(MANIFEST_END, "")
        write_doc(self.root, text)
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1 and "R3" in result.stderr,
            "清单 markers 缺失必须报 R3 且退出码 1："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_malformed_manifest_row_is_r3(self) -> None:
        """hex 被改短（64 → 63）必须被 R3 的格式校验抓住，而不是静默漏掉这一行。"""
        text = read_doc(self.root)
        match = re.search(r"\| `(linux|windows)/[^`]+` \| `([0-9a-f]{64})` \|", text)
        self.assertIsNotNone(match, f"fixture 清单行形态异常，无法注入违例：{text!r}")
        assert match is not None
        start, end = match.span(2)
        write_doc(self.root, text[:start] + match.group(2)[:-1] + text[end:])
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1 and "R3" in result.stderr,
            "非法清单行（短 hex）必须报 R3 且退出码 1："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_missing_record_is_r3_not_env_error(self) -> None:
        (self.root / DOC_NAME).unlink()
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1 and "R3" in result.stderr,
            "VENDORED.md 缺失是记录违例（R3, 退出码 1），不是环境错误（退出码 2）："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_non_utf8_record_is_r3_not_env_error(self) -> None:
        (self.root / DOC_NAME).write_bytes(b"\xff\xfe\x00bad\n")
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1 and "R3" in result.stderr,
            "VENDORED.md 非 UTF-8 是记录违例（R3, 退出码 1），不是环境错误（退出码 2）："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_missing_root_is_env_error(self) -> None:
        result = run_checker("--check", "--root", str(Path(self._tmp.name) / "does-not-exist"))
        self.assertTrue(
            result.returncode == 2 and result.stderr.strip() != "",
            "root 不存在必须退出码 2 且在 stderr 报错："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_root_not_a_directory_is_env_error(self) -> None:
        not_a_dir = Path(self._tmp.name) / "plain-file"
        not_a_dir.write_bytes(b"x\n")
        result = run_checker("--check", "--root", str(not_a_dir))
        self.assertTrue(
            result.returncode == 2 and result.stderr.strip() != "",
            "root 不是目录必须退出码 2 且在 stderr 报错："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_root_with_selftest_is_usage_error(self) -> None:
        result = run_checker("--selftest", "--root", str(self.root))
        self.assertTrue(
            result.returncode == 2,
            "--root 只允许配 --check，配 --selftest 必须是 argparse 用法错误（退出码 2）："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )

    def test_relative_root_resolves_from_cwd(self) -> None:
        result = run_checker("--check", "--root", "tts", cwd=Path(self._tmp.name))
        self.assertTrue(
            result.returncode == 0,
            "--root 的相对路径必须按 cwd 解析为绝对路径（cwd=tmp, --root tts）："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )

    def test_selftest_passes_from_foreign_cwd(self) -> None:
        """selftest 只碰临时目录，在仓库外的 cwd 下也必须绿（证明不依赖真实仓库内容）。"""
        result = run_checker("--selftest", cwd=Path(self._tmp.name))
        summary_ok = re.search(
            r"^selftest: \d+ cases \(coverage: " + re.escape(SELFTEST_COVERAGE) + r"\)$",
            result.stdout,
            re.MULTILINE,
        ) is not None
        self.assertTrue(
            result.returncode == 0 and summary_ok,
            "仓库外 cwd 下 --selftest 必须退出码 0 且末行含 coverage 覆盖标签："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )

    def test_checker_uses_no_external_commands_or_subprocess(self) -> None:
        """AC「不依赖外部命令」：纯标准库（hashlib 读字节），禁止 subprocess / readelf / dumpbin 等。"""
        source = CHECKER.read_text(encoding="utf-8")
        hits = [
            token
            for token in ("subprocess", "readelf", "dumpbin", "nm ", "sha256sum", "os.system")
            if token in source
        ]
        self.assertEqual(
            hits,
            [],
            f"checker 不得依赖外部命令或 subprocess（命中 {hits}）——"
            "厂商二进制的哈希只用 hashlib.sha256 读字节",
        )


    def test_manifest_missing_entry_is_r1(self) -> None:
        """清单少一条（11 个文件都在）必须报 R1 `manifest missing entry:`，不能静默少管一条。"""
        text = read_doc(self.root)
        row_re = re.compile(r"^\| `linux/ThostFtdcMdApi\.h` \| `[0-9a-f]{64}` \|$", re.MULTILINE)
        self.assertIsNotNone(row_re.search(text), f"fixture 清单行形态异常，无法注入违例：{text!r}")
        write_doc(self.root, row_re.sub("", text, count=1))
        result = self.check_root()
        self.assertTrue(
            result.returncode == 1
            and "R1" in result.stderr
            and "manifest missing entry:" in result.stderr,
            "清单少条目必须报 R1 `manifest missing entry:` 且退出码 1："
            f" rc={result.returncode}, stderr={result.stderr!r}",
        )


class PreflightWiringTest(unittest.TestCase):
    """preflight 必须把 `check_openctp_vendored` 真正挂成一步，并在该步里跑 `--selftest` 与 `--check`。

    两处都要断言：只查函数体里的两条调用，「删掉 run_step 行」会让检查器永不执行而测试仍绿
    （恒真）；只查 run_step 行，则步骤函数体漏跑某一条也发现不了。
    """

    def test_preflight_has_run_step(self) -> None:
        self.assertIsNotNone(
            re.search(r'^\s*run_step "[^"]+" check_openctp_vendored$', PREFLIGHT_TEXT, re.MULTILINE),
            "preflight.sh 必须有一条 `run_step \"...\" check_openctp_vendored`"
            "（否则检查器从未被执行，接线等于没有）",
        )

    def test_preflight_runs_selftest_and_check(self) -> None:
        # 兼容 preflight 的两种调用形态：`"$PYTHON" scripts/x.py --check` 与
        # `"$PYTHON" "$ROOT/scripts/x.py" --check`（引号在 .py 之后）。
        has_selftest = re.search(r"check_openctp_vendored\.py\"?\s+--selftest", PREFLIGHT_TEXT) is not None
        has_check = re.search(r"check_openctp_vendored\.py\"?\s+--check\b", PREFLIGHT_TEXT) is not None
        self.assertTrue(
            has_selftest and has_check,
            "preflight.sh 必须同时接线 check_openctp_vendored.py 的 --selftest 与 --check："
            f" selftest={has_selftest}, check={has_check}",
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
