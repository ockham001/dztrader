#!/usr/bin/env python3
"""check_ctp_link_split.py — 同一目标不得同时链接真实 CTP 运行库与假 CTP 库（#906 / #1129）

## 为什么需要

ADR 0085 决策 1 把 td-ctp 单测的 CTP 替身做成「链接期假 CTP 库」（`dztd_ctp_fake`，
实现 `CThostFtdcTraderApi` 全部纯虚方法与静态创建/版本函数），撤单（#906）、报单校验
（#907）、生命周期（#908）、登录链/查询通道场景（#909）与报单回报/会话生命周期场景
（#910）七个 AccountSession 测试目标以及 TdApi 装配/L3 专项（#911）两个目标改链它、
不再链真实 `thosttraderapi_se`（`dztd_ctp_api` / `dztd_ctp_tts_api`）。
如果某个目标同时链了真实 CTP 运行库与假 CTP 库（例如切换目标时忘了删旧链路、或公共
`target_link_libraries` 分支里两边都留着），链接器会静默选中一方：

- 符号重复时不一定报错（静态库对象按需拉取），测试可能实际跑在真实库路径上或反过来；
- Windows 上还会把 `thosttraderapi_se.dll` 重新带进导入表（DLL 复制已随 #906–#911 九个
  目标迁移而移除）。

ADR 0085 Amend (#1117) 把官方 CTP 行情（`dzmd_ctp`）纳入同一模式：`dzmd_ctp_fake`
替身 `CThostFtdcMdApi`，md 测试目标改链它、不再链真实 `thostmduserapi_se`
（`dzmd_ctp_api`）。

所以「同一目标不得混链」必须是机械检查，不靠人眼读 CMake。本脚本静态解析仓库内
所有 `CMakeLists.txt` / `*.cmake` 的 `target_link_libraries(...)`，计算每个目标
（含 INTERFACE 传递）的链接闭包，闭包里同时出现「真实 CTP 交易运行库」与「假 CTP
交易库」，或同时出现「真实 CTP 行情运行库」与「假 CTP 行情库」即判红。

## 判定口径

- 真实 CTP 交易运行库：目标名 `dztd_ctp_api` / `dztd_ctp_tts_api`，或链接 token 字面含
  `thosttraderapi_se`（如 `-l:thosttraderapi_se.so`、`thosttraderapi_se.lib`、带路径的
  dll/lib/so）；对应假 CTP 交易库：目标名 `dztd_ctp_fake`。
- 真实 CTP 行情运行库：目标名 `dzmd_ctp_api`，或链接 token 字面含 `thostmduserapi_se`
  （如 `-l:thostmduserapi_se.so`、`thostmduserapi_se.lib`、带路径的 dll/lib/so）；对应
  假 CTP 行情库：目标名 `dzmd_ctp_fake`。
- 两对分别判定：真实交易 + 假交易、真实行情 + 假行情各自不得同时出现在同一目标的链接
  闭包里（真实交易 + 真实行情并存是合法生产链接，不判红）。
- 目标名里出现未展开变量（如 `dztd_ctp_${testname}`）且该调用直接链接了真实 CTP 运行库或假 CTP 库
  → 判红（fail-closed）：静态解析无法把它归到具体目标，要求改用字面目标名声明
  （#906 已把 CTP 链接面全部移出 foreach 条件，见 `apps/ctp/CMakeLists.txt`）。
- 传递闭包按 `target_link_libraries` 边迭代到不动点；不解析 `add_library(... ALIAS)`、
  变量拼接的链接库名、`$<...>` 生成器表达式里的目标名（本仓 CTP 链接面不使用这些形态）。

## 已知边界（有意不解析）

- 不做 CMake 变量展开（`set(L dztd_ctp_fake); target_link_libraries(t PRIVATE ${L})` 查不到）。
- 命令名大小写不敏感按正则 `re.IGNORECASE` 处理；注释已剥离；`#[[...]]` 块注释不处理
  （本仓 24 个受管 CMake 文件出现 0 次）。
- 不解析 `if()` 条件：静态源码里同一目标的多条 `target_link_libraries` 会合并计入闭包，
  这正是希望拦下的「一边真实 CTP 运行库一边假 CTP 库」来源。`if(WIN32)` 等分支里重复声明同一链路
  不会误报（它们指向同一侧）；互斥分支分别链真实 CTP 库/假 CTP 库会合并判红，需拆成不同字面目标
  （当前仓库 CTP 链接面已全部按字面目标名显式声明，无这种分支）。

## 用法

  python3 scripts/check_ctp_link_split.py              # 扫默认仓库根
  python3 scripts/check_ctp_link_split.py --root <dir> # 覆盖仓库根（自测/手工红绿）
  python3 scripts/check_ctp_link_split.py --selftest   # 自测（临时夹具，不碰工作区）

退出码: 0=通过, 1=有混链违例, 2=参数或环境错误
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]

# 假 CTP 库目标（apps/ctp/CMakeLists.txt 定义；测试专用静态库）。
FAKE_TRADER_TARGET = "dztd_ctp_fake"
FAKE_MD_TARGET = "dzmd_ctp_fake"
FAKE_TARGETS = frozenset({FAKE_TRADER_TARGET, FAKE_MD_TARGET})
# 真实 CTP 交易运行库目标（官方 6.7.13 / openctp TTS 6.7.11）。
REAL_TRADER_TARGETS = frozenset({"dztd_ctp_api", "dztd_ctp_tts_api"})
# 真实 CTP 行情运行库目标（官方 6.7.13）。
REAL_MD_TARGETS = frozenset({"dzmd_ctp_api"})
REAL_TARGETS = REAL_TRADER_TARGETS | REAL_MD_TARGETS
# 裸厂商库文件名片段：捕获字符串字面量形态的链接（如 `-l:thosttraderapi_se.so`）。
REAL_TRADER_RAW_MARKER = "thosttraderapi_se"
REAL_MD_RAW_MARKER = "thostmduserapi_se"
REAL_RAW_MARKERS = (REAL_TRADER_RAW_MARKER, REAL_MD_RAW_MARKER)

EXCLUDED_DIRS = frozenset({
    "build",
    "install",
    ".cache",
    ".git",
    "node_modules",
    "third_party",
    ".worktrees",
    ".agents",
    "__pycache__",
})
CMAKE_COMMAND_RE = re.compile(r"\btarget_link_libraries\s*\(", re.IGNORECASE)
LINK_KEYWORDS = frozenset({
    "PRIVATE",
    "PUBLIC",
    "INTERFACE",
    "LINK_PRIVATE",
    "LINK_PUBLIC",
    "LINK_INTERFACE_LIBRARIES",
    "debug",
    "optimized",
    "general",
})


@dataclass(frozen=True)
class LinkCall:
    """一次 `target_link_libraries(<target> ...)` 调用的解析结果。"""

    path: str
    line: int
    target: str
    libraries: tuple[str, ...]
    target_is_dynamic: bool


@dataclass(frozen=True)
class Violation:
    path: str
    line: int
    target: str
    message: str

    def render(self) -> str:
        where = f"{self.path}:{self.line}" if self.line > 0 else self.path
        return f"error: {where}: {self.message}"


def strip_comments(text: str) -> str:
    """剥离 CMake 行注释（`#` 到行尾），双引号内的 `#` 保留；换行保留以便算行号。"""
    out: list[str] = []
    in_quotes = False
    escaped = False
    i = 0
    while i < len(text):
        ch = text[i]
        if in_quotes:
            out.append(ch)
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_quotes = False
            i += 1
            continue
        if ch == '"':
            in_quotes = True
            out.append(ch)
            i += 1
            continue
        if ch == "#":
            while i < len(text) and text[i] != "\n":
                out.append(" ")
                i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def find_call_end(text: str, open_paren: int) -> int | None:
    """从 `(` 位置找匹配的 `)`；跳过双引号字符串。找不到返回 None。"""
    depth = 0
    in_quotes = False
    escaped = False
    i = open_paren
    while i < len(text):
        ch = text[i]
        if in_quotes:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_quotes = False
        elif ch == '"':
            in_quotes = True
        elif ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return None


def split_args(inner: str) -> list[str]:
    """按空白切分 CMake 参数；保留引号内空白（引号保留在 token 里，去重时再剥）。"""
    args: list[str] = []
    current: list[str] = []
    in_quotes = False
    escaped = False
    for ch in inner:
        if in_quotes:
            current.append(ch)
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_quotes = False
            continue
        if ch == '"':
            in_quotes = True
            current.append(ch)
        elif ch.isspace():
            if current:
                args.append("".join(current))
                current = []
        else:
            current.append(ch)
    if current:
        args.append("".join(current))
    return args


def unquote(token: str) -> str:
    if len(token) >= 2 and token[0] == '"' and token[-1] == '"':
        return token[1:-1]
    return token


def parse_link_calls(path: str, rel: str, text: str) -> list[LinkCall]:
    cleaned = strip_comments(text)
    calls: list[LinkCall] = []
    pos = 0
    while True:
        match = CMAKE_COMMAND_RE.search(cleaned, pos)
        if match is None:
            break
        open_paren = match.end() - 1
        close_paren = find_call_end(cleaned, open_paren)
        if close_paren is None:
            pos = match.end()
            continue
        inner = cleaned[open_paren + 1:close_paren]
        line = cleaned[:match.start()].count("\n") + 1
        args = [unquote(a) for a in split_args(inner)]
        pos = close_paren + 1
        if not args:
            continue
        target = args[0]
        target_is_dynamic = "$" in target
        libraries: list[str] = []
        for arg in args[1:]:
            if not arg or arg in LINK_KEYWORDS:
                continue
            if arg.startswith("$<"):
                continue
            libraries.append(arg)
        calls.append(LinkCall(rel, line, target, tuple(libraries), target_is_dynamic))
    return calls


def classify(tokens: tuple[str, ...]) -> tuple[list[str], list[str], list[str], list[str]]:
    """返回 (真实交易, 假交易, 真实行情, 假行情) token 列表。"""
    real_trader: list[str] = []
    fake_trader: list[str] = []
    real_md: list[str] = []
    fake_md: list[str] = []
    for token in tokens:
        if token == FAKE_TRADER_TARGET:
            fake_trader.append(token)
        elif token == FAKE_MD_TARGET:
            fake_md.append(token)
        elif token in REAL_TRADER_TARGETS or REAL_TRADER_RAW_MARKER in token:
            real_trader.append(token)
        elif token in REAL_MD_TARGETS or REAL_MD_RAW_MARKER in token:
            real_md.append(token)
    return real_trader, fake_trader, real_md, fake_md


def iter_cmake_files(root: Path) -> list[Path]:
    files: list[Path] = []
    for path in root.rglob("*"):
        if not path.is_file():
            continue
        if any(part in EXCLUDED_DIRS for part in path.relative_to(root).parts):
            continue
        if path.name == "CMakeLists.txt" or path.suffix == ".cmake":
            files.append(path)
    return sorted(files)


def analyze_files(root: Path, paths: list[Path]) -> tuple[list[Violation], list[str]]:
    """解析 paths 并返回 (违例列表, 统计信息)。

    统计信息为可读摘要行（目标数 / 真实 CTP 库使用者 / 假 CTP 库使用者），供 --check 输出。
    """
    violations: list[Violation] = []
    # target -> {dependency tokens}
    edges: dict[str, set[str]] = {}
    # 供报错用的来源位置：(target, dep) 列表
    sources: dict[tuple[str, str], tuple[str, int]] = {}
    ctp_call_lines: dict[str, list[tuple[str, int]]] = {}

    for path in paths:
        rel = path.relative_to(root).as_posix()
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            raise RuntimeError(f"cannot read {rel}: {exc}") from exc
        for call in parse_link_calls(str(path), rel, text):
            real_trader, fake_trader, real_md, fake_md = classify(call.libraries)
            if call.target_is_dynamic:
                ctp_hits = real_trader + fake_trader + real_md + fake_md
                if ctp_hits:
                    violations.append(Violation(
                        call.path, call.line, call.target,
                        f"dynamic target name '{call.target}' links {sorted(ctp_hits)}; "
                        f"CTP link targets must be literal target "
                        f"names so the mixed-link check can attribute them"))
                continue
            target_edges = edges.setdefault(call.target, set())
            for dep in call.libraries:
                target_edges.add(dep)
                sources.setdefault((call.target, dep), (call.path, call.line))
            if real_trader or fake_trader or real_md or fake_md:
                ctp_call_lines.setdefault(call.target, []).append((call.path, call.line))

    def closure(target: str) -> set[str]:
        seen: set[str] = {target}
        stack = [target]
        while stack:
            current = stack.pop()
            for dep in edges.get(current, ()):
                if dep not in seen:
                    seen.add(dep)
                    stack.append(dep)
        return seen

    ctp_tokens = REAL_TARGETS | FAKE_TARGETS

    def first_ctp_call_site(target: str) -> tuple[str, int]:
        """从 target 出发 BFS 找第一条链向真实/假 CTP 库的直接边所在文件:行号。

        目标可能只经多个中间 INTERFACE 目标间接混链（无直接 CTP 边）；此时报出真正
        引入 CTP 链接的那条边，而不是退化成没有文件:行号的 `<target>`。
        """
        seen = {target}
        queue = [target]
        while queue:
            current = queue.pop(0)
            for dep in sorted(edges.get(current, ())):
                is_ctp = dep in ctp_tokens or any(
                    marker in dep for marker in REAL_RAW_MARKERS)
                if is_ctp and (current, dep) in sources:
                    return sources[(current, dep)]
                if dep not in seen:
                    seen.add(dep)
                    queue.append(dep)
        lines = ctp_call_lines.get(target)
        if lines:
            return lines[0]
        return f"{target}", 0

    targets_with_real: set[str] = set()
    targets_with_fake: set[str] = set()
    for target in sorted(edges):
        deps = closure(target)
        real_trader_hits: list[str] = []
        fake_trader_hits: list[str] = []
        real_md_hits: list[str] = []
        fake_md_hits: list[str] = []
        for dep in sorted(deps):
            if dep == FAKE_TRADER_TARGET:
                fake_trader_hits.append(dep)
            elif dep == FAKE_MD_TARGET:
                fake_md_hits.append(dep)
            elif dep in REAL_TRADER_TARGETS or REAL_TRADER_RAW_MARKER in dep:
                real_trader_hits.append(dep)
            elif dep in REAL_MD_TARGETS or REAL_MD_RAW_MARKER in dep:
                real_md_hits.append(dep)
        if real_trader_hits or real_md_hits:
            if target not in REAL_TARGETS:
                targets_with_real.add(target)
        if fake_trader_hits or fake_md_hits:
            if target not in FAKE_TARGETS:
                targets_with_fake.add(target)
        trader_mix = bool(real_trader_hits and fake_trader_hits)
        md_mix = bool(real_md_hits and fake_md_hits)
        if trader_mix or md_mix:
            where_path, where_line = first_ctp_call_site(target)
            details: list[str] = []
            if trader_mix:
                details.append(f"real CTP trader runtime {real_trader_hits} and fake CTP trader "
                               f"library {fake_trader_hits}")
            if md_mix:
                details.append(f"real CTP MD runtime {real_md_hits} and fake CTP MD library "
                               f"{fake_md_hits}")
            violations.append(Violation(
                where_path, where_line, target,
                f"target '{target}' links " + " + ".join(details) +
                "; a target must link at most one side per CTP library pair (ADR 0085)"))

    summary = [
        f"checked {len(edges)} target(s)",
        f"real CTP users: {len(targets_with_real)}",
        f"fake CTP users: {len(targets_with_fake)}",
    ]
    return violations, summary


def scan_root(root: Path) -> tuple[list[Violation], list[str]]:
    return analyze_files(root, iter_cmake_files(root))


def run_selftest() -> int:
    """在临时目录里构造红/绿夹具，验证 CLI 与判定逻辑。"""
    fixtures: list[tuple[str, dict[str, str], int]] = [
        ("clean split", {
            "CMakeLists.txt": """
