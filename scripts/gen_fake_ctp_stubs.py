#!/usr/bin/env python3
"""gen_fake_ctp_stubs.py — 从真实 CTP 厂商头生成假 CTP API 纯虚方法 stub（#906 / #1129 / ADR 0085）

背景：测试用假 CTP 库以真实厂商头为编译契约。Trader 侧 `FakeTraderApi` 必须实现
`CThostFtdcTraderApi` 的全部纯虚方法；MD 侧 `FakeMdApi` 必须实现 `CThostFtdcMdApi` 的
全部纯虚方法。实际用到的手写方法（计数以 `--check` 输出与
`apps/ctp/tests/fake_ctp/fake_{trader,md}_api.h` 的 `override;` 声明为准，不在本注释
写死数字）写在 `apps/ctp/tests/fake_ctp/fake_{trader,md}_api.cpp`，其余方法由本脚本从
厂商头生成 stub，避免每次厂商头升级靠人肉抄签名。

契约（唯一真相源是厂商头，脚本里不抄方法名单）：
  1. 厂商头 `class [*_API_EXPORT] CThostFtdc*Api` 类段内的全部纯虚方法
     （`= 0;` / `=0;`；返回类型指针紧贴函数名如 `const char *GetTradingDay()`；
     多行声明、C 数组形参如 `char *ppInstrumentID[]` 退化为 `char**`）为全集。
     官方 Trader 头 140 个；官方 MD 头 15 个。
  2. 手写集合从 `<out-dir>/fake_{trader,md}_api.h` 的对应假类内 `override;` 声明解析；
     手写声明必须都对应厂商头的纯虚方法、无重复，手写 + 生成覆盖全部纯虚方法（无遗漏）。
  3. 生成 `<out-dir>/fake_{trader,md}_api_stubs.inc`（类体内声明）与
     `<out-dir>/fake_{trader,md}_api_stubs.cpp`（类外定义）。定义省略参数名，避免
     `-Wunused-parameter` / MSVC C4100；`int` 返回 0、`void` 空实现、指针返回 nullptr。
  4. 输出可重复生成（连跑两次字节一致，内容入库）。`.cpp` 按仓库 `.clang-format`
     （Google 风格、列宽 100、PointerAlignment Left）排版，过 clang-format 21.x 检查；
     `.inc` 不在 `scripts/preflight.sh` 的 clang-format 扫描面内（只扫 `.h` / `.cpp`），
     保持一行一个声明。

厂商头新增纯虚方法时：不重生成的 `FakeTraderApi` / `FakeMdApi` 变抽象类，
`fake_{trader,md}_api.cpp` 的 `static_assert(!std::is_abstract_v<...>)` 让假 CTP 库自身
编译失败；`--check` 会更早报出生成文件过期。

用法:
  python3 scripts/gen_fake_ctp_stubs.py                        # 生成 Trader + MD
  python3 scripts/gen_fake_ctp_stubs.py --check                # 校验 Trader + MD
  python3 scripts/gen_fake_ctp_stubs.py --profile trader|md    # 只跑一侧
  python3 scripts/gen_fake_ctp_stubs.py --header <path> --out-dir <dir> [--profile trader|md]
  python3 scripts/gen_fake_ctp_stubs.py --selftest

无 `--profile` 且带 `--header` / `--out-dir` 时沿用旧行为只跑 Trader；其余默认 `all`。
`--header` / `--out-dir` 的相对路径相对仓库根解析（`--selftest` 全部用临时目录，不碰工作区）。
退出码: 0=成功, 1=校验失败（手写声明与厂商头不一致 / 生成结果过期或缺失）, 2=参数或环境错误。
"""

from __future__ import annotations

import argparse
import contextlib
import io
import re
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_OUT_DIR = "apps/ctp/tests/fake_ctp"
COLUMN_LIMIT = 100


class StubGenError(Exception):
    """解析或一致性校验失败（退出码 1）。"""


@dataclass(frozen=True)
class StubProfile:
    """一侧厂商/假类/生成文件配置（Trader 或 MD）。"""

    key: str
    vendor_header: str
    vendor_class: str
    fake_class: str
    out_dir: str
    handwritten_header: str
    stubs_inc: str
    stubs_cpp: str
    include_line: str

    @property
    def banner(self) -> tuple[str, str]:
        return (
            "// 由 scripts/gen_fake_ctp_stubs.py 生成，勿手改。",
            f"// 契约: {self.vendor_class} 纯虚方法全集减去 {self.handwritten_header} "
            "中的手写 override。",
        )


TRADER_PROFILE = StubProfile(
    key="trader",
    vendor_header="third_party/ctp/linux/ThostFtdcTraderApi.h",
    vendor_class="CThostFtdcTraderApi",
    fake_class="FakeTraderApi",
    out_dir=DEFAULT_OUT_DIR,
    handwritten_header="fake_trader_api.h",
    stubs_inc="fake_trader_api_stubs.inc",
    stubs_cpp="fake_trader_api_stubs.cpp",
    include_line="fake_trader_api_stubs.inc",
)
MD_PROFILE = StubProfile(
    key="md",
    vendor_header="third_party/ctp/linux/ThostFtdcMdApi.h",
    vendor_class="CThostFtdcMdApi",
    fake_class="FakeMdApi",
    out_dir=DEFAULT_OUT_DIR,
    handwritten_header="fake_md_api.h",
    stubs_inc="fake_md_api_stubs.inc",
    stubs_cpp="fake_md_api_stubs.cpp",
    include_line="fake_md_api_stubs.inc",
)
PROFILES = {profile.key: profile for profile in (TRADER_PROFILE, MD_PROFILE)}

