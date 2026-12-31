#!/usr/bin/env python3
"""
check_test_portability.py — 测试源码跨平台路径 / 固定名资源 lint

扫描 apps/、libs/ 与 strategies/ 下的测试文件，五条独立检查：

1. **禁止写死 POSIX 绝对路径**："/home/..."  "/Users/..."  "/root/..."
   这类字面量在 Linux 上能通过，在 Windows 上会被解析到当前盘符
   （例如 /home/user 变成 C:/home/user），导致 Windows CI 才发现失败。
   测试应使用 std::filesystem::temp_directory_path() / absolute() 构造路径。

2. **禁止固定名临时资源**（#136）：`temp_directory_path() / "dz_xxx"`，以及
   `channel_name = "dz_xxx"` / `.channel_name = "dz_xxx"` 这类固定 SHM 通道名
   （通道名是机器全局命名空间的一部分，并行用例会撞同一个 meta/页文件）
   `gtest_discover_tests` 把每个 TEST 注册成独立 ctest 用例，`ctest -j` 下同一
   二进制的多个用例是并发进程；固定名路径会被并发用例互相 remove_all/覆盖，
   产生与改动无关的偶发失败（实测 `DbConfigTest.StructuralViolationsThrowAndKeepFile`）。
   应改用 `libs/core/tests/test_temp_dir.h` 的 `dztrader::test::unique_temp_dir()`
   / `unique_temp_path()`（进程唯一：pid + 随机数）。

3. **禁止固定名内核对象**（#1086）：`NamedSemaphore <var>("literal")`、
   `NamedSemaphore::remove("literal")` 这类以纯字面量直接构造/删除的固定名命名信号量。
   命名信号量是跨进程共享的内核命名对象（POSIX 机器全局、`sem_unlink` 生效；Windows
   会话级命名对象、`remove` 当前为 no-op）。`gtest_discover_tests` 把每个 TEST 注册成独立
   ctest 进程，Linux `ctest -j` 并发时兄弟用例的 `TearDown` 会 `sem_unlink` 同名对象，使
   后续 `sem_open` 创建初值 0 的新对象、旧对象上的 `notify` 收不到——`wait_for` 必超时
   （#886 / #1073：`SubscriberListTest` 固定 reader 名）。名字须由本进程唯一的
   `channel_name_` 派生（如 `channel_name_ + ".sync1"`）或进程唯一后缀；字符串拼接/变量
   不报。单个例外行内豁免：命中行或紧邻上一行写
    `// NOLINT(fixed-kernel-name): <理由>`。

4. **禁止固定 reader 名字面量**（#1205，#1086 同族）：`cleanup_channel(...,
   { ... })` 第三参 reader 名列表里的纯字面量条目、`add_reader` 第一实参、
   `Reader::create` 二参 / 三参重载的最后一个实参，以及变量名含 `reader`
   （大小写不敏感）且以纯字面量绑定的声明 / 赋值。reader 名同样生成跨进程
   命名对象（per-reader `NamedSemaphore` 等），`ctest -j` 并发时固定字面量会让
   兄弟用例互踩。名字须由本进程唯一的 `channel_name_` 派生或进程唯一后缀；
   纯字面量（含相邻字面量拼接）与绑定到纯字面量的变量算，字符串拼接 / 其它
   表达式不报。豁免同 #1086：命中行或紧邻上一行写
   `// NOLINT(fixed-kernel-name): <理由>`。
   以命名常量表达的生产实例身份（如 `platform::SYSMON_INSTANCE_NAME`）不是
   纯字面量、本规则不报；若该身份必须保持固定，请在调用行（或紧邻上一行）
   显式写 `// NOLINT(fixed-kernel-name): <理由>` 留痕（#1205）。

5. **禁止非 ASCII 路径 / 文件名字符串字面量**（#1337）：Windows 上路径 API 按 ANSI
   代码页构造 / 查询文件名，与 UTF-8 源码里的字面量不匹配，测试直接 FAILED
   （#1313：`StrategyControllerTest.WorkspaceDownloadFullRangeHeadersAndErrors` 的
   `"work/中文 名.txt"` / `"中文 名.txt"`；Windows CI run 52893592697 attempt 1，
   job `Windows (webui)` 163752723407，失败 step `C++ Tests (shard)`；修复
   `b4cfbf97` 改 ASCII 名，中文 percent-encode 移入 `strategy_files_test.cpp` 纯函数
   用例）。判据取保守形态：字面量含非 ASCII（排除 Unicode 标点 / 引号 / 分隔空白），
   且以已知文件扩展名结尾，或含 `/` 且像路径（无空白；以 `/` `./` `../` 开头/结尾，
   或至少一段含 ASCII 字母数字）——纯中文短语（如 `当日订单/成交基准装载失败`）与
   完全由中文加 `/` 组成、无扩展名也无 ASCII 段的串不报。文件操作测试请用 ASCII
   名；纯函数路径校验 / percent-encode 用例确需非 ASCII 字面量时，在命中行或紧邻
   上一行写 `// NOLINT(non-ascii-path): <理由>` 豁免。

用法:
  python scripts/check_test_portability.py
  python scripts/check_test_portability.py --root <repo-root>

退出码: 0=通过, 1=有违规
"""

from __future__ import annotations

