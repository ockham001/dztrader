#!/usr/bin/env python3
"""check_ledger.py — 仓库台账体检（只读，不修改任何东西）。

检查五类问题，供波末 retro / spec 收口前使用：

1. **spec 母票可收口**：open 且标题以 `[spec]` 开头**或** `spec:` / `spec：` 前缀、
   原生子票全部 completed（子票全关后母票必须单独收口，见
   docs/agents/ticket-closeout.md §6「spec 母票收口」）。两种标题形态都要认：`[spec]`
   是历史主力，但 #731 / #763 / #786 用的是 `spec: ...`——只认前者会让最近三波的母票
   静默漏点名（#786 就是 #793 收尾交接人工发现的，2026-12-12 retro 取证）。
   **例外（#1298）**：母票 `## 拍板记录` 声明 `- **母票收口**：Lead（最终 retro 后）`
   时不报 ERROR（只输出 `[INFO]` 提示），由 Lead 在最终 retro 无新票后按 §6 收口；
   未声明或写 `- **母票收口**：末张子票 L1` 仍是默认（最后一张子票 L1 立即收口）。
2. **悬空承诺**：活跃文档里出现「后续票 / 待实现 / 由 #N 提供 …」类承诺，但该 issue 已关闭
   ——文档仍在承诺一件已关票的事。收尾期（`--issue <n> --closing`）在关单**前**就预检
   指向本票的同类承诺语气（#1054），见下。
3. **needs-triage 超期**：open 且带 `needs-triage`、创建超过 `--days` 天（默认 3，warning 级）。
4. **ready-for-agent 缺拍板记录**：open 且带 `ready-for-agent` 的票正文没有 `## 拍板记录`
   段、或该段为空（warning 级；`--strict` 升 error）。口径见
   docs/agents/triage-labels.md「拍板闭环」——`ready-for-agent` 的前置就是「spec 无未拍板项，
   决策已写进 issue 正文」。理由：#294–#298 波五票正文全部缺该段，于是每票退回
   「PR 创建后提问」，合并授权阻塞合计 403 min（#309 AC1）。**本项是 warning、不是开工
   前置**：报告提示同时给出恢复路径（开工前问一次或补写拍板记录，#617）。
5. **最近关闭的票仍有未勾选 AC**（R6，warning 级）：`- [ ]` 残留说明「验收标准未逐条确认
   即关闭」，spec 收口审计时无法从正文判断达成情况。带 `⏳` 的未勾项视为已确认的
   人工验证项，不计。理由：#392/#393/#394 三票 24 条 AC 全部未勾即关闭，事后只能靠
   人肉读关闭评论复原结论。

单票模式（#617，供 `scripts/closeout.sh` 与开工检查复用）
--------------------------------------------------------
  --issue <n>       只检查这一张票：R4 拍板记录三态 + R6 未勾 AC 计数，判据与全仓模式
                    完全相同（同一组纯函数），但不做标签/状态过滤——它就是「这张票自己的
                    台账」。`--strict` 下有 R4/R6 问题时退出 1。
  --closing         与 --issue 连用：收尾期悬空承诺预检（#1054）。复用 `PROMISE_RES` 扫
                    活跃文档，命中「承诺语气 + 本票 #n」即报 error（文件:行号与原文），
                    提示提交前改为「已交付 / 现状描述」。closeout 第 1 步调用；不加该
                    开关时 `--issue <n>` 行为不变（开工检查仍只做 R4/R6，docs 允许写
                    「后续票 #n」）。
  --authorization   与 --issue 连用：把 `## 拍板记录` 里的合并授权解析成 `auto` / `manual` /
                    `not_required` 打到 stdout，供 closeout 决定是否 arm auto-merge。
                    `not_required` 对应 spec 母票的 `不需要`（无 PR 落地；closeout 对
                    `not_required` 显式拒绝且绝不 arm）。缺失/无法识别时打印补救文案并退出 1。
                    识别口径：显式 `合并授权：auto|manual|不需要`，或旧式条件式语句
                    （「通过即合并关单」→ auto、「先不合并」→ manual）。
  --validate-body <file>
                    校验一份将用于 `gh issue create` 的正文：必须有非空 `## 拍板记录`
                    （与 R4 同口径）+ 至少一条 `- [ ]` AC。供 `scripts/issue-create.sh`
                    在开票前复用同一份判据，避免 R4 口径第二份实现。

用法:
  python3 scripts/check_ledger.py              # 只报告，退出码 0
  python3 scripts/check_ledger.py --strict     # 有 error 级 finding 时退出 1
  python3 scripts/check_ledger.py --days 7     # needs-triage 超期阈值
  python3 scripts/check_ledger.py --ac-window-days 14   # R6 关闭票回溯窗口
  python3 scripts/check_ledger.py --issue 617 --strict  # 票级台账（R4/R6）
  python3 scripts/check_ledger.py --issue 617 --closing --strict  # 收尾期悬空承诺预检
  python3 scripts/check_ledger.py --issue 617 --authorization   # 输出 auto / manual / not_required
  python3 scripts/check_ledger.py --validate-body .cache/body.md  # 开票前正文校验
  python3 scripts/check_ledger.py --selftest   # 只跑纯函数自测（不联网）

退出码: 0=无 error（或非 strict）, 1=error 级 finding（--strict / 单票模式的拒绝）,
        2=环境错误（gh / git 不可用）

注意：本脚本依赖 `gh` 登录态与网络；不接入 CI，由人/agent 在波末与 spec 收口时运行。
脚本会先 chdir 到 git 仓库根，子目录内运行也扫全量文档。
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from datetime import datetime, timedelta, timezone
from pathlib import Path

# 只扫可能承诺「后续工作」的活跃文档；ADR 是历史决策记录（引用已关闭的后续票属正常），不在此列。
DOC_ROOTS = [
    "docs/frame_contracts",
    "docs/components",
    "docs/development-checklist.md",
    "docs/unit-test-standard.md",
    "README.md",
    "GLOSSARY.md",
]

# 同一行内同时出现「承诺语气」与 issue 号，才算悬空承诺候选；号码是否已关闭再查 gh。
PROMISE_RES = [
    re.compile(r"(?:后续票|后续由|待实现|尚未实现|未实现|留待|将由|计划)[^\n#]{0,24}(?:#|issues/)(\d+)"),
    re.compile(r"由\s*(?:issue\s*)?#?(\d+)\s*(?:提供|承接|跟踪)"),
    re.compile(r"待\s*#(\d+)\s*(?:落地|实现|补|处理|跟进)"),
]

SELFTEST_MATCH = [
    "后续票 #103 提供映射",
    "由 #103 提供",
    "由 issue #103 提供",
    "待 #103 落地",
    "计划 #103 实现",
    "后续由 issues/103 提供",
    "留待 #103 处理",
]
SELFTEST_NO_MATCH = [
    "由 #120 收口",
    "由 #123 落地（已完成）",
    "#103 关闭为 not planned",
    "历史实现 #103 已完成",
]

# #1054 收尾期悬空承诺预检：命中「承诺语气 + 本票号」才报错——与全仓模式共用 PROMISE_RES。
# 命中行取自 #1013 关单后实际报红的那一行（f2c9efc5:docs/components/dztraderd.md:124，已由
# #1049 清理）；现状描述不含「后续票 / 待 / 由 #N 提供」类承诺语气，不得误报。
SELFTEST_CLOSING_HITS = [
    ("**后续票范围**：控制台输入与回显已由 #1013 落地、dzweb 侧 WS 实时输出订阅已由 #1012 落地",
     1013),
    ("后续票 #103 提供映射", 103),
    ("由 issue #103 提供", 103),
    ("待 #103 落地", 103),
]
SELFTEST_CLOSING_MISSES = [
    ("控制台输入与回显已由 #1013 落地（现状描述）", 1013),
    ("由 #123 落地（已完成）", 123),
    ("后续票 #103 提供映射", 1013),  # 承诺指向别的票，不是本票
]

# spec 母票标题判据（2026-12-12 retro #786）：`[spec]` 是历史主力，`spec:` / `spec：`
# 是最近的写法（#731 / #763 / #786）。只认 `[spec]` 时这三张母票的可收口条件从不被
# 台账点名。#492–#497 的 `[spec-0N]` 是子票标题，不能当母票；它们本身没有子票
# （subIssuesSummary.total == 0），即使漏进候选也由 main 的 total>0 条件挡掉，但判据
# 本身仍要排除，避免将来给它们挂子票时误报。
SELFTEST_SPEC_TITLES = [
    ("[spec] td/md 登录链失败态与 last_error", True),
    ("[spec-06] md 对齐：登录失败停在 3/4", False),
    ("spec: 外部单同等对待 + 登录失败可见可恢复", True),
    ("spec：全角冒号也认", True),
    ("Spec: 大小写不敏感", True),
    ("specs: 不是 spec 前缀", False),
    ("feat: 普通实现票", False),
    ("[SPEC] 大写方括号也认", True),
]

# R4：ready-for-agent 票的正文必须带非空的「## 拍板记录」段（#309 AC1）。
# 口径来源 docs/agents/triage-labels.md「拍板闭环」：ready-for-agent 的前置就是
# 「spec 无未拍板项，决策已写进 issue 正文」——缺该段就是「还没拍板就交给 agent」。
# 段标题只认 `## 拍板记录`（可带全角/半角括号后缀，如「（2026-11-07）」）；`###` 三级
# 标题与别的标题（`## 拍板记录结论`）不算本段，因为回填格式与 grep 口径都是二级标题。
DECISION_HEADING = re.compile(r"^##\s+拍板记录\s*(?:（[^）]*）|\([^)]*\))?\s*$")
# 段内容在下一个一/二级标题处终止——按 Markdown 语义，`###` 及更深的小节标题是**本段内部**
# 的结构，不能把一个先写「### 合并授权」再写正文的票判成空段（#309 审查 finding：误报）。
SECTION_END = re.compile(r"^#{1,2}(?!#)")

SELFTEST_LEDGER_HAS = [
    "## 拍板记录\n\n- **合并授权**：CI 绿 + 双轴审查通过即合并关单\n",
    # 先写 `###` 子标题再写正文：`###` 是本段内部结构，不能判成空段（#309 审查 finding）。
    "## 拍板记录\n\n### 合并授权\n\n- 条件式授权：CI 绿即合并\n",
    "# 背景\n\n正文\n\n## 拍板记录\n\n决策：按波一次授权\n\n## 其它\n\n- 内容\n",
    "## 拍板记录\n\n> 引用行不计，但下面有正文\n\n- 授权\n",
    "## 拍板记录（2026-11-07）\n\n- 授权\n",
    "## 背景\n\n## 拍板记录\n\n- 授权\n### 子标题\n\n- 子项\n",
    "## 拍板记录\n\n#### 细节\n\n- 授权\n",
]
SELFTEST_LEDGER_MISSING = [
    "",
    "# 背景\n\n正文，没有任何拍板记录段\n",
    "### 拍板记录\n\n- 三级标题不算本段\n",
    "## 拍板记录结论\n\n- 这不是同一个段\n",
]
SELFTEST_LEDGER_EMPTY = [
    "## 拍板记录\n",
    "## 拍板记录\n\n\n## 其它\n\n- 内容\n",
    "## 拍板记录\n\n> 只有引用行\n> 没有正文\n\n## 其它\n",
    "## 拍板记录\n\n   \n\t\n",
    "## 拍板记录\n\n## 其它\n\n- 内容\n",
]

# 合并授权解析（#617）：closeout 靠它决定是否 arm auto-merge。显式 token（auto / manual）
# 是新建票的写法（issue-create.sh 的模板）；旧式条件式语句也要能识别，否则历史上带授权
# 的票会在收尾时被判成「无法识别」。#617 自己的正文就是「即 squash 合并关单；用户要自己
# 看 PR 时改为『先不合并』」——条件式授权 + 逃生说明，必须判成 auto 而不是 manual。
SELFTEST_LEDGER_AUTH = [
    ("## 拍板记录\n\n- **合并授权**：auto\n", "auto"),
    ("## 拍板记录\n\n- **合并授权**：manual\n", "manual"),
    ("## 拍板记录\n\n- **合并授权**：CI 绿 + 双轴审查通过即合并关单\n", "auto"),
    ("## 拍板记录\n\n- **合并授权**：先不合并，PR 留给我审\n", "manual"),
    (
        "## 拍板记录\n\n- **合并授权**：CI 绿 + 双轴审查（仓库规范 / spec 一致性）通过即 "
        "squash 合并关单；用户要自己看 PR 时改为「先不合并」\n",
        "auto",
    ),
    # 段的内部结构（### 子标题）不影响解析。
    ("## 拍板记录\n\n### 合并授权\n\n- 条件式：通过即合并关单\n", "auto"),
    # #1298 / 中途 retro C-1：spec 母票无 PR 落地写「不需要」（ticket-closeout §6）；
    # 旧实现判 unrecognized，补救文案诱导往母票写 auto/manual。#1291 正文是实际形态。
    ("## 拍板记录\n\n- **合并授权**：不需要（母票无 PR，不以合并落地）\n", "not_required"),
    ("## 拍板记录\n\n- **合并授权**：不需要（spec 母票无 PR，不以合并落地；"
     "按仓库 spec 收口流程处理）。\n", "not_required"),
    ("## 拍板记录\n\n- **合并授权**：无需\n", "not_required"),
    ("## 拍板记录\n\n- **合并授权**：不适用（spec 母票）\n", "not_required"),
    ("## 拍板记录\n\n- **合并授权**：not_required\n", "not_required"),
    # 条件式授权句里出现「不需要人工等待」仍是 auto，不误判 not_required。
    ("## 拍板记录\n\n- **合并授权**：CI 绿即合并关单，不需要人工等待\n", "auto"),
    ("## 拍板记录\n\n- **来源**：#574 复盘\n", "unrecognized"),
    ("# 背景\n\n正文\n", "missing"),
]

# spec 母票收口声明（#1298 / 最终 retro C-1）：`## 拍板记录` 的 `母票收口` 字段与
# `合并授权` 同段同风格。只有显式 `Lead` 开头才豁免全仓体检的「spec 母票可收口」ERROR；
# 未声明 / `末张子票 L1` = 现状（最后一张子票 L1 按 §6 立即收口），不改变默认行为。
SELFTEST_SPEC_CLOSEOUT = [
    ("## 拍板记录\n\n- **母票收口**：Lead（最终 retro 后）\n", "lead"),
    ("## 拍板记录\n\n- **母票收口**：Lead\n", "lead"),
    ("## 拍板记录\n\n### 母票收口\n\n- Lead（最终 retro 后）\n", "lead"),
    ("## 拍板记录\n\n- **母票收口**：末张子票 L1\n", "l1"),
    ("## 拍板记录\n\n- **合并授权**：auto\n", "unset"),
    ("# 背景\n\n正文\n", "unset"),
    ("## 拍板记录\n\n- **母票收口**：随便写的\n", "unrecognized"),
]

# `--validate-body`（issue-create.sh 复用）：非空拍板记录 + 至少一条 `- [ ]` AC。
SELFTEST_BODY_OK = [
    "## 要做什么\n\n正文\n\n## 验收标准\n\n- [ ] 第一条\n\n## 拍板记录\n\n- **合并授权**：auto\n",
    "## 验收标准\n\n- [ ] ⏳ 待人工验证\n\n## 拍板记录\n\n- **合并授权**：manual\n",
]
SELFTEST_BODY_BAD = [
    ("## 要做什么\n\n正文\n\n## 验收标准\n\n- [ ] 第一条\n", "拍板记录"),
    ("## 拍板记录\n\n- **合并授权**：auto\n\n## 验收标准\n\n没有复选框\n", "验收标准"),
]

# R4 的恢复路径在 #617 反转：#424 AC1 当时写的是「继续实现、PR 创建后再提问」，因为
# #411 把 R4 读成开工前置、开工 7.6 分钟就提问、阻塞 3,280s（54m40s），用户跳过后整段
# 会话作废。但 #574–#588 波 23 次 ask / 14.8h 里，绝大多数是「PR 创建后才问合并授权」，
# 夜间四票 ask 合计 45.7ks = 74% 墙钟。提问时机的判据不是「开工 / PR 后」，而是**用户在线
# 概率**：用户刚发 `/implement #NNN` 时在线概率最高，PR 创建后往往已离开。
# 现在的口径（#617）：缺段时**开工前问一次**，或请用户/自己补写拍板记录；禁止拖到 PR 创建后。
R4_RECOVERY_HINT = "→ 开工前问一次合并授权（用户刚发命令，在线概率最高）；或补写「## 拍板记录」；禁止拖到 PR 创建后再问"
R4_RECOVERY_KEYWORDS = ("开工前问", "补写", "禁止拖到 PR 创建后")


def r4_hint_lines() -> list[str]:
    """R4（缺拍板记录）的报告提示行，含恢复路径（#617）。

    纯函数、不联网：`--selftest` 与 `scripts/tests/test_check_ledger.py` 都断言它带恢复路径
    关键字——只断言「缺段」会让提示重新被读成「先补段再开工」，而真正的恢复路径是开工前
    问一次（用户刚发命令，在线概率最高）或直接补写。
    """
    return [
        "提示：在 issue 正文补「## 拍板记录」段（含 `合并授权：auto` 或 `manual`；"
        "spec 母票写 `不需要`），回填后本项归零（triage-labels.md「拍板闭环」）",
        f"      {R4_RECOVERY_HINT}",
    ]

# R6：闭票前 AC 勾选。口径来源 docs/agents/ticket-closeout.md §6「关闭前勾选验收标准」：
# 关闭评论能证明「交付/验证/审查」，但**正文的 `- [ ]` 复选框**是 spec 收口审计时判断
# 「这条验收标准是否确认达成」的唯一机器可读信号。本波 #392/#393/#394 三票 24 条 AC
# 全部未勾即关闭，事后审计只能靠人肉读关闭评论复原结论——本规则把这种疏漏变成机械可见。
# 未勾但带 `⏳` 的项视为「已确认为人工验证项」，不计入（如实标注优于虚假勾选）。
SELFTEST_TICKS = [
    ("", 0),
    ("- [x] 已达成\n- [x] 也达成\n", 0),
    ("- [ ] 忘了勾\n", 1),
    ("- [ ] 忘了勾一\n- [ ] 忘了勾二\n- [x] 已勾\n", 2),
    # ⏳ 标注的未勾项不计：这是「确认过、需真机验证」，不是疏漏
    ("- [ ] ⏳ **待人工验证**：RTN 上报两条\n", 0),
    ("- [ ] ⏳ 待验证\n- [ ] 真忘了\n", 1),
    # 非列表项/缩进内的方括号不误报（正文行内的 `- [ ]` 才是 AC）
    ("说明：`- [ ]` 是未勾选语法\n", 0),
    ("* [ ] 星号列表也要认\n", 1),
]


def fail(msg: str) -> None:
    print(f"error: {msg}", file=sys.stderr)
    sys.exit(2)


def run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    try:
        return subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8")
    except OSError as exc:
        fail(f"cannot run {cmd[0]}: {exc}")


def chdir_repo_root() -> Path:
    result = run(["git", "rev-parse", "--show-toplevel"])
    if result.returncode != 0:
        fail(f"not a git repository: {result.stderr.strip()}")
    root = Path(result.stdout.strip())
    os.chdir(root)
    return root


def repo_owner_name() -> tuple[str, str]:
    result = run(["gh", "repo", "view", "--json", "nameWithOwner", "--jq", ".nameWithOwner"])
    if result.returncode != 0 or "/" not in result.stdout:
        fail(f"cannot resolve repository via gh repo view: {result.stderr.strip()}")
    owner, name = result.stdout.strip().split("/", 1)
    return owner, name


# spec 母票标题前缀：`[spec]` 或 `spec:` / `spec：`（全角冒号）；`[spec-0N]` 子票不算。
SPEC_MOTHER_PREFIX_RE = re.compile(r"^(?:\[spec\]|spec\s*[:：])", re.IGNORECASE)


def is_spec_mother_title(title: str) -> bool:
    """标题是否标注为 spec 母票（`[spec] ...` / `spec: ...` / `spec：...`）。

    纯函数：`--selftest` 与 `scripts/tests/test_check_ledger.py` 都锁定它。
    判据来自本仓实际标题形态：`[spec]` 是历史主力（#41 起），但 #731 / #763 / #786
    三张连续 spec 写成了 `spec: ...`——只认 `[spec]` 时台账恒报「0 张可收口」，
    母票收口条件从不被机器点名（#786 靠 #793 收尾交接人工发现，见 2026-12-12 retro）。
    """
    return SPEC_MOTHER_PREFIX_RE.match(title.strip()) is not None


def fetch_open_issues(owner: str, name: str) -> list[dict]:
    """分页取全部 open issue（含正文、子票完成度与标签）。

    `body` 是 #309 AC1 加的：R4 要判断「## 拍板记录」段是否存在/为空，只能从正文看。
    每页仍是 first:100，分页口径不变（每页请求量增加正文文本，但 totalCount 与
    rate limit 的消耗按请求次数算，页数不变）。
    """
    nodes: list[dict] = []
    cursor: str | None = None
    while True:
        after = f', after: "{cursor}"' if cursor else ""
        query = (
            '{repository(owner:"%s",name:"%s"){issues(states:OPEN,first:100%s){'
            "pageInfo{hasNextPage endCursor} nodes{"
            "number title body createdAt labels(first:50){nodes{name}}"
            "subIssuesSummary{total completed}}}}}"
        ) % (owner, name, after)
        result = run(["gh", "api", "graphql", "-f", f"query={query}"])
        if result.returncode != 0:
            fail(f"gh api graphql failed: {result.stderr.strip()}")
        try:
            payload = json.loads(result.stdout)["data"]["repository"]["issues"]
        except (KeyError, json.JSONDecodeError) as exc:
            fail(f"unexpected graphql response: {exc}")
        nodes.extend(payload["nodes"])
        if not payload["pageInfo"]["hasNextPage"]:
            return nodes
        cursor = payload["pageInfo"]["endCursor"]


def fetch_recently_closed_issues(owner: str, name: str) -> list[dict]:
    """取**最近关闭**的 issue（R6 用）。

    不扫全部已关闭票（本仓 189 张且持续增长）：关闭前该勾的 AC 只在收口那一刻有意义，
    历史票的复选框状态早已被审计过，重扫只会制造噪音。窗口由 --ac-window-days 控制。
    """
    query = (
        '{repository(owner:"%s",name:"%s"){'
        "issues(states:CLOSED,first:100,orderBy:{field:UPDATED_AT,direction:DESC}){"
        "nodes{number title body closedAt}}}}"
    ) % (owner, name)
    result = run(["gh", "api", "graphql", "-f", f"query={query}"])
    if result.returncode != 0:
        fail(f"gh api graphql failed: {result.stderr.strip()}")
    try:
        return json.loads(result.stdout)["data"]["repository"]["issues"]["nodes"]
    except (KeyError, json.JSONDecodeError) as exc:
        fail(f"unexpected graphql response: {exc}")
    return []


def issue_state(number: int, cache: dict[int, str | None]) -> str | None:
    if number not in cache:
        result = run(["gh", "issue", "view", str(number), "--json", "state", "--jq", ".state"])
        if result.returncode != 0:
            fail(f"cannot query issue #{number} state: {result.stderr.strip()}")
        cache[number] = result.stdout.strip()
    return cache[number]


def doc_files() -> list[str]:
    """活跃文档清单：已跟踪 + 未跟踪（未被 gitignore）都要扫。

    不能只列索引里的文件：台账体检按收尾流程在提交之前跑，新建的 md 在 `git add`
    之前对 `git ls-files`（默认 = 索引）完全隐形，悬空承诺检查会漏扫这些新文档
    （#281；同形问题见 preflight 的 generated.ts 次序陷阱）。
    """
    result = run(["git", "ls-files", "--cached", "--others", "--exclude-standard", *DOC_ROOTS])
    if result.returncode != 0:
        fail(f"git ls-files failed: {result.stderr.strip()}")
    return [line for line in result.stdout.splitlines() if line.endswith(".md")]


def promise_refs(line: str) -> set[int]:
    refs: set[int] = set()
    for pattern in PROMISE_RES:
        for match in pattern.finditer(line):
            refs.add(int(match.group(1)))
    return refs


def closing_promise_lines(number: int, lines: list[str]) -> list[tuple[int, str]]:
    """纯函数（不联网）：返回 lines 里「承诺语气 + #number」的 (行号, 原文)。"""
    return [
        (lineno, line.strip())
        for lineno, line in enumerate(lines, 1)
        if number in promise_refs(line)
    ]


