#!/usr/bin/env python3
"""test_retro_extract.py — `scripts/retro_extract.py` 的自掩码失败采集（#289 AC8）

为什么需要：`retro_extract.py` 原先只收集 `isError == true` 的工具结果，于是
`cmd; echo rc=$?` 这类「退出码被吞、宿主看不到错误」的实红进不了 digest（#284 实测 2 处）。
采集逻辑补上了，但它是**逐行正则**：模式写宽了会把 `read` / `grep` 出来的日志与源码当成
失败（digest 全是误报），写窄了又会漏掉真红。本文件锁三件事：

1. 哪些行算失败证据（`rc=1` 算，`rc=0` 不算，`FAILED`/`FAIL:`/行首 `error:` 算）；
2. 哪些工具算命令类（`bash` 算；`read` / `grep` 不算——它们的输出是**内容**）；
3. digest 里确实出现 `## masked failures` 小节且条目带命中模式。

跑法（被 preflight 的 unittest discovery 自动执行）：
    python3 -m unittest discover -s scripts/tests -k retro_extract
    python3 scripts/tests/test_retro_extract.py -v

退出码：0=通过，1=有失败。
"""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import retro_extract  # noqa: E402


class MaskedFailureLineTest(unittest.TestCase):
    """逐行判定：模式边界是实测出来的，别让「顺手放宽」把 digest 变成误报集。"""

    def test_swallowed_exit_code_is_caught(self) -> None:
        self.assertEqual(
            retro_extract.masked_failure_line("some output\nrc=1\n")[0], "rc!=0"
        )

    def test_rc_zero_is_not_a_failure(self) -> None:
        self.assertIsNone(retro_extract.masked_failure_line("done\nrc=0\n"))

    def test_failed_and_fail_prefixes(self) -> None:
        self.assertEqual(
            retro_extract.masked_failure_line("FAILED tests/x.py::test_a\n")[0], "FAILED"
        )
        self.assertEqual(retro_extract.masked_failure_line("FAIL: 2 checks\n")[0], "FAIL:")

    def test_tool_printed_error_line(self) -> None:
        self.assertEqual(retro_extract.masked_failure_line("  error: boom\n")[0], "error:")

    def test_clean_output_is_none(self) -> None:
        self.assertIsNone(retro_extract.masked_failure_line("all good\nmode=fast\n"))

    def test_error_word_inside_prose_is_not_a_line(self) -> None:
        # `error:` 只认行首（工具自己的报错行），散文里出现不算——否则每条 diff 都中招。
        self.assertIsNone(retro_extract.masked_failure_line("see error: in the log above\n"))

    def test_read_only_command_and_type_declaration_error_lines_are_not_failures(self) -> None:
        # #316 AC6：`sed -n` 读契约 payload 表打印的 `error: string | null` 是内容。
        self.assertIsNone(
            retro_extract.masked_failure_line("error: string | null\n", "sed -n '1,40p' docs/x.md")
        )
        # 前端 TS 表达式同理；类型声明形态与命令类型无关（空命令也不报）。
        self.assertIsNone(retro_extract.masked_failure_line("error: ok ? null : foo\n"))
        self.assertIsNone(
            retro_extract.masked_failure_line(
                "error: ok ? null : foo\n", "cat docs/frame_contracts/x.md"
            )
        )

    def test_real_command_failure_still_reported(self) -> None:
        # 反向：非只读命令的真报错仍然计入（不能把改善误报写成放宽全量）。
        self.assertEqual(
            retro_extract.masked_failure_line("error: boom\n", "./scripts/gate.sh build")[0],
            "error:",
        )
        self.assertEqual(
            retro_extract.masked_failure_line("rc=1\n", "./scripts/gate.sh test")[0], "rc!=0"
        )
        # 读日志的只读命令（cat log.txt）里 FAILED 仍报：管道吞掉退出码时实红靠它补捞；
        # 读源码/文档的只读命令里则不算（#676，见 test_content_read_of_source_and_docs_is_not_a_failure）。
        self.assertEqual(
            retro_extract.masked_failure_line("FAILED tests/x.py::test_a\n", "cat log.txt")[0],
            "FAILED",
        )

    def test_read_only_output_rc_is_not_a_failure(self) -> None:
        # #424 AC5：只读命令的 `rc=1` 是被引用的文本（#412 实测 `sed` 读到 preflight
        # 注释里的 `rc!=0`），与 `error:` 同理不计。
        self.assertIsNone(retro_extract.masked_failure_line("rc=1\n", "cat x"))
        self.assertIsNone(
            retro_extract.masked_failure_line("rc=3\n", "sed -n '1,40p' scripts/preflight.sh")
        )
        self.assertIsNone(
            retro_extract.masked_failure_line("rc=1\n", "sed -n '1,20p' scripts/preflight.sh")
        )

    def test_content_read_of_source_and_docs_is_not_a_failure(self) -> None:
        # #676（复盘 #656–#659）：读源码/文档读到的 FAILED / FAIL: 是内容，不是失败——
        # #657 digest 的两条（读到 check_docs_links.py 的 print(f"FAIL: ...")）、#659 的一条
        # （读到 retro-evidence.md 里的 FAILED）全是这种。日志目标仍照常计数（见上一条）。
        self.assertIsNone(
            retro_extract.masked_failure_line(
                'print(f"FAIL: {len(errors)} broken link(s)")\n',
                "sed -n '1248,1330p' scripts/check_docs_links.py",
            )
        )
        self.assertIsNone(
            retro_extract.masked_failure_line(
                "`FAILED` / `FAIL:` 仍照常计入。\n",
                "sed -n '128,140p' docs/agents/retro-evidence.md",
            )
        )
        # 读日志/CI artifact 时 FAILED 仍是补捞证据：这条口径不能放宽成「只读一律不看」。
        self.assertEqual(
            retro_extract.masked_failure_line(
                "[  FAILED  ] TimeTest.DurationArithmeticWrapsWithinDay (0 ms)\n",
                "cat .cache/ci/672/art/build/windows/LastTest.log",
            )[0],
            "FAILED",
        )
        self.assertEqual(
            retro_extract.masked_failure_line(
                "FAILED tests/x.py::test_a\n", "grep FAILED .cache/ci/672/last-test-log.txt"
            )[0],
            "FAILED",
        )

    def test_hand_poll_metric_counts_only_real_gh_calls(self) -> None:
        # #676：旧口径把 URL、引文、复盘分析命令都算成轮询（#656 报 19 实为 5，#659 报 1 实为 0）。
        self.assertEqual(
            retro_extract.hand_poll_kinds("cd repo && gh run list --branch main --limit 5"),
            ["gh run list"],
        )
        self.assertEqual(
            retro_extract.hand_poll_kinds("gh pr checks 672"), ["gh pr checks"]
        )
        self.assertEqual(
            retro_extract.hand_poll_kinds(
                "gh api repos/o/r/actions/runs/47771334860/jobs --jq '.[]'"
            ),
            ["gh api actions/runs"],
        )
        # URL / 引文 / description 里的字样不算。
        self.assertEqual(
            retro_extract.hand_poll_kinds(
                'echo "https://github.com/ockham001/dztrader/actions/runs/47771334860/job/1"'
            ),
            [],
        )
        self.assertEqual(
            retro_extract.hand_poll_kinds('grep -n "gh run view" AGENTS.md'), []
        )
        self.assertEqual(retro_extract.hand_poll_kinds("cat docs/agents/retro-evidence.md"), [])

    def test_selftest_command_is_not_a_failure(self) -> None:
        # #413 digest 3/3 条都是 `review_marker.py --selftest` 的预期拒绝输出。
        self.assertIsNone(
            retro_extract.masked_failure_line(
                "-> refuse -> rc=3\n", "python3 scripts/review_marker.py --selftest"
            )
        )
        self.assertIsNone(
            retro_extract.masked_failure_line(
                "FAILED injected case\n", "python3 scripts/check_docs_links.py --selftest"
            )
        )

    def test_selftest_output_line_prefix_is_ignored(self) -> None:
        # 自测 harness 自己的话（`selftest OK: ...` / `selftest failed: ...`）不是失败证据，
        # 与命令类型无关——命令可能是普通门禁调用。
        self.assertIsNone(
            retro_extract.masked_failure_line("selftest failed: rc=1\n", "./scripts/preflight.sh")
        )

    def test_expected_red_kind_annotation(self) -> None:
        # 反向验证用 `DZ_EXPECT_RED=1` 标注：条目保留、但打 expected 标记（#424 AC5）。
        self.assertEqual(
            retro_extract.expected_red_kind("DZ_EXPECT_RED=1 ./scripts/gate.sh test"),
            "expect-red",
        )
        self.assertEqual(
            retro_extract.expected_red_kind("python3 scripts/gate_status.py --selftest"),
            "selftest",
        )
        # 自测命令后面接一段无害片段（`echo rc=$?`）仍算预期红。
        self.assertEqual(
            retro_extract.expected_red_kind("python3 scripts/check_ledger.py --selftest; echo rc=$?"),
            "selftest",
        )
        # 纯只读命令没有自测段：不能因为「每段都只读」被误判成预期红。
        self.assertIsNone(retro_extract.expected_red_kind("cat log.txt; grep FAILED log.txt"))
        self.assertIsNone(retro_extract.expected_red_kind("./scripts/gate.sh test"))

    def test_selftest_exemption_is_per_segment_not_whole_command(self) -> None:
        # 审查 finding：整条命令只要出现 `--selftest` 就豁免，会把同一命令里真红的门禁段
        # 一起吞掉。判据必须是「每段都是自测调用或无害片段」。
        self.assertIsNone(
            retro_extract.expected_red_kind(
                "python3 scripts/review_marker.py --selftest && ./scripts/gate.sh test"
            )
        )
        self.assertEqual(
            retro_extract.masked_failure_line(
                "rc=2\n", "python3 scripts/review_marker.py --selftest && ./scripts/gate.sh test"
            )[0],
            "rc!=0",
        )


