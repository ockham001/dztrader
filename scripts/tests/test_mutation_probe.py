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

import argparse
import contextlib
import io
import json
import os
import shutil
import subprocess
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


# ============================================================
# C++ 侧（#684）
# ============================================================
# 下面三组是**纯函数**用例（选点 / ninja 命令解析 / gtest 输出解析），不编译、不跑
# 测试二进制、不依赖 build 树——所以能进 preflight 的 unittest discovery。真正的
# 端到端用法见票正文的 AC 实例（手工跑 `--lang cpp`）。


def cpp_kinds_at(source: str, line_1based: int) -> list[str]:
    """C++ 某一行被选中的变异种类。"""
    return [m.kind for m in mutation_probe.find_cpp_mutations(source) if m.start_line == line_1based]


class CppComparisonFlips(unittest.TestCase):
    def test_ge_and_le_flip(self):
        src = "int f(int x) {\n  if (x >= 1) { return 1; }\n  return 0;\n}\n"
        self.assertTrue(any(k.startswith("cmp >=") for k in cpp_kinds_at(src, 2)))

    def test_eq_flips_to_ne(self):
        src = "bool f(int x) {\n  return x == 0;\n}\n"
        self.assertTrue(any(k == "cmp ==->!=" for k in cpp_kinds_at(src, 2)))

    def test_comparison_flip_changes_only_that_operator(self):
        """变异必须落到运算符本身，不能顺手改掉同一行的其它字符。

        断言用**精确期望值**而不是 `assertIn("<", ...)`：后者对 `cmp <=-><` 恒真
        （`<` 本来就在），是典型的恒真断言。
        """
        src = "int f(int a) {\n  return a <= 10;\n}\n"
        muts = [m for m in mutation_probe.find_cpp_mutations(src) if m.kind.startswith("cmp <=")]
        self.assertEqual([m.mutated for m in muts], ["  return a < 10;"])

    def test_eq_flip_produces_exact_text(self):
        """精确期望值：翻 `==` 只把那个运算符换成 `!=`，缩进与操作数原样。"""
        src = "bool f(int x) {\n  return x == 0;\n}\n"
        muts = [m for m in mutation_probe.find_cpp_mutations(src) if m.kind == "cmp ==->!="]
        self.assertEqual([m.mutated for m in muts], ["  return x != 0;"])


class CppBoolConstants(unittest.TestCase):
    def test_true_flips_to_false(self):
        src = "bool f() {\n  return true;\n}\n"
        self.assertTrue(any(k == "bool-flip" for k in cpp_kinds_at(src, 2)))

    def test_nonzero_comparison_flips_to_zero(self):
        """`!= 0` ↔ `== 0`：空指针 / 位掩码判定是 C++ 最常见的判定写法之一。

        断言必须打在**真正的 `0` 字面量**上（AC 的原文就是 `!= 0` ↔ `== 0`）；
        旧版拿 `p != nullptr` 冒充，测的是同一算子但没测到 AC 说的那个形态。
        """
        src = "bool f(int n) {\n  return n != 0;\n}\n"
        kinds = cpp_kinds_at(src, 2)
        self.assertTrue(any(k == "cmp !=->==" for k in kinds), kinds)
        muts = [m for m in mutation_probe.find_cpp_mutations(src) if m.kind == "cmp !=->=="]
        self.assertEqual([m.mutated for m in muts], ["  return n == 0;"])

    def test_bitmask_nonzero_flips_to_zero(self):
        """位掩码形态 `(state & badbit) != 0` 同样必须被选中——这是真实代码里的常见写法。"""
        src = ("bool f(int state) {\n"
               "  return (state & 4) != 0;\n"
               "}\n")
        kinds = [m.kind for m in mutation_probe.find_cpp_mutations(src) if m.start_line == 2]
        self.assertIn("cmp !=->==", kinds)

    def test_nullptr_check_flips_too(self):
        """空指针判定是同一算子的另一形态（不能因为 AC 只写了 `0` 就漏掉它）。"""
        src = "bool f(const char* p) {\n  return p != nullptr;\n}\n"
        self.assertTrue(any(k == "cmp !=->==" for k in cpp_kinds_at(src, 2)))


class CppStatementDeletion(unittest.TestCase):
    """删语句比翻运算符更能暴露「测试只验 happy path」——#682 的 24 例全绿就出自这里。"""

    def test_throw_block_deleted(self):
        src = (
            "void f(bool bad) {\n"
            "  if (bad) {\n"
            "    throw std::runtime_error(\"boom\");\n"
            "  }\n"
            "}\n"
        )
        muts = [m for m in mutation_probe.find_cpp_mutations(src) if m.kind == "delete-block"]
        self.assertTrue(muts, "if(...){ throw ...; } 整个块必须是一个删除候选")
        # 删除的跨度覆盖 if 与 throw 所在的两行，且变异后不再含 throw
        mut = muts[0]
        self.assertLessEqual(mut.start_line, 2)
        self.assertGreaterEqual(mut.end_line, 3)
        self.assertNotIn("throw", mut.mutated)
        self.assertIn("throw", mut.original)

    def test_single_statement_return_deleted(self):
        src = "int f(int x) {\n  return x;\n}\n"
        muts = [m for m in mutation_probe.find_cpp_mutations(src) if m.kind == "delete-stmt"]
        self.assertTrue(muts, "'return X;' 是可删的独立语句")
        self.assertNotIn("return", muts[0].mutated)

    def test_declaration_not_deleted(self):
        """`int x = 1;` 这类声明删了就是编译错误（后续引用），不是行为变异。"""
        src = "void f() {\n  const int k = 1;\n  (void)k;\n}\n"
        kinds = cpp_kinds_at(src, 2)
        self.assertNotIn("delete-stmt", kinds)

    def test_call_statement_deleted(self):
        """#682 实测的那个形态：删掉 `create_directories(...)` 后 24 例仍全绿。

        这才是本票最有价值的算子——`if (...) { throw ...; }` 的块删除抓不到它，
        因为那条语句根本不在 throw 块里。
        """
        src = (
            "void write(const std::filesystem::path& path) {\n"
            "  const auto parent = path.parent_path();\n"
            "  std::filesystem::create_directories(parent, ec);\n"
            "  save(path);\n"
            "}\n"
        )
        muts = [m for m in mutation_probe.find_cpp_mutations(src) if m.kind == "delete-call"]
        self.assertTrue(muts, "单行调用语句必须是一个删除候选")
        self.assertIn("create_directories", muts[0].original)
        self.assertNotIn("create_directories", muts[0].mutated)

    def test_assignment_not_treated_as_call_statement(self):
        """`x = f(a);` 是赋值不是调用语句——删了后续引用未定义，属编译错误。"""
        src = "void f() {\n  value = compute(arg);\n}\n"
        self.assertNotIn("delete-call", cpp_kinds_at(src, 2))


class CppNegationAddRemove(unittest.TestCase):
    def test_leading_not_added_or_removed(self):
        src = "bool f(bool ready) {\n  if (!ready) { return false; }\n  return true;\n}\n"
        self.assertTrue(any(k == "negate" for k in cpp_kinds_at(src, 2)))

    def test_negation_of_condition_without_parens(self):
        """无括号的 `return ok;` 也能被取反成 `return !ok;`——精确期望值。

        旧版写成 `for mut in muts: assertNotEqual(original, mutated)`，那是恒真的：
        实现只在 `new_code != code_part` 时才产出候选，断言与实现同构，抓不到任何东西。
        """
        src = "bool f(bool ok) {\n  return ok;\n}\n"
        muts = [m for m in mutation_probe.find_cpp_mutations(src) if m.kind == "negate"]
        self.assertEqual([m.mutated for m in muts], ["  return !ok;"])

    def test_negation_not_applied_to_operand_of_a_comparison(self):
        """`if (n != 0)` 上加 `!` 得到 `if (!n != 0)`——那不是取反判定。

        这类候选有两重坏处：语义变成「先取反 n 再比 0」（与「判定取反」无关），
        且 `bool` 参与 `!= 0` 比较在 GCC 上常有告警。首版实测每次都在 `!= 0` 行
        生成它，把真候选（`cmp !=->==`）挤到后面。
        """
        src = "bool f(int n) {\n  if (n != 0) { return true; }\n  return false;\n}\n"
        for mut in mutation_probe.find_cpp_mutations(src):
            self.assertNotIn("!n !=", mut.mutated)
            self.assertNotIn("!n ==", mut.mutated)

    def test_negation_not_applied_to_operand_of_null_check(self):
        """`return p != nullptr;` 同样不能被加成 `return !p != nullptr;`。"""
        src = "bool f(const char* p) {\n  return p != nullptr;\n}\n"
        for mut in mutation_probe.find_cpp_mutations(src):
            self.assertNotIn("!p !=", mut.mutated)
            self.assertNotIn("!p ==", mut.mutated)


