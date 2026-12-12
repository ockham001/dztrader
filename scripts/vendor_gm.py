#!/usr/bin/env python3
"""vendor_gm.py — 掘金量化 C++ SDK 发布包入库规范化与 vendored 记录校验

为什么需要（与 CTP / openctp 两个既有 vendor 同形态，本票 #814）：
  1. 厂商 Linux / Windows 两个发布包的头文件编码不统一：`error.h` 是 UTF-8 + BOM +
     CRLF，其余三个是 GBK + CRLF，两平台副本正文逐字节相同。入库前必须统一成
     UTF-8 + LF、去 BOM，否则 MSVC `/utf-8` 下中文注释报 C4828（openctp #766 同形态），
     Git 行尾也会产生噪音。这一转码原本只能手工另存，升级时极易漏文件或只改一侧；
  2. 逐文件 SHA-256 只写在人读的记录里，无法机械核对「仓库文件 = 记录」；
  3. 本 SDK 有 4 个伴生动态库由主库按裸文件名 dlopen（`libnats.so` /
     `libthostmd_wrap.so` / `libthostmduserapi_se.so`），入库必须保留厂商包内相对位置
     ——`--sync` 按「平台目录 + 包内路径」原样映射，不做额外搬动。

唯一记录真相是 `third_party/gm/VENDORED.md`（版本 / 两个发布包哈希 / 逐文件哈希清单）。
本脚本是它唯一的生成与校验入口，清单不允许手工维护（校验规则 R1–R4 见该文档）。

  `--check`    只读校验（不联网、不需要发布包）：文件集合 / 逐文件哈希 / 头文件编码 /
               记录字段；
  `--sync`     从两个厂商发布包 zip 重新生成 17 个文件，并回写记录（版本 / 包哈希 / 清单）；
  `--selftest` 临时目录注入已知违例（check 路径，精确断言命中规则集合）+ 合成两个发布包
               端到端跑 sync（含幂等与 32 位诱饵目录不入选），不触碰工作区。

**为什么不复用 `vendor_ctp.py`**：那是单一发布包、文件映射与 TAR 嵌套解包、`error.xml`
声明改写、版本从包内目录推导；本 SDK 是两个发布包、映射是恒等映射、无内容偏离、版本来自
zip 文件名。参数化会把两条独立升级流程耦合（同 ADR 0081「不为第二个 vendor 复用
vendor_ctp.py」的判据；该 ADR 在 `docs/adr/0081-openctp-tts-compat-gateway.md`）。

规范化规则（`--sync` 的行为，与 VENDORED.md「规范化规则」一一对应）：
  1. 二进制（`.so` / `.dll` / `.lib`）逐字节复制；
  2. 头文件 GB18030 → UTF-8、CRLF → LF、去 UTF-8 BOM（`error.h` 原本是 UTF-8 + BOM）；
  3. 回写 VENDORED.md 的版本 / 两个发布包文件名与 SHA-256 / 逐文件清单。

用法:
  python3 scripts/vendor_gm.py --check
  python3 scripts/vendor_gm.py --sync --linux-zip <linux 发布包> --windows-zip <windows 发布包>
  python3 scripts/vendor_gm.py --selftest

退出码: 0=通过, 1=校验失败, 2=参数 / 环境错误
"""

from __future__ import annotations

import argparse
import contextlib
import hashlib
import io
import re
import shutil
import sys
import tempfile
import zipfile
from pathlib import Path

# ---- 入库布局（VENDORED.md 清单的期望文件集合） ----------------------------
# 相对路径 = 平台目录 + 厂商包内路径；`--sync` 按此恒等映射，保留 SDK 内部相对位置。

GM_REL = Path("third_party/gm")
DOC_REL = GM_REL / "VENDORED.md"
PLATFORMS = ("linux", "windows")
PACKAGE_LABELS = {"linux": "linux x86_64", "windows": "windows x86_64"}