add_library(dztd_ctp_headers INTERFACE)
add_library(dztd_ctp_fake STATIC fake.cpp)
target_link_libraries(dztd_ctp_fake PUBLIC dztd_ctp_headers)
add_library(dztd_ctp_api INTERFACE)
target_link_libraries(dztd_ctp_api INTERFACE dztd_ctp_headers "-l:thosttraderapi_se.so")
add_executable(real_only main.cpp)
target_link_libraries(real_only PRIVATE dztd_ctp_api)
add_executable(fake_only test.cpp)
target_link_libraries(fake_only PRIVATE dztd_ctp_fake)
add_executable(headers_only h.cpp)
target_link_libraries(headers_only PRIVATE dztd_ctp_headers)
""",
        }, 0),
        ("clean MD split", {
            "CMakeLists.txt": """
add_library(dzmd_ctp_headers INTERFACE)
add_library(dzmd_ctp_fake STATIC fake_md.cpp)
add_library(dzmd_ctp_api INTERFACE)
target_link_libraries(dzmd_ctp_api INTERFACE dzmd_ctp_headers "-l:thostmduserapi_se.so")
add_executable(real_md_only main.cpp)
target_link_libraries(real_md_only PRIVATE dzmd_ctp_api)
add_executable(fake_md_only test.cpp)
target_link_libraries(fake_md_only PRIVATE dzmd_ctp_fake)
add_executable(live_cli cli.cpp)
target_link_libraries(live_cli PRIVATE dzmd_ctp_api dztd_ctp_api)
""",
        }, 0),
        ("direct mix", {
            "CMakeLists.txt": """