# 兼容既有调用方（`check_shared_test_headers.py` 与旧 CLI/夹具）：默认仍指向 Trader。
DEFAULT_HEADER = TRADER_PROFILE.vendor_header
DEFAULT_MD_HEADER = MD_PROFILE.vendor_header
VENDOR_CLASS = TRADER_PROFILE.vendor_class
FAKE_CLASS = TRADER_PROFILE.fake_class
HANDWRITTEN_HEADER_NAME = TRADER_PROFILE.handwritten_header
STUBS_INC_NAME = TRADER_PROFILE.stubs_inc
STUBS_CPP_NAME = TRADER_PROFILE.stubs_cpp
STUBS_INCLUDE_LINE = TRADER_PROFILE.include_line
GENERATED_BANNER = TRADER_PROFILE.banner


@dataclass(frozen=True)
class PureVirtualMethod:
    ret: str
    name: str
    args_named: str
    args_types: str
    param_types: tuple[str, ...]


# ---- 词法 / 声明解析 --------------------------------------------------------


def strip_comments(text: str) -> str:
    """把 // 与 /* */ 注释替换成空格（保留换行），字符串 / 字符字面量原样保留。"""
    out: list[str] = []
    i = 0
    n = len(text)
    state = "code"
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if ch == "/" and nxt == "/":
                state = "line"
                out.append("  ")
                i += 2
            elif ch == "/" and nxt == "*":
                state = "block"
                out.append("  ")
                i += 2
            elif ch == '"':
                state = "string"
                out.append(ch)
                i += 1
            elif ch == "'":
                state = "char"
                out.append(ch)
                i += 1
            else:
                out.append(ch)
                i += 1
        elif state == "line":
            if ch == "\n":
                state = "code"
                out.append(ch)
            else:
                out.append(" ")
            i += 1
        elif state == "block":
            if ch == "*" and nxt == "/":
                state = "code"
                out.append("  ")
                i += 2
            else:
                out.append("\n" if ch == "\n" else " ")
                i += 1
        else:  # string / char
            quote = '"' if state == "string" else "'"
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
            else:
                if ch == quote:
                    state = "code"
                i += 1
    return "".join(out)