import argparse
import bisect
import re
import sys
import unicodedata
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]
SCAN_DIRS = ("apps", "libs", "strategies")
FORBIDDEN = ('"/home/', '"/Users/', '"/root/')
EXCLUDED_PARTS = {"build", "node_modules", ".git"}

# 单个例外用**行内豁免**表达，不用整文件白名单：白名单会顺带豁免该文件后来新增的
# 真实固定名，而且唯一化实现本身其实并不产生匹配（它拼变量，不写字面量）。
# 用法：在命中行或紧邻上一行写 `// NOLINT(temp-dir-unique): <理由>`（固定路径/通道名）、
# `// NOLINT(fixed-kernel-name): <理由>`（固定名 NamedSemaphore / reader 名，见 #1086）
# 或 `// NOLINT(non-ascii-path): <理由>`（纯函数路径 / percent-encode 用例，见 #1337）。
NOLINT_MARKER = "NOLINT(temp-dir-unique)"
KERNEL_NOLINT_MARKER = "NOLINT(fixed-kernel-name)"
NON_ASCII_PATH_NOLINT_MARKER = "NOLINT(non-ascii-path)"
# 规则 5 的已知文件扩展名（小写比较）与保守判据常量；只匹配“像路径/文件名”的字面量，
# 避免把中文错误消息里的 `/`（如进度 `5/10`、`当日订单/成交基准装载失败`）当路径。
NON_ASCII_PATH_EXTENSIONS = frozenset((
    "bat", "bin", "c", "cc", "cfg", "cmake", "conf", "cpp", "csv", "css", "cxx",
    "dat", "db", "dll", "err", "exe", "gif", "gz", "h", "hh", "hpp", "html", "ini",
    "jpeg", "jpg", "js", "json", "jsonl", "jsx", "lib", "lock", "log", "map", "md",
    "out", "png", "ps1", "py", "sh", "shm", "so", "sql", "sqlite", "sqlite3", "svg",
    "tmp", "toml", "ts", "tsv", "tsx", "txt", "vue", "xml", "yaml", "yml", "zip",
    "zst",
))
NON_ASCII_EXT_RE = re.compile(r"\.([A-Za-z0-9]{1,8})$")


def is_test_file(path: Path) -> bool:
    """测试目录下的 C++ 文件，或独立的 *_test.cpp / *_test.h / test_*.cpp。"""
    if any(part in EXCLUDED_PARTS for part in path.parts):
        return False
    if "tests" in path.parts:
        return True
    name = path.name
    return name.endswith(("_test.cpp", "_test.h")) or (
        name.startswith("test_") and path.suffix == ".cpp"
    )


def iter_test_files(root: Path):
    for dirname in SCAN_DIRS:
        base = root / dirname
        if not base.is_dir():
            continue
        for pattern in ("*.cpp", "*.h"):
            for path in base.rglob(pattern):
                if is_test_file(path):
                    yield path


# temp_directory_path(...) / <字面量>，且该字面量是 `/` 的完整右操作数（后面没有 `+` 拼接）
# => 固定名。三种已知变体都要覆盖（复审实测的漏洞）：
#   1. 无参调用 vs 带 `ec` 重载：temp_directory_path() / temp_directory_path(ec)
#   2. 多级路径：temp_directory_path() / "dz_x" / "sub" —— 正是本票要修的原始 bug 形状
#   3. 跨行：`temp_directory_path()` 与字面量分处两行
# 拼接（pid/随机/unique_suffix 等）是运行期唯一，不算违规。
FIXED_TEMP_RE = re.compile(
    r'temp_directory_path\s*\([^)]*\)\s*/\s*'
    r'\(?\s*"([^"]*)"\s*'
    # 字面量之后：可选的闭合括号 + 允许继续 `/ "sub"` 多级；但不得是 `+` 拼接
    r'(?:\)?\s*(?:/\s*"[^"]*"\s*)*[;,)])')


# 固定 SHM 通道名：`channel_name = "dz_x"` / `.channel_name = "test_md"`，
# 后面不跟 `+` 拼接即为固定名。通道名进内核/文件命名空间，并行用例会互踩。
FIXED_CHANNEL_RE = re.compile(
    r'channel_name_?\s*=\s*"([A-Za-z0-9_.\-]+)"\s*[,;}A-Za-z)]')


# 固定名内核对象（#1086）：`(dztrader::shm::)NamedSemaphore <var>("literal")` /
# `NamedSemaphore{"literal"}` / `NamedSemaphore::remove("literal")` / 临时对象
# `NamedSemaphore("literal")`。字面量必须是完整实参（后面紧跟 `)` / `}`，允许相邻
# 字面量拼接 `"sub_" "notify"`）；`"stg." + strategy_id` 这类运行期拼接与变量实参不在此列。
FIXED_KERNEL_RE = re.compile(
    r'(?:\b[A-Za-z_]\w*::)*\bNamedSemaphore\s*'
    r'(?:::\s*remove\s*)?'
    r'(?:[A-Za-z_]\w*\s*)?'
    r'[({]\s*"([^"]*)"(?:\s*"[^"]*")*\s*[)}]')


