#!/usr/bin/env python3
"""test_check_frontend_import_deps.py — 前端 import direct dependency 检查器（#1414）

锁住 `scripts/check_frontend_import_deps.py` 的对外行为：

1. 声明在 `apps/webui/frontend/package.json` 四个字段（dependencies / devDependencies /
   optionalDependencies / peerDependencies）之一的包 → 通过（exit 0）；
2. 只经传递依赖提升、未声明的包（#1373 真实形状：只声明 `codemirror`，源码直接
   `import { EditorView } from '@codemirror/view'` 与 `@lezer/highlight`）→ 报
   `file:line` + 包名并非零退出；
3. 相对路径（`.`）、`@/` 别名、`node:` 内建、`/` 开头绝对资源、`#` 内部导入不报；
4. 按包名比对（含 `@scope/name` 根提取，子路径 `@scope/pkg/deep/path` 报 `@scope/pkg`，
   `echarts/core` 报 `echarts`）；动态 `import()`、`require()`、静态多行 import、
   `import type`、`export ... from`、副作用 `import '...'`、命名空间 `import * as` /
   `export * as`、模板 `${...}` 插值内的动态 import/require 均覆盖；字符串拼接实参
   （`import('a' + 'b')`）静态不可判定，跳过；
5. 注释 / 字符串 / 模板串 / 正则里的假 import 不误报；`.vue` 只扫 `<script>` 块，
   `<template>` 文本不扫，HTML 注释里的 `<template>` / `<style>` 字样不破坏块配对，
   多 `<script>` 块行号为文件绝对行号；
6. 环境错误（package.json 非法 / 缺 `src` / 缺 root / 依赖字段类型非法）→ exit 2；
7. 检查器自带 `--selftest` 可重复运行。

夹具在临时目录里建最小前端树（`apps/webui/frontend/package.json` + `src/`），进程级跑
真实脚本拿退出码与输出；不碰真实工作区、不联网。

反向验证（TDD 旧红 → 新绿）：本文件先于检查器落盘，首次运行因
`scripts/check_frontend_import_deps.py` 不存在而全红（子进程 rc=2 / 输出不匹配）；
实现后全绿。把 `package_name` 的 scoped 根提取改成整串、或删掉
`vue_script_code` 的仅 script 扫描，`test_..._scoped_subpath` / `test_vue_...` 立刻红。

跑法（被 preflight 的 check_ci_budget 里的 unittest discovery 自动执行）：
    python3 -m unittest discover -s scripts/tests -k check_frontend_import_deps
    python3 scripts/tests/test_check_frontend_import_deps.py -v

退出码：0=通过，1=有失败。
"""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
CHECKER = REPO_ROOT / "scripts" / "check_frontend_import_deps.py"
FRONTEND = "apps/webui/frontend"


def _run_checker(root: Path, *extra: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(CHECKER), "--root", str(root), *extra],
        capture_output=True,
        text=True,
    )


