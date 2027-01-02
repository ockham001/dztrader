#!/usr/bin/env python3
r"""check_frontend_import_deps.py — 前端源码 import 必须声明 direct dependency（#1414）

## 为什么需要

#1373 的 Standards 审查发现：新增模块
`apps/webui/frontend/src/composables/codeMirrorGithubTheme.ts` 直接 import 了
`@codemirror/view` 与 `@lezer/highlight`，但这两包只经 `codemirror` 的传递依赖被
npm 提升到 `node_modules`，未在 `apps/webui/frontend/package.json` 的 `dependencies`
中声明。`vue-tsc` / `vite` / `npm ci` 都不会报错，只有人工审查发现；修复提交
`7ee2d55d` 才补声明。这类「源码直接 import 但只在传递依赖中」的形状是确定性违规，
不该依赖每次审查记得。

## 口径

- 扫描 `apps/webui/frontend/src/**/*.{ts,tsx,js,mjs,vue}`：
  - 静态 import：`import ... from '...'`、`import type ... from '...'`、副作用
    `import '...'`，以及构成同一静态依赖的 `export ... from '...'`；
  - 动态 import：`import('...')`（只认单个字符串字面量实参；变量实参 / 字符串拼接
    静态不可判定，跳过）；模板字符串 `${...}` 插值内的代码按同一口径递归扫描；
  - CommonJS `require('...')`（同上；模板插值内的 `require()` 也扫）。
- 忽略：相对路径（`.` 开头）、`@/` 别名、`node:` 内建（及任何 `scheme:` 形态）、
  `/` 开头的绝对资源、`#` 开头的 package imports 内部别名。
- 按**包名**比对：`specifier` 去掉子路径（`echarts/core` → `echarts`，
  `@codemirror/legacy-modes/mode/toml` → `@codemirror/legacy-modes`）；
  scoped 包取 `@scope/name` 两段。
- 直接依赖来源：`apps/webui/frontend/package.json` 的 `dependencies` /
  `devDependencies` / `optionalDependencies` / `peerDependencies` 四个字段的并集；
  其余字段（如 `bundledDependencies` / `overrides`）不算直接依赖声明。
  （与 `npm` 的 direct dependency 语义一致；测试文件 import 的 `vitest` /
  `@vue/test-utils` 在 devDependencies 中，同样通过。）
- `.vue` 只扫描 `<script>` 块（块内的注释/字符串交给 JS 词法扫描）；`<template>` /
  `<style>` 文本不参与扫描，避免把模板文案里的 `import` 当依赖。SFC 块匹配前先把
  HTML 注释 `<!-- ... -->` 按同长度抹平（保留换行），避免模板注释里的 `<template>` /
  `<style>` 字样破坏嵌套块深度配对、静默丢掉后面的 `<script>` 块。行号是文件绝对行号。
- 注释、字符串、模板字符串、正则字面量里的 `import` / `require` 字样**不计**——
  #1373 同类误报形状如 `/** 响应：200 {"from","to"} */`、测试断言里的
  `"import('@codemirror/lang-python')"` 字符串。
- 行号取**说明符字面量所在行**（多行 `import {\n ...\n} from 'pkg'` 报 `from` 那行），
  输出 `file:line: undeclared frontend dependency '<包名>'`。
- **不改** `package.json` / `package-lock.json` / ESLint 配置 / 已有检查；只读。
  不做版本区间校验、不检查 C++/Python 侧依赖。

## 输出与退出码

- 无违规：单行 `OK: ...` + exit 0。
- 有未声明包：逐条打印 `file:line: undeclared frontend dependency '<包名>'`，随后汇总
  `FAIL: ...` 与修复提示（在 `apps/webui/frontend/package.json` 声明 direct dep 并刷新
  lock），exit 1。
- 环境/输入错误（root 不存在、`src` 目录缺失、`package.json` 缺失/非法/字段类型不对、
  源文件读失败）：`error: ...` 到 stderr，exit 2（不静默放绿）。

用法:
  python3 scripts/check_frontend_import_deps.py
  python3 scripts/check_frontend_import_deps.py --root <repo-root>
  python3 scripts/check_frontend_import_deps.py --selftest

退出码: 0=通过, 1=存在未声明包, 2=环境/参数错误
"""

from __future__ import annotations

import argparse
import bisect
import json
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]

FRONTEND_REL = "apps/webui/frontend"
SRC_REL = f"{FRONTEND_REL}/src"
PACKAGE_JSON_REL = f"{FRONTEND_REL}/package.json"

SOURCE_SUFFIXES = (".ts", ".tsx", ".js", ".mjs", ".vue")
VUE_SUFFIX = ".vue"

