#!/usr/bin/env python3
"""mutation_probe.py — 变异探测：本票新增的纯函数模块，测试真的能抓到错吗？

## 为什么需要（#557 复盘的第 1 条）

#557 的首版 **2404 个测试全绿、build/test/preflight 三槽全绿**，然后 6 轮审查挖出
**8 个真实缺陷**，第 5 轮审查的原话是：

    "Gates green — both defects are behavioral, not caught by the suite."

同一个形态在本波反复出现：
  - #552：删掉整个 resize re-clamp `watch([viewport, form])` 后 **33 例全绿、全量 2133 例仍全绿**
  - #552：删掉 `focusIsInside` 守卫后焦点被抢回 trigger，**出仓 37 例仍全绿**
  - #557：`expect(...cancel-order-close...).exists()).toBe(true)` 断言一个**无条件渲染**的元素
  - #557：`toContain('成交')` 断言 AllTraded，而文案是「已**未成交**余量」——子串即命中

「测试通过」在这些都成立，所以**门禁的绿灯对这类错误没有任何判别力**。判据只能是：
把实现改坏，测试会不会红。

## 本脚本做什么

对指定文件的**判定类 token**做确定性变异（不改语义等价的地方），每变异一次跑一次
相关测试文件，统计「存活变异」（测试没抓到）与「被杀死」（测试抓到了）：

    # --test 相对 apps/webui/frontend；也接受 apps/webui/frontend/ 前缀的仓根相对路径
    python3 scripts/mutation_probe.py src/composables/orderReprice.ts \\
        --test src/composables/__tests__/orderReprice.spec.ts --max 20

**它是探针，不是门禁**：不做存活性阈值判定、不进 preflight、不阻断 push。理由：
变异测试的绝对分数依赖实现风格，设阈值必然产生 #535 那种「误拦 79% 工单」的假告警。
它回答的是一个只有人能问的问题——「我这批测试到底有没有判别力？」——答案是给人看的
（存活变异逐条打印出来）。

## 变异算子（保守，避免等价变异污染信号）

只变异「改了就该有测试变红」的位置：
  - 比较运算符翻转：`>` ↔ `>=`、`<` ↔ `<=`、`===` ↔ `!==`、`>` → `<`
  - 布尔字面量翻转：`true` ↔ `false`
  - return 表达式短路：`return X` → `return X && false`（只在 X 读起来像布尔判定时）
  - 布尔字面量翻转：判定位置的 `true` ↔ `false`

**不做**的变异（会产生大量等价变异，把信号淹掉）：字符串字面量、数字常量的 ±1、
导入/格式/注释。

## 用法

    # JS/TS（默认）——只支持纯 .ts/.js/.tsx 模块；.vue/.svelte SFC 直接 exit 2
    # --test 相对 apps/webui/frontend；也接受带 apps/webui/frontend/ 前缀的仓根相对路径
    python3 scripts/mutation_probe.py <源文件> --test <测试文件> [--max N] [--baseline]

    # C++（#684）
    python3 scripts/mutation_probe.py <源文件> --lang cpp --target <cmake-target> \\
        [--build-dir <dir>] [--max N] [--baseline]

聚焦改动区域（#1191，两分支通用）：`--lines START-END`（可重复/逗号分隔/单行 `N`）或
`--changed-from <ref>`（按 `git diff -U0 <ref> -- <源文件>` 推导；与 `--lines` 并集；
源文件在 `<ref>` 中不存在（新建 / untracked）时整文件视为改动范围，#1245）。
聚焦时在 baseline 前打印 `focus: <行段> candidates=N will_try=M`；范围内 0 候选给出
明确提示并 exit 2（不能据此判定判别力）。参数细节见 `--help`。

`--baseline` 先确认基线是绿的：基线不绿时任何「变异存活」都没有意义（本来就红）。

### C++ 分支怎么做到「不改工作区」

JS 分支是**就地改文件再还原**（`_restore_source` + 信号守卫）。这条路在 C++ 侧不可
用，#678 实测过后果：备份放 `/tmp`，跨 bash 调用丢失，只能靠 git 恢复；变异让测试
**挂死**而不是失败。C++ 分支因此**完全不碰工作区**：

1. 变异写进 `<repo>/.cache/mutation/<hash>/` 下的**副本**（仓内、跨调用可见）
2. 从 `build/.../compile_commands.json` 取该 TU 的真实编译命令，`-o` 指向副本目录，
   并在 `-I` 最前面插入副本目录对应的 include 前缀（变异的是头文件时靠它优先命中）
3. 从 `ninja -t commands <target>` 取链接/归档边，把被变异对象换成本地副本后重链到
   `<hash>/<target>`，跑它
4. 头文件变异只重编**该 target 内**受影响的 TU（`ninja -t deps` 的依赖图），不是全仓

跑完 `git status --porcelain` 为空由本脚本自己断言（AC4），不留「应该没改」的口头承诺。

## 退出码

    0 = 探测完成（**不代表测试够好**，结论在读输出）
    2 = 参数/环境错误，基线测试不绿，--test 指向的测试文件不存在或写法无效，
        源文件是 .vue/.svelte SFC（不支持），或 JS 分支 0 个有效变异（无结论），
        或聚焦范围内 0 候选（无结论）
    3 = node/npm 不可用（JS 分支）／cmake、ninja 或 build 树不可用（C++ 分支）

## 已知局限（写在这里，免得被当成完备工具）

- **候选里仍有约 2–3% 是语法非法的**（正则选点挡不干净：泛型、模板字符串、跨行表达式）。
  它们被语法闸**跳过且不计入分母**——这是刻意的：算成「被杀死」会虚高判别力（假的好消息），
  算成「存活」会虚低。结果行会报出跳过数。要彻底消掉这类噪音需要 AST 级选点
  （用 `ts_syntax_check.mjs` 同一条路把候选位置也交给解析器），代价明显高于收益：
  它们已经不影响结论，只是让分母小幅波动。
- **JS/TS 分支只支持纯 `.ts`/`.js`/`.tsx` 模块，不支持 `.vue`/`.svelte` SFC**：SFC 的
  `<template>`/`<style>` 整块不是合法 TS；源文件是 SFC 后缀，或以 `<template`/`<script`/
  `<style` 开头时，本脚本在 node_modules 检查与 baseline **之前**直接 exit 2 并给出明确
  错误（把 `<script>` 抽成 `.ts` 再探，或人工探针）。支持 SFC 需要行号映射，另开票。
- **0 个有效变异不给判别力结论**：所有候选都被语法闸跳过时（`syntax_checked == 0`），
  结果行改为「没有有效变异，本次不能判定测试判别力」，JS 分支以 exit 2 退出——不再打印
  「全部变异被杀死」的假绿。C++ 分支同样打印无结论提示，但沿用原退出码 0（结论读输出）；
  聚焦范围内 0 候选例外：两分支都在 baseline 前提示无结论并 exit 2。
- 只做**单点**变异，抓不到「两处同时改才暴露」的缺陷。
- 算子覆盖面窄：抓不到「实现逻辑与需求反向但测试也反向」这类（#557 的 D2 就是：测试
  断言了文案里的 `0 手`，而 0 本身就是错的——变异救不了错的 oracle）。
- 每个变异跑一次全量测试文件，代价 = 变异数 × 测试耗时。用 `--max` 控制。
- C++ 分支的算子**按行**选点，跳过单行语句/块删除之外的语法定界（跨行的 if 条件、
  宏展开体、模板特化不选）。它找的是「这个判定有没有人管」，不是完备的变异生成器。
- C++ 分支只支持**单文件**变异（一次一个 TU 或一个头）：头文件变异会让多个 TU 重编，
  但仍只针对 `--target` 这一个测试目标。
"""

from __future__ import annotations

import argparse
import atexit
import hashlib
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path, PurePosixPath

REPO_ROOT = Path(__file__).resolve().parent.parent
FE_DIR_REL = Path("apps") / "webui" / "frontend"
FE_DIR = REPO_ROOT / FE_DIR_REL
@dataclass(frozen=True)
class Mutation:
    """一处可变异点：原文片段 → 变异片段。"""

    lineno: int
    original: str
    mutated: str
    kind: str


@dataclass(frozen=True)
class RangeMutation:
    """C++ 侧的可变异点：按**行跨度**替换（删语句/删块要吃掉多行，不能只换一行）。"""

    start_line: int
    end_line: int
    original: str
    mutated: str
    kind: str


# 比较运算符翻转。顺序有意义：先长后短，避免 `>=` 被 `>` 的规则先吃掉。
COMPARISON_FLIPS = [
    (">=", ">"), (">", ">="),
    ("<=", "<"), ("<", "<="),
    ("!==", "==="), ("===", "!=="),
    ("!=", "=="), ("==", "!="),
]

# 只在这些上下文里变异比较符：`if (...)` / `return` / `? :` 之类判定位置。
# 在算术或类型标注里翻转会把代码改成编译错误，那不叫「测试抓到了」，叫「改坏了」——
# 所以只在行内已出现判定关键字时变异。
DECISION_HINT = re.compile(r"\b(if|while|return|filter|some|every|find)\b|&&|\|\||[?:]")