def decision_ledger_state(body: str) -> str:
    """R4 判定（纯函数，不联网）：返回 'ok' / 'missing' / 'empty'。

    - `missing`：正文没有 `## 拍板记录` 二级标题（回填格式与 grep 口径都是二级标题）
    - `empty`：标题存在，但到下一个一/二/三级标题之前没有任何实质内容（空白行与
      blockquote 行 `>` 开头的行不算内容，代码围栏里的行算内容）
    - `ok`：段内有实质内容
    """
    lines = body.splitlines()
    start = next((i for i, line in enumerate(lines) if DECISION_HEADING.match(line)), None)
    if start is None:
        return "missing"
    in_fence = False
    for line in lines[start + 1:]:
        stripped = line.strip()
        if stripped.startswith(("```", "~~~")):
            in_fence = not in_fence
        elif not in_fence and SECTION_END.match(line):
            break
        elif stripped and not stripped.startswith(">"):
            return "ok"
    return "empty"


def ledger_section_lines(body: str) -> list[str] | None:
    """返回 `## 拍板记录` 段的正文行（不含标题）；没有该段返回 None。

    段的边界与 `decision_ledger_state` 一致：到下一个一/二级标题为止（`###` 是段内结构）。
    授权解析（#617）只在这一段里找「合并授权」，避免把正文别处的同名叙述当成决策。
    """
    lines = body.splitlines()
    start = next((i for i, line in enumerate(lines) if DECISION_HEADING.match(line)), None)
    if start is None:
        return None
    section: list[str] = []
    in_fence = False
    for line in lines[start + 1:]:
        stripped = line.strip()
        if stripped.startswith(("```", "~~~")):
            in_fence = not in_fence
            section.append(line)
        elif not in_fence and SECTION_END.match(line):
            break
        else:
            section.append(line)
    return section