# npm 语义中的 direct dependency 字段（四者并集）；其余字段（bundledDependencies /
# overrides / resolutions）不算声明。顺序固定，便于错误提示与自测。
DEPENDENCY_FIELDS = (
    "dependencies",
    "devDependencies",
    "optionalDependencies",
    "peerDependencies",
)

# `node:` 等 URL scheme：npm 包名不允许含 `:`，含 scheme 的说明符不是包。
_SCHEME_RE = re.compile(r"^[A-Za-z][A-Za-z0-9+.-]*:")
_IDENT_EXTRA = "_$"


class CheckError(Exception):
    """环境/输入错误（exit 2）。"""


@dataclass(frozen=True)
class ImportSpec:
    """一处静态/动态模块说明符；line 为说明符字面量的 1-based 行号。"""

    specifier: str
    line: int


@dataclass(frozen=True)
class Violation:
    path: str
    line: int
    package: str


@dataclass(frozen=True)
class Analysis:
    files: int
    specifiers: int
    ignored: int
    packages: int
    declared: int
    violations: tuple[Violation, ...]


# ---------------------------------------------------------------------------
# package.json 直接依赖


def load_declared_packages(root: Path) -> set[str]:
    """读取 frontend package.json 四个 direct dependency 字段的包名并集。"""
    path = root / PACKAGE_JSON_REL
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise CheckError(f"cannot read frontend package.json at {path}: {exc}") from exc
    try:
        data = json.loads(text)
    except json.JSONDecodeError as exc:
        raise CheckError(f"invalid JSON in frontend package.json at {path}: {exc}") from exc
    if not isinstance(data, dict):
        raise CheckError(f"frontend package.json must be a JSON object: {path}")
    declared: set[str] = set()
    for field in DEPENDENCY_FIELDS:
        section = data.get(field)
        if section is None:
            continue
        if not isinstance(section, dict):
            raise CheckError(
                f"frontend package.json field '{field}' must be an object: {path}"
            )
        declared.update(str(name) for name in section)
    return declared


# ---------------------------------------------------------------------------
# 说明符 → 包名


def package_name(specifier: str) -> str | None:
    """返回说明符对应的 npm 包名；非包说明符（相对/别名/内建/绝对资源）返回 None。"""
    if not specifier:
        return None
    if specifier.startswith(("./", "../", ".", "@/", "/", "#")):
        return None
    if _SCHEME_RE.match(specifier):
        return None
    if specifier.startswith("@"):
        parts = specifier.split("/")
        if len(parts) < 2 or not parts[0][1:] or not parts[1]:
            return None
        return f"{parts[0]}/{parts[1]}"
    return specifier.split("/", 1)[0]


# ---------------------------------------------------------------------------
# 源码词法扫描（注释 / 字符串 / 模板串 / 正则不参与 import 识别）


class _LineMap:
    def __init__(self, text: str) -> None:
        starts = [0]
        for index, char in enumerate(text):
            if char == "\n":
                starts.append(index + 1)
        self._starts = starts

    def line_of(self, offset: int) -> int:
        return bisect.bisect_right(self._starts, offset)


def _is_ident_start(char: str) -> bool:
    return char.isalpha() or char in _IDENT_EXTRA


def _is_ident_char(char: str) -> bool:
    return char.isalnum() or char in _IDENT_EXTRA


def _ident_end(text: str, start: int) -> int:
    end = start + 1
    length = len(text)
    while end < length and _is_ident_char(text[end]):
        end += 1
    return end


def _skip_ws_comments(text: str, index: int) -> int:
    length = len(text)
    while index < length:
        char = text[index]
        if char in " \t\r\n\f\v":
            index += 1
            continue
        if char == "/" and index + 1 < length and text[index + 1] == "/":
            newline = text.find("\n", index + 2)
            index = length if newline < 0 else newline + 1
            continue
        if char == "/" and index + 1 < length and text[index + 1] == "*":
            end = text.find("*/", index + 2)
            index = length if end < 0 else end + 2
            continue
        break
    return index


def _string_end(text: str, start: int) -> int | None:
    """从单/双引号位置找闭合引号之后；普通字符串不能跨行，跨行/未闭合返回 None。"""
    quote = text[start]
    length = len(text)
    index = start + 1
    while index < length:
        char = text[index]
        if char == "\\":
            index += 2
            continue
        if char == quote:
            return index + 1
        if char in "\r\n":
            return None
        index += 1
    return None


def _consume_string(text: str, start: int) -> int:
    """跳过普通字符串；未闭合（例如 JSX 文本里的撇号）时只前进一个字符。"""
    end = _string_end(text, start)
    return end if end is not None else start + 1


def _string_content(text: str, start: int) -> tuple[str, int]:
    end = _string_end(text, start)
    if end is None:
        return "", start + 1
    return text[start + 1 : end - 1], end


