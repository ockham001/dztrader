#!/usr/bin/env python3
"""
check_log_format.py — dztrader 日志格式 lint 脚本

检测 spdlog / LastError::set / throw std::* / std::cerr / push_notification 的文本是否符合项目规范:
  - 格式: prose | k=v k=v （hybrid 模式）
  - prose 全英文小写开头，无句号
  - 自由文本类 k=v 的值必须双引号包裹（R6，见下）
  - 禁止多行 banner（=== 装饰线）
  - 禁止单引号包裹占位符 '{}'（应用双引号或去引号）

`std::cerr` 是 header-only 策略 SDK 唯一的诊断出口（ADR 0021 无日志 API；组件文档
bar_strategy §6 记录了这个缺口），因此与 spdlog 同一套文本规则。#163/#165 的审查各抓到
一次只靠人眼发现的措辞漂移，本检查把它机械化（issue #213）。

**R6 引号规则**（#266 启用）：`error=` / `err=` / `detail=` / `msg=` / `exception=` /
`what=` / `text=` 的值一律要求 `k="{}"`。这条规则此前只在文档里写着、检查器从未实现
（#213 关闭时遗留，当时理由是「现存 24 处历史站点需单独清扫」——清扫最终在 #266 做完，
实际是 67 处站点 / 49 条日志字符串）。

`reason=` / `name=` / `path=` / `target=` / `value=` / `message=` **有意排除**：它们既
用于自由文本也用于枚举标识符（如 `reason=negative_volume`，有测试断言锁定），静态不可
判定；强行纳入会让测试变红（#266 第一版实测 8 个失败）。这几类 key 仍需人工判断。

`push_notification(notif, message, prose)`（#493 引入的 td 登录链失败出口）只检查**第三实参
prose** —— 它是异常兜底日志格式串的 prose 部分；第二实参 message 是 UI 通知正文，允许中文，
不能按日志文本检查。调用形态约定前两个实参是变量/表达式（message 由 `*_failed_message`
纯函数构造），因此「实参表内首个字符串字面量」即 prose（#506）。字面量只取在实参表区间内
（配对 `)` 之前），跨行时在实参表内向后看（上限 `MAX_CALL_LOOKAHEAD_LINES` 行），所以
#493 的结算确认 / 合约加载 / 连接超时三处「prose 在下一行」也被覆盖，且续行上闭合后的
其它调用字面量不会被误取。

**UI 通知正文只禁一件事**（R7，见下）：`notify_ui_*.{error,warn,info,notify}` 的正文是
`FRAME_NOTIFY_UI` 的 `message`，直接进消息中心 / 常驻 toast，是给用户读的一句话
（`docs/agents/review-checklist.md` §2.6）。它**不走** R1–R6：UI 文案允许中文、允许句号，
按日志文本规范检查只会产出误报。唯一禁止的是**内嵌 `| k=v` 日志字段**——那会让用户读到
一行日志而不是一句人话（#543，#539 M5 的同型存量）。

不在本 lint 范围的其余部分：策略输出等面向用户的展示文案。

**扫描范围**（#215）：`apps/` + `libs/` + `strategies/`。`strategies/` 是策略实现的落地处
（当前只有 `strategies/demo`），与 `libs/strategy_api`（header-only 框架）同属策略面的
`std::cerr` 诊断出口——只扫前两者时，策略自己写的 stderr 文案不在门禁内（现状 2 处，均已
合规；扩面是防回归，不是清债）。`strategies/demo/tests/` 同为扫描对象，但那里目前只有
对输出文本的**断言**（如 `has_line("未知命令：bogus，输入 help 查看命令列表")`），不含日志调用站点，所以这层
覆盖是「形态上在范围内」，不等于测试断言本身被校验。

用法:
  python scripts/check_log_format.py apps/ libs/ strategies/
  python scripts/check_log_format.py --selftest     # 只跑规则自测（正/反样本）
  python scripts/check_log_format.py --help

退出码: 0=通过, 1=有违规

豁免机制:
  行尾 // NOLINT(log-format)         豁免单行（跨行调用的 prose 写在该行或调用起始行）
  // NOLINTBEGIN(log-format)         豁免范围开始
  // NOLINTEND(log-format)           豁免范围结束
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import NamedTuple

# spdlog 调用正则：匹配 spdlog::info(... / SPDLOG_INFO(... 等
# 捕获组 1 = 函数名（info/warn/error/...），用于后续字符串提取
SPDLOG_CALL_RE = re.compile(
    r'\b(?:spdlog::|SPDLOG_)(trace|debug|info|warn|error|critical|TRACE|DEBUG|INFO|WARN|ERROR|CRITICAL)\s*\('
)

# 其他非日志但受"错误文本规范"约束的调用（AGENTS §四：所有错误描述/异常消息）：
#   LastError::set(code, "fmt | k={}", args...)   —— C 接口边界的上下文消息
#   throw std::*("fmt | k={}")                     —— 异常消息
#   std::cerr << std::format("fmt | k={}", ...)    —— header-only SDK 的诊断出口（无 spdlog）
#   push_notification(notif, message, prose)       —— prose 是异常兜底日志的格式串（#506）
# UI 通知（notify_ui_*）面向用户，可中文，故意不在此列。push_notification 的**第二实参**
# message 同样是 UI 正文（可中文），所以只取实参表内（配对 ')' 之前）首个字符串字面量当
# prose —— 该口径成立的前提是前两个实参为变量/表达式，调用形态见 helper 的 Doxygen
# （td_account_session.h）。
OTHER_CALL_RES = (
    re.compile(r'\bpush_notification\s*\('),
    re.compile(r'\bLastError::set\s*\('),
    re.compile(r'\bthrow\s+std::[A-Za-z_][A-Za-z0-9_]*(?:<[^>]*>)?\s*\('),
    # `std::cerr << "..."` 与 `std::cerr << std::format("...")`：两个形态都要抓
    # （前者是预先拼好的字符串，后者是格式化串）。
    re.compile(r'\bstd::cerr\s*<<\s*(?:std::format\s*\(\s*)?'),
    # `std::fprintf(stderr, "fmt", ...)`：AGENTS §四 的文本规范同样约束它（"所有错误描述 /
    # 异常消息 / 日志文本"），此前不在扫描正则里 → 15 处站点全靠人眼（#561 审查实测漏了
    # 一处 `msg=%s` 未加引号）。按第一个字符串字面量取 fmt（第 2 实参），与 spdlog 同口径。
    re.compile(r'\bstd::fprintf\s*\(\s*stderr\s*,\s*'),
)

CALL_RES = (SPDLOG_CALL_RE, *OTHER_CALL_RES)

# R7（#543）：UI 通知正文不得内嵌 `| k=v` 日志字段。
#
# 与 CALL_RES 是**两套**规则，不能合并：CALL_RES 的文本按日志规范检查（禁中文、小写开头、
# 无句号），而通知正文是给用户读的一句话（允许中文、允许句号）。唯一共通的禁令是
# 「不许把日志 k=v 塞进正文」——`docs/agents/review-checklist.md` §2.6。
#
# 匹配 `notify_ui_` 成员与 `notify_ui_` 指针两种形态（`.error(` / `->error(`）。
# 四个便捷出口 `error/warn/info/notify` 的**第 1 实参**是正文；通用出口 `notify()`
# 的第 1 实参是**级别**、第 2 实参才是正文（`notify(NotifyLevel::Error, "…", false)`），
# 所以它要取第 2 实参——用 `NOTIFY_UI_LEVEL_FIRST_METHODS` 标记这一类。
NOTIFY_UI_CALL_RE = re.compile(
    r'\bnotify_ui_\s*(?:\.|->)\s*(?P<method>error|warn|info|notify)\s*\('
)

# `notify()` 的第 1 实参是级别枚举，正文在第 2 实参（从 0 起算的下标）。
NOTIFY_UI_LEVEL_FIRST_METHODS = frozenset({"notify"})

# 正文里的日志字段形态：`| k=v` 或 `| k={}`。key 按 AGENTS 命名（小写 + 下划线），
# 避免把 `a | b` 这种正常中文/英文竖线误判。`=` 后面必须是值或 `{}` 占位符。
NOTIFY_UI_PIPE_RE = re.compile(r'\|\s*[a-z][a-z0-9_]*\s*=\s*(?:\{\}|[^\s|])')

# 另一类正文污染：把 `e.what()` / `ec.message()` 直接拼进正文。它**在调用点看不见**
# k=v——异常消息自身才是 `prose | k=v`（如 "open failed | path=…"、"invalid process
# config patch | target=… error=…"），静态无从得知。可证明的形态只有「拼了异常文本」，
# 于是规则收紧为：正文里**不得出现** `what()` / `message()` 的插值（#543 复审实测：
# `notify_ui_.error(std::format("事件通道配置更新失败: {}", e.what()))` 会被漏检，
# 而它正是本票要修的形态）。
NOTIFY_UI_EXC_TEXT_RE = re.compile(r'\b(?:e|ex|err|error|ec)\.(?:what|message)\s*\(\s*\)')

# 标识符实参的回溯解析上限（行）：超过这个距离视为「静态不可判定」，不报（避免误报）。
# 本仓最长的一段是赋值到调用之间夹着若干注释行，实测 < 20 行，200 留足余量。
MAX_NOTIFY_VAR_LOOKBACK_LINES = 200

# 单条赋值语句的跨行上限（行）：与 lookback 同理，防未闭合语句把扫描拖远。
MAX_NOTIFY_VAR_STATEMENT_LINES = 12

# 跨行 lookahead 上限：调用实参表最多向后看这么多行（扫描窗 = 调用行 + 后续该数行）。
# 有上限是为了防「括号永不闭合」的宏/语法错误把扫描拖到很远、误抓无关字面量；#493/#506
# 的站点都只跨一行，上限 2 行留了重排余量。
# 跨行上限（#561）：日志站点的字面量通常在起始行或紧邻下一行（#493/#506 实测只跨一行），
# 但 `clang-format` 对长 fprintf 会排成「调用行 / 字体串行 / 实参行」三行形态——
# `std::fprintf(stderr,` 后面换行再写格式串，2 行窗口就抽不到字面量、整条漏检。
# 3 行覆盖该形态，仍远小于「把下一行别的语句字面量当成本调用」的风险距离。
MAX_CALL_LOOKAHEAD_LINES = 3

# 字符串字面量提取：从调用起始处找第一个 "..." （支持转义）
STRING_LITERAL_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')

# 中文字符检测（CJK 统一表意文字 + 标点）
NON_ENGLISH_RE = re.compile(r'[\u4e00-\u9fff\u3000-\u303f\uff00-\uffef]')

# banner 装饰线检测
BANNER_RE = re.compile(r'^={5,}|^-{5,}|\*{5,}')

# R6（#266）：自由文本类 k=v 的值必须双引号包裹（AGENTS §四「值含空格/等号/引号用双引号」）。
#
# 只覆盖「值**必然**是自由文本」的 key —— 它们的来源固定是 e.what() / sqlite3_errmsg() /
# 异常消息，几乎一定含空格或冒号（如 `no such table: orders`）。
#
# 边界是**实测**出来的，不是猜的（#266 第一版把 reason 也纳入，直接让 8 个测试变红）：
#   - `reason=`   两种用法并存：`reason="{}"` 传 e.what()（自由文本）与 `reason={}` 传
#     `negative_volume` / `invalid_price` 一类**枚举标识符**（AGENTS 规定枚举不加引号）。
#     静态无法区分，故排除。`libs/strategy_api/tests/bar_strategy_position_test.cpp` 有断言
#     `reason=negative_volume` 锁定这一点。
#   - `name/path/target/value/message=` 同理：可能是标识符也可能是自由文本，排除。
#     （`message=` 在本仓多为 UI 文案/结构化消息字段，不按日志 k=v 规则强制引号。）
#
# **`value=` 为何仍排除（#215 重审）**：#215 的 AC 曾要求「合成一个 `value={}` 用例变红」，
# 但把它加进本规则会让**全部 19 处现存站点误报**，故维持排除：
#   - 15 处实参是**数字**（`dt_formatter.h` ×7、`td_row_json.cpp` ×4、
#     `md_api_subscribe.cpp` ×2、`series_internal.h` ×1、`config_file.h` ×1）——
#     AGENTS §四「ID/数字/枚举不加引号」，加引号才是违规；
#   - 4 处**运行期已经加过引号**（`config.h` 的 `throw_*` 传 `describe_value` /
#     `describe_string` 的产物 ×3、`manager.h` 的 `run_param_set` 传 `quote_log_value()`
#     的结果 ×1）。其中字符串实参最典型：`describe_string("a b")` 已返回 `"a b"`（含引号），
#     静态再加一层会打出 `value=""a b""`，与 #162 的 HARD 命中（`value={}` 打出
#     `value=a=b`）是同一类 JSON/日志解析破坏。`bar_strategy_config_test.cpp` 的
#     `value="a/b"` / `value=[]` 断言锁定了运行期这一层的实际输出。
# 即 #215「为什么必须做」举的 `param set tag a=b` 场景，**已由 `manager.h` 的
# `quote_log_value()` 在运行期修好**，静态规则是多余的、且必然误报。
# 同 `reason=` 一样，`value=` 的引号仍需人工判断——这正是 AGENTS §四「两类用法混用的 key
# 不在机械规则内」的既定口径。纳入规则的 key，其全部现存站点在启用时都已核对过取值来源
# （见 #266 issue 的 AC）。
FREE_TEXT_KEYS = ("error", "err", "detail", "msg", "exception", "what", "text")
# 两种占位符形态都要抓：spdlog/std::format 用 `{}`，printf 系用 `%s`（#561）。
# 只抓 `{}` 时，`std::fprintf(stderr, "... msg=%s", ...)` 的同类违规会零命中——
# 本票审查实测：改了 `msg=%s` 的引号，但 R6 对 `%s` 形态根本不报，等于规则没生效。
UNQUOTED_FREE_TEXT_RE = re.compile(r'(?<![\w"])(' + "|".join(FREE_TEXT_KEYS) + r')=(?:\{\}|%s)')

# printf 系调用可能跨行（`std::fprintf(stderr,\n "..."`），而通用实参抽取只看
# MAX_CALL_LOOKAHEAD_LINES 行——`std::fprintf(stderr, ` 后换行再写字体串的形态会漏抽。
# 用一条专用正则直接取「fprintf(stderr, 之后的首个字符串字面量」，跨行也成立。
FPRINTF_FMT_RE = re.compile(
    r'\bstd::fprintf\s*\(\s*stderr\s*,\s*"((?:[^"\\]|\\.)*)"', re.S)

# selftest 样本：(文本, 期望违规规则集合)。精确集合相等——既挡漏报，也挡「塌缩成永远报
# 同一条」的退化（与 check_json_vendor_version.py 同一套做法）。
SELFTEST_CASES: list[tuple[str, set[str]]] = [
    # 必须报
    ("db open failed | path={} error={}", {"log-format/unquoted-free-text"}),
    ("query failed | error={}", {"log-format/unquoted-free-text"}),
    ("io failed | detail={} msg={}", {"log-format/unquoted-free-text"}),
    ("cerr path | err={}", {"log-format/unquoted-free-text"}),
    # printf 系（#561）：`%s` 与 `{}` 是同一条 R6 的两种占位符形态。
    # 只认 `{}` 时 `std::fprintf(stderr, "... msg=%s", ...)` 零命中，等于规则没生效。
    ("fprintf path | msg=%s", {"log-format/unquoted-free-text"}),
    ("fprintf path | error=%s detail=%s", {"log-format/unquoted-free-text"}),
    # 已经合规
    ('db open failed | path={} error="{}"', set()),
    ('failed | error="{}" detail="{}"', set()),
    ('fprintf path | msg="%s"', set()),
    # **排除**的 key：枚举标识符与自由文本混用，静态不可判定 —— 现实证据见
    # bar_strategy_position_test.cpp 的 `reason=negative_volume` 断言
    ("intent rejected | instrument={} intent={} reason={}", set()),
    ("db rebuilt | path={} reason={} backup={}", set()),
    ("changed | name={} target={} value={} message={}", set()),
    # `value=` 单独锁一道（#215 重审）：数字实参（`dt_formatter.h` / `td_row_json.cpp` 等
    # 15 处）与「运行期已加引号」的 helper 产物（describe_value/describe_string/
    # quote_log_value，共 4 处）都不能被静态规则要求再加引号。见 FREE_TEXT_KEYS 上方注释。
    ("invalid config | field={} value={} range={}", set()),
    ("param changed | name={} value={} instruments={}", set()),
    # 不相关 key：ID/数字/枚举
    ("placed | order_id={} error_id={}", set()),
    ("frame | type={} state={} ret={} count={}", set()),
    # 单词里碰巧含 key 名不算（\b 锚定）
    ("not_a_key | myerror={} error_code={}", set()),
    # push_notification 的 prose 第三实参走同一套 R3/R5（#506）：合规 / 中文 / 大写开头 /
    # 句号结尾各一条，锁住「调用类型扩了、规则边界没漂移」。
    ("td connect timeout notify failed", set()),
    ("认证失败通知发送失败", {"log-format/non-english"}),
    ("Td connect timeout notify failed", {"log-format/prose-case"}),
    ("td connect timeout notify failed.", {"log-format/prose-period"}),
]


def run_selftest() -> int:
    """把已知正/反样本喂给 check_string，确认 R6 与既有规则的行为没漂移。"""
    failures = 0
    for text, expected in SELFTEST_CASES:
        got = {rule for rule, _, _ in check_string(text)}
        if got != expected:
            print(f"selftest FAIL {text!r}: expected {sorted(expected) or 'none'}, "
                  f"got {sorted(got) or 'none'}", file=sys.stderr)
            failures += 1
    if failures:
        print(f"selftest FAILED: {failures} case(s)", file=sys.stderr)
        return 1
    print(f"selftest: {len(SELFTEST_CASES)} log-string forms behave as expected")
    return 0



@dataclass
class Violation:
    file: Path
    line: int
    column: int
    rule: str
    message: str
    suggestion: str = ""


def _argument_span(lines: list[str], idx: int, start: int,
                   max_lines: int = MAX_CALL_LOOKAHEAD_LINES) -> str | None:
    """收集第 idx 行 start 列起、跨行到配对 ')' 之前的调用实参表文本。

    返回 None 表示实参表在 max_lines 行内没闭合（更长的跨行调用属已知漏检边界）。
    只在**实参表区间**内取字面量，所以续行上「调用闭合之后」的别的调用 / 语句的字面量
    不会被误当成本调用的文案（#506 审查 finding 1）。
    字符串字面量内部的括号不参与计数；调用自己的 '(' 已被调用正则匹配吃掉，从 1 起算。

    `max_lines` 由调用方给。默认 `MAX_CALL_LOOKAHEAD_LINES`（3）覆盖 #493/#506 的实测
    形态与 clang-format 的长 fprintf 三行排布（调用行 / 字体串行 / 实参行，见该常数注释）；
    通知正文可以是 `std::string("...") + a + b` 这类长表达式（`shm_manager.cpp` 的多行
    形态），要更宽的窗。两处共用同一份实现——body 逐行相同、只有这个常数不同，分别维护
    必然分叉（review-checklist §2.4）。
    """
    text = "\n".join(lines[idx:idx + max_lines + 1])
    depth = 1
    i = start
    while i < len(text):
        ch = text[i]
        if ch == '"':
            i += 1
            while i < len(text) and text[i] != '"':
                i += 2 if text[i] == '\\' else 1
        elif ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
            if depth == 0:
                return text[start:i]
        i += 1
    return None


class LogString(NamedTuple):
    """受检调用实参表里的第一个字符串字面量及其位置。

    line_offset = 0 表示与调用起始同行，1/2 表示在第 1/2 个后续行（跨行调用，#506）；
    column 是字面量所在行的 1-based 列号。
    """

    content: str
    line_offset: int
    column: int


def extract_log_string(lines: list[str], idx: int) -> LogString | None:
    """提取第 idx 行（0-based）受检调用的第一个字符串字面量。

    依次尝试 spdlog / LastError::set / throw std::* / std::cerr / push_notification。
    括号调用的字面量只取在**实参表区间内**（跨行时向后看，配对 ')' 之前才算）——因此
    不会抓下一行其它调用 / 语句的字面量；实参表超过 MAX_CALL_LOOKAHEAD_LINES 行则漏检。
    `std::cerr <<` 不带 `std::format(` 时没有实参表可界定，保守地只扫同行。
    """
    line = lines[idx]
    for call_re in CALL_RES:
        m = call_re.search(line)
        if not m:
            continue
        if "(" in line[m.start():m.end()]:
            span = _argument_span(lines, idx, m.end())
            if span is None:
                continue
            sm = STRING_LITERAL_RE.search(span)
            if not sm:
                continue
            line_offset = span.count("\n", 0, sm.start())
            if line_offset:
                column = sm.start() - (span.rfind("\n", 0, sm.start()) + 1) + 1
            else:
                column = m.end() + sm.start() + 1
            return LogString(sm.group(1), line_offset, column)
        # `std::cerr <<` 后面没跟 `std::format(`：没有实参表可以界定，只扫同行（跨行的
        # `std::cerr <<` 换行再接字面量因此不覆盖 —— 保守取舍，避免把下一行别的语句的字面量
        # 当成本调用的文案）。
        sm = STRING_LITERAL_RE.search(line[m.end():])
        if sm:
            return LogString(sm.group(1), 0, m.end() + sm.start() + 1)
    return None


def check_string(content: str) -> list[tuple[str, str, str]]:
    """检查字符串内容，返回 [(rule, message, suggestion), ...]。"""
    violations: list[tuple[str, str, str]] = []

    # R1: missing-pipe — prose 部分含 ": {}" 或 ": '"，应为 " | k={}"
    # 只检查 | 之前的部分（prose），| 之后的 k=v 值中的 : 不报错（如 listen=host:port）
    # 例: "database initialized at {}" → "database initialized | path={}"
    pipe_pos = content.find('|')
    prose_part = content if pipe_pos < 0 else content[:pipe_pos]
    if re.search(r':\s*\{[^}]*\}', prose_part) or re.search(r":\s*'[^']*'", prose_part):
        suggestion = content.replace(': ', ' | ', 1)
        # 尝试把 "at {}" 改为 "| path={}"
        suggestion = re.sub(r'\bat\s+\{([^}]*)\}', r'| path={\1}', suggestion)
        suggestion = re.sub(r'\bfrom:\s*\{([^}]*)\}', r'| path={\1}', suggestion)
        violations.append((
            "log-format/missing-pipe",
            "prose contains ': {}' or ': \"...\"', should use ' | k={}' separator",
            suggestion,
        ))

    # R2: single-quote-placeholder — 含 '{}' 单引号包裹占位符
    # 例: "username '{}' already" → "username={} "
    if "'{}'" in content or "'{}" in content:
        fixed = content.replace("'{}'", "{}").replace("'{}", "{}")
        violations.append((
            "log-format/single-quote-placeholder",
            "single-quoted placeholder '{}', use bare {} or k=\"{}\"",
            fixed,
        ))

    # R3: non-english — 含中文字符
    if NON_ENGLISH_RE.search(content):
        violations.append((
            "log-format/non-english",
            "contains non-English (Chinese) characters, must be all English",
            "translate to English",
        ))

    # R4: banner-style — 纯装饰线
    if BANNER_RE.match(content.strip()):
        violations.append((
            "log-format/banner-style",
            "decorative banner line, merge to single-line k=v",
            "SPDLOG_WARN(\"summary | k=v\")",
        ))

    # R5: prose-shape — AGENTS §四「小写开头、无句号」。
    # 只看 prose（`|` 之前）：k=v 的值由 R1/R2 与引号规则管，值里出现句号是数据不是 prose。
    if prose_part and prose_part.strip():
        prose = prose_part.strip()
        if prose[0].isupper():
            violations.append((
                "log-format/prose-case",
                "prose must start lowercase (AGENTS §四)",
                prose[0].lower() + prose[1:],
            ))
        if prose.endswith(".") and not prose.endswith(".."):
            violations.append((
                "log-format/prose-period",
                "prose must not end with a period (AGENTS §四)",
                prose.rstrip("."),
            ))

    # R6: unquoted-free-text — 自由文本类 k=v 的值必须双引号包裹（#266）
    for m in UNQUOTED_FREE_TEXT_RE.finditer(content):
        key = m.group(1)
        violations.append((
            "log-format/unquoted-free-text",
            f"free-text value '{key}={{}}' must be double-quoted: these values come "
            "from e.what()/sqlite3_errmsg() and usually contain spaces or colons "
            "(AGENTS §四)",
            content.replace(f"{key}={{}}", f'{key}="{{}}"'),
        ))

    return violations


def _split_arguments(span: str) -> list[str]:
    """把实参表切成顶层实参（逗号分隔，跳过括号 / 字符串内部的逗号）。"""
    args: list[str] = []
    depth = 0
    start = 0
    i = 0
    while i < len(span):
        ch = span[i]
        if ch == '"':
            i += 1
            while i < len(span) and span[i] != '"':
                i += 2 if span[i] == '\\' else 1
        elif ch in "({[":
            depth += 1
        elif ch in ")}]":
            depth -= 1
        elif ch == ',' and depth == 0:
            args.append(span[start:i])
            start = i + 1
        i += 1
    args.append(span[start:])
    return args


def _message_argument(span: str, method: str) -> str:
    """从实参表里取出**正文**那一段。

    `notify_ui_.error(err_msg, false)` 的 span 是 `err_msg, false`——只有第一段是正文，
    第二段是 popup。不切分会让「实参是裸标识符」的判定 `fullmatch` 永远失配，从而漏掉
    双实参形态（#543 复审实测：`notify_ui_.error(err_msg, false)` 曾整类漏检）。

    通用出口 `notify(level, msg, popup)` 的正文在**第 2 实参**（第 1 个是级别枚举）；
    按第 1 实参判会把 `NotifyLevel::Error` 当正文，正文反而从不被检查（复审 finding：
    这一度让 `notify()` 形态整个掉出 R7 覆盖）。
    """
    args = _split_arguments(span)
    index = 1 if method in NOTIFY_UI_LEVEL_FIRST_METHODS else 0
    if index >= len(args):
        return ""
    return args[index]


def _resolve_identifier_argument(lines: list[str], idx: int, arg: str) -> str | None:
    """实参是裸标识符时，回溯它在本函数内的最近一次赋值，返回赋值语句文本。

    返回 None 表示无法静态定位（成员变量 / 参数 / 超出回溯窗 / 已越过函数边界）。

    **这是近似，不是证明**：只看「行首 `}`」判函数边界，且回溯到最近一次赋值为止，因此
    「同名变量在外层声明、内层花括号里又遮蔽一次」的情形会取到内层那次（复审实测的
    误报形态）。取舍是**宁可误报不漏报**——正文里出现日志形态的代价是用户读到一行日志，
    而误报的代价只是让人把那次赋值的名字改掉或换一句 prose。误报可用行尾
    `// NOLINT(log-format)` 豁免。

    函数边界用「行首 `}`」近似：本仓风格是 namespace 内函数以列 0 的 `}` 收尾，
    变量不可跨该行引用（成员变量与全局量本来就不会在函数内赋值，回溯不到）。
    """
    m = re.fullmatch(r"\s*([A-Za-z_]\w*)\s*", arg)
    if not m:
        return None
    var = m.group(1)
    assign_re = re.compile(rf"\b{re.escape(var)}\b\s*(?<![=!<>])=(?!=)")
    for k in range(idx - 1, max(-1, idx - 1 - MAX_NOTIFY_VAR_LOOKBACK_LINES), -1):
        line = lines[k]
        if line.startswith("}"):
            return None  # 出了当前函数/命名空间块
        if not assign_re.search(line):
            continue
        # 命中赋值：把该语句拼到分号为止（跨行赋值）
        buf = line
        n = k + 1
        while ";" not in buf and n < len(lines) and n - k <= MAX_NOTIFY_VAR_STATEMENT_LINES:
            buf += " " + lines[n]
            n += 1
        return " ".join(buf.split())
    return None


def check_notify_body(content: str) -> bool:
    """R7 判定：通知正文是否内嵌了 `| k=v` 日志字段，或拼了异常文本。"""
    return (NOTIFY_UI_PIPE_RE.search(content) is not None or
            NOTIFY_UI_EXC_TEXT_RE.search(content) is not None)


def check_notify_ui_line(lines: list[str], idx: int) -> tuple[int, str] | None:
    """检查第 idx 行（0-based）的 notify_ui_* 调用正文。

    返回 `(报告行号 1-based, 命中文本)`；无违规返回 None。报告行固定是**调用起始行**——
    修法是给该调用换一句 prose，而不是改别处的赋值（同一变量仍要按日志规范供日志使用）。
    """
    m = NOTIFY_UI_CALL_RE.search(lines[idx])
    if not m:
        return None
    span = _argument_span(lines, idx, m.end(), MAX_NOTIFY_VAR_STATEMENT_LINES)
    if span is None:
        return None
    # 只取正文那一段；popup 是 bool 字面量，不是正文。
    body_span = _message_argument(span, m.group("method"))
    if check_notify_body(body_span):
        return idx + 1, " ".join(body_span.split())
    resolved = _resolve_identifier_argument(lines, idx, body_span)
    if resolved is not None and check_notify_body(resolved):
        return idx + 1, resolved
    return None


def check_file(path: Path) -> list[Violation]:
    """检查单个文件，返回违规列表。"""
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return []

    violations: list[Violation] = []
    in_nolint_block = False

    for idx, line in enumerate(lines, start=1):
        stripped = line.strip()

        # NOLINT 块控制
        if "NOLINTBEGIN(log-format)" in stripped:
            in_nolint_block = True
            continue
        if "NOLINTEND(log-format)" in stripped:
            in_nolint_block = False
            continue
        # 单行豁免
        if "NOLINT(log-format)" in stripped:
            continue
        if in_nolint_block:
            continue

        # 注释行不做任何检查：行注释里的示例代码不是调用站点（复审实测：把历史形态
        # 写成 `// notify_ui_.error(std::string("failed | name=") + name);` 会误报 R7）。
        # 只判 `//`——块注释内的行通常不以 `//` 开头，但那种情形下整行是散文，
        # 也命中不了 R7 的调用正则之外的东西，风险与收益相称。
        if stripped.startswith("//"):
            continue

        result = extract_log_string(lines, idx - 1)
        if result:
            content, line_offset, column = result
            # 跨行的 prose 报在字面量所在行（= 修复动作所在行）；NOLINT 写该行或调用起始行
            # 都能豁免 —— 调用起始行在循环里已被跳过，该行在下面显式判定。
            report_line = idx + line_offset
            if line_offset and "NOLINT(log-format)" in lines[report_line - 1]:
                continue
            for rule, msg, suggestion in check_string(content):
                violations.append(Violation(
                    file=path,
                    line=report_line,
                    column=column,
                    rule=rule,
                    message=msg,
                    suggestion=suggestion,
                ))

        # R7 是独立的第二条规则：通知正文不走 R1–R6（允许中文/句号），只禁内嵌 `| k=v`。
        # 同一行可能既是受检日志站点又是 notify_ui 调用，故不放在 else 分支。
        notify_hit = check_notify_ui_line(lines, idx - 1)
        if notify_hit is not None:
            violations.append(Violation(
                file=path,
                line=notify_hit[0],
                column=1,
                rule="log-format/notify-ui-body",
                message="ui notification body is a log line, not prose: contains '| k=v'",
                suggestion=notify_hit[1],
            ))

    return violations


def format_violation(v: Violation) -> str:
    """格式化单条违规为标准 lint 输出。"""
    location = f"{v.file}:{v.line}:{v.column}"
    line1 = f"{location}: {v.rule}: {v.message}"
    if v.suggestion and v.suggestion != "translate to English":
        line2 = f'  suggestion: "{v.suggestion}"'
        return f"{line1}\n{line2}"
    return line1


def main() -> int:
    parser = argparse.ArgumentParser(
        description="dztrader 日志格式 lint（prose | k=v 规范）"
    )
    parser.add_argument(
        "paths",
        nargs="*",
        type=Path,
        help="待扫描的目录或文件（如 apps/ libs/ strategies/）；--selftest 时可省略",
    )
    parser.add_argument(
        "--extensions",
        default=".cpp,.h,.hpp,.cc",
        help="扫描的文件扩展名（逗号分隔，默认 .cpp,.h,.hpp,.cc）",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="只跑规则自测（注入已知正/反样本，不扫仓库）",
    )
    args = parser.parse_args()

    if args.selftest:
        return run_selftest()
    if not args.paths:
        parser.error("paths are required unless --selftest is given")

    exts = set(args.extensions.split(","))
    all_violations: list[Violation] = []
    files_scanned = 0

    for target in args.paths:
        if target.is_file():
            if target.suffix in exts:
                all_violations.extend(check_file(target))
                files_scanned += 1
        elif target.is_dir():
            for path in sorted(target.rglob("*")):
                if path.suffix in exts:
                    all_violations.extend(check_file(path))
                    files_scanned += 1

    if not all_violations:
        print(f"OK: {files_scanned} files scanned, no log-format violations", file=sys.stderr)
        return 0

    for v in all_violations:
        print(format_violation(v))

    print(
        f"\nFAIL: {len(all_violations)} violation(s) in {files_scanned} files",
        file=sys.stderr,
    )
    return 1


if __name__ == "__main__":
    sys.exit(main())