LINUX_FILES = (
    "include/error.h",
    "include/gmapi.h",
    "include/gmdef.h",
    "include/strategy.h",
    "lib/libgm3-c.so",
    "lib/libnats.so",
    "lib/libthostmduserapi_se.so",
    "lib/libthostmd_wrap.so",
)
# 只取 windows 包的 gmsdk/ 与 gmsdk/lib/win64/：本仓只支持 x86_64（AGENTS「跨平台」）。
# win32/ 与 example/ 属入库取舍，见 VENDORED.md「入库取舍」。
WINDOWS_FILES = (
    "gmsdk/include/error.h",
    "gmsdk/include/gmapi.h",
    "gmsdk/include/gmdef.h",
    "gmsdk/include/strategy.h",
    "gmsdk/lib/win64/gmsdk.dll",
    "gmsdk/lib/win64/gmsdk.lib",
    "gmsdk/lib/win64/nats.dll",
    "gmsdk/lib/win64/thostmduserapi_se.dll",
    "gmsdk/lib/win64/thostmd_wrap.dll",
)
PACKAGE_FILES = {"linux": LINUX_FILES, "windows": WINDOWS_FILES}
EXPECTED_FILES = tuple(f"linux/{name}" for name in LINUX_FILES) + tuple(
    f"windows/{name}" for name in WINDOWS_FILES
)
TEXT_SUFFIXES = (".h",)

# ---- VENDORED.md 的可机械解析字段 -----------------------------------------

MANIFEST_START = "<!-- vendor-gm:manifest:start -->"
MANIFEST_END = "<!-- vendor-gm:manifest:end -->"

DOC_VERSION_RE = re.compile(r"^\|\s*版本\s*\|\s*\*\*([0-9]+\.[0-9]+\.[0-9]+)\*\*\s*\|$", re.MULTILINE)
PACKAGE_NAME_RE = {
    platform: re.compile(
        rf"^\|\s*发布包文件（{PACKAGE_LABELS[platform]}）\s*\|\s*`([^`]+)`\s*\|$", re.MULTILINE
    )
    for platform in PLATFORMS
}
PACKAGE_SHA_RE = {
    platform: re.compile(
        rf"^\|\s*发布包 SHA-256（{PACKAGE_LABELS[platform]}）\s*\|\s*`([0-9a-f]{{64}})`\s*\|$",
        re.MULTILINE,
    )
    for platform in PLATFORMS
}
MANIFEST_ROW_RE = re.compile(r"^\|\s*`((?:linux|windows)/[^`]+)`\s*\|\s*`([0-9a-f]{64})`\s*\|$", re.MULTILINE)

PACKAGE_VERSION_RE = re.compile(r"^([0-9]+\.[0-9]+\.[0-9]+)$")
UTF8_BOM = b"\xef\xbb\xbf"


class VendorError(Exception):
    """参数 / 环境错误（退出码 2），与「校验失败」（退出码 1）区分。"""


class Violation:
    def __init__(self, rule: str, message: str) -> None:
        self.rule = rule
        self.message = message

    def render(self) -> str:
        return f"GM-VENDOR {self.rule}: {self.message}"


# ---- 基础工具 --------------------------------------------------------------


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()

def is_text(relative: str) -> bool:
    return relative.endswith(TEXT_SUFFIXES)


def repo_root(explicit: str | None) -> Path:
    if explicit:
        root = Path(explicit).resolve()
        if not root.is_dir():
            raise VendorError(f"repository root not found: {root}")
        return root
    # 脚本位于 <root>/scripts/，向上一级即仓库根
    return Path(__file__).resolve().parent.parent


def read_doc(vendor_root: Path) -> str:
    doc = vendor_root / "VENDORED.md"
    if not doc.is_file():
        raise VendorError(f"missing {DOC_REL.as_posix()} (run --sync first)")
    return doc.read_text(encoding="utf-8")


def manifest_span(doc: str) -> tuple[int, int] | None:
    start = doc.find(MANIFEST_START)
    end = doc.find(MANIFEST_END)
    if start < 0 or end < 0 or end < start:
        return None
    return start, end + len(MANIFEST_END)