def extract_class_body(text: str, class_name: str) -> str:
    """返回 `class [export] <class_name> ... { ... }` 花括号内的类体文本。"""
    pattern = re.compile(
        r"\bclass\s+(?:[A-Za-z_]\w*\s+)*"
        + re.escape(class_name)
        + r"\s*(?:final\s*)?(?::[^{;]*)?\{"
    )
    match = pattern.search(text)
    if match is None:
        raise StubGenError(f"class {class_name} definition not found")
    start = match.end()
    depth = 1
    for idx in range(start, len(text)):
        ch = text[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[start:idx]
    raise StubGenError(f"class {class_name} definition is not closed")


def split_statements(body: str) -> list[str]:
    """按括号深度 0 的 `;` 切分类体；先剥离预处理行与访问标签。"""
    body = "\n".join(
        line for line in body.splitlines() if not line.lstrip().startswith("#")
    )
    body = re.sub(r"\b(?:public|protected|private)\s*:", "", body)
    statements: list[str] = []
    current: list[str] = []
    paren_depth = 0
    for ch in body:
        if ch == "(":
            paren_depth += 1
        elif ch == ")":
            paren_depth = max(0, paren_depth - 1)
        if ch == ";" and paren_depth == 0:
            statements.append("".join(current).strip())
            current = []
        else:
            current.append(ch)
    return [stmt for stmt in statements if stmt]


def split_top_level(text: str, sep: str = ",") -> list[str]:
    parts: list[str] = []
    current: list[str] = []
    depth = 0
    for ch in text:
        if ch in "([<":
            depth += 1
        elif ch in ")]>":
            depth = max(0, depth - 1)
        if ch == sep and depth == 0:
            parts.append("".join(current))
            current = []
        else:
            current.append(ch)
    parts.append("".join(current))
    return [part.strip() for part in parts if part.strip()]


def normalize_type(type_text: str) -> str:
    """归一化类型文本：压空白 + 指针左贴（`Type *` -> `Type*`）。"""
    normalized = re.sub(r"\s+", " ", type_text).strip()
    normalized = re.sub(r"\s*\*\s*", "*", normalized)
    return normalized


def split_param_type_name(text: str) -> tuple[str, str | None]:
    """把单个形参拆成（归一化类型, 参数名或 None）；默认参数已在外层剥掉。"""
    param = re.sub(r"\s+", " ", text).strip()
    array_match = re.match(
        r"^(.*?)\s*\*\s*([A-Za-z_]\w*)\s*((?:\[\s*\d*\s*\])+)$", param
    )
    if array_match and array_match.group(1).strip():
        # C 数组形参退化为指针：`char *p[]` -> `char**`；定义侧不输出参数名。
        stars = 1 + len(re.findall(r"\[", array_match.group(3)))
        return normalize_type(array_match.group(1) + "*" * stars), array_match.group(2)
    pointer_match = re.match(r"^(.*?)\s*\*\s*([A-Za-z_]\w*)$", param)
    if pointer_match and pointer_match.group(1).strip():
        return normalize_type(pointer_match.group(1) + "*"), pointer_match.group(2)
    named_match = re.match(r"^(.*?)\s+([A-Za-z_]\w*)$", param)
    if named_match and named_match.group(1).strip():
        return normalize_type(named_match.group(1)), named_match.group(2)
    return normalize_type(param), None


def parse_method_decl(statement: str) -> PureVirtualMethod:
    """解析一条方法声明（允许空白与换行，忽略 `virtual` / `override` / `= 0` / 默认参数）。"""
    stmt = re.sub(r"\s+", " ", statement).strip()
    stmt = re.sub(r"=\s*0\s*$", "", stmt).strip()
    stmt = re.sub(r"\boverride\s*$", "", stmt).strip()
    stmt = re.sub(
        r"^(?:(?:virtual|static|explicit|inline|constexpr)\s+)+", "", stmt
    ).strip()
    open_idx = stmt.find("(")
    if open_idx < 0:
        raise StubGenError(f"cannot find parameter list in declaration: {statement!r}")
    depth = 0
    close_idx = -1
    for idx in range(open_idx, len(stmt)):
        if stmt[idx] == "(":
            depth += 1
        elif stmt[idx] == ")":
            depth -= 1
            if depth == 0:
                close_idx = idx
                break
    if close_idx < 0:
        raise StubGenError(f"unbalanced parameter list in declaration: {statement!r}")
    tail = stmt[close_idx + 1 :].strip()
    tail = re.sub(r"\b(?:const|noexcept|final)\b", "", tail).strip()
    if tail:
        raise StubGenError(
            f"unsupported declaration tail {tail!r} in: {statement!r}"
        )
    head = stmt[:open_idx].strip()
    head_match = re.match(r"^(?P<ret>.*?)(?P<name>[A-Za-z_]\w*)$", head)
    if head_match is None or not head_match.group("ret").strip():
        raise StubGenError(
            f"cannot parse return type / method name in declaration: {statement!r}"
        )
    ret = normalize_type(head_match.group("ret"))
    name = head_match.group("name")
    args_part = stmt[open_idx + 1 : close_idx]
    types: list[str] = []
    named: list[str] = []
    for raw in split_top_level(args_part):
        without_default = raw.split("=", 1)[0]
        param = re.sub(r"\s+", " ", without_default).strip()
        if not param:
            continue
        type_only, param_name = split_param_type_name(param)
        types.append(type_only)
        named.append(f"{type_only} {param_name}" if param_name else type_only)
    return PureVirtualMethod(
        ret=ret,
        name=name,
        args_named=", ".join(named),
        args_types=", ".join(types),
        param_types=tuple(types),
    )


def parse_vendor_pure_virtuals(
    header_path: Path, profile: StubProfile = TRADER_PROFILE
) -> list[PureVirtualMethod]:
    text = strip_comments(read_text(header_path))
    body = extract_class_body(text, profile.vendor_class)
    methods: list[PureVirtualMethod] = []
    for statement in split_statements(body):
        compact = re.sub(r"\s+", " ", statement).strip()
        if not re.search(r"\)\s*(?:const\s*)?(?:noexcept\s*)?=\s*0\s*$", compact):
            continue
        methods.append(parse_method_decl(statement))
    if not methods:
        raise StubGenError(
            f"no pure virtual methods parsed from {profile.vendor_class} in {header_path}"
        )
    duplicates = _duplicate_names([method.name for method in methods])
    if duplicates:
        raise StubGenError(
            "duplicate pure virtual method names in vendor header: "
            + ", ".join(duplicates)
        )
    return methods


def parse_handwritten_methods(
    header_path: Path, profile: StubProfile = TRADER_PROFILE
) -> list[PureVirtualMethod]:
    raw = read_text(header_path)
    text = strip_comments(raw)
    if not re.search(
        r'#\s*include\s+"' + re.escape(profile.include_line) + r'"', text
    ):
        raise StubGenError(
            f'{header_path} must include "{profile.include_line}" inside class '
            f"{profile.fake_class}"
        )
    body = extract_class_body(text, profile.fake_class)
    methods: list[PureVirtualMethod] = []
    for statement in split_statements(body):
        compact = re.sub(r"\s+", " ", statement).strip()
        if not re.search(r"\)\s*(?:const\s*)?override\s*$", compact):
            continue
        methods.append(parse_method_decl(statement))
    duplicates = _duplicate_names([method.name for method in methods])
    if duplicates:
        raise StubGenError(
            "duplicate handwritten method declaration(s): " + ", ".join(duplicates)
        )
    return methods


def _duplicate_names(names: list[str]) -> list[str]:
    seen: set[str] = set()
    duplicates: set[str] = set()
    for name in names:
        if name in seen:
            duplicates.add(name)
        seen.add(name)
    return sorted(duplicates)


def build_stubs(
    vendor_methods: list[PureVirtualMethod],
    handwritten_methods: list[PureVirtualMethod],
    profile: StubProfile = TRADER_PROFILE,
) -> list[PureVirtualMethod]:
    vendor_names = {method.name for method in vendor_methods}
    unknown = [
        method.name
        for method in handwritten_methods
        if method.name not in vendor_names
    ]
    if unknown:
        raise StubGenError(
            "handwritten method(s) are not pure virtual methods of "
            f"{profile.vendor_class}: " + ", ".join(sorted(unknown))
        )
    handwritten_names = {method.name for method in handwritten_methods}
    stubs = [
        method for method in vendor_methods if method.name not in handwritten_names
    ]
    covered = handwritten_names | {method.name for method in stubs}
    missing = [method.name for method in vendor_methods if method.name not in covered]
    if missing:
        raise StubGenError(
            "pure virtual method(s) missing from generated + handwritten set: "
            + ", ".join(missing)
        )
    return stubs


# ---- 代码生成（输出与仓库 clang-format 21.x 一致） ---------------------------


def render_definition(
    method: PureVirtualMethod, profile: StubProfile = TRADER_PROFILE
) -> list[str]:
    prefix = f"{method.ret} {profile.fake_class}::{method.name}("
    params = list(method.param_types)
    is_void = method.ret == "void"
    if is_void:
        body_stmt = ""
        one_line = f"{prefix}{', '.join(params)}) {{}}"
        close_suffix = ") {}"
    else:
        body_stmt = "return nullptr;" if "*" in method.ret else "return 0;"
        one_line = f"{prefix}{', '.join(params)}) {{ {body_stmt} }}"
        close_suffix = ") {"
    if len(one_line) <= COLUMN_LIMIT:
        return [one_line]
    stored = f"{prefix}{', '.join(params)}{close_suffix}"
    if len(stored) <= COLUMN_LIMIT:
        return [stored] if is_void else [stored, f"    {body_stmt}", "}"]
    if not params:
        return [stored] if is_void else [stored, f"    {body_stmt}", "}"]
    # 对齐风格：第一个参数留在开括号行，其余参数对齐到开括号后（AlignAfterOpenBracket: Align）。
    if len(params) >= 2:
        first_line = f"{prefix}{params[0]},"
        if len(first_line) <= COLUMN_LIMIT:
            indent = " " * len(prefix)
            aligned = [first_line]
            for idx in range(1, len(params)):
                suffix = close_suffix if idx == len(params) - 1 else ","
                aligned.append(f"{indent}{params[idx]}{suffix}")
            if all(len(line) <= COLUMN_LIMIT for line in aligned):
                if is_void:
                    return aligned
                return aligned + [f"    {body_stmt}", "}"]
    # 放不下第一个参数：在 `(` 后换行，参数缩进 4；全部参数能挤一行时 BinPack 风格放一行。
    lines = [prefix]
    packed = f"    {', '.join(params)}{close_suffix}"
    if len(packed) <= COLUMN_LIMIT:
        lines.append(packed)
    else:
        for idx, param in enumerate(params):
            if idx < len(params) - 1:
                lines.append(f"    {param},")
            else:
                candidate = f"    {param}{close_suffix}"
                if len(candidate) <= COLUMN_LIMIT:
                    lines.append(candidate)
                else:
                    lines.append(f"    {param}")
                    lines.append(f"    {close_suffix.strip()}")
    if is_void:
        return lines
    return lines + [f"    {body_stmt}", "}"]


def render_inc(
    stubs: list[PureVirtualMethod], profile: StubProfile = TRADER_PROFILE
) -> str:
    lines = list(profile.banner) + [""]
    for method in stubs:
        lines.append(f"{method.ret} {method.name}({method.args_named}) override;")
    return "\n".join(lines) + "\n"


def render_cpp(
    stubs: list[PureVirtualMethod], profile: StubProfile = TRADER_PROFILE
) -> str:
    lines = list(profile.banner)
    lines += [
        "",
        f'#include "{profile.handwritten_header}"',
        "",
        "namespace dztrader::ctp::test {",
        "",
    ]
    for method in stubs:
        lines.extend(render_definition(method, profile))
        lines.append("")
    lines.append("}  // namespace dztrader::ctp::test")
    return "\n".join(lines) + "\n"


def render_outputs(
    stubs: list[PureVirtualMethod], profile: StubProfile = TRADER_PROFILE
) -> dict[str, str]:
    return {
        profile.stubs_inc: render_inc(stubs, profile),
        profile.stubs_cpp: render_cpp(stubs, profile),
    }


# ---- I/O 与 CLI -------------------------------------------------------------


def read_text(path: Path) -> str:
    data = path.read_bytes()
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        try:
            return data.decode("gb18030")
        except UnicodeDecodeError:
            return data.decode("utf-8", errors="replace")


def resolve_repo_path(raw: str) -> Path:
    path = Path(raw)
    if path.is_absolute():
        return path
    return REPO_ROOT / path


def _load(
    header_path: Path, out_dir: Path, profile: StubProfile = TRADER_PROFILE
) -> tuple[list[PureVirtualMethod], list[PureVirtualMethod], list[PureVirtualMethod]]:
    vendor_methods = parse_vendor_pure_virtuals(header_path, profile)
    handwritten_path = out_dir / profile.handwritten_header
    if not handwritten_path.is_file():
        raise FileNotFoundError(f"handwritten header not found: {handwritten_path}")
    handwritten_methods = parse_handwritten_methods(handwritten_path, profile)
    stubs = build_stubs(vendor_methods, handwritten_methods, profile)
    return vendor_methods, handwritten_methods, stubs


def _regen_command(profile: StubProfile) -> str:
    if profile.key == TRADER_PROFILE.key:
        return "run python3 scripts/gen_fake_ctp_stubs.py"
    return f"run python3 scripts/gen_fake_ctp_stubs.py --profile {profile.key}"


def generate(
    header_path: Path, out_dir: Path, profile: StubProfile = TRADER_PROFILE
) -> int:
    try:
        vendor_methods, handwritten_methods, stubs = _load(header_path, out_dir, profile)
    except StubGenError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"error: cannot read input: {exc}", file=sys.stderr)
        return 2
    outputs = render_outputs(stubs, profile)
    try:
        for name, content in outputs.items():
            (out_dir / name).write_text(content, encoding="utf-8", newline="\n")
    except OSError as exc:
        print(f"error: cannot write generated stubs: {exc}", file=sys.stderr)
        return 2
    print(
        f"OK: wrote {len(stubs)} stub(s) to {out_dir} "
        f"(pure_virtual={len(vendor_methods)} handwritten={len(handwritten_methods)} "
        f"generated={len(stubs)})"
    )
    return 0