add_library(dztd_ctp_api INTERFACE)
add_library(dztd_ctp_fake STATIC fake.cpp)
add_executable(bad test.cpp)
target_link_libraries(bad PRIVATE dztd_ctp_fake dztd_ctp_api)
""",
        }, 1),
        ("transitive mix", {
            "CMakeLists.txt": """
add_library(dztd_ctp_api INTERFACE)
add_library(dztd_ctp_fake STATIC fake.cpp)
add_library(mid INTERFACE)
target_link_libraries(mid INTERFACE dztd_ctp_api)
add_executable(bad test.cpp)
target_link_libraries(bad PRIVATE dztd_ctp_fake mid)
""",
        }, 1),
        ("fake itself links real", {
            "CMakeLists.txt": """
add_library(dztd_ctp_api INTERFACE)
add_library(dztd_ctp_fake STATIC fake.cpp)
target_link_libraries(dztd_ctp_fake PUBLIC dztd_ctp_api)
""",
        }, 1),
        ("raw vendor lib + fake", {
            "CMakeLists.txt": """
add_library(dztd_ctp_fake STATIC fake.cpp)
add_executable(bad test.cpp)
target_link_libraries(bad PRIVATE dztd_ctp_fake "${CMAKE_SOURCE_DIR}/lib/thosttraderapi_se.lib")
""",
        }, 1),
        ("openctp real + fake", {
            "CMakeLists.txt": """