# 合并授权解析（#617）：closeout 用它决定是否 arm auto-merge。显式 token（issue-create.sh 的
# 模板写法）优先；旧式条件式叙述作为兼容路径——历史票的「通过即合并关单」必须判 auto。
AUTH_TOKEN_RE = re.compile(r"^[（(\s]*([a-zA-Z]+)")
AUTH_NOT_REQUIRED_TOKEN_RE = re.compile(r"^(?:not[_\s-]?required|n/?a)(?![a-z0-9])", re.IGNORECASE)
AUTH_NOT_REQUIRED_PREFIXES = ("不需要", "无需", "不适用")
AUTH_NOT_REQUIRED_HINTS = ("不需要", "无需", "不适用", "不以合并落地")
AUTH_AUTO_HINTS = ("即合并", "即 squash", "通过即", "合并关单", "自动合并", "auto")
AUTH_MANUAL_HINTS = ("先不合并", "不 arm", "手工合并", "人工合并")


def _authorization_value(section: list[str]) -> str | None:
    """从拍板记录段里取「合并授权」的值；找不到返回 None。

    支持两种写法：
      - 同行：`- **合并授权**：auto` / `- 合并授权：CI 绿 + 双轴审查通过即合并关单`
      - 子标题块：`### 合并授权` + 下一行 `- 条件式：通过即合并关单`
    """
    for index, line in enumerate(section):
        stripped = line.strip()
        if not stripped or stripped.startswith(">"):
            continue
        if stripped.startswith("#"):
            if "合并授权" not in stripped:
                continue
            for follow in section[index + 1:]:
                follow_stripped = follow.strip()
                if not follow_stripped:
                    continue
                if follow_stripped.startswith("#"):
                    return ""
                return follow_stripped
            return ""
        if "合并授权" in stripped:
            value = stripped.partition("合并授权")[2]
            return value.lstrip(" *＊：:　`").strip()
    return None