class CppNoiseIsExcluded(unittest.TestCase):
    """等价变异 / 非法变异会淹掉信号：注释、预处理、字符串字面量、include 一律不选。"""

    def test_comment_line_not_selected(self):
        src = "// if (x >= 1) return true;\nint f(int x) {\n  return x;\n}\n"
        self.assertEqual(cpp_kinds_at(src, 1), [])

    def test_preprocessor_line_not_selected(self):
        src = "#if FOOBAR > 0\nint f();\n#endif\n"
        self.assertEqual(cpp_kinds_at(src, 1), [])

    def test_include_line_not_selected(self):
        src = "#include <string>\nint f() { return 0; }\n"
        self.assertEqual(cpp_kinds_at(src, 1), [])

    def test_string_literal_content_not_mutated(self):
        """日志/异常消息里的 `>=` 是文本，不是判定——翻它不改变行为。"""
        src = "void f() {\n  throw std::runtime_error(\"x >= y is required\");\n}\n"
        for mut in mutation_probe.find_cpp_mutations(src):
            if "x >= y" in mut.original:
                self.assertIn("x >= y", mut.mutated, "字符串字面量内容被改掉了")

    def test_template_comparison_position_not_mutated(self):
        """`std::array<const char*, 5> kX = ...` 的 `>` 是闭合尖括号，不是比较符。

        翻它得到 `std::array<const char*, 5>= kX = {`——编译失败被跳过。虽然不计入
        分母（安全方向），但每处白花一次 10 s 级编译。实测在 `apps/sysmon/config.cpp`
        上这一类占掉了全部 5 个 cmp 候选中的 4 个。
        """
        src = (
            "constexpr std::array<const char*, 5> kKeys = {\"a\", \"b\"};\n"
            "std::string f(const std::vector<std::string>& keys) { return {}; }\n"
        )
        for mut in mutation_probe.find_cpp_mutations(src):
            self.assertNotEqual(mut.kind, "cmp >->>=", f"模板位置被当成比较符: {mut.mutated}")

    def test_explicit_template_arg_call_not_mutated(self):
        """`cfg.get<T>()` 的 `>` 同样不能被翻成 `cfg.get<T>=()`。"""
        src = "void f() {\n  const auto typed = cfg.get<platform::Config>();\n}\n"
        for mut in mutation_probe.find_cpp_mutations(src):
            self.assertNotIn(">=()", mut.mutated)
            self.assertNotIn(">=(", mut.mutated)

    def test_real_comparison_still_selected_next_to_template(self):
        """排除模板位置不能把同文件的真判定一起吃掉。"""
        src = (
            "constexpr std::array<int, 2> kKeys = {1, 2};\n"
            "bool f(int n) {\n  return n != 0;\n}\n"
        )
        kinds = [m.kind for m in mutation_probe.find_cpp_mutations(src) if m.start_line == 3]
        self.assertIn("cmp !=->==", kinds)

    def test_deterministic_same_input_same_output(self):
        src = (
            "int f(int x) {\n"
            "  if (x > 1) return 1;\n"
            "  if (x >= 2 && x != 0) return 2;\n"
            "  return 0;\n"
            "}\n"
        )
        self.assertEqual(mutation_probe.find_cpp_mutations(src),
                         mutation_probe.find_cpp_mutations(src))


class CandidateOrderingServesTheDefaultMax(unittest.TestCase):
    """候选按**判别力**排序，不按文件顺序——否则 `--max 15` 跑不到最有价值的那些。

    审查实测：`atomic_file.h` 的 `stream.close();` 删除（正是 AC8 要验的那处）在文件
    顺序里排第 20，默认 `--max 15` 根本跑不到，结论看起来「都验过了」而实际漏了。
    """

    def test_delete_block_and_call_come_before_comparisons(self):
        src = (
            "bool f(int a) {\n"
            "  if (a != 0) { return true; }\n"
            "  return a == 1;\n"
            "}\n"
            "void g() {\n"
            "  cleanup(dir);\n"
            "  if (bad) {\n"
            "    throw std::runtime_error(\"x\");\n"
            "  }\n"
            "}\n"
        )
        kinds = [m.kind.split()[0] for m in mutation_probe.find_cpp_mutations(src)]
        self.assertGreaterEqual(kinds.count("delete-block"), 1)
        self.assertGreaterEqual(kinds.count("delete-call"), 1)
        # 所有 delete-* 必须整体排在 cmp/negate 之前
        last_delete = max(i for i, k in enumerate(kinds) if k.startswith("delete-"))
        first_other = min(i for i, k in enumerate(kinds) if not k.startswith("delete-"))
        self.assertLess(last_delete, first_other, f"排序错误: {kinds}")

    def test_within_same_operator_file_order_is_preserved(self):
        """同算子内保持行号顺序（确定性 + 人读起来顺）。"""
        src = "void g() {\n  a();\n  b();\n  c();\n}\n"
        calls = [m for m in mutation_probe.find_cpp_mutations(src) if m.kind == "delete-call"]
        self.assertEqual([m.start_line for m in calls], sorted(m.start_line for m in calls))

    def test_sorting_does_not_drop_or_duplicate_candidates(self):
        src = (
            "bool f(int a) {\n"
            "  if (a != 0) { return true; }\n"
            "  cleanup(a);\n"
            "  return a >= 1;\n"
            "}\n"
        )
        ordered = mutation_probe.find_cpp_mutations(src)
        by_identity = [(m.start_line, m.kind, m.mutated) for m in ordered]
        self.assertEqual(len(by_identity), len(set(by_identity)))


class NinjaCommandParsing(unittest.TestCase):
    """runner 靠解析 `ninja -t commands <target>` 拿到目标自己的编译/归档/链接命令。"""

    def test_parses_compile_archive_and_link_edges(self):
        text = (
            "/usr/bin/g++ -O2 -o a.o -c /src/a.cpp\n"
            ": && /usr/bin/cmake -E rm -f libx.a && /usr/bin/ar qc libx.a a.o && :\n"
            ": && /usr/bin/g++ a.o -o tests/probe_target\n"
        )
        edges = mutation_probe.parse_ninja_edges(text)
        self.assertEqual([e.kind for e in edges], ["compile", "archive", "link"])

    def test_outputs_recovered_for_each_kind(self):
        text = (
            "/usr/bin/g++ -O2 -o apps/x/a.o -c /src/a.cpp\n"
            "/usr/bin/g++ apps/x/a.o -o tests/probe_target\n"
        )
        edges = mutation_probe.parse_ninja_edges(text)
        self.assertEqual(edges[0].outputs, ("apps/x/a.o",))
        self.assertEqual(edges[1].outputs, ("tests/probe_target",))

    def test_source_recovered_from_compile_edge(self):
        text = "/usr/bin/g++ -O2 -o a.o -c /src/a.cpp\n"
        edges = mutation_probe.parse_ninja_edges(text)
        self.assertEqual(edges[0].source, "/src/a.cpp")

    def test_rewrite_swaps_output_and_injects_include_prefix(self):
        """副本目录靠 `-I` 前置插入——改原文件是 #678 那次丢文件的根因，绝不重犯。"""
        text = "/usr/bin/g++ -I/source/include -o a.o -c /src/a.cpp\n"
        edge = mutation_probe.parse_ninja_edges(text)[0]
        argv = edge.rewritten(output={"a.o": "/shadow/a.o"},
                              include_prefix="/shadow/include")
        self.assertIn("/shadow/a.o", argv)
        self.assertNotIn("a.o", argv)
        # 前缀必须排在源码原有 -I 之前（否则 shadow 头不会被优先命中）
        self.assertLess(argv.index("-I/shadow/include"),
                        argv.index("-I/source/include"))

    def test_rewrite_replaces_object_input_in_link_edge(self):
        text = "/usr/bin/g++ a.o b.o -o tests/t\n"
        edge = mutation_probe.parse_ninja_edges(text)[0]
        argv = edge.rewritten(inputs={"a.o": "/shadow/a.o"}, output={"tests/t": "/shadow/t"})
        self.assertIn("/shadow/a.o", argv)
        self.assertIn("b.o", argv)          # 未被变异的对象保持原路径
        self.assertIn("/shadow/t", argv)