class SessionLogTestBase(unittest.TestCase):
    """把事件列表压成 `session.v4.jsonl.zstd` 的公共夹具（需要 zstd CLI）。"""

    _tmp_prefix = "dz_retro_extract_test_"

    def setUp(self) -> None:
        if shutil.which("zstd") is None:
            self.skipTest("zstd CLI not installed; the end-to-end digest test needs it")
        self.tmp = Path(tempfile.mkdtemp(prefix=self._tmp_prefix))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _write_session(self, events: list[dict]) -> Path:
        raw = self.tmp / "session.v4.jsonl"
        raw.write_text("\n".join(json.dumps(event) for event in events) + "\n", encoding="utf-8")
        packed = self.tmp / "session.v4.jsonl.zstd"
        subprocess.run(
            ["zstd", "-q", "-f", str(raw), "-o", str(packed)],
            check=True,
            capture_output=True,
        )
        return packed


class ExtractMaskedFailuresTest(SessionLogTestBase):
    """端到端：只有命令类工具的失败证据进 digest。"""

    @staticmethod
    def _call(call_id: str, name: str, command: str) -> dict:
        return {
            "type": "tool/call",
            "time": 1000,
            "data": {"name": name, "callId": call_id, "arguments": json.dumps({"command": command})},
        }

    @staticmethod
    def _result(call_id: str, text: str) -> dict:
        return {
            "type": "tool/result",
            "time": 1100,
            "data": {
                "message": {
                    "isError": False,
                    "toolCallId": call_id,
                    "content": [{"type": "text", "text": text}],
                }
            },
        }

    def test_bash_failure_captured_and_read_content_ignored(self) -> None:
        session = self._write_session(
            [
                {"type": "session", "data": {}},
                self._call("c1", "bash", "false; echo rc=$?"),
                self._result("c1", "noise\nrc=1\n"),
                self._call("c2", "read", "tests/x.cpp"),
                self._result("c2", "EXPECT_EQ(FAILED, actual);\n"),  # 源码内容，不是失败
            ]
        )
        digest = retro_extract.extract(session)
        self.assertIn("## masked failures", digest)
        masked = digest.split("## masked failures", 1)[1].split("\n## ", 1)[0]
        self.assertIn("rc=$?", masked)
        self.assertIn("match=rc!=0", masked)
        # `read` 输出里的 FAILED 不能进 digest（工具类型过滤）。
        self.assertNotIn("tests/x.cpp", masked)

    def test_is_error_results_are_not_double_counted(self) -> None:
        events = [
            {"type": "session", "data": {}},
            self._call("c1", "bash", "exit 2"),
            {
                "type": "tool/result",
                "time": 1100,
                "data": {
                    "message": {
                        "isError": True,
                        "toolCallId": "c1",
                        "content": [{"type": "text", "text": "rc=2\n"}],
                    }
                },
            },
        ]
        digest = retro_extract.extract(self._write_session(events))
        masked = digest.split("## masked failures", 1)[1].split("\n## ", 1)[0]
        self.assertNotIn("match=rc!=0", masked)

    def test_read_only_command_content_is_not_masked_failure(self) -> None:
        # #316 AC6 / #424 AC5 端到端：`cat` 读契约里的 payload 表，输出含
        # `error: ok ? null : foo` 与 `rc=1`——命令本身成功，那两行都是被引用的内容，
        # digest 的 masked 小节不能收它们；同一次会话里真命令的非零退出码仍要报。
        session = self._write_session(
            [
                {"type": "session", "data": {}},
                self._call("c1", "bash", "cat docs/frame_contracts/x.md"),
                self._result("c1", "ok: string\nnot-ok:\nerror: ok ? null : foo\n"),
                self._call("c2", "bash", "cat docs/frame_contracts/x.md; echo rc=$?"),
                self._result("c2", "rc=1\n"),  # 只读文本里的 rc：不计（#424 AC5）
                self._call("c3", "bash", "./scripts/gate.sh test; echo rc=$?"),
                self._result("c3", "rc=1\n"),  # 真命令的非零退出码：仍要报
            ]
        )
        digest = retro_extract.extract(session)
        masked = digest.split("## masked failures", 1)[1].split("\n## ", 1)[0]
        self.assertIn("./scripts/gate.sh test", masked)
        self.assertIn("match=rc!=0", masked)
        self.assertNotIn("cat docs/frame_contracts/x.md", masked)
        self.assertNotIn("match=error:", masked)
        self.assertNotIn("error: ok ? null : foo", masked)

    def test_selftest_and_expected_red_are_marked_not_misdelivered(self) -> None:
        # #424 AC5 端到端：`--selftest` 的预期拒绝不进 masked 小节；`DZ_EXPECT_RED=1`
        # 的反向验证保留但标 expected，剩下的才是交付面实红。
        session = self._write_session(
            [
                {"type": "session", "data": {}},
                self._call("c1", "bash", "python3 scripts/review_marker.py --selftest"),
                self._result("c1", "-> refuse -> rc=3\n"),
                self._call("c2", "bash", "DZ_EXPECT_RED=1 ./scripts/gate.sh test"),
                self._result("c2", "FAILED old_code_test\n"),
                self._call("c3", "bash", "./scripts/gate.sh test"),
                self._result("c3", "FAILED new_code_test\n"),
            ]
        )
        masked = retro_extract.extract(session).split("## masked failures", 1)[1].split("\n## ", 1)[0]
        self.assertNotIn("review_marker.py", masked)
        self.assertEqual(masked.count("expected=expect-red"), 1)
        self.assertIn("DZ_EXPECT_RED=1 ./scripts/gate.sh test", masked)
        self.assertIn("FAILED new_code_test", masked)

    def test_hand_written_ci_polling_is_counted_against_wait_ci(self) -> None:
        # #618：「等 CI 只允许 wait-ci.sh」需要可量化指标。手写轮询形态按查询端点计
        # （`actions/runs` / `gh run view` / `gh run list` / `gh pr checks`），与 wait-ci
        # 次数并排打印，比值就是下一轮复盘的判据。
        session = self._write_session(
            [
                {"type": "session", "data": {}},
                self._call("c1", "bash", "gh api repos/o/r/actions/runs/1/jobs"),
                self._result("c1", "jobs\n"),
                self._call("c2", "bash", "gh api repos/o/r/actions/runs/1/jobs; sleep 20"),
                self._result("c2", "jobs\n"),
                self._call("c3", "bash", "gh pr checks 42"),
                self._result("c3", "checks\n"),
                self._call("c4", "bash", "gh run view 47445374181 --json status"),
                self._result("c4", "success\n"),
                self._call("c5", "bash", "./scripts/wait-ci.sh --pr 619 --status"),
                self._result("c5", "wait-ci: PR #619 checks all pass\n"),
            ]
        )
        digest = retro_extract.extract(session)
        self.assertIn(
            "- hand-written CI polling: 4 (wait-ci calls: 1)",
            digest,
            digest,
        )