def find_mutations(source: str) -> list[Mutation]:
    """确定性枚举可变异点（同一输入永远同样顺序、同样集合）。

    **类型声明必须被排除**：TypeScript 的类型在运行时被完全擦除，变异一个类型联合的
    布尔字面量不改变任何行为——它 100% 是等价变异，只会把信号淹掉（首版实测 3/8 存活
    全是这一类）。同理跳过只看声明不看行为的 interface/type 块内部。
    """
    out: list[Mutation] = []
    in_type_block = False
    for idx, line in enumerate(source.splitlines(), start=1):
        stripped = line.strip()

        # 跟踪类型声明块：`export type X =` / `interface X {` 开始，花括号配平或空行结束。
        # 顶层 `export type` 常常是联合类型跨多行（每行以 `|` 或 `{` 开头）。
        if re.match(r"^(export\s+)?(type|interface)\s+\w+", stripped):
            in_type_block = not stripped.rstrip().endswith(";") and not stripped.endswith(",")
            continue
        if in_type_block:
            # 块内跳过；遇到明显回到实现的行（export function / const / 空行后的非 `|` 行）收尾
            if re.match(r"^(export\s+)?(function|const|let|class|\*|/)", stripped):
                in_type_block = False
            else:
                continue

        # 注释行与 import 行不参与（改注释不影响行为；改 import 只会让测试直接报错，
        # 那种「红」不是判别力证据）。
        if stripped.startswith(("//", "*", "/*")):
            continue
        if stripped.startswith("import "):
            continue
        # 行内类型标注（`const x: Foo = ...` 的 `: Foo`）不在变异范围：只跳过纯声明行。
        if re.match(r"^(export\s+)?(type|interface)\s", stripped):
            continue

        # 1) 布尔字面量翻转——只在**表达式位置**（return / ? / && / || / if 之后），
        #    且该行不像类型或对象字面量。
        if DECISION_HINT.search(stripped) and not stripped.startswith(("{", "|")):
            for lit, flipped in ((" true", " false"), (" false", " true")):
                if lit in line and "boolean" not in line:
                    out.append(Mutation(idx, line, line.replace(lit, flipped, 1), "bool-flip"))
                    break

        # 2) 比较运算符翻转（仅在判定行）。
        #
        # **必须排除类型标注与泛型实参**：`row: Pick<TdOrderRow, 'volume' | 'volume_traded'>,`
        # 这一行含 `>`，把它翻成 `>=` 得到的是**语法错误**——测试"红"是因为代码编译不过，
        # 不是因为它抓到了行为错。这类假"被杀死"会虚高判别力（首版实测 3 处）。
        # 判据：签名/类型位置的行（含 `Pick<`、`<>` 泛型、`: SomeType`、参数列表里没有
        # 判定语境）不参与比较符变异。
        is_type_position = bool(
            re.search(r"\bPick<|: *[A-Z]\w*<|<[A-Z]\w*(?:,|>)", line)
            or (stripped.startswith(("row:", "const ", "let ")) and "=" not in stripped)
            # 泛型实参：`api.get<LogFile[]>(...)`、`new Map<K, V>()`、`Array<T>`。
            # 这类行里的 `<`/`>` 翻转后是语法错误（`get<=LogFile[]>=(...)`），实测是
            # 剩余非法变异的主源（104 个非 spec 文件里 64 个）。
            or bool(re.search(r"\.\w+<[^<>]*>(?=\s*\()", line))
            or bool(re.search(r"\b(?:Array|Map|Set|Promise|Record|Partial|Readonly)<", line))
        )
        # 箭头函数的 `=>` 里也有 `>`——把它翻成 `=>=` 是语法错误，不是行为变异（实测占
        # 20%：104 个真实文件里 1811 个候选有 376 个是这种垃圾）。同理排除 `<=`/`>=` 之外的
        # 泛型闭合、以及字符串里的符号。
        has_arrow = "=>" in line
        if DECISION_HINT.search(stripped) and not is_type_position:
            for op, flip in COMPARISON_FLIPS:
                idx_op = line.find(op)
                if idx_op < 0:
                    continue
                # `=>` 中的 `>`：该位置前面紧邻 `=`
                if op == ">" and idx_op > 0 and line[idx_op - 1] == "=":
                    continue
                # `>=` 若其实是 `=>` 的一部分（`... >=` 不会出现，但 `=>=` 会出现）
                if has_arrow and line[max(0, idx_op - 1):idx_op + len(op) + 1].startswith("=>"):
                    continue
                out.append(Mutation(idx, line, line[:idx_op] + flip + line[idx_op + len(op):],
                                    f"cmp {op}->{flip}"))
                break  # 每行只取第一处比较符，控制变异总数

        # 3) `return <bool expr>` 短路——只在表达式**读起来像布尔判定**时做，
        #    否则 `return count && false` 会把数值返回变成 false，属于无效变异而非判别力证据。
        m = re.match(r"^(\s*)return (.+?);?\s*$", line)
        if m and not m.group(2).startswith(("{", "this.", "[", "'", '"')):
            expr = m.group(2).rstrip(";")
            looks_boolean = bool(
                re.search(r"(===|!==|>=|<=|>|<|&&|\|\||!|\.length\b|\.includes\(|\.test\()", expr)
                or re.match(r"^(true|false)\b", expr)
            )
            if looks_boolean:
                out.append(Mutation(
                    idx, line,
                    f"{m.group(1)}return ({expr}) && false;",
                    "return-shortcircuit",
                ))
    # 最后一道闸：变异后整个文件必须仍能通过 **TypeScript 解析器**的语法检查。
    #
    # 为什么不能靠正则黑名单：首版用「排除 `=>=` + 排除注释」两条正则，实测仍放过
    # **3.16%** 的非法变异（2844 个候选里 90 个，其中 61 个落在真实源码文件上）：
    #   - 泛型实参的 `>` 被翻成 `>=`：`api.get<LogFile[]>(...)` → `api.get<=LogFile[]>(...)`
    #   - 跨行的 return 表达式被短路：`return (points.split(' ').map(pair => {) && false;`
    # 这些变异会让测试"红"在**编译失败**上而不是行为错上，被计成「被杀死」——
    # **假的好消息，比漏报更危险**。判据交给真解析器（scripts/ts_syntax_check.mjs，
    # 复用前端工程已装的 typescript，不新增依赖）。
    cleaned: list[Mutation] = []
    for mut in out:
        if mut.mutated == mut.original or "=>=" in mut.mutated:
            continue
        # 注释吞掉短路的后半截：`return x  // note` → `return (x  // note) && false;`
        # ——右括号被注释掉，但**解析器看不出来**（那行本身是合法的残缺表达式，
        # 真正的断裂在下一行）。这类必须在这里挡，解析器闸兜不住。
        if mut.kind == "return-shortcircuit":
            if "&& false" not in mut.mutated.split("//", 1)[0]:
                continue
        cleaned.append(mut)
    return cleaned


# ============================================================
# C++ 变异选点（#684）
# ============================================================
# 设计约束与 JS 侧同源：**只选「改了就该有测试变红」的位置**。C++ 比 TS 更宽容
# （类型在运行时不在），但噪声面也不同：字符串字面量里满是对数文案、预处理行不可变异、
# 单行 `int x = 1;` 删掉就是编译错误。三条都在下面各有一条判据与对应的回归用例。

# 预处理行整个不参与：`#if FOO > 0` 里的 `>` 不是运行时判定（而且删掉会把代码改坏）。
_PREPROCESSOR = re.compile(r"^\s*#")

# 比较运算符翻转。**顺序有意义**：先长后短，否则 `>=` 会被 `>` 的规则先吃掉。
# C++ 侧少了 `===`/`!==`：那在 C++ 里不是合法运算符，选出来只会产生编译错误。
CPP_COMPARISON_FLIPS = [
    (">=", ">"), (">", ">="),
    ("<=", "<"), ("<", "<="),
    ("!=", "=="), ("==", "!="),
]

# 单行注释 / 块注释标记：行内出现即不选比较符与布尔字面量（`// if (x >= 1) ...`）。
_COMMENT = re.compile(r"//|/\*")

# 块注释区间：`/* ... */` 里的内容不参与选点（可能跨行）。用行号集合表示。
_BLOCK_COMMENT_SPAN = re.compile(r"/\*.*?\*/", re.DOTALL)

# 独立的 `if (...) { <单条语句>; }` 块：整块删除是 C++ 侧**最有判别力**的算子——
# #682 实测删掉 sysmon 的 `create_directories` 后 **24 个用例仍全绿**，正是这类
# 「守卫删了没人管」的缺陷。
#
# 块体限定为**单条语句**，两种形态都收：
#   - `throw ...;`（守卫的经典形态：参数校验、状态校验）
#   - 一条调用语句（`fail_write(stream.rdstate());`、`create_directories(p, ec);`）
# 更复杂的函数体删掉后多半是编译错误或语义等价，会污染信号，故意不选。
_GUARDED_BLOCK = re.compile(
    r"^(?P<indent>\s*)if\s*\((?P<cond>[^{}]*)\)\s*\{\s*\n"
    r"(?P<body>\s*(?:throw\s+)?[^{}]*?;\s*)\n"
    r"\s*\}\s*$",
    re.MULTILINE,
)

# 块体必须是「throw 或单条调用」——用来挡掉 `if (x) { a(); b(); }` 这类多语句块。
_BLOCK_BODY = re.compile(
    r"^\s*(?:throw\b[^{}]*|(?:[A-Za-z_]\w*(?:::|\.|->))*[A-Za-z_]\w*\s*\([^{};]*\))\s*;\s*$"
)

# 可删的独立语句：以 `return` 开头的单行语句（`return X;` / `return;`）。
# **不含声明**（`const int k = 1;`）：删了后续引用会变成编译错误，那不是行为变异。
# **不含裸布尔字面量**（`return true;`）：那种行由 bool-flip 表达同一处判定，
# 且删掉非 void 函数的 return 会被 -Werror=return-type 打成编译错误。
_DELETABLE_RETURN = re.compile(r"^(?P<indent>\s*)return\b(?P<rest>[^{};]*);\s*$")
_LITERAL_RETURN = re.compile(r"^\s*return\s+(?:true|false)\s*;\s*$")

# 单行**调用语句**删除（`std::filesystem::create_directories(parent, ec);`）。
#
# 这是本票最想要的那个算子：#682 实测删掉 sysmon 的 `create_directories` 后
# **24 个用例仍全绿**——「守卫/副作用被删了没人管」正是回归测试最容易漏的形态，
# 而 `if (...) { throw ...; }` 的块删除抓不到它（那条语句不在 throw 块里）。
#
# 判据（宁可少选，不要选出声明）：
#   - 整行就是一条语句（`;` 结尾、无 `{}`、无 `=`——排掉赋值与带初始化的声明）
#   - 以调用形态结尾：`<...>(...);`，括号前的名字前面紧邻 `::` / `.` / `->`
#     （`create_directories`）或该行以单个名字开头（自由函数调用）
# `Foo bar(1);`（构造式声明）会被最后一条挡不住，但猜错只会变成编译失败 → 跳过，
# 不计入分母——失败方向是安全的。
_CALL_STATEMENT = re.compile(
    r"^(?P<indent>\s*)(?P<callee>(?:[A-Za-z_]\w*(?:::|\.|->))*[A-Za-z_]\w*)\s*"
    r"\((?P<args>[^{};]*)\)\s*;\s*$"
)
_CALL_QUALIFIED = re.compile(r"(?:::|\.|->)\s*$")

# 前置 `!` 的增删：`if (!ready)` ↔ `if (ready)`。只认「判定括号 / return 之后**整段
# 表达式就是这一个操作数**」的形态，避免两种垃圾候选：
#   - `if (n != 0)` → `if (!n != 0)`：表达式里有比较符时，`!` 只作用于左侧操作数，
#     语义变成「取反 n 再比 0」，既不是原判定的取反、也几乎总是编译警告/错误。
#   - `return p != nullptr` → `return !p != nullptr`：同上。
# 判据是「操作数之后行内不能再有运算符」——见 `_bang_is_whole_expression`。
_BANG_ANCHORS = re.compile(
    r"(?:\bif\s*\(|\bwhile\s*\(|\breturn)\s*(?P<bang>!?)\s*"
    r"(?P<expr>[A-Za-z_]\w*(?:\s*\([^()]*\))?(?:\s*\.\s*\w+)*|\([^()]*\))"
)

# 操作数之后若紧跟这些符号，说明它只是更长表达式的一部分（不是整个判定/返回值）
_EXPR_CONTINUATION = re.compile(r"^\s*(?:[=!<>+\-*/%&|^]|&&|\|\||\?|,|\.|->)")

# 模板实参 / 模板形参位置：那里的 `>` 是**闭合尖括号**，不是比较运算符。
# 翻它得到 `std::array<const char*, 5>= kX = {`（`>` + `=` 拼成 `>=`），
# 编译失败被跳过；虽然不计入分母（安全方向），但每处都白花一次 10 s 级编译。
# 与 JS 侧 `is_type_position` 同源判据：行内出现模板参数表特征就不选比较符。
_TEMPLATE_POSITION = re.compile(
    r"\b(?:std::)?(?:array|vector|map|set|pair|tuple|optional|unique_ptr|shared_ptr|"
    r"function|variant|basic_string|span|string_view|chrono)\s*<"
    r"|\b(?:template|typename)\b"
    # 显式模板实参调用 `cfg.get<T>()` / `make_unique<T>(...)`：`>` 紧跟 `(` 或 `::`
    r"|>\s*(?:\(|::)"
    # 模板类型后接变量名 / 引用符 / 赋值（`std::array<int, 5> kX = ...`、
    # `const std::vector<T>& keys`）——注意这里同时覆盖「闭合尖括号 + 空格 + 标识符」
    r"|>\s*(?:[&*]\s*)?[A-Za-z_]\w*\s*(?:[=;({]|$)"
)


