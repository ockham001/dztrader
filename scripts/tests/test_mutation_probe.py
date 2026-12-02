#!/usr/bin/env python3
"""tests for scripts/mutation_probe.py — 变异探针（#557 复盘）

锁定的是**变异点的选取口径**，不是变异执行本身（执行要跑 vitest，代价高且依赖
node_modules，不适合进 preflight 的 unittest discovery）。

为什么只测选点：探针的价值完全取决于「选出来的变异点是不是真的改坏了行为」。首版
实测 3/8 存活全是**等价变异**——它们变异的是 TypeScript 类型声明（运行时被擦除），
改了不改变任何行为。这类噪音会让人对探针失去信任，所以选点规则必须有回归用例钉住：

  - 类型声明块（`export type` / `interface`）内部一律不选——等价变异
  - `return` 短路只在表达式读起来像布尔判定时选——否则 `return count && false`
    把数值返回变成 false，是不合法的变异而非判别力证据
  - 注释与 import 行不选

跑法：
    python3 -m unittest discover -s scripts/tests -k mutation_probe -v
"""

from __future__ import annotations

import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]

sys.path.insert(0, str(REPO_ROOT / "scripts"))
import mutation_probe  # noqa: E402


def kinds_at(source: str, lineno: int) -> list[str]:
    """某一行被选中的变异种类（便于断言「这一行该/不该被选」）。"""
    return [m.kind for m in mutation_probe.find_mutations(source) if m.lineno == lineno]


class TypeDeclarationsAreNotMutated(unittest.TestCase):
    """类型声明是等价变异源——首版 3/8 存活全出自这里。"""

    def test_type_union_booleans_not_selected(self):
        src = (
            "export type Availability =\n"
            "  | { ok: true; value: number }\n"
            "  | { ok: false; reason: string }\n"
            "\n"
            "export function f(): number {\n"
            "  return 1\n"
            "}\n"
        )
        # 第 2/3 行的 true/false 是类型声明，不能选
        self.assertEqual(kinds_at(src, 2), [])
        self.assertEqual(kinds_at(src, 3), [])

    def test_interface_block_not_selected(self):
        src = (
            "export interface Foo {\n"
            "  ok: true\n"
            "  count: number\n"
            "}\n"
            "\n"
            "export function f(x: number): boolean {\n"
            "  return x > 0\n"
            "}\n"
        )
        self.assertEqual(kinds_at(src, 2), [])
        # 函数体里的判定照常被选（证明块跟踪没把后面的代码一起吃掉）
        self.assertTrue(any("cmp" in k for k in kinds_at(src, 7)))


class TypeAnnotationsAreNotMutated(unittest.TestCase):
    """参数类型标注里的 `>` 不是比较运算符——翻它得到语法错误，是假「被杀死」。

    首版实测：`row: Pick<TdOrderRow, 'volume' | 'volume_traded'>,` 被当成比较运算符变异，
    测试"红"是因为编译不过而非抓到行为错，虚高判别力计数（orderReprice.ts 有 3 处）。
    """

    def test_pick_annotation_not_mutated(self):
        src = (
            "export function f(\n"
            "  row: Pick<TdOrderRow, 'volume' | 'volume_traded'>,\n"
            "): number {\n"
            "  return row.volume\n"
            "}\n"
        )
        self.assertEqual(kinds_at(src, 2), [])

    def test_generic_annotation_not_mutated(self):
        src = "export function f(x: Array<string>): number {\n  return x.length\n}\n"
        self.assertFalse(any("cmp" in k for k in kinds_at(src, 1)))

    def test_real_comparison_still_mutated_next_to_annotation(self):
        """排除标注不能把真判定一起吃掉——同一函数的 return 行照常变异。"""
        src = (
            "export function f(\n"
            "  row: Pick<TdOrderRow, 'volume'>,\n"
            "): boolean {\n"
            "  return row.volume > 0\n"
            "}\n"
        )
        self.assertEqual(kinds_at(src, 2), [])
        self.assertTrue(any("cmp" in k for k in kinds_at(src, 4)))


class CommentsAndImportsAreSkipped(unittest.TestCase):
    def test_comment_line_not_selected(self):
        src = "// return x > 0 是旧写法\nexport function f(x: number): boolean {\n  return x > 1\n}\n"
        self.assertEqual(kinds_at(src, 1), [])

    def test_import_line_not_selected(self):
        src = "import { a } from 'b'\nexport function f(x: number): boolean {\n  return x > 1\n}\n"
        self.assertEqual(kinds_at(src, 1), [])


