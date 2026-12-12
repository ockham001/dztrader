#!/usr/bin/env python3
"""check_elf_dynamic.py — 校验 Linux 生产二进制的 ELF 动态段形态（#765）

## 为什么需要

Linux 私有厂商库（CTP / openctp TTS）的 `.so` 没有 SONAME。链接器曾把**绝对路径**写进
`DT_NEEDED`，于是 `$ORIGIN` 的 RPATH 形同虚设：构建绿、单测绿，换一台机器或部署到别的目录
才加载失败。三条断言把正确的加载形态钉死：

1. `DT_NEEDED` 的每个条目都是**裸文件名**（不含 `/`）；
2. `DT_RPATH` **存在**，且条目中含 `$ORIGIN`。整条动态段只应有一个 RPATH，值按 `:` / `;`
   分隔成条目列表。**本校验器只覆盖构建树产物**（`build/linux/x86_64/Release`）：其 RPATH 除
   `$ORIGIN` 外允许 CMake/conan 自动追加的构建期绝对路径，不判失败。**安装树产物的精确取值
   （应恰为 `$ORIGIN`）不在本校验器范围**——preflight 跑在构建之前，install/ 可能缺失或陈旧；
   目前由发版验证人工 `readelf` 取证，尚无机械守卫（后续票可加 install 模式）。
3. `DT_RUNPATH` **不存在**。RUNPATH 会被 `LD_LIBRARY_PATH` 覆盖、RPATH 不会（ADR 0081 决策 4）。

## 解析方式：纯标准库、无外部命令

只读文件字节，用 `struct` 解析 ELF64 little-endian：

- ELF header → 优先 `PT_DYNAMIC`（程序头）定位动态段；`DT_STRTAB` / `DT_STRSZ` 给出的虚拟地址
  经 `PT_LOAD` 换算成文件偏移；
- 没有 `PT_DYNAMIC` 时回退**节头**路径：`SHT_DYNAMIC` 的 `sh_offset` / `sh_size` 是动态段，
  `sh_link` 是字符串表的**节头表索引**（不是过滤后列表下标）；
- 只解析 NEEDED / SONAME / RPATH / RUNPATH 四类字符串 tag（value = 字符串表偏移），其余 tag
  一律按数值对待；任何截断 / 越界 / 非法偏移都抛受控的 `ElfFormatError`，CLI 转成违例。

`--selftest` 在 `tempfile.TemporaryDirectory()` 里从零合成 ELF64 字节，逐条证明三个已知坑
（节头索引语义、字符串 tag 类型、越界偏移的受控失败），并用 `--check --root <tmp>` 驱动真实 CLI
路径验证正/反夹具；不碰工作区，任意 cwd 可跑。

## 用法

  python3 scripts/check_elf_dynamic.py --check                # 校验默认 repo 根
  python3 scripts/check_elf_dynamic.py --check --root <dir>   # 覆盖 repo 根
  python3 scripts/check_elf_dynamic.py --selftest             # 临时目录自测，不碰工作区

`--root` 覆盖的是 **repo 根**（不是 build 根）；产物根 = `<root>/build/linux/x86_64/Release`。

成功时 stdout 每个目标一行摘要 + 末行 `OK: 4 ELF artifact(s) match (...)`；失败时每条违例一行
到 stderr，末行 `FAIL: N violation(s) in <artifacts>`。构建产物缺失（preflight 跑在构建之前 /
非 Linux 平台）时 stderr 一行
`warning: build artifacts not ready, skipping ELF dynamic checks | <detail>`，退出码 0。

产物**陈旧**（当前工作区没重建、还是旧形态）时判红而不是跳过：fail-closed 是有意选择——旧形态
（绝对路径 NEEDED）正是本守卫要拦的东西，`./scripts/gate.sh build` 后重跑即恢复。

退出码: 0=通过（含产物缺失跳过）, 1=有违例 / selftest 失败, 2=参数或环境错误（如 --root 不存在）。
"""

from __future__ import annotations

import argparse
import contextlib
import io
import struct
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

REPO_ROOT = Path(__file__).resolve().parents[1]

# 产物根（相对 repo 根）。CI preflight 跑在构建之前，目录不存在时走 warning 跳过路径。
ARTIFACTS_REL = Path("build") / "linux" / "x86_64" / "Release"

# 目标清单：`--check` 的期望侧唯一真相源。unittest 里另存一份独立硬编码的期望（刻意不复用——
# 实现与期望一起写错时仍能判红），新增目标时**两处都要加**。新增目标（如产物在子目录的
# dztd_ctp_tts）在本常量里只加一行（显示名, 相对产物根路径）。
TARGETS: tuple[tuple[str, str], ...] = (
    ("dzmd_ctp", "dzmd_ctp"),
    ("dztd_ctp", "dztd_ctp"),
    ("dz_live_cli", "dz_live_cli"),
    # #766：openctp TTS 兼容柜台网关，产物住子目录（ADR 0081 决策 5）。
    ("dztd_ctp_tts", "dztd_ctp_tts/dztd_ctp_tts"),
    # #819：掘金数据提供商工具，产物住子目录（GM SDK 伴生库与 CTP 同名不同源）；
    # `$ORIGIN` RPATH 用来命中随包分发的 libgm3-c.so。
    ("dzdp_gm", "dzdp_gm/dzdp_gm"),
)

