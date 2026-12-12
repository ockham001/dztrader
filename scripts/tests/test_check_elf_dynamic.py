#!/usr/bin/env python3
"""test_check_elf_dynamic.py — ELF 动态段校验器的守卫（#765）

为什么需要：Linux 生产二进制 `dzmd_ctp` / `dztd_ctp` / `dztd_ctp_tts` / `dz_live_cli` 必须在动态段里同时满足：

1. `DT_NEEDED` 每个条目都是**裸文件名**（厂商 `.so` 无 SONAME，链接器曾把绝对路径写进 NEEDED，
   使 `$ORIGIN` 形同虚设）；
2. `DT_RPATH` 存在且条目中含 `$ORIGIN`（`--disable-new-dtags` 才产出 RPATH；RPATH 不被
   `LD_LIBRARY_PATH` 覆盖）；
3. `DT_RUNPATH` 不存在（RUNPATH 会被 `LD_LIBRARY_PATH` 覆盖，ADR 0081 决策 4）。

这三条都只有在这条运行链路真的走错时才暴露（构建绿、单测绿、部署到别的目录才炸），
所以需要一个机械守卫在 preflight 里跑。本文件就是「守卫的守卫」：进程级跑 CLI 锁退出码与文案，
fixture 用**本文件自己**的 ELF64 合成器（不复用被测实现的常量与解析器），期望值独立硬编码一份，
防止实现与测试一起错。

覆盖：干净通过 / 绝对路径 NEEDED / 无 RPATH / 有 RUNPATH / 节头回退路径 / 字符串偏移越界
（受控失败不打 traceback）/ 构建产物缺失跳过 / 参数错误 / `--selftest` / 不依赖外部工具。

跑法（被 preflight 的 unittest discovery 自动收集）：
    python3 -m unittest discover -s scripts/tests -k elf -v
    python3 scripts/tests/test_check_elf_dynamic.py -v

退出码：0=通过，1=有失败。
"""

from __future__ import annotations

import ast
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
CHECKER = REPO_ROOT / "scripts" / "check_elf_dynamic.py"

# ---- 独立硬编码的期望侧真相（不 import 被测实现的任何常量） -----------------
# 目标清单 + 各自产物相对路径（#765 的三个生产二进制；#766 增补 openctp TTS 网关，
# 其产物在子目录）。本文件刻意独立硬编码一份，实现常量写错时这里仍能判红。
TARGETS = (
    ("dzmd_ctp", "dzmd_ctp"),
    ("dztd_ctp", "dztd_ctp"),
    ("dz_live_cli", "dz_live_cli"),
    ("dztd_ctp_tts", "dztd_ctp_tts/dztd_ctp_tts"),
    # #819：数据提供商工具（dzdp_<provider> 前缀），产物住子目录。
    ("dzdp_gm", "dzdp_gm/dzdp_gm"),
)
TARGET_NAMES = tuple(name for name, _relative in TARGETS)
# `--root` 是 repo 根（不是 build 根）；产物根 = <root>/build/linux/x86_64/Release。
ARTIFACTS_REL = Path("build") / "linux" / "x86_64" / "Release"

# ELF64 常量：测试自己按 Elf64 规范硬编码，实现把 tag 号写错时这里仍能判红。
ELF_CLASS_64 = 2
ELF_DATA_LSB = 1
ELF_VERSION_CURRENT = 1
ET_EXEC = 2
EM_X86_64 = 62
PT_LOAD = 1
PT_DYNAMIC = 2
SHT_PROGBITS = 1
SHT_STRTAB = 3
SHT_DYNAMIC = 6
DT_NULL = 0
DT_NEEDED = 1
DT_STRTAB = 5
DT_STRSZ = 10
DT_SONAME = 14
DT_RPATH = 15
DT_RUNPATH = 29

ELF_BASE_VADDR = 0x400000
ELF_HEADER = struct.Struct("<16sHHIQQQIHHHHHH")  # Elf64_Ehdr（64 字节）
PROGRAM_HEADER = struct.Struct("<IIQQQQQQ")  # Elf64_Phdr（56 字节）
SECTION_HEADER = struct.Struct("<IIQQQQIIQQ")  # Elf64_Shdr（64 字节）
DYNAMIC_ENTRY = struct.Struct("<qQ")  # Elf64_Dyn（16 字节）