def parse_manifest(doc: str) -> dict[str, str]:
    span = manifest_span(doc)
    if span is None:
        return {}
    rows: dict[str, str] = {}
    for relative, digest in MANIFEST_ROW_RE.findall(doc[span[0] : span[1]]):
        rows[relative] = digest
    return rows


def actual_files(vendor_root: Path) -> set[str]:
    found: set[str] = set()
    for platform in PLATFORMS:
        base = vendor_root / platform
        if not base.is_dir():
            continue
        for path in base.rglob("*"):
            if path.is_file():
                found.add(path.relative_to(vendor_root).as_posix())
    return found


def decode_vendor_text(data: bytes, relative: str) -> str:
    """厂商文本 → 入库形态的解码：UTF-8（可带 BOM）优先，否则按 GB18030。

    厂商包内 `error.h` 是 UTF-8 + BOM、其余三个头文件是 GBK：固定单一编码解不了两个
    形态，按「先 UTF-8 再 GB18030」尝试；两种都失败必须报错而不是静默替换字节。
    """
    if data.startswith(UTF8_BOM):
        return data[len(UTF8_BOM) :].decode("utf-8")
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        pass
    try:
        return data.decode("gb18030")
    except UnicodeDecodeError as exc:  # 发布包形态意外，宁可失败也不静默
        raise VendorError(
            f"cannot decode {relative} from the vendor package as utf-8 or gb18030: {exc}"
        ) from exc


def normalize_text(data: bytes, relative: str) -> bytes:
    """厂商文本 → 入库形态：GB18030 → UTF-8、CRLF → LF、去 UTF-8 BOM。"""
    text = decode_vendor_text(data, relative)
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    return text.encode("utf-8")


# ---- 校验（R1–R4，规则说明见 VENDORED.md「校验规则」） ---------------------


def check(root: Path) -> list[Violation]:
    violations: list[Violation] = []

    try:
        doc = read_doc(root / GM_REL)
    except VendorError as exc:
        return [Violation("R4", str(exc))]

    gm = root / GM_REL
    manifest = parse_manifest(doc)
    actual = actual_files(gm)
    expected = set(EXPECTED_FILES)

    # R1 清单与仓库文件集合一致（多一个少一个都红）
    for name in sorted(expected - actual):
        violations.append(Violation("R1", f"missing file: {(GM_REL / name).as_posix()}"))
    for name in sorted(actual - expected):
        violations.append(Violation("R1", f"unexpected file: {(GM_REL / name).as_posix()}"))
    for name in sorted(set(manifest) - expected):
        violations.append(Violation("R1", f"manifest lists unknown file: {name}"))
    for name in sorted(expected - set(manifest)):
        violations.append(Violation("R1", f"manifest missing entry: {name}"))

    # R2 逐文件 SHA-256 与清单一致
    for name in sorted(expected & actual):
        recorded = manifest.get(name)
        if recorded is None:
            continue
        actual_sha = sha256_file(gm / name)
        if actual_sha != recorded:
            violations.append(
                Violation("R2", f"sha256 mismatch: {name} (manifest={recorded[:12]}… actual={actual_sha[:12]}…)")
            )

    # R3 头文件必须 UTF-8 无 BOM、无 CRLF
    for name in sorted(expected & actual):
        if not is_text(name):
            continue
        data = (gm / name).read_bytes()
        if data.startswith(UTF8_BOM):
            violations.append(Violation("R3", f"utf-8 BOM present: {name}"))
        if b"\r" in data:
            violations.append(Violation("R3", f"CRLF/CR line ending: {name}"))
        try:
            data.decode("utf-8")
        except UnicodeDecodeError as exc:
            violations.append(Violation("R3", f"not valid utf-8: {name} ({exc.reason})"))

    # R4 VENDORED.md 的可机械字段格式合法（清单区由 markers 界定）
    if manifest_span(doc) is None:
        violations.append(Violation("R4", "VENDORED.md manifest markers missing"))
    if not DOC_VERSION_RE.search(doc):
        violations.append(Violation("R4", "VENDORED.md missing well-formed `版本` row"))
    for platform in PLATFORMS:
        label = PACKAGE_LABELS[platform]
        if not PACKAGE_NAME_RE[platform].search(doc):
            violations.append(Violation("R4", f"VENDORED.md missing well-formed `发布包文件（{label}）` row"))
        if not PACKAGE_SHA_RE[platform].search(doc):
            violations.append(Violation("R4", f"VENDORED.md missing well-formed `发布包 SHA-256（{label}）` row"))

    return violations