# ---- ELF64 常量（只列解析需要的；数值取自 Elf64 规范） ----------------------
ELF_MAGIC = b"\x7fELF"
ELFCLASS64 = 2
ELFDATA2LSB = 1

PT_LOAD = 1
PT_DYNAMIC = 2

SHT_STRTAB = 3
SHT_DYNAMIC = 6

DT_NULL = 0
DT_NEEDED = 1
DT_STRTAB = 5
DT_STRSZ = 10
DT_SONAME = 14
DT_RPATH = 15
DT_RUNPATH = 29

# 只有这四类 tag 的 d_val 是字符串表偏移；其余 tag（DT_FLAGS/DT_STRSZ 等）是数值。
STRING_TAGS = frozenset((DT_NEEDED, DT_SONAME, DT_RPATH, DT_RUNPATH))
SEARCH_PATH_SEPARATOR = ":"
SEARCH_PATH_ALTERNATE = ";"

ELF_HEADER = struct.Struct("<16sHHIQQQIHHHHHH")  # Elf64_Ehdr（64 字节）
PROGRAM_HEADER = struct.Struct("<IIQQQQQQ")  # Elf64_Phdr（56 字节）
SECTION_HEADER = struct.Struct("<IIQQQQIIQQ")  # Elf64_Shdr（64 字节）
DYNAMIC_ENTRY = struct.Struct("<qQ")  # Elf64_Dyn（16 字节）


class ElfFormatError(ValueError):
    """ELF 字节流不合法 / 截断 / 偏移越界：受控异常，由 CLI 转成违例（退出码 1）。"""


@dataclass(frozen=True)
class DynamicInfo:
    """动态段里本校验关心的四类信息（条目顺序 = 动态段中出现的顺序）。"""

    needed: tuple[str, ...]
    soname: str | None
    rpath: tuple[str, ...]
    runpath: tuple[str, ...]


@dataclass(frozen=True)
class _ProgramHeader:
    p_type: int
    p_offset: int
    p_vaddr: int
    p_filesz: int


@dataclass(frozen=True)
class _SectionHeader:
    sh_type: int
    sh_offset: int
    sh_size: int
    sh_link: int


@dataclass(frozen=True)
class _DynamicSpan:
    # strtab_section 为 None = 程序头路径（字符串表地址来自 DT_STRTAB/DT_STRSZ）；
    # 否则是节头路径下 SHT_DYNAMIC.sh_link 指向的字符串表节头索引。
    offset: int
    size: int
    strtab_section: int | None


# ---- ELF 解析（纯字节，不依赖外部工具） -------------------------------------


def _checked_span(data: bytes, offset: int, size: int, what: str) -> None:
    if offset < 0 or size < 0 or offset + size > len(data):
        raise ElfFormatError(
            f"{what} is outside the file: offset={offset} size={size} file_size={len(data)}"
        )


def _read_program_headers(
    data: bytes, offset: int, entry_size: int, count: int
) -> tuple[_ProgramHeader, ...]:
    if count == 0:
        return ()
    if entry_size < PROGRAM_HEADER.size:
        raise ElfFormatError(
            f"invalid e_phentsize={entry_size} (expected at least {PROGRAM_HEADER.size})"
        )
    _checked_span(data, offset, entry_size * count, "program header table")
    headers: list[_ProgramHeader] = []
    for index in range(count):
        (
            p_type,
            _p_flags,
            p_offset,
            p_vaddr,
            _p_paddr,
            p_filesz,
            _p_memsz,
            _p_align,
        ) = PROGRAM_HEADER.unpack_from(data, offset + index * entry_size)
        headers.append(_ProgramHeader(p_type, p_offset, p_vaddr, p_filesz))
    return tuple(headers)


def _read_section_headers(
    data: bytes, offset: int, entry_size: int, count: int
) -> tuple[_SectionHeader, ...]:
    if count == 0:
        return ()
    if entry_size < SECTION_HEADER.size:
        raise ElfFormatError(
            f"invalid e_shentsize={entry_size} (expected at least {SECTION_HEADER.size})"
        )
    _checked_span(data, offset, entry_size * count, "section header table")
    headers: list[_SectionHeader] = []
    for index in range(count):
        (
            _sh_name,
            sh_type,
            _sh_flags,
            _sh_addr,
            sh_offset,
            sh_size,
            sh_link,
            _sh_info,
            _sh_addralign,
            _sh_entsize,
        ) = SECTION_HEADER.unpack_from(data, offset + index * entry_size)
        headers.append(_SectionHeader(sh_type, sh_offset, sh_size, sh_link))
    return tuple(headers)