class FrontendImportDepsTest(unittest.TestCase):
    def _run_fixture(
        self,
        package_json: object,
        source_files: dict[str, str],
        *,
        include_package: bool = True,
        create_src: bool = True,
    ) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            frontend = root / FRONTEND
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
            for rel, content in source_files.items():
                path = frontend / "src" / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content, encoding="utf-8")
            return _run_checker(root)

    def test_declared_imports_pass_across_all_four_dependency_fields(self) -> None:
        package = {
            "name": "dztrader-ui",
            "dependencies": {"vue": "^3.5.0", "echarts": "^5.6.0"},
            "devDependencies": {
                "vitest": "^2.1.9",
                "@vue/test-utils": "^2.4.11",
                "@codemirror/legacy-modes": "^6.5.5",
            },
            "optionalDependencies": {"fsevents": "^2.3.0"},
            "peerDependencies": {"react": "^18.0.0"},
        }
        sources = {
            "main.ts": (
                "import { createApp } from 'vue'\n"
                "import { describe } from 'vitest'\n"
                "import { mount } from '@vue/test-utils'\n"
                "import { use } from 'echarts/core'\n"
                "import { toml } from '@codemirror/legacy-modes/mode/toml'\n"
                "import fsevents from 'fsevents'\n"
                "import React from 'react'\n"
            ),
        }
        result = self._run_fixture(package, sources)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertIn("0 undeclared", result.stdout)

    def test_undeclared_transitive_import_reports_file_line_and_package(self) -> None:
        """#1373 真实反例形状：只声明 codemirror，直接 import 传递提升的包必须红。"""
        package = {
            "dependencies": {
                "codemirror": "^6.0.2",
                "@codemirror/state": "^6.7.6",
            }
        }
        sources = {
            "composables/codeMirrorGithubTheme.ts": (
                "import { EditorView } from '@codemirror/view'\n"
                "import { EditorState } from '@codemirror/state'\n"
                "import { HighlightStyle } from '@lezer/highlight'\n"
            ),
        }
        result = self._run_fixture(package, sources)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn(
            f"{FRONTEND}/src/composables/codeMirrorGithubTheme.ts:1: "
            "undeclared frontend dependency '@codemirror/view'",
            result.stdout,
        )
        self.assertIn(
            f"{FRONTEND}/src/composables/codeMirrorGithubTheme.ts:3: "
            "undeclared frontend dependency '@lezer/highlight'",
            result.stdout,
        )
        self.assertNotIn("undeclared frontend dependency '@codemirror/state'", result.stdout)
        self.assertNotIn("undeclared frontend dependency 'codemirror'", result.stdout)
        self.assertIn("FAIL:", result.stdout)

    def test_fixed_1373_shape_passes(self) -> None:
        package = {
            "dependencies": {
                "codemirror": "^6.0.2",
                "@codemirror/view": "^6.44.3",
                "@codemirror/state": "^6.7.6",
                "@lezer/highlight": "^1.2.5",
            }
        }
        sources = {
            "composables/codeMirrorGithubTheme.ts": (
                "import { EditorView } from '@codemirror/view'\n"
                "import { EditorState } from '@codemirror/state'\n"
                "import { HighlightStyle } from '@lezer/highlight'\n"
            ),
        }
        result = self._run_fixture(package, sources)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)

    def test_relative_alias_node_and_absolute_specifiers_are_ignored(self) -> None:
        sources = {
            "main.ts": (
                "import './local'\n"
                "import '../up'\n"
                "import '@/components/Foo.vue'\n"
                "import { readFileSync } from 'node:fs'\n"
                "import logo from '/assets/logo.png'\n"
                "import '#internal'\n"
            ),
        }
        result = self._run_fixture({"dependencies": {}}, sources)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)

    def test_scoped_and_subpath_packages_compare_by_package_root(self) -> None:
        package = {
            "dependencies": {"echarts": "^5.6.0"},
            "devDependencies": {"@codemirror/legacy-modes": "^6.5.5"},
        }
        declared_sources = {
            "ok.ts": (
                "import { use } from 'echarts/core'\n"
                "import { toml } from '@codemirror/legacy-modes/mode/toml'\n"
            ),
        }
        declared = self._run_fixture(package, declared_sources)
        self.assertEqual(declared.returncode, 0, declared.stdout + declared.stderr)

        missing_sources = {"bad.ts": "import { x } from '@scope/pkg/deep/path'\n"}
        missing = self._run_fixture({"dependencies": {}}, missing_sources)
        self.assertEqual(missing.returncode, 1, missing.stdout + missing.stderr)
        self.assertIn(
            f"{FRONTEND}/src/bad.ts:1: undeclared frontend dependency '@scope/pkg'",
            missing.stdout,
        )
        self.assertNotIn("@scope/pkg/deep", missing.stdout)

    def test_dynamic_import_and_require_are_checked(self) -> None:
        sources = {
            "main.ts": (
                "const lazy = () => import('vue-router')\n"
                "const dyn = await import('@scope/missing/sub')\n"
                "const local = await import('./x')\n"
                "const req = require('left-pad')\n"
                "const dynamicArg = await import(name)\n"
                "const interp = `${await import('interp-pkg')}`\n"
                "const interpReq = `${require('interp-req')}`\n"
                "const concat = await import('a' + 'b')\n"
                "const concatReq = require('c' + 'd')\n"
            ),
        }
        package = {"dependencies": {"vue-router": "^4.4.0"}}
        result = self._run_fixture(package, sources)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn(
            f"{FRONTEND}/src/main.ts:2: undeclared frontend dependency '@scope/missing'",
            result.stdout,
        )
        self.assertIn(
            f"{FRONTEND}/src/main.ts:4: undeclared frontend dependency 'left-pad'",
            result.stdout,
        )
        self.assertIn(
            f"{FRONTEND}/src/main.ts:6: undeclared frontend dependency 'interp-pkg'",
            result.stdout,
        )
        self.assertIn(
            f"{FRONTEND}/src/main.ts:7: undeclared frontend dependency 'interp-req'",
            result.stdout,
        )
        self.assertNotIn("undeclared frontend dependency 'vue-router'", result.stdout)
        self.assertNotIn("undeclared frontend dependency 'name'", result.stdout)
        self.assertNotIn("undeclared frontend dependency 'a'", result.stdout)
        self.assertNotIn("undeclared frontend dependency 'c'", result.stdout)

    def test_side_effect_and_namespace_import_forms(self) -> None:
        sources = {
            "forms.ts": (
                "import 'side-effect-pkg'\n"
                "import * as ns from 'namespace-pkg'\n"
                "export * as re from 'export-ns-pkg'\n"
            ),
        }
        missing = self._run_fixture({"dependencies": {}}, sources)
        self.assertEqual(missing.returncode, 1, missing.stdout + missing.stderr)
        for line, package in (
            (1, "side-effect-pkg"),
            (2, "namespace-pkg"),
            (3, "export-ns-pkg"),
        ):
            self.assertIn(
                f"{FRONTEND}/src/forms.ts:{line}: "
                f"undeclared frontend dependency '{package}'",
                missing.stdout,
            )
        declared = self._run_fixture(
            {
                "dependencies": {
                    "side-effect-pkg": "^1.0.0",
                    "namespace-pkg": "^1.0.0",
                    "export-ns-pkg": "^1.0.0",
                }
            },
            sources,
        )
        self.assertEqual(declared.returncode, 0, declared.stdout + declared.stderr)

    def test_comments_strings_templates_and_regex_literals_do_not_false_positive(self) -> None:
        sources = {
            "fake.ts": (
                "// import x from 'commented-out'\n"
                "/* import y from 'blocked-out' */\n"
                "/** `POST .../files/move` 响应：200 `{\"from\",\"to\"}` */\n"
                "const s = \"import('string-fake')\"\n"
                "const t = `import z from 'template-fake'`\n"
                "const re = /(\"[^\"]*\")|('[^']*')/g\n"
                "import { ref } from 'vue'\n"
            ),
        }
        result = self._run_fixture({"dependencies": {"vue": "^3.5.0"}}, sources)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)

    def test_vue_scans_script_blocks_only_with_absolute_line_numbers(self) -> None:
        vue = (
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
        result = self._run_fixture({"dependencies": {}}, {"components/Foo.vue": vue})
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn(
            f"{FRONTEND}/src/components/Foo.vue:11: "
            "undeclared frontend dependency 'vue'",
            result.stdout,
        )
        self.assertNotIn("template-only", result.stdout)

    def test_vue_html_comments_do_not_drop_script_blocks(self) -> None:
        vue = (
            "<!-- <template #header> 说明：文本里也有 <style> 字样 -->\n"
            "<template>\n"
            "  <div>ok</div>\n"
            "</template>\n"
            "<script setup lang=\"ts\">\n"
            "import { ref } from 'vue'\n"
            "</script>\n"
        )
        result = self._run_fixture({"dependencies": {}}, {"components/Bad.vue": vue})
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn(
            f"{FRONTEND}/src/components/Bad.vue:6: "
            "undeclared frontend dependency 'vue'",
            result.stdout,
        )

    def test_multiline_type_and_reexport_specifiers(self) -> None:
        sources = {
            "imports.ts": (
                "import {\n"
                "  a,\n"
                "  b,\n"
                "} from 'multi-pkg'\n"
                "import type { T } from 'type-pkg'\n"
                "export { x } from 'reexport-pkg'\n"
                "export type { Y } from 'reexport-missing'\n"
                "export * from 'star-missing'\n"
                "export const onExport = 1\n"
            ),
        }
        result = self._run_fixture({"dependencies": {}}, sources)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        for line, package in (
            (4, "multi-pkg"),
            (5, "type-pkg"),
            (6, "reexport-pkg"),
            (7, "reexport-missing"),
            (8, "star-missing"),
        ):
            self.assertIn(
                f"{FRONTEND}/src/imports.ts:{line}: "
                f"undeclared frontend dependency '{package}'",
                result.stdout,
            )

    def test_js_mjs_tsx_extensions_are_scanned(self) -> None:
        prefix = f"{FRONTEND}/src/"
        sources = {
            "a.js": "import { x } from 'pkg-js'\n",
            "b.mjs": "import { y } from 'pkg-mjs'\n",
            "c.tsx": (
                "import { z } from 'pkg-tsx'\n"
                "export const C = () => <div>don't break</div>\n"
            ),
            "d.ts": "import { w } from 'pkg-ts'\n",
        }
        result = self._run_fixture({"dependencies": {}}, sources)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        for rel, package in (
            ("a.js", "pkg-js"),
            ("b.mjs", "pkg-mjs"),
            ("c.tsx", "pkg-tsx"),
            ("d.ts", "pkg-ts"),
        ):
            self.assertIn(
                f"{prefix}{rel}:1: undeclared frontend dependency '{package}'",
                result.stdout,
            )

    def test_malformed_or_missing_package_json_exits_2(self) -> None:
        cases: list[tuple[str, dict[str, object]]] = [
            ("invalid json", {"package_json": "{not json", "sources": {}}),
            ("missing package.json", {"include_package": False, "sources": {}}),
            ("missing src dir", {"create_src": False, "sources": {}}),
            (
                "dependencies not an object",
                {"package_json": {"dependencies": ["vue"]}, "sources": {}},
            ),
        ]
        for name, case in cases:
            with self.subTest(name=name):
                kwargs: dict[str, object] = {
                    "source_files": case.get("sources", {}),
                    "include_package": case.get("include_package", True),
                    "create_src": case.get("create_src", True),
                }
                result = self._run_fixture(
                    case.get("package_json", {}), **kwargs  # type: ignore[arg-type]
                )
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertIn("error:", result.stderr)

    def test_missing_root_exits_2(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / "does-not-exist"
            result = _run_checker(missing)
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("error:", result.stderr)

    def test_selftest_is_repeatable_and_green(self) -> None:
        result = subprocess.run(
            [sys.executable, str(CHECKER), "--selftest"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("selftest OK:", result.stdout)


if __name__ == "__main__":
    unittest.main()