# 期望的 CLI 契约文案（issue #765 正文规定的形态；目标数随 #766 增补到 4、#819 增补到 5）。
OK_PREFIX = "OK: 5 ELF artifact(s) match"
WARNING_PREFIX = "warning: build artifacts not ready, skipping ELF dynamic checks"
FAIL_PREFIX = "FAIL:"


# ---- 合成 ELF64 fixture（测试自己的 oracle，不 import 被测实现） ------------


def _align(value: int, alignment: int = 8) -> int:
    return (value + alignment - 1) // alignment * alignment


def _ident() -> bytes:
    return b"\x7fELF" + bytes((ELF_CLASS_64, ELF_DATA_LSB, ELF_VERSION_CURRENT)) + b"\x00" * 9


def _pack_ehdr(*, phoff: int, phnum: int, shoff: int, shnum: int) -> bytes:
    return ELF_HEADER.pack(
        _ident(),
        ET_EXEC,
        EM_X86_64,
        ELF_VERSION_CURRENT,
        0,
        phoff,
        shoff,
        0,
        ELF_HEADER.size,
        PROGRAM_HEADER.size,
        phnum,
        SECTION_HEADER.size,
        shnum,
        0,
    )


def string_table(*values: str) -> tuple[bytes, dict[str, int]]:
    """构造以 NUL 开头的字符串表，返回 (字节, 值→偏移)。重复值复用同一偏移。"""
    blob = bytearray(b"\x00")
    offsets: dict[str, int] = {}
    for value in values:
        if value in offsets:
            continue
        offsets[value] = len(blob)
        blob += value.encode("utf-8") + b"\x00"
    return bytes(blob), offsets


def build_program_header_elf(strtab: bytes, tags_factory) -> bytes:
    """合成带 PT_LOAD + PT_DYNAMIC 的 ELF64（无节头，强制走程序头路径）。

    tags_factory(strtab_vaddr, strsz) 返回不含 DT_NULL 的 (tag, value) 列表；
    PT_LOAD 从文件 0 映射整张文件，DT_STRTAB 指向的虚拟地址因此可换算成文件偏移。
    """
    strtab_offset = ELF_HEADER.size + 2 * PROGRAM_HEADER.size
    strtab_vaddr = ELF_BASE_VADDR + strtab_offset
    tags = list(tags_factory(strtab_vaddr, len(strtab)))
    dynamic_offset = _align(strtab_offset + len(strtab))
    dynamic_size = (len(tags) + 1) * DYNAMIC_ENTRY.size
    file_size = dynamic_offset + dynamic_size

    blob = bytearray(_pack_ehdr(phoff=ELF_HEADER.size, phnum=2, shoff=0, shnum=0))
    blob += PROGRAM_HEADER.pack(
        PT_LOAD, 4, 0, ELF_BASE_VADDR, ELF_BASE_VADDR, file_size, file_size, 0x1000
    )
    blob += PROGRAM_HEADER.pack(
        PT_DYNAMIC,
        4,
        dynamic_offset,
        ELF_BASE_VADDR + dynamic_offset,
        ELF_BASE_VADDR + dynamic_offset,
        dynamic_size,
        dynamic_size,
        8,
    )
    blob += strtab
    blob += b"\x00" * (dynamic_offset - len(blob))
    for tag, value in tags:
        blob += DYNAMIC_ENTRY.pack(tag, value)
    blob += DYNAMIC_ENTRY.pack(DT_NULL, 0)
    assert len(blob) == file_size
    return bytes(blob)