def _locate_dynamic(
    data: bytes,
    program_headers: tuple[_ProgramHeader, ...],
    section_headers: tuple[_SectionHeader, ...],
) -> _DynamicSpan:
    """优先 PT_DYNAMIC；没有时回退 SHT_DYNAMIC（节头路径用 sh_link 找字符串表）。"""
    for header in program_headers:
        if header.p_type != PT_DYNAMIC:
            continue
        if header.p_filesz == 0:
            raise ElfFormatError("PT_DYNAMIC segment is empty")
        return _DynamicSpan(header.p_offset, header.p_filesz, None)
    for index, header in enumerate(section_headers):
        if header.sh_type != SHT_DYNAMIC:
            continue
        if header.sh_size == 0:
            raise ElfFormatError(f"SHT_DYNAMIC section #{index} is empty")
        return _DynamicSpan(header.sh_offset, header.sh_size, header.sh_link)
    raise ElfFormatError("no PT_DYNAMIC segment and no SHT_DYNAMIC section")


def _read_dynamic_entries(data: bytes, span: _DynamicSpan) -> list[tuple[int, int]]:
    if span.size < DYNAMIC_ENTRY.size:
        raise ElfFormatError(f"dynamic segment is too small: {span.size} byte(s)")
    _checked_span(data, span.offset, span.size, "dynamic segment")
    entries: list[tuple[int, int]] = []
    end = span.offset + span.size - DYNAMIC_ENTRY.size
    for position in range(span.offset, end + 1, DYNAMIC_ENTRY.size):
        tag, value = DYNAMIC_ENTRY.unpack_from(data, position)
        if tag == DT_NULL:
            return entries
        entries.append((tag, value))
    raise ElfFormatError("dynamic segment has no DT_NULL terminator")


def _map_vaddr_to_offset(vaddr: int, program_headers: tuple[_ProgramHeader, ...]) -> int:
    for header in program_headers:
        if header.p_type != PT_LOAD or header.p_filesz == 0:
            continue
        if header.p_vaddr <= vaddr < header.p_vaddr + header.p_filesz:
            return header.p_offset + (vaddr - header.p_vaddr)
    raise ElfFormatError(f"virtual address 0x{vaddr:x} is not covered by any PT_LOAD segment")


def _resolve_string_table(
    data: bytes,
    span: _DynamicSpan,
    entries: list[tuple[int, int]],
    program_headers: tuple[_ProgramHeader, ...],
    section_headers: tuple[_SectionHeader, ...],
) -> bytes:
    """定位动态字符串表并返回其字节。"""
    if span.strtab_section is not None:
        # 节头回退路径：sh_link 是节头表索引（第 0 项是 SHT_NULL，不是字符串表）。
        index = span.strtab_section
        if index <= 0 or index >= len(section_headers):
            raise ElfFormatError(
                f"SHT_DYNAMIC sh_link={index} is not a valid string table section index"
            )
        header = section_headers[index]
        if header.sh_type != SHT_STRTAB:
            raise ElfFormatError(
                f"SHT_DYNAMIC sh_link={index} points to section type {header.sh_type}, "
                f"expected SHT_STRTAB ({SHT_STRTAB})"
            )
        _checked_span(data, header.sh_offset, header.sh_size, "dynamic string table")
        return data[header.sh_offset : header.sh_offset + header.sh_size]

    strtab_address: int | None = None
    strtab_size: int | None = None
    for tag, value in entries:
        if tag == DT_STRTAB:
            strtab_address = value
        elif tag == DT_STRSZ:
            strtab_size = value
    if strtab_address is None:
        raise ElfFormatError("dynamic segment lacks DT_STRTAB but contains string tags")
    if strtab_size is None:
        raise ElfFormatError("dynamic segment lacks DT_STRSZ but contains string tags")
    strtab_offset = _map_vaddr_to_offset(strtab_address, program_headers)
    _checked_span(data, strtab_offset, strtab_size, "dynamic string table")
    return data[strtab_offset : strtab_offset + strtab_size]


def _read_string(strtab: bytes, offset: int, tag_name: str) -> str:
    """按字符串表偏移取 NUL 结尾字符串；越界 / 未终止都是受控错误（不是 IndexError）。"""
    if offset >= len(strtab):
        raise ElfFormatError(
            f"{tag_name} string offset {offset} is outside the dynamic string table "
            f"(size {len(strtab)})"
        )
    end = strtab.find(b"\x00", offset)
    if end < 0:
        raise ElfFormatError(f"{tag_name} string at offset {offset} is not NUL-terminated")
    return strtab[offset:end].decode("utf-8", "replace")


def _split_search_path(value: str) -> tuple[str, ...]:
    normalized = value.replace(SEARCH_PATH_ALTERNATE, SEARCH_PATH_SEPARATOR)
    return tuple(part for part in normalized.split(SEARCH_PATH_SEPARATOR) if part)


