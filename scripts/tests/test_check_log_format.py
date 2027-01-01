#!/usr/bin/env python3
"""test_check_log_format.py — `scripts/check_log_format.py` 的调用形态与规则边界用例

本文件覆盖检查器的**两套独立规则**：

## R1–R6 + push_notification 的 prose 提取形态（#506）

为什么需要：#493 把登录链失败助手的日志 prose 从 `SPDLOG_*` 字面量改成
`push_notification(notif, message, prose)` 的**第三实参**，而检查器只扫 `CALL_RES`
（spdlog / LastError::set / throw std::* / std::cerr）——R3（禁中文）与 R5（小写开头、
无句号）对这三句不再静态生效。其中结算确认 / 合约加载 / 连接超时三处的 prose 落在
**跨行调用的下一行**（第二个实参是嵌套调用，形状见下），旧提取逻辑只看调用起始行，
连「同行有字面量」这条都抓不到。

锁三件事：
1. `push_notification` 的 prose 字面量进了扫描面（同行 + 跨行两种形态）；
2. 跨行 lookahead 有边界：只在**实参表区间内**取字面量 —— 调用在本行闭合、或续行闭合后
   同一行还有别的调用字面量时，都不能把别人当 prose；超出扫描窗（`MAX_CALL_LOOKAHEAD_LINES`）
   则明确漏检。否则「覆盖扩了」会变成「误报多了」；
3. 违规行号指向 prose 所在行（跨行时是下一行），NOLINT 写在该行或调用起始行都能豁免。

## R7 — UI 通知正文不得内嵌日志字段（#543）

`notify_ui_*.{error,warn,info,notify}` 的正文进消息中心 / 常驻 toast，是给用户读的
一句话（review-checklist §2.6）。它**不走** R1–R6（允许中文、允许句号），唯一禁令是
不许把 `| k=v` 或异常文本（`e.what()`，其内容本身是日志形态）塞进正文。

锁四件事（夹具在 `NOTIFY_UI_SAMPLES`）：
1. 直写 `| k=v`、多行续行、以及**经变量传入**（票面 grep 看不见的形态）都报；
2. `->` 形态与 `.` 形态同等对待；
3. 正文里正常的竖线（`"A | B 均未就绪"`）、中文、句号不报 —— R7 不是日志规范；
4. 静态不可判定（成员变量）不报；NOLINT 行尾豁免仍生效。

## 夹具与驱动

夹具是临时目录里的 mini `.cpp`，进程级跑真实脚本（与 test_ci_scope / test_push_ticket
同一驱动方式），断言退出码 / 行号 / 规则名；不碰真实工作区、不联网。

反向验证（R1–R6）：把 `OTHER_CALL_RES` 里的 `push_notification` 删掉，规则组与跨行组
立刻红（合规正样本组本就不报）；把字面量提取改成「调用起始行之后任意行的首个字面量」，
则 `test_closed_call_does_not_borrow_next_line_literal` 与
`test_closed_continuation_does_not_borrow_following_literal` 红。

反向验证（R7）：把 `NOTIFY_UI_CALL_RE` 的 `(?:\.|->)` 改成只认 `.`，
`test_arrow_kv_reported` 红；把 `_message_argument` 换成直接传整个 span，
`test_two_argument_form_is_reported` 红；删掉 `NOTIFY_UI_EXC_TEXT_RE`，
`test_exception_text_is_reported` 红；把 `NOTIFY_UI_LEVEL_FIRST_METHODS` 清空
（对所有出口都取第 1 实参），`test_notify_level_first_form_inspects_second_argument` 红。

## 扫描面（#215，`ScanScopeTest`）

锁 preflight 与 pre-commit 的扫描面含 `strategies/`。两条断言都必须**能失败**
（`docs/unit-test-standard.md` §1.1）：hook 侧真实跑一次 hook 进程、用桩检查器记录
「有没有被调用、传了什么」；preflight 侧按 shell 词法切实参表。**不要退回子串匹配源码**——
把实参改成 `"apps/" "libs/"` 真正丢掉 strategies/ 时，子串口径仍会全绿（#215 审查实测）。

反向验证（扫描面）：把 preflight / pre-commit 的 `strategies/` 实参删掉，
`test_preflight_passes_strategies_to_log_check` / `test_hook_runs_log_check_for_staged_strategies_file`
各自红；删掉 hook 的 `strategies/*) need_log=1` 触发行，hook 组同样红。

跑法（被 preflight 的 unittest discovery 自动执行）：
    python3 -m unittest discover -s scripts/tests -k check_log_format
    python3 scripts/tests/test_check_log_format.py -v

退出码：0=通过，1=有失败。
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
CHECKER = REPO_ROOT / "scripts" / "check_log_format.py"

# 每个用例写一个独立 mini .cpp；行号断言据此固定（fixture 首行是 1）。
SAMPLES = {
    # 同行形态：prose 是第三实参，且是本行首个字面量
    "same_line_ok": """\
