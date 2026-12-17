#!/usr/bin/env python3
"""gen_fake_ctp_stubs.py — 从真实 CTP 厂商头生成 FakeTraderApi 纯虚方法 stub（#906 / ADR 0085）

背景：测试用假 CTP 库以真实厂商头为编译契约，`FakeTraderApi` 必须实现
`CThostFtdcTraderApi` 的全部纯虚方法。实际用到的手写方法（计数以 `--check` 输出
与 `apps/ctp/tests/fake_ctp/fake_trader_api.h` 的 `override;` 声明为准，不在本注释
写死数字）写在 `apps/ctp/tests/fake_ctp/fake_trader_api.cpp`，其余方法由本脚本从
厂商头生成 stub，避免每次厂商头升级靠人肉抄 125+ 个签名。

契约（唯一真相源是厂商头，脚本里不抄方法名单）：
  1. 厂商头 `class [TRADER_API_EXPORT] CThostFtdcTraderApi` 类段内的全部纯虚方法
     （`= 0;` / `=0;`；返回类型指针紧贴函数名如 `const char *GetTradingDay()`；
     多行声明）为全集。官方头应得 140 个（名字唯一）；openctp TTS 头 133 个。
  2. 手写集合从 `<out-dir>/fake_trader_api.h` 的 `FakeTraderApi` 类内 `override;`
     声明解析；手写声明必须都对应厂商头的纯虚方法、无重复，手写 + 生成覆盖全部纯虚
     方法（无遗漏）。
  3. 生成 `<out-dir>/fake_trader_api_stubs.inc`（类体内声明）与
     `<out-dir>/fake_trader_api_stubs.cpp`（类外定义）。定义省略参数名，避免
     `-Wunused-parameter` / MSVC C4100；`int` 返回 0、`void` 空实现、指针返回 nullptr。
  4. 输出可重复生成（连跑两次字节一致，内容入库）。`.cpp` 按仓库 `.clang-format`
     （Google 风格、列宽 100、PointerAlignment Left）排版，过 clang-format 21.x 检查；
     `.inc` 不在 `scripts/preflight.sh` 的 clang-format 扫描面内（只扫 `.h` / `.cpp`），
     保持一行一个声明。

厂商头新增纯虚方法时：不重生成的 `FakeTraderApi` 变抽象类，`fake_trader_api.cpp` 的
`static_assert(!std::is_abstract_v<FakeTraderApi>)` 让假 CTP 库自身编译失败；`--check` 会更早
报出生成文件过期。

用法:
  python3 scripts/gen_fake_ctp_stubs.py
  python3 scripts/gen_fake_ctp_stubs.py --header <path> --out-dir <dir>
  python3 scripts/gen_fake_ctp_stubs.py --check
  python3 scripts/gen_fake_ctp_stubs.py --selftest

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
DEFAULT_HEADER = "third_party/ctp/linux/ThostFtdcTraderApi.h"
DEFAULT_OUT_DIR = "apps/ctp/tests/fake_ctp"
VENDOR_CLASS = "CThostFtdcTraderApi"
FAKE_CLASS = "FakeTraderApi"
HANDWRITTEN_HEADER_NAME = "fake_trader_api.h"
STUBS_INC_NAME = "fake_trader_api_stubs.inc"
STUBS_CPP_NAME = "fake_trader_api_stubs.cpp"
STUBS_INCLUDE_LINE = "fake_trader_api_stubs.inc"
COLUMN_LIMIT = 100

GENERATED_BANNER = (
    "// 由 scripts/gen_fake_ctp_stubs.py 生成，勿手改。",
    "// 契约: CThostFtdcTraderApi 纯虚方法全集减去 fake_trader_api.h 中的手写 override。",
)


class StubGenError(Exception):
    """解析或一致性校验失败（退出码 1）。"""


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


def parse_vendor_pure_virtuals(header_path: Path) -> list[PureVirtualMethod]:
    text = strip_comments(read_text(header_path))
    body = extract_class_body(text, VENDOR_CLASS)
    methods: list[PureVirtualMethod] = []
    for statement in split_statements(body):
        compact = re.sub(r"\s+", " ", statement).strip()
        if not re.search(r"\)\s*(?:const\s*)?(?:noexcept\s*)?=\s*0\s*$", compact):
            continue
        methods.append(parse_method_decl(statement))
    if not methods:
        raise StubGenError(
            f"no pure virtual methods parsed from {VENDOR_CLASS} in {header_path}"
        )
    duplicates = _duplicate_names([method.name for method in methods])
    if duplicates:
        raise StubGenError(
            "duplicate pure virtual method names in vendor header: "
            + ", ".join(duplicates)
        )
    return methods


def parse_handwritten_methods(header_path: Path) -> list[PureVirtualMethod]:
    raw = read_text(header_path)
    text = strip_comments(raw)
    if not re.search(
        r'#\s*include\s+"' + re.escape(STUBS_INCLUDE_LINE) + r'"', text
    ):
        raise StubGenError(
            f'{header_path} must include "{STUBS_INCLUDE_LINE}" inside class {FAKE_CLASS}'
        )
    body = extract_class_body(text, FAKE_CLASS)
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
            f"{VENDOR_CLASS}: " + ", ".join(sorted(unknown))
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


def render_definition(method: PureVirtualMethod) -> list[str]:
    prefix = f"{method.ret} FakeTraderApi::{method.name}("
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


def render_inc(stubs: list[PureVirtualMethod]) -> str:
    lines = list(GENERATED_BANNER) + [""]
    for method in stubs:
        lines.append(f"{method.ret} {method.name}({method.args_named}) override;")
    return "\n".join(lines) + "\n"


def render_cpp(stubs: list[PureVirtualMethod]) -> str:
    lines = list(GENERATED_BANNER)
    lines += ["", '#include "fake_trader_api.h"', "", "namespace dztrader::ctp::test {", ""]
    for method in stubs:
        lines.extend(render_definition(method))
        lines.append("")
    lines.append("}  // namespace dztrader::ctp::test")
    return "\n".join(lines) + "\n"


def render_outputs(stubs: list[PureVirtualMethod]) -> dict[str, str]:
    return {
        STUBS_INC_NAME: render_inc(stubs),
        STUBS_CPP_NAME: render_cpp(stubs),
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
    header_path: Path, out_dir: Path
) -> tuple[list[PureVirtualMethod], list[PureVirtualMethod], list[PureVirtualMethod]]:
    vendor_methods = parse_vendor_pure_virtuals(header_path)
    handwritten_path = out_dir / HANDWRITTEN_HEADER_NAME
    if not handwritten_path.is_file():
        raise FileNotFoundError(f"handwritten header not found: {handwritten_path}")
    handwritten_methods = parse_handwritten_methods(handwritten_path)
    stubs = build_stubs(vendor_methods, handwritten_methods)
    return vendor_methods, handwritten_methods, stubs


def generate(header_path: Path, out_dir: Path) -> int:
    try:
        vendor_methods, handwritten_methods, stubs = _load(header_path, out_dir)
    except StubGenError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"error: cannot read input: {exc}", file=sys.stderr)
        return 2
    outputs = render_outputs(stubs)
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


def _extract_cpp_names(content: str) -> list[str]:
    return re.findall(r"FakeTraderApi::([A-Za-z_]\w*)\s*\(", content)


def check(header_path: Path, out_dir: Path) -> int:
    try:
        vendor_methods, handwritten_methods, stubs = _load(header_path, out_dir)
    except StubGenError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"error: cannot read input: {exc}", file=sys.stderr)
        return 2
    expected_outputs = render_outputs(stubs)
    expected_names = [method.name for method in stubs]
    expected_set = set(expected_names)
    failed = False
    for name, expected in expected_outputs.items():
        path = out_dir / name
        if not path.is_file():
            print(
                f"FAILED: missing generated file: {path} "
                "(run python3 scripts/gen_fake_ctp_stubs.py)"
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
            f"FAILED: {path} is stale or hand-edited "
            "(run python3 scripts/gen_fake_ctp_stubs.py)"
        )
        actual_names = (
            _extract_inc_names(actual)
            if name == STUBS_INC_NAME
            else _extract_cpp_names(actual)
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

    if failures:
        print(f"selftest: {len(failures)} failure(s)")
        return 1
    print(
        "selftest OK: fixtures cover =0 / pointer-tight return / multiline parsing, "
        "handwritten exclusion, byte-identical regeneration, --check staleness, "
        "new pure virtual propagation, unknown/duplicate handwritten rejection"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Generate FakeTraderApi pure-virtual stubs from the real CTP trader header "
            "(ADR 0085 / #906)."
        ),
        epilog="exit codes: 0=ok, 1=validation failure, 2=argument/environment error",
    )
    parser.add_argument(
        "--header",
        default=None,
        help=f"vendor trader header path (default: {DEFAULT_HEADER}, repo-root relative)",
    )
    parser.add_argument(
        "--out-dir",
        default=None,
        help=(
            "directory holding fake_trader_api.h and generated stubs "
            f"(default: {DEFAULT_OUT_DIR}, repo-root relative)"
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
        if args.check or args.header is not None or args.out_dir is not None:
            parser.error("--selftest takes no --check / --header / --out-dir")
        return selftest()

    header_path = resolve_repo_path(args.header or DEFAULT_HEADER)
    out_dir = resolve_repo_path(args.out_dir or DEFAULT_OUT_DIR)
    if not header_path.is_file():
        print(f"error: vendor header not found: {header_path}", file=sys.stderr)
        return 2
    if not out_dir.is_dir():
        print(f"error: out-dir not found: {out_dir}", file=sys.stderr)
        return 2

    if args.check:
        return check(header_path, out_dir)
    return generate(header_path, out_dir)


if __name__ == "__main__":
    sys.exit(main())