class ReturnShortcircuitNeedsBooleanLook(unittest.TestCase):
    """`return X && false` 只对布尔有意义；对数值是无意义变异。"""

    def test_numeric_return_not_shortcircuited(self):
        src = "export function f(): number {\n  return 42\n}\n"
        self.assertNotIn("return-shortcircuit", kinds_at(src, 2))

    def test_boolean_return_shortcircuited(self):
        src = "export function f(x: number): boolean {\n  return x > 1\n}\n"
        self.assertIn("return-shortcircuit", kinds_at(src, 2))

    def test_length_check_counts_as_boolean(self):
        src = "export function f(s: string): boolean {\n  return s.length\n}\n"
        self.assertIn("return-shortcircuit", kinds_at(src, 2))


class ComparisonFlips(unittest.TestCase):
    def test_operator_flip_selected(self):
        src = "export function f(x: number): boolean {\n  return x >= 1\n}\n"
        kinds = kinds_at(src, 2)
        self.assertIn("cmp >=->>", kinds)

    def test_deterministic_same_input_same_output(self):
        src = (
            "export function f(x: number): boolean {\n"
            "  if (x > 1) return true\n"
            "  return x !== 0\n"
            "}\n"
        )
        first = mutation_probe.find_mutations(src)
        second = mutation_probe.find_mutations(src)
        self.assertEqual(first, second)

    def test_mutation_preserves_line_position(self):
        """变异后的行必须仍在同一行（否则写回文件会把代码挪位）。"""
        src = "export function f(x: number): boolean {\n  return x > 1\n}\n"
        for mut in mutation_probe.find_mutations(src):
            self.assertEqual(mut.lineno, 2)
            self.assertTrue(mut.mutated.strip().startswith("return"))


class MutationsMustStaySyntacticallyValid(unittest.TestCase):
    """变异必须仍是一段合法的 TypeScript —— 否则测试"红"是因为编译不过。

    首版实测：104 个真实前端文件里 1811 个候选中 **376 个（20%）** 是垃圾变异，主要是把
    箭头函数的 `=>` 翻成 `=>=`，以及 `return x  // note` 被短路成
    `return (x  // note) && false;`（注释吞掉右括号）。这类被计为「被杀死」，
    直接虚高探针的判别力读数——比存活变异更危险，因为它是假的好消息。
    """

    def test_arrow_function_not_broken(self):
        src = "export const f = (x: number): boolean => {\n  return x > 0\n}\n"
        for mut in mutation_probe.find_mutations(src):
            self.assertNotIn("=>=", mut.mutated, f"L{mut.lineno} 破坏了箭头函数")

    def test_multiline_arrow_not_broken(self):
        src = (
            "const handler = (params?: { a: number }) => {\n"
            "  return params !== undefined\n"
            "}\n"
        )
        for mut in mutation_probe.find_mutations(src):
            self.assertNotIn("=>=", mut.mutated)

    def test_trailing_comment_does_not_swallow_shortcircuit(self):
        """`return true  // 注释` 短路后括号会被注释吃掉——必须整个跳过。"""
        src = "export function f(): boolean {\n  return true  // 总是真\n}\n"
        for mut in mutation_probe.find_mutations(src):
            if mut.kind == "return-shortcircuit":
                self.assertIn("&& false", mut.mutated.split("//", 1)[0])

    def test_no_mutation_equals_original(self):
        """变异必须真的改变文本，否则「被杀死」是假的（代码根本没变）。"""
        src = (
            "export function f(x: number): boolean {\n"
            "  if (x > 1) return true\n"
            "  return x !== 0\n"
            "}\n"
        )
        for mut in mutation_probe.find_mutations(src):
            self.assertNotEqual(mut.mutated, mut.original, f"L{mut.lineno} 未改变文本")