def strip_comments(line: str) -> str:
    """去掉行尾 // 注释与整行 /* */ 注释，避免把注释里的示例当成违规。"""
    out = []
    i = 0
    in_block = False
    while i < len(line):
        two = line[i:i + 2]
        if in_block:
            if two == '*/':
                in_block = False
                i += 2
            else:
                i += 1
            continue
        if two == '/*':
            in_block = True
            i += 2
            continue
        if two == '//':
            break
        out.append(line[i])
        i += 1
    return ''.join(out)


def check_fixed_temp_paths(root: Path, path: Path,
                           lines: list[str]) -> list[tuple[int, str, str]]:
    """固定名临时路径（#136）：命中且不在白名单则违规。

    判定依据是「字面量直接构成 temp_directory_path() / 的完整右操作数」——
    变量拼接（channel_name、unique_suffix() 等）或字面量后继续 `+` 拼接
    天然唯一，不在此列。
    """
    found: list[tuple[int, str, str]] = []
    # 跨行形态：把整个文件的非注释行按 `;` 语义拼不动，改用「当前行 + 后续 2 行」的窗口，
    # 命中时报告窗口起点行号。
    for idx, raw in enumerate(lines):
        stripped = raw.strip()
        if stripped.startswith(("*", "//")):
            continue  # 注释块里的说明文字
        line = strip_comments(raw)
        if "temp_directory_path" not in line and "channel_name" not in line:
            continue
        window = line + "".join(strip_comments(x) for x in lines[idx + 1:idx + 3])
        # 行内豁免：本行或上一行带 NOLINT 标记
        near = raw + (lines[idx - 1] if idx > 0 else "")
        if NOLINT_MARKER in near:
            continue
        match = FIXED_TEMP_RE.search(window) or FIXED_CHANNEL_RE.search(line)
        if match:
            found.append((idx + 1, match.group(1), stripped))
    return found


def check_fixed_kernel_names(path: Path,
                             lines: list[str]) -> list[tuple[int, str, str]]:
    """固定名内核对象（#1086）：字面量直接构成 NamedSemaphore 实参即违规。

    判定依据是「字面量是构造/remove 的完整实参」——`channel_name_ + ".x"`、
    变量名、`"stg." + id` 拼接都是运行期唯一，不在此列。
    """
    found: list[tuple[int, str, str]] = []
    # 与固定路径检查同理用「当前行 + 后续 2 行」窗口覆盖 clang-format 折行；
    # 命中时报告窗口起点行号。
    for idx, raw in enumerate(lines):
        stripped = raw.strip()
        if stripped.startswith(("*", "//")):
            continue  # 注释块里的说明文字
        line = strip_comments(raw)
        if "NamedSemaphore" not in line:
            continue
        window = line + " " + " ".join(strip_comments(x) for x in lines[idx + 1:idx + 3])
        # 行内豁免：本行或上一行带 NOLINT 标记
        near = raw + (lines[idx - 1] if idx > 0 else "")
        if KERNEL_NOLINT_MARKER in near:
            continue
        match = FIXED_KERNEL_RE.search(window)
        if match:
            name = "".join(re.findall(r'"([^"]*)"', match.group(0)))
            found.append((idx + 1, name, stripped))
    return found


# 固定 reader 名（#1205，#1086 同族）：reader 名同样进入跨进程命名空间（per-reader
# NamedSemaphore 等），`ctest -j` 下兄弟用例会互踩。命中面：
#   - `cleanup_channel(channel, dir, { ... })` 第三参 reader 名列表的纯字面量条目；
#   - `add_reader(<reader>, ...)` 第一实参；
#   - `Reader::create(..., <reader>)` 二参 / 三参重载的最后一个实参；
#   - 变量名含 `reader`（大小写不敏感）且 RHS 为纯字面量的声明 / 赋值。
# 纯字面量（含相邻字面量拼接）或绑定到纯字面量的变量算；`channel_name_ + ".x"`
# 这类运行期拼接与其他表达式不算。豁免同 #1086：命中行或紧邻上一行写
# `// NOLINT(fixed-kernel-name): <理由>`。
_STRING_LITERAL_RE = re.compile(r'(?:u8|u|U|L)?"((?:\\.|[^"\\])*)"(?:sv)?')
_IDENT_EXPR_RE = re.compile(r'^(?:this\s*->\s*)?([A-Za-z_]\w*)$')
_ASSIGN_RE = re.compile(
    r'(?<![\w!<>+\-*/%&|^=])'
    r'(?:(?:this\s*->\s*)|(?:[A-Za-z_]\w*\s*::\s*))?'
    r'([A-Za-z_]\w*)\s*(?:\[\s*\])?\s*=(?!=)'
)
_BRACE_BIND_RE = re.compile(
    r'(?<![\w!<>+\-*/%&|^=])'
    r'(?:(?:this\s*->\s*)|(?:[A-Za-z_]\w*\s*::\s*))?'
    r'([A-Za-z_]\w*)\s*\{'
)
_CLEANUP_CHANNEL_RE = re.compile(r'\bcleanup_channel\s*\(')
_ADD_READER_RE = re.compile(r'\badd_reader\s*\(')
_READER_CREATE_RE = re.compile(r'\bReader\s*::\s*create\s*\(')
_CPP_KEYWORDS = frozenset({
    "return", "case", "else", "do", "try", "catch", "throw", "new", "delete",
    "sizeof", "alignof", "decltype", "if", "for", "while", "switch", "using",
    "namespace", "class", "struct", "union", "enum", "extern",
})