void f() {
    push_notification(notif, auth_failed_message(code, reason), "td auth failed notify failed");
}
""",
    "same_line_cn": """\
void f() {
    push_notification(notif, auth_failed_message(code, reason), "认证失败通知失败");
}
""",
    "same_line_upper": """\
void f() {
    push_notification(notif, auth_failed_message(code, reason), "Td auth failed notify failed");
}
""",
    "same_line_period": """\
void f() {
    push_notification(notif, auth_failed_message(code, reason), "td auth failed notify failed.");
}
""",
    # 跨行形态（#493 实际形状）：第二个实参是嵌套调用，prose 在下一行
    "multiline_ok": """\
void f() {
    push_notification(notif, connect_timeout_message(std::string(kConnectTimeoutReason)),
                      "td connect timeout notify failed");
}
""",
    "multiline_bad": """\
void f() {
    push_notification(notif, connect_timeout_message(std::string(kConnectTimeoutReason)),
                      "Td connect timeout notify failed.");
}
""",
    # 调用在本行闭合且无字面量（prose 是变量）：不得把下一行别的字面量当自己的实参
    "closed_call_variable_prose": """\
void f() {
    push_notification(notif, message, prose);
    other_call("Bad next line");
}
""",
    # 续行先闭合本调用，闭合后同一行还有别的调用字面量：不能把 other_call 的实参当 prose
    "continuation_close_then_other": """\
void f() {
    push_notification(notif, message,
                      prose); other_call("Bad next line");
}
""",
    # helper 定义（形参表跨两行，函数体字面量在闭合之后）：定义不是调用点 ——
    # 提取窗若越过配对 ')' 就会把函数体字面量误当 prose
    "definition": """\
void AccountSession::push_notification(const std::optional<TdNotification>& notif,
                                       std::string_view prose) {
    log_with_literal("Bad body line");
}
""",
    # NOLINT：跨行违规的豁免写 prose 行 / 调用起始行都生效
    "multiline_bad_nolint_prose_line": """\
void f() {
    push_notification(notif, connect_timeout_message(std::string(kConnectTimeoutReason)),
                      "Td connect timeout notify failed.");  // NOLINT(log-format)
}
""",
    "multiline_bad_nolint_call_line": """\
void f() {
    push_notification(notif, connect_timeout_message(std::string(kConnectTimeoutReason)),  // NOLINT(log-format)
                      "Td connect timeout notify failed.");
}
""",
    # 扫描窗边界：prose 在第 2 个续行（window 内）被覆盖；第 3 个续行在窗外（已知漏检）
    "multiline_offset2_bad": """\
void f() {
    push_notification(notif,
                      connect_timeout_message(std::string(kConnectTimeoutReason)),
                      "Td connect timeout notify failed.");
}
""",
    "multiline_offset3_bad": """\
void f() {
    push_notification(notif,
                      connect_timeout_message(std::string(kConnectTimeoutReason)),
                      std::string(kSecondReason),
                      "Td connect timeout notify failed.");
}
""",
    "multiline_offset4_unchecked": """\