add_library(dztd_ctp_tts_api INTERFACE)
add_library(dztd_ctp_fake STATIC fake.cpp)
add_executable(bad test.cpp)
target_link_libraries(bad PRIVATE dztd_ctp_fake dztd_ctp_tts_api)
""",
        }, 1),
        ("dynamic target with fake", {
            "CMakeLists.txt": """
add_library(dztd_ctp_fake STATIC fake.cpp)
foreach(t Foo Bar)
    target_link_libraries(prefix_${t} PRIVATE dztd_ctp_fake)
endforeach()
""",
        }, 1),
        ("comments do not count", {
            "CMakeLists.txt": """
add_library(dztd_ctp_api INTERFACE)
add_library(dztd_ctp_fake STATIC fake.cpp)
# target_link_libraries(fake_only PRIVATE dztd_ctp_api)
add_executable(fake_only test.cpp)
target_link_libraries(fake_only PRIVATE dztd_ctp_fake)  # dztd_ctp_api
""",
        }, 0),
        ("multiline call parsed", {
            "CMakeLists.txt": """
add_library(dztd_ctp_api INTERFACE)
add_library(dztd_ctp_fake STATIC fake.cpp)
add_executable(bad test.cpp)
target_link_libraries(bad
    PRIVATE
    dztd_ctp_fake
    dztd_ctp_api)