def authorization_state(body: str) -> str:
    """解析 `## 拍板记录` 里的合并授权（纯函数，不联网）。

    返回 'auto' / 'manual' / 'not_required' / 'missing' / 'unrecognized'：

    - `auto`：条件式合并授权（CI 绿 + 双轴审查通过即合并关单），closeout 会 arm auto-merge
    - `manual`：先不合并（PR 留给用户审），closeout 只建 PR
    - `not_required`：spec 母票无 PR 落地（`不需要` / `无需` / `不适用` / `not_required`，
      见 ticket-closeout §6）；closeout 显式拒绝且绝不 arm auto-merge（#1298）
    - `missing`：正文没有 `## 拍板记录`（或该段为空）
    - `unrecognized`：段在，但没有可信的「合并授权」语句

    判定顺序：
      1) 段内第一个含「合并授权」的行，取其后缀值（去 markdown 强调与冒号）
      2) 值以 `auto` / `manual` 开头 → 直接取（新建票的机器可读形态）
      3) 值以 `not_required` / `n/a` 或 `不需要` / `无需` / `不适用` 开头 → not_required
      4) 兼容旧式叙述：同时出现「先不合并」与「即合并 / 合并关单」时判 auto——那是
         「条件式授权 + 用户要自己看时改不合并」的逃生说明（#617 自己的正文即此形态），
         只有「先不合并」出现时才是 manual
      5) 值里出现「不需要」等 not_required 提示词 → not_required（在旧式 auto/manual
         提示之后判，避免「CI 绿即合并关单，不需要人工等待」被误判）
      6) 以上信号都没有 → unrecognized（closeout 拒绝，要求补机器可读授权）
    """
    section = ledger_section_lines(body)
    if section is None:
        return "missing"
    if not any(line.strip() and not line.strip().startswith(">") for line in section):
        return "missing"
    value = _authorization_value(section)
    if value is None:
        return "unrecognized"
    # 子标题块形态的值带列表标记（`- 条件式：...`），去掉后再判。
    value = value.lstrip("-*+ \t")
    if not value:
        return "unrecognized"
    lowered = value.lower()
    token_match = AUTH_TOKEN_RE.match(lowered)
    if token_match and token_match.group(1) in ("auto", "manual"):
        return token_match.group(1)
    if AUTH_NOT_REQUIRED_TOKEN_RE.match(lowered):
        return "not_required"
    if value.startswith(AUTH_NOT_REQUIRED_PREFIXES):
        return "not_required"
    auto_hint = any(hint in lowered for hint in AUTH_AUTO_HINTS)
    manual_hint = any(hint in lowered for hint in AUTH_MANUAL_HINTS)
    if auto_hint:
        return "auto"
    if manual_hint:
        return "manual"
    if any(hint in lowered for hint in AUTH_NOT_REQUIRED_HINTS):
        return "not_required"
    return "unrecognized"