# 规则 4 专用的全文剥离/掩码：必须跨行配平 `cleanup_channel` / `Reader::create`
# 等多行调用与列表，并正确处理字符串里的 `//`、`/*`。规则 1–3 沿用上方的逐行
# `strip_comments`（行窗口匹配，行为保持兼容），两套不合并以免改变既有规则的判定面。
def _strip_cpp_comments(lines: list[str]) -> list[str]:
    """跨行剥离 `//` 与 `/* ... */` 注释，保留字符串 / 字符字面量与行数。"""
    out: list[str] = []
    in_block = False
    for line in lines:
        buf: list[str] = []
        i = 0
        n = len(line)
        while i < n:
            ch = line[i]
            two = line[i:i + 2]
            if in_block:
                if two == "*/":
                    in_block = False
                    i += 2
                else:
                    i += 1
                continue
            if ch == '"' or (
                    ch == "'"
                    and not (i > 0 and (line[i - 1].isalnum() or line[i - 1] == "_"))):
                quote = ch
                buf.append(ch)
                i += 1
                while i < n:
                    c = line[i]
                    buf.append(c)
                    i += 1
                    if c == "\\" and i < n:
                        buf.append(line[i])
                        i += 1
                        continue
                    if c == quote:
                        break
                continue
            if two == "//":
                break
            if two == "/*":
                in_block = True
                i += 2
                continue
            buf.append(ch)
            i += 1
        out.append("".join(buf))
    return out


def _mask_cpp_text(code: str) -> str:
    """把字符串 / 字符字面量替换成等长空格，避免把字面量里的括号 / 逗号当语法。"""
    out = list(code)
    i = 0
    n = len(code)
    while i < n:
        ch = code[i]
        if ch == '"' or (
                ch == "'"
                and not (i > 0 and (code[i - 1].isalnum() or code[i - 1] == "_"))):
            quote = ch
            out[i] = " "
            i += 1
            while i < n:
                c = code[i]
                if c == "\n":
                    break
                if c == "\\" and i + 1 < n and code[i + 1] != "\n":
                    out[i] = " "
                    out[i + 1] = " "
                    i += 2
                    continue
                out[i] = " "
                i += 1
                if c == quote:
                    break
        else:
            i += 1
    return "".join(out)


def _pure_string_literal(expr: str) -> str | None:
    """仅由字符串字面量（含相邻拼接，可跨行）组成时返回拼接值，否则 None。"""
    i = 0
    n = len(expr)
    parts: list[str] = []
    while True:
        while i < n and expr[i].isspace():
            i += 1
        if i >= n:
            break
        match = _STRING_LITERAL_RE.match(expr, i)
        if match is None:
            return None
        parts.append(match.group(1))
        i = match.end()
    if not parts:
        return None
    return "".join(parts)


def _match_close(text: str, open_idx: int) -> int | None:
    opener = text[open_idx]
    closer = {"(": ")", "{": "}", "[": "]"}[opener]
    depth = 0
    for i in range(open_idx, len(text)):
        ch = text[i]
        if ch == opener:
            depth += 1
        elif ch == closer:
            depth -= 1
            if depth == 0:
                return i
    return None


def _split_top_level(masked: str, start: int, end: int) -> list[tuple[int, int]]:
    parts: list[tuple[int, int]] = []
    depth = 0
    seg = start
    for i in range(start, end):
        ch = masked[i]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == "," and depth == 0:
            parts.append((seg, i))
            seg = i + 1
    parts.append((seg, end))
    return parts


def _trim_slice(code: str, start: int, end: int) -> tuple[int, int]:
    while start < end and code[start].isspace():
        start += 1
    while end > start and code[end - 1].isspace():
        end -= 1
    return start, end


def _resolve_expr(expr: str, bindings: dict[str, list[tuple[int, str | None]]],
                  pos: int) -> str | None:
    literal = _pure_string_literal(expr)
    if literal is not None:
        return literal
    match = _IDENT_EXPR_RE.match(expr)
    if match is None:
        return None
    entries = bindings.get(match.group(1))
    if not entries:
        return None
    prior = [entry for entry in entries if entry[0] <= pos]
    # 最近前序绑定（含非字面量绑定）决定该实参是否固定：后续派生赋值会覆盖
    # 早先的固定字面量，不能跨作用域把派生调用误报成固定名。
    return (max(prior) if prior else min(entries))[1]


def _iter_call_args(masked: str, pattern: re.Pattern[str]):
    for match in pattern.finditer(masked):
        open_idx = match.end() - 1
        close_idx = _match_close(masked, open_idx)
        if close_idx is not None:
            yield match.start(), open_idx, close_idx