def parse_elf_dynamic(data: bytes) -> DynamicInfo:
    """解析 ELF64 little-endian 的动态段。

    任何不合法输入（非 ELF / 截断 / 偏移越界 / 缺失字符串表）都抛 `ElfFormatError`，
    调用方负责转成可读违例；本函数不做任何 IO。
    """
    if len(data) < ELF_HEADER.size:
        raise ElfFormatError(f"file is too small for an ELF64 header ({len(data)} byte(s))")
    (
        ident,
        _e_type,
        _e_machine,
        _e_version,
        _e_entry,
        e_phoff,
        e_shoff,
        _e_flags,
        _e_ehsize,
        e_phentsize,
        e_phnum,
        e_shentsize,
        e_shnum,
        _e_shstrndx,
    ) = ELF_HEADER.unpack_from(data, 0)
    if ident[:4] != ELF_MAGIC:
        raise ElfFormatError("not an ELF file: bad magic")
    if ident[4] != ELFCLASS64:
        raise ElfFormatError(
            f"unsupported ELF class {ident[4]} (expected {ELFCLASS64} = 64-bit)"
        )
    if ident[5] != ELFDATA2LSB:
        raise ElfFormatError(
            f"unsupported ELF data encoding {ident[5]} (expected {ELFDATA2LSB} = little-endian)"
        )

    program_headers = _read_program_headers(data, e_phoff, e_phentsize, e_phnum)
    section_headers = _read_section_headers(data, e_shoff, e_shentsize, e_shnum)
    span = _locate_dynamic(data, program_headers, section_headers)
    entries = _read_dynamic_entries(data, span)

    strtab = b""
    if any(tag in STRING_TAGS for tag, _value in entries):
        strtab = _resolve_string_table(
            data, span, entries, program_headers, section_headers
        )

    needed: list[str] = []
    rpath: list[str] = []
    runpath: list[str] = []
    soname: str | None = None
    for tag, value in entries:
        if tag == DT_NEEDED:
            needed.append(_read_string(strtab, value, "DT_NEEDED"))
        elif tag == DT_SONAME:
            if soname is None:
                soname = _read_string(strtab, value, "DT_SONAME")
        elif tag == DT_RPATH:
            rpath.extend(_split_search_path(_read_string(strtab, value, "DT_RPATH")))
        elif tag == DT_RUNPATH:
            runpath.extend(_split_search_path(_read_string(strtab, value, "DT_RUNPATH")))
    return DynamicInfo(tuple(needed), soname, tuple(rpath), tuple(runpath))


# ---- 三条断言（issue #765；只做这三条） -------------------------------------


@dataclass(frozen=True)
class Violation:
    """一条违例：目标名 + 英文消息（tag 名保持大写，其余按仓库日志文本约定小写开头）。"""

    target: str
    message: str

    def render(self) -> str:
        return f"{self.target}: {self.message}"


def _render_list(items: tuple[str, ...]) -> str:
    return "[" + " ".join(items) + "]"


def check_dynamic(name: str, info: DynamicInfo) -> list[Violation]:
    """按三条断言检查一个 ELF 的动态段，返回全部违例。"""
    violations: list[Violation] = []
    for entry in info.needed:
        if "/" in entry:
            violations.append(
                Violation(name, f"DT_NEEDED entry is not a bare filename: {entry}")
            )
    if not info.rpath:
        violations.append(
            Violation(
                name,
                "missing DT_RPATH (required so $ORIGIN resolves vendored libraries)",
            )
        )
    elif not any("$ORIGIN" in entry for entry in info.rpath):
        violations.append(
            Violation(name, f"DT_RPATH has no $ORIGIN entry: {_render_list(info.rpath)}")
        )
    if info.runpath:
        violations.append(
            Violation(name, f"unexpected DT_RUNPATH: {_render_list(info.runpath)}")
        )
    return violations


# ---- 产物定位与 CLI 主流程 -------------------------------------------------


def display_path(path: Path) -> str:
    """展示用路径：仓库内给相对路径，仓库外给绝对路径。"""
    try:
        return path.relative_to(REPO_ROOT).as_posix()
    except ValueError:
        return path.as_posix()


def artifacts_root_for(repo_root: Path) -> Path:
    return repo_root / ARTIFACTS_REL


def missing_artifacts_detail(artifacts_root: Path) -> str | None:
    """产物缺失时返回跳过原因；齐全时返回 None。"""
    if not artifacts_root.is_dir():
        return f"artifacts directory not found: {display_path(artifacts_root)}"
    missing = [
        relative
        for _name, relative in TARGETS
        if not (artifacts_root / relative).is_file()
    ]
    if missing:
        return "missing artifact(s): " + ", ".join(missing)
    return None


def read_dynamic_info(path: Path) -> tuple[DynamicInfo | None, list[str]]:
    """读并解析一个产物；返回 (info, 错误消息)。坏文件转成可读消息而不是崩溃。"""
    try:
        data = path.read_bytes()
    except OSError as exc:
        return None, [f"cannot read ELF artifact: {exc}"]
    try:
        return parse_elf_dynamic(data), []
    except ElfFormatError as exc:
        return None, [f"invalid ELF dynamic section: {exc}"]