def _skip_braced(text: str, index: int) -> int:
    """从 `${` 之后开始跳过一次模板表达式，返回匹配的 `}` 之后。"""
    length = len(text)
    depth = 1
    while index < length:
        char = text[index]
        if char in "'\"":
            index = _consume_string(text, index)
            continue
        if char == "`":
            index = _skip_template(text, index)
            continue
        if char == "/" and index + 1 < length and text[index + 1] == "/":
            newline = text.find("\n", index + 2)
            index = length if newline < 0 else newline + 1
            continue
        if char == "/" and index + 1 < length and text[index + 1] == "*":
            end = text.find("*/", index + 2)
            index = length if end < 0 else end + 2
            continue
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return index + 1
        index += 1
    return length


def _skip_template(text: str, start: int) -> int:
    length = len(text)
    index = start + 1
    while index < length:
        char = text[index]
        if char == "\\":
            index += 2
            continue
        if char == "`":
            return index + 1
        if char == "$" and index + 1 < length and text[index + 1] == "{":
            index = _skip_braced(text, index + 2)
            continue
        index += 1
    return length


_REGEX_PRECEDERS = set("([{,;:=!?&|+-*%^~<>")
_REGEX_KEYWORDS = {
    "return",
    "typeof",
    "instanceof",
    "in",
    "of",
    "new",
    "delete",
    "void",
    "case",
    "do",
    "else",
    "yield",
    "await",
    "throw",
}


def _skip_regex(text: str, start: int) -> int | None:
    """尝试跳过正则字面量；不像正则（换行前未闭合）时返回 None。"""
    length = len(text)
    index = start + 1
    in_class = False
    while index < length:
        char = text[index]
        if char == "\\":
            index += 2
            continue
        if char == "\n":
            return None
        if char == "[":
            in_class = True
        elif char == "]":
            in_class = False
        elif char == "/" and not in_class:
            index += 1
            while index < length and text[index].isalpha():
                index += 1
            return index
        index += 1
    return None


def _scan_clause_for_from(
    text: str, start: int, add
) -> tuple[bool, int]:
    """在 import/export 子句里找 `from 'spec'`；命中即 add，返回 (是否命中, 扫描结束位置)。"""
    length = len(text)
    index = start
    depth = 0
    seen_close = False
    while index < length:
        index = _skip_ws_comments(text, index)
        if index >= length:
            return False, index
        char = text[index]
        if depth == 0 and seen_close:
            # `}` 闭合子句之后只接受 `from 'spec'`；其它（如无 from 的聚合导出）立刻停。
            if not _is_ident_start(char):
                return False, index
            end = _ident_end(text, index)
            if text[index:end] != "from":
                return False, index
            spec_at = _skip_ws_comments(text, end)
            if spec_at < length and text[spec_at] in "'\"":
                spec, after = _string_content(text, spec_at)
                add(spec_at, spec)
                return True, after
            return False, end
        if char == "{":
            depth += 1
            index += 1
            continue
        if char == "}":
            if depth == 0:
                return False, index
            depth -= 1
            index += 1
            if depth == 0:
                seen_close = True
            continue
        if char == "*":
            index += 1
            continue
        if char == ",":
            index += 1
            continue
        if _is_ident_start(char):
            end = _ident_end(text, index)
            word = text[index:end]
            if word == "from" and depth == 0:
                spec_at = _skip_ws_comments(text, end)
                if spec_at < length and text[spec_at] in "'\"":
                    spec, after = _string_content(text, spec_at)
                    add(spec_at, spec)
                    return True, after
                return False, end
            index = end
            continue
        # 其它字符（`;` `=` `(` `)` 字符串等）说明不是可识别的 from 子句，交回主扫描。
        return False, index
    return False, index


def _call_tail_ok(text: str, after_string: int) -> bool:
    """字符串字面量实参之后必须是调用收尾（`)` 或可选实参 `,`），排除 `'a' + 'b'` 拼接。"""
    tail = _skip_ws_comments(text, after_string)
    return tail >= len(text) or text[tail] in "),"


def _try_import(text: str, after_word: int, add) -> int:
    """处理 `import` 关键字之后的形态，返回主扫描继续的位置。"""
    length = len(text)
    index = _skip_ws_comments(text, after_word)
    if index >= length:
        return after_word
    char = text[index]
    if char in "'\"":
        spec, after = _string_content(text, index)
        add(index, spec)
        return after
    if char == "(":
        arg = _skip_ws_comments(text, index + 1)
        if arg < length and text[arg] in "'\"":
            spec, after = _string_content(text, arg)
            if _call_tail_ok(text, after):
                add(arg, spec)
            return after
        # 非字面量实参（变量/拼接）：静态不可判定，跳过 `(` 后继续扫其余代码。
        return index + 1
    if char == ".":
        # import.meta
        return index + 1
    _, end = _scan_clause_for_from(text, index, add)
    return max(end, after_word)


