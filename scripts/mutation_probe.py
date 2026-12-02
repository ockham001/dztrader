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
  - return 表达式替换：`return X` → `return X && false`（对布尔）或 `return 0`（对数值）
  - 早返回短路：`if (...) return` 的条件取反

**不做**的变异（会产生大量等价变异，把信号淹掉）：字符串字面量、数字常量的 ±1、
导入/格式/注释。

## 用法

    python3 scripts/mutation_probe.py <源文件> --test <测试文件> [--max N] [--baseline]

`--baseline` 先确认基线是绿的：基线不绿时任何「变异存活」都没有意义（本来就红）。

## 退出码

    0 = 探测完成（**不代表测试够好**，结论在读输出）
    2 = 参数/环境错误，或基线测试不绿
    3 = node/npm 不可用

## 已知局限（写在这里，免得被当成完备工具）

- 只做**单点**变异，抓不到「两处同时改才暴露」的缺陷。
- 算子覆盖面窄：抓不到「实现逻辑与需求反向但测试也反向」这类（#557 的 D2 就是：测试
  断言了文案里的 `0 手`，而 0 本身就是错的——变异救不了错的 oracle）。
- 每个变异跑一次全量测试文件，代价 = 变异数 × 测试耗时。用 `--max` 控制。
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
FE_DIR = REPO_ROOT / "apps" / "webui" / "frontend"


@dataclass(frozen=True)
class Mutation:
    """一处可变异点：原文片段 → 变异片段。"""

    lineno: int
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

        # 2) 比较运算符翻转（仅在判定行）
        if DECISION_HINT.search(stripped):
            for op, flip in COMPARISON_FLIPS:
                if op in line:
                    out.append(Mutation(idx, line, line.replace(op, flip, 1), f"cmp {op}->{flip}"))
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
    return out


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


def main() -> int:
    ap = argparse.ArgumentParser(description="变异探针：改坏实现，看测试抓不抓得到")
    ap.add_argument("source", help="要变异的源文件（相对仓库根或绝对路径）")
    ap.add_argument("--test", required=True, help="对应的测试文件（相对 apps/webui/frontend）")
    ap.add_argument("--max", type=int, default=15, help="最多试几个变异（默认 15，控制耗时）")
    ap.add_argument("--per-test-timeout", type=int, default=180, help="单次测试超时秒数")
    ap.add_argument("--baseline", action="store_true",
                    help="先确认基线绿（强烈建议开：基线红时结论无意义）")
    args = ap.parse_args()

    src = Path(args.source)
    if not src.is_absolute():
        src = REPO_ROOT / src
    if not src.is_file():
        print(f"error: source not found: {src}", file=sys.stderr)
        return 2
    if not (FE_DIR / "node_modules").is_dir():
        print(f"error: {FE_DIR}/node_modules missing; run npm ci there first", file=sys.stderr)
        return 3

    original_text = src.read_text(encoding="utf-8")
    mutations = find_mutations(original_text)
    if not mutations:
        print("error: no mutable sites found (unexpected for a logic module)", file=sys.stderr)
        return 2

    print(f"mutation probe: {src.relative_to(REPO_ROOT)}")
    print(f"  candidates: {len(mutations)}；will try: {min(len(mutations), args.max)}")
    print(f"  test: apps/webui/frontend/{args.test}")

    if args.baseline:
        print("  baseline: running on unmodified source ...", end=" ", flush=True)
        if not run_suite(args.test, args.per_test_timeout):
            print("RED")
            print("error: baseline is red; a surviving mutant would prove nothing", file=sys.stderr)
            return 2
        print("green")

    survived: list[Mutation] = []
    killed = 0
    errored = 0
    tried = mutations[: args.max]

    for i, mut in enumerate(tried, start=1):
        mutated_lines = original_text.splitlines(keepends=True)
        mutated_lines[mut.lineno - 1] = mut.mutated + (
            "\n" if original_text.splitlines(keepends=True)[mut.lineno - 1].endswith("\n") else ""
        )
        src.write_text("".join(mutated_lines), encoding="utf-8")
        try:
            green = run_suite(args.test, args.per_test_timeout)
        except subprocess.TimeoutExpired:
            green = False
            errored += 1
        finally:
            src.write_text(original_text, encoding="utf-8")

        verdict = "SURVIVED" if green else "killed"
        if green:
            survived.append(mut)
        else:
            killed += 1
        print(f"  [{i}/{len(tried)}] L{mut.lineno} {mut.kind}: {verdict}")

    src.write_text(original_text, encoding="utf-8")

    total = len(tried)
    print()
    print(f"== 结果：{total} 个变异，{killed} 被杀死，{len(survived)} 存活 / {total} ==")
    if survived:
        print("\n存活变异（这些改动**没有**任何测试变红 —— 测试对它们没有判别力）：")
        for mut in survived:
            print(f"  L{mut.lineno} [{mut.kind}]")
            print(f"     原： {mut.original.strip()}")
            print(f"     改： {mut.mutated.strip()}")
        print("\n判读：逐个问「这处改错会导致什么用户可见的错误行为？」")
        print("  - 能答出来 → 补一条针对该行为的测试（不是补断言数量）")
        print("  - 答不出来（等价变异）→ 忽略，这是探针的正常噪音")
    else:
        print("\n全部变异被杀死：这批测试对该模块的判定逻辑有判别力。")
    print("\n注意：本探针**不**判定「测试够不够」，只列出哪些改动没人管。结论由人看。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