def check_fixed_reader_names(path: Path,
                             lines: list[str]) -> list[tuple[int, str, str]]:
    """固定 reader 名字面量（#1205）：reader 名是跨进程命名空间的固定资源。

    对去掉注释后的全文做括号配平与顶层逗号切分，覆盖 clang-format 折行调用
    与折行 reader 列表；纯字面量（含相邻字面量拼接）或绑定到纯字面量的变量
    违规，`channel_name_ + ".x"` 这类运行期拼接与其他表达式不报。
    """
    raw_lines = lines
    code_lines = _strip_cpp_comments(lines)
    code = "\n".join(code_lines)
    masked = _mask_cpp_text(code)

    line_starts: list[int] = []
    offset = 0
    for line in code_lines:
        line_starts.append(offset)
        offset += len(line) + 1

    def line_at(index: int) -> int:
        return bisect.bisect_right(line_starts, index)

    def is_exempt(hit_line: int, hit_end_line: int,
                  call_start_line: int) -> bool:
        candidates = {
            max(1, hit_line - 1), hit_line, hit_end_line,
            max(1, call_start_line - 1), call_start_line,
        }
        return any(
            1 <= line_no <= len(raw_lines)
            and KERNEL_NOLINT_MARKER in raw_lines[line_no - 1]
            for line_no in candidates
        )

    bindings: dict[str, list[tuple[int, str | None]]] = {}
    hits: list[tuple[int, str, str]] = []

    def add_binding(var: str, literal: str | None, pos: int, start_line: int,
                    end_line: int) -> None:
        bindings.setdefault(var, []).append((pos, literal))
        if literal is not None and "reader" in var.lower() and not is_exempt(
                start_line, end_line, start_line):
            hits.append((start_line, literal,
                         raw_lines[start_line - 1].strip()))

    # 变量绑定：文件内所有以纯字面量初始化的变量（不限于 reader 命名），
    # 既用于规则 4 的 reader 命名判定，也用于解析 1/2/3 的实参。
    for match in _ASSIGN_RE.finditer(masked):
        rhs_start = match.end()
        semi = masked.find(";", rhs_start, min(len(masked), rhs_start + 8192))
        if semi < 0:
            continue
        literal = _pure_string_literal(code[rhs_start:semi])
        add_binding(match.group(1), literal, match.start(1),
                    line_at(match.start(1)), line_at(semi))

    # 花括号直接初始化：`std::string reader_name{"literal"};`
    for match in _BRACE_BIND_RE.finditer(masked):
        var = match.group(1)
        if var in _CPP_KEYWORDS:
            continue
        open_idx = match.end() - 1
        close_idx = _match_close(masked, open_idx)
        if close_idx is None:
            continue
        tail = close_idx + 1
        while tail < len(masked) and masked[tail].isspace():
            tail += 1
        if tail >= len(masked) or masked[tail] != ";":
            continue
        literal = _pure_string_literal(code[open_idx + 1:close_idx])
        if literal is None:
            continue
        add_binding(var, literal, match.start(1),
                    line_at(match.start(1)), line_at(tail))

    def record_expr(expr_start: int, expr_end: int,
                    call_start_line: int) -> None:
        expr_start, expr_end = _trim_slice(code, expr_start, expr_end)
        if expr_end <= expr_start:
            return
        literal = _resolve_expr(code[expr_start:expr_end], bindings, expr_start)
        if literal is None:
            return
        hit_line = line_at(expr_start)
        end_line = line_at(expr_end - 1)
        if is_exempt(hit_line, end_line, call_start_line):
            return
        hits.append((hit_line, literal, raw_lines[hit_line - 1].strip()))

    # 1. cleanup_channel(channel, dir, { reader, ... })
    for call_start, open_idx, close_idx in _iter_call_args(
            masked, _CLEANUP_CHANNEL_RE):
        args = _split_top_level(masked, open_idx + 1, close_idx)
        if len(args) < 3:
            continue
        call_line = line_at(call_start)
        arg_start, arg_end = _trim_slice(code, *args[2])
        if arg_end <= arg_start or masked[arg_start] != "{":
            continue
        brace_close = _match_close(masked, arg_start)
        if brace_close is None or brace_close != arg_end - 1:
            continue
        for entry_start, entry_end in _split_top_level(
                masked, arg_start + 1, brace_close):
            record_expr(entry_start, entry_end, call_line)

    # 2. add_reader(reader, ...) 第一实参
    for call_start, open_idx, close_idx in _iter_call_args(
            masked, _ADD_READER_RE):
        args = _split_top_level(masked, open_idx + 1, close_idx)
        if not args:
            continue
        record_expr(args[0][0], args[0][1], line_at(call_start))

    # 3. Reader::create(...) 二参 / 三参重载的最后一个实参
    for call_start, open_idx, close_idx in _iter_call_args(
            masked, _READER_CREATE_RE):
        args: list[tuple[int, int]] = []
        for start, end in _split_top_level(masked, open_idx + 1, close_idx):
            if _trim_slice(code, start, end)[0] < _trim_slice(code, start, end)[1]:
                args.append((start, end))
        if len(args) in (2, 3):
            record_expr(args[-1][0], args[-1][1], line_at(call_start))

    seen: set[tuple[int, str]] = set()
    unique: list[tuple[int, str, str]] = []
    for hit_line, literal, source in sorted(hits, key=lambda item: item[0]):
        key = (hit_line, literal)
        if key in seen:
            continue
        seen.add(key)
        unique.append((hit_line, literal, source))
    return unique


def _is_unicode_punct(ch: str) -> bool:
    """Unicode 标点 / 引号 / 分隔空白（中文标点与「」“”等），不算路径内容。"""
    category = unicodedata.category(ch)
    return category.startswith("P") or category == "Zs"