def _try_export(text: str, after_word: int, add) -> int:
    """只在 `export * ...` / `export { ... }` / `export type { ... }` 后再导出时检查。"""
    length = len(text)
    index = _skip_ws_comments(text, after_word)
    if index >= length:
        return after_word
    if _is_ident_start(text[index]):
        end = _ident_end(text, index)
        if text[index:end] == "type":
            index = _skip_ws_comments(text, end)
        else:
            return after_word
    if index >= length:
        return after_word
    if text[index] in "*{":
        _, end = _scan_clause_for_from(text, index, add)
        return max(end, after_word)
    return after_word


def _template_expr_ranges(
    text: str, start: int, limit: int
) -> tuple[list[tuple[int, int]], int]:
    """模板字符串 `${...}` 插值的内容区间（不含 `${` 与 `}`）及模板结束后的位置。"""
    ranges: list[tuple[int, int]] = []
    index = start + 1
    while index < limit:
        char = text[index]
        if char == "\\":
            index += 2
            continue
        if char == "`":
            return ranges, index + 1
        if char == "$" and index + 1 < limit and text[index + 1] == "{":
            after = _skip_braced(text, index + 2)
            expr_end = after - 1 if after > index + 2 else after
            ranges.append((index + 2, expr_end))
            index = after
            continue
        index += 1
    return ranges, limit


def _scan_range(text: str, start: int, limit: int, add) -> None:
    """扫描 [start, limit) 内的 JS/TS 代码；模板 `${...}` 插值递归扫描。"""
    index = start
    prev_char: str | None = None
    prev_word: str | None = None
    while index < limit:
        char = text[index]
        if char in " \t\r\n\f\v":
            index += 1
            continue
        if char == "/" and index + 1 < limit and text[index + 1] == "/":
            newline = text.find("\n", index + 2)
            index = limit if newline < 0 else min(newline + 1, limit)
            continue
        if char == "/" and index + 1 < limit and text[index + 1] == "*":
            end = text.find("*/", index + 2)
            index = limit if end < 0 else min(end + 2, limit)
            continue
        if char in "'\"":
            index = _consume_string(text, index)
            prev_char = char
            prev_word = None
            continue
        if char == "`":
            expr_ranges, after = _template_expr_ranges(text, index, limit)
            for expr_start, expr_end in expr_ranges:
                if expr_end > expr_start:
                    _scan_range(text, expr_start, expr_end, add)
            index = after
            prev_char = "`"
            prev_word = None
            continue
        if char == "/" and (
            prev_char is None
            or prev_char in _REGEX_PRECEDERS
            or prev_word in _REGEX_KEYWORDS
        ):
            regex_end = _skip_regex(text, index)
            if regex_end is not None and regex_end <= limit:
                index = regex_end
                prev_char = "/"
                prev_word = None
                continue
        if _is_ident_start(char):
            end = _ident_end(text, index)
            if end > limit:
                end = limit
            word = text[index:end]
            if word == "import" and prev_char != ".":
                index = _try_import(text, end, add)
                prev_char = "x"
                prev_word = None
                continue
            if word == "export" and prev_char != ".":
                index = _try_export(text, end, add)
                prev_char = "x"
                prev_word = None
                continue
            if word == "require" and prev_char != ".":
                paren = _skip_ws_comments(text, end)
                if paren < limit and text[paren] == "(":
                    arg = _skip_ws_comments(text, paren + 1)
                    if arg < limit and text[arg] in "'\"":
                        spec, after = _string_content(text, arg)
                        if _call_tail_ok(text, after):
                            add(arg, spec)
                        index = after
                        prev_char = "'"
                        prev_word = None
                        continue
            index = end
            prev_char = word[-1]
            prev_word = word
            continue
        index += 1
        prev_char = char
        prev_word = None


def scan_specifiers(text: str, line_of) -> list[ImportSpec]:
    """从 JS/TS 代码文本里抽取静态 import / 动态 import() / require() / 再导出说明符。"""
    specs: list[ImportSpec] = []

    def add(position: int, specifier: str) -> None:
        specs.append(ImportSpec(specifier, line_of(position)))

    _scan_range(text, 0, len(text), add)
    return specs


# ---------------------------------------------------------------------------
# .vue 只保留 <script> 块（长度与换行不变，行号仍为文件绝对行号）


_SFC_OPEN_RE = re.compile(r"<(script|template|style)\b[^>]*>", re.IGNORECASE)
_VUE_SCRIPT_CLOSE_RE = re.compile(r"</script\s*>", re.IGNORECASE)