class NinjaDependencySelection(unittest.TestCase):
    """变异的是头文件时，只重编**该 target 内**受影响的 TU——不是全仓 66 个。"""

    DEPS = (
        "libs/a/CMakeFiles/liba.dir/x.cpp.o: #deps 3, deps mtime 1 (VALID)\n"
        "    /src/libs/a/x.cpp\n"
        "    /src/libs/a/include/a.h\n"
        "libs/a/CMakeFiles/liba.dir/y.cpp.o: #deps 2, deps mtime 1 (VALID)\n"
        "    /src/libs/a/y.cpp\n"
    )

    def test_objects_depending_on_header_are_selected(self):
        dep_map = mutation_probe.parse_ninja_deps(self.DEPS)
        affected = mutation_probe.affected_objects(
            dep_map, {"libs/a/CMakeFiles/liba.dir/x.cpp.o",
                      "libs/a/CMakeFiles/liba.dir/y.cpp.o"},
            mutated_files={"/src/libs/a/include/a.h"},
        )
        self.assertEqual(affected, {"libs/a/CMakeFiles/liba.dir/x.cpp.o"})

    def test_source_itself_counts_as_affected(self):
        dep_map = mutation_probe.parse_ninja_deps(self.DEPS)
        affected = mutation_probe.affected_objects(
            dep_map, {"libs/a/CMakeFiles/liba.dir/y.cpp.o"},
            mutated_files={"/src/libs/a/y.cpp"},
        )
        self.assertEqual(affected, {"libs/a/CMakeFiles/liba.dir/y.cpp.o"})

    def test_unknown_object_without_deps_is_not_silently_rebuilt(self):
        """deps 里没有条目的对象说明它不依赖被变异文件——不要把它算成受影响。"""
        dep_map = mutation_probe.parse_ninja_deps(self.DEPS)
        affected = mutation_probe.affected_objects(
            dep_map, {"libs/a/CMakeFiles/liba.dir/missing.cpp.o"},
            mutated_files={"/src/libs/a/include/a.h"},
        )
        self.assertEqual(affected, set())


class GtestFailureParsing(unittest.TestCase):
    """判「被哪个用例捕获」靠解析 gtest 输出——「被杀死」这个计数不足以定位判别力来源。"""

    def test_failed_case_names_are_reported(self):
        out = (
            "[==========] Running 25 tests from 1 test suite.\n"
            "[  FAILED  ] ConfigTest.GenerateDefaultCreatesMissingParentDirectory\n"
            "[==========] 25 tests from 1 test suite ran. (9 ms total)\n"
            "[  PASSED  ] 24 tests.\n"
            "[  FAILED  ] 1 test, listed below:\n"
            "[  FAILED  ] ConfigTest.GenerateDefaultCreatesMissingParentDirectory\n"
        )
        self.assertEqual(mutation_probe.parse_gtest_failures(out),
                         ["ConfigTest.GenerateDefaultCreatesMissingParentDirectory"])

    def test_duplicate_failed_lines_collapse(self):
        out = "[  FAILED  ] A.b\n[  FAILED  ] A.b\n"
        self.assertEqual(mutation_probe.parse_gtest_failures(out), ["A.b"])

    def test_green_output_yields_nothing(self):
        out = "[==========] 25 tests from 1 test suite ran. (9 ms total)\n[  PASSED  ] 25 tests.\n"
        self.assertEqual(mutation_probe.parse_gtest_failures(out), [])

    def test_skipped_case_is_not_a_catch(self):
        """GTEST_SKIP 的用例没跑，不构成「抓到了」——算成抓到会虚高判别力。"""
        out = "[  SKIPPED ] AtomicFileTest.SaveFailureWhenDeviceIsFull\n"
        self.assertEqual(mutation_probe.parse_gtest_failures(out), [])


class CppProbeArgs(unittest.TestCase):
    """参数校验：`--lang cpp` 缺 `--target` 必须是 exit 2 + 用法，不能静默跑空。"""

    def _run(self, argv: list[str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(REPO_ROOT / "scripts" / "mutation_probe.py"), *argv],
            capture_output=True, text=True, check=False, timeout=120,
        )

    def test_help_lists_cpp_options(self):
        result = self._run(["--help"])
        self.assertEqual(result.returncode, 0)
        for flag in ("--lang", "--target", "--build-dir"):
            self.assertIn(flag, result.stdout)

    def test_cpp_without_target_exits_2(self):
        result = self._run(["--lang", "cpp", "apps/sysmon/config.cpp"])
        self.assertEqual(result.returncode, 2)
        self.assertIn("--target", result.stderr)

    def test_js_without_test_still_exits_2(self):
        """JS 路径零回归：缺 `--test` 仍旧是参数错误（且先于环境检查报出）。"""
        result = self._run(["apps/webui/frontend/src/composables/orderReprice.ts"])
        self.assertEqual(result.returncode, 2)
        self.assertIn("--test", result.stderr)


class CppWorkdirIsInsideRepoCache(unittest.TestCase):
    """变异副本必须落在 `.cache/`（AGENTS §五：跨调用临时文件写仓内，`/tmp` 不跨调用）。"""

    def test_workdir_under_cache_mutation(self):
        work = mutation_probe.cpp_workdir(REPO_ROOT, "dzsysmon_config_test",
                                          REPO_ROOT / "apps/sysmon/config.cpp")
        self.assertTrue(str(work).startswith(str(REPO_ROOT / ".cache" / "mutation")))
        self.assertNotIn("/tmp", str(work))

    def test_workdir_is_stable_for_same_inputs(self):
        a = mutation_probe.cpp_workdir(REPO_ROOT, "t", REPO_ROOT / "a.cpp")
        b = mutation_probe.cpp_workdir(REPO_ROOT, "t", REPO_ROOT / "a.cpp")
        self.assertEqual(a, b)

    def test_workdir_distinct_across_targets(self):
        """同一源文件、不同 target 不能共用副本目录（对象/二进制会互相覆盖）。"""
        a = mutation_probe.cpp_workdir(REPO_ROOT, "t_one", REPO_ROOT / "a.cpp")
        b = mutation_probe.cpp_workdir(REPO_ROOT, "t_two", REPO_ROOT / "a.cpp")
        self.assertNotEqual(a, b)

    def test_cache_dir_is_gitignored(self):
        """AC5：副本目录必须被 `.gitignore` 覆盖，否则每次探测都污染 `git status`。

        这条钉的是「`.cache/` 整目录被忽略」这个前提——它是 AC4 那条断言能成立的基础
        （副本存在 + 工作区干净同时为真，只有 gitignore 覆盖才不矛盾）。
        """
        result = subprocess.run(
            ["git", "check-ignore", "-v", ".cache/mutation/some-target/hash/src/a.cpp"],
            cwd=REPO_ROOT, capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0,
                         f".cache/ 未被 gitignore 覆盖：{result.stdout}{result.stderr}")


class CompileCommandRewriting(unittest.TestCase):
    """shadow 编译命令的两处改写，各对应一个实测踩到的坑。"""

    def test_launcher_is_stripped_from_front(self):
        """`ccache g++ ...` → `g++ ...`：CCACHE_DIR 不持久，探针不替调用者猜缓存目录。

        不剥掉时实测报 `ccache: error: Read-only file system`（沙箱下 ~/.cache 只读），
        整个探测变成「候选全部跳过、0 个有效变异」——看起来像「没有可变异点」的假绿。
        """
        argv = mutation_probe._drop_compiler_launcher(["ccache", "/usr/bin/g++", "-O2", "-c", "a.cpp"])
        self.assertEqual(argv, ["/usr/bin/g++", "-O2", "-c", "a.cpp"])

    def test_launcher_strip_does_not_touch_arguments(self):
        """只在最前面连续剥；参数里的同名路径片段不动（`-I/opt/ccache`）。"""
        argv = mutation_probe._drop_compiler_launcher(["/usr/bin/g++", "-I/opt/ccache", "-c", "a.cpp"])
        self.assertIn("-I/opt/ccache", argv)

    def test_include_prefix_lands_before_compiler_options_not_before_launcher(self):
        """`-I` 必须插在**编译器选项区**最前，不能插到 launcher 后面。

        插到 `ccache` 后面实测报 `ccache: invalid option -- 'I'`——那不是变异的结果，
        是命令行构造错误，会让每个候选都「编译失败」。
        """
        text = "/usr/bin/ccache /usr/bin/g++ -O2 -I/source/include -o a.o -c /src/a.cpp\n"
        edge = mutation_probe.parse_ninja_edges(text)[0]
        argv = edge.rewritten(output={"a.o": "/shadow/a.o"}, include_prefix="/shadow/include")
        self.assertEqual(argv[0], "/usr/bin/ccache")
        self.assertEqual(argv[1], "/usr/bin/g++")
        self.assertIn("-I/shadow/include", argv)
        self.assertLess(argv.index("-I/shadow/include"), argv.index("-I/source/include"))

    def test_depfile_flags_are_stripped(self):
        """`-MD` / `-MF x` / `-Wl,--dependency-file=...` 会写回**构建树**，必须剥掉。

        变异只应产出 workdir 下的副本；写回构建树会让 ninja 的增量状态与「源码没改」
        的事实不一致（下次真实构建可能跳过重编）。
        """
        argv = mutation_probe._strip_depfile_flags(
            ["g++", "-MD", "-MT", "x.o", "-MF", "x.o.d", "-Wl,--dependency-file=link.d",
             "-o", "x.o", "-c", "x.cpp"])
        self.assertEqual(argv, ["g++", "-o", "x.o", "-c", "x.cpp"])