def build_section_header_elf(strtab: bytes, tags: list[tuple[int, int]]) -> bytes:
    """合成**无 PT_DYNAMIC** 的 ELF64，只能靠节头回退路径找到动态段。

    节头索引：0=NULL、1=PROGBITS(垃圾)、2=STRTAB(.dynstr)、3=DYNAMIC。
    DYNAMIC 的 sh_link=2 指向真实 `.dynstr` 节索引；而它在「非 NULL 节列表」里的位置是 1
    （按列表下标实现的解析器会取到 DYNAMIC 自己的字节）。这条夹具因此能区分两种实现。
    """
    junk = b"junk-section-payload"
    junk_offset = ELF_HEADER.size
    strtab_offset = _align(junk_offset + len(junk))
    dynamic_offset = _align(strtab_offset + len(strtab))
    dynamic_size = (len(tags) + 1) * DYNAMIC_ENTRY.size
    shoff = _align(dynamic_offset + dynamic_size)
    sections = [
        (0, 0, 0, 0, 0, 0, 0, 0, 0, 0),  # NULL
        (0, SHT_PROGBITS, 0, 0, junk_offset, len(junk), 0, 0, 1, 0),  # 无关非 NULL 节
        (0, SHT_STRTAB, 0, 0, strtab_offset, len(strtab), 0, 0, 1, 0),  # .dynstr（真实索引 2）
        (0, SHT_DYNAMIC, 0, 0, dynamic_offset, dynamic_size, 2, 0, 8, DYNAMIC_ENTRY.size),
    ]
    file_size = shoff + len(sections) * SECTION_HEADER.size

    blob = bytearray(_pack_ehdr(phoff=0, phnum=0, shoff=shoff, shnum=len(sections)))
    blob += junk
    blob += b"\x00" * (strtab_offset - len(blob))
    blob += strtab
    blob += b"\x00" * (dynamic_offset - len(blob))
    for tag, value in tags:
        blob += DYNAMIC_ENTRY.pack(tag, value)
    blob += DYNAMIC_ENTRY.pack(DT_NULL, 0)
    blob += b"\x00" * (shoff - len(blob))
    for section in sections:
        blob += SECTION_HEADER.pack(*section)
    assert len(blob) == file_size
    return bytes(blob)


def make_elf(
    needed: tuple[str, ...] = ("libthosttraderapi_se.so", "libstdc++.so.6"),
    rpath: tuple[str, ...] | None = ("$ORIGIN",),
    runpath: tuple[str, ...] | None = None,
    soname: str | None = None,
) -> bytes:
    """程序头路径的合法/可注入违例 ELF：NEEDED、RPATH、RUNPATH 由参数决定。"""
    values: list[str] = list(needed)
    if soname is not None:
        values.append(soname)
    if rpath is not None:
        values.append(":".join(rpath))
    if runpath is not None:
        values.append(":".join(runpath))
    strtab, offsets = string_table(*values)

    def tags(strtab_vaddr: int, strsz: int) -> list[tuple[int, int]]:
        result: list[tuple[int, int]] = [(DT_STRTAB, strtab_vaddr), (DT_STRSZ, strsz)]
        if soname is not None:
            result.append((DT_SONAME, offsets[soname]))
        for name in needed:
            result.append((DT_NEEDED, offsets[name]))
        if rpath is not None:
            result.append((DT_RPATH, offsets[":".join(rpath)]))
        if runpath is not None:
            result.append((DT_RUNPATH, offsets[":".join(runpath)]))
        return result

    return build_program_header_elf(strtab, tags)


def make_section_fallback_elf(
    needed: tuple[str, ...] = ("libthosttraderapi_se.so",),
    rpath: tuple[str, ...] = ("$ORIGIN",),
) -> bytes:
    """无 PT_DYNAMIC、只能走节头回退路径的合法 ELF。"""
    values: list[str] = list(needed)
    values.append(":".join(rpath))
    strtab, offsets = string_table(*values)
    tags = [(DT_NEEDED, offsets[name]) for name in needed]
    tags.append((DT_RPATH, offsets[":".join(rpath)]))
    return build_section_header_elf(strtab, tags)


def make_out_of_range_string_elf() -> bytes:
    """形态合法但 DT_NEEDED 的字符串偏移 >= STRSZ：解析器必须受控失败。"""
    strtab, _ = string_table("libthosttraderapi_se.so")

    def tags(strtab_vaddr: int, strsz: int) -> list[tuple[int, int]]:
        return [(DT_STRTAB, strtab_vaddr), (DT_STRSZ, strsz), (DT_NEEDED, strsz + 1)]

    return build_program_header_elf(strtab, tags)


def artifact_path(artifacts_root: Path, name: str) -> Path:
    """把显示名映射到产物路径：相对路径由 TARGETS 数据表达（子目录目标不特判）。"""
    return artifacts_root / dict(TARGETS)[name]


def write_artifact_fixture(repo_root: Path, overrides: dict[str, bytes] | None = None) -> Path:
    """在临时 repo 根下写全部目标产物（含子目录目标），返回产物根。"""
    artifacts = repo_root / ARTIFACTS_REL
    for name, relative in TARGETS:
        target = artifacts / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        data = overrides.get(name) if overrides else None
        target.write_bytes(data if data is not None else make_elf())
    return artifacts