def _extract_inc_names(content: str) -> list[str]:
    return re.findall(r"\b([A-Za-z_]\w*)\s*\([^;]*\)\s*override\s*;", content)


def _extract_cpp_names(content: str, profile: StubProfile = TRADER_PROFILE) -> list[str]:
    return re.findall(re.escape(profile.fake_class) + r"::([A-Za-z_]\w*)\s*\(", content)


def check(
    header_path: Path, out_dir: Path, profile: StubProfile = TRADER_PROFILE
) -> int:
    try:
        vendor_methods, handwritten_methods, stubs = _load(header_path, out_dir, profile)
    except StubGenError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"error: cannot read input: {exc}", file=sys.stderr)
        return 2
    expected_outputs = render_outputs(stubs, profile)
    expected_names = [method.name for method in stubs]
    expected_set = set(expected_names)
    failed = False
    regen_hint = _regen_command(profile)
    for name, expected in expected_outputs.items():
        path = out_dir / name
        if not path.is_file():
            print(
                f"FAILED: missing generated file: {path} ({regen_hint})"
            )
            failed = True
            continue
        try:
            actual = read_text(path)
        except OSError as exc:
            print(f"error: cannot read {path}: {exc}", file=sys.stderr)
            return 2
        if actual == expected:
            continue
        failed = True
        print(
            f"FAILED: {path} is stale or hand-edited ({regen_hint})"
        )
        actual_names = (
            _extract_inc_names(actual)
            if name == profile.stubs_inc
            else _extract_cpp_names(actual, profile)
        )
        missing = [method_name for method_name in expected_names if method_name not in set(actual_names)]
        extra = sorted(set(actual_names) - expected_set)
        if missing:
            print("  missing generated stub(s): " + ", ".join(missing))
        if extra:
            print("  unexpected stub(s): " + ", ".join(extra))
        if not missing and not extra:
            expected_lines = expected.splitlines()
            actual_lines = actual.splitlines()
            for lineno in range(max(len(expected_lines), len(actual_lines))):
                expected_line = (
                    expected_lines[lineno] if lineno < len(expected_lines) else "<eof>"
                )
                actual_line = (
                    actual_lines[lineno] if lineno < len(actual_lines) else "<eof>"
                )
                if expected_line != actual_line:
                    print(
                        f"  first difference at line {lineno + 1}: "
                        f"expected {expected_line!r}, got {actual_line!r}"
                    )
                    break
    if failed:
        return 1
    print(
        f"OK: fake CTP stubs match {header_path} "
        f"(pure_virtual={len(vendor_methods)} handwritten={len(handwritten_methods)} "
        f"generated={len(stubs)})"
    )
    return 0