class ShadowLayoutSeparatesTuFromHeader(unittest.TestCase):
    """TU 变异替换编译输入；头变异只加 `-I` 前缀——混用会把头当 PCH 编译。

    实测：把头文件路径塞进 `-c` 后 gcc 产出一个 135 MB 的
    `GCC precompiled header`，链接报 `file not recognized: file format not recognized`，
    于是**每一个**候选都「编译失败」被跳过——探测静默失效。
    """

    def _context(self, tmp: Path, *, include_root: Path, tu_files: set[str]):
        build_dir = tmp / "build"
        build_dir.mkdir(parents=True, exist_ok=True)
        entries = [{"directory": str(build_dir), "command": "g++ -c x.cpp",
                    "file": f, "output": "x.o"} for f in tu_files]
        (build_dir / "compile_commands.json").write_text(json.dumps(entries), encoding="utf-8")
        edge = mutation_probe.NinjaEdge(
            raw="g++ -I" + str(include_root) + " -o a.o -c a.cpp",
            kind="compile", argv=("g++", "-I" + str(include_root), "-o", "a.o", "-c", "a.cpp"),
            cwd=build_dir, outputs=("a.o",), source="a.cpp",
        )
        return mutation_probe.CppContext(
            build_dir=build_dir, target="t", workdir=tmp / "work", edges=[edge],
            target_exe=tmp / "exe", test_working_dir=tmp, include_roots=(include_root,),
        )

    def test_translation_unit_replaces_compile_input(self):
        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            tu = tmp / "src" / "config.cpp"
            tu.parent.mkdir()
            tu.write_text("int f() { return 0; }\n", encoding="utf-8")
            ctx = self._context(tmp, include_root=tmp / "include", tu_files={str(tu)})
            _, prefix, replace_input = mutation_probe._shadow_layout(ctx, tu)
            self.assertIsNone(prefix)
            self.assertTrue(replace_input, "TU 变异必须替换编译输入，否则编的还是原文件")

    def test_header_only_injects_include_prefix(self):
        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            include_root = tmp / "include"
            header = include_root / "dztrader" / "io" / "atomic_file.h"
            header.parent.mkdir(parents=True)
            header.write_text("inline void f() {}\n", encoding="utf-8")
            ctx = self._context(tmp, include_root=include_root, tu_files=set())
            shadow, prefix, replace_input = mutation_probe._shadow_layout(ctx, header)
            self.assertIsNotNone(prefix, "头变异必须注入 -I 前缀才可能命中副本")
            self.assertFalse(replace_input,
                             "头变异**不能**替换编译输入——gcc 会把 .h 当 PCH 编译")
            self.assertTrue(str(shadow).endswith("dztrader/io/atomic_file.h"))


class CppExitCodes(unittest.TestCase):
    """C++ 分支的三类退出码（0 完成 / 2 参数或基线 / 3 环境不可用）。

    这些路径是审查最容易漏的：实现里 `return 3` 分散在四处（无 build dir、无 ninja/cmake、
    构建失败、构建图解析失败），任何一处写成 `return 0` 都会让「环境坏了」被读成
    「探测完成、0 个存活变异」——那是最危险的一种假绿。
    """

    def _run(self, argv: list[str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(REPO_ROOT / "scripts" / "mutation_probe.py"), *argv],
            capture_output=True, text=True, check=False, timeout=120,
        )

    def test_missing_build_dir_exits_3(self):
        result = self._run(["apps/sysmon/config.cpp", "--lang", "cpp", "--target", "t",
                            "--build-dir", ".cache/definitely-not-a-build-dir"])
        self.assertEqual(result.returncode, 3)
        self.assertIn("build dir not found", result.stderr)

    def test_missing_source_exits_2_before_any_build_check(self):
        """源文件不存在时先报 2：不该为一个不存在的输入去找构建树。"""
        result = self._run(["no/such/file.cpp", "--lang", "cpp", "--target", "t"])
        self.assertEqual(result.returncode, 2)
        self.assertIn("source not found", result.stderr)

    def test_find_build_dir_returns_none_for_bad_explicit_path(self):
        self.assertIsNone(mutation_probe.find_build_dir(".cache/definitely-not-a-build-dir"))

    def test_find_build_dir_rejects_explicit_file(self):
        """显式路径指向文件（不是目录）时同样返回 None，不静默降级为探测默认值。"""
        self.assertIsNone(mutation_probe.find_build_dir("scripts/mutation_probe.py"))


class WorktreeUntouchedAssertion(unittest.TestCase):
    """AC4 的断言函数本身要被钉住——它错了整条隔离保证就没有可观测形式。"""

    def test_clean_start_requires_empty_status_after(self):
        """AC4 的字面形态：开跑干净 → 跑完 `git status --porcelain` 必须为空。"""
        self.assertTrue(mutation_probe.worktree_untouched("", "", clean_at_start=True))
        self.assertFalse(mutation_probe.worktree_untouched(
            "", " M apps/sysmon/config.cpp\n", clean_at_start=True))
        # 连 untracked 出现也算（AC4 原文是「为空」，不是「已跟踪文件没变」）
        self.assertFalse(mutation_probe.worktree_untouched("", "?? new_file\n",
                                                           clean_at_start=True))

    def test_dirty_start_only_requires_no_new_change(self):
        """开跑前就脏（共享工作区 / WIP 改动）时判「无新增」，否则人会把断言关掉。"""
        self.assertTrue(mutation_probe.worktree_untouched(
            " M a.py\n", " M a.py\n", clean_at_start=False))
        self.assertFalse(mutation_probe.worktree_untouched(
            " M a.py\n", " M a.py\n M b.py\n", clean_at_start=False))

    def test_changed_snapshot_is_detected(self):
        self.assertFalse(mutation_probe.worktree_untouched(
            " M a.py\n", " M b.py\n", clean_at_start=False))


class GtestFailureParsingIsGranular(unittest.TestCase):
    """AC8 要的是「如实报告该变异只被 /dev/full 用例捕获」——粒度靠这个解析器。"""

    def test_only_the_device_full_case_is_reported(self):
        """两段检查都删时被 /dev/full 用例抓到，报告里必须**只有**它。

        实现在 `atomic_file_test.cpp` 的注释里已诚实说明「本用例只能证明 flush 后与
        close 后两段至少一段在工作」——探针要能复现这个粒度，而不是笼统报「被杀死」。
        """
        out = (
            "[==========] Running 3 tests from 1 test suite.\n"
            "[ RUN      ] AtomicFileTest.SaveFailureWhenTempPathBlocked\n"
            "[       OK ] AtomicFileTest.SaveFailureWhenTempPathBlocked (0 ms)\n"
            "[  FAILED  ] AtomicFileTest.SaveFailureWhenDeviceIsFull (1 ms)\n"
            "[==========] 3 tests from 1 test suite ran. (2 ms total)\n"
            "[  PASSED  ] 2 tests.\n"
        )
        self.assertEqual(mutation_probe.parse_gtest_failures(out),
                         ["AtomicFileTest.SaveFailureWhenDeviceIsFull"])