def _bang_is_whole_expression(after_operand: str) -> bool:
    """`!` 前的操作数之后是否就到判定的结尾（而不是更长表达式的一段）。

    合法结尾三种：`if (...) {` / `while (...) {` 的 `)`、`return x;` 的 `;`、
    以及行内 `&&`/`||`/`?` 之外的纯空白。判据用「反例黑名单」而非正例白名单：
    `_EXPR_CONTINUATION` 命中即说明后面还有运算符，这个 `!` 不是整体取反。
    """
    stripped = after_operand.strip()
    if not stripped:
        return True
    if stripped[0] in ");":
        return True
    return not _EXPR_CONTINUATION.match(after_operand)


def _stop_comment_lines(source: str) -> set[int]:
    """块注释覆盖的行号集合（1-based）。"""
    covered: set[int] = set()
    for match in _BLOCK_COMMENT_SPAN.finditer(source):
        first = source.count("\n", 0, match.start()) + 1
        last = source.count("\n", 0, match.end()) + 1
        covered.update(range(first, last + 1))
    return covered


def find_cpp_mutations(source: str) -> list[RangeMutation]:
    """确定性枚举 C++ 可变异点（同一输入永远同样顺序、同样集合）。

    算子：
      - `cmp A->B`：比较运算符翻转（每个判定行取第一处）
      - `bool-flip`：`true` ↔ `false`
      - `delete-block`：`if (...) { throw ...; }` 整块删除
      - `delete-stmt`：单行 `return X;` 删除
      - `delete-call`：单行调用语句删除（`create_directories(parent, ec);`）
      - `negate`：判定括号 / return 后的前置 `!` 增删

    **一行可以出多个候选**（与 JS 侧一致）：`return p != nullptr;` 既值得删整句、
    也值得翻运算符，两种缺陷形态不同。变异的绝对数由 `--max` 兜住。
    """
    out: list[RangeMutation] = []
    lines = source.splitlines()
    comment_lines = _stop_comment_lines(source)

    # 先选块级候选（delete-block），并记下它们吃掉的行——块内不再出单行候选，
    # 否则两个候选会互相打断（先删块再翻块里的运算符 = 无效变异）。
    block_covered: set[int] = set()
    for match in _GUARDED_BLOCK.finditer(source):
        if not _BLOCK_BODY.match(match.group("body")):
            # 多语句块 / 不像单条语句的块体：删掉多半是编译错误或等价变异，不选
            continue
        first = source.count("\n", 0, match.start()) + 1
        last = first + match.group(0).count("\n")
        indent = match.group("indent")
        # 变异后原地留一行注释占位。注意：多行块被压成一行，**其后的行号会前移**
        # （人对着原文件读行号时以 `start_line` 为准）。
        replacement = f"{indent}// MUTANT: guarded block removed"
        out.append(RangeMutation(first, last, match.group(0), replacement, "delete-block"))
        block_covered.update(range(first, last + 1))

    for idx, line in enumerate(lines, start=1):
        if idx in block_covered or idx in comment_lines:
            continue
        stripped = line.strip()
        if not stripped or _PREPROCESSOR.match(line):
            continue
        if _COMMENT.search(line):
            # 行内有注释：保守整行跳过（注释里的符号最容易造成等价变异）
            continue
        # 行内有字符串字面量时，比较符/布尔字面量可能是文案内容（`"a >= b"`）。
        # 只在第一个引号**之前**的代码段里选点，尾部原样拼回。
        code_part = line.split('"', 1)[0]
        tail = line[len(code_part):]

        # 1) delete-stmt：单行 return 删除（裸布尔字面量除外，见 _LITERAL_RETURN）
        if _DELETABLE_RETURN.match(line) and not _LITERAL_RETURN.match(line):
            indent = _DELETABLE_RETURN.match(line).group("indent")
            out.append(RangeMutation(
                idx, idx, line, f"{indent}// MUTANT: statement removed", "delete-stmt",
            ))
        else:
            # 1b) delete-call：单行调用语句删除（`create_directories(parent, ec);`）。
            #   与 `=` 同行的一律排除：那可能是带初始化的声明，删了是编译错误。
            m_call = _CALL_STATEMENT.match(line)
            if m_call and "=" not in m_call.group("callee") and "=" not in line:
                out.append(RangeMutation(
                    idx, idx, line,
                    f"{m_call.group('indent')}// MUTANT: call removed", "delete-call",
                ))

        # 2) negate：`if (` / `while (` / `return` 后的前置 `!` 增删
        m_bang = _BANG_ANCHORS.search(code_part)
        if m_bang and m_bang.group("expr") and m_bang.group("expr") not in ("true", "false"):
            after_operand = code_part[m_bang.end("expr"):]
            # 操作数之后必须就到判定括号 / 语句结尾——否则它只是更长表达式的一段
            if _bang_is_whole_expression(after_operand):
                if m_bang.group("bang"):
                    new_code = code_part[:m_bang.start("bang")] + code_part[m_bang.end("bang"):]
                else:
                    new_code = (code_part[:m_bang.start("expr")] + "!"
                                + code_part[m_bang.start("expr"):])
                if new_code != code_part:
                    out.append(RangeMutation(idx, idx, line, new_code + tail, "negate"))

        # 3) bool-flip：行内含 true/false 字面量（判定位置的）。
        #    只认独立单词，避免 `true_value` / `is_true()` 之类被改。
        flipped_bool = None
        for lit, flipped in (("true", "false"), ("false", "true")):
            if re.search(rf"(?<![\w]){lit}(?![\w])", code_part):
                flipped_bool = re.sub(rf"(?<![\w]){lit}(?![\w])", flipped, code_part, count=1)
                break
        if flipped_bool is not None:
            out.append(RangeMutation(idx, idx, line, flipped_bool + tail, "bool-flip"))

        # 4) cmp：比较运算符翻转（每行只取第一处，控制变异总数）
        #    模板实参/形参位置不选：那里的 `>` 是闭合尖括号，翻它必编译失败。
        if _TEMPLATE_POSITION.search(code_part):
            continue
        for op, flip in CPP_COMPARISON_FLIPS:
            pos = _find_operator(code_part, op)
            if pos < 0:
                continue
            # 跳过模板/指针噪声：`->`（成员访问）、`>>`（嵌套模板实参闭合）、
            # `<<`（流与移位）都不是比较符，翻它们是语法错误而非行为变异。
            if op == ">" and pos > 0 and code_part[pos - 1] == "-":
                continue
            if op == ">" and pos + 1 < len(code_part) and code_part[pos + 1] == ">":
                continue
            if op == "<" and pos + 1 < len(code_part) and code_part[pos + 1] == "<":
                continue
            out.append(RangeMutation(
                idx, idx, line,
                code_part[:pos] + flip + code_part[pos + len(op):] + tail,
                f"cmp {op}->{flip}",
            ))
            break
    return _prioritize_by_operator_value(out)


# 算子按**判别力**排序，不按文件顺序。理由：`--max` 默认 15，而一个中等文件有 30+
# 候选，跑到的候选就是「探针实际回答了什么」。#684 审查实测：`atomic_file.h` 的
# `stream.close();` 删除（正是 AC8 要验的那处）在文件顺序里排第 20，默认 `--max`
# 根本跑不到——结论看起来是「都验过了」，实际上最有价值的一条没跑。
#
# 顺序依据（前面的最容易被测试漏掉，因此最该先跑）：
#   1. delete-block  守卫/副作用整块被删——#682 的 24 例全绿就是这一类，最隐蔽
#   2. delete-call   单条副作用语句被删（`create_directories` / `close`），同上
#   3. delete-stmt   单行 return 被删
#   4. cmp / negate  判定翻反——最常见，测试通常也能抓到，判别力信息量最低
#                      但仍排在 bool-flip 前：`!= 0` ↔ `== 0` 这类是真判定
#   5. bool-flip     `true` ↔ `false`，多数是等价的默认值，噪音率最高
_OPERATOR_RANK = {
    "delete-block": 0,
    "delete-call": 1,
    "delete-stmt": 2,
    "cmp": 3,
    "negate": 4,
    "bool-flip": 5,
}


def _prioritize_by_operator_value(mutations: list[RangeMutation]) -> list[RangeMutation]:
    """按算子判别力排序（同算子内保持文件顺序，保证确定性）。

    `sorted` 是稳定排序：同一算子内仍按出现顺序，所以同一输入的枚举结果完全确定
    （`find_cpp_mutations` 的契约，有回归用例钉住）。
    """
    return sorted(mutations, key=lambda m: (_OPERATOR_RANK.get(m.kind.split()[0], 99),
                                            m.start_line))


def _find_operator(code_part: str, op: str) -> int:
    """在代码段里找 `op` 的位置，返回首个**非相邻多字符运算符**命中的下标。"""
    start = 0
    while True:
        pos = code_part.find(op, start)
        if pos < 0:
            return -1
        after = code_part[pos + len(op)] if pos + len(op) < len(code_part) else ""
        # `>=` 是 `>` + `=` 的组合：找裸 `>` 时若紧跟 `=`，该处的真运算符是 `>=`，跳过
        if op in (">", "<") and after == "=":
            start = pos + 1
            continue
        return pos


def apply_cpp_mutation(source: str, mutation: RangeMutation) -> str:
    """把 RangeMutation 落到源码文本上（按 `[start_line, end_line]` 跨度替换）。

    单行变异（cmp/bool-flip/negate/delete-stmt/delete-call）不改行数；
    `delete-block` 把多行块压成一行，其后的行号会前移——`RangeMutation` 记录的是
    **原文件**的行号，报告一律用那个，不回读变异后的文本。
    """
    lines = source.splitlines(keepends=True)
    if not 1 <= mutation.start_line <= len(lines):
        raise ValueError(f"mutation line out of range: {mutation.start_line}")
    newline = "\n" if lines[mutation.start_line - 1].endswith("\n") else ""
    replacement = mutation.mutated + newline
    replaced = lines[: mutation.start_line - 1] + [replacement] + lines[mutation.end_line:]
    return "".join(replaced)


# ============================================================
# C++ 运行器：从构建图取命令、在副本上重编重链（#684）
# ============================================================
# **为什么不改工作区**：JS 分支是「就地改文件 + 信号守卫还原」。C++ 侧那次（#678）
# 实测的失败形态是备份放 `/tmp`、跨调用丢失 + 测试挂死后文件留在半变异状态。这里改成
# 「只编译副本」，工作区从头到尾没被写过——AC4 的 `git status --porcelain` 为空因此是
# 结构保证，不是承诺。

# `ninja -t commands` 输出的复合边：CMake 把 `rm -f libx.a && ar qc ... && :` 写成
# 一条 shell 串，直接执行会绕过我们的改写。按 `&&` 拆开逐段判定。
_EDGE_SEPARATOR = " && "

# 归档命令的识别：可执行文件名是 `ar`（`/usr/bin/ar`、`ar`、llvm-ar），后跟 `qc`/`rc`。
# 只按 basename 判，不匹配 `argv[1]`——参数列表里的 `ar` 字样（路径片段）不能触发。
_AR_COMMAND = re.compile(r"^(?:llvm-)?ar$")

# 编译缓存 launcher（`setup.sh` 把 ccache 写进了 CMakeCache 的编译器 launcher）。
# shadow 编译**剥掉它**：`CCACHE_DIR` 是每个进程的环境变量、不持久（见
# scripts/ccache-env.sh 的说明），探针不替调用者猜缓存目录；而且变异体的编译结果
# 每次都不相同、命中率≈0，缓存对它没有收益，只有「Read-only file system」这类
# 与探测无关的失败面。
_COMPILER_LAUNCHERS = frozenset({"ccache", "sccache", "distcc", "buildcache", "icecc"})