def run_checker(*args: str, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(CHECKER), *args],
        capture_output=True,
        text=True,
        cwd=cwd or REPO_ROOT,
        timeout=120,
        check=False,
    )


class ElfDynamicCheckerCliTest(unittest.TestCase):
    """进程级契约：退出码 + stdout/stderr 文案 + 三条断言的正反夹具。"""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="dz_elf_dynamic_checker_")
        self.addCleanup(self._tmp.cleanup)
        self.repo_root = Path(self._tmp.name) / "repo"
        self.repo_root.mkdir()
        self.artifacts = write_artifact_fixture(self.repo_root)

    def check_root(self) -> subprocess.CompletedProcess[str]:
        return run_checker("--check", "--root", str(self.repo_root))

    def overwrite(self, name: str, data: bytes) -> None:
        artifact_path(self.artifacts, name).write_bytes(data)

    def test_clean_artifacts_pass_with_evidence_summary(self) -> None:
        """AC：合法产物 rc=0，stdout 每个目标一行摘要，含 $ORIGIN 与 OK 汇总行。"""
        result = self.check_root()
        self.assertEqual(
            result.returncode,
            0,
            "合法产物必须退出码 0："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )
        for name in TARGET_NAMES:
            self.assertIsNotNone(
                re.search(
                    rf"^{re.escape(name)}: NEEDED=\[.*\] RPATH=\[.*\$ORIGIN.*\] RUNPATH=\[\]$",
                    result.stdout,
                    re.MULTILINE,
                ),
                f"stdout 必须有 `{name}: NEEDED=[...] RPATH=[...$ORIGIN...] RUNPATH=[]` 摘要行："
                f" stdout={result.stdout!r}",
            )
        self.assertIn(OK_PREFIX, result.stdout)
        self.assertEqual(result.stderr, "", "通过时 stderr 必须为空")

    def test_absolute_needed_path_fails(self) -> None:
        self.overwrite("dzmd_ctp", make_elf(needed=("/opt/vendor/libthosttraderapi_se.so",)))
        result = self.check_root()
        self.assertEqual(result.returncode, 1, f"绝对路径 NEEDED 必须 rc=1：{result!r}")
        self.assertIn("DT_NEEDED entry is not a bare filename", result.stderr)
        self.assertNotIn("OK:", result.stdout)
        self.assertIsNotNone(
            re.search(rf"^{FAIL_PREFIX} \d+ violation\(s\) in .+$", result.stderr, re.MULTILINE),
            f"失败时 stderr 末行必须是 `FAIL: N violation(s) in <artifacts>`：{result.stderr!r}",
        )

    def test_missing_rpath_fails(self) -> None:
        self.overwrite("dztd_ctp", make_elf(rpath=None))
        result = self.check_root()
        self.assertEqual(result.returncode, 1, f"无 DT_RPATH 必须 rc=1：{result!r}")
        self.assertIn("missing DT_RPATH", result.stderr)

    def test_rpath_without_origin_fails(self) -> None:
        self.overwrite("dz_live_cli", make_elf(rpath=("/usr/local/lib",)))
        result = self.check_root()
        self.assertEqual(result.returncode, 1, f"RPATH 不含 $ORIGIN 必须 rc=1：{result!r}")
        self.assertIn("$ORIGIN", result.stderr)

    def test_rpath_with_origin_among_multiple_entries_passes(self) -> None:
        """RPATH 多条目时只要**含** $ORIGIN 即通过：判据是 any() 而不是 all()。"""
        self.overwrite(
            "dzmd_ctp",
            make_elf(rpath=("$ORIGIN/../lib", "/usr/local/lib")),
        )
        result = self.check_root()
        self.assertEqual(
            result.returncode,
            0,
            "RPATH 多条目中一条含 $ORIGIN 必须通过（判据是 any 不是 all）："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )
        self.assertIn(
            "RPATH=[$ORIGIN/../lib /usr/local/lib]",
            result.stdout,
            f"多条目 RPATH 必须按条目渲染：{result.stdout!r}",
        )

    def test_runpath_fails(self) -> None:
        self.overwrite("dzmd_ctp", make_elf(rpath=None, runpath=("$ORIGIN",)))
        result = self.check_root()
        self.assertEqual(result.returncode, 1, f"存在 DT_RUNPATH 必须 rc=1：{result!r}")
        self.assertIn("DT_RUNPATH", result.stderr)

    def test_section_header_fallback_elf_passes(self) -> None:
        """无 PT_DYNAMIC、靠节头 sh_link 找到 .dynstr 的合法 ELF 也必须通过。"""
        self.overwrite("dzmd_ctp", make_section_fallback_elf())
        result = self.check_root()
        self.assertEqual(
            result.returncode,
            0,
            "节头回退路径的合法 ELF 必须通过（sh_link 是节头表索引）："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )

    def test_out_of_range_string_offset_is_controlled_failure(self) -> None:
        """DT_NEEDED 字符串偏移越界：rc=1 且 stderr 有可读违例，不允许 traceback。"""
        self.overwrite("dzmd_ctp", make_out_of_range_string_elf())
        result = self.check_root()
        self.assertEqual(result.returncode, 1, f"字符串偏移越界必须 rc=1：{result!r}")
        self.assertIn("invalid ELF dynamic section", result.stderr)
        self.assertNotIn("Traceback", result.stderr)

    def test_truncated_elf_is_controlled_failure(self) -> None:
        """坏文件（非 ELF / 截断）必须被转成违例 rc=1，不允许 traceback 崩溃。"""
        self.overwrite("dzmd_ctp", b"not an ELF file at all\n")
        result = self.check_root()
        self.assertEqual(result.returncode, 1, f"坏文件必须 rc=1：{result!r}")
        self.assertIn("invalid ELF dynamic section", result.stderr)
        self.assertNotIn("Traceback", result.stderr)

    def test_missing_artifacts_skip_with_warning_and_rc_zero(self) -> None:
        """构建产物缺失（preflight 跑在构建之前）必须 warning 跳过，不能假红。"""
        empty_root = Path(self._tmp.name) / "empty-repo"
        empty_root.mkdir()
        result = run_checker("--check", "--root", str(empty_root))
        self.assertEqual(
            result.returncode,
            0,
            "产物缺失必须 rc=0 跳过（非 Linux 平台/未构建）："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )
        self.assertIn(WARNING_PREFIX, result.stderr)
        self.assertNotIn(FAIL_PREFIX, result.stderr)

    def test_partial_artifacts_skip_with_warning(self) -> None:
        """任一目标产物缺失同样走跳过路径（部分构建不算违例）。"""
        (self.artifacts / "dz_live_cli").unlink()
        result = self.check_root()
        self.assertEqual(result.returncode, 0, f"部分产物缺失必须 rc=0 跳过：{result!r}")
        self.assertIn(WARNING_PREFIX, result.stderr)

    def test_missing_root_is_env_error(self) -> None:
        result = run_checker("--check", "--root", str(Path(self._tmp.name) / "does-not-exist"))
        self.assertEqual(
            result.returncode,
            2,
            f"--root 不存在是参数/环境错误 rc=2： rc={result.returncode}, stderr={result.stderr!r}",
        )
        self.assertNotEqual(result.stderr.strip(), "")

    def test_root_not_a_directory_is_env_error(self) -> None:
        not_a_dir = Path(self._tmp.name) / "plain-file"
        not_a_dir.write_bytes(b"x\n")
        result = run_checker("--check", "--root", str(not_a_dir))
        self.assertEqual(result.returncode, 2, f"--root 不是目录必须 rc=2：{result!r}")
        self.assertNotEqual(result.stderr.strip(), "")

    def test_no_action_is_usage_error(self) -> None:
        result = run_checker()
        self.assertEqual(result.returncode, 2, f"没有任何 action 必须 rc=2：{result!r}")
        self.assertIn("usage:", result.stderr)

    def test_root_with_selftest_is_usage_error(self) -> None:
        result = run_checker("--selftest", "--root", str(self.repo_root))
        self.assertEqual(result.returncode, 2, f"--root 只允许配 --check：{result!r}")

    def test_relative_root_resolves_from_cwd(self) -> None:
        result = run_checker("--check", "--root", "repo", cwd=Path(self._tmp.name))
        self.assertEqual(
            result.returncode,
            0,
            "--root 的相对路径必须按 cwd 解析（cwd=tmp, --root repo）："
            f" rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )

    def test_selftest_passes(self) -> None:
        """AC：`--selftest` 真的跑起来（三坑覆盖标签 + 有实质检查数），不能只会 rc=0。

        只断言 rc=0 是弱断言：selftest 被掏空成一个空函数也照样绿。这里同时锁覆盖标签
        与检查数下限（当前 35，下限取 30 避免每加一条夹具就改测试）。
        """
        result = run_checker("--selftest")
        self.assertEqual(
            result.returncode,
            0,
            f"--selftest 必须 rc=0： rc={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}",
        )
        self.assertIn("selftest:", result.stdout)
        self.assertIn(
            "coverage: section-header-fallback, tag-typing, bad-string-offset, cli-contract",
            result.stdout,
            f"selftest 覆盖标签必须覆盖解析器三个已知坑 + CLI 契约：{result.stdout!r}",
        )
        match = re.search(r"selftest: (\d+) check\(s\)", result.stdout)
        self.assertIsNotNone(match, f"selftest 必须报检查数：{result.stdout!r}")
        assert match is not None  # for type checkers / 上一行已断言
        self.assertGreaterEqual(
            int(match.group(1)),
            30,
            f"selftest 检查数异常偏少（疑似被掏空）：{result.stdout!r}",
        )

    def test_selftest_works_from_foreign_cwd(self) -> None:
        """selftest 只碰临时目录，仓库外 cwd 下也必须绿（不依赖真实仓库内容）。"""
        result = run_checker("--selftest", cwd=Path(self._tmp.name))
        self.assertEqual(result.returncode, 0, f"仓库外 cwd 下 --selftest 必须绿：{result!r}")

    def test_default_root_smoke_has_no_traceback(self) -> None:
        """默认根（脚本自身 parents[1]）可执行：产物齐全时判红/绿都行，但绝不能崩溃。

        注意不锁定默认根的判定结果：本测试机可能还没有按 #765 重建产物，真实仓库此刻
        判红是守卫的正确行为；这里只锁「无参数形态不会 traceback、有输出、退出码合法」。
        """
        result = run_checker("--check")
        self.assertIn(result.returncode, (0, 1), f"默认根 --check 退出码非法：{result!r}")
        self.assertNotIn("Traceback", result.stderr)
        self.assertTrue((result.stdout + result.stderr).strip() != "")

    def test_checker_uses_no_external_tools(self) -> None:
        """AC：纯 Python 解析，禁止依赖外部命令或子进程。

        判据用 AST 而不是源码 token 扫描：注释/文档里提到 `readelf` 本就不该假红（说明文字
        需要引用这些工具名），真正的风险是 import 了 subprocess/os 或动态执行代码。import
        白名单只放 ELF 解析用到的标准库模块——实现若改走子进程方案，import 侧必然新增模块。
        """
        source = CHECKER.read_text(encoding="utf-8")
        tree = ast.parse(source, filename=str(CHECKER))
        imported: set[str] = set()
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                imported.update(alias.name.split(".")[0] for alias in node.names)
            elif isinstance(node, ast.ImportFrom):
                if node.level != 0 or node.module is None:
                    imported.add("<relative-import>")
                else:
                    imported.add(node.module.split(".")[0])
        allowed = {
            "__future__",
            "argparse",
            "contextlib",
            "dataclasses",
            "io",
            "pathlib",
            "struct",
            "sys",
            "tempfile",
            "typing",
        }
        self.assertEqual(
            sorted(imported - allowed),
            [],
            f"checker 只能 import ELF 解析所需的标准库模块（实际 import {sorted(imported)}）——"
            "不得依赖 subprocess / os 或任何外部命令",
        )
        dynamic = sorted(
            {
                node.id
                for node in ast.walk(tree)
                if isinstance(node, ast.Name)
                and node.id in {"__import__", "eval", "exec", "compile"}
            }
        )
        self.assertEqual(dynamic, [], f"checker 不得动态导入/执行代码：{dynamic}")

    def test_all_targets_are_checked(self) -> None:
        """四个目标必须都被真正检查：每个目标各注入一条违例 → 四行违例（防只查第一个）。"""
        for name in TARGET_NAMES:
            self.overwrite(name, make_elf(needed=("/abs/libx.so",)))
        result = self.check_root()
        self.assertEqual(
            result.returncode, 1, f"全部目标全坏必须 rc=1：{result!r}"
        )
        for name in TARGET_NAMES:
            self.assertIsNotNone(
                re.search(rf"^{re.escape(name)}: ", result.stderr, re.MULTILINE),
                f"stderr 必须逐目标报违例（缺 {name}）：{result.stderr!r}",
            )
        self.assertIn(f"FAIL: {len(TARGET_NAMES)} violation(s)", result.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