def _non_ascii_path_literal(literal: str) -> bool:
    """规则 5 的保守判据：字面量是否像含非 ASCII 的路径 / 文件名（#1337）。"""
    non_ascii = [ch for ch in literal if ord(ch) > 0x7F]
    if not non_ascii:
        return False
    if any(_is_unicode_punct(ch) for ch in non_ascii):
        return False
    ext = NON_ASCII_EXT_RE.search(literal)
    if ext is not None and ext.group(1).lower() in NON_ASCII_PATH_EXTENSIONS:
        return True
    if "/" not in literal:
        return False
    if any(ch.isspace() for ch in literal):
        return False
    if literal.startswith(("/", "./", "../")) or literal.endswith("/"):
        return True
    segments = literal.split("/")
    if len(segments) < 2 or any(not segment for segment in segments):
        return False
    return any(
        any(ord(ch) < 0x80 and ch.isalnum() for ch in segment)
        for segment in segments
    )


def check_non_ascii_path_literals(path: Path,
                                  lines: list[str]) -> list[tuple[int, str, str]]:
    """非 ASCII 路径 / 文件名字面量（#1337）：Windows 路径按 ANSI 代码页解释。

    字面量命中行或紧邻上一行带 `// NOLINT(non-ascii-path): <理由>` 时豁免
    （纯函数路径校验 / percent-encode 用例）。
    """
    code_lines = _strip_cpp_comments(lines)
    code = "\n".join(code_lines)
    line_starts: list[int] = []
    offset = 0
    for line in code_lines:
        line_starts.append(offset)
        offset += len(line) + 1
    hits: list[tuple[int, str, str]] = []
    for match in _STRING_LITERAL_RE.finditer(code):
        literal = match.group(1)
        if not _non_ascii_path_literal(literal):
            continue
        lineno = bisect.bisect_right(line_starts, match.start())
        near = lines[lineno - 1] + (lines[lineno - 2] if lineno > 1 else "")
        if NON_ASCII_PATH_NOLINT_MARKER in near:
            continue
        hits.append((lineno, literal, lines[lineno - 1].strip()))
    seen: set[tuple[int, str]] = set()
    unique: list[tuple[int, str, str]] = []
    for hit_line, literal, source in hits:
        key = (hit_line, literal)
        if key in seen:
            continue
        seen.add(key)
        unique.append((hit_line, literal, source))
    return unique


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=DEFAULT_ROOT,
                        help="仓库根目录（默认：脚本所在仓库）")
    args = parser.parse_args()
    root = args.root.resolve()
    if not root.is_dir():
        print(f"error: root is not a directory: {root}", file=sys.stderr)
        return 2

    violations: list[tuple[Path, int, str]] = []
    fixed_temp: list[tuple[Path, int, str, str]] = []
    fixed_kernel: list[tuple[Path, int, str, str]] = []
    fixed_reader: list[tuple[Path, int, str, str]] = []
    non_ascii_path: list[tuple[Path, int, str, str]] = []
    scanned = 0
    for path in sorted(set(iter_test_files(root))):
        scanned += 1
        try:
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError as exc:
            print(f"warning: cannot read {path}: {exc}", file=sys.stderr)
            continue
        for lineno, line in enumerate(lines, 1):
            if any(token in line for token in FORBIDDEN):
                violations.append((path, lineno, line.strip()))
        for lineno, name, line in check_fixed_temp_paths(root, path, lines):
            fixed_temp.append((path, lineno, name, line))
        for lineno, name, line in check_fixed_kernel_names(path, lines):
            fixed_kernel.append((path, lineno, name, line))
        for lineno, name, line in check_fixed_reader_names(path, lines):
            fixed_reader.append((path, lineno, name, line))
        for lineno, name, line in check_non_ascii_path_literals(path, lines):
            non_ascii_path.append((path, lineno, name, line))

    failed = False
    if violations:
        for path, lineno, line in violations:
            rel = path.relative_to(root)
            print(f"{rel}:{lineno}: hardcoded POSIX absolute path: {line}")
        print(f"FAILED: {len(violations)} hardcoded POSIX path violation(s) "
              f"in {scanned} test files")
        failed = True

    if fixed_temp:
        for path, lineno, name, line in fixed_temp:
            rel = path.relative_to(root)
            print(f"{rel}:{lineno}: fixed-name temp path \"{name}\" collides under "
                  f"ctest -j (use dztrader::test::unique_temp_dir/unique_temp_path): {line}")
        print(f"FAILED: {len(fixed_temp)} fixed-name temp path violation(s) "
              f"in {scanned} test files; see libs/core/tests/test_temp_dir.h (#136)")
        failed = True

    if fixed_kernel:
        for path, lineno, name, line in fixed_kernel:
            rel = path.relative_to(root)
            print(f"{rel}:{lineno}: fixed-name kernel object \"{name}\" collides under "
                  f"ctest -j (derive from channel_name_ / process-unique suffix): {line}")
        print(f"FAILED: {len(fixed_kernel)} fixed-name kernel object violation(s) "
              f"in {scanned} test files; see #1086 (NamedSemaphore literal name)")
        failed = True

    if fixed_reader:
        for path, lineno, name, line in fixed_reader:
            rel = path.relative_to(root)
            print(f"{rel}:{lineno}: fixed-name reader \"{name}\" collides under "
                  f"ctest -j (derive from channel_name_ / process-unique suffix): {line}")
        print(f"FAILED: {len(fixed_reader)} fixed-name reader name violation(s) "
              f"in {scanned} test files; see #1205")
        failed = True

    if non_ascii_path:
        for path, lineno, name, line in non_ascii_path:
            rel = path.relative_to(root)
            print(f"{rel}:{lineno}: non-ASCII path/filename literal \"{name}\" breaks on "
                  f"Windows (ANSI code page vs UTF-8; use an ASCII name, or "
                  f"// NOLINT(non-ascii-path): <reason> for pure-function path cases): "
                  f"{line}")
        print(f"FAILED: {len(non_ascii_path)} non-ASCII path literal violation(s) "
              f"in {scanned} test files; see #1337")
        failed = True

    if failed:
        return 1

    print(f"OK: {scanned} test files scanned, no hardcoded POSIX home paths, "
          f"no fixed-name temp paths, no fixed-name kernel objects, "
          f"no fixed-name reader names, no non-ASCII path literals")
    return 0