@dataclass(frozen=True)
class NinjaEdge:
    """`ninja -t commands` 里的一条构建边（已拆成命令 + 参数字典）。"""

    raw: str
    kind: str          # "compile" / "archive" / "link" / "other"
    argv: tuple[str, ...]
    cwd: Path
    outputs: tuple[str, ...] = ()
    inputs: tuple[str, ...] = ()
    source: str = ""

    def rewritten(self, *, output: dict[str, str] | None = None,
                  inputs: dict[str, str] | None = None,
                  include_prefix: str | None = None) -> list[str]:
        """按映射改写路径后返回可直接执行的 argv。

        `include_prefix` 插在**编译器选项区的最前面**（源码原有 `-I` 之前）——shadow
        头只在「先于原 include 根被搜到」时生效，追加到末尾会被原头抢先命中（实测过）。
        插在 `argv[0]` 之后是错的：真实命令形如 `ccache g++ -D...`，插在 `ccache`
        后面会变成 `ccache -I...`（`ccache: invalid option -- 'I'`）。所以定位到第一个
        `-` 开头的 token 前面——那之前是 launcher 链（ccache/sccache/distcc）与编译器本体。
        """
        out_map = output or {}
        in_map = inputs or {}
        argv = list(self.argv)
        if include_prefix:
            anchor = next((i for i, tok in enumerate(argv) if tok.startswith("-")), len(argv))
            argv.insert(anchor, f"-I{include_prefix}")
        for i, tok in enumerate(argv):
            if tok in out_map:
                argv[i] = out_map[tok]
            elif tok in in_map:
                argv[i] = in_map[tok]
        return argv


def _split_edge(raw: str, cwd: Path) -> list[NinjaEdge]:
    """把一条（可能带 `&&` 串联的）ninja 命令拆成若干条边并分类。"""
    edges: list[NinjaEdge] = []
    for chunk in raw.split(_EDGE_SEPARATOR):
        text = chunk.strip().lstrip(":").strip()
        if not text:
            continue
        try:
            argv = shlex.split(text)
        except ValueError:
            continue
        if not argv:
            continue
        edge = _classify_edge(argv, cwd, text)
        if edge.kind != "other":
            edges.append(edge)
    return edges


def _classify_edge(argv: list[str], cwd: Path, raw: str) -> NinjaEdge:
    """识别编译 / 归档 / 链接三类边，并抽出它们的输入输出路径。"""
    if "-c" in argv:
        src = argv[-1]
        objs = tuple(argv[i + 1] for i, tok in enumerate(argv[:-1]) if tok == "-o")
        return NinjaEdge(raw=raw, kind="compile", argv=tuple(argv), cwd=cwd,
                         outputs=objs, source=src)
    if _AR_COMMAND.match(Path(argv[0]).name):
        # `ar qc <archive> <objs...>`：`qc` 是操作码，其后第一个非选项参数是归档名
        members = [tok for tok in argv[1:] if not tok.startswith("-")]
        if members and members[0] in ("qc", "rc", "q"):
            members = members[1:]
        archive = members[0] if members else ""
        return NinjaEdge(raw=raw, kind="archive", argv=tuple(argv), cwd=cwd,
                         outputs=(archive,) if archive else (),
                         inputs=tuple(members[1:]))
    if "-o" in argv:
        idx = argv.index("-o")
        if idx + 1 < len(argv):
            target = argv[idx + 1]
            # 链接边的输入是「不带选项的参数」里以 .o/.a 结尾的那些
            objs = tuple(tok for tok in argv
                         if not tok.startswith("-") and tok.endswith((".o", ".a")))
            return NinjaEdge(raw=raw, kind="link", argv=tuple(argv), cwd=cwd,
                             outputs=(target,), inputs=objs)
    return NinjaEdge(raw=raw, kind="other", argv=tuple(argv), cwd=cwd)


def parse_ninja_edges(text: str, cwd: Path | None = None) -> list[NinjaEdge]:
    """解析 `ninja -t commands <target>` 的全部输出为边列表（顺序保持）。"""
    base = cwd or REPO_ROOT
    edges: list[NinjaEdge] = []
    for raw in text.splitlines():
        if not raw.strip():
            continue
        edges.extend(_split_edge(raw, base))
    return edges


def parse_ninja_deps(text: str) -> dict[str, tuple[str, ...]]:
    """解析 `ninja -t deps` 输出：`<obj>: #deps N, ...` + 缩进的依赖行。"""
    deps: dict[str, tuple[str, ...]] = {}
    current: str | None = None
    collected: list[str] = []
    for line in text.splitlines():
        if not line.strip():
            continue
        if not line.startswith(" "):
            # 头部行：`<obj>: #deps ...`（`deps not found` 也算头部，值为空）
            if current is not None:
                deps[current] = tuple(collected)
            current = line.split(":", 1)[0].strip()
            collected = []
            continue
        if current is not None:
            dep = line.strip()
            if dep:
                collected.append(dep)
    if current is not None:
        deps[current] = tuple(collected)
    return deps


def affected_objects(dep_map: dict[str, tuple[str, ...]], candidates: set[str],
                     *, mutated_files: set[str]) -> set[str]:
    """`candidates`（该 target 的对象文件）里依赖了任一 `mutated_files` 的那些。"""
    normalized = {str(Path(p).resolve()) for p in mutated_files}
    affected: set[str] = set()
    for obj in candidates:
        deps = dep_map.get(obj)
        if not deps:
            # deps 里没有条目 = 它不依赖被变异文件；不要顺手重编（会白花编译时间，
            # 也让「只重编受影响 TU」这个结论失真）
            continue
        if any(str(Path(dep).resolve()) in normalized for dep in deps):
            affected.add(obj)
    return affected


# gtest 失败行。**只认行首的 `[  FAILED  ]`**：`[  PASSED  ] 24 tests.` 里也含
# "test"，宽松匹配会把绿的行数统计误当用例名。
# 结尾可选的时间后缀 `(1 ms)` / `(12 ms)` 必须吃掉：gtest 打印 `[  FAILED  ]` 时
# 常带它（实测 `[  FAILED  ] AtomicFileTest.SaveFailureWhenDeviceIsFull (1 ms)`）。
# 第一版用 `\s*$` 收尾，于是带时间的失败行一个都匹配不到 —— 表现为「被杀死但
# 说不出被谁抓到的」，正好丢掉本票最有价值的那一列信息。
_GTEST_FAILED = re.compile(
    r"^\[  FAILED  \]\s+(?P<name>[\w./]+\.\w+)(?:\s+\(\d+\s*ms\))?\s*$",
    re.MULTILINE,
)


def parse_gtest_failures(output: str) -> list[str]:
    """从 gtest 输出里抽失败的用例名（去重、保序）。

    只认 `[  FAILED  ] Suite.Case` 形态：末尾那句 `[  FAILED  ] 1 test, listed below:`
    的 `1 test` 不含 `.`，天然不匹配。`[  SKIPPED ]` 不是失败——跳过用例没跑，
    算成「抓到了」会虚高判别力。
    """
    seen: list[str] = []
    for match in _GTEST_FAILED.finditer(output):
        name = match.group("name")
        if name not in seen:
            seen.append(name)
    return seen


def cpp_workdir(repo_root: Path, target: str, source: Path) -> Path:
    """变异副本目录：`.cache/mutation/<target>-<source 标识>-<hash>/`（稳定、仓内）。

    稳定性有两层用处：跨调用可见（AGENTS §五：`/tmp` 不跨 bash 调用），以及
    重复观察同一处变异时复用已编译的副本目录（`--max` 之间的编译产物仍有效）。
    """
    digest = hashlib.sha256(f"{target}:{source}".encode()).hexdigest()[:12]
    stem = re.sub(r"[^A-Za-z0-9_.-]+", "_", f"{target}-{source.stem}")
    return repo_root / ".cache" / "mutation" / f"{stem}-{digest}"



def _is_syntactically_valid(source: str) -> bool | None:
    """整份源码能否通过 TS 解析器。`None` = 校验器不可用（无 node/typescript）。"""
    node = shutil.which("node")
    checker = REPO_ROOT / "scripts" / "ts_syntax_check.mjs"
    if node is None or not checker.is_file():
        return None
    result = subprocess.run(
        [node, str(checker)], input=source, capture_output=True, text=True,
        timeout=60, check=False,
    )
    if result.returncode == 2:
        return None  # 校验器自身故障（找不到 typescript 等）
    return result.returncode == 0


# 崩溃/中断时也要把源文件还原。`try/finally` 挡不住 SIGINT/SIGTERM（KeyboardInterrupt 从
# subprocess 里穿出来时 finally 会跑，但 Ctrl-C 恰好落在 `write_text` 与 `run_suite` 之间
# 就不会）——被改坏的文件留在工作区而不自知，是比「探针没跑完」严重得多的后果。
_RESTORE: dict[str, str] = {}


def _restore_source() -> None:
    """把每一份被改写的源文件还原（幂等，可重复调用）。"""
    for path, text in list(_RESTORE.items()):
        try:
            with open(path, "w", encoding="utf-8") as fh:
                fh.write(text)
        except OSError:
            pass
        _RESTORE.pop(path, None)


def _install_restore_guards() -> None:
    atexit.register(_restore_source)

    def _on_signal(signum, _frame):  # noqa: ANN001 - 信号处理器签名由 signal 模块固定
        _restore_source()
        # 用默认处置重发信号，退出码语义仍是「被信号终止」而不是伪装成正常退出
        signal.signal(signum, signal.SIG_DFL)
        signal.raise_signal(signum)

    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        try:
            signal.signal(sig, _on_signal)
        except (OSError, ValueError):
            pass  # 无该信号（如 Windows 部分信号）时跳过


def _skipped_note(compile_skipped: int, timed_out: int) -> str | None:
    """跳过项的分母说明。两类跳过的**原因不同**，必须分别报数。

    编译失败 = 变异本身不合法（不是行为变异）；测试超时 = 变异让测试挂死（#678 的
    形态，结论不可得）。合成一句话会让人以为挂死也是「非法变异」，从而忽略它。
    """
    parts: list[str] = []
    if compile_skipped:
        parts.append(f"{compile_skipped} 个候选因变异后编译/链接失败被跳过（不是行为变异）")
    if timed_out:
        parts.append(f"{timed_out} 个候选因变异让测试挂死被跳过（结论不可得，"
                     f"可加大 --per-test-timeout 重试）")
    if not parts:
        return None
    return "（" + "；".join(parts) + "，均不计入分母）"


def _span_label(start_line: int, end_line: int) -> str:
    """变异点的行号标签：单行 `L12`、跨行 `L12-14`。"""
    return f"L{start_line}" if start_line == end_line else f"L{start_line}-{end_line}"


# --- #1191 聚焦选项（--lines / --changed-from）---

FOCUS_EMPTY_MESSAGE = (
    "该范围无候选，不能据此判定测试判别力（这不是「全部被杀死」——只是聚焦范围内"
    "没有可变异点；扩展 --lines 或去掉聚焦选项再跑）。"
)


def focus_empty_error(total_candidates: int) -> str:
    """聚焦范围内 0 候选时的 stderr 错误文案（两分支共用，防措辞漂移）。"""
    return (f"error: no candidates in focus range (matched 0 of {total_candidates} "
            "mutable sites); widen --lines or drop the focus option")