# ---- 发布包解压 ------------------------------------------------------------


def _safe_extract_zip(path: Path, target: Path) -> None:
    target = target.resolve()
    with zipfile.ZipFile(path) as archive:
        for member in archive.infolist():
            destination = (target / member.filename.replace("\\", "/")).resolve()
            if not destination.is_relative_to(target):
                raise VendorError(f"unsafe path in zip {path.name}: {member.filename}")
            if member.is_dir():
                destination.mkdir(parents=True, exist_ok=True)
                continue
            destination.parent.mkdir(parents=True, exist_ok=True)
            with archive.open(member) as source, destination.open("wb") as output:
                shutil.copyfileobj(source, output)


def package_version(zip_path: Path) -> str:
    """版本来自发布包文件名（`3.9.10.zip` → `3.9.10`）；包内没有可靠的版本目录。"""
    match = PACKAGE_VERSION_RE.match(zip_path.stem)
    if match is None:
        raise VendorError(
            f"cannot derive version from vendor package name: {zip_path.name} "
            "(expected `X.Y.Z.zip`)"
        )
    return match.group(1)


# ---- 同步（--sync） --------------------------------------------------------


def _require_row(doc: str, regex: re.Pattern[str], label: str) -> None:
    if not regex.search(doc):
        raise VendorError(f"{DOC_REL.as_posix()} missing well-formed `{label}` row")


def _read_recorded(doc: str, regex: re.Pattern[str], label: str) -> str:
    match = regex.search(doc)
    if match is None:  # _require_row 已校验，这里防御未来重构
        raise VendorError(f"{DOC_REL.as_posix()} missing well-formed `{label}` row")
    return match.group(1)