def selftest() -> int:
    """检查器自测：确认已知绕过形态都被拦住，且唯一化写法不误报。

    存在的理由（#136）：这些形态曾被逐行匹配漏掉——多级路径正是本票要修的原始 bug
    形状，`temp_directory_path(ec)` 是合法重载，折行是 clang-format ColumnLimit=100
    的常规产物。没有自测的话，正则被"简化"回逐行匹配也没人会发现。
    #1086 追加固定名 `NamedSemaphore` 字面量规则的正/负例。
    #1337 追加非 ASCII 路径 / 文件名字面量规则的正/负例。
    """
    temp_cases = [
        # (说明, 代码, 是否应报)
        ("单行固定名", 'auto a = std::filesystem::temp_directory_path() / "dz_x";', True),
        ("ec 重载", 'auto b = std::filesystem::temp_directory_path(ec) / "dz_x";', True),
        ("多级固定路径", 'auto c = std::filesystem::temp_directory_path() / "dz_x" / "sub";', True),
        ("折行", 'auto d = std::filesystem::temp_directory_path() /\n"dz_x";', True),
        ("固定通道名", 'channel_name_ = "dz_x";', True),
        ("拼接后缀（唯一）", 'auto e = std::filesystem::temp_directory_path() / ("dz_x_" + suffix);', False),
        ("变量（唯一）", 'auto f = std::filesystem::temp_directory_path() / channel_name;', False),
        ("行内注释", 'int z = 0;  // temp_directory_path() / "dz_x";', False),
    ]
    kernel_cases = [
        # (说明, 代码, 是否应报)
        ("固定 NamedSemaphore", 'NamedSemaphore sem("sub_sync_1");', True),
        ("限定名 NamedSemaphore", 'dztrader::shm::NamedSemaphore sem("sub_sync_1");', True),
        ("花括号构造", 'NamedSemaphore sem{"sub_sync_1"};', True),
        ("remove 字面量", 'NamedSemaphore::remove("sub_sync_1");', True),
        ("临时对象", 'auto s = NamedSemaphore("sub_sync_1");', True),
        ("折行构造", 'NamedSemaphore sem(\n"sub_sync_1");', True),
        ("折行 remove", 'NamedSemaphore::remove(\n"sub_sync_1");', True),
        ("相邻字面量拼接", 'NamedSemaphore sem("sub_" "notify");', True),
        ("channel 前缀派生", 'NamedSemaphore sem(channel_name_ + ".sync1");', False),
        ("折行变量实参", 'NamedSemaphore sem(\nchannel_name_ + ".sync1");', False),
        ("变量实参", 'NamedSemaphore sem(notify_name);', False),
        ("字面量拼接", 'NamedSemaphore sem("stg." + strategy_id_);', False),
        ("行内 NOLINT",
         'NamedSemaphore sem("sub_sync_1");  // NOLINT(fixed-kernel-name): fixture', False),
        ("上一行 NOLINT",
         '// NOLINT(fixed-kernel-name): fixture\nNamedSemaphore sem("sub_sync_1");', False),
        ("注释", '// NamedSemaphore sem("sub_sync_1");', False),
    ]
    reader_cases = [
        # (说明, 代码, 是否应报)
        ("cleanup reader 列表字面量", 'cleanup_channel(channel_name_, shm_dir_, {"test_reader"});', True),
        ("cleanup 列表混入字面量",
         'cleanup_channel(channel_name_, shm_dir_, {channel_name_ + ".ok", "fixed_reader"});', True),
        ("cleanup 折行列表",
         'cleanup_channel(\n    channel_name_, shm_dir_,\n    {"fw_a_reader", "fw_b_reader"});', True),
        ("add_reader 字面量", 'meta_->add_reader("test_reader", 0);', True),
        ("add_reader 相邻字面量拼接", 'meta_->add_reader("fixed_" "reader", 0);', True),
        ("Reader::create 两参字面量", 'Reader::create(meta_, "test_reader");', True),
        ("Reader::create 三参字面量",
         'auto r = Reader::create(channel_name_, shm_dir_, "cancel_reader");', True),
        ("Reader::create 折行",
         'auto r = Reader::create(\n    channel_name_, shm_dir_,\n    "cancel_reader");', True),
        ("reader 变量固定字面量", 'const std::string reader_name = "fw_test_ext_json_reader";', True),
        ("reader 成员固定字面量", 'ext_json_reader_name_ = "fw_test_ext_json_reader";', True),
        ("固定变量传入 add_reader",
         'const std::string probe_name = "fixed_reader";\nmeta_->add_reader(probe_name, 0);', True),
        ("固定变量传入 Reader::create",
         'const std::string probe_name = "fixed_reader";\nReader::create(meta_, probe_name);', True),
        ("固定变量传入 cleanup 列表",
         'const std::string probe_name = "fixed_reader";\n'
         'cleanup_channel(channel_name_, shm_dir_, {probe_name});', True),
        ("后续派生绑定覆盖固定字面量",
         'const std::string probe_name = "fixed_reader";\n'
         'probe_name = channel_name_ + ".ok";\n'
         'Reader::create(meta_, probe_name);', False),
        ("channel 派生 cleanup 列表",
         'cleanup_channel(channel_name_, shm_dir_, {channel_name_ + ".ext_json_reader"});', False),
        ("channel 派生 add_reader", 'meta_->add_reader(channel_name_ + ".reader", 0);', False),
        ("channel 派生 Reader::create", 'Reader::create(meta_, channel_name_ + ".test_reader");', False),
        ("变量实参 Reader::create", 'Reader::create(channel_name_, shm_dir_, reader_name_);', False),
        ("拼接后缀（唯一）", 'const std::string reader_name = "fixed_" + suffix;', False),
        ("拼接唯一 add_reader", 'meta_->add_reader("fixed_reader_" + unique_suffix(), 0);', False),
        ("行内 NOLINT",
         'const std::string reader_name = "fixed_reader";  // NOLINT(fixed-kernel-name): production name',
         False),
        ("上一行 NOLINT",
         '// NOLINT(fixed-kernel-name): production name\nmeta_->add_reader("dzsysmon", 0);', False),
        ("注释", '// meta_->add_reader("test_reader", 0);', False),
    ]
    path_cases = [
        # (说明, 代码, 是否应报)
        ("非 ASCII 文件名（扩展名）", 'auto p = "中文 名.txt";', True),
        ("非 ASCII 路径（扩展名）", 'auto p = "work/中文 名.txt";', True),
        ("斜杠 + 扩展名", 'validate("名字/文件.txt");', True),
        ("ASCII 段斜杠路径", 'auto p = "work/中文目录";', True),
        ("根斜杠路径", 'auto p = "/中文/文件";', True),
        ("JSON 扩展名", 'auto p = "配置/中文.json";', True),
        ("纯中文斜杠短语（保守跳过）", 'auto msg = "当日订单/成交基准装载失败";', False),
        ("纯中文斜杠串（保守跳过）", 'auto p = "目录/文件";', False),
        ("进度分数自然语言", 'auto msg = "进度 5/10";', False),
        ("中文标点", 'auto msg = "文件，中文.txt";', False),
        ("纯中文消息", 'auto msg = "登录成功";', False),
        ("ASCII 路径", 'auto p = "work/file.txt";', False),
        ("行内 NOLINT",
         'auto p = "中文 名.txt";  // NOLINT(non-ascii-path): pure percent-encode case',
         False),
        ("上一行 NOLINT",
         '// NOLINT(non-ascii-path): pure percent-encode case\nauto p = "中文 名.txt";',
         False),
        ("注释", '// auto p = "中文 名.txt";', False),
    ]
    failures = 0
    for label, code, should_flag in temp_cases:
        lines = code.split("\n")
        # 单行用例补一个前导空行，避免命中"上一行 NOLINT"分支
        hits = check_fixed_temp_paths(Path("."), Path("probe_test.cpp"), [""] + lines)
        flagged = bool(hits)
        if flagged != should_flag:
            print(f"selftest FAIL: {label}: expected flagged={should_flag}, got {flagged}")
            failures += 1
    for label, code, should_flag in kernel_cases:
        lines = code.split("\n")
        hits = check_fixed_kernel_names(Path("probe_test.cpp"), [""] + lines)
        flagged = bool(hits)
        if flagged != should_flag:
            print(f"selftest FAIL: {label}: expected flagged={should_flag}, got {flagged}")
            failures += 1
    for label, code, should_flag in reader_cases:
        lines = code.split("\n")
        hits = check_fixed_reader_names(Path("probe_test.cpp"), [""] + lines)
        flagged = bool(hits)
        if flagged != should_flag:
            print(f"selftest FAIL: {label}: expected flagged={should_flag}, got {flagged}")
            failures += 1
    for label, code, should_flag in path_cases:
        lines = code.split("\n")
        hits = check_non_ascii_path_literals(Path("probe_test.cpp"), [""] + lines)
        flagged = bool(hits)
        if flagged != should_flag:
            print(f"selftest FAIL: {label}: expected flagged={should_flag}, got {flagged}")
            failures += 1
    if failures:
        return 1
    print(f"selftest OK: {len(temp_cases)} temp-path cases + "
          f"{len(kernel_cases)} kernel-object cases + "
          f"{len(reader_cases)} fixed-reader-name cases + "
          f"{len(path_cases)} non-ascii-path cases")
    return 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(main())