def parse_lines_option(specs: list[str] | None) -> list[tuple[int, int]]:
    """解析可重复的 `--lines` 参数（逗号分隔，支持 `N` 与 `START-END`）。"""
    if not specs:
        return []
    parsed: list[tuple[int, int]] = []
    for raw in specs:
        for token in str(raw).split(","):
            token = token.strip()
            match = re.fullmatch(r"(\d+)\s*-\s*(\d+)", token)
            if match:
                start, end = int(match.group(1)), int(match.group(2))
            elif re.fullmatch(r"\d+", token):
                start = end = int(token)
            else:
                raise ValueError(
                    f"invalid --lines value {raw!r}: expected N or START-END "
                    "(for example 42 or 10-20,30)")
            if start < 1 or end < start:
                raise ValueError(
                    f"invalid --lines value {raw!r}: must satisfy 1 <= START <= END")
            parsed.append((start, end))
    return merge_ranges(parsed)


def merge_ranges(ranges: list[tuple[int, int]]) -> list[tuple[int, int]]:
    """排序并合并重叠/相邻行段（相邻 = 后段起点 <= 前段终点 + 1）。"""
    merged: list[tuple[int, int]] = []
    for start, end in sorted(ranges):
        if merged and start <= merged[-1][1] + 1:
            merged[-1] = (merged[-1][0], max(merged[-1][1], end))
        else:
            merged.append((start, end))
    return merged


_HUNK_HEADER = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@", re.MULTILINE)


def changed_line_ranges(diff_text: str) -> list[tuple[int, int]]:
    """从 `git diff -U0` 的 hunk 头取新文件（+）行段；删除 hunk（count 0）忽略。"""
    ranges: list[tuple[int, int]] = []
    for match in _HUNK_HEADER.finditer(diff_text):
        start = int(match.group(1))
        count = int(match.group(2)) if match.group(2) is not None else 1
        if count <= 0:
            continue
        ranges.append((start, start + count - 1))
    return merge_ranges(ranges)


def focus_candidates(mutations: list, focus_ranges: list[tuple[int, int]] | None,
                     span_of) -> list:
    """按行段与候选跨度相交过滤（保持原顺序；None = 未聚焦，全部保留）。"""
    if focus_ranges is None:
        return list(mutations)
    focused = []
    for mutation in mutations:
        start, end = span_of(mutation)
        if any(r_start <= end and start <= r_end for r_start, r_end in focus_ranges):
            focused.append(mutation)
    return focused


def _focus_range_label(focus_ranges: list[tuple[int, int]]) -> str:
    if not focus_ranges:
        return "none"
    return ",".join(_span_label(start, end) for start, end in focus_ranges)


def candidate_plan_lines(*, total_candidates: int,
                         focus_ranges: list[tuple[int, int]] | None,
                         focused_count: int, will_try: int,
                         focus_note: str | None = None) -> list[str]:
    """候选计划行：未聚焦保持历史输出；聚焦时追加 `focus:` 行。"""
    if focus_ranges is None:
        return [f"  candidates: {total_candidates}；will try: {will_try}"]
    lines = [
        f"  candidates: {total_candidates}（全文件）；will try: {will_try}（聚焦后）",
        f"  focus: {_focus_range_label(focus_ranges)} candidates={focused_count} "
        f"will_try={will_try}",
    ]
    if focus_note:
        lines[-1] += f" ({focus_note})"
    return lines


def changed_ranges_from_git(ref: str, src: Path) -> list[tuple[int, int]]:
    """`git diff -U0 <ref> -- <source>` 取新文件行段；无法解析 ref 时抛 ValueError。

    untracked / 新建文件在 `<ref>` 中不存在，git diff 不会产生 hunk（#1245）：
    diff 成功但无行段时，用 `git cat-file -e <ref>:<repo_path>` 判断文件是否已在
    基线中——不存在则整文件即改动范围 `[(1, line_count)]`（空文件仍返回空列表），
    存在则保持返回空列表（删除 hunk 等未改动行为不变）。
    """
    try:
        repo_path = src.resolve().relative_to(REPO_ROOT)
    except (OSError, ValueError):
        repo_path = src
    result = subprocess.run(
        ["git", "diff", "--no-ext-diff", "--no-color", "-U0", ref, "--", str(repo_path)],
        cwd=REPO_ROOT, capture_output=True, text=True, check=False,
    )
    if result.returncode != 0:
        detail_lines = result.stderr.strip().splitlines()
        detail = detail_lines[-1] if detail_lines else ""
        suffix = f": {detail}" if detail else f" (git diff exited {result.returncode})"
        raise ValueError(f"cannot resolve --changed-from {ref}{suffix}")
    ranges = changed_line_ranges(result.stdout)
    if ranges:
        return ranges
    exists = subprocess.run(
        ["git", "cat-file", "-e", f"{ref}:{repo_path.as_posix()}"],
        cwd=REPO_ROOT, capture_output=True, text=True, check=False,
    )
    if exists.returncode == 0:
        return []
    line_count = len(src.read_text(encoding="utf-8", errors="replace").splitlines())
    return [(1, line_count)] if line_count > 0 else []


def resolve_focus(lines_option: list[str] | None, changed_from: str | None,
                  src: Path) -> tuple[list[tuple[int, int]] | None, str | None]:
    """合并 `--lines` 与 `--changed-from`；两者都未给时返回 `(None, None)`。"""
    if not lines_option and not changed_from:
        return None, None
    ranges: list[tuple[int, int]] = []
    note: str | None = None
    if lines_option:
        ranges.extend(parse_lines_option(lines_option))
    if changed_from:
        ranges.extend(changed_ranges_from_git(changed_from, src))
        note = f"--changed-from {changed_from}"
    return merge_ranges(ranges), note


def report_results(*, survived: list[tuple[str, str, str, str]], killed: int,
                   skipped_note: str | None = None,
                   pre_result_note: str | None = None,
                   empty_survived_message: bool = True) -> None:
    """两条分支共用的结果段（存活明细 / 判读提示 / 分母）。

    JS 与 C++ 只在**变异点的表示**上不同（行号 vs 行号跨度），措辞与判读提示必须一致——
    它们是给人看的部分，措辞漂移会让两份输出对同一件事说法不同。

    `survived` 每项是 `(行号标签, 算子, 原文, 变异后)`。
    `skipped_note` 与 `pre_result_note` 的先后**有语义**：前者是分母说明（紧跟在空行后），
    后者是「读数不可信」的告警（靠近结果行）。JS 分支的历史输出就是这个顺序，#684 要求
    不改它，所以顺序由这两个参数表达而不是合并成一段。
    `empty_survived_message` 控制「全部变异被杀死」那句：只在 `killed > 0` 且该参数为真
    时打印。`killed == 0` 且 `survived` 为空（total == 0）是**没有有效变异**的读数，
    不能给判别力结论，改为打印明确的无结论提示（#1087：此前 JS 分支固定传 True，0/0
    也打印「全部变异被杀死」，是假绿）。
    """
    total = killed + len(survived)
    print()
    if skipped_note:
        print(skipped_note)
    if pre_result_note:
        print(pre_result_note)
    print(f"== 结果：{total} 个有效变异，{killed} 被杀死，{len(survived)} 存活 / {total} ==")
    if survived:
        print("\n存活变异（这些改动**没有**任何测试变红 —— 测试对它们没有判别力）：")
        for label, kind, original, mutated in survived:
            print(f"  {label} [{kind}]")
            for line in original.strip().splitlines():
                print(f"     原： {line}")
            print(f"     改： {mutated.strip()}")
        print("\n判读：逐个问「这处改错会导致什么用户可见的错误行为？」")
        print("  - 能答出来 → 补一条针对该行为的测试（不是补断言数量）")
        print("  - 答不出来（等价变异）→ 忽略，这是探针的正常噪音")
    elif killed > 0 and empty_survived_message:
        print("\n全部变异被杀死：这批测试对该模块的判定逻辑有判别力。")
    elif total == 0:
        print("\n没有有效变异，本次不能判定测试判别力。")


def run_suite(test_file: str, timeout: int) -> bool:
    """跑一次测试文件，返回是否全绿。"""
    result = subprocess.run(
        ["npx", "vitest", "run", test_file, "--reporter=dot"],
        cwd=FE_DIR,
        capture_output=True,
        text=True,
        timeout=timeout,
        check=False,
    )
    return result.returncode == 0


# ============================================================
# C++ 分支的编排（#684）
# ============================================================


@dataclass
class CppRunResult:
    """一次（变异后）测试运行的结论。"""

    green: bool
    failed_cases: list[str]
    compiled: bool
    timed_out: bool = False


@dataclass
class CppContext:
    """C++ 分支的构建上下文：一次探测内不变的东西。"""

    build_dir: Path
    target: str
    workdir: Path
    edges: list[NinjaEdge]
    target_exe: Path
    test_working_dir: Path
    include_roots: tuple[Path, ...]


# 构建目录布局是 `build/<plat>/<arch>/<config>/`（AGENTS.md §一.4 / 输出目录布局）。
# 探测按 `build/*/*/Release` 走**布局契约**而不是写死 `x86_64`：arch 段随平台变化
# （Windows CI 上是其它取值），写死会让探针只在 Linux 本地「恰好」可用。
# 只在含 `compile_commands.json` 的目录里取——那是 runner 取编译命令的前提，
# 没有它的目录（已 clean / 只 configure 过一半）选了也用不了。
_BUILD_DIR_GLOB = "*/*/Release"


def find_build_dir(explicit: str | None) -> Path | None:
    """定位构建目录：显式值优先，否则按 `build/*/*/Release` 探测。"""
    if explicit:
        candidate = Path(explicit)
        if not candidate.is_absolute():
            candidate = REPO_ROOT / candidate
        return candidate if candidate.is_dir() else None
    for candidate in sorted((REPO_ROOT / "build").glob(_BUILD_DIR_GLOB)):
        if (candidate / "compile_commands.json").is_file():
            return candidate
    return None


def _ninja(build_dir: Path, *args: str, timeout: int = 300) -> str:
    result = subprocess.run(["ninja", *args], cwd=build_dir, capture_output=True,
                            text=True, timeout=timeout, check=False)
    if result.returncode != 0:
        raise RuntimeError(
            f"ninja {' '.join(args)} failed in {build_dir}: {result.stderr.strip()[:500]}")
    return result.stdout


def _tu_sources(build_dir: Path) -> set[str]:
    """`compile_commands.json` 里登记过的 TU 绝对路径集合（判「这文件是 TU 还是头」）。"""
    db = json.loads((build_dir / "compile_commands.json").read_text(encoding="utf-8"))
    sources: set[str] = set()
    for entry in db:
        try:
            sources.add(str(Path(entry["file"]).resolve()))
        except (KeyError, OSError, TypeError):
            continue
    return sources


def _include_roots(edge: NinjaEdge) -> tuple[Path, ...]:
    """该编译边的 `-I` 根（按出现顺序，含 `-isystem`）。"""
    roots: list[Path] = []
    argv = list(edge.argv)
    for i, tok in enumerate(argv):
        if tok in ("-I", "-isystem") and i + 1 < len(argv):
            roots.append(Path(argv[i + 1]))
        elif tok.startswith("-I") and len(tok) > 2:
            roots.append(Path(tok[2:]))
        elif tok.startswith("-isystem") and len(tok) > len("-isystem"):
            roots.append(Path(tok[len("-isystem"):]))
    return tuple(root.resolve() if root.is_absolute() else edge.cwd / root for root in roots)


def _drop_compiler_launcher(argv: list[str]) -> list[str]:
    """剥掉 argv 最前面的编译器缓存 launcher（`ccache g++ ...` → `g++ ...`）。

    判据是 basename 在 `_COMPILER_LAUNCHERS` 里——只在**最前面连续出现**时剥，
    不碰参数里的同名路径片段。
    """
    out = list(argv)
    while out and Path(out[0]).name in _COMPILER_LAUNCHERS:
        out.pop(0)
    return out