def _mask_html_comments(text: str) -> str:
    """把 HTML 注释 `<!-- ... -->` 抹成空格（保留换行与长度），供 SFC 块配对扫描。"""
    if "<!--" not in text:
        return text
    chars = list(text)
    length = len(text)
    index = 0
    while True:
        start = text.find("<!--", index)
        if start < 0:
            break
        end = text.find("-->", start + 4)
        end = length if end < 0 else end + 3
        for pos in range(start, end):
            if chars[pos] != "\n":
                chars[pos] = " "
        index = end
    return "".join(chars)


def vue_script_code(text: str) -> str:
    """把 `.vue` 的 <template>/<style> 与标签本身抹成空格（保留换行），只留 <script> 内容。"""
    length = len(text)
    scan_text = _mask_html_comments(text)
    keep: list[tuple[int, int]] = []
    pos = 0
    while pos < length:
        match = _SFC_OPEN_RE.search(scan_text, pos)
        if match is None:
            break
        tag = match.group(1).lower()
        if tag == "script":
            close = _VUE_SCRIPT_CLOSE_RE.search(scan_text, match.end())
            end = close.start() if close is not None else length
            keep.append((match.end(), end))
            pos = close.end() if close is not None else length
            continue
        # template / style 可能嵌套同名标签，按深度配对跳过整块。
        depth = 1
        scan = match.end()
        nested = re.compile(rf"<{tag}\b[^>]*>|</{tag}\s*>", re.IGNORECASE)
        while depth > 0 and scan < length:
            token = nested.search(scan_text, scan)
            if token is None:
                scan = length
                break
            depth += -1 if token.group(0).startswith("</") else 1
            scan = token.end()
        pos = scan
    masked = ["\n" if ch == "\n" else " " for ch in text]
    for start, end in keep:
        masked[start:end] = list(text[start:end])
    return "".join(masked)


# ---------------------------------------------------------------------------
# 扫描与判定


def analyze_root(root: Path) -> Analysis:
    declared = load_declared_packages(root)
    src = root / SRC_REL
    if not src.is_dir():
        raise CheckError(f"frontend src directory not found: {src}")
    files = sorted(
        path
        for path in src.rglob("*")
        if path.is_file() and path.suffix in SOURCE_SUFFIXES
    )
    violations: list[Violation] = []
    files_scanned = 0
    specifier_count = 0
    ignored_count = 0
    package_count = 0
    for path in files:
        rel = path.relative_to(root).as_posix()
        try:
            text = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as exc:
            raise CheckError(f"cannot read frontend source file {rel}: {exc}") from exc
        code = vue_script_code(text) if path.suffix == VUE_SUFFIX else text
        line_map = _LineMap(code)
        specs = scan_specifiers(code, line_map.line_of)
        files_scanned += 1
        for spec in specs:
            specifier_count += 1
            package = package_name(spec.specifier)
            if package is None:
                ignored_count += 1
                continue
            package_count += 1
            if package not in declared:
                violations.append(Violation(rel, spec.line, package))
    violations.sort(key=lambda item: (item.path, item.line, item.package))
    return Analysis(
        files=files_scanned,
        specifiers=specifier_count,
        ignored=ignored_count,
        packages=package_count,
        declared=len(declared),
        violations=tuple(violations),
    )


# ---------------------------------------------------------------------------
# 自测夹具


def _write_fixture(
    root: Path,
    package_json: object,
    files: dict[str, str],
    *,
    include_package: bool = True,
    create_src: bool = True,
) -> None:
    frontend = root / FRONTEND_REL
    if include_package:
        frontend.mkdir(parents=True, exist_ok=True)
        if isinstance(package_json, str):
            (frontend / "package.json").write_text(package_json, encoding="utf-8")
        else:
            (frontend / "package.json").write_text(
                json.dumps(package_json), encoding="utf-8"
            )
    if create_src:
        (frontend / "src").mkdir(parents=True, exist_ok=True)
    for rel, content in files.items():
        path = frontend / "src" / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")


def _run_checker(root: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(Path(__file__).resolve()), "--root", str(root)],
        capture_output=True,
        text=True,
    )