# ---- 自测：迷你夹具头（临时目录，不碰工作区） -------------------------------


_FIXTURE_VENDOR_HEADER = """\
#ifndef FIXTURE_THOST_FTDCTRADERAPI_H_
#define FIXTURE_THOST_FTDCTRADERAPI_H_

class TRADER_API_EXPORT CThostFtdcTraderApi
{
public:
    static CThostFtdcTraderApi *CreateFtdcTraderApi(const char *pszFlowPath = "", bool bIsProductionMode = true);
    static const char *GetApiVersion();
    virtual void Release() = 0;
    virtual void Init() = 0;
    virtual const char *GetTradingDay() = 0;
    virtual int ReqMultiLine(
        CThostFtdcAlphaField *pAlpha,
        int nRequestID) =0;
    virtual int ReqTight(CThostFtdcBetaField* pBeta, int nRequestID) = 0;
    virtual void SubscribePublicTopic(THOST_TE_RESUME_TYPE nResumeType) = 0;
protected:
    ~CThostFtdcTraderApi(){};
};

#endif
"""

_FIXTURE_HANDWRITTEN_HEADER = """\
#ifndef FIXTURE_FAKE_TRADER_API_H_
#define FIXTURE_FAKE_TRADER_API_H_

#include <ThostFtdcTraderApi.h>

namespace dztrader::ctp::test {

class FakeTraderApi final : public CThostFtdcTraderApi {
public:
    explicit FakeTraderApi(FakeCtpBackend& backend);

    void Release() override;
    void Init() override;
    int ReqTight(CThostFtdcBetaField* pBeta, int nRequestID) override;

#include "fake_trader_api_stubs.inc"

private:
    FakeCtpBackend& backend_;
};

}  // namespace dztrader::ctp::test

#endif
"""

_FIXTURE_ADDED_METHOD = "    virtual int ReqAddedLater(int nRequestID) = 0;\n"