def sync(packages: dict[str, Path], root: Path) -> None:
    for platform in PLATFORMS:
        if not packages[platform].is_file():
            raise VendorError(f"vendor package not found ({platform}): {packages[platform]}")

    # 先校验记录结构再动文件：记录不合法时不允许留下「写了一半」的入库目录
    vendor_root = root / GM_REL
    doc = read_doc(vendor_root)
    _require_row(doc, DOC_VERSION_RE, "版本")
    for platform in PLATFORMS:
        label = PACKAGE_LABELS[platform]
        _require_row(doc, PACKAGE_NAME_RE[platform], f"发布包文件（{label}）")
        _require_row(doc, PACKAGE_SHA_RE[platform], f"发布包 SHA-256（{label}）")
    span = manifest_span(doc)
    if span is None:
        raise VendorError(f"{DOC_REL.as_posix()} manifest markers missing")

    # 两个包各自先过 SHA 闸门 + 版本一致性，再解包
    shas: dict[str, str] = {}
    versions: set[str] = set()
    for platform in PLATFORMS:
        label = PACKAGE_LABELS[platform]
        recorded_sha = _read_recorded(doc, PACKAGE_SHA_RE[platform], f"发布包 SHA-256（{label}）")
        actual_sha = sha256_file(packages[platform])
        if recorded_sha != actual_sha:
            raise VendorError(
                "vendor package sha256 mismatch "
                f"({platform}): recorded={recorded_sha} actual={actual_sha}; "
                "升级发布包时先在 VENDORED.md 更新该平台的「发布包 SHA-256」，再运行 --sync"
            )
        shas[platform] = actual_sha
        versions.add(package_version(packages[platform]))
    if len(versions) != 1:
        raise VendorError(f"vendor package versions disagree: {sorted(versions)}")
    version = versions.pop()

    # 全部转换在内存完成后再落盘（转换失败不留半成品）
    payload: dict[str, bytes] = {}
    with tempfile.TemporaryDirectory(prefix="vendor_gm_") as tmp:
        for platform in PLATFORMS:
            extracted = Path(tmp) / platform
            _safe_extract_zip(packages[platform], extracted)
            for relative in PACKAGE_FILES[platform]:
                source = extracted / relative
                if not source.is_file():
                    raise VendorError(
                        f"vendor package ({platform}) missing file: {relative}"
                    )
                data = source.read_bytes()
                target_relative = f"{platform}/{relative}"
                payload[target_relative] = (
                    normalize_text(data, target_relative) if is_text(target_relative) else data
                )

    for relative, data in payload.items():
        target = vendor_root / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)

    # 回写记录：版本 / 两个发布包文件名与哈希 / 逐文件清单
    manifest_lines = [MANIFEST_START, "| 文件 | SHA-256 |", "|---|---|"]
    for relative in EXPECTED_FILES:
        manifest_lines.append(f"| `{relative}` | `{sha256_file(vendor_root / relative)}` |")
    manifest_lines.append(MANIFEST_END)
    updated = doc[: span[0]] + "\n".join(manifest_lines) + doc[span[1] :]
    updated = re.sub(
        r"(?m)^\|\s*版本\s*\|\s*\*\*[0-9.]+\*\*\s*\|$",
        lambda _match: f"| 版本 | **{version}** |",
        updated,
        count=1,
    )
    for platform in PLATFORMS:
        label = PACKAGE_LABELS[platform]
        updated = re.sub(
            rf"(?m)^\|\s*发布包文件（{label}）\s*\|\s*`[^`]+`\s*\|$",
            lambda _match, value=packages[platform].name: f"| 发布包文件（{label}） | `{value}` |",
            updated,
            count=1,
        )
        updated = re.sub(
            rf"(?m)^\|\s*发布包 SHA-256（{label}）\s*\|\s*`[0-9a-f]{{64}}`\s*\|$",
            lambda _match, value=shas[platform]: f"| 发布包 SHA-256（{label}） | `{value}` |",
            updated,
            count=1,
        )
    (vendor_root / "VENDORED.md").write_text(updated, encoding="utf-8")

    print(f"sync: release packages -> {version} (sha256 {shas['linux']} / {shas['windows']})")
    print(f"sync: wrote {len(EXPECTED_FILES)} files under {GM_REL.as_posix()}/, manifest:")
    for relative in EXPECTED_FILES:
        print(f"| `{relative}` | `{sha256_file(vendor_root / relative)}` |")


# ---- 自测 ------------------------------------------------------------------


def _make_zip(entries: dict[str, bytes]) -> bytes:
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w") as archive:
        for name, data in entries.items():
            archive.writestr(name, data)
    return buffer.getvalue()


_TEXT_GBK = "// 合成头文件（GBK）：中文注释\n#define SYNTHETIC 1\n"
_TEXT_BOM = "// 合成头文件（UTF-8 + BOM）：中文注释\n#define SYNTHETIC_BOM 1\n"


def _text_gbk_crlf(text: str) -> bytes:
    return text.encode("gb18030").replace(b"\n", b"\r\n")


def _text_utf8_bom_crlf(text: str) -> bytes:
    return UTF8_BOM + text.encode("utf-8").replace(b"\n", b"\r\n")