# spec 母票收口声明（#1298 / 最终 retro C-1）：与 `合并授权` 同段同风格，字段名 `母票收口`。
# 只有显式 `Lead` 开头才豁免全仓体检的 ERROR；未声明 / `末张子票 L1` 走默认（末张子票 L1
# 收口）；无法识别按不豁免处理，避免误放过未授权提前关闭母票的形态。
LEAD_CLOSEOUT_RE = re.compile(r"^lead(?![a-z])", re.IGNORECASE)
L1_CLOSEOUT_RE = re.compile(r"^(?:末张子票|子票|l1|last child)(?![a-z0-9])", re.IGNORECASE)


def _spec_closeout_value(section: list[str]) -> str | None:
    """从拍板记录段里取「母票收口」字段的值；找不到返回 None。

    字段标签必须出现在行首（`- **母票收口**：...` / `- 母票收口：...`）或 `### 母票收口`
    子标题块，避免正文叙述里顺带出现的同名字样被误判成声明。
    """
    for index, line in enumerate(section):
        stripped = line.strip()
        if not stripped or stripped.startswith(">"):
            continue
        if stripped.startswith("#"):
            if "母票收口" not in stripped:
                continue
            for follow in section[index + 1:]:
                follow_stripped = follow.strip()
                if not follow_stripped:
                    continue
                if follow_stripped.startswith("#"):
                    return ""
                return follow_stripped
            return ""
        candidate = stripped.lstrip("-*+ \t").strip()
        if candidate.startswith(("**", "＊")):
            candidate = candidate.lstrip("*＊").strip()
        label, sep, rest = candidate.partition("：")
        if not sep:
            label, sep, rest = candidate.partition(":")
        if sep and label.strip("*＊ ") == "母票收口":
            return rest.lstrip(" *＊：:　`").strip()
    return None


def spec_mother_closeout_state(body: str) -> str:
    """解析 spec 母票 `## 拍板记录` 里的 `母票收口` 声明（纯函数，不联网）。

    返回 'lead' / 'l1' / 'unset' / 'unrecognized'：

    - `lead`：`- **母票收口**：Lead（最终 retro 后）`（以 `Lead` 开头即可，如 `Lead`、
      `lead 收口`）→ 最后一张子票 L1 不自行关闭母票，由 Lead 在最终 retro 无新票后按
      ticket-closeout §6 收口；全仓体检不报「spec 母票可收口」ERROR
    - `l1`：显式写 `末张子票 L1` → 默认行为（最后一张子票 L1 立即收口）
    - `unset`：正文没有 `## 拍板记录` 段或没有 `母票收口` 字段 → 默认行为
    - `unrecognized`：写了字段但无法识别归属 → 按默认（不豁免 ERROR），避免误豁免
    """
    section = ledger_section_lines(body)
    if section is None:
        return "unset"
    value = _spec_closeout_value(section)
    if value is None:
        return "unset"
    value = value.lstrip("-*+ \t").strip()
    if not value:
        return "unrecognized"
    if LEAD_CLOSEOUT_RE.match(value):
        return "lead"
    if L1_CLOSEOUT_RE.match(value):
        return "l1"
    return "unrecognized"