class ReportResultsNoEffectiveMutants(unittest.TestCase):
    """#1087：0 个有效变异不能打印「全部变异被杀死」假绿；正常路径措辞不变。"""

    def _report(self, **kwargs) -> str:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            mutation_probe.report_results(**kwargs)
        return out.getvalue()

    def test_zero_killed_and_no_survived_is_inconclusive(self):
        out = self._report(survived=[], killed=0, empty_survived_message=True)
        self.assertIn("== 结果：0 个有效变异，0 被杀死，0 存活 / 0 ==", out)
        self.assertIn("没有有效变异，本次不能判定测试判别力", out)
        self.assertNotIn("全部变异被杀死", out)
        self.assertNotIn("有判别力。", out)

    def test_zero_effective_also_inconclusive_when_flag_false(self):
        """C++ 侧传 `empty_survived_message=bool(killed)`；0 有效时同样不能给结论。"""
        out = self._report(survived=[], killed=0, empty_survived_message=False)
        self.assertIn("没有有效变异，本次不能判定测试判别力", out)
        self.assertNotIn("全部变异被杀死", out)

    def test_killed_positive_normal_path_keeps_discriminative_message(self):
        out = self._report(survived=[], killed=3, empty_survived_message=True)
        self.assertIn("== 结果：3 个有效变异，3 被杀死，0 存活 / 3 ==", out)
        self.assertIn("全部变异被杀死：这批测试对该模块的判定逻辑有判别力。", out)
        self.assertNotIn("没有有效变异", out)

    def test_survived_details_unchanged(self):
        out = self._report(
            survived=[("L7", "cmp >->>=", "if (a > b) {", "if (a >= b) {")],
            killed=2,
            empty_survived_message=True,
        )
        self.assertIn("存活变异（这些改动**没有**任何测试变红", out)
        self.assertIn("  L7 [cmp >->>=", out)
        self.assertIn("     原： if (a > b) {", out)
        self.assertIn("     改： if (a >= b) {", out)
        self.assertNotIn("全部变异被杀死", out)
        self.assertNotIn("没有有效变异", out)


class JsPreResultNoteDistinguishesCauses(unittest.TestCase):
    """#1087：校验器不可用 vs 全部候选被语法闸跳过，两种原因不能混用同一句。"""

    def test_unavailable_checker_keeps_original_warning(self):
        note = mutation_probe._js_pre_result_note(
            syntax_checked=0, syntax_unavailable=15, syntax_skipped=0)
        self.assertIsNotNone(note)
        self.assertIn("语法校验不可用（无 node 或缺 typescript）", note)
        self.assertIn("被杀死数可能虚高", note)

    def test_all_candidates_skipped_by_syntax_gate(self):
        note = mutation_probe._js_pre_result_note(
            syntax_checked=0, syntax_unavailable=0, syntax_skipped=15)
        self.assertIsNotNone(note)
        self.assertIn("语法闸", note)
        self.assertIn("不是纯 TS/JS 模块", note)
        self.assertNotIn("无 node 或缺 typescript", note)
        self.assertNotIn("语法校验不可用", note)
        self.assertNotIn("全部变异被杀死", note)

    def test_normal_and_partial_skip_have_no_note(self):
        self.assertIsNone(mutation_probe._js_pre_result_note(
            syntax_checked=15, syntax_unavailable=0, syntax_skipped=0))
        self.assertIsNone(mutation_probe._js_pre_result_note(
            syntax_checked=14, syntax_unavailable=0, syntax_skipped=1))

    def test_unavailable_takes_precedence_if_both_seen(self):
        note = mutation_probe._js_pre_result_note(
            syntax_checked=0, syntax_unavailable=1, syntax_skipped=1)
        self.assertIsNotNone(note)
        self.assertIn("语法校验不可用（无 node 或缺 typescript）", note)


class SfcSourcesAreRejected(unittest.TestCase):
    """#1087：SFC 必须在 node_modules/baseline 之前 exit 2，且不能给判别力假绿。"""

    def _run(self, argv: list[str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(REPO_ROOT / "scripts" / "mutation_probe.py"), *argv],
            capture_output=True, text=True, check=False, timeout=120,
        )

    def test_vue_file_rejected_before_baseline(self):
        result = self._run([
            "apps/webui/frontend/src/views/StrategyView.vue",
            "--test", "src/views/__tests__/StrategyView.spec.ts",
            "--baseline",
        ])
        self.assertEqual(result.returncode, 2, result.stderr)
        combined = result.stdout + result.stderr
        self.assertIn("Vue SFC not supported", combined)
        for forbidden in ("全部变异被杀死",
                          "语法校验不可用（无 node 或缺 typescript）",
                          "baseline:"):
            self.assertNotIn(forbidden, combined)

    def test_vue_rejected_before_node_modules_check(self):
        """SFC 检测先于 node_modules 检查：CI 的 --c-only 不装前端依赖，不能先报环境错。"""
        src = REPO_ROOT / "apps/webui/frontend/src/views/StrategyView.vue"
        args = argparse.Namespace(
            test="src/views/__tests__/StrategyView.spec.ts",
            max=15, baseline=True, per_test_timeout=180,
        )
        out, err = io.StringIO(), io.StringIO()
        original_fe = mutation_probe.FE_DIR
        mutation_probe.FE_DIR = REPO_ROOT / ".cache" / "no-such-frontend"
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = mutation_probe.run_js_probe(args, src)
        finally:
            mutation_probe.FE_DIR = original_fe
        self.assertEqual(code, 2)
        self.assertIn("Vue SFC not supported", err.getvalue())
        self.assertNotIn("node_modules", err.getvalue())
        self.assertNotIn("baseline:", out.getvalue())

    def test_sfc_suffixes_are_rejected(self):
        for name, label in (("StrategyView.vue", "Vue"), ("Page.svelte", "Svelte")):
            with self.subTest(name=name):
                reason = mutation_probe._sfc_unsupported_reason(
                    REPO_ROOT / name, "const x = 1\n")
                self.assertIsNotNone(reason)
                self.assertIn(f"{label} SFC not supported", reason)
                self.assertNotIn("全部变异被杀死", reason)
                self.assertNotIn("无 node 或缺 typescript", reason)

    def test_content_sniff_rejects_sfc_blocks_with_any_suffix(self):
        for block in ('<template>\n<div/>\n</template>\n',
                      '<script setup lang="ts">\nconst x = 1\n</script>\n',
                      '<style scoped>\n.a {}\n</style>\n'):
            with self.subTest(block=block.splitlines()[0]):
                for prefix in ("", "\ufeff", " \n\t"):
                    reason = mutation_probe._sfc_unsupported_reason(
                        REPO_ROOT / "Component.ts", prefix + block)
                    self.assertIsNotNone(reason)
                    self.assertIn("not supported by mutation_probe.py", reason)
                    self.assertNotIn("无 node 或缺 typescript", reason)

    def test_pure_modules_are_not_rejected(self):
        for name in ("logic.ts", "logic.js", "logic.tsx"):
            with self.subTest(name=name):
                self.assertIsNone(mutation_probe._sfc_unsupported_reason(
                    REPO_ROOT / name,
                    "export function f(x: boolean): boolean {\n  return !x\n}\n"))
        # SFC 字样出现在字符串里、不是文件开头，不算 SFC
        self.assertIsNone(mutation_probe._sfc_unsupported_reason(
            REPO_ROOT / "logic.ts", "export const tag = '<template>'\n"))

    def test_help_mentions_sfc_limit(self):
        result = self._run(["--help"])
        self.assertEqual(result.returncode, 0)
        self.assertIn("SFC", result.stdout)
        self.assertIn(".vue", result.stdout)


class JsZeroEffectiveMutants(unittest.TestCase):
    """#1087：JS 分支 0 有效变异的退出码与告警分流（不跑 vitest / node）。"""

    SOURCE = (
        "export function f(x: number): boolean {\n"
        "  if (x > 1) return true\n"
        "  return x !== 0\n"
        "}\n"
    )

    def _run_probe(self, *, verdict: bool | None, suite_green: bool):
        cache_root = REPO_ROOT / ".cache"
        cache_root.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=cache_root) as d:
            root = Path(d)
            (root / "node_modules").mkdir()
            (root / "dummy.spec.ts").write_text("", encoding="utf-8")
            src = root / "logic.ts"
            src.write_text(self.SOURCE, encoding="utf-8")
            args = argparse.Namespace(test="dummy.spec.ts", max=15, baseline=False,
                                      per_test_timeout=1)
            old_fe = mutation_probe.FE_DIR
            old_valid = mutation_probe._is_syntactically_valid
            old_suite = mutation_probe.run_suite
            mutation_probe.FE_DIR = root
            mutation_probe._is_syntactically_valid = lambda _source: verdict
            mutation_probe.run_suite = lambda _test_file, _timeout: suite_green
            out, err = io.StringIO(), io.StringIO()
            try:
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                    code = mutation_probe.run_js_probe(args, src)
            finally:
                mutation_probe.FE_DIR = old_fe
                mutation_probe._is_syntactically_valid = old_valid
                mutation_probe.run_suite = old_suite
            return code, out.getvalue(), err.getvalue(), src.read_text(encoding="utf-8")

    def test_all_skipped_by_syntax_gate_exits_2_with_no_conclusion(self):
        code, out, err, after = self._run_probe(verdict=False, suite_green=True)
        self.assertEqual(code, 2)
        self.assertIn("没有有效变异，本次不能判定测试判别力", out)
        self.assertNotIn("全部变异被杀死", out)
        self.assertNotIn("有判别力。", out)
        self.assertIn("语法闸", out)
        self.assertNotIn("无 node 或缺 typescript", out)
        self.assertIn("no valid mutants", err)
        self.assertEqual(after, self.SOURCE, "跳过路径不应留下被改写的源文件")

    def test_unavailable_checker_keeps_old_warning_and_exit_0(self):
        """校验器不可用但变异真的跑了：保留旧告警与 exit 0，不误报成无结论。"""
        code, out, err, after = self._run_probe(verdict=None, suite_green=True)
        self.assertEqual(code, 0)
        self.assertIn("语法校验不可用（无 node 或缺 typescript）", out)
        self.assertIn("被杀死数可能虚高", out)
        self.assertNotIn("没有有效变异", out)
        self.assertNotIn("no valid mutants", err)
        self.assertEqual(after, self.SOURCE, "还原守卫必须把源文件写回原文")


