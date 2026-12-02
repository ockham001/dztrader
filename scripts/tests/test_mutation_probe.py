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

import sys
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


class NoCandidatesIsDetectable(unittest.TestCase):
    def test_blank_and_types_only_yields_no_mutations(self):
        """纯类型文件选不出变异——调用方据此报错而不是静默跑 0 个。"""
        src = "export type A = 'x' | 'y'\nexport interface B {\n  v: number\n}\n"
        self.assertEqual(mutation_probe.find_mutations(src), [])


if __name__ == "__main__":
    unittest.main()