def _strip_depfile_flags(argv: list[str]) -> list[str]:
    """去掉 `-MD` / `-MF <path>` / `-MT <path>` / `-Wl,--dependency-file=...`。

    这些参数会把依赖文件写回**构建树**——变异只应产出 `workdir` 下的副本，写回构建
    树会让 ninja 的增量状态与我们没改过源码的事实不一致（下次真实构建可能跳过重编）。
    """
    out: list[str] = []
    skip_next = False
    for tok in argv:
        if skip_next:
            skip_next = False
            continue
        if tok in ("-MF", "-MT", "-MQ"):
            skip_next = True
            continue
        if tok == "-MD" or tok == "-MMD":
            continue
        if tok.startswith("-Wl,--dependency-file"):
            continue
        out.append(tok)
    return out


def _prepare_context(build_dir: Path, target: str, source: Path, workdir: Path) -> CppContext:
    """取构建图、目标产物路径与测试工作目录（一次探测只做一次）。"""
    raw = _ninja(build_dir, "-t", "commands", target)
    edges = parse_ninja_edges(raw, build_dir)

    link_edges = [e for e in edges if e.kind == "link"]
    exe_rel = ""
    if link_edges:
        # 目标自身的产物在**最后**一条链接边里（前面的链接边是它依赖的可执行文件）
        exe_rel = link_edges[-1].outputs[0] if link_edges[-1].outputs else ""
    if not exe_rel:
        raise RuntimeError(f"cannot locate executable for target {target} in build graph")
    target_exe = (build_dir / exe_rel).resolve()
    if not target_exe.is_file():
        raise RuntimeError(f"target binary missing: {target_exe} (did the build fail?)")

    # gtest 用例发现那条 POST_BUILD 命令里带着 CMake 给该目标设定的工作目录。
    # 有些用例按工作目录找 fixture，所以 shadow 运行时要用同一个目录。
    match = re.search(r"-D\s*TEST_WORKING_DIR=(\S+)", raw)
    test_working_dir = Path(match.group(1)) if match else target_exe.parent
    if not test_working_dir.is_dir():
        test_working_dir = target_exe.parent

    # include 根的来源：优先用「编译该 source 的那条边」，头文件不在任何编译边的
    # `-c` 位置上，所以退化为把 target 内所有编译边的根合起来（去重后顺序稳定）。
    is_tu = str(source.resolve()) in _tu_sources(build_dir)
    roots: list[Path] = []
    if is_tu:
        tu_edge = next((e for e in edges if e.kind == "compile"
                        and Path(e.source).resolve() == source.resolve()), None)
        if tu_edge is not None:
            roots = list(_include_roots(tu_edge))
    if not roots:
        for edge in edges:
            if edge.kind == "compile":
                roots.extend(_include_roots(edge))
    deduped: list[Path] = []
    for root in roots:
        if root not in deduped:
            deduped.append(root)

    return CppContext(build_dir=build_dir, target=target, workdir=workdir, edges=edges,
                      target_exe=target_exe, test_working_dir=test_working_dir,
                      include_roots=tuple(deduped))


def _deps_for_objects(build_dir: Path, objects: list[str]) -> dict[str, tuple[str, ...]]:
    """查若干对象文件的依赖（`ninja -t deps <objs...>` 一次问完）。"""
    if not objects:
        return {}
    try:
        return parse_ninja_deps(_ninja(build_dir, "-t", "deps", *objects))
    except RuntimeError:
        # ninja 的 deps 遇到缺失条目会整条命令失败；退化为逐个问，跳过问不到的那些。
        merged: dict[str, tuple[str, ...]] = {}
        for obj in objects:
            try:
                merged.update(parse_ninja_deps(_ninja(build_dir, "-t", "deps", obj)))
            except RuntimeError:
                continue
        return merged


def _shadow_layout(ctx: CppContext, source: Path) -> tuple[Path, Path | None, bool]:
    """变异副本的落位：返回（副本文件路径, 前置 include 前缀或 None, 是否替换编译输入）。

    **两种情形必须分开**（第一版混在一起，实测让全部编译产出 PCH）：
      - 变异的是**一个 TU**（`config.cpp`）：编译输入换成副本（`-c <shadow>`）。
        直接编译 `.cpp` 不走 `-I` 查找，所以不可能用 include 前缀命中。
      - 变异的是**头文件**（`atomic_file.h`）：编译输入**保持原 TU 不变**，只把副本
        目录插到 `-I` 最前面。若把 `-c` 也指向副本头，gcc 会把 `.h` 当 PCH 编译，
        产出一个 `.gch`（实测 135 MB 的 `GCC precompiled header`，链接时报
        `file format not recognized`）。
    """
    if str(source.resolve()) in _tu_sources(ctx.build_dir):
        return ctx.workdir / "src" / source.name, None, True
    for root in ctx.include_roots:
        try:
            rel = source.resolve().relative_to(root)
        except ValueError:
            continue
        shadow_root = ctx.workdir / "include" / root.name
        return shadow_root / rel, str(shadow_root), False
    # 回退：不在任何 include 根下，按 TU 处理（编译输入替换）
    return ctx.workdir / "src" / source.name, None, True


def _build_mutant(ctx: CppContext, source: Path, mutated_text: str, timeout: int) -> Path | None:
    """编译+重链出变异后的测试二进制；返回路径（编译失败返回 None）。"""
    shadow_file, include_prefix, replace_input = _shadow_layout(ctx, source)
    shadow_file.parent.mkdir(parents=True, exist_ok=True)
    shadow_file.write_text(mutated_text, encoding="utf-8")

    compile_edges = [e for e in ctx.edges if e.kind == "compile"]
    object_by_source = {
        str(Path(e.source).resolve()) if Path(e.source).is_absolute()
        else str((ctx.build_dir / e.source).resolve()): e.outputs[0]
        for e in compile_edges if e.outputs
    }

    # 哪些对象需要重编：TU 变异 → 只它自己；头变异 → 依赖该头的对象（且在本 target 内）
    mutated_files = {str(source.resolve())}
    if str(source.resolve()) in object_by_source:
        affected = {object_by_source[str(source.resolve())]}
    else:
        dep_map = _deps_for_objects(ctx.build_dir, sorted(object_by_source.values()))
        affected = affected_objects(dep_map, set(object_by_source.values()),
                                    mutated_files=mutated_files)
        if not affected:
            raise RuntimeError(
                f"no object in target {ctx.target} depends on {source}; "
                f"is --target the test that covers this file?")

    shadow_objects: dict[str, str] = {}
    for obj_rel in sorted(affected):
        edge = next((e for e in compile_edges if e.outputs and e.outputs[0] == obj_rel), None)
        if edge is None:
            continue
        shadow_obj = ctx.workdir / "obj" / Path(obj_rel).name
        shadow_obj.parent.mkdir(parents=True, exist_ok=True)
        # 先删掉上一轮（另一处变异）留下的同名副本：编译失败时 gcc 可能留下半截文件，
        # 下一次链接会把它当成合法输入（实测报 file format not recognized）
        shadow_obj.unlink(missing_ok=True)
        argv = _strip_depfile_flags(_drop_compiler_launcher(edge.rewritten(
            output={obj_rel: str(shadow_obj)},
            include_prefix=include_prefix,
        )))
        if replace_input:
            # 编译的是副本：把 `-c <原源码>` 指向 shadow 文件
            for i, tok in enumerate(argv):
                if tok == "-c" and i + 1 < len(argv):
                    argv[i + 1] = str(shadow_file)
        result = subprocess.run(argv, cwd=edge.cwd, capture_output=True, text=True,
                                timeout=timeout, check=False)
        if result.returncode != 0:
            # 编译不过**不是**「测试抓到了」——与 JS 侧的语法闸同一条理由：
            # 算成 killed 会虚高判别力（假的好消息），必须跳过且不计入分母。
            return None
        shadow_objects[obj_rel] = str(shadow_obj)

    return _relink(ctx, shadow_objects)


def _relink(ctx: CppContext, shadow_objects: dict[str, str]) -> Path:
    """把变异对象换进归档/链接边，产出 `workdir/tests/<target>`。"""
    archive_map: dict[str, str] = {}
    for edge in ctx.edges:
        if edge.kind != "archive" or not edge.outputs:
            continue
        archive_rel = edge.outputs[0]
        if not any(obj in shadow_objects for obj in edge.inputs):
            continue
        shadow_archive = ctx.workdir / "lib" / Path(archive_rel).name
        shadow_archive.parent.mkdir(parents=True, exist_ok=True)
        shadow_archive.unlink(missing_ok=True)
        argv = _strip_depfile_flags(_drop_compiler_launcher(edge.rewritten(
            output={archive_rel: str(shadow_archive)},
            inputs=shadow_objects,
        )))
        result = subprocess.run(argv, cwd=ctx.build_dir, capture_output=True, text=True,
                                check=False)
        if result.returncode != 0:
            raise RuntimeError(f"archive failed: {result.stderr.strip()[:500]}")
        archive_map[archive_rel] = str(shadow_archive)

    link_edge = next((e for e in reversed(ctx.edges) if e.kind == "link"), None)
    if link_edge is None or not link_edge.outputs:
        raise RuntimeError(f"no link edge for target {ctx.target}")
    exe_rel = link_edge.outputs[0]
    shadow_exe = ctx.workdir / "tests" / ctx.target
    shadow_exe.parent.mkdir(parents=True, exist_ok=True)
    argv = _strip_depfile_flags(link_edge.rewritten(
        output={exe_rel: str(shadow_exe)},
        inputs={**shadow_objects, **archive_map},
    ))
    result = subprocess.run(argv, cwd=ctx.build_dir, capture_output=True, text=True,
                            check=False)
    if result.returncode != 0:
        raise RuntimeError(f"link failed: {result.stderr.strip()[:500]}")
    return shadow_exe


def _run_gtest(ctx: CppContext, exe: Path, timeout: int, filter_expr: str) -> CppRunResult:
    """跑一次测试二进制，返回（是否全绿、失败用例名）。"""
    argv = [str(exe)]
    if filter_expr:
        argv.append(f"--gtest_filter={filter_expr}")
    env = dict(os.environ)
    # AGENTS §一.2 硬门禁：DZTRADER_HOME 必须指向项目内。探针自己指定一个隔离目录，
    # 不继承调用者可能落在真实 home 的取值。
    home = ctx.workdir / "home"
    home.mkdir(parents=True, exist_ok=True)
    env["DZTRADER_HOME"] = str(home)
    try:
        result = subprocess.run(argv, cwd=ctx.test_working_dir, capture_output=True,
                                text=True, timeout=timeout, check=False, env=env)
    except subprocess.TimeoutExpired:
        # **挂死不是「被杀死」**。#678 那次手写变异的失败形态正是这个：变异让测试挂死
        # 而非失败，于是「测试有判别力」与「测试根本跑不完」不可区分。算成 killed 会
        # 虚高判别力（假的好消息），所以单独一档 `timed_out`，由调用方报成 skipped。
        return CppRunResult(green=False, failed_cases=[], compiled=True, timed_out=True)
    return CppRunResult(green=result.returncode == 0,
                        failed_cases=parse_gtest_failures(result.stdout + result.stderr),
                        compiled=True)


# 构建超时与单次测试超时**不能共用一个数**：`--per-test-timeout` 是「一个测试进程跑
# 多久算挂死」（默认 180 s），而冷构建一个未构建过的大 target 实测 363–423 s、整树首建
# ~17 min（AGENTS §五 C8 基线）。共用会让「target 还没编过」这件事以
# `subprocess.TimeoutExpired` 未捕获的形式炸成 traceback，而不是干净的 exit 3。
BUILD_TIMEOUT_SEC = 1800