# 正文校验（issue-create.sh 复用，与 R4 同口径）：非空 `## 拍板记录` + 至少一条 `- [ ]` AC。
AC_ITEM_RE = re.compile(r"^[ \t]*[-*][ \t]+\[ \][ \t]+\S")


def validate_issue_body(body: str) -> list[str]:
    """校验一份将用于 `gh issue create` 的正文；返回问题列表（空 = 通过）。

    - R4 同口径：`## 拍板记录` 段缺失 → 「拍板记录」类问题；段为空 → 同为缺失
    - 至少一条未勾选 AC（`- [ ]` / `* [ ]`）——没有验收标准的票无法按 R6 收口
    """
    problems: list[str] = []
    ledger = decision_ledger_state(body)
    if ledger == "missing":
        problems.append("正文缺少非空「## 拍板记录」段（R4 同口径，见 triage-labels.md「拍板闭环」）")
    elif ledger == "empty":
        problems.append("「## 拍板记录」段为空（R4 同口径，见 triage-labels.md「拍板闭环」）")
    if not any(AC_ITEM_RE.match(line) for line in body.splitlines()):
        problems.append("正文缺少验收标准复选框（至少一条 `- [ ]`；见 issue 正文「验收标准」）")
    return problems


def fetch_issue(number: int) -> dict:
    """取单张 issue（含正文与标签），供 --issue / --authorization 使用。"""
    result = run(["gh", "issue", "view", str(number),
                  "--json", "number,title,body,state,labels"])
    if result.returncode != 0:
        fail(f"cannot query issue #{number}: {result.stderr.strip()}")
    try:
        return json.loads(result.stdout)
    except json.JSONDecodeError as exc:
        fail(f"unexpected gh issue view response for #{number}: {exc}")


AUTH_REMEDY = (
    "在「## 拍板记录」写机器可读授权：`- **合并授权**：auto`（CI 绿 + 双轴审查通过即合并关单）"
    "或 `- **合并授权**：manual`（先不合并，PR 留给用户审）；spec 母票（无 PR 落地）写 "
    "`- **合并授权**：不需要（母票无 PR，不以合并落地）`（解析为 not_required，"
    "closeout.sh 显式拒绝且绝不 arm）"
)


def unticked_acceptance_items(body: str) -> int:
    """R6 判定（纯函数，不联网）：返回正文里**未勾选且未标注待人工验证**的 AC 条数。

    报的是数量而非布尔，因为收口评论里要能说清「还剩几条没勾」。

    只数 `- [ ]` 列表项；`- [x]` 不计。**带 `⏳` 的未勾选项不计**——它是「已确认范围但
    需真机/人工验证」的显式标注（如实标注优于虚假勾选），与「忘了勾」必须机器可区分，
    否则规则会逼着人把人工验证项勾成已完成。
    """
    count = 0
    for line in body.splitlines():
        stripped = line.strip()
        if not stripped.startswith(("- [ ]", "* [ ]")):
            continue
        if "⏳" in stripped:
            continue
        count += 1
    return count


def selftest() -> None:
    for body, expected in SELFTEST_TICKS:
        actual = unticked_acceptance_items(body)
        if actual != expected:
            raise SystemExit(
                f"selftest failed: expected {expected} unticked for {body!r}, got {actual}")
    for line in SELFTEST_MATCH:
        if not promise_refs(line):
            raise SystemExit(f"selftest failed: expected promise match: {line}")
    for line in SELFTEST_NO_MATCH:
        if promise_refs(line):
            raise SystemExit(f"selftest failed: unexpected promise match: {line}")
    for body in SELFTEST_LEDGER_HAS:
        if decision_ledger_state(body) != "ok":
            raise SystemExit(f"selftest failed: expected ledger section ok: {body!r}")
    for body in SELFTEST_LEDGER_MISSING:
        if decision_ledger_state(body) != "missing":
            raise SystemExit(f"selftest failed: expected missing ledger section: {body!r}")
    for body in SELFTEST_LEDGER_EMPTY:
        if decision_ledger_state(body) != "empty":
            raise SystemExit(f"selftest failed: expected empty ledger section: {body!r}")
    # R4 恢复路径（#617）：缺段提示必须同时给出「开工前问 / 补写 / 禁止拖到 PR 创建后」，
    # 否则下一次仍会把 warning 读成「先补段、再开工」或退回「PR 后再问」的空等。
    hint_text = "\n".join(r4_hint_lines())
    for keyword in R4_RECOVERY_KEYWORDS:
        if keyword not in hint_text:
            raise SystemExit(f"selftest failed: R4 hint lost recovery keyword: {keyword}")
    for body, expected in SELFTEST_LEDGER_AUTH:
        actual = authorization_state(body)
        if actual != expected:
            raise SystemExit(
                f"selftest failed: expected authorization {expected} for {body!r}, got {actual}")
    for body, expected in SELFTEST_SPEC_CLOSEOUT:
        actual = spec_mother_closeout_state(body)
        if actual != expected:
            raise SystemExit(
                f"selftest failed: expected spec-mother closeout {expected} for {body!r}, "
                f"got {actual}")
    for body in SELFTEST_BODY_OK:
        problems = validate_issue_body(body)
        if problems:
            raise SystemExit(
                f"selftest failed: valid issue body rejected: {problems} ({body!r})")
    for body, fragment in SELFTEST_BODY_BAD:
        problems = validate_issue_body(body)
        if not any(fragment in problem for problem in problems):
            raise SystemExit(
                f"selftest failed: expected a '{fragment}' problem for {body!r}, got {problems}")
    for title, expected in SELFTEST_SPEC_TITLES:
        actual = is_spec_mother_title(title)
        if actual != expected:
            raise SystemExit(
                f"selftest failed: expected spec-mother={expected} for {title!r}, got {actual}")
    for line, number in SELFTEST_CLOSING_HITS:
        if not closing_promise_lines(number, [line]):
            raise SystemExit(
                f"selftest failed: expected closing promise hit for #{number}: {line}")
    for line, number in SELFTEST_CLOSING_MISSES:
        if closing_promise_lines(number, [line]):
            raise SystemExit(
                f"selftest failed: unexpected closing promise hit for #{number}: {line}")
    print(f"selftest OK: {len(SELFTEST_MATCH)} match / {len(SELFTEST_NO_MATCH)} non-match cases")
    print(f"selftest OK: spec 母票标题 {len(SELFTEST_SPEC_TITLES)} 用例"
          f"（`[spec]` / `spec:` / `spec：` / 排除 `[spec-NN]`）")
    print(f"selftest OK: R4 {len(SELFTEST_LEDGER_HAS)} has-section / "
          f"{len(SELFTEST_LEDGER_MISSING)} missing / {len(SELFTEST_LEDGER_EMPTY)} empty-section cases")
    print(f"selftest OK: R4 恢复路径提示含 {' / '.join(R4_RECOVERY_KEYWORDS)}")
    print(f"selftest OK: R6 {len(SELFTEST_TICKS)} AC 勾选计数用例")
    print(f"selftest OK: 合并授权解析 {len(SELFTEST_LEDGER_AUTH)} 用例"
          f"（auto / manual / not_required / missing / unrecognized）")
    print(f"selftest OK: spec 母票收口声明 {len(SELFTEST_SPEC_CLOSEOUT)} 用例"
          f"（Lead / 末张子票 L1 / 未声明 / 无法识别）")
    print(f"selftest OK: 开票正文校验 {len(SELFTEST_BODY_OK)} 通过 / "
          f"{len(SELFTEST_BODY_BAD)} 拒绝用例")
    print(f"selftest OK: 收尾悬空承诺 {len(SELFTEST_CLOSING_HITS)} 命中 / "
          f"{len(SELFTEST_CLOSING_MISSES)} 不命中用例")