def _synthetic_packages(directory: Path) -> dict[str, Path]:
    """构造与真实发布包同构的合成包：linux 平铺 include/lib，windows 带 gmsdk/ 前缀与诱饵。"""
    binaries = {
        "linux/lib/libgm3-c.so": b"linux-main-so\x00\x01",
        "linux/lib/libnats.so": b"linux-nats-so\x00\x01",
        "linux/lib/libthostmduserapi_se.so": b"linux-thostmd-so\x00\x01",
        "linux/lib/libthostmd_wrap.so": b"linux-thostmd-wrap-so\x00\x01",
        "windows/gmsdk/lib/win64/gmsdk.dll": b"windows-main-dll\x00\x02",
        "windows/gmsdk/lib/win64/gmsdk.lib": b"windows-import-lib\x00\x02",
        "windows/gmsdk/lib/win64/nats.dll": b"windows-nats-dll\x00\x02",
        "windows/gmsdk/lib/win64/thostmduserapi_se.dll": b"windows-thostmd-dll\x00\x02",
        "windows/gmsdk/lib/win64/thostmd_wrap.dll": b"windows-thostmd-wrap-dll\x00\x02",
    }
    texts = {
        # error.h 是 UTF-8 + BOM，其余三个是 GBK——两个发布包内一致
        "include/error.h": _text_utf8_bom_crlf(_TEXT_BOM),
        "include/gmapi.h": _text_gbk_crlf(_TEXT_GBK),
        "include/gmdef.h": _text_gbk_crlf(_TEXT_GBK),
        "include/strategy.h": _text_gbk_crlf(_TEXT_GBK),
    }
    entries: dict[str, dict[str, bytes]] = {"linux": {}, "windows": {}}
    for relative, data in texts.items():
        entries["linux"][relative] = data
        entries["windows"][f"gmsdk/{relative}"] = data
    for relative, data in binaries.items():
        platform = relative.split("/", 1)[0]
        entries[platform][relative.split("/", 1)[1]] = data
    # 诱饵：32 位目录与样例都不在入库范围，sync 必须忽略
    entries["windows"]["gmsdk/lib/win32/gmsdk.dll"] = b"decoy-win32"
    entries["windows"]["example/readme.txt"] = b"decoy-example"

    packages: dict[str, Path] = {}
    for platform in PLATFORMS:
        path = directory / platform / "9.9.9.zip"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(_make_zip(entries[platform]))
        packages[platform] = path
    return packages


def _write_synthetic_doc(vendor_root: Path, packages: dict[str, Path]) -> None:
    vendor_root.mkdir(parents=True, exist_ok=True)
    rows = [
        "# 合成 vendored 记录（selftest）",
        "",
        "| 项 | 内容 |",
        "|---|---|",
        "| 版本 | **9.9.9** |",
    ]
    for platform in PLATFORMS:
        label = PACKAGE_LABELS[platform]
        rows.append(f"| 发布包文件（{label}） | `{packages[platform].name}` |")
        rows.append(f"| 发布包 SHA-256（{label}） | `{sha256_file(packages[platform])}` |")
    rows.extend(
        [
            "",
            MANIFEST_START,
            "| 文件 | SHA-256 |",
            "|---|---|",
            MANIFEST_END,
            "",
        ]
    )
    (vendor_root / "VENDORED.md").write_text("\n".join(rows), encoding="utf-8")


def _snapshot(root: Path) -> dict[str, bytes]:
    gm = root / GM_REL
    files = {path.relative_to(root).as_posix(): path.read_bytes() for path in gm.rglob("*") if path.is_file()}
    return files


def _rules(violations: list[Violation]) -> set[str]:
    return {violation.rule for violation in violations}


def _mutate_bytes(root: Path, relative: str, data: bytes) -> None:
    (root / GM_REL / relative).write_bytes(data)


def _rewrite_doc(root: Path, transform) -> None:
    target = root / GM_REL / "VENDORED.md"
    target.write_text(transform(target.read_text(encoding="utf-8")), encoding="utf-8")