""",
        }, 1),
        ("two intermediates transitive", {
            "CMakeLists.txt": """
add_library(dztd_ctp_api INTERFACE)
add_library(dztd_ctp_fake STATIC fake.cpp)
add_library(mid_real INTERFACE)
target_link_libraries(mid_real INTERFACE dztd_ctp_api)
add_library(mid_fake INTERFACE)
target_link_libraries(mid_fake INTERFACE dztd_ctp_fake)
add_executable(bad_mid test.cpp)
target_link_libraries(bad_mid PRIVATE mid_real mid_fake)
""",
        }, 1),
        ("account session and assembly test targets on fake", {
            "CMakeLists.txt": """
add_library(dztd_ctp_api INTERFACE)
target_link_libraries(dztd_ctp_api INTERFACE "-l:thosttraderapi_se.so")
add_library(dztd_ctp_fake STATIC fake.cpp)
add_executable(dztd_ctp_td_cancel_order_test test.cpp)
target_link_libraries(dztd_ctp_td_cancel_order_test PRIVATE dztd_ctp_fake)
add_executable(dztd_ctp_td_place_order_validation_test test.cpp)
target_link_libraries(dztd_ctp_td_place_order_validation_test PRIVATE dztd_ctp_fake)
add_executable(dztd_ctp_td_position_lifecycle_test test.cpp)
target_link_libraries(dztd_ctp_td_position_lifecycle_test PRIVATE dztd_ctp_fake)
add_executable(dztd_ctp_td_login_chain_test test.cpp)
target_link_libraries(dztd_ctp_td_login_chain_test PRIVATE dztd_ctp_fake)
add_executable(dztd_ctp_td_query_channel_test test.cpp)
target_link_libraries(dztd_ctp_td_query_channel_test PRIVATE dztd_ctp_fake)
add_executable(dztd_ctp_td_order_report_test test.cpp)
target_link_libraries(dztd_ctp_td_order_report_test PRIVATE dztd_ctp_fake)
add_executable(dztd_ctp_td_session_lifecycle_test test.cpp)
target_link_libraries(dztd_ctp_td_session_lifecycle_test PRIVATE dztd_ctp_fake)
add_executable(dztd_ctp_td_api_assembly_test test.cpp)
target_link_libraries(dztd_ctp_td_api_assembly_test PRIVATE dztd_ctp_fake)
add_executable(dztd_ctp_td_l3_concurrency_test test.cpp)
target_link_libraries(dztd_ctp_td_l3_concurrency_test PRIVATE dztd_ctp_fake)
add_executable(dztd_ctp main.cpp)
target_link_libraries(dztd_ctp PRIVATE dztd_ctp_api)
""",
        }, 0),
        ("lifecycle target mixed real and fake", {
            "CMakeLists.txt": """