def dangling_promises() -> list[tuple[str, int, int, str]]:
    findings: list[tuple[str, int, int, str]] = []
    states: dict[int, str | None] = {}
    for rel in doc_files():
        try:
            lines = Path(rel).read_text(encoding="utf-8").splitlines()
        except OSError:
            continue
        for lineno, line in enumerate(lines, 1):
            for number in sorted(promise_refs(line)):
                if issue_state(number, states) == "CLOSED":
                    findings.append((rel, lineno, number, line.strip()))
    return findings


def closing_promise_findings(number: int) -> list[tuple[str, int, str]]:
    """收尾期悬空承诺预检（#1054）：活跃文档里仍以承诺语气指向本票 #number 的行。

    与全仓模式的 dangling_promises() 共用 PROMISE_RES / promise_refs()，区别只在查询对象：
    全仓模式查「被引用的票是否已关闭」，收尾模式查「是否仍指向本票」——收尾时本票还是
    OPEN，gh 状态判不出来，只能按票号匹配。纯本地读取、不联网；文档清单走 doc_files()
    （已跟踪 + 未跟踪且未被 ignore 的 `.md`，含尚未提交的新文档）。
    """
    findings: list[tuple[str, int, str]] = []
    for rel in doc_files():
        try:
            lines = Path(rel).read_text(encoding="utf-8").splitlines()
        except OSError:
            continue
        for lineno, line in closing_promise_lines(number, lines):
            findings.append((rel, lineno, line))
    return findings


LEDGER_STATE_TEXT = {
    "ok": "ok",
    "missing": "无「## 拍板记录」段",
    "empty": "「## 拍板记录」段为空",
}


def single_issue_report(
    number: int, strict: bool, authorization_only: bool, closing: bool = False
) -> int:
    """票级台账（#617）：R4 三态 + R6 未勾 AC 计数，判据与全仓模式共用同一组纯函数。

    单票模式默认只判 R4 / R6（与全仓模式的筛选差别不改变判据本身）；合并授权由
    `--authorization` 单独输出，供 closeout 决定 arm 与否——两个面分开，是因为
    「台账是否完整」与「授权是什么」在 closeout 里是两个步骤。
    `closing=True`（--closing，收尾期，#1054）追加悬空承诺预检；不加该开关时行为与
    开工检查完全一致（docs 可以写「后续票 #n」）。
    """
    issue = fetch_issue(number)
    body = issue.get("body") or ""
    if authorization_only:
        authorization = authorization_state(body)
        if authorization in ("auto", "manual", "not_required"):
            print(authorization)
            return 0
        print(f"error: issue #{number} has no machine-readable merge authorization "
              f"(state: {authorization})", file=sys.stderr)
        print(f"  remedy: {AUTH_REMEDY}", file=sys.stderr)
        return 1
    ledger = decision_ledger_state(body)
    unticked = unticked_acceptance_items(body)
    print(f"== 票级台账 #{number}：{issue.get('title', '')}（{issue.get('state', '')}）==")
    print(f"R4 拍板记录: {LEDGER_STATE_TEXT[ledger]}")
    print(f"R6 未勾 AC: {unticked}")
    closing_hits: list[tuple[str, int, str]] = []
    if closing:
        closing_hits = closing_promise_findings(number)
        print(f"收尾期悬空承诺（指向 #{number}）: {len(closing_hits)}")
    if ledger == "ok" and unticked == 0 and not closing_hits:
        print("== 结果：PASS ==")
        return 0
    print("\n== 结果：FAIL（closeout 会在这里拒绝，不 push / 不建 PR）==")
    if ledger != "ok":
        for line in r4_hint_lines():
            print(line)
    if unticked:
        print("提示：关闭票前逐条勾选 AC（`- [x]`）；确实需人工/真机验证的项标 `- [ ] ⏳`，"
              "R6 会跳过它（ticket-closeout §6）")
    if closing_hits:
        print(f"error: 悬空承诺——活跃文档仍以承诺语气指向即将关闭的 #{number}"
              f"（{len(closing_hits)} 处）；提交前改为「已交付 / 现状描述」：")
        for rel, lineno, line in closing_hits:
            print(f"  - {rel}:{lineno}：{line}")
        print("提示：全仓模式会在关闭后把这类句子判成悬空承诺；收尾前先改文档再提交。")
    if strict:
        return 1
    return 0


def validate_body_file(path: str) -> int:
    """`--validate-body`：开票前正文校验（issue-create.sh 复用，与 R4 同口径）。"""
    try:
        body = Path(path).read_text(encoding="utf-8")
    except OSError as exc:
        fail(f"cannot read issue body file {path}: {exc}")
    problems = validate_issue_body(body)
    if not problems:
        print(f"issue body ok: {path}")
        return 0
    print(f"error: issue body rejected: {path}", file=sys.stderr)
    for problem in problems:
        print(f"  - {problem}", file=sys.stderr)
    return 1