_FIXTURE_MD_VENDOR_HEADER = """\
#ifndef FIXTURE_THOST_FTDCMDAPI_H_
#define FIXTURE_THOST_FTDCMDAPI_H_

class MD_API_EXPORT CThostFtdcMdApi
{
public:
    static CThostFtdcMdApi *CreateFtdcMdApi(const char *pszFlowPath = "", const bool bIsUsingUdp=false, const bool bIsMulticast=false, bool bIsProductionMode=true);
    static const char *GetApiVersion();
    virtual void Release() = 0;
    virtual void Init() = 0;
    virtual int Join() = 0;
    virtual const char *GetTradingDay() = 0;
    virtual int SubscribeMarketData(char *ppInstrumentID[], int nCount) = 0;
    virtual int ReqUserLogin(CThostFtdcReqUserLoginField *pReqUserLoginField, int nRequestID) = 0;
protected:
    ~CThostFtdcMdApi(){};
};

#endif
"""

_FIXTURE_MD_HANDWRITTEN_HEADER = """\
#ifndef FIXTURE_FAKE_MD_API_H_
#define FIXTURE_FAKE_MD_API_H_

#include <ThostFtdcMdApi.h>

namespace dztrader::ctp::test {

class FakeMdApi final : public CThostFtdcMdApi {
public:
    explicit FakeMdApi(FakeMdBackend& backend);

    void Release() override;
    void Init() override;
    int ReqUserLogin(CThostFtdcReqUserLoginField* pReqUserLoginField, int nRequestID) override;

#include "fake_md_api_stubs.inc"

private:
    FakeMdBackend& backend_;
};

}  // namespace dztrader::ctp::test

#endif
"""


def _run_main(argv: list[str]) -> tuple[int, str, str]:
    stdout = io.StringIO()
    stderr = io.StringIO()
    with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
        rc = main(argv)
    return rc, stdout.getvalue(), stderr.getvalue()