void f() {
    push_notification(notif,
                      connect_timeout_message(std::string(kConnectTimeoutReason)),
                      std::string(kFirstReason),
                      std::string(kSecondReason),
                      "Td connect timeout notify failed.");
}
""",
    # 既有形态回归：同行 spdlog + 跨行 throw（跨行 lookahead 的另一条既有收益）
    "existing_forms": """\
void f() {
    SPDLOG_ERROR("认证失败");
    throw std::invalid_argument(
        "Bad cross line");
}
""",
}

# R7（#543）：UI 通知正文不得内嵌 `| k=v` 日志字段。与上面的 SAMPLES 分开维护——
# 那组验的是「日志文本规范」的提取形态，这组验的是「通知正文」这一条独立规则。
NOTIFY_UI_SAMPLES = {
    # 合规：纯 prose（中文），带句号、带进程名都不算问题 —— R7 不管这两件事
    "prose_cn": """\
void f() {
    notify_ui_.warn("行情源 dzmd_ctp 停止超时，已强制结束");
}
""",
    # 反例：直写 k=v（票面表格形态）
    "inline_kv": """\
void f() {
    notify_ui_.warn(std::string("shutdown batch timeout, force killing | name=") + name);
}
""",
    # 反例：多行调用，续行才出现 k=v（票面 grep 看不见的形态）
    "multiline_kv": """\
void f() {
    notify_ui_.warn(
        std::string("md channel dir remove failed, residual on disk | source=") +
        std::string(source_name));
}
""",
    # 反例：正文经变量传入（票面 grep 看不见的形态）
    "variable_kv": """\
void f() {
    std::string err = std::format("process exe not found | name={}", name);
    SPDLOG_ERROR("{}", err);
    notify_ui_.error(err);
}
""",
    # 合规：同一变量只喂日志，不动 notify（否则「变量含 k=v」的粗口径会误报）
    "variable_log_only": """\
void f() {
    std::string err = std::format("process exe not found | name={}", name);
    SPDLOG_ERROR("{}", err);
    notify_ui_.error("进程不存在，无法启动");
}
""",
    # 合规：正常中文句子里有竖线，但不是 k=v 字段（防「凡是竖线就报」的退化）
    "pipe_without_kv": """\
void f() {
    notify_ui_.warn("行情源 A | 行情源 B 均未就绪");
}
""",
    # 反例：-> 形态（unique_ptr 持有）同样受检
    "arrow_kv": """\
void f() {
    notify_ui_->error(std::format("sysmon history unavailable | error=\\"{}\\"", e.what()));
}
""",
    # 合规：arrow 形态的纯 prose
    "arrow_prose": """\
void f() {
    notify_ui_->error("监控历史库不可用，已降级为仅实时模式");
}
""",
    # 合规：静态不可判定（实参是成员变量）不报 —— 宁可漏报不误报
    "unresolvable_identifier": """\
void f() {
    notify_ui_->error(record.notify_message);
}
""",
    # 合规：NOLINT 单行豁免仍生效（变量**确实**含 k=v，靠行尾豁免放行）
    "nolint": """\
void f() {
    std::string err = std::format("process exe not found | name={}", name);
    notify_ui_.error(err);  // NOLINT(log-format)
}
""",
    # 反例：双实参形态（正文 + popup）。span 是 `err_msg, false`，不切分第一个实参
    # 就永远 fullmatch 不上裸标识符 —— 复审实测这个形态曾整类漏检。
    "two_argument_kv": """\
void f() {
    std::string err_msg = "process already running | name=" + entry.name;
    notify_ui_.error(err_msg, false);
}
""",
    # 反例：正文拼 e.what()。异常消息本身是 `prose | k=v`，调用点看不见 k=v，
    # 只能按「拼了异常文本」判 —— 这正是本票要修的形态之一。
    "exception_text": """\