class SyntaxGateExcludesNonBehaviourMutants(unittest.TestCase):
    """变异后解析不过的候选**不是**行为变异——必须跳过且不计入分母。

    这是本探针最危险的一类错误：把它算成「被杀死」会**虚高判别力**（假的好消息），
    比漏报更糟。首版用正则近似判断，实测仍放过 3.16%（2844 个候选 90 个非法）。
    """

    def test_unavailable_checker_exits_2_not_1(self):
        """`ts_syntax_check.mjs` 找不到 typescript 时必须 exit 2，不是 1。

        这是 CI 真实红过的缺陷：它以 1 崩溃，而 1 的语义是"语法非法"——于是缺
        node_modules 的环境（CI 的 `preflight --c-only` 不装前端依赖）把**每个**变异
        都判成非法，探针静默失效。搭一个假 repo（有 checker、无 frontend/node_modules）验它。
        """
        if shutil.which("node") is None:
            self.skipTest("node 不可用")
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, "scripts"))
            shutil.copy(REPO_ROOT / "scripts" / "ts_syntax_check.mjs",
                        os.path.join(d, "scripts", "ts_syntax_check.mjs"))
            original_root = mutation_probe.REPO_ROOT
            mutation_probe.REPO_ROOT = Path(d)
            try:
                verdict = mutation_probe._is_syntactically_valid("const a = 1\n")
            finally:
                mutation_probe.REPO_ROOT = original_root
        self.assertIsNone(verdict, "缺 typescript 时应返回 None（不可用），不能是 False（非法）")

    def test_checker_reports_unavailable_rather_than_false(self):
        """校验器不可用（无 node 或缺 typescript）时必须返回 None，不是 False。

        为什么这条重要：CI 的 preflight 跑 `--c-only`，**不装前端 node_modules**，
        因此 typescript 在 CI 上不可用。若把"不可用"当成"语法非法"，所有变异都会被
        跳过（探针静默失效）；若反向当成"合法"，非法变异会污染分母。
        `None` 是唯一能区分这两种情况的返回值。

        本用例在**无 node_modules 的环境**（CI）同样必须通过——所以它断言的是
        「不可用时返回 None」这个契约，而不是「一定可用」。
        """
        checker = REPO_ROOT / "scripts" / "ts_syntax_check.mjs"
        self.assertTrue(checker.is_file(), "ts_syntax_check.mjs 缺失，语法闸会退化为不校验")
        result = mutation_probe._is_syntactically_valid("const a = 1\n")
        self.assertIn(result, (True, None),
                      "不可用时应返回 None；返回 False 说明把环境缺失误判成语法错误")
        # 只有在 typescript 确实可用时，才进一步断言它能正确判定
        if result is True:
            self.assertIs(mutation_probe._is_syntactically_valid("const a = 1 = ;\n"), False)

    def test_generic_type_args_not_mutated(self):
        """`api.get<LogFile[]>(...)` 里翻 `>` 得 `get<=LogFile[]>=(...)`——语法错误。"""
        src = "export function f() {\n  return api.get<LogFile[]>(`/x`)\n}\n"
        for mut in mutation_probe.find_mutations(src):
            self.assertNotIn("get<=", mut.mutated, f"L{mut.lineno} 破坏了泛型实参")

    def test_every_candidate_parses_on_a_real_shaped_file(self):
        """对一段真实形状的代码，每个候选变异后都必须仍能解析（或根本没有候选）。"""
        if mutation_probe._is_syntactically_valid("const a = 1\n") is None:
            self.skipTest("typescript 不可用（CI 的 --c-only 无 node_modules）")
        src = (
            "export function f(x: number, row: Pick<Row, 'a'>): boolean {\n"
            "  if (x > 1) return true\n"
            "  return row.a !== 0\n"
            "}\n"
        )
        for mut in mutation_probe.find_mutations(src):
            lines = src.splitlines(keepends=True)
            lines[mut.lineno - 1] = mut.mutated + "\n"
            self.assertIsNot(
                mutation_probe._is_syntactically_valid("".join(lines)), False,
                f"L{mut.lineno} [{mut.kind}] 变异后语法非法：{mut.mutated.strip()}",
            )


class NoCandidatesIsDetectable(unittest.TestCase):
    def test_blank_and_types_only_yields_no_mutations(self):
        """纯类型文件选不出变异——调用方据此报错而不是静默跑 0 个。"""
        src = "export type A = 'x' | 'y'\nexport interface B {\n  v: number\n}\n"
        self.assertEqual(mutation_probe.find_mutations(src), [])


if __name__ == "__main__":
    unittest.main()