def selftest() -> int:
    failures: list[str] = []

    def check_condition(condition: bool, label: str, detail: str = "") -> None:
        if condition:
            print(f"selftest ok: {label}")
        else:
            message = f"{label}: {detail}" if detail else label
            failures.append(message)
            print(f"selftest FAILED: {message}")

    with tempfile.TemporaryDirectory(prefix="gen_fake_ctp_stubs_selftest_") as tmp:
        root = Path(tmp)
        header = root / "fixture_trader_api.h"
        out_dir = root / "out"
        out_dir.mkdir()
        header.write_text(_FIXTURE_VENDOR_HEADER, encoding="utf-8", newline="\n")
        (out_dir / HANDWRITTEN_HEADER_NAME).write_text(
            _FIXTURE_HANDWRITTEN_HEADER, encoding="utf-8", newline="\n"
        )

        # 1) 解析夹具：`=0;` 无空格、`const char *GetTradingDay()`、多行声明都在集合内。
        try:
            vendor_methods = parse_vendor_pure_virtuals(header)
            names = [method.name for method in vendor_methods]
            check_condition(
                names
                == [
                    "Release",
                    "Init",
                    "GetTradingDay",
                    "ReqMultiLine",
                    "ReqTight",
                    "SubscribePublicTopic",
                ],
                "parses =0 / pointer-tight return / multiline declarations",
                f"got {names}",
            )
            get_trading_day = next(
                method for method in vendor_methods if method.name == "GetTradingDay"
            )
            check_condition(
                get_trading_day.ret == "const char*"
                and get_trading_day.param_types == (),
                "normalizes const char *GetTradingDay() return type",
                f"got ret={get_trading_day.ret!r} params={get_trading_day.param_types}",
            )
        except StubGenError as exc:
            check_condition(False, "parse fixture header", str(exc))

        # 2) 生成：手写集合排除，其余进 .inc / .cpp；定义省略参数名。
        rc, out, err = _run_main(
            ["--header", str(header), "--out-dir", str(out_dir)]
        )
        check_condition(
            rc == 0 and "generated=3" in out and "handwritten=3" in out,
            "generates remaining stubs only (6 pure - 3 handwritten = 3)",
            f"rc={rc} out={out!r} err={err!r}",
        )
        inc_path = out_dir / STUBS_INC_NAME
        cpp_path = out_dir / STUBS_CPP_NAME
        inc_text = inc_path.read_text(encoding="utf-8")
        cpp_text = cpp_path.read_text(encoding="utf-8")
        check_condition(
            "const char* GetTradingDay() override;" in inc_text
            and "int ReqMultiLine(CThostFtdcAlphaField* pAlpha, int nRequestID) override;"
            in inc_text
            and "void SubscribePublicTopic(THOST_TE_RESUME_TYPE nResumeType) override;"
            in inc_text,
            "in-class declarations carry vendor signatures",
            inc_text,
        )
        check_condition(
            not re.search(r"\b(Release|Init|ReqTight)\s*\(", inc_text)
            and not re.search(r"FakeTraderApi::(Release|Init|ReqTight)\s*\(", cpp_text),
            "handwritten overrides excluded from generated stubs",
            cpp_text,
        )
        check_condition(
            "const char* FakeTraderApi::GetTradingDay() { return nullptr; }" in cpp_text
            and "int FakeTraderApi::ReqMultiLine(CThostFtdcAlphaField*, int) { return 0; }"
            in cpp_text
            and "void FakeTraderApi::SubscribePublicTopic(THOST_TE_RESUME_TYPE) {}"
            in cpp_text,
            "out-of-class definitions omit parameter names and use typed bodies",
            cpp_text,
        )
        check_condition(
            inc_text.startswith("// 由 scripts/gen_fake_ctp_stubs.py 生成，勿手改。")
            and cpp_text.startswith("// 由 scripts/gen_fake_ctp_stubs.py 生成，勿手改。"),
            "generated files carry the do-not-edit banner",
        )

        # 3) 幂等：连跑两次字节一致。
        first_bytes = {name: (out_dir / name).read_bytes() for name in (STUBS_INC_NAME, STUBS_CPP_NAME)}
        rc, out, err = _run_main(
            ["--header", str(header), "--out-dir", str(out_dir)]
        )
        second_bytes = {name: (out_dir / name).read_bytes() for name in (STUBS_INC_NAME, STUBS_CPP_NAME)}
        check_condition(
            rc == 0 and first_bytes == second_bytes,
            "repeated generation is byte-identical",
            f"rc={rc} err={err!r}",
        )

        # 4) --check 绿；随后手动改一个字节应报红。
        rc, out, err = _run_main(["--header", str(header), "--out-dir", str(out_dir), "--check"])
        check_condition(
            rc == 0 and "OK: fake CTP stubs match" in out,
            "--check passes on freshly generated files",
            f"rc={rc} out={out!r} err={err!r}",
        )
        original_cpp = cpp_path.read_text(encoding="utf-8")
        cpp_path.write_text(original_cpp + "// tampered\n", encoding="utf-8", newline="\n")
        rc, out, err = _run_main(["--header", str(header), "--out-dir", str(out_dir), "--check"])
        check_condition(
            rc == 1 and "stale" in out,
            "--check rejects hand-edited generated file",
            f"rc={rc} out={out!r} err={err!r}",
        )
        cpp_path.write_text(original_cpp, encoding="utf-8", newline="\n")

        # 5) 厂商头新增纯虚方法：未重生成时 --check 报红并指出缺失方法；重生成后集合增长。
        extended_header = root / "fixture_trader_api_extended.h"
        extended_header.write_text(
            _FIXTURE_VENDOR_HEADER.replace(
                "protected:", _FIXTURE_ADDED_METHOD + "protected:"
            ),
            encoding="utf-8",
            newline="\n",
        )
        rc, out, err = _run_main(
            ["--header", str(extended_header), "--out-dir", str(out_dir), "--check"]
        )
        check_condition(
            rc == 1 and "ReqAddedLater" in out and "missing" in out,
            "new pure virtual method makes --check fail and names the gap",
            f"rc={rc} out={out!r} err={err!r}",
        )
        rc, out, err = _run_main(
            ["--header", str(extended_header), "--out-dir", str(out_dir)]
        )
        inc_extended = inc_path.read_text(encoding="utf-8")
        cpp_extended = cpp_path.read_text(encoding="utf-8")
        check_condition(
            rc == 0
            and "generated=4" in out
            and "int ReqAddedLater(int nRequestID) override;" in inc_extended
            and "int FakeTraderApi::ReqAddedLater(int) { return 0; }" in cpp_extended,
            "regeneration picks up the new pure virtual method",
            f"rc={rc} out={out!r} err={err!r}",
        )
        rc, out, err = _run_main(
            ["--header", str(extended_header), "--out-dir", str(out_dir), "--check"]
        )
        check_condition(
            rc == 0,
            "--check passes after regenerating for the new method",
            f"rc={rc} out={out!r} err={err!r}",
        )

        # 6) 手写声明不在厂商头纯虚集合 / 重复手写 -> 校验失败。
        bad_dir = root / "bad_out"
        bad_dir.mkdir()
        bad_header = bad_dir / HANDWRITTEN_HEADER_NAME
        bad_header.write_text(
            _FIXTURE_HANDWRITTEN_HEADER.replace(
                "    void Init() override;",
                "    void Init() override;\n    int ReqGhost() override;",
            ),
            encoding="utf-8",
            newline="\n",
        )
        rc, out, err = _run_main(
            ["--header", str(header), "--out-dir", str(bad_dir)]
        )
        check_condition(
            rc == 1 and "ReqGhost" in err,
            "unknown handwritten override rejected with a named error",
            f"rc={rc} out={out!r} err={err!r}",
        )
        bad_header.write_text(
            _FIXTURE_HANDWRITTEN_HEADER.replace(
                "    void Release() override;",
                "    void Release() override;\n    void Release() override;",
            ),
            encoding="utf-8",
            newline="\n",
        )
        rc, out, err = _run_main(
            ["--header", str(header), "--out-dir", str(bad_dir)]
        )
        check_condition(
            rc == 1 and "duplicate" in err and "Release" in err,
            "duplicate handwritten override rejected",
            f"rc={rc} out={out!r} err={err!r}",
        )

        # 7) MD profile：数组形参退化、FakeMdApi 签名/生成文件/--check。
        md_header = root / "fixture_md_api.h"
        md_out_dir = root / "md_out"
        md_out_dir.mkdir()
        md_header.write_text(_FIXTURE_MD_VENDOR_HEADER, encoding="utf-8", newline="\n")
        (md_out_dir / MD_PROFILE.handwritten_header).write_text(
            _FIXTURE_MD_HANDWRITTEN_HEADER, encoding="utf-8", newline="\n"
        )
        try:
            md_vendor_methods = parse_vendor_pure_virtuals(md_header, MD_PROFILE)
            md_names = [method.name for method in md_vendor_methods]
            check_condition(
                md_names
                == [
                    "Release",
                    "Init",
                    "Join",
                    "GetTradingDay",
                    "SubscribeMarketData",
                    "ReqUserLogin",
                ],
                "MD fixture parses pure virtual methods",
                f"got {md_names}",
            )
            subscribe_method = next(
                method for method in md_vendor_methods if method.name == "SubscribeMarketData"
            )
            check_condition(
                subscribe_method.param_types == ("char**", "int"),
                "MD array parameter decays to pointer without parameter name in definitions",
                f"got {subscribe_method.param_types}",
            )
        except StubGenError as exc:
            check_condition(False, "parse MD fixture header", str(exc))

        rc, out, err = _run_main(
            ["--profile", "md", "--header", str(md_header), "--out-dir", str(md_out_dir)]
        )
        check_condition(
            rc == 0 and "generated=3" in out and "handwritten=3" in out,
            "MD profile generates remaining stubs only (6 pure - 3 handwritten = 3)",
            f"rc={rc} out={out!r} err={err!r}",
        )
        md_inc_text = (md_out_dir / MD_PROFILE.stubs_inc).read_text(encoding="utf-8")
        md_cpp_text = (md_out_dir / MD_PROFILE.stubs_cpp).read_text(encoding="utf-8")
        check_condition(
            "const char* GetTradingDay() override;" in md_inc_text
            and "int SubscribeMarketData(char** ppInstrumentID, int nCount) override;"
            in md_inc_text
            and "int Join() override;" in md_inc_text,
            "MD in-class declarations use FakeMdApi profile signatures",
            md_inc_text,
        )
        check_condition(
            "int FakeMdApi::Join() { return 0; }" in md_cpp_text
            and "int FakeMdApi::SubscribeMarketData(char**, int) { return 0; }" in md_cpp_text
            and "void FakeMdApi::Release(" not in md_cpp_text,
            "MD out-of-class definitions omit parameter names and exclude handwritten overrides",
            md_cpp_text,
        )
        check_condition(
            md_inc_text.startswith(
                "// 由 scripts/gen_fake_ctp_stubs.py 生成，勿手改。\n"
                "// 契约: CThostFtdcMdApi 纯虚方法全集减去 fake_md_api.h 中的手写 override。"
            )
            and '#include "fake_md_api.h"' in md_cpp_text,
            "MD generated files carry the profile banner and handwritten header include",
        )
        rc, out, err = _run_main(
            [
                "--profile",
                "md",
                "--header",
                str(md_header),
                "--out-dir",
                str(md_out_dir),
                "--check",
            ]
        )
        check_condition(
            rc == 0 and "OK: fake CTP stubs match" in out,
            "MD profile --check passes on freshly generated files",
            f"rc={rc} out={out!r} err={err!r}",
        )

    if failures:
        print(f"selftest: {len(failures)} failure(s)")
        return 1
    print(
        "selftest OK: fixtures cover =0 / pointer-tight return / multiline parsing, "
        "handwritten exclusion, byte-identical regeneration, --check staleness, "
        "new pure virtual propagation, unknown/duplicate handwritten rejection, "
        "MD profile array decay / generated files / --check"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Generate FakeTraderApi / FakeMdApi pure-virtual stubs from the real CTP "
            "vendor headers (ADR 0085 / #906 / #1129)."
        ),
        epilog="exit codes: 0=ok, 1=validation failure, 2=argument/environment error",
    )
    parser.add_argument(
        "--profile",
        choices=("trader", "md", "all"),
        default=None,
        help=(
            "which fake library to generate/check (default: all; with --header/--out-dir "
            "default: trader)"
        ),
    )
    parser.add_argument(
        "--header",
        default=None,
        help=(
            "vendor header path (default: profile vendor header, repo-root relative)"
        ),
    )
    parser.add_argument(
        "--out-dir",
        default=None,
        help=(
            "directory holding fake_*_api.h and generated stubs "
            f"(default per profile: {DEFAULT_OUT_DIR}, repo-root relative)"
        ),
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="verify committed generated stubs without writing files",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run parser/generator fixtures in a temp directory without touching the workspace",
    )
    args = parser.parse_args(argv)

    if args.selftest:
        if (
            args.check
            or args.header is not None
            or args.out_dir is not None
            or args.profile is not None
        ):
            parser.error("--selftest takes no --check / --header / --out-dir / --profile")
        return selftest()

    profile_arg = args.profile
    if profile_arg is None:
        # 旧 CLI/夹具兼容：带 --header/--out-dir 时默认 trader；否则两端一起跑。
        profile_arg = (
            TRADER_PROFILE.key
            if (args.header is not None or args.out_dir is not None)
            else "all"
        )
    if profile_arg == "all" and (args.header is not None or args.out_dir is not None):
        parser.error("--header/--out-dir require --profile trader|md")
    selected = (
        [TRADER_PROFILE, MD_PROFILE]
        if profile_arg == "all"
        else [PROFILES[profile_arg]]
    )

    overall = 0
    for profile in selected:
        header_path = resolve_repo_path(args.header or profile.vendor_header)
        out_dir = resolve_repo_path(args.out_dir or profile.out_dir)
        if not header_path.is_file():
            print(f"error: vendor header not found: {header_path}", file=sys.stderr)
            return 2
        if not out_dir.is_dir():
            print(f"error: out-dir not found: {out_dir}", file=sys.stderr)
            return 2
        rc = check(header_path, out_dir, profile) if args.check else generate(
            header_path, out_dir, profile
        )
        if rc != 0:
            overall = rc
            if rc == 2:
                return 2
    return overall


if __name__ == "__main__":
    sys.exit(main())