def _event(kind: str, time_ms: int, **data) -> dict:
    return {"type": kind, "time": time_ms, "data": data}


def _tool_call(call_id: str, name: str, time_ms: int, turn: int, arguments: dict | None = None) -> dict:
    return _event(
        "tool/call",
        time_ms,
        name=name,
        callId=call_id,
        turn=turn,
        arguments=json.dumps(arguments or {}),
    )


def _tool_result(call_id: str, time_ms: int, turn: int) -> dict:
    """构造 tool/result 事件；`turn` 不写进事件体（真实日志的 result 也没有 turn 字段）。

    保留该参数是为了与 `_tool_call(...)` 签名对称：调用点四处都写 `turn`，删掉会让
    每个用例去记「这两个 helper 参数不同」，而它恰好也是真实日志的形状（turn 只标在 call 上）。
    实现侧靠 callId 配对拿到 turn，因此这里多一个参数不进事件体。
    """
    del turn  # 形状说明见上：result 事件没有 turn 字段
    return _event("tool/result", time_ms, message={"toolCallId": call_id, "content": []})


def _assistant(turn: int, step: int, time_ms: int) -> dict:
    return _event("assistant/message", time_ms, turn=turn, step=step, message={"content": []})


class DigestHeaderSessionFieldsTest(SessionLogTestBase):
    """digest 头部自描述：子代理会话输出 label / parentSession，主会话保持原输出（#1250）。"""

    _tmp_prefix = "dz_retro_header_"

    def test_subagent_header_carries_label_and_parent_session(self) -> None:
        packed = self._write_session(
            [
                {
                    "type": "session",
                    "id": "3409c06b-593f-4423-acf7-c473e7be650c",
                    "cwd": "/data/projects/dztrader",
                    "parentSession": "session-8f4b2ccd-d67b-40de-93fe-6c344c2ad179",
                    "origin": "subagent",
                    "delegationDepth": 1,
                },
                {
                    "type": "subagent/descriptor",
                    "time": 1,
                    "data": {
                        "version": 3,
                        "mode": "continuable",
                        "provider": "spawn",
                        "label": "实现 #1245 脚本修复",
                    },
                },
            ]
        )
        header = retro_extract.extract(packed).split("\n## ", 1)[0]
        self.assertIn("- label: 实现 #1245 脚本修复", header)
        self.assertIn("- parentSession: session-8f4b2ccd-d67b-40de-93fe-6c344c2ad179", header)

    def test_parent_session_without_descriptor_prints_only_parent_session(self) -> None:
        # origin=side 的侧会话：session- 前缀、带 parentSession、无 descriptor（实测存在）。
        packed = self._write_session(
            [
                {
                    "type": "session",
                    "id": "session-3781b608-c5e9-42ab-8515-c61fc97e001a",
                    "parentSession": "session-7a601934-7fb2-40bc-926b-764465231b60",
                    "origin": "side",
                    "delegationDepth": 0,
                }
            ]
        )
        header = retro_extract.extract(packed).split("\n## ", 1)[0]
        self.assertIn("- parentSession: session-7a601934-7fb2-40bc-926b-764465231b60", header)
        self.assertNotIn("- label:", header)

    def test_empty_or_non_string_label_is_omitted(self) -> None:
        for label in ("", None, 7):
            with self.subTest(label=label):
                packed = self._write_session(
                    [
                        {
                            "type": "session",
                            "id": "3409c06b-593f-4423-acf7-c473e7be650c",
                            "parentSession": "session-8f4b2ccd-d67b-40de-93fe-6c344c2ad179",
                            "origin": "subagent",
                            "delegationDepth": 1,
                        },
                        {
                            "type": "subagent/descriptor",
                            "time": 1,
                            "data": {"label": label},
                        },
                    ]
                )
                header = retro_extract.extract(packed).split("\n## ", 1)[0]
                self.assertIn("- parentSession: session-8f4b2ccd-d67b-40de-93fe-6c344c2ad179", header)
                self.assertNotIn("- label:", header)

    def test_main_session_header_keeps_existing_output(self) -> None:
        packed = self._write_session(
            [
                {
                    "type": "session",
                    "id": "session-8f4b2ccd-d67b-40de-93fe-6c344c2ad179",
                    "cwd": "/data/projects/dztrader",
                    "parentSession": None,
                    "origin": None,
                    "delegationDepth": 0,
                }
            ]
        )
        header = retro_extract.extract(packed).split("\n## ", 1)[0]
        self.assertEqual(
            header,
            f"# retro digest: {self.tmp.name}\n\n"
            "- events=1 tool_calls=0 human_msgs=0 turns=0 approvals=0 llm_retry=0\n"
            "- tools: {}\n"
            "- command patterns: {}\n"
            "- hand-written CI polling: 0 (wait-ci calls: 0)\n"
            "- retries: {}\n",
        )