def selftest() -> int:
    """临时目录夹具自测：真实子进程断言退出码与输出（不碰工作区）。"""
    failures: list[str] = []
    case_count = 0

    def check(
        name: str,
        package_json: object,
        files: dict[str, str],
        expected_rc: int,
        *,
        contains: list[str] | None = None,
        not_contains: list[str] | None = None,
        include_package: bool = True,
        create_src: bool = True,
    ) -> None:
        nonlocal case_count
        case_count += 1
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write_fixture(
                root,
                package_json,
                files,
                include_package=include_package,
                create_src=create_src,
            )
            proc = _run_checker(root)
            combined = proc.stdout + proc.stderr
            ok = proc.returncode == expected_rc
            if ok and contains:
                ok = all(fragment in combined for fragment in contains)
            if ok and not_contains:
                ok = all(fragment not in combined for fragment in not_contains)
            if not ok:
                failures.append(
                    f"case {case_count} ({name}): expected rc={expected_rc}, "
                    f"contains={contains!r}, not_contains={not_contains!r}; "
                    f"got rc={proc.returncode}, stdout={proc.stdout.strip()!r}, "
                    f"stderr={proc.stderr.strip()!r}"
                )

    # ① 四个 direct dependency 字段 + 相对/别名/node:/绝对资源 + scoped 子路径 + 声明过的
    #    动态 import/require + .vue 只扫 script 块 → 全绿。
    check(
        "declared across four fields + ignored specifiers + vue script",
        {
            "dependencies": {
                "vue": "^3.5.0",
                "vue-router": "^4.4.0",
                "echarts": "^5.6.0",
                "@codemirror/view": "^6.44.3",
                "@codemirror/legacy-modes": "^6.5.5",
            },
            "devDependencies": {
                "vitest": "^2.1.9",
                "@vue/test-utils": "^2.4.11",
            },
            "optionalDependencies": {"fsevents": "^2.3.0"},
            "peerDependencies": {"react": "^18.0.0"},
        },
        {
            "App.vue": (
                "<template>\n"
                "  <div>import fake from 'template-only'</div>\n"
                "</template>\n"
                "<script setup lang=\"ts\">\n"
                "import { ref } from 'vue'\n"
                "import { describe } from 'vitest'\n"
                "import { mount } from '@vue/test-utils'\n"
                "import { use } from 'echarts/core'\n"
                "import { EditorView } from '@codemirror/view'\n"
                "import { toml } from '@codemirror/legacy-modes/mode/toml'\n"
                "import fsevents from 'fsevents'\n"
                "import React from 'react'\n"
                "import './x.css'\n"
                "import Comp from '@/components/Comp.vue'\n"
                "import { readFileSync } from 'node:fs'\n"
                "import logo from '/assets/logo.png'\n"
                "</script>\n"
            ),
            "router.ts": (
                "const lazy = () => import('vue-router')\n"
                "const legacy = require('vue')\n"
                "const meta = import.meta.url\n"
            ),
        },
        expected_rc=0,
        contains=["OK:", "0 undeclared"],
        not_contains=["template-only", "FAIL"],
    )

    # ② #1373 真实反例：只声明 codemirror（+ state），直接 import view / lezer → 红且
    #    报 file:line + 包名。
    check(
        "#1373 real counterexample: transitive-only view/lezer are undeclared",
        {
            "dependencies": {
                "codemirror": "^6.0.2",
                "@codemirror/state": "^6.7.6",
            }
        },
        {
            "composables/codeMirrorGithubTheme.ts": (
                "import { EditorView } from '@codemirror/view'\n"
                "import { EditorState } from '@codemirror/state'\n"
                "import { HighlightStyle } from '@lezer/highlight'\n"
            ),
        },
        expected_rc=1,
        contains=[
            "apps/webui/frontend/src/composables/codeMirrorGithubTheme.ts:1: "
            "undeclared frontend dependency '@codemirror/view'",
            "apps/webui/frontend/src/composables/codeMirrorGithubTheme.ts:3: "
            "undeclared frontend dependency '@lezer/highlight'",
            "FAIL:",
        ],
        not_contains=["undeclared frontend dependency '@codemirror/state'"],
    )

    # ③ #1373 修复后形状：view / lezer 进 dependencies → 绿。
    check(
        "#1373 fixed shape: declared view/lezer pass",
        {
            "dependencies": {
                "codemirror": "^6.0.2",
                "@codemirror/view": "^6.44.3",
                "@codemirror/state": "^6.7.6",
                "@lezer/highlight": "^1.2.5",
            }
        },
        {
            "composables/codeMirrorGithubTheme.ts": (
                "import { EditorView } from '@codemirror/view'\n"
                "import { EditorState } from '@codemirror/state'\n"
                "import { HighlightStyle } from '@lezer/highlight'\n"
            ),
        },
        expected_rc=0,
        contains=["OK:"],
    )

    # ④ 未声明的 scoped 子路径：报包名根（不是整串）。
    check(
        "undeclared scoped subpath reports package root",
        {"dependencies": {}},
        {"bad.ts": "import { x } from '@scope/pkg/deep/path'\n"},
        expected_rc=1,
        contains=["apps/webui/frontend/src/bad.ts:1: undeclared frontend dependency '@scope/pkg'"],
        not_contains=["@scope/pkg/deep"],
    )

    # ⑤ 动态 import / require 未声明报行号（含模板 ${...} 插值内）；变量实参、相对路径与
    #    字符串拼接实参不报。
    check(
        "dynamic import and require undeclared report lines",
        {"dependencies": {"vue-router": "^4.4.0"}},
        {
            "dyn.ts": (
                "const lazy = () => import('vue-router')\n"
                "const dyn = await import('@scope/missing/sub')\n"
                "const local = await import('./x')\n"
                "const req = require('left-pad')\n"
                "const dynamicArg = await import(name)\n"
                "const interp = `${await import('interp-pkg')}`\n"
                "const interpReq = `${require('interp-req')}`\n"
                "const concat = await import('a' + 'b')\n"
                "const concatReq = require('c' + 'd')\n"
            )
        },
        expected_rc=1,
        contains=[
            "apps/webui/frontend/src/dyn.ts:2: undeclared frontend dependency '@scope/missing'",
            "apps/webui/frontend/src/dyn.ts:4: undeclared frontend dependency 'left-pad'",
            "apps/webui/frontend/src/dyn.ts:6: undeclared frontend dependency 'interp-pkg'",
            "apps/webui/frontend/src/dyn.ts:7: undeclared frontend dependency 'interp-req'",
        ],
        not_contains=[
            "undeclared frontend dependency 'vue-router'",
            "undeclared frontend dependency 'name'",
            "undeclared frontend dependency 'a'",
            "undeclared frontend dependency 'c'",
        ],
    )

    # ⑥ 注释 / 字符串 / 模板串 / 正则里的假 import 不误报（含 {"from","to"} 形状）。
    check(
        "comments strings templates regex do not false-positive",
        {"dependencies": {"vue": "^3.5.0"}},
        {
            "fake.ts": (
                "// import x from 'commented-out'\n"
                "/* import y from 'blocked-out' */\n"
                "/** `POST .../files/move` 响应：200 `{\"from\",\"to\"}` */\n"
                "const s = \"import('string-fake')\"\n"
                "const t = `import z from 'template-fake'`\n"
                "const re = /(\"[^\"]*\")|('[^']*')/g\n"
                "import { ref } from 'vue'\n"
            )
        },
        expected_rc=0,
        contains=["OK:"],
        not_contains=["commented-out", "blocked-out", "string-fake", "template-fake"],
    )

    # ⑦ .vue 模板文案不扫、HTML 注释里的 <template>/<style> 字样不破坏块配对、多 <script>
    #    块行号为绝对行号。
    check(
        "vue template ignored and second script block line number",
        {"dependencies": {}},
        {
            "components/Foo.vue": (
                "<!-- <template #header> 说明：文本里也有 <style> 字样 -->\n"
                "<template>\n"
                "  <div>import fake from 'template-only'</div>\n"
                "</template>\n"
                "\n"
                "<script lang=\"ts\">\n"
                "export const a = 1\n"
                "</script>\n"
                "\n"
                "<script setup lang=\"ts\">\n"
                "// 自己的 <script setup> 说明：<script> 字样不应干扰块解析\n"
                "import { ref } from 'vue'\n"
                "</script>\n"
            )
        },
        expected_rc=1,
        contains=[
            "apps/webui/frontend/src/components/Foo.vue:12: "
            "undeclared frontend dependency 'vue'"
        ],
        not_contains=["template-only"],
    )

    # ⑧ 多行静态 import / import type / export-from / 副作用 / 命名空间 / export * as：
    #    报说明符所在行；require 的字符串拼接实参跳过。
    check(
        "multiline import type and re-export specifiers report specifier line",
        {"dependencies": {}},
        {
            "imports.ts": (
                "import {\n"
                "  a,\n"
                "  b,\n"
                "} from 'multi-pkg'\n"
                "import type { T } from 'type-pkg'\n"
                "export { x } from 'reexport-pkg'\n"
                "export type { Y } from 'reexport-missing'\n"
                "export * from 'star-missing'\n"
                "import 'side-missing'\n"
                "import * as ns from 'ns-missing'\n"
                "export * as re from 'export-ns-missing'\n"
                "const concat = require('x' + 'y')\n"
                "export const onExport = 1\n"
            )
        },
        expected_rc=1,
        contains=[
            "apps/webui/frontend/src/imports.ts:4: undeclared frontend dependency 'multi-pkg'",
            "apps/webui/frontend/src/imports.ts:5: undeclared frontend dependency 'type-pkg'",
            "apps/webui/frontend/src/imports.ts:6: undeclared frontend dependency 'reexport-pkg'",
            "apps/webui/frontend/src/imports.ts:7: undeclared frontend dependency 'reexport-missing'",
            "apps/webui/frontend/src/imports.ts:8: undeclared frontend dependency 'star-missing'",
            "apps/webui/frontend/src/imports.ts:9: undeclared frontend dependency 'side-missing'",
            "apps/webui/frontend/src/imports.ts:10: undeclared frontend dependency 'ns-missing'",
            "apps/webui/frontend/src/imports.ts:11: undeclared frontend dependency 'export-ns-missing'",
        ],
        not_contains=["undeclared frontend dependency 'x'"],
    )

    # ⑨ .js / .mjs / .tsx 也被扫描（.tsx 的 JSX 文本撇号不吞后续 import）。
    check(
        "js mjs tsx extensions are scanned",
        {"dependencies": {}},
        {
            "a.js": "import { x } from 'pkg-js'\n",
            "b.mjs": "import { y } from 'pkg-mjs'\n",
            "c.tsx": (
                "import { z } from 'pkg-tsx'\n"
                "export const C = () => <div>don't break</div>\n"
                "import { w } from 'pkg-after-jsx'\n"
            ),
        },
        expected_rc=1,
        contains=[
            "apps/webui/frontend/src/a.js:1: undeclared frontend dependency 'pkg-js'",
            "apps/webui/frontend/src/b.mjs:1: undeclared frontend dependency 'pkg-mjs'",
            "apps/webui/frontend/src/c.tsx:1: undeclared frontend dependency 'pkg-tsx'",
            "apps/webui/frontend/src/c.tsx:3: undeclared frontend dependency 'pkg-after-jsx'",
        ],
    )

    # ⑩ package.json 非法 → exit 2（不静默放绿）。
    check(
        "invalid package.json exits 2",
        "{not json",
        {"a.ts": "import { x } from 'pkg'\n"},
        expected_rc=2,
        contains=["error:", "package.json"],
    )

    # ⑪ 依赖字段类型不对 → exit 2。
    check(
        "dependency field not an object exits 2",
        {"dependencies": ["vue"]},
        {"a.ts": "import { x } from 'pkg'\n"},
        expected_rc=2,
        contains=["error:", "dependencies"],
    )

    # ⑫ 缺 src 目录 → exit 2。
    check(
        "missing src dir exits 2",
        {"dependencies": {}},
        {},
        expected_rc=2,
        contains=["error:", "src"],
        create_src=False,
    )

    # ⑬ 缺 package.json → exit 2。
    check(
        "missing package.json exits 2",
        None,
        {"a.ts": "const x = 1\n"},
        expected_rc=2,
        contains=["error:", "package.json"],
        include_package=False,
    )

    # ⑭ --root 不存在 → exit 2。
    case_count += 1
    with tempfile.TemporaryDirectory() as tmp:
        missing_root = Path(tmp) / "no-such-root"
        proc = _run_checker(missing_root)
        if proc.returncode != 2 or "error:" not in proc.stderr:
            failures.append(
                f"case {case_count} (missing root exits 2): expected rc=2 + error:; "
                f"got rc={proc.returncode}, stdout={proc.stdout.strip()!r}, "
                f"stderr={proc.stderr.strip()!r}"
            )

    if failures:
        for failure in failures:
            print(f"selftest FAIL: {failure}")
        return 1
    print(
        f"selftest OK: {case_count} cases (declared across four fields + ignored specifiers "
        "+ vue script green / #1373 transitive-only view+lezer red with file:line / #1373 "
        "fixed shape green / scoped subpath reports package root / dynamic import+require "
        "lines incl template interpolation, concat skipped / comments+strings+templates+regex "
        "green / vue template+html comment ignored + second script absolute line / "
        "multiline+type+re-export+side-effect+namespace lines / js+mjs+tsx scanned / "
        "invalid package.json exit 2 / dependency field type exit 2 / missing src exit 2 / "
        "missing package.json exit 2 / missing root exit 2)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--root",
        type=Path,
        default=DEFAULT_ROOT,
        help="仓库根目录（默认：脚本所在仓库）",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="检查器自测（临时目录夹具，不碰工作区）",
    )
    args = parser.parse_args(argv)

    if args.selftest:
        return selftest()

    root = args.root.resolve()
    if not root.is_dir():
        print(f"error: root is not a directory: {root}", file=sys.stderr)
        return 2
    try:
        analysis = analyze_root(root)
    except CheckError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    if analysis.violations:
        for violation in analysis.violations:
            print(
                f"{violation.path}:{violation.line}: "
                f"undeclared frontend dependency '{violation.package}'"
            )
        print(
            f"FAIL: {len(analysis.violations)} undeclared frontend import(s) "
            f"(checked {analysis.specifiers} specifier(s) in {analysis.files} file(s); "
            f"{analysis.declared} direct dependency names in {PACKAGE_JSON_REL})"
        )
        print(
            "hint: declare the package in apps/webui/frontend/package.json "
            "(dependencies / devDependencies / optionalDependencies / peerDependencies) "
            "and refresh package-lock.json; do not rely on transitive hoisting"
        )
        return 1

    print(
        f"OK: frontend import dependencies: {analysis.specifiers} specifier(s) in "
        f"{analysis.files} file(s) checked; 0 undeclared packages "
        f"({analysis.declared} direct dependency names in {PACKAGE_JSON_REL})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