def _selftest_check_cases(base_root: Path, workdir: Path) -> list[str]:
    """在已 sync 干净的副本上逐条注入已知违例，断言精确命中的规则集合。

    精确集合断言（不是「有错就行」）：注入的行尾 / BOM / 非法字节同时改变文件字节，
    必然连带 R2——期望集合写的是真实耦合，不是为了让检查器退化。
    """
    header = "linux/include/gmapi.h"
    binary = "linux/lib/libgm3-c.so"

    def append_binary_byte(root: Path) -> None:
        target = root / GM_REL / binary
        target.write_bytes(target.read_bytes() + b"\x00")

    cases = [
        ("missing file", {"R1"}, lambda root: (root / GM_REL / binary).unlink()),
        ("unexpected file", {"R1"}, lambda root: _mutate_bytes(root, "linux/extra.bin", b"x")),
        ("sha mismatch", {"R2"}, append_binary_byte),
        ("crlf header", {"R2", "R3"}, lambda root: _mutate_bytes(root, header, _text_gbk_crlf(_TEXT_GBK))),
        (
            "bom header",
            {"R2", "R3"},
            lambda root: _mutate_bytes(root, header, UTF8_BOM + _TEXT_GBK.encode("utf-8")),
        ),
        (
            "invalid utf-8 header",
            {"R2", "R3"},
            lambda root: _mutate_bytes(root, header, b"// \xff\xfe broken\n"),
        ),
        (
            "bad version row",
            {"R4"},
            lambda root: _rewrite_doc(
                root, lambda text: re.sub(r"(?m)^\|\s*版本\s*\|.*$", "| 版本 | 9.9.9 |", text, count=1)
            ),
        ),
        (
            "missing markers",
            {"R1", "R4"},
            lambda root: _rewrite_doc(
                root, lambda text: text.replace(MANIFEST_START, "").replace(MANIFEST_END, "")
            ),
        ),
    ]

    failures: list[str] = []
    for index, (name, expected_rules, mutate) in enumerate(cases):
        case_root = workdir.parent / f"{workdir.name}-case{index}"
        if case_root.exists():
            shutil.rmtree(case_root)
        shutil.copytree(base_root, case_root)
        mutate(case_root)
        violations = check(case_root)
        actual_rules = _rules(violations)
        if actual_rules != expected_rules:
            failures.append(
                f"{name}: expected rules {sorted(expected_rules)}, got {sorted(actual_rules)} "
                f"({[violation.render() for violation in violations]})"
            )
        shutil.rmtree(case_root)
    return failures


def selftest() -> int:
    failures: list[str] = []
    with tempfile.TemporaryDirectory(prefix="vendor_gm_selftest_") as tmp:
        tmp_root = Path(tmp)
        sync_root = tmp_root / "sync"
        packages = _synthetic_packages(tmp_root / "packages")
        _write_synthetic_doc(sync_root / GM_REL, packages)

        quiet = contextlib.redirect_stdout(io.StringIO())
        try:
            with quiet:
                sync(packages, sync_root)
        except VendorError as exc:
            print(f"selftest: synthetic sync failed: {exc}", file=sys.stderr)
            return 1

        violations = check(sync_root)
        if violations:
            failures.append(f"synthetic sync tree has violations: {[v.render() for v in violations]}")

        gm = sync_root / GM_REL
        actual = actual_files(gm)
        if actual != set(EXPECTED_FILES):
            failures.append(f"synced file set mismatch: {sorted(actual ^ set(EXPECTED_FILES))}")
        for decoy in ("windows/gmsdk/lib/win32/gmsdk.dll", "windows/example/readme.txt"):
            if (gm / decoy).exists():
                failures.append(f"out-of-scope file was copied: {decoy}")
        linux_header = (gm / "linux/include/gmapi.h").read_bytes()
        windows_header = (gm / "windows/gmsdk/include/gmapi.h").read_bytes()
        if linux_header != windows_header:
            failures.append("normalized headers differ between platforms (expected byte-identical)")
        # 规范化后的确切字节：GBK + CRLF → UTF-8 + LF；BOM 必须剥掉；二进制必须逐字节复制。
        # 只断言「两平台互等」或「manifest 行数」的话，转码半坏也会绿（先例 vendor_ctp.py 同口径）。
        if linux_header != _TEXT_GBK.encode("utf-8"):
            failures.append("gbk header was not normalized to utf-8 + lf")
        if (gm / "linux/include/error.h").read_bytes() != _TEXT_BOM.encode("utf-8"):
            failures.append("utf-8 + bom header was not normalized (bom/crlf left behind)")
        if (gm / "linux/lib/libgm3-c.so").read_bytes() != b"linux-main-so\x00\x01":
            failures.append("binary was not copied byte-identically")
        doc = (gm / "VENDORED.md").read_text(encoding="utf-8")
        if "**9.9.9**" not in doc:
            failures.append("sync did not rewrite the version row")
        if len(parse_manifest(doc)) != len(EXPECTED_FILES):
            failures.append("sync did not rewrite the manifest rows")

        # 二次 sync 幂等（对整棵树做字节快照，含回写的 VENDORED.md）
        before = _snapshot(sync_root)
        with contextlib.redirect_stdout(io.StringIO()):
            sync(packages, sync_root)
        if _snapshot(sync_root) != before:
            failures.append("sync is not idempotent (file bytes changed on second run)")

        # 包哈希不符必须拒绝（两段式升级：先登记 SHA 再 sync）
        mismatch_root = tmp_root / "mismatch"
        shutil.copytree(sync_root, mismatch_root)
        wrong = tmp_root / "packages" / "linux" / "9.9.9.zip"
        original = wrong.read_bytes()
        wrong.write_bytes(original + b"tampered")
        try:
            sync(packages, mismatch_root)
            failures.append("sync accepted a package whose sha256 does not match the record")
        except VendorError as exc:
            if "sha256 mismatch" not in str(exc):
                failures.append(f"sync rejected tampered package with unexpected error: {exc}")
        finally:
            wrong.write_bytes(original)

        # check 侧：逐条注入已知违例
        case_base = tmp_root / "cases"
        shutil.copytree(sync_root, case_base)
        failures.extend(_selftest_check_cases(case_base, case_base))

    if failures:
        for failure in failures:
            print(f"selftest FAIL: {failure}", file=sys.stderr)
        return 1
    print("selftest: all known-bad forms detected and sync path verified")
    return 0