void f() {
    try { work(); } catch (const std::exception& e) {
        notify_ui_.error(std::format("事件通道配置更新失败: {}", e.what()));
    }
}
""",
    # 反例：ec.message() 同理（系统错误文本）。
    "ec_message": """\
void f() {
    notify_ui_.error(std::format("流目录创建失败: {}", ec.message()));
}
""",
    # 反例：通用出口 notify(level, msg, popup) —— 正文在**第 2 实参**，第 1 个是级别
    # 枚举。按第 1 实参判会把 NotifyLevel::Error 当正文，正文反而从不被检查
    # （复审 finding：这一度让 notify() 形态整个掉出 R7 覆盖）。
    "notify_level_first_kv": """\
void f() {
    notify_ui_.notify(NotifyLevel::Error, "failed | name=x", false);
}
""",
    # 合规：同一形态的纯 prose 正文（确认没有因为改取第 2 实参而误报级别枚举）
    "notify_level_first_prose": """\
void f() {
    notify_ui_.notify(NotifyLevel::Error, "交易库写入失败，正在自动重试", false);
}
""",
    # 合规：异常已经变成日志行，正文另写 prose（本票修完后的正确形态）。
    "exception_log_only": """\
void f() {
    try { work(); } catch (const std::exception& e) {
        SPDLOG_ERROR("set log config failed | error=\\"{}\\"", e.what());
        notify_ui_.error("日志配置更新失败，已保留原有配置");
    }
}
""",
    # 合规：行注释里的历史形态不是调用站点（复审 finding：曾在注释行误报）。
    "commented_out_call": """\