add_library(dztd_ctp_api INTERFACE)
add_library(dztd_ctp_fake STATIC fake.cpp)
add_executable(dztd_ctp_td_position_lifecycle_test test.cpp)
target_link_libraries(dztd_ctp_td_position_lifecycle_test PRIVATE dztd_ctp_fake dztd_ctp_api)
""",
        }, 1),
        ("assembly target mixed real and fake", {
            "CMakeLists.txt": """
add_library(dztd_ctp_api INTERFACE)
add_library(dztd_ctp_fake STATIC fake.cpp)
add_executable(dztd_ctp_td_api_assembly_test test.cpp)
target_link_libraries(dztd_ctp_td_api_assembly_test PRIVATE dztd_ctp_fake dztd_ctp_api)
""",
        }, 1),
        ("md direct mix", {
            "CMakeLists.txt": """
add_library(dzmd_ctp_api INTERFACE)
add_library(dzmd_ctp_fake STATIC fake_md.cpp)
add_executable(bad_md test.cpp)
target_link_libraries(bad_md PRIVATE dzmd_ctp_fake dzmd_ctp_api)
""",
        }, 1),
        ("md raw vendor lib + fake", {
            "CMakeLists.txt": """
add_library(dzmd_ctp_fake STATIC fake_md.cpp)
add_executable(bad_md test.cpp)
target_link_libraries(bad_md PRIVATE dzmd_ctp_fake "${CMAKE_SOURCE_DIR}/lib/thostmduserapi_se.so")
""",
        }, 1),
        ("md transitive mix", {
            "CMakeLists.txt": """