class DecomposeTest(unittest.TestCase):
    """`--decompose` 的三态：单 turn / 多 turn 含轮间 idle / 含 ask 阻塞（#309 AC9）。

    口径锁死 `turn_wall = model_gen + tool_exec + idle`。ask 与等待型工具**是
    tool_exec 的子集**：它们只单列，绝不再加进守恒等式——实现若把它们重复计入总墙钟，
    下面的守恒断言立刻红。
    """

    @staticmethod
    def _decompose(events: list[dict]) -> list[str]:
        return retro_extract.decompose_section(events)

    @staticmethod
    def _turn_line(lines: list[str], turn: int) -> str:
        for line in lines:
            if line.startswith(f"- turn {turn}:"):
                return line
        raise AssertionError(f"turn {turn} missing from decompose output: {lines}")

    def test_single_turn_splits_model_and_tool(self) -> None:
        events = [
            _event("turn/start", 0, turn=1),
            _event("step/start", 0, turn=1, step=1),
            _assistant(1, 1, 2000),  # 2s 模型生成
            _tool_call("c1", "bash", 2000, 1),  # 2s → 4s 工具执行
            _tool_result("c1", 4000, 1),
            _event("step/end", 4000, turn=1, step=1),
            _event("turn/end", 6000, turn=1),
            {"type": "session", "data": {}},
        ]
        lines = self._decompose(events)
        turn1 = self._turn_line(lines, 1)
        self.assertIn("wall=6s", turn1)
        self.assertIn("model=2s(33%)", turn1)
        self.assertIn("tool=2s(33%)", turn1)
        self.assertIn("idle=2s(33%)", turn1)
        self.assertTrue(any("closed_turns=1" in line and "wall=6s" in line for line in lines))

    def test_idle_between_turns_is_not_charged_to_either_turn(self) -> None:
        # turn1 结束后到 turn2 开始前有 5s 轮间空档（人读结果/等待），不该进任何 turn。
        events = [
            _event("turn/start", 0, turn=1),
            _event("step/start", 0, turn=1, step=1),
            _assistant(1, 1, 1000),
            _event("step/end", 1000, turn=1, step=1),
            _event("turn/end", 2000, turn=1),
            _event("turn/start", 7000, turn=2),
            _event("step/start", 7000, turn=2, step=1),
            _assistant(2, 1, 9000),
            _event("step/end", 9000, turn=2, step=1),
            _event("turn/end", 10000, turn=2),
        ]
        lines = self._decompose(events)
        turn1 = self._turn_line(lines, 1)
        turn2 = self._turn_line(lines, 2)
        self.assertIn("wall=2s", turn1)
        self.assertIn("model=1s(50%)", turn1)
        self.assertIn("wall=3s", turn2)
        self.assertIn("model=2s(67%)", turn2)
        self.assertTrue(any("closed_turns=2" in line and "wall=5s" in line for line in lines))

    def test_ask_block_is_a_subset_not_added_to_tool_wall(self) -> None:
        events = [
            _event("turn/start", 0, turn=1),
            _event("step/start", 0, turn=1, step=1),
            _assistant(1, 1, 1000),  # 1s 模型生成
            _tool_call("c1", "ask_user_question", 1000, 1, {"question": "merge?"}),
            _tool_result("c1", 9000, 1),  # 8s 人工应答 = ask 阻塞，已在工具区间内
            _tool_call("c2", "bash", 9000, 1),
            _tool_result("c2", 10000, 1),  # 1s 工具执行
            _event("step/end", 10000, turn=1, step=1),
            _event("turn/end", 12000, turn=1),
        ]
        lines = self._decompose(events)
        turn1 = self._turn_line(lines, 1)
        # tool_exec 是 1s–10s 的区间并集 = 9s（含 ask）；ask 只单列 8s，绝不再加。
        self.assertIn("wall=12s", turn1)
        self.assertIn("model=1s(8%)", turn1)
        self.assertIn("tool=9s(75%)", turn1)
        self.assertIn("idle=2s(17%)", turn1)
        self.assertIn("ask=8s", turn1)
        ask_section = "\n".join(lines).split("## ask blocks", 1)[1]
        self.assertIn("ask_user_question: calls=1 total=8s", ask_section)
        # 守恒：若实现把 ask 也加进 tool，turn 行里的 tool 会变成 17s 之类的错值。
        self.assertNotIn("tool=17s", turn1)

    def test_wait_type_tool_listed_with_calls_and_total(self) -> None:
        events = [
            _event("turn/start", 0, turn=1),
            _event("step/start", 0, turn=1, step=1),
            _assistant(1, 1, 1000),
            _tool_call("c1", "job_output", 1000, 1, {"job_id": "j1", "wait": True}),
            _tool_result("c1", 7000, 1),
            _tool_call("c2", "job_output", 7000, 1, {"job_id": "j2", "wait": False}),
            _tool_result("c2", 8000, 1),  # wait=false 是即时取结果，不算等待型
            _tool_call("c3", "wait_agent", 8000, 1, {}),
            _tool_result("c3", 10000, 1),
            _event("step/end", 10000, turn=1, step=1),
            _event("turn/end", 11000, turn=1),
        ]
        lines = self._decompose(events)
        wait_section = "\n".join(lines).split("## wait-type tools", 1)[1].split("\n## ", 1)[0]
        self.assertIn("job_output: calls=1 total=6s", wait_section)
        self.assertIn("wait_agent: calls=1 total=2s", wait_section)
        self.assertIn("total: calls=2 total=8s", wait_section)
        self.assertNotIn("calls=3", wait_section)

    def test_parallel_calls_are_counted_once(self) -> None:
        # 两个 bash 同时跑 2s：区间并集 2s，不是相加的 4s。
        events = [
            _event("turn/start", 0, turn=1),
            _event("step/start", 0, turn=1, step=1),
            _assistant(1, 1, 1000),
            _tool_call("c1", "bash", 1000, 1),
            _tool_call("c2", "bash", 1000, 1),
            _tool_result("c1", 3000, 1),
            _tool_result("c2", 3000, 1),
            _event("step/end", 3000, turn=1, step=1),
            _event("turn/end", 4000, turn=1),
        ]
        turn1 = self._turn_line(self._decompose(events), 1)
        self.assertIn("tool=2s(50%)", turn1)

    def test_open_turn_is_listed_but_not_summed(self) -> None:
        events = [
            _event("turn/start", 0, turn=1),
            _event("step/start", 0, turn=1, step=1),
            _assistant(1, 1, 1000),
            _event("step/end", 1000, turn=1, step=1),
            _event("turn/end", 2000, turn=1),
            _event("turn/start", 3000, turn=2),  # 当前会话尾部：没有 turn/end
            _event("step/start", 3000, turn=2, step=1),
            _assistant(2, 1, 4000),
        ]
        lines = self._decompose(events)
        session_line = next(line for line in lines if "closed_turns" in line)
        self.assertIn("closed_turns=1", session_line)
        self.assertIn("open_turns=1", session_line)
        self.assertIn("wall=2s", session_line)  # 只合计已闭合的 turn 1
        open_line = self._turn_line(lines, 2)
        self.assertIn("open turn", open_line)
        self.assertIn("model=1s", open_line)

    def test_duplicate_results_do_not_inflate_tool_time(self) -> None:
        # 真实会话里同一 callId 会出现多条 result（重投/重放）。取最后一条会把区间拉到
        # 会话尾部——#297 实测把「工具执行 40.3 min」虚报成 106 min。只认第一条 result。
        events = [
            _event("turn/start", 0, turn=1),
            _event("step/start", 0, turn=1, step=1),
            _assistant(1, 1, 1000),
            _tool_call("c1", "bash", 1000, 1),
            _tool_result("c1", 2000, 1),  # 真结果：1s
            _tool_result("c1", 60000, 1),  # 重投：若取这条，tool 会变成 59s
            _event("step/end", 2000, turn=1, step=1),
            _event("turn/end", 3000, turn=1),
        ]
        turn1 = self._turn_line(self._decompose(events), 1)
        self.assertIn("tool=1s(33%)", turn1)
        self.assertNotIn("tool=59s", turn1)

    def test_decompose_flag_appends_section_without_touching_default_output(self) -> None:
        if shutil.which("zstd") is None:
            self.skipTest("zstd CLI not installed; the end-to-end digest test needs it")
        events = [
            {"type": "session", "data": {}},
            _event("turn/start", 0, turn=1),
            _event("step/start", 0, turn=1, step=1),
            _assistant(1, 1, 2000),
            _tool_call("c1", "bash", 2000, 1),
            _tool_result("c1", 4000, 1),
            _event("step/end", 4000, turn=1, step=1),
            _event("turn/end", 6000, turn=1),
        ]
        tmp = Path(tempfile.mkdtemp(prefix="dz_retro_decompose_"))
        try:
            raw = tmp / "session.v4.jsonl"
            raw.write_text("\n".join(json.dumps(e) for e in events) + "\n", encoding="utf-8")
            packed = tmp / "session.v4.jsonl.zstd"
            subprocess.run(
                ["zstd", "-q", "-f", str(raw), "-o", str(packed)], check=True, capture_output=True
            )
            plain = retro_extract.extract(packed)
            decomposed = retro_extract.extract(packed, decompose=True)
            # 默认输出一字不改；--decompose 是纯追加。
            self.assertTrue(decomposed.startswith(plain))
            self.assertNotIn("## decompose", plain)
            self.assertIn("## decompose (turn wall clock)", decomposed)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