def run_check(repo_root: Path) -> int:
    artifacts_root = artifacts_root_for(repo_root)
    detail = missing_artifacts_detail(artifacts_root)
    if detail is not None:
        print(
            f"warning: build artifacts not ready, skipping ELF dynamic checks | {detail}",
            file=sys.stderr,
        )
        return 0

    violations: list[Violation] = []
    summaries: list[str] = []
    for name, relative in TARGETS:
        info, problems = read_dynamic_info(artifacts_root / relative)
        if info is None:
            violations.extend(Violation(name, problem) for problem in problems)
            continue
        violations.extend(check_dynamic(name, info))
        summaries.append(
            f"{name}: NEEDED={_render_list(info.needed)} "
            f"RPATH={_render_list(info.rpath)} RUNPATH={_render_list(info.runpath)}"
        )

    for violation in violations:
        print(violation.render(), file=sys.stderr)
    if violations:
        print(
            f"FAIL: {len(violations)} violation(s) in {display_path(artifacts_root)}",
            file=sys.stderr,
        )
        return 1
    for line in summaries:
        print(line)
    print(
        f"OK: {len(TARGETS)} ELF artifact(s) match "
        "(bare NEEDED names, DT_RPATH with $ORIGIN, no DT_RUNPATH)"
    )
    return 0


# ---- selftest：合成 ELF64 夹具证明解析器的三个已知坑 ------------------------
#
# 夹具全部在临时目录里从零拼字节，不依赖真实仓库内容。每个合成器都只写「结构合法」的
# ELF64：ELF header +（可选 program headers）+ section headers + 字符串表 + 动态段。

_ELF_BASE_VADDR = 0x400000

# 合成器用的 ELF 字段（解析器不依赖 e_type/e_machine，这里只为形状合法）。
_FIXTURE_ET_EXEC = 2
_FIXTURE_EM_X86_64 = 62
_FIXTURE_EV_CURRENT = 1
_FIXTURE_DT_FLAGS = 30

# 坑 1 判别夹具的节头顺序：0=NULL、1=PROGBITS(无关非 NULL 节)、2=STRTAB(.dynstr)、3=DYNAMIC。
# .dynstr 的真实节头索引是 2，但它在「非 NULL 节列表」里的位置是 1；SHT_DYNAMIC.sh_link
# 必须写真实索引 2。按过滤后列表下标实现的解析器会取到第 2 个非 NULL 节（动态段自己），
# 从而读到错误字符串/越界 —— 这条夹具因此能区分两种实现。
_SECTION_FALLBACK_STRTAB_INDEX = 2
_SECTION_FALLBACK_TYPES = (0, 1, 3, 6)  # SHT_NULL, SHT_PROGBITS, SHT_STRTAB, SHT_DYNAMIC

SELFTEST_COVERAGE = (
    "section-header-fallback, tag-typing, bad-string-offset, cli-contract"
)


class _SelftestReport:
    """--selftest 的检查累加器：逐条记录，失败即 rc=1，绝不让 traceback 逃出去。"""

    def __init__(self) -> None:
        self.checks = 0
        self.failures: list[str] = []

    def check(self, condition: bool, message: str) -> None:
        self.checks += 1
        if not condition:
            self.failures.append(message)


def _align8(value: int) -> int:
    return (value + 7) // 8 * 8


def _fixture_ident() -> bytes:
    return (
        ELF_MAGIC
        + bytes((ELFCLASS64, ELFDATA2LSB, _FIXTURE_EV_CURRENT))
        + b"\x00" * 9
    )