def main() -> int:
    parser = argparse.ArgumentParser(description="仓库台账体检（只读）")
    parser.add_argument("--strict", action="store_true", help="有 error 级 finding 时退出 1")
    parser.add_argument("--days", type=int, default=3, help="needs-triage 超期阈值（天，默认 3）")
    parser.add_argument("--ac-window-days", type=int, default=7,
                        help="R6 只检查最近 N 天内关闭的票（默认 7；0 = 只查今天）")
    parser.add_argument("--issue", type=int, metavar="N",
                        help="只检查这一张票（默认 R4/R6；--closing 追加收尾期悬空承诺预检；"
                             "#617/#1054）")
    parser.add_argument("--closing", action="store_true",
                        help="与 --issue 连用：收尾期悬空承诺预检，命中指向本票的承诺语气即报"
                             " error（#1054）")
    parser.add_argument("--authorization", action="store_true",
                        help="与 --issue 连用：输出该票的合并授权 auto / manual / not_required"
                             "（closeout 用；not_required 为 spec 母票，closeout 显式拒绝且不 arm）")
    parser.add_argument("--validate-body", metavar="FILE",
                        help="校验将用于 gh issue create 的正文（R4 + 至少一条 AC；#617）")
    parser.add_argument("--selftest", action="store_true",
                        help="只跑纯函数自测（承诺正则 / 收尾悬空承诺 / R4 三态 / 授权 / "
                             "母票收口 / 正文 / R6；不联网）")
    args = parser.parse_args()

    if args.selftest:
        selftest()
        return 0

    if args.validate_body is not None:
        return validate_body_file(args.validate_body)

    if args.authorization and args.issue is None:
        parser.error("--authorization requires --issue <n>")
    if args.closing and args.issue is None:
        parser.error("--closing requires --issue <n>")

    if args.issue is not None:
        chdir_repo_root()
        return single_issue_report(args.issue, args.strict, args.authorization, args.closing)

    chdir_repo_root()
    owner, name = repo_owner_name()
    issues = fetch_open_issues(owner, name)
    now = datetime.now(timezone.utc)

    closable = []
    lead_closeout = []
    for it in issues:
        if not is_spec_mother_title(it["title"]):
            continue
        summary = it["subIssuesSummary"]
        if summary["total"] <= 0 or summary["completed"] != summary["total"]:
            continue
        entry = (it["number"], it["title"], summary["total"])
        # #1298：母票 ## 拍板记录 声明「母票收口：Lead（最终 retro 后）」时不报 ERROR，
        # 只输出 [INFO] 提示，由 Lead 在最终 retro 无新票后收口；未声明/末张子票 L1 保持 ERROR。
        if spec_mother_closeout_state(it.get("body") or "") == "lead":
            lead_closeout.append(entry)
        else:
            closable.append(entry)

    stale = []
    for it in issues:
        labels = {node["name"] for node in it["labels"]["nodes"]}
        if "needs-triage" not in labels:
            continue
        created = datetime.fromisoformat(it["createdAt"].replace("Z", "+00:00"))
        age = (now - created).days
        if age > args.days:
            stale.append((it["number"], it["title"], age))

    # R4（#309 AC1）：ready-for-agent 是「spec 无未拍板项」的承诺，缺「## 拍板记录」段
    # 说明决策从未落进 issue 正文，实现会话只能退回「PR 创建后提问」。
    missing_ledger = []
    for it in issues:
        labels = {node["name"] for node in it["labels"]["nodes"]}
        if "ready-for-agent" not in labels:
            continue
        state = decision_ledger_state(it.get("body") or "")
        if state != "ok":
            missing_ledger.append((it["number"], it["title"], state))

    dangling = dangling_promises()
    docs = doc_files()

    # R6：最近关闭的票里，正文仍残留未勾选的 AC（⏳ 标注的人工验证项除外）。
    # 本波 #392/#393/#394 三票 24 条 AC 未勾即关闭，事后只能靠人肉读关闭评论复原。
    unticked = []
    cutoff = now - timedelta(days=args.ac_window_days)
    for it in fetch_recently_closed_issues(owner, name):
        closed_at = it.get("closedAt")
        if not closed_at:
            continue
        if datetime.fromisoformat(closed_at.replace("Z", "+00:00")) < cutoff:
            continue
        count = unticked_acceptance_items(it.get("body") or "")
        if count:
            unticked.append((it["number"], it["title"], count))

    errors = len(closable) + len(dangling)
    warnings = len(stale) + len(missing_ledger) + len(unticked)
    if args.strict:
        # R4 在默认模式下是 warning（口径同 needs-triage 超期），--strict 升 error。
        errors += len(missing_ledger)
        warnings -= len(missing_ledger)

    print(f"== 台账体检（{now.astimezone().strftime('%Y-%m-%d %H:%M %Z')}）==")
    print(f"open issues: {len(issues)}；扫描文档: {len(docs)}")

    print(f"\n[ERROR] spec 母票可收口（{len(closable)}）")
    for number, title, total in closable:
        print(f"  - #{number}（{total}/{total} 子票完成）{title}")

    print(f"\n[INFO] spec 母票声明由 Lead 收口（{len(lead_closeout)}）")
    for number, title, total in lead_closeout:
        print(f"  - #{number}（{total}/{total} 子票完成）{title} "
              f"→ 子票 L1 不要自行关闭，交 Lead 按 §6 收口")

    print(f"\n[ERROR] 悬空承诺：活跃文档引用已关闭 issue 的「后续票/待实现/由 #N 提供」（{len(dangling)}）")
    for rel, lineno, number, line in dangling:
        print(f"  - {rel}:{lineno} → #{number} 已关闭：{line[:120]}")

    print(f"\n[WARN] needs-triage 超期 > {args.days} 天（{len(stale)}）")
    for number, title, age in stale:
        print(f"  - #{number}（{age} 天）{title}")

    # 级别随模式切换：`--strict` 下本项已计入 error，标题就不能再挂 `[WARN]`
    # （gate.sh ledger 默认 --strict，否则门禁日志会出现「error 项标 WARN」的误导）。
    level = "ERROR" if args.strict else "WARN"
    print(f"\n[{level}] ready-for-agent 缺拍板记录（{len(missing_ledger)}）")
    for number, title, state in missing_ledger:
        detail = "无「## 拍板记录」段" if state == "missing" else "「## 拍板记录」段为空"
        print(f"  - #{number}（{title}）{detail}")

    print(f"\n[WARN] 最近 {args.ac_window_days} 天关闭的票仍有未勾选 AC（{len(unticked)}）")
    for number, title, count in unticked:
        print(f"  - #{number}（{count} 条未勾）{title}")

    verdict = "FAIL" if errors else "PASS"
    print(f"\n== 结果：{verdict}（{errors} error, {warnings} warning）==")
    if errors:
        print("提示：spec 母票按 ticket-closeout §6 收口；悬空承诺改文档或重开票；")
    if lead_closeout:
        print("提示：声明「母票收口：Lead」的 spec 母票由 Lead 在最终 retro 无新票后按"
              " ticket-closeout §6 收口；子票 L1 不要自行关闭母票。")
    if unticked:
        print("提示：关闭票前逐条勾选 AC（`- [x]`）；确实需人工/真机验证的项标 `- [ ] ⏳`，"
              "规则会跳过它（ticket-closeout §6「关闭前勾选验收标准」）")
    if missing_ledger:
        # 恢复路径与「补段」同样重要：R4 是 warning，报警不等于开工阻塞（#424 AC1）。
        for line in r4_hint_lines():
            print(line)
    return 1 if (args.strict and errors) else 0


if __name__ == "__main__":
    sys.exit(main())