add_library(dzmd_ctp_api INTERFACE)
add_library(dzmd_ctp_fake STATIC fake_md.cpp)
add_library(mid_md INTERFACE)
target_link_libraries(mid_md INTERFACE dzmd_ctp_api)
add_executable(bad_md test.cpp)
target_link_libraries(bad_md PRIVATE dzmd_ctp_fake mid_md)
""",
        }, 1),
        ("md gateway target mixed real and fake", {
            "CMakeLists.txt": """
add_library(dzmd_ctp_api INTERFACE)
add_library(dzmd_ctp_fake STATIC fake_md.cpp)
add_executable(dzmd_ctp_md_login_chain_test test.cpp)
target_link_libraries(dzmd_ctp_md_login_chain_test PRIVATE dzmd_ctp_fake dzmd_ctp_api)
""",
        }, 1),
    ]
    expected_stderr_markers = {
        "two intermediates transitive": ("CMakeLists.txt:", "bad_mid"),
        "lifecycle target mixed real and fake": (
            "CMakeLists.txt:", "dztd_ctp_td_position_lifecycle_test"),
        "assembly target mixed real and fake": (
            "CMakeLists.txt:", "dztd_ctp_td_api_assembly_test"),
        "md direct mix": ("CMakeLists.txt:", "bad_md"),
        "md raw vendor lib + fake": ("CMakeLists.txt:", "bad_md"),
        "md transitive mix": ("CMakeLists.txt:", "bad_md"),
        "md gateway target mixed real and fake": (
            "CMakeLists.txt:", "dzmd_ctp_md_login_chain_test"),
    }

    failures: list[str] = []
    for name, files, expected in fixtures:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for rel, content in files.items():
                target = root / rel
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(content, encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(Path(__file__).resolve()), "--root", str(root)],
                capture_output=True, text=True, check=False)
            if proc.returncode != expected:
                failures.append(
                    f"{name}: expected rc={expected}, got rc={proc.returncode}\n"
                    f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")
            marker = expected_stderr_markers.get(name)
            if marker is not None and (marker[0] not in proc.stderr or marker[1] not in proc.stderr):
                failures.append(
                    f"{name}: diagnostic missing {marker}\nstderr:\n{proc.stderr}")
    if failures:
        print("selftest FAILED:", file=sys.stderr)
        for failure in failures:
            print(f"- {failure}", file=sys.stderr)
        return 1
    print(f"selftest OK: {len(fixtures)} fixtures")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", default=str(REPO_ROOT), help="repository root")
    parser.add_argument("--selftest", action="store_true", help="run fixture self-test")
    args = parser.parse_args(argv)

    if args.selftest:
        return run_selftest()

    root = Path(args.root).resolve()
    if not root.is_dir():
        print(f"error: root is not a directory: {root}", file=sys.stderr)
        return 2
    try:
        violations, summary = scan_root(root)
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    if violations:
        for violation in violations:
            print(violation.render(), file=sys.stderr)
        print(f"FAIL: {len(violations)} CTP link split violation(s); {', '.join(summary)}",
              file=sys.stderr)
        return 1
    print(f"OK: {', '.join(summary)}; no target mixes real and fake CTP libraries")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