class FocusOptionParsing(unittest.TestCase):
    """#1191：`--lines` 与 `--changed-from` 的聚焦行段解析。"""

    def test_single_range_and_single_line(self):
        self.assertEqual(mutation_probe.parse_lines_option(["766-781"]), [(766, 781)])
        self.assertEqual(mutation_probe.parse_lines_option(["42"]), [(42, 42)])

    def test_comma_separated_and_repeated_values_are_unioned(self):
        self.assertEqual(
            mutation_probe.parse_lines_option(["10-20,30", " 18-25 ", "40 - 42"]),
            [(10, 25), (30, 30), (40, 42)],
        )

    def test_overlapping_and_adjacent_ranges_are_merged(self):
        self.assertEqual(mutation_probe.merge_ranges([(10, 20), (18, 25), (26, 30)]),
                         [(10, 30)])

    def test_invalid_specs_are_rejected(self):
        for spec in ("abc", "10-", "-10", "10-5", "0-3", "10-20,", "1-2-3"):
            with self.subTest(spec=spec), self.assertRaises(ValueError):
                mutation_probe.parse_lines_option([spec])

    def test_empty_option_returns_empty_list(self):
        self.assertEqual(mutation_probe.parse_lines_option(None), [])
        self.assertEqual(mutation_probe.parse_lines_option([]), [])


class ChangedFromDiffParsing(unittest.TestCase):
    """#1191：`--changed-from` 只从 `git diff -U0` 的 hunk 头取新文件行段。"""

    DIFF = (
        "diff --git a/x.cpp b/x.cpp\n"
        "--- a/x.cpp\n"
        "+++ b/x.cpp\n"
        "@@ -0,0 +1,3 @@\n"
        "+added one\n"
        "+added two\n"
        "+added three\n"
        "@@ -10,2 +10,3 @@\n"
        " context\n"
        "+added four\n"
        "@@ -20 +21 @@\n"
        "-old\n"
        "+new\n"
        "@@ -30,3 +30,0 @@\n"
        "-removed\n"
        "@@ -40,2 +41 @@\n"
        " context\n"
    )

    def test_extracts_new_file_ranges_and_ignores_deletions(self):
        self.assertEqual(
            mutation_probe.changed_line_ranges(self.DIFF),
            [(1, 3), (10, 12), (21, 21), (41, 41)],
        )

    def test_empty_diff_yields_no_ranges(self):
        self.assertEqual(mutation_probe.changed_line_ranges(""), [])
        self.assertEqual(
            mutation_probe.changed_line_ranges("diff --git a/x b/x\n--- a/x\n+++ b/x\n"),
            [],
        )

    def test_adjacent_hunks_are_merged(self):
        diff = "@@ -9,3 +9,4 @@\n@@ -12,0 +13,2 @@\n"
        self.assertEqual(mutation_probe.changed_line_ranges(diff), [(9, 14)])


class FocusCandidateFiltering(unittest.TestCase):
    """#1191：C++ 与 JS/TS 共用按行段相交过滤，且保持原有优先级顺序。"""

    JS_SOURCE = (
        "export function f(x: number): boolean {\n"
        "  if (x > 1) {\n"
        "    return true\n"
        "  }\n"
        "  return x === 2\n"
        "}\n"
    )
    CPP_SOURCE = (
        "bool f(int x) {\n"
        "  if (x > 1) {\n"
        "    return true;\n"
        "  }\n"
        "  return x != 0;\n"
        "}\n"
    )

    def test_js_candidates_are_filtered_by_line(self):
        mutations = mutation_probe.find_mutations(self.JS_SOURCE)
        focused = mutation_probe.focus_candidates(
            mutations, [(2, 2)], lambda m: (m.lineno, m.lineno))
        self.assertEqual([(m.lineno, m.kind) for m in focused], [(2, "cmp >->>=")])

    def test_cpp_candidates_keep_prioritized_order_within_focus(self):
        mutations = mutation_probe.find_cpp_mutations(self.CPP_SOURCE)
        focused = mutation_probe.focus_candidates(
            mutations, [(2, 3)], lambda m: (m.start_line, m.end_line))
        self.assertEqual([(m.start_line, m.kind) for m in focused],
                         [(2, "cmp >->>="), (3, "bool-flip")])

    def test_multi_line_candidate_intersects_when_any_line_overlaps(self):
        block = mutation_probe.RangeMutation(10, 12, "orig", "mut", "delete-block")
        span = lambda m: (m.start_line, m.end_line)  # noqa: E731
        self.assertEqual(mutation_probe.focus_candidates([block], [(12, 12)], span), [block])
        self.assertEqual(mutation_probe.focus_candidates([block], [(13, 20)], span), [])

    def test_no_focus_option_returns_all_candidates_in_order(self):
        mutations = mutation_probe.find_cpp_mutations(self.CPP_SOURCE)
        self.assertEqual(
            mutation_probe.focus_candidates(mutations, None,
                                            lambda m: (m.start_line, m.end_line)),
            mutations,
        )

    def test_default_candidate_plan_line_is_legacy_format(self):
        self.assertEqual(
            mutation_probe.candidate_plan_lines(
                total_candidates=252, focus_ranges=None, focused_count=252, will_try=15),
            ["  candidates: 252；will try: 15"],
        )

    def test_focused_candidate_plan_reports_range_and_counts(self):
        self.assertEqual(
            mutation_probe.candidate_plan_lines(
                total_candidates=252, focus_ranges=[(766, 781)],
                focused_count=2, will_try=2),
            [
                "  candidates: 252（全文件）；will try: 2（聚焦后）",
                "  focus: L766-781 candidates=2 will_try=2",
            ],
        )

    def test_focus_note_names_changed_from_ref(self):
        lines = mutation_probe.candidate_plan_lines(
            total_candidates=252, focus_ranges=[(766, 781), (800, 800)],
            focused_count=3, will_try=3, focus_note="--changed-from main")
        self.assertIn("  focus: L766-781,L800 candidates=3 will_try=3 (--changed-from main)",
                      lines)

    def test_focus_empty_message_matches_required_wording(self):
        self.assertIn("该范围无候选，不能据此判定测试判别力", mutation_probe.FOCUS_EMPTY_MESSAGE)
        self.assertIn("不是「全部被杀死」", mutation_probe.FOCUS_EMPTY_MESSAGE)


class ResolveFocusOptions(unittest.TestCase):
    """#1191：`--lines` 与 `--changed-from` 同时给出时取并集，未给时返回 None。"""

    def test_no_options_returns_none(self):
        self.assertEqual(
            mutation_probe.resolve_focus(None, None, REPO_ROOT / "x.ts"), (None, None))

    def test_lines_and_changed_from_are_unioned(self):
        original = mutation_probe.changed_ranges_from_git
        mutation_probe.changed_ranges_from_git = lambda ref, src: [(30, 40)]
        try:
            ranges, note = mutation_probe.resolve_focus(
                ["10-20", "18-25"], "HEAD~1", REPO_ROOT / "scripts" / "mutation_probe.py")
        finally:
            mutation_probe.changed_ranges_from_git = original
        self.assertEqual(ranges, [(10, 25), (30, 40)])
        self.assertEqual(note, "--changed-from HEAD~1")

    def test_changed_from_untracked_workspace_file_focuses_whole_file(self):
        """#1245：未跟踪新文件不在 git diff 里，整文件即改动范围（不再 0 候选）。"""
        cache_root = REPO_ROOT / ".cache"
        cache_root.mkdir(exist_ok=True)
        source = "export function f(x: number): boolean {\n  return x === 2\n}\n"
        with tempfile.TemporaryDirectory(dir=cache_root) as d:
            src = Path(d) / "new_untracked.ts"
            src.write_text(source, encoding="utf-8")
            ranges, note = mutation_probe.resolve_focus(None, "HEAD", src)
        self.assertEqual(ranges, [(1, 3)])
        self.assertEqual(note, "--changed-from HEAD")