def _pack_fixture_header(*, phoff: int, phnum: int, shoff: int, shnum: int) -> bytes:
    return ELF_HEADER.pack(
        _fixture_ident(),
        _FIXTURE_ET_EXEC,
        _FIXTURE_EM_X86_64,
        _FIXTURE_EV_CURRENT,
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


def _fixture_string_table(*values: str) -> tuple[bytes, dict[str, int]]:
    blob = bytearray(b"\x00")
    offsets: dict[str, int] = {}
    for value in values:
        if value in offsets:
            continue
        offsets[value] = len(blob)
        blob += value.encode("utf-8") + b"\x00"
    return bytes(blob), offsets


def _build_program_header_fixture(
    strtab: bytes, tag_factory: Callable[[int, int], list[tuple[int, int]]]
) -> bytes:
    """带 PT_LOAD + PT_DYNAMIC 的合成 ELF64（无节头，强制走程序头路径）。"""
    strtab_offset = ELF_HEADER.size + 2 * PROGRAM_HEADER.size
    strtab_vaddr = _ELF_BASE_VADDR + strtab_offset
    tags = list(tag_factory(strtab_vaddr, len(strtab)))
    dynamic_offset = _align8(strtab_offset + len(strtab))
    dynamic_size = (len(tags) + 1) * DYNAMIC_ENTRY.size
    file_size = dynamic_offset + dynamic_size

    blob = bytearray(_pack_fixture_header(phoff=ELF_HEADER.size, phnum=2, shoff=0, shnum=0))
    blob += PROGRAM_HEADER.pack(
        PT_LOAD, 4, 0, _ELF_BASE_VADDR, _ELF_BASE_VADDR, file_size, file_size, 0x1000
    )
    blob += PROGRAM_HEADER.pack(
        PT_DYNAMIC,
        4,
        dynamic_offset,
        _ELF_BASE_VADDR + dynamic_offset,
        _ELF_BASE_VADDR + dynamic_offset,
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


def _build_section_header_fixture(strtab: bytes, tags: list[tuple[int, int]]) -> bytes:
    """**无 PT_DYNAMIC** 的合成 ELF64：只能靠节头 + SHT_DYNAMIC.sh_link 找动态字符串表。"""
    junk = b"junk-section-payload"
    junk_offset = ELF_HEADER.size
    strtab_offset = _align8(junk_offset + len(junk))
    dynamic_offset = _align8(strtab_offset + len(strtab))
    dynamic_size = (len(tags) + 1) * DYNAMIC_ENTRY.size
    section_offset = _align8(dynamic_offset + dynamic_size)
    sections = [
        (0, 0, 0, 0, 0, 0, 0, 0, 0, 0),  # SHT_NULL
        (0, 1, 0, 0, junk_offset, len(junk), 0, 0, 1, 0),  # SHT_PROGBITS（无关非 NULL 节）
        (0, SHT_STRTAB, 0, 0, strtab_offset, len(strtab), 0, 0, 1, 0),  # .dynstr
        (
            0,
            SHT_DYNAMIC,
            0,
            0,
            dynamic_offset,
            dynamic_size,
            _SECTION_FALLBACK_STRTAB_INDEX,
            0,
            8,
            DYNAMIC_ENTRY.size,
        ),
    ]
    file_size = section_offset + len(sections) * SECTION_HEADER.size

    blob = bytearray(
        _pack_fixture_header(phoff=0, phnum=0, shoff=section_offset, shnum=len(sections))
    )
    blob += junk
    blob += b"\x00" * (strtab_offset - len(blob))
    blob += strtab
    blob += b"\x00" * (dynamic_offset - len(blob))
    for tag, value in tags:
        blob += DYNAMIC_ENTRY.pack(tag, value)
    blob += DYNAMIC_ENTRY.pack(DT_NULL, 0)
    blob += b"\x00" * (section_offset - len(blob))
    for section in sections:
        blob += SECTION_HEADER.pack(*section)
    assert len(blob) == file_size
    return bytes(blob)


def _fixture_elf(
    needed: tuple[str, ...],
    rpath: tuple[str, ...] | None,
    runpath: tuple[str, ...] | None = None,
) -> bytes:
    """按需生成程序头路径的 ELF（合法基线 / 绝对 NEEDED / 无 RPATH / 有 RUNPATH）。"""
    values: list[str] = list(needed)
    if rpath is not None:
        values.append(SEARCH_PATH_SEPARATOR.join(rpath))
    if runpath is not None:
        values.append(SEARCH_PATH_SEPARATOR.join(runpath))
    strtab, offsets = _fixture_string_table(*values)

    def factory(strtab_vaddr: int, strtab_size: int) -> list[tuple[int, int]]:
        tags: list[tuple[int, int]] = [(DT_STRTAB, strtab_vaddr), (DT_STRSZ, strtab_size)]
        tags.extend((DT_NEEDED, offsets[name]) for name in needed)
        if rpath is not None:
            tags.append((DT_RPATH, offsets[SEARCH_PATH_SEPARATOR.join(rpath)]))
        if runpath is not None:
            tags.append((DT_RUNPATH, offsets[SEARCH_PATH_SEPARATOR.join(runpath)]))
        return tags

    return _build_program_header_fixture(strtab, factory)


def _valid_fixture_elf() -> bytes:
    return _fixture_elf(("libthosttraderapi_se.so", "libstdc++.so.6"), ("$ORIGIN",))


def _out_of_range_fixture() -> bytes:
    """形态合法、但 DT_NEEDED 的字符串偏移 >= DT_STRSZ 的 ELF（坑 3 夹具）。"""
    strtab, _offsets = _fixture_string_table("libneeded.so")

    def factory(strtab_vaddr: int, strtab_size: int) -> list[tuple[int, int]]:
        return [
            (DT_STRTAB, strtab_vaddr),
            (DT_STRSZ, strtab_size),
            (DT_NEEDED, strtab_size + 1),
        ]

    return _build_program_header_fixture(strtab, factory)


def _expect_elf_format_error(report: _SelftestReport, data: bytes, label: str) -> None:
    try:
        info = parse_elf_dynamic(data)
    except ElfFormatError:
        report.check(True, "")
    except Exception as exc:  # noqa: BLE001 - 受控异常之外的泄漏要报成失败而不是 traceback
        report.check(
            False,
            f"{label}: leaked {type(exc).__name__} instead of ElfFormatError: {exc}",
        )
    else:
        report.check(False, f"{label}: expected ElfFormatError, got {info!r}")


def _selftest_parser_quirks(report: _SelftestReport) -> None:
    # ---- 坑 1：sh_link 是节头表索引，不是「非 NULL 节列表」下标 -----------------
    # 先证明夹具本身有判别力：.dynstr 的真实节索引必须 != 它在非 NULL 节列表中的位置。
    non_null_indices = [
        index
        for index, section_type in enumerate(_SECTION_FALLBACK_TYPES)
        if section_type != 0
    ]
    report.check(
        non_null_indices.index(_SECTION_FALLBACK_STRTAB_INDEX)
        != _SECTION_FALLBACK_STRTAB_INDEX,
        "selftest fixture is not discriminating: .dynstr section index equals "
        "its filtered-list position",
    )
    strtab, offsets = _fixture_string_table("libneeded.so", "$ORIGIN")
    section_tags = [
        (DT_NEEDED, offsets["libneeded.so"]),
        (DT_RPATH, offsets["$ORIGIN"]),
    ]
    section_elf = _build_section_header_fixture(strtab, section_tags)
    try:
        info = parse_elf_dynamic(section_elf)
    except ElfFormatError as exc:
        report.check(False, f"section-header fallback rejected a valid fixture: {exc}")
    except Exception as exc:  # noqa: BLE001
        report.check(
            False, f"section-header fallback leaked {type(exc).__name__}: {exc}"
        )
    else:
        report.check(
            info.needed == ("libneeded.so",),
            f"section-header fallback parsed wrong NEEDED: {info.needed!r}",
        )
        report.check(
            info.rpath == ("$ORIGIN",),
            f"section-header fallback parsed wrong RPATH: {info.rpath!r}",
        )

    # ---- 坑 2：只有字符串型 tag 的 value 是 strtab 偏移 -------------------------
    # 动态段里放数值型 tag DT_FLAGS，其 value 恰好等于 strtab 内合法字符串的偏移；
    # 若实现把所有 tag 都当字符串取，就会多出假条目（libhidden.so）。
    strtab, offsets = _fixture_string_table(
        "libneeded.so", "$ORIGIN", "libhidden.so"
    )

    def numeric_tag_factory(strtab_vaddr: int, strtab_size: int) -> list[tuple[int, int]]:
        return [
            (DT_STRTAB, strtab_vaddr),
            (DT_STRSZ, strtab_size),
            (DT_NEEDED, offsets["libneeded.so"]),
            (_FIXTURE_DT_FLAGS, offsets["libhidden.so"]),
            (DT_RPATH, offsets["$ORIGIN"]),
        ]

    typed_elf = _build_program_header_fixture(strtab, numeric_tag_factory)
    try:
        info = parse_elf_dynamic(typed_elf)
    except ElfFormatError as exc:
        report.check(False, f"numeric tag fixture rejected: {exc}")
    except Exception as exc:  # noqa: BLE001
        report.check(False, f"numeric tag fixture leaked {type(exc).__name__}: {exc}")
    else:
        report.check(
            info.needed == ("libneeded.so",),
            f"numeric tag was treated as a NEEDED string: {info.needed!r}",
        )
        report.check(
            info.rpath == ("$ORIGIN",),
            f"numeric tag was treated as an RPATH string: {info.rpath!r}",
        )
        leaked = info.needed + info.rpath + info.runpath
        report.check(
            "libhidden.so" not in leaked,
            f"numeric tag value leaked into string tags: {leaked!r}",
        )

    # ---- 坑 3：字符串型 tag 偏移越界 / 字符串表缺失必须受控失败 ---------------
    # 动态段里放一个 DT_NEEDED，其偏移 >= DT_STRSZ：实现若直接切片会静默得到空串而不是报错。
    _expect_elf_format_error(
        report,
        _out_of_range_fixture(),
        "DT_NEEDED offset >= DT_STRSZ",
    )

    def missing_strtab_factory(_strtab_vaddr: int, _strtab_size: int) -> list[tuple[int, int]]:
        return [(DT_NEEDED, 0)]

    _expect_elf_format_error(
        report,
        _build_program_header_fixture(b"", missing_strtab_factory),
        "DT_NEEDED without DT_STRTAB",
    )


def _run_check_cli(repo_root: Path) -> tuple[int, str, str]:
    """在当前进程内跑真实 `--check` 入口（argparse + run_check），捕获输出。

    selftest 规定不许起子进程，因此这里调用的是 CLI 的同一个 `main()`，
    等价于 `python3 scripts/check_elf_dynamic.py --check --root <repo_root>`。
    """
    stdout = io.StringIO()
    stderr = io.StringIO()
    with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
        returncode = main(["--check", "--root", str(repo_root)])
    return returncode, stdout.getvalue(), stderr.getvalue()


@dataclass(frozen=True)
class _CliSelftestCase:
    name: str
    create_artifacts: bool
    expected_returncode: int
    expected_stdout: tuple[str, ...]
    expected_stderr: tuple[str, ...]
    overrides: tuple[tuple[str, bytes], ...] = ()


def _cli_selftest_cases() -> tuple[_CliSelftestCase, ...]:
    names = [name for name, _relative in TARGETS]
    target_count = len(TARGETS)
    ok_line = f"OK: {target_count} ELF artifact(s) match"
    return (
        _CliSelftestCase(
            name="clean artifacts",
            create_artifacts=True,
            expected_returncode=0,
            expected_stdout=tuple(names) + ("$ORIGIN", ok_line),
            expected_stderr=(),
        ),
        _CliSelftestCase(
            name="absolute NEEDED path",
            create_artifacts=True,
            expected_returncode=1,
            expected_stdout=(),
            expected_stderr=(
                "DT_NEEDED entry is not a bare filename",
                "FAIL: 1 violation(s)",
            ),
            overrides=(
                (
                    names[0],
                    _fixture_elf(("/opt/vendor/libthosttraderapi_se.so",), ("$ORIGIN",)),
                ),
            ),
        ),
        _CliSelftestCase(
            name="missing DT_RPATH",
            create_artifacts=True,
            expected_returncode=1,
            expected_stdout=(),
            expected_stderr=("missing DT_RPATH", "FAIL: 1 violation(s)"),
            overrides=((names[1], _fixture_elf(("libthosttraderapi_se.so",), None)),),
        ),
        _CliSelftestCase(
            name="DT_RUNPATH instead of DT_RPATH",
            create_artifacts=True,
            expected_returncode=1,
            expected_stdout=(),
            expected_stderr=("unexpected DT_RUNPATH", "FAIL: 2 violation(s)"),
            overrides=(
                (
                    names[2],
                    _fixture_elf(
                        ("libthosttraderapi_se.so",), None, ("$ORIGIN",)
                    ),
                ),
            ),
        ),
        _CliSelftestCase(
            name="out-of-range string offset reported as violation",
            create_artifacts=True,
            expected_returncode=1,
            expected_stdout=(),
            expected_stderr=(
                "invalid ELF dynamic section",
                "FAIL: 1 violation(s)",
            ),
            overrides=((names[0], _out_of_range_fixture()),),
        ),
        _CliSelftestCase(
            name="build artifacts not ready",
            create_artifacts=False,
            expected_returncode=0,
            expected_stdout=(),
            expected_stderr=(
                "warning: build artifacts not ready, skipping ELF dynamic checks",
            ),
        ),
    )


def _write_artifact_fixture(
    repo_root: Path, overrides: dict[str, bytes]
) -> None:
    artifacts_root = artifacts_root_for(repo_root)
    for name, relative in TARGETS:
        target = artifacts_root / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(overrides.get(name, _valid_fixture_elf()))


def _selftest_cli(report: _SelftestReport) -> None:
    for case in _cli_selftest_cases():
        with tempfile.TemporaryDirectory(prefix="check_elf_dynamic_selftest_") as tmp:
            repo_root = Path(tmp) / "repo"
            repo_root.mkdir()
            if case.create_artifacts:
                _write_artifact_fixture(repo_root, dict(case.overrides))
            returncode, stdout, stderr = _run_check_cli(repo_root)
            report.check(
                returncode == case.expected_returncode,
                f"{case.name}: expected rc={case.expected_returncode}, got {returncode} "
                f"| stdout={stdout!r} stderr={stderr!r}",
            )
            for fragment in case.expected_stdout:
                report.check(
                    fragment in stdout,
                    f"{case.name}: stdout missing {fragment!r} | stdout={stdout!r}",
                )
            for fragment in case.expected_stderr:
                report.check(
                    fragment in stderr,
                    f"{case.name}: stderr missing {fragment!r} | stderr={stderr!r}",
                )
            report.check(
                "Traceback" not in stderr,
                f"{case.name}: traceback leaked | stderr={stderr!r}",
            )


def selftest() -> int:
    report = _SelftestReport()
    _selftest_parser_quirks(report)
    _selftest_cli(report)
    if report.failures:
        for failure in report.failures:
            print(f"selftest FAIL {failure}", file=sys.stderr)
        print(
            f"selftest FAILED: {len(report.failures)}/{report.checks} check(s)",
            file=sys.stderr,
        )
        return 1
    print(f"selftest: {report.checks} check(s) (coverage: {SELFTEST_COVERAGE})")
    return 0


# ---- 入口 -------------------------------------------------------------------


def resolve_repo_root(explicit: str | None) -> Path:
    """`--root` 相对路径按 cwd 解析为绝对路径；缺省用脚本自身所在仓库根。"""
    if explicit is None:
        return REPO_ROOT
    return Path(explicit).resolve()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "校验 Linux 生产二进制的 ELF 动态段形态：NEEDED 裸文件名 + DT_RPATH 含 $ORIGIN "
            "+ 无 DT_RUNPATH（issue #765）"
        )
    )
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument(
        "--check", action="store_true", help="只读校验生产二进制的动态段形态"
    )
    action.add_argument(
        "--selftest", action="store_true", help="临时目录合成 ELF 夹具自测（不碰工作区）"
    )
    parser.add_argument(
        "--root",
        help=(
            "repo 根覆盖（默认脚本所在仓库；产物根 = "
            "<root>/build/linux/x86_64/Release，仅 --check 使用）"
        ),
    )
    args = parser.parse_args(argv)

    if args.selftest:
        if args.root is not None:
            parser.error("--root is only valid with --check")
        return selftest()

    repo_root = resolve_repo_root(args.root)
    if not repo_root.is_dir():
        print(f"error: root is not a directory: {repo_root}", file=sys.stderr)
        return 2
    return run_check(repo_root)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