# ---- 入口 ------------------------------------------------------------------


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="掘金量化 C++ SDK 发布包入库规范化与 vendored 记录校验"
        "（记录真相：third_party/gm/VENDORED.md）"
    )
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--check", action="store_true", help="只读校验仓库文件与 VENDORED.md 一致")
    action.add_argument("--sync", action="store_true", help="从两个发布包 zip 重新生成文件并回写 VENDORED.md")
    action.add_argument("--selftest", action="store_true", help="注入已知违例自测校验器（不触碰工作区）")
    parser.add_argument("--linux-zip", type=Path, help="linux 发布包路径（仅 --sync 使用）")
    parser.add_argument("--windows-zip", type=Path, help="windows 发布包路径（仅 --sync 使用）")
    parser.add_argument("--root", help="仓库根（仅 --check / --sync 使用；selftest 用临时目录）")
    args = parser.parse_args(argv)

    if args.selftest:
        if args.linux_zip is not None or args.windows_zip is not None or args.root is not None:
            parser.error("--selftest takes neither --linux-zip / --windows-zip nor --root")
        return selftest()
    if args.sync:
        if args.linux_zip is None or args.windows_zip is None:
            parser.error("--sync requires both --linux-zip and --windows-zip")
    elif args.linux_zip is not None or args.windows_zip is not None:
        parser.error("--linux-zip / --windows-zip are only valid with --sync")

    try:
        root = repo_root(args.root)
        if args.check:
            violations = check(root)
            for violation in violations:
                print(violation.render())
            if violations:
                print(f"vendor-gm: {len(violations)} violation(s)")
                return 1
            print(f"OK: {len(EXPECTED_FILES)} vendor files match {DOC_REL.as_posix()}")
            return 0

        assert args.linux_zip is not None and args.windows_zip is not None
        packages = {"linux": args.linux_zip.resolve(), "windows": args.windows_zip.resolve()}
        sync(packages, root)
        violations = check(root)
        for violation in violations:
            print(violation.render())
        return 1 if violations else 0
    except VendorError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