class ChangedFromNewFile(unittest.TestCase):
    """#1245：源文件在 `<ref>` 中不存在（新建 / untracked）时整文件视为改动范围。"""

    SOURCE = (
        "export function f(x: number): boolean {\n"
        "  if (x > 1) {\n"
        "    return true\n"
        "  }\n"
        "  return x === 2\n"
        "}\n"
    )

    def setUp(self):
        # 干净 checkout 无 `.cache/`；显式建目录，不依赖兄弟用例残留（#1245 审查）。
        (REPO_ROOT / ".cache").mkdir(exist_ok=True)

    def _git(self, repo: Path, *args: str) -> str:
        result = subprocess.run(
            ["git", "-C", str(repo), *args],
            capture_output=True, text=True, check=True,
        )
        return result.stdout.strip()

    def _init_repo(self, repo: Path) -> str:
        self._git(repo, "init", "-q")
        self._git(repo, "config", "user.email", "test@example.com")
        self._git(repo, "config", "user.name", "Test")
        (repo / "base.ts").write_text(
            "export function base(x: number): boolean {\n"
            "  return x === 1\n"
            "}\n",
            encoding="utf-8",
        )
        self._git(repo, "add", "base.ts")
        self._git(repo, "-c", "commit.gpgsign=false", "commit", "-q", "-m", "base")
        return self._git(repo, "rev-parse", "HEAD")

    def _with_repo_root(self, repo: Path, fn):
        original_root = mutation_probe.REPO_ROOT
        mutation_probe.REPO_ROOT = repo
        try:
            return fn()
        finally:
            mutation_probe.REPO_ROOT = original_root

    def test_untracked_new_file_treats_whole_file_as_changed(self):
        with tempfile.TemporaryDirectory(dir=REPO_ROOT / ".cache") as d:
            repo = Path(d)
            base = self._init_repo(repo)
            src = repo / "new_untracked.ts"
            src.write_text(self.SOURCE, encoding="utf-8")
            ranges = self._with_repo_root(
                repo,
                lambda: mutation_probe.changed_ranges_from_git(base, src),
            )
            resolved = self._with_repo_root(
                repo,
                lambda: mutation_probe.resolve_focus(None, base, src),
            )
        self.assertEqual(ranges, [(1, 6)])
        self.assertEqual(resolved, ([(1, 6)], f"--changed-from {base}"))

    def test_tracked_new_file_uses_full_added_range(self):
        with tempfile.TemporaryDirectory(dir=REPO_ROOT / ".cache") as d:
            repo = Path(d)
            base = self._init_repo(repo)
            src = repo / "new_tracked.ts"
            src.write_text(self.SOURCE, encoding="utf-8")
            self._git(repo, "add", "new_tracked.ts")
            ranges = self._with_repo_root(
                repo,
                lambda: mutation_probe.changed_ranges_from_git(base, src),
            )
        self.assertEqual(ranges, [(1, 6)])

    def test_existing_tracked_file_keeps_diff_only_ranges(self):
        with tempfile.TemporaryDirectory(dir=REPO_ROOT / ".cache") as d:
            repo = Path(d)
            base = self._init_repo(repo)
            src = repo / "base.ts"
            src.write_text(
                "export function base(x: number): boolean {\n"
                "  return x !== 1\n"
                "}\n",
                encoding="utf-8",
            )
            ranges = self._with_repo_root(
                repo,
                lambda: mutation_probe.changed_ranges_from_git(base, src),
            )
        self.assertEqual(ranges, [(2, 2)])


class JsFocusProbeOutput(unittest.TestCase):
    """#1191：JS 分支聚焦输出、0 候选提示与默认输出不变（不跑 vitest）。"""

    SOURCE = (
        "export function f(x: number): boolean {\n"
        "  if (x > 1) {\n"
        "    return true\n"
        "  }\n"
        "  return x === 2\n"
        "}\n"
    )

    def _run_probe(self, *, focus_ranges, baseline: bool = False):
        cache_root = REPO_ROOT / ".cache"
        cache_root.mkdir(exist_ok=True)
        calls: list[tuple[str, int]] = []
        with tempfile.TemporaryDirectory(dir=cache_root) as d:
            root = Path(d)
            (root / "node_modules").mkdir()
            (root / "dummy.spec.ts").write_text("", encoding="utf-8")
            src = root / "logic.ts"
            src.write_text(self.SOURCE, encoding="utf-8")
            args = argparse.Namespace(
                test="dummy.spec.ts", max=15, baseline=baseline, per_test_timeout=1,
                focus_ranges=focus_ranges, focus_note=None,
            )
            old_fe = mutation_probe.FE_DIR
            old_valid = mutation_probe._is_syntactically_valid
            old_suite = mutation_probe.run_suite
            mutation_probe.FE_DIR = root
            mutation_probe._is_syntactically_valid = lambda _source: True

            def fake_suite(test_file: str, timeout: int) -> bool:
                calls.append((test_file, timeout))
                return True

            mutation_probe.run_suite = fake_suite
            out, err = io.StringIO(), io.StringIO()
            try:
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                    code = mutation_probe.run_js_probe(args, src)
            finally:
                mutation_probe.FE_DIR = old_fe
                mutation_probe._is_syntactically_valid = old_valid
                mutation_probe.run_suite = old_suite
            return code, out.getvalue(), err.getvalue(), src.read_text(encoding="utf-8"), calls

    def test_default_output_and_ordering_unchanged_without_focus(self):
        code, out, err, after, calls = self._run_probe(focus_ranges=None)
        self.assertEqual(code, 0, err)
        self.assertIn("  candidates: 5；will try: 5", out)
        self.assertNotIn("focus:", out)
        self.assertIn("  [1/5] L2 cmp >->>=", out)
        self.assertIn("  [2/5] L3 bool-flip", out)
        self.assertIn("  [3/5] L3 return-shortcircuit", out)
        self.assertIn("  [4/5] L5 cmp ===->!==", out)
        self.assertIn("  [5/5] L5 return-shortcircuit", out)
        self.assertEqual(len(calls), 5)
        self.assertEqual(after, self.SOURCE)

    def test_focused_run_reports_range_and_tries_only_in_range_candidate(self):
        code, out, err, after, calls = self._run_probe(focus_ranges=[(2, 2)])
        self.assertEqual(code, 0, err)
        self.assertIn("  candidates: 5（全文件）；will try: 1（聚焦后）", out)
        self.assertIn("  focus: L2 candidates=1 will_try=1", out)
        self.assertIn("  [1/1] L2 cmp >->>=", out)
        self.assertNotIn("  [1/5]", out)
        self.assertNotIn("L3 ", out)
        self.assertEqual(len(calls), 1)
        self.assertEqual(after, self.SOURCE)

    def test_whole_file_focus_keeps_all_candidates(self):
        """#1245：新建 untracked 文件的整文件行段进入聚焦后不再报 0 候选。"""
        code, out, err, after, calls = self._run_probe(focus_ranges=[(1, 6)])
        self.assertEqual(code, 0, err)
        self.assertIn("  focus: L1-6 candidates=5 will_try=5", out)
        self.assertNotIn("matched 0 of", err)
        self.assertEqual(len(calls), 5)
        self.assertEqual(after, self.SOURCE)

    def test_zero_candidates_in_focus_warns_before_baseline_and_exits_2(self):
        code, out, err, after, calls = self._run_probe(focus_ranges=[(7, 9)], baseline=True)
        self.assertEqual(code, 2)
        self.assertIn("  focus: L7-9 candidates=0 will_try=0", out)
        self.assertIn("该范围无候选，不能据此判定测试判别力", out)
        self.assertNotIn("全部变异被杀死", out)
        self.assertNotIn("没有有效变异", out)
        self.assertEqual(calls, [], "0 候选时不应跑 baseline / vitest")
        self.assertEqual(after, self.SOURCE)
        self.assertIn("no candidates", err)