def _ensure_built(target: str, timeout: int) -> bool:
    """先确认目标已构建（走封装脚本，遵守「只能通过封装脚本驱动构建」）。"""
    script = REPO_ROOT / "scripts" / "build.sh"
    try:
        result = subprocess.run([str(script), "--target", target], cwd=REPO_ROOT,
                                capture_output=True, text=True, timeout=timeout, check=False)
    except subprocess.TimeoutExpired:
        print(f"error: build timed out after {timeout}s; build the target yourself first "
              f"(`./scripts/build.sh --target {target}`)", file=sys.stderr)
        return False
    if result.returncode != 0:
        print(result.stdout[-2000:], file=sys.stderr)
        print(result.stderr[-2000:], file=sys.stderr)
    return result.returncode == 0


def _git_status() -> str:
    """`git status --porcelain` 全量快照（AC4 用；含 untracked）。

    取不到快照（不在 git 工作区）时返回空串，此时「前后一致」自然成立——这是
    有意选择的失败方向：探针是审查工具，不在 git 仓库里跑时不该因此崩溃。
    """
    result = subprocess.run(["git", "status", "--porcelain"], cwd=REPO_ROOT,
                            capture_output=True, text=True, check=False)
    if result.returncode != 0:
        return ""
    return result.stdout


def worktree_untouched(before: str, after: str, *, clean_at_start: bool) -> bool:
    """两次快照是否一致（AC4 的机械断言）。

    **AC 原文是「跑完后 `git status --porcelain` 为空」**。直接这么断言在两种情况下
    会误报，而误报的代价是「人把这条断言关掉」，所以两件事都做：

      1. 快照比的是**前后差**——调用者自己的 WIP 改动（正在改的探针源码、别的 ticket
         正在写的文件）本来就在 `git status` 里，那不是探针干的；
      2. 开跑时工作区本来是**干净**的（`clean_at_start`），就按 AC 原文要求跑完**为空**。
         这是最严格也最直观的形式，干净的 CI / 收尾复验场景都走这一支。

    工作区开跑前就不干净时只判「没有新增改动」，并在输出里说清楚这一点（见
    `run_cpp_probe` 的收尾打印），不假装满足了 AC 的字面形态。
    """
    if clean_at_start:
        return not after.strip()
    return before == after


def run_cpp_probe(args: argparse.Namespace, src: Path) -> int:
    """C++ 分支主流程（不写工作区：变异只落在 `.cache/mutation/<hash>/`）。"""
    if not args.target:
        print("error: --lang cpp requires --target <cmake-test-target>", file=sys.stderr)
        print("usage: --lang cpp --target <target> [--build-dir <dir>] [--filter <regex>]",
              file=sys.stderr)
        return 2
    focus_ranges = getattr(args, "focus_ranges", None)
    focus_note = getattr(args, "focus_note", None)
    focused: list[RangeMutation] | None = None
    if focus_ranges is not None:
        # 聚焦 0 候选必须在 build / _ensure_built 之前收口（#1191）。
        early_text = src.read_text(encoding="utf-8")
        early_mutations = find_cpp_mutations(early_text)
        if not early_mutations:
            print("error: no mutable sites found (unexpected for a logic module)",
                  file=sys.stderr)
            return 2
        focused = focus_candidates(
            early_mutations, focus_ranges, lambda m: (m.start_line, m.end_line))
        if not focused:
            print(f"mutation probe (cpp): {src.relative_to(REPO_ROOT)}")
            for line in candidate_plan_lines(
                    total_candidates=len(early_mutations), focus_ranges=focus_ranges,
                    focused_count=0, will_try=0, focus_note=focus_note):
                print(line)
            print(FOCUS_EMPTY_MESSAGE)
            print(focus_empty_error(len(early_mutations)), file=sys.stderr)
            return 2
    build_dir = find_build_dir(args.build_dir)
    if build_dir is None:
        print(f"error: build dir not found (looked for build/{_BUILD_DIR_GLOB} with "
              f"compile_commands.json); run ./scripts/build.sh first, or pass --build-dir",
              file=sys.stderr)
        return 3
    for tool in ("ninja", "cmake"):
        if shutil.which(tool) is None:
            print(f"error: {tool} not available on PATH", file=sys.stderr)
            return 3

    workdir = cpp_workdir(REPO_ROOT, args.target, src)
    workdir.mkdir(parents=True, exist_ok=True)
    # AC4 的基线快照。`clean_at_start` 决定收尾按 AC 的字面形态（跑完为空）判，
    # 还是退而判「没有新增改动」——见 worktree_untouched 的注释。
    status_before = _git_status()
    clean_at_start = not status_before.strip()

    print("  build: ensuring target is built ...", end=" ", flush=True)
    if not _ensure_built(args.target, BUILD_TIMEOUT_SEC):
        print("FAILED")
        print(f"error: cannot build target {args.target}", file=sys.stderr)
        return 3
    print("ok")

    try:
        ctx = _prepare_context(build_dir, args.target, src, workdir)
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 3

    original_text = src.read_text(encoding="utf-8")
    mutations = find_cpp_mutations(original_text)
    if not mutations:
        print("error: no mutable sites found (unexpected for a logic module)", file=sys.stderr)
        return 2
    if focused is None:
        focused = focus_candidates(
            mutations, focus_ranges, lambda m: (m.start_line, m.end_line))
    will_try = min(len(focused), args.max)

    print(f"mutation probe (cpp): {src.relative_to(REPO_ROOT)}")
    for line in candidate_plan_lines(
            total_candidates=len(mutations), focus_ranges=focus_ranges,
            focused_count=len(focused), will_try=will_try, focus_note=focus_note):
        print(line)
    print(f"  target: {args.target}  build-dir: {build_dir.relative_to(REPO_ROOT)}")
    print(f"  work dir: {workdir.relative_to(REPO_ROOT)}  (工作区不会被修改)")

    if args.baseline:
        print("  baseline: running unmodified binary ...", end=" ", flush=True)
        baseline = _run_gtest(ctx, ctx.target_exe, args.per_test_timeout, args.filter)
        if not baseline.green:
            print("RED")
            for case in baseline.failed_cases:
                print(f"    {case}")
            print("error: baseline is red; a surviving mutant would prove nothing",
                  file=sys.stderr)
            return 2
        print("green")

    survived: list[RangeMutation] = []
    killed: list[tuple[RangeMutation, list[str]]] = []
    compile_skipped = 0
    timed_out_count = 0
    tried = focused[: args.max]

    for i, mut in enumerate(tried, start=1):
        mutated_text = apply_cpp_mutation(original_text, mut)
        label = (f"L{mut.start_line}" if mut.start_line == mut.end_line
                 else f"L{mut.start_line}-{mut.end_line}")
        try:
            exe = _build_mutant(ctx, src, mutated_text, args.per_test_timeout)
        except RuntimeError as exc:
            print(f"  [{i}/{len(tried)}] {label} {mut.kind}: skipped ({exc})")
            compile_skipped += 1
            continue
        if exe is None:
            compile_skipped += 1
            print(f"  [{i}/{len(tried)}] {label} {mut.kind}: skipped (compile failed)")
            continue
        try:
            outcome = _run_gtest(ctx, exe, args.per_test_timeout, args.filter)
        except RuntimeError as exc:
            print(f"  [{i}/{len(tried)}] {label} {mut.kind}: skipped ({exc})")
            compile_skipped += 1
            continue
        if outcome.timed_out:
            # 挂死单独一档、跳过且不计入分母：它既不能算「被杀死」（那不是判别力证据），
            # 也不能算「存活」（测试根本没给出结论）。与编译失败同属「本次无有效结论」。
            timed_out_count += 1
            print(f"  [{i}/{len(tried)}] {label} {mut.kind}: skipped (test timed out)")
            continue
        if outcome.green:
            survived.append(mut)
            print(f"  [{i}/{len(tried)}] {label} {mut.kind}: SURVIVED")
        else:
            killed.append((mut, outcome.failed_cases))
            caught = ", ".join(outcome.failed_cases) or "进程非零退出（无失败用例名）"
            print(f"  [{i}/{len(tried)}] {label} {mut.kind}: killed by {caught}")

    report_results(
        survived=[(_span_label(m.start_line, m.end_line), m.kind, m.original, m.mutated)
                  for m in survived],
        killed=len(killed),
        skipped_note=_skipped_note(compile_skipped, timed_out_count),
        empty_survived_message=bool(killed),
    )
    if killed:
        print("\n被杀死明细（哪个用例抓到的——粒度比计数更有用）：")
        for mut, cases in killed:
            print(f"  {_span_label(mut.start_line, mut.end_line)} [{mut.kind}] ← "
                  f"{', '.join(cases) or '(进程非零退出)'}")

    if not worktree_untouched(status_before, _git_status(), clean_at_start=clean_at_start):
        print("\nerror: the probe changed the worktree — it must never modify any file "
              "(AC4 of #684); run `git status --porcelain` to see what changed",
              file=sys.stderr)
        return 2
    if src.read_text(encoding="utf-8") != original_text:
        # 最强形态的断言：被变异的那个文件本身必须字节级未变。git status 只在
        # 「内容与 HEAD 不同」时报警，工作区里本来就有 WIP 改动时它看不出来。
        print(f"\nerror: source file was modified by the probe: "
              f"{src.relative_to(REPO_ROOT)}", file=sys.stderr)
        return 2
    print("\n工作区未被改动（" +
          ("git status --porcelain 为空" if clean_at_start
           else "开跑前已有改动，前后一致（无新增）") +
          "；源文件字节相同）：变异只落在 "
          f"{workdir.relative_to(REPO_ROOT)}")
    print("注意：本探针**不**判定「测试够不够」，只列出哪些改动没人管。结论由人看。")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description="变异探针：改坏实现，看测试抓不抓得到（JS/TS 路径只支持纯 .ts/.js/.tsx "
                    "模块，不支持 .vue/.svelte SFC，遇到 SFC 直接 exit 2）",
        epilog="JS/TS 用法: mutation_probe.py <源文件(.ts/.js/.tsx)> "
               "--test <测试文件，相对 apps/webui/frontend；也可带 apps/webui/frontend/ "
               "前缀，自动归一化> [--baseline]（SFC 不支持，直接 exit 2）\n"
               "C++ 用法: mutation_probe.py <源文件> --lang cpp --target <cmake-target> "
               "[--build-dir build/linux/x86_64/Release]\n"
               "聚焦改动区域（两分支通用）: --lines START-END 或 --changed-from <ref> "
               "只尝试与改动行段相交的候选；范围内 0 候选 exit 2",
    )
    ap.add_argument("source", help="要变异的源文件（相对仓库根或绝对路径）")
    ap.add_argument("--lang", choices=("js", "cpp"), default="js",
                    help="目标语言（默认 js，行为与 #684 之前一致）")
    ap.add_argument("--test", help="对应的测试文件（JS 侧必填；相对 apps/webui/frontend；"
                                   "也接受带 apps/webui/frontend/ 前缀的仓根相对路径）")
    ap.add_argument("--target", help="C++ 侧的 cmake 测试 target（如 dzsysmon_config_test）")
    ap.add_argument("--build-dir",
                    help="C++ 侧构建目录（默认探测 build/*/x86_64/Release）")
    ap.add_argument("--filter", default="", help="C++ 侧 --gtest_filter 表达式（可选）")
    ap.add_argument("--max", type=int, default=15, help="最多试几个变异（默认 15，控制耗时）")
    ap.add_argument("--per-test-timeout", type=int, default=180, help="单次测试超时秒数")
    ap.add_argument("--baseline", action="store_true",
                    help="先确认基线绿（强烈建议开：基线红时结论无意义）")
    ap.add_argument("--lines", action="append", metavar="SPEC",
                    help="只探测指定行段的候选（可重复；逗号分隔；支持 N 与 START-END，"
                         "如 766-781 或 766-781,800）")
    ap.add_argument("--changed-from", metavar="REF",
                    help="只探测 git diff <REF> 改动的行（与 --lines 同时给时取并集）；"
                         "源文件在 <REF> 中不存在（新建/untracked）时整文件聚焦")
    args = ap.parse_args()

    src = Path(args.source)
    if not src.is_absolute():
        src = REPO_ROOT / src
    if not src.is_file():
        print(f"error: source not found: {src}", file=sys.stderr)
        return 2

    try:
        focus_ranges, focus_note = resolve_focus(args.lines, args.changed_from, src)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    args.focus_ranges = focus_ranges
    args.focus_note = focus_note

    if args.lang == "cpp":
        if sys.platform != "linux":
            # 本仓的 C++ 测试只在 Linux gate 跑（Windows 由 CI 接管），探针不进 CI；
            # 指令采集依赖 ninja -t commands/deps 的输出形态，未在 Windows 上验证过。
            print("error: --lang cpp is Linux-only (see #684)", file=sys.stderr)
            return 3
        return run_cpp_probe(args, src)

    if not args.test:
        print("error: --test is required for the JS/TS path", file=sys.stderr)
        print("usage: mutation_probe.py <源文件> --test <测试文件，相对 apps/webui/frontend> "
              "[--baseline]", file=sys.stderr)
        return 2
    return run_js_probe(args, src)