void f() {
    // 历史形态: notify_ui_.error(std::string("failed | name=") + name);
    notify_ui_.error("正常文案");
}
""",
}


def run_checker(source: str) -> subprocess.CompletedProcess[str]:
    """把 source 写成临时目录里的 mini.cpp，进程级跑真实检查器。"""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "mini.cpp"
        path.write_text(source, encoding="utf-8")
        return subprocess.run(
            [sys.executable, str(CHECKER), str(path)],
            capture_output=True,
            text=True,
            cwd=str(REPO_ROOT),
        )


def log_check_paths(script_text: str) -> list[list[str]]:
    """从 shell 脚本里切出 `check_log_format.py` 的扫描实参表（每个调用一项）。

    按**词法**处理引号，而不是对源码做子串匹配：`... apps/ libs/` 与
    `... "apps/" "libs/"` 是同一个行为的两份写法，子串口径会给后者判红（误报）；
    而真正的收窄（删掉 `strategies/`）在子串口径下又可能静默通过（漏报）。
    返回的每一项是该调用的路径实参列表；`--selftest` 那种不带路径的调用返回空表。
    """
    calls: list[list[str]] = []
    for raw in script_text.splitlines():
        stripped = raw.strip()
        if stripped.startswith("#") or "check_log_format.py" not in stripped:
            continue
        # 从脚本名之后切到行尾，按空白/引号分词；`>...` 与 `||` 之后的部分不算实参。
        tail = stripped.split("check_log_format.py", 1)[1]
        tail = re.split(r">|\|\||2>", tail, maxsplit=1)[0]
        tokens = re.findall(r'"([^"]*)"' + r"|'([^']*)'" + r"|(\S+)", tail)
        args = [a or b or c for a, b, c in tokens]
        calls.append([a for a in args if a.endswith("/") or "/" in a])
    return calls


def run_hook(staged: list[str]) -> list[str]:
    """真实跑一次 `.githooks/pre-commit`，返回它调用检查器时传的路径实参。

    桩检查器把实参写进文件，因此断言的是**hook 的行为**（是否调用、传了什么），
    而不是 hook 源码里写没写某段字符串——后者在调用形态变化后会静默失效
    （`docs/unit-test-standard.md` §1.1「断言能失败」）。
    """
    with tempfile.TemporaryDirectory() as tmp:
        repo = Path(tmp)
        hook_dir = repo / ".githooks"
        hook_dir.mkdir()
        shutil.copy2(REPO_ROOT / ".githooks" / "pre-commit", hook_dir / "pre-commit")
        (repo / "scripts").mkdir()
        record = repo / "args.txt"
        # 桩：被调用时把路径实参追加记录。realpath 取的名字就叫 check_log_format.py。
        stub = repo / "scripts" / "check_log_format.py"
        stub.write_text(
            "#!/usr/bin/env python3\n"
            "import sys, pathlib\n"
            f"p = pathlib.Path({str(record)!r})\n"
            "prev = p.read_text() if p.exists() else ''\n"
            "p.write_text(prev + ' '.join(sys.argv[1:]) + '\\n')\n"
            "sys.exit(0)\n",
            encoding="utf-8",
        )

        # staged 文件必须真实存在才能进 index（`git add -N` 不认不存在的路径）。
        # 内容无关紧要：日志段只看名字，clang-format 段对 strategies/ 不触发。
        for name in staged:
            path = repo / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("void f() {}\n", encoding="utf-8")
        subprocess.run(["git", "init", "-q", str(repo)], capture_output=True, check=False)
        subprocess.run(["git", "-C", str(repo), "add"] + staged,
                       capture_output=True, check=False)
        # hook 只做诊断输出；失败与否由「桩检查器有没有被调用」体现，不看退出码。
        subprocess.run(
            ["bash", str(hook_dir / "pre-commit")],
            capture_output=True, text=True, cwd=str(repo),
        )
        self_record = record.read_text(encoding="utf-8") if record.exists() else ""
        if not self_record:
            return []
        return [" ".join(line.split()) for line in self_record.splitlines() if line.strip()]


class ScanScopeTest(unittest.TestCase):
    """扫描面必须含 strategies/（#215）：策略代码的 stderr 诊断与 libs/strategy_api 同属一个面。

    只扫 `apps/` + `libs/` 时，`strategies/demo` 的 `std::cerr` 文案掉出门禁——这是 #215
    重审后**唯一仍然真实**的残留缺口（规则本体已由 #266 落地）。

    两条断言都必须**能失败**（`docs/unit-test-standard.md` §1.1）：
    - hook 侧跑真实 hook 进程，用桩检查器记录它是否被调用 —— 断言行为，不是断言脚本文本；
    - preflight 侧按 shell 词法切出实参表再判，而不是对源码做子串匹配：子串口径既会被
      空白/引号变化误伤，也会在调用形态变了之后静默通过（#215 审查实测：把实参改成
      `"apps/" "libs/"` 真正丢掉了 strategies/，子串版仍全绿）。
    """

    def test_hook_runs_log_check_for_staged_strategies_file(self) -> None:
        self.assertEqual(
            run_hook(["strategies/demo/stg_demo_strategy.cpp"]),
            ["apps/ libs/ strategies/"],
            "pre-commit 未在 strategies/ 的 staged 文件上触发日志检查",
        )

    def test_hook_does_not_run_log_check_for_docs_only_change(self) -> None:
        # 反例（防「恒真」）：只有文档改动时日志检查不该被拉起来。少了这条，上面那条
        # 在 hook 无条件跑检查的退化实现下也会通过。
        self.assertEqual(run_hook(["docs/agents/review-checklist.md"]), [])

    def test_preflight_passes_strategies_to_log_check(self) -> None:
        text = (REPO_ROOT / "scripts" / "preflight.sh").read_text(encoding="utf-8")
        invocations = [paths for paths in log_check_paths(text) if paths]
        self.assertTrue(invocations, "preflight.sh 里找不到 check_log_format.py 的扫描调用")
        for paths in invocations:
            self.assertIn("strategies/", paths,
                          f"preflight 的 log format 扫描面漏了 strategies/: {paths}")


class PushNotificationProseTest(unittest.TestCase):
    def setUp(self) -> None:
        if not CHECKER.is_file():
            self.fail(f"check_log_format.py not found: {CHECKER}")

    def test_same_line_compliant_prose_passes(self) -> None:
        result = run_checker(SAMPLES["same_line_ok"])
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("no log-format violations", result.stderr)

    def test_same_line_prose_rules_still_apply(self) -> None:
        cases = (
            ("same_line_cn", "log-format/non-english"),
            ("same_line_upper", "log-format/prose-case"),
            ("same_line_period", "log-format/prose-period"),
        )
        for name, rule in cases:
            with self.subTest(name=name):
                result = run_checker(SAMPLES[name])
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("mini.cpp:2:", result.stdout)
                self.assertIn(rule, result.stdout)

    def test_multiline_compliant_prose_passes(self) -> None:
        result = run_checker(SAMPLES["multiline_ok"])
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("no log-format violations", result.stderr)

    def test_multiline_prose_violation_reports_prose_line(self) -> None:
        result = run_checker(SAMPLES["multiline_bad"])
        self.assertEqual(result.returncode, 1, result.stderr)
        # prose 在第三行（调用起始行是 2）：行号指向 prose 行，违反 R5 两条规则
        self.assertIn("mini.cpp:3:", result.stdout)
        self.assertIn("log-format/prose-case", result.stdout)
        self.assertIn("log-format/prose-period", result.stdout)
        self.assertNotIn("mini.cpp:2:", result.stdout)

    def test_closed_call_does_not_borrow_next_line_literal(self) -> None:
        result = run_checker(SAMPLES["closed_call_variable_prose"])
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("no log-format violations", result.stderr)

    def test_closed_continuation_does_not_borrow_following_literal(self) -> None:
        result = run_checker(SAMPLES["continuation_close_then_other"])
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("no log-format violations", result.stderr)

    def test_multiline_nolint_on_prose_line_exempts(self) -> None:
        result = run_checker(SAMPLES["multiline_bad_nolint_prose_line"])
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("no log-format violations", result.stderr)

    def test_multiline_nolint_on_call_line_exempts(self) -> None:
        result = run_checker(SAMPLES["multiline_bad_nolint_call_line"])
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("no log-format violations", result.stderr)

    def test_multiline_prose_within_lookahead_window(self) -> None:
        # 上限边界（正）：prose 在第 2 个续行 = 扫描窗最后一行的位置，仍被覆盖
        result = run_checker(SAMPLES["multiline_offset2_bad"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("mini.cpp:4:", result.stdout)
        self.assertIn("log-format/prose-case", result.stdout)

    def test_multiline_prose_at_lookahead_third_continuation(self) -> None:
        # 上限边界（正）：第 3 个续行的 prose 仍在扫描窗内（#561 把窗口 2 行提到 3 行，
        # 因为 clang-format 会把长 fprintf 排成「调用行 / 字体串行 / 实参行」三行形态）。
        result = run_checker(SAMPLES["multiline_offset3_bad"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("log-format/prose-case", result.stdout)

    def test_multiline_prose_beyond_lookahead_window_is_known_gap(self) -> None:
        # 上限边界（已知漏检）：第 4 个续行在 MAX_CALL_LOOKAHEAD_LINES 窗外 —— 钉住边界，
        # 扩窗时同步改本用例与脚本注释（#561 就是这样把 2 提到 3 的）
        result = run_checker(SAMPLES["multiline_offset4_unchecked"])
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("no log-format violations", result.stderr)

    def test_helper_definition_is_not_a_call_site(self) -> None:
        result = run_checker(SAMPLES["definition"])
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("no log-format violations", result.stderr)

    def test_existing_call_forms_unaffected(self) -> None:
        result = run_checker(SAMPLES["existing_forms"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("mini.cpp:2:", result.stdout)  # spdlog 同行
        self.assertIn("log-format/non-english", result.stdout)
        self.assertIn("mini.cpp:4:", result.stdout)  # throw 跨行
        self.assertIn("log-format/prose-case", result.stdout)


class NotifyUiBodyProseTest(unittest.TestCase):
    """R7（#543）：`notify_ui_*` 正文不得内嵌 `| k=v`，其余措辞不受日志规范约束。"""

    def setUp(self) -> None:
        if not CHECKER.is_file():
            self.fail(f"check_log_format.py not found: {CHECKER}")

    def test_prose_bodies_pass(self) -> None:
        for name in (
            "prose_cn",
            "variable_log_only",
            "pipe_without_kv",
            "arrow_prose",
            "unresolvable_identifier",
            "nolint",
            "exception_log_only",
            "commented_out_call",
            "notify_level_first_prose",
        ):
            with self.subTest(name=name):
                result = run_checker(NOTIFY_UI_SAMPLES[name])
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_inline_kv_reported_on_call_line(self) -> None:
        result = run_checker(NOTIFY_UI_SAMPLES["inline_kv"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("mini.cpp:2:", result.stdout)
        self.assertIn("log-format/notify-ui-body", result.stdout)

    def test_multiline_kv_reported_on_call_line(self) -> None:
        # 正文在续行，但报在**调用起始行**（修法是换那句 prose，不是改别处）
        result = run_checker(NOTIFY_UI_SAMPLES["multiline_kv"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("mini.cpp:2:", result.stdout)
        self.assertIn("log-format/notify-ui-body", result.stdout)

    def test_variable_kv_is_resolved_and_reported(self) -> None:
        # 票面 grep（`notify_ui_.*|`）抓不到的形态：正文是变量，赋值处才含 k=v。
        # 夹具里 notify 在第 4 行（赋值第 2 行），报告点仍是 **notify 调用行**。
        result = run_checker(NOTIFY_UI_SAMPLES["variable_kv"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("mini.cpp:4:", result.stdout)
        self.assertIn("log-format/notify-ui-body", result.stdout)

    def test_arrow_kv_reported(self) -> None:
        result = run_checker(NOTIFY_UI_SAMPLES["arrow_kv"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("mini.cpp:2:", result.stdout)
        self.assertIn("log-format/notify-ui-body", result.stdout)

    def test_two_argument_form_is_reported(self) -> None:
        # `notify_ui_.error(err_msg, false)`：正文是第一实参。不切分会让裸标识符判定
        # 永远失配（复审实测的整类漏检）。
        result = run_checker(NOTIFY_UI_SAMPLES["two_argument_kv"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("mini.cpp:3:", result.stdout)
        self.assertIn("log-format/notify-ui-body", result.stdout)

    def test_exception_text_is_reported(self) -> None:
        # e.what() 的内容在调用点看不出来，只能按「拼了异常文本」判。
        result = run_checker(NOTIFY_UI_SAMPLES["exception_text"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("mini.cpp:3:", result.stdout)
        self.assertIn("log-format/notify-ui-body", result.stdout)

    def test_ec_message_is_reported(self) -> None:
        result = run_checker(NOTIFY_UI_SAMPLES["ec_message"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("mini.cpp:2:", result.stdout)
        self.assertIn("log-format/notify-ui-body", result.stdout)

    def test_notify_level_first_form_inspects_second_argument(self) -> None:
        # notify(level, msg, popup)：正文是第 2 实参。取错实参会让这个出口整个漏检。
        result = run_checker(NOTIFY_UI_SAMPLES["notify_level_first_kv"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("mini.cpp:2:", result.stdout)
        self.assertIn("log-format/notify-ui-body", result.stdout)

    def test_ui_copy_is_not_subject_to_log_rules(self) -> None:
        # R7 只禁 k=v；中文、句号、大写开头在 UI 正文里都合法（R3/R5 不作用于 notify_ui_*）
        result = run_checker(NOTIFY_UI_SAMPLES["prose_cn"])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("log-format/non-english", result.stdout)
        self.assertNotIn("log-format/prose-case", result.stdout)
        self.assertNotIn("log-format/prose-period", result.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