class JsTestPathValidation(unittest.TestCase):
    """#1260：--test 路径在 baseline 前校验；仓根前缀与相对 frontend 的写法等价。"""

    SOURCE = (
        "export function f(x: number): boolean {\n"
        "  if (x > 1) return true\n"
        "  return x !== 0\n"
        "}\n"
    )

    def _run_probe(self, test_arg: str, *, baseline: bool = False,
                   create_test: bool = False):
        cache_root = REPO_ROOT / ".cache"
        cache_root.mkdir(exist_ok=True)
        calls: list[tuple[str, int]] = []
        with tempfile.TemporaryDirectory(dir=cache_root) as d:
            root = Path(d)
            (root / "node_modules").mkdir()
            src = root / "logic.ts"
            src.write_text(self.SOURCE, encoding="utf-8")
            if create_test:
                target = root / "src" / "foo.spec.ts"
                target.parent.mkdir(parents=True)
                target.write_text("export {}\n", encoding="utf-8")
            args = argparse.Namespace(
                test=test_arg, max=15, baseline=baseline, per_test_timeout=1,
                focus_ranges=None, focus_note=None,
            )
            old_fe = mutation_probe.FE_DIR
            old_valid = mutation_probe._is_syntactically_valid
            old_suite = mutation_probe.run_suite
            mutation_probe.FE_DIR = root
            mutation_probe._is_syntactically_valid = lambda _source: True

            def fake_suite(test_file: str, timeout: int) -> bool:
                calls.append((test_file, timeout))
                return True

            mutation_probe.run_suite = fake_suite
            out, err = io.StringIO(), io.StringIO()
            try:
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                    code = mutation_probe.run_js_probe(args, src)
            finally:
                mutation_probe.FE_DIR = old_fe
                mutation_probe._is_syntactically_valid = old_valid
                mutation_probe.run_suite = old_suite
            # 临时目录名每次不同，输出比对前统一遮掉，只比较行为。
            rel_root = root.relative_to(REPO_ROOT).as_posix()

            def masked(text: str) -> str:
                return text.replace(str(root), "<ROOT>").replace(rel_root, "<ROOT>")

            return (code, masked(out.getvalue()), masked(err.getvalue()),
                    src.read_text(encoding="utf-8"), calls)

    def test_missing_test_file_exits_2_before_baseline(self):
        code, out, err, after, calls = self._run_probe(
            "src/missing.spec.ts", baseline=True)
        self.assertEqual(code, 2)
        self.assertIn("--test", err)
        self.assertIn("relative to apps/webui/frontend", err)
        self.assertIn("apps/webui/frontend/src/missing.spec.ts", err)
        self.assertNotIn("baseline is red", out + err)
        self.assertNotIn("baseline:", out)
        self.assertEqual(calls, [], "测试文件不存在时不应跑 baseline / vitest")
        self.assertEqual(after, self.SOURCE)

    def test_root_prefixed_and_relative_paths_are_equivalent(self):
        runs = []
        for given in ("src/foo.spec.ts", "apps/webui/frontend/src/foo.spec.ts",
                      "src\\foo.spec.ts", "apps\\webui\\frontend\\src\\foo.spec.ts"):
            with self.subTest(given=given):
                code, out, err, after, calls = self._run_probe(
                    given, baseline=True, create_test=True)
                self.assertEqual(code, 0, err)
                self.assertIn("  test: apps/webui/frontend/src/foo.spec.ts", out)
                self.assertEqual(after, self.SOURCE)
                self.assertTrue(calls, "应跑 baseline 与变异轮")
                self.assertEqual({test_file for test_file, _ in calls},
                                 {"src/foo.spec.ts"})
                runs.append((code, out, err))
        self.assertTrue(runs)
        for run in runs[1:]:
            self.assertEqual(runs[0], run, "两种写法行为应完全一致")

    def test_root_prefixed_missing_reports_canonical_path(self):
        code, out, err, after, calls = self._run_probe(
            "apps/webui/frontend/src/missing.spec.ts", baseline=True)
        self.assertEqual(code, 2)
        self.assertIn("apps/webui/frontend/src/missing.spec.ts", err)
        self.assertIn("relative to apps/webui/frontend", err)
        self.assertNotIn("baseline is red", out + err)
        self.assertEqual(calls, [])
        self.assertEqual(after, self.SOURCE)

    def test_paths_outside_frontend_base_are_rejected_before_baseline(self):
        for bad in ("/etc/passwd", "../outside.spec.ts", "src/../../outside.spec.ts",
                    "C:/x.spec.ts", "C:\\x.spec.ts"):
            with self.subTest(path=bad):
                code, out, err, after, calls = self._run_probe(bad, baseline=True)
                self.assertEqual(code, 2)
                self.assertIn("--test", err)
                self.assertIn("relative to apps/webui/frontend", err)
                self.assertNotIn("baseline is red", out + err)
                self.assertEqual(calls, [])
                self.assertEqual(after, self.SOURCE)


class JsTestPathCli(unittest.TestCase):
    """#1260：CLI 传错 --test 时在 vitest 前 exit 2，不再误报 baseline red。"""

    def _run(self, argv: list[str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(REPO_ROOT / "scripts" / "mutation_probe.py"), *argv],
            capture_output=True, text=True, check=False, timeout=120,
        )

    def test_missing_test_path_exits_2_with_clear_error(self):
        result = self._run([
            "apps/webui/frontend/src/composables/orderReprice.ts",
            "--test",
            "apps/webui/frontend/src/composables/__tests__/no-such-1260.spec.ts",
            "--baseline",
        ])
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("--test", result.stderr)
        self.assertIn("relative to apps/webui/frontend", result.stderr)
        self.assertIn(
            "apps/webui/frontend/src/composables/__tests__/no-such-1260.spec.ts",
            result.stderr,
        )
        self.assertNotIn("baseline is red", result.stdout + result.stderr)
        self.assertNotIn("baseline:", result.stdout)
        self.assertNotIn("全部变异被杀死", result.stdout)

    def test_help_documents_test_path_base_and_prefix(self):
        result = self._run(["--help"])
        self.assertEqual(result.returncode, 0)
        # argparse 会按宽度折行，先合并空白再断言短语，避免断言受折行位置影响。
        help_text = " ".join(result.stdout.split())
        self.assertIn("相对 apps/webui/frontend", help_text)
        self.assertIn("apps/webui/frontend/ 前缀", help_text)


class FocusCliValidation(unittest.TestCase):
    """#1191：聚焦选项的参数错误先于环境检查报出，help 列出两个选项。"""

    def _run(self, argv: list[str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(REPO_ROOT / "scripts" / "mutation_probe.py"), *argv],
            capture_output=True, text=True, check=False, timeout=120,
        )

    def test_help_lists_focus_options(self):
        result = self._run(["--help"])
        self.assertEqual(result.returncode, 0)
        for flag in ("--lines", "--changed-from"):
            self.assertIn(flag, result.stdout)

    def test_invalid_lines_exits_2_before_environment_checks(self):
        result = self._run([
            "apps/webui/frontend/src/composables/orderReprice.ts",
            "--test", "dummy.spec.ts", "--lines", "17-12",
        ])
        self.assertEqual(result.returncode, 2)
        self.assertIn("--lines", result.stderr)
        self.assertNotIn("node_modules", result.stderr)

    def test_unresolvable_changed_from_ref_exits_2(self):
        result = self._run([
            "apps/webui/frontend/src/composables/orderReprice.ts",
            "--test", "dummy.spec.ts", "--changed-from", "refs/does-not-exist-1191",
        ])
        self.assertEqual(result.returncode, 2)
        self.assertIn("cannot resolve --changed-from", result.stderr)
        self.assertNotIn("node_modules", result.stderr)


@unittest.skipUnless(sys.platform == "linux", "C++ 分支 Linux-only")
class CppFocusZeroCandidates(unittest.TestCase):
    """#1191：C++ 分支聚焦范围内 0 候选时给出同一提示，不跑 build / 不出「全部被杀死」。"""

    def test_zero_candidates_in_focus_exits_2_with_hint(self):
        cache_root = REPO_ROOT / ".cache"
        cache_root.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=cache_root) as d:
            src = Path(d) / "focus_zero.cpp"
            src.write_text(
                "bool f(int x) {\n"
                "  if (x > 1) {\n"
                "    return true;\n"
                "  }\n"
                "  return x != 0;\n"
                "}\n",
                encoding="utf-8",
            )
            result = subprocess.run(
                [sys.executable, str(REPO_ROOT / "scripts" / "mutation_probe.py"),
                 str(src), "--lang", "cpp", "--target", "dummy_focus_target",
                 "--lines", "500-510"],
                capture_output=True, text=True, check=False, timeout=120,
            )
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("focus: L500-510 candidates=0 will_try=0", result.stdout)
        self.assertIn("该范围无候选，不能据此判定测试判别力", result.stdout)
        self.assertNotIn("全部变异被杀死", result.stdout)
        self.assertNotIn("没有有效变异", result.stdout)
        self.assertNotIn("build:", result.stdout)


if __name__ == "__main__":
    unittest.main()