_SFC_UNSUPPORTED_HINT = (
    " by mutation_probe.py; only pure .ts/.js/.tsx modules are supported — "
    "extract the <script> block to a .ts file or run a manual probe"
)


def _sfc_unsupported_reason(src: Path, source: str) -> str | None:
    """源文件是 SFC（Vue/Svelte 单文件组件）时返回拒绝原因，否则 None。

    SFC 的 `<template>`/`<style>` 整块不是合法 TS：`_is_syntactically_valid` 会把整份
    源码喂给 TS 解析器，于是每个候选都被判成语法非法并跳过，得到 0 个有效变异。这个
    检测必须在 node_modules 检查与 baseline 之前做（#1087），否则既白跑一次测试、又会
    在旧报告逻辑里打印「全部变异被杀死」的假绿。

    覆盖两类输入：SFC 扩展名（`.vue`/`.svelte`），以及后缀不是 SFC 但内容以
    `<template`/`<script`/`<style` 块开头的文件。
    """
    suffix = src.suffix.lower()
    if suffix == ".vue":
        return "Vue SFC not supported" + _SFC_UNSUPPORTED_HINT
    if suffix == ".svelte":
        return "Svelte SFC not supported" + _SFC_UNSUPPORTED_HINT
    stripped = source.lstrip("\ufeff \t\r\n")
    match = re.match(r"<(template|script|style)(?=[\s>/])", stripped)
    if match:
        return (f"SFC markup (leading <{match.group(1)}> block) not supported"
                + _SFC_UNSUPPORTED_HINT)
    return None


def _js_pre_result_note(*, syntax_checked: int, syntax_unavailable: int,
                        syntax_skipped: int) -> str | None:
    """JS 分支结果行前的「读数是否可信」告警；两种原因必须分开说（#1087）。

    - `syntax_unavailable > 0`：校验器不可用（无 node 或缺 typescript）。变异仍会跑，
      但「被杀死」里混有编译失败，读数偏高——保留原文案。
    - `syntax_checked == 0` 且 `syntax_skipped > 0`：校验器可用，但**全部候选**都被语法
      闸跳过。原因是源文件不是纯 TS/JS 模块（例如 SFC 或别的非 TS 文本），不是环境
      缺失；说成「无 node 或缺 typescript」会误导人白装依赖。
    - 其余（有候选通过语法闸）返回 None。
    """
    if syntax_unavailable:
        return ("⚠️ 语法校验不可用（无 node 或缺 typescript）：被杀死数可能虚高，"
                "本次读数不区分「行为错」与「编译失败」。装上前端依赖再跑更可信。")
    if syntax_checked == 0 and syntax_skipped > 0:
        return ("⚠️ 全部候选都被语法闸跳过（源文件不是纯 TS/JS 模块，例如 Vue/Svelte SFC）："
                "语法校验器本身可用，本次没有有效变异、结论不可得。"
                "请提取纯 .ts/.js 模块后重跑。")
    return None


def resolve_js_test_path(test_arg: str) -> str:
    """把 JS `--test` 参数归一化为相对 apps/webui/frontend 的 POSIX 路径（#1260）。

    接受两种写法：相对 frontend 基准（`src/...spec.ts`）与带仓根前缀
    （`apps/webui/frontend/src/...spec.ts`）；反斜杠分隔符统一归一化为 `/`。
    绝对路径、空值或含 `..` 的路径（防止越过 frontend 基准）抛 ValueError
    （调用方按参数错误 exit 2）。只做路径归一化，不检查文件存在。
    """
    candidate = test_arg.strip().replace("\\", "/")
    base = FE_DIR_REL.as_posix()
    if not candidate:
        raise ValueError(f"--test is empty; expected a path relative to {base}")
    while candidate.startswith("./"):
        candidate = candidate[2:]
    prefix = base + "/"
    if candidate.startswith(prefix):
        candidate = candidate[len(prefix):]
    if candidate.startswith("/") or (len(candidate) > 1 and candidate[1] == ":"):
        raise ValueError(f"--test must be relative to {base}: {test_arg!r}")
    normalized = PurePosixPath(candidate)
    if not normalized.parts or ".." in normalized.parts:
        raise ValueError(f"--test must be relative to {base}: {test_arg!r}")
    return normalized.as_posix()


def run_js_probe(args: argparse.Namespace, src: Path) -> int:
    """JS/TS 分支（#1087：SFC 在一切之前拒绝、0 有效变异 exit 2；#1260：--test
    路径先归一化并校验存在；其余同 #684 之前）。
    """
    original_text = src.read_text(encoding="utf-8")
    # SFC 拒绝必须在 node_modules 检查与 baseline 之前（#1087）。
    sfc_reason = _sfc_unsupported_reason(src, original_text)
    if sfc_reason is not None:
        print(f"error: {sfc_reason}", file=sys.stderr)
        return 2

    # --test 路径校验同样在 node_modules 检查与 baseline 之前（#1260）：传错路径时
    # 直接报参数错误，不能等到 vitest 基线变红再报误导性的「baseline is red」。
    try:
        test_rel = resolve_js_test_path(args.test)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    test_file = FE_DIR / test_rel
    if not test_file.is_file():
        print(f"error: test file not found: {FE_DIR_REL.as_posix()}/{test_rel} "
              f"(resolved to {test_file})", file=sys.stderr)
        print(f"hint: --test is relative to {FE_DIR_REL.as_posix()}; pass "
              f"\"{test_rel}\" or \"{FE_DIR_REL.as_posix()}/{test_rel}\"",
              file=sys.stderr)
        return 2

    if not (FE_DIR / "node_modules").is_dir():
        print(f"error: {FE_DIR}/node_modules missing; run npm ci there first", file=sys.stderr)
        return 3

    _RESTORE[str(src)] = original_text
    _install_restore_guards()
    mutations = find_mutations(original_text)
    if not mutations:
        print("error: no mutable sites found (unexpected for a logic module)", file=sys.stderr)
        return 2
    focus_ranges = getattr(args, "focus_ranges", None)
    focus_note = getattr(args, "focus_note", None)
    focused = focus_candidates(
        mutations, focus_ranges, lambda m: (m.lineno, m.lineno))
    will_try = min(len(focused), args.max)

    print(f"mutation probe: {src.relative_to(REPO_ROOT)}")
    for line in candidate_plan_lines(
            total_candidates=len(mutations), focus_ranges=focus_ranges,
            focused_count=len(focused), will_try=will_try, focus_note=focus_note):
        print(line)
    print(f"  test: {FE_DIR_REL.as_posix()}/{test_rel}")
    if focus_ranges is not None and not focused:
        print(FOCUS_EMPTY_MESSAGE)
        print(focus_empty_error(len(mutations)), file=sys.stderr)
        _RESTORE.pop(str(src), None)
        return 2

    if args.baseline:
        print("  baseline: running on unmodified source ...", end=" ", flush=True)
        if not run_suite(test_rel, args.per_test_timeout):
            print("RED")
            print("error: baseline is red; a surviving mutant would prove nothing", file=sys.stderr)
            return 2
        print("green")

    survived: list[Mutation] = []
    killed = 0
    tried = focused[: args.max]

    syntax_checked = 0
    syntax_skipped = 0
    syntax_unavailable = 0
    for i, mut in enumerate(tried, start=1):
        original_lines = original_text.splitlines(keepends=True)
        mutated_lines = list(original_lines)
        mutated_lines[mut.lineno - 1] = mut.mutated + (
            "\n" if original_lines[mut.lineno - 1].endswith("\n") else ""
        )
        mutated_text = "".join(mutated_lines)

        # 语法闸：变异后整份文件解析不过 → 这不是「行为变异」，跳过且**不计入分母**
        # （把它算成「被杀死」会虚高判别力；算成「存活」会虚低）。
        verdict_syntax = _is_syntactically_valid(mutated_text)
        if verdict_syntax is False:
            syntax_skipped += 1
            print(f"  [{i}/{len(tried)}] L{mut.lineno} {mut.kind}: skipped (invalid syntax)")
            continue
        if verdict_syntax is True:
            syntax_checked += 1
        else:
            syntax_unavailable += 1

        src.write_text(mutated_text, encoding="utf-8")
        try:
            green = run_suite(test_rel, args.per_test_timeout)
        except subprocess.TimeoutExpired:
            green = False
        finally:
            src.write_text(original_text, encoding="utf-8")

        verdict = "SURVIVED" if green else "killed"
        if green:
            survived.append(mut)
        else:
            killed += 1
        print(f"  [{i}/{len(tried)}] L{mut.lineno} {mut.kind}: {verdict}")

    src.write_text(original_text, encoding="utf-8")
    _RESTORE.pop(str(src), None)

    report_results(
        survived=[(f"L{m.lineno}", m.kind, m.original, m.mutated) for m in survived],
        killed=killed,
        skipped_note=(
            f"（{syntax_skipped} 个候选因变异后语法非法被跳过，不计入分母"
            f"——那些不是行为变异）" if syntax_skipped else None),
        # 校验器不可用（无 node/缺 typescript）与「全部候选被语法闸跳过」是两种
        # 不同原因，判定集中在 _js_pre_result_note（位置紧邻结果行，与历史一致）。
        pre_result_note=_js_pre_result_note(
            syntax_checked=syntax_checked,
            syntax_unavailable=syntax_unavailable,
            syntax_skipped=syntax_skipped,
        ),
        empty_survived_message=bool(killed),
    )
    total = killed + len(survived)
    if total == 0:
        # 0 个有效变异 = 无结论（候选全被语法闸跳过，或一个都没试）。校验器可用却把
        # 所有候选都判成语法非法时，根因是源文件不是纯 TS/JS 模块；以 exit 2 显式收口，
        # 避免调用方把「0 存活」读成判别力。
        print("error: no valid mutants — no candidate produced an effective result "
              "(all tried candidates were skipped by the syntax gate, or none was tried); "
              "the source is not a pure .ts/.js/.tsx module (extract its <script> block "
              "or run a manual probe)", file=sys.stderr)
        return 2
    print("\n注意：本探针**不**判定「测试够不够」，只列出哪些改动没人管。结论由人看。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
