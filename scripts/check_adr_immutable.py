#!/usr/bin/env python3
"""check_adr_immutable.py — 已 Accepted 的 ADR 正文不可增删改的机械守卫（#687，判据于 #951 收紧）

为什么需要：`AGENTS.md` §三「ADR」只是入口——「一经 Accepted 不修改」的完整规则在
`docs/agents/domain.md`「本仓 ADR 规则」：推翻要写新 ADR、旧 ADR 只加 Supersedes 引用；唯一例外是修正失效链接与错别字。这条约束在本票之前**没有任何
机械守卫**（18 个 `scripts/check_*.py` 里没有 ADR 相关的），只能靠 review 人肉抓。#682 实测
就违反了它：ADR 0077 的 Decision 3 正文被从「7 处未接入」改写成「8 处已接入」，Standards 轴
审查才发现，之后按仓内先例（ADR 0006 / 0051 的 `## Amend` 段、ADR 0010 的 `## 修订` 段）
还原原文、变更移入文末 `## Amend (#682)`。

#934 实测暴露了旧判据（#687 只看删除行、不看段内新增）的漏检：PR #949 在已 Accepted 的
ADR 0009 的 Decision 表格段内追加了 4 行（`DZ_FRAME_TD_BANK_BALANCE_*` 映射行 + 一段说明），
`git diff 6cd00149 b3c22076 -- docs/adr/0009-*.md` 里没有删除行，旧检查器因此放绿；直到
Standards 轴审查才被发现。段内任何追加都可能改变决策正文，所以 #951 把判据收紧到
「已存在正文段逐行一致」。

## 判据（#951 收紧；可机械判定，不需要读懂语义）

按 Markdown 二级标题（`## `）切段，对**已经存在于 base 上**的 `docs/adr/NNNN-*.md`：

| 段 | 允许的改动 |
|---|---|
| `## Status`（标题键恰为 `status`） | **不检查**（增/删/改都不查；Supersedes 引用写在这里，是 ADR 规则的显式要求）；其他以 `status` 开头的标题（如 `## Status transitions`）不豁免；在已有 Status 之外再插第二个 Status 段按重复标题报错 |
| 其他已存在于 base 的段（含文首 `# 标题`、已存在的 `## Amend` / `## 修订`，以及 Decision / Context / Alternatives / Consequences / References） | 必须与 base **逐行一致**：段内新增行、删除行、改写行都报错；段缺失也报错（`added_lines=0 removed_lines=<trimmed base 行数>`） |
| base 上不存在的新段（含 `## Amend (#<issue>)`、`## 修订` 等） | 只允许出现在所有已存在非 Status 段之后（文末）；插在正文中间报错；在 base 已有同名段之外再插同名段（重复标题）报错 |

已存在非 Status 段的**相对顺序**不能变（重排报错，section 用第一个错位的 base 段标题）。
同名标题按出现次序配对；在已有同名段之外**再插一个同名段**（重复标题）同样报错——否则
中间插入一个内容相同的副本会让 base 段配到副本、原件被当成文末新段而绕过判据。

**不保留 Consequences 段内追加入口**：段内任何追加都可能改变决策正文（#934 实测正是
Decision 表格段内追加 4 行），所以 Consequences 与 Decision / Context 同等对待——要补后果
或修订，写文末新段（`## Amend (#<issue>)` / `## 修订` / 其他名字的新段都行），或走豁免标记。

已存在的 Amend 段同样必须逐行一致：它一旦落地也是已 Accepted 的决策内容。**新增**的
`## Amend (#<issue>)` 属于「文末新段」故放行；已存在的 Amend 段内追加/删除/改写同样报错。
真要在旧段里动字，走豁免标记（见下）。

比较前两侧段内容都**去掉尾随空行**（`line.strip()==""` 的尾部行），这样文末新段前的分隔
空行不会把上一段误判成追加；严格模式下段内中间插入空行仍算差异。

段按标题文本配对（去掉首尾空白、合并内部空白、转小写），同名标题按出现次序配对。因此**改写
段标题**会被算成「旧段整段消失」→ 报错，这是有意的：标题也是这份决策的一部分。

## 过度近似（有意）

本脚本**不判断「是不是错别字」**——那需要语义理解，必然误判（#535 的 `check_flow.py` 误拦
79% 的真实工单后被撤回，就是这个教训）。它只判断「已存在非 Status 段有没有任何行变化」，
所以**合法的错别字修正也会被拦**。两条放行路径：

1. ADR 文件内写豁免标记：`<!-- adr-immutable-exempt: <理由> -->`（理由不得为空；代码围栏里的
   标记不算数——围栏里可能只是示例文本）；
2. `--allow-text-only`：把两侧的空白差异归一化后重算——只够覆盖「行内容不变、仅空白/换行
   差异」的重排，改字仍然会被拦（顺序与新段位置检查照常执行）。够不着的部分走第 1 条。

**实测误报面**（#687 实施记录，口径 = 守卫实际看到的「PR base → squash commit」）：main 上
最近 200 个 first-parent 提交里 14 个动过 docs/adr，其中 2 个会报红（14.3%）。两条都是把
Consequences 里的一句话**改写**成更准确的表述（e249c60d 的 ADR 0075、f8184eef 的 ADR 0041）——
按「删除行」判据它们确实是删行，属**真实拦截**而非误判：ADR 规则要求的正是把这类修订写进
Amend + 保留原文。所以这个比例是「历史上有多少 PR 需要按新纪律补 Amend」，不是规则的噪音。

## 离线降级

只检查**已经存在于 base** 的 ADR，所以需要 base ref：默认 `origin/main`，其次本地 `main`；
两者都不可解析时（浅克隆 / 纯离线）打印提示并 **exit 0**，不判红——与
`scripts/check-push-scope.sh` 的离线降级同口径：拿不到基线就没有判据，而静默 pass 会让人误以为
检查有结论，所以显式打印跳过原因。

用法:
  python3 scripts/check_adr_immutable.py                  # 与 origin/main 比
  python3 scripts/check_adr_immutable.py --base <ref>      # 指定基线（复盘真实历史用）
  python3 scripts/check_adr_immutable.py --allow-text-only # 忽略空白差异
  python3 scripts/check_adr_immutable.py --root <dir>      # 指定仓库根
  python3 scripts/check_adr_immutable.py --selftest        # 临时 git 仓库夹具自测

退出码: 0=通过（含离线降级），1=有 ADR 决策内容被改，2=参数或环境错误

## 为什么 `--help` 里再说一遍规则

本文件因此有第二份**浓缩版**判据（`build_parser()` 的 `description` + `epilog`）。这不是
疏忽：#687 的 AC1 要求 `--help` 自己说明规则、豁免与离线降级（`--help` 是失败现场唯一会被
读到的地方，指向模块注释等于让人去翻源码）。代价是两处会漂移，所以 `--selftest` 钉住了
`--help` 必须出现的关键词（规则表、豁免标记、离线 SKIP、退出码），并断言旧口径短语
（拼接构造的元组，见 selftest ⑰b）不出现在 `--help` 与脚本源码中——**改规则时两处一起改**。
"""

from __future__ import annotations

import argparse
import difflib
import os
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]

ADR_DIR = "docs/adr"
# ADR 文件名约定：NNNN-<slug>.md（编号只增不回收；规则见 docs/agents/domain.md）。
ADR_NAME_RE = re.compile(r"^\d{4}-[^/]+\.md$")
HEADING_RE = re.compile(r"^##[ \t]+(.*?)[ \t]*$")
FENCE_RE = re.compile(r"^[ \t]*(```|~~~)")
EXEMPT_RE = re.compile(r"<!--[ \t]*adr-immutable-exempt[ \t]*:[ \t]*(?P<reason>.*?)[ \t]*-->")
# 只有标题键恰为 `status` 的 `## Status` 段不参与判定（见模块注释的判据表；`^status$`
# 而非前缀，避免 `## Status transitions` 整段免检）。Amend/修订 段**没有**特殊待遇：
# 新增的 Amend 段属于文末新段所以放行；但已存在的 Amend 段同样必须逐行一致。
STATUS_HEADING_RE = re.compile(r"^status$", re.IGNORECASE)

BASE_CANDIDATES = ("origin/main", "main")

HINT_LINES = (
    "提示：已 Accepted 的 ADR 不改正文（含段内追加）；把变更写进文末新段 `## Amend (#<issue>)`；",
    "      若是修正失效链接或错别字，在 ADR 里加 `<!-- adr-immutable-exempt: <理由> -->`",
    "      （`--allow-text-only` 只放行空白/换行差异，改字不放行）。",
)


class EnvError(Exception):
    """参数 / 环境问题（退出码 2），与「发现违规」（退出码 1）区分。"""


@dataclass
class Section:
    """一份 ADR 的一个二级标题段；`heading` 为 None 表示文首前言（含 `# 标题` 行）。"""

    key: str
    heading: str | None
    lines: list[str] = field(default_factory=list)

    @property
    def display(self) -> str:
        return self.heading if self.heading is not None else "preamble"

    def exempt(self) -> bool:
        """只有标题键恰为 `status` 的 `## Status` 段不参与判定（Supersedes 引用写在这里）。"""
        if self.heading is None:
            return False
        return bool(STATUS_HEADING_RE.match(self.key))


@dataclass
class Violation:
    path: str
    section: str
    added_lines: int
    removed_lines: int
    kind: str = "content"

    def render(self) -> str:
        if self.kind == "order":
            return (
                f'error: accepted ADR section order changed | path={self.path} '
                f'section="{self.section}"'
            )
        if self.kind == "new-section":
            return (
                f'error: accepted ADR new section not at end | path={self.path} '
                f'section="{self.section}"'
            )
        if self.kind == "duplicate":
            return (
                f'error: accepted ADR duplicate section heading | path={self.path} '
                f'section="{self.section}"'
            )
        return (
            f'error: accepted ADR decision content changed | path={self.path} '
            f'section="{self.section}" added_lines={self.added_lines} '
            f'removed_lines={self.removed_lines}'
        )


def _git(root: Path, *args: str) -> tuple[int, str, str]:
    try:
        proc = subprocess.run(
            ["git", "-C", str(root), *args],
            capture_output=True,
            text=True,
            errors="surrogateescape",
            check=False,
        )
    except OSError as exc:
        # 缺 git 时 subprocess 抛 FileNotFoundError，往上冒就是 traceback——而文档承诺
        # 的「2=参数或环境错误」在这条路径上不成立。换成 EnvError 让退出码名副其实。
        raise EnvError(f'cannot run git | error="{exc}"') from exc
    return proc.returncode, proc.stdout, proc.stderr


class _FenceTracker:
    """跟踪 Markdown 代码围栏的开合。

    段切分与豁免标记扫描都要「围栏里的内容不算数」，两处共用这一个状态机——各写一遍
    时口径迟早分叉（改了一处忘了另一处，围栏里的示例就会被当成真标题/真标记）。
    """

    def __init__(self) -> None:
        self.in_fence = False
        self.marker = ""

    def is_fence_line(self, line: str) -> bool:
        """该行是围栏边界行时更新状态并返回 True（边界行本身不算内容）。"""
        fence = FENCE_RE.match(line)
        if fence is None:
            return False
        if not self.in_fence:
            self.in_fence = True
            self.marker = fence.group(1)
        elif fence.group(1) == self.marker:
            self.in_fence = False
        return True


def _norm_key(text: str) -> str:
    """段标题的配对键：合并内部空白 + 转小写（CJK 不受影响）。"""
    return re.sub(r"\s+", " ", text).strip().lower()


def split_sections(text: str) -> list[Section]:
    """按 `## ` 切段；代码围栏里的 `## ` 不算标题（否则围栏里的示例会切错段）。"""
    sections: list[Section] = [Section(key="", heading=None)]
    fence = _FenceTracker()
    for line in text.splitlines():
        if fence.is_fence_line(line):
            sections[-1].lines.append(line)
            continue
        if not fence.in_fence:
            heading = HEADING_RE.match(line)
            if heading:
                sections.append(
                    Section(
                        key=_norm_key(heading.group(1)),
                        heading=line.rstrip(),
                        lines=[line],  # 标题行本身也计入该段：改建标题必须可见
                    )
                )
                continue
        sections[-1].lines.append(line)
    return sections


def _keyed_with_index(
    sections: list[Section],
) -> dict[tuple[str, int], tuple[int, Section]]:
    """`(标题键, 第几次出现)` → `(在 sections 里的下标, 段)`。"""
    seen: dict[str, int] = {}
    keyed: dict[tuple[str, int], tuple[int, Section]] = {}
    for idx, section in enumerate(sections):
        occurrence = seen.get(section.key, 0)
        seen[section.key] = occurrence + 1
        keyed[(section.key, occurrence)] = (idx, section)
    return keyed


def _normalize(lines: list[str]) -> list[str]:
    """`--allow-text-only`：抹掉全部空白后比较（`git diff --ignore-whitespace` 的口径）。"""
    normalized = (re.sub(r"\s+", "", line) for line in lines)
    return [line for line in normalized if line]


def _trimmed(lines: list[str]) -> list[str]:
    """去掉尾随空行：文末新段前的分隔空行不算上一段的追加。"""
    end = len(lines)
    while end > 0 and lines[end - 1].strip() == "":
        end -= 1
    return lines[:end]


def _line_delta(base: list[str], new: list[str]) -> tuple[int, int]:
    """返回 (added, removed)：replace/delete 左侧计 removed，replace/insert 右侧计 added。"""
    matcher = difflib.SequenceMatcher(None, base, new, autojunk=False)
    added = 0
    removed = 0
    for tag, i1, i2, j1, j2 in matcher.get_opcodes():
        if tag in ("delete", "replace"):
            removed += i2 - i1
        if tag in ("insert", "replace"):
            added += j2 - j1
    return added, removed


def find_exempt_reason(text: str) -> tuple[bool, str]:
    """返回 (是否写了标记, 理由)。理由为空视为写了标记但理由缺失。"""
    found = False
    reason = ""
    fence = _FenceTracker()
    for line in text.splitlines():
        if fence.is_fence_line(line) or fence.in_fence:
            continue
        marker = EXEMPT_RE.search(line)
        if marker is not None:
            found = True
            reason = marker.group("reason").strip()
    return found, reason


def check_adr(
    path: str, base_text: str, new_text: str, allow_text_only: bool
) -> list[Violation]:
    """比对同一份 ADR 的 base 与现状，返回内容变化 / 顺序变化 / 新段位置 / 重复标题违规。"""
    base_sections = split_sections(base_text)
    new_sections = split_sections(new_text)
    new_by_key = _keyed_with_index(new_sections)
    violations: list[Violation] = []
    seen: dict[str, int] = {}
    base_keys: set[tuple[str, int]] = set()
    base_all_keys: set[tuple[str, int]] = set()
    base_key_counts: dict[str, int] = {}
    matched: list[tuple[int, Section]] = []
    for base_section in base_sections:
        occurrence = seen.get(base_section.key, 0)
        seen[base_section.key] = occurrence + 1
        base_key_counts[base_section.key] = occurrence + 1
        base_all_keys.add((base_section.key, occurrence))
        if base_section.exempt():
            continue
        base_keys.add((base_section.key, occurrence))
        found = new_by_key.get((base_section.key, occurrence))
        if found is None:
            violations.append(
                Violation(
                    path=path,
                    section=base_section.display,
                    added_lines=0,
                    removed_lines=len(_trimmed(base_section.lines)),
                )
            )
            continue
        new_idx, new_section = found
        matched.append((new_idx, base_section))
        base_lines = _trimmed(base_section.lines)
        new_lines = _trimmed(new_section.lines)
        if allow_text_only:
            base_lines = _normalize(base_lines)
            new_lines = _normalize(new_lines)
        added, removed = _line_delta(base_lines, new_lines)
        if added or removed:
            violations.append(
                Violation(
                    path=path,
                    section=base_section.display,
                    added_lines=added,
                    removed_lines=removed,
                )
            )

    # 已存在非 Status 段的相对顺序：按 base 顺序取出它们在 new 中的位置，必须递增。
    # 报告的 section 取「第一个错位的 base 段标题」——即第一个相对前一个已匹配段
    # 出现回退的 base 段（用 (new_idx, base_section) 配对列表，缺段时也不会错位）。
    for idx in range(1, len(matched)):
        if matched[idx][0] < matched[idx - 1][0]:
            violations.append(
                Violation(
                    path=path,
                    section=matched[idx][1].display,
                    added_lines=0,
                    removed_lines=0,
                    kind="order",
                )
            )
            break

    # base 上不存在的新段（新 Status 段豁免）只允许出现在所有已存在非 Status 段之后；
    # 在已有同名段之外再插同名段（重复标题）一律报错，避免同名配对被副本顶替。
    last_existing = max((idx for idx, _section in matched), default=-1)
    for (key, occurrence), (idx, section) in new_by_key.items():
        if (key, occurrence) in base_all_keys:
            continue
        if key in base_key_counts and occurrence >= base_key_counts[key]:
            violations.append(
                Violation(
                    path=path,
                    section=section.display,
                    added_lines=0,
                    removed_lines=0,
                    kind="duplicate",
                )
            )
            continue
        if idx < last_existing:
            violations.append(
                Violation(
                    path=path,
                    section=section.display,
                    added_lines=0,
                    removed_lines=0,
                    kind="new-section",
                )
            )
    return violations


def resolve_base(root: Path, explicit: str | None) -> str | None:
    """解析基线 ref；拿不到（浅克隆 / 纯离线）时返回 None。"""
    if explicit:
        code, _, err = _git(root, "rev-parse", "--verify", "--quiet", f"{explicit}^{{commit}}")
        if code != 0:
            raise EnvError(
                f'--base {explicit} is not a resolvable commit | error="{err.strip()}"'
            )
        return explicit
    for candidate in BASE_CANDIDATES:
        code, _, _ = _git(root, "rev-parse", "--verify", "--quiet", f"{candidate}^{{commit}}")
        if code == 0:
            return candidate
    return None


def base_adr_paths(root: Path, base: str) -> set[str]:
    """base 上已存在的 ADR 文件路径集合（本次新增的 ADR 不在其中，因此不受限）。"""
    code, out, err = _git(root, "ls-tree", "-r", "-z", "--name-only", base, "--", ADR_DIR)
    if code != 0:
        raise EnvError(f'cannot list base tree | base={base} error="{err.strip()}"')
    paths: set[str] = set()
    for raw in out.split("\0"):
        if not raw:
            continue
        if Path(raw).parent.as_posix() == ADR_DIR and ADR_NAME_RE.match(Path(raw).name):
            paths.add(raw)
    return paths


def changed_entries(root: Path, base: str) -> list[tuple[str, str, str]]:
    """`docs/adr/` 下相对 base 的改动：[(状态, 旧路径, 新路径)]（删/改用旧路径，增用新路径）。"""
    code, out, err = _git(root, "diff", "--name-status", "-z", "-M", base, "--", ADR_DIR)
    if code != 0:
        raise EnvError(f'cannot diff against base | base={base} error="{err.strip()}"')
    fields = out.split("\0")
    entries: list[tuple[str, str, str]] = []
    index = 0
    while index < len(fields):
        status = fields[index]
        if not status:
            index += 1
            continue
        if status[0] in ("R", "C"):
            old, new = fields[index + 1], fields[index + 2]
            entries.append((status, old, new))
            index += 3
        else:
            entries.append((status, fields[index + 1], fields[index + 1]))
            index += 2
    return entries


def read_base_text(root: Path, base: str, path: str) -> str:
    code, out, err = _git(root, "show", f"{base}:{path}")
    if code != 0:
        raise EnvError(f'cannot read base blob | path={path} error="{err.strip()}"')
    return out


def detect(
    root: Path, base: str, allow_text_only: bool
) -> tuple[list[str], list[str], list[str]]:
    """返回 (违规行, 提示行, 纯空白变更的路径)。只处理 base 上已存在且本次改动了的 ADR。"""
    existing = base_adr_paths(root, base)
    violations: list[str] = []
    notes: list[str] = []
    whitespace_only: list[str] = []
    for status, old_path, new_path in changed_entries(root, base):
        # 本次新增的 ADR 还没被 Accepted，不受限。
        if status[0] == "A" or old_path not in existing:
            continue
        if status[0] == "D":
            # 纯删除按「整份内容消失」报——这是最彻底的删行。
            base_text = read_base_text(root, base, old_path)
            violations.append(
                f"error: accepted ADR deleted | path={old_path} "
                f'removed_lines={len(base_text.splitlines())}'
            )
            continue
        candidate = root / new_path
        if not candidate.is_file():
            base_text = read_base_text(root, base, old_path)
            violations.append(
                f"error: accepted ADR missing from worktree | path={old_path} "
                f'section="(file)" removed_lines={len(base_text.splitlines())}'
            )
            continue
        base_text = read_base_text(root, base, old_path)
        new_text = candidate.read_text(encoding="utf-8", errors="surrogateescape")
        if base_text == new_text:
            # 内容没变（纯重命名/移动）：本脚本只管「决策内容」，不管编号与文件名
            # ——后者按票面「不做」明确排除。这里只留一条 note，让人知道改名被看见了。
            if status[0] == "R":
                notes.append(
                    f"note: accepted ADR renamed with unchanged content | "
                    f"old={old_path} new={new_path} (content rule not applied; "
                    f"numbering continuity is out of scope)"
                )
            continue
        marked, reason = find_exempt_reason(new_text)
        if marked and reason:
            notes.append(f'note: adr-immutable-exempt in effect | path={new_path} reason="{reason}"')
            continue
        if marked and not reason:
            violations.append(
                f"error: malformed adr-immutable-exempt marker | path={new_path} reason_missing=1"
            )
            continue
        violations.extend(
            v.render()
            for v in check_adr(old_path, base_text, new_text, allow_text_only)
        )
        if not allow_text_only and check_adr(old_path, base_text, new_text, True) == []:
            # 严格模式报红、但忽略空白后全绿 → 差异纯粹是空白/换行。这时
            # `--allow-text-only` 确实是正确解法（AC⑥ 的场景），单独指出来——否则唯一的
            # 通用提示会把人推向豁免标记，等于为一次重排写一份手写豁免。
            whitespace_only.append(old_path)
    return violations, notes, whitespace_only


def run(root: Path, base_arg: str | None, allow_text_only: bool) -> int:
    base = resolve_base(root, base_arg)
    if base is None:
        # 离线 / 浅克隆：没有基线就没有判据。不判红，但必须说清为什么跳过。
        print(
            "adr-immutable: SKIP - no base ref resolvable "
            "(tried origin/main and main; check an ADR change needs a base to compare)"
        )
        return 0

    violations, notes, whitespace_only = detect(root, base, allow_text_only)
    for note in notes:
        print(note)
    for line in violations:
        # 证据走 stdout，补救提示走 stderr——两处都在，只是分流（与 check_include_hygiene
        # 的 `FAIL`/`fix:` 同形态）。
        print(line)
    if violations:
        if whitespace_only:
            joined = ", ".join(whitespace_only)
            print(
                f"hint: whitespace-only change detected (only reflow / re-indent) | "
                f"paths={joined} fix=\"rerun with --allow-text-only\"",
                file=sys.stderr,
            )
        for hint in HINT_LINES:
            print(hint, file=sys.stderr)
        print(
            f"adr-immutable: FAIL | violations={len(violations)} base={base}",
            file=sys.stderr,
        )
        return 1

    print(f"adr-immutable: OK | base={base} adrs={len(base_adr_paths(root, base))}")
    return 0


def _git_ok(repo: Path, *args: str) -> str:
    """`_git` 的必须成功版：失败即 EnvError（夹具与 selftest 用）。"""
    code, out, err = _git(repo, *args)
    if code != 0:
        raise EnvError(f'git {" ".join(args)} failed | error="{err.strip()}"')
    return out


FIXTURE_ADR = """# ADR 0001: selftest fixture

## Status

Accepted

## Context

- context line one
- context line two

## Decision

1. decision line one
2. decision line two
3. decision line three

## Consequences

- consequence line one

## References

- reference line one
"""


def run_selftest() -> int:
    """临时 git 仓库夹具：先红后绿，锁住「段内增删改报错 / 文末新段放行 / 豁免 / 离线降级」形态。"""
    script = Path(__file__).resolve()
    with tempfile.TemporaryDirectory(prefix="dz_adr_immutable_") as tmp:
        repo = Path(tmp) / "repo"
        (repo / ADR_DIR).mkdir(parents=True)
        _git_ok(repo, "init", "-q", "-b", "main")
        _git_ok(repo, "config", "user.email", "selftest@example.com")
        _git_ok(repo, "config", "user.name", "selftest")
        adr = repo / ADR_DIR / "0001-selftest-fixture.md"
        adr.write_text(FIXTURE_ADR, encoding="utf-8")
        _git_ok(repo, "add", "-A")
        _git_ok(repo, "commit", "-qm", "chore(#999): selftest baseline")
        # 在 feature 分支上改：baseline 留在 main 上，base 才是「已 Accepted 的版本」。
        _git_ok(repo, "switch", "-q", "-c", "feat/issue-999-selftest")

        failures: list[str] = []

        def run_check(*extra: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [sys.executable, str(script), "--root", str(repo)] + list(extra),
                capture_output=True,
                text=True,
                errors="surrogateescape",
                check=False,
            )

        def case(name: str, expect_rc: int, expect_out: str = "", *extra: str) -> None:
            proc = run_check(*extra)
            combined = proc.stdout + proc.stderr
            if proc.returncode != expect_rc:
                failures.append(
                    f"{name}: expected rc={expect_rc}, got {proc.returncode}: {combined.strip()}"
                )
            elif expect_out and expect_out not in combined:
                failures.append(f"{name}: output missing {expect_out!r}: {combined.strip()}")

        def case_absent(name: str, absent: str, expect_rc: int, *extra: str) -> None:
            """反向断言：`absent` 不得出现（用来钉住「该红的没红」这类弱断言）。"""
            proc = run_check(*extra)
            combined = proc.stdout + proc.stderr
            if proc.returncode != expect_rc:
                failures.append(
                    f"{name}: expected rc={expect_rc}, got {proc.returncode}: {combined.strip()}"
                )
            elif absent in combined:
                failures.append(f"{name}: unexpected {absent!r} in output: {combined.strip()}")

        def restore() -> None:
            # `--hard HEAD` 而非 `checkout --`：夹具里有 `git mv` + `git add` 的用例，
            # 只用 checkout 恢复工作区会把**已暂存的改名**留在 index 里，后续用例全被污染。
            _git_ok(repo, "reset", "-q", "--hard", "HEAD")
            _git_ok(repo, "clean", "-qfd", ADR_DIR)

        def rewrite(mutate) -> None:  # noqa: ANN001 - 夹具里的短 helper
            adr.write_text(mutate(FIXTURE_ADR), encoding="utf-8")

        # ① 改 Decision 段删行 → 报错
        rewrite(lambda text: text.replace("3. decision line three\n", ""))
        case(
            "decision-removal-flagged",
            1,
            'section="## Decision" added_lines=0 removed_lines=1',
        )
        restore()

        # ② 只改 Status 段（Supersedes 引用是 ADR 规则的显式要求）→ 通过
        rewrite(
            lambda text: text.replace(
                "Accepted\n", "Accepted\n\nSuperseded by ADR 0002.\n", 1
            )
        )
        case("status-only-passes", 0)
        restore()

        # ③ 文末新增 `## Amend` 段 → 通过
        rewrite(
            lambda text: text
            + "\n## Amend (#999): selftest\n\n- a new amendment line\n"
        )
        case("amend-appended-passes", 0, "adr-immutable: OK")
        restore()

        # ④ 段内追加 Consequences 一行 → 报错（#951 收紧：不保留 Consequences 段内追加入口）
        rewrite(
            lambda text: text.replace(
                "- consequence line one\n",
                "- consequence line one\n- consequence line two\n",
            )
        )
        case(
            "consequences-append-flagged",
            1,
            'section="## Consequences" added_lines=1 removed_lines=0',
        )
        restore()

        # ④b 段内追加（Decision / Context）→ 报错（#951 收紧的核心）
        rewrite(
            lambda text: text.replace(
                "1. decision line one\n",
                "1. decision line one\n1b. decision line inserted\n",
            )
        )
        case(
            "decision-append-flagged",
            1,
            'section="## Decision" added_lines=1 removed_lines=0',
        )
        restore()
        rewrite(
            lambda text: text.replace(
                "- context line two\n",
                "- context line two\n- context line three\n",
            )
        )
        case(
            "context-append-flagged",
            1,
            'section="## Context" added_lines=1 removed_lines=0',
        )
        restore()

        # ④c 正文中间插入新段 → 报错（新段只允许在文末）
        rewrite(
            lambda text: text.replace(
                "## Decision\n",
                "## Extra\n\n- inserted in the middle\n\n## Decision\n",
            )
        )
        case(
            "new-section-in-middle-flagged",
            1,
            'accepted ADR new section not at end | path=docs/adr/0001-selftest-fixture.md '
            'section="## Extra"',
        )
        restore()

        # ④d 重排两个已存在段 → 报错（section 用第一个错位的 base 段标题 = 回退处）
        rewrite(
            lambda text: text.replace(
                "## Consequences\n\n- consequence line one\n\n## References\n\n"
                "- reference line one\n",
                "## References\n\n- reference line one\n\n## Consequences\n\n"
                "- consequence line one\n",
            )
        )
        case(
            "existing-section-reorder-flagged",
            1,
            'accepted ADR section order changed | path=docs/adr/0001-selftest-fixture.md '
            'section="## References"',
        )
        restore()

        # ④e 文末新增非 Amend 新段 → 放行
        rewrite(
            lambda text: text
            + "\n## Notes\n\n- a trailing new section\n"
        )
        case("trailing-new-section-passes", 0, "adr-immutable: OK")
        restore()

        # ④f Status 段删行 → 放行（Status 完全豁免）
        rewrite(lambda text: text.replace("Accepted\n", ""))
        case("status-removal-passes", 0)
        restore()

        # ④f2 缺段 + 其余段重排 → 顺序报错指向真正回退的 base 段（不是错位后的段）
        rewrite(
            lambda text: text.replace(
                "## Context\n\n- context line one\n- context line two\n\n", ""
            ).replace(
                "## Consequences\n\n- consequence line one\n\n## References\n\n"
                "- reference line one\n",
                "## References\n\n- reference line one\n\n## Consequences\n\n"
                "- consequence line one\n",
            )
        )
        case(
            "reorder-with-missing-section-attributes-correctly",
            1,
            'accepted ADR section order changed | path=docs/adr/0001-selftest-fixture.md '
            'section="## References"',
        )
        restore()

        # ④f3 非 `## Status` 的 status 前缀标题不豁免；正文中间新增第二个 Status 段也报错
        #     （重复标题，不能被 base 的 Status 豁免吞掉）
        rewrite(lambda text: text.replace("## Status\n", "## Status transitions\n"))
        case(
            "status-prefix-heading-not-exempt",
            1,
            'accepted ADR new section not at end | path=docs/adr/0001-selftest-fixture.md '
            'section="## Status transitions"',
        )
        restore()
        rewrite(
            lambda text: text.replace(
                "## Decision\n",
                "## Status\n\ninjected in the middle\n\n## Decision\n",
            )
        )
        case(
            "new-status-section-in-middle-flagged",
            1,
            'accepted ADR duplicate section heading | path=docs/adr/0001-selftest-fixture.md '
            'section="## Status"',
        )
        restore()

        # ④f4 在已有同名段之外再插同名段（重复标题）→ 报错
        rewrite(
            lambda text: text.replace(
                "## Decision\n",
                "## Context\n\n- context line one\n- context line two\n\n## Decision\n",
            )
        )
        case(
            "duplicate-section-heading-flagged",
            1,
            'accepted ADR duplicate section heading | path=docs/adr/0001-selftest-fixture.md '
            'section="## Context"',
        )
        restore()

        # ④g 豁免标记 + Decision 追加 → 放行；空理由豁免标记 + 追加 → 报错
        rewrite(
            lambda text: text.replace(
                "1. decision line one\n",
                "1. decision line one\n1b. decision line inserted\n",
            )
            + "\n<!-- adr-immutable-exempt: clarifying a decision line -->\n"
        )
        case("exempt-marker-with-append-passes", 0, "adr-immutable-exempt in effect")
        restore()
        rewrite(
            lambda text: text.replace(
                "1. decision line one\n",
                "1. decision line one\n1b. decision line inserted\n",
            )
            + "\n<!-- adr-immutable-exempt: -->\n"
        )
        case("exempt-marker-empty-reason-with-append-flagged", 1, "reason_missing=1")
        restore()

        # ⑤ 新增 ADR 文件（base 上没有）→ 不受限，通过
        (repo / ADR_DIR / "0002-brand-new.md").write_text(
            "# ADR 0002: new\n\n## Status\n\nAccepted\n", encoding="utf-8"
        )
        case("new-adr-passes", 0)
        (repo / ADR_DIR / "0002-brand-new.md").unlink()

        # ⑥ 仅空白变更：默认严格（删行判据看的是原始文本）→ 报错；
        #    加 --allow-text-only 后放行。票面「先做窄的」= 这个窄口子。
        rewrite(lambda text: text.replace("2. decision line two", "2.   decision line two"))
        case("whitespace-only-strict-by-default", 1)
        case("whitespace-only-passes-with-flag", 0, "", "--allow-text-only")
        restore()

        # ⑥b 改字（错别字修正）**--allow-text-only 也放不过**：这是模块注释写明的窄口子边界，
        #    所以失败提示必须把人指向豁免标记，而不是指向这个 flag（#687 审查 1 实测：
        #    旧提示让人「加 --allow-text-only 重跑」，照着做仍然红——指引与实现自相矛盾）。
        rewrite(lambda text: text.replace("decision line two", "decision line too"))
        case("word-change-flagged-even-with-flag", 1, "", "--allow-text-only")
        case(
            "hint-points-to-exempt-marker-not-the-flag",
            1,
            "adr-immutable-exempt",
        )
        case_absent(
            "hint-does-not-promise-flag-fixes-typos",
            "错别字，加 --allow-text-only",
            1,
        )
        restore()

        # ⑦ Context 段删行（判据不只对 Decision 生效）→ 报错
        rewrite(lambda text: text.replace("- context line two\n", ""))
        case("context-removal-flagged", 1, 'section="## Context"')
        restore()

        # ⑧ 段标题被改写 → 旧段整段消失 → 报错
        rewrite(lambda text: text.replace("## Consequences", "## Impact"))
        case("heading-rename-flagged", 1, 'section="## Consequences"')
        restore()

        # ⑨ 已提交（非工作区）的改动同样被拦：判据是 base 对工作区，不是 base 对 index
        rewrite(lambda text: text.replace("1. decision line one\n", ""))
        _git_ok(repo, "add", "-A")
        _git_ok(repo, "commit", "-qm", "feat(#999): tamper with an accepted ADR")
        case("committed-change-flagged", 1, 'section="## Decision"')
        _git_ok(repo, "reset", "-q", "--hard", "HEAD~1")
        restore()

        # ⑩ 豁免标记（带理由）→ 通过；只写标记不给理由 → 报错
        rewrite(
            lambda text: text.replace(
                "3. decision line three\n", ""
            )
            + "\n<!-- adr-immutable-exempt: fixing a dead link in the list above -->\n"
        )
        case("exempt-marker-passes", 0, "adr-immutable-exempt in effect")
        restore()

        rewrite(
            lambda text: text.replace("3. decision line three\n", "")
            + "\n<!-- adr-immutable-exempt: -->\n"
        )
        case("exempt-marker-empty-reason-flagged", 1, "reason_missing=1")
        restore()

        # ⑪ 围栏里的豁免标记不算数（示例文本不能被当成真实豁免）
        rewrite(
            lambda text: text.replace("3. decision line three\n", "")
            + "\n```markdown\n<!-- adr-immutable-exempt: example only -->\n```\n"
        )
        case("fenced-marker-still-flagged", 1, 'section="## Decision"')
        restore()

        # ⑫ 删掉整个 ADR 文件 → 报错（这是最彻底的「删行」）
        adr.unlink()
        case("deleted-adr-flagged", 1, "accepted ADR deleted |")
        restore()

        # ⑫b 纯重命名（内容不变）→ 放行 + 一条 note（编号连续性按票面「不做」排除）；
        #     重命名同时改了内容 → 仍按旧路径的段比对报错（内容规则不受改名影响）。
        _git_ok(repo, "mv", f"{ADR_DIR}/0001-selftest-fixture.md", f"{ADR_DIR}/0009-renamed.md")
        case("pure-rename-noted", 0, "renamed with unchanged content")
        restore()
        _git_ok(repo, "mv", f"{ADR_DIR}/0001-selftest-fixture.md", f"{ADR_DIR}/0009-renamed.md")
        (repo / ADR_DIR / "0009-renamed.md").write_text(
            FIXTURE_ADR.replace("3. decision line three\n", ""), encoding="utf-8"
        )
        _git_ok(repo, "add", "-A")
        case("rename-with-removal-flagged", 1, 'section="## Decision"')
        restore()

        # ⑬ docs/adr/ 之外的 markdown 不受影响
        (repo / "docs" / "notes.md").write_text("anything\n", encoding="utf-8")
        case("non-adr-docs-ignored", 0)
        (repo / "docs" / "notes.md").unlink()

        # ⑭ 离线降级：既无 origin/main 也无 main（分支名不同）→ 打印提示、exit 0
        offline = Path(tmp) / "offline"
        (offline / ADR_DIR).mkdir(parents=True)
        _git_ok(offline, "init", "-q", "-b", "work")
        _git_ok(offline, "config", "user.email", "selftest@example.com")
        _git_ok(offline, "config", "user.name", "selftest")
        (offline / ADR_DIR / "0001-selftest-fixture.md").write_text(
            FIXTURE_ADR, encoding="utf-8"
        )
        _git_ok(offline, "add", "-A")
        _git_ok(offline, "commit", "-qm", "chore(#999): offline fixture")
        (offline / ADR_DIR / "0001-selftest-fixture.md").write_text(
            FIXTURE_ADR.replace("3. decision line three\n", ""), encoding="utf-8"
        )
        proc = subprocess.run(
            [sys.executable, str(script), "--root", str(offline)],
            capture_output=True,
            text=True,
            errors="surrogateescape",
            check=False,
        )
        if proc.returncode != 0 or "SKIP" not in proc.stdout:
            failures.append(
                f"offline-degradation: expected rc=0 with a SKIP notice, "
                f"got rc={proc.returncode}: {(proc.stdout + proc.stderr).strip()}"
            )

        # ⑮ 显式 --base 不可解析 → 参数错误（退出码 2，不与「有违规」混淆）
        proc = subprocess.run(
            [sys.executable, str(script), "--root", str(repo), "--base", "no-such-ref"],
            capture_output=True,
            text=True,
            errors="surrogateescape",
            check=False,
        )
        if proc.returncode != 2:
            failures.append(
                f"unresolvable-explicit-base: expected rc=2, got {proc.returncode}: "
                f"{(proc.stdout + proc.stderr).strip()}"
            )

        # ⑯ 缺 git（PATH 里没有）→ 退出码 2，不是 traceback（文档承诺「2=环境错误」）
        bare = Path(tmp) / "nogit"
        bare.mkdir()
        env = {"PATH": str(bare), "SYSTEMROOT": os.environ.get("SYSTEMROOT", "")}
        proc = subprocess.run(
            [sys.executable, str(script), "--root", str(repo)],
            capture_output=True,
            text=True,
            errors="surrogateescape",
            check=False,
            env=env,
        )
        if proc.returncode != 2 or "Traceback" in proc.stderr:
            failures.append(
                f"missing-git: expected rc=2 without a traceback, got rc={proc.returncode}: "
                f"{proc.stderr.strip()[:300]}"
            )

        # ⑯b 已存在于 base 上的 `## Amend` 段被删行 → 报错。票面只允许「文末**新增**
        #     Amend」（ADDED），给已存在的 Amend 段整体豁免等于给决策内容开后门。
        amended = Path(tmp) / "amended"
        (amended / ADR_DIR).mkdir(parents=True)
        _git_ok(amended, "init", "-q", "-b", "main")
        _git_ok(amended, "config", "user.email", "selftest@example.com")
        _git_ok(amended, "config", "user.name", "selftest")
        amended_adr = amended / ADR_DIR / "0001-selftest-fixture.md"
        amended_adr.write_text(
            FIXTURE_ADR + "\n## Amend (#999): landed earlier\n\n- amend body one\n"
            "- amend body two\n",
            encoding="utf-8",
        )
        _git_ok(amended, "add", "-A")
        _git_ok(amended, "commit", "-qm", "chore(#999): amend baseline")
        _git_ok(amended, "switch", "-q", "-c", "feat/issue-999-amend")
        amended_adr.write_text(
            FIXTURE_ADR + "\n## Amend (#999): landed earlier\n\n- amend body one\n",
            encoding="utf-8",
        )
        proc = subprocess.run(
            [sys.executable, str(script), "--root", str(amended)],
            capture_output=True,
            text=True,
            errors="surrogateescape",
            check=False,
        )
        combined = proc.stdout + proc.stderr
        if proc.returncode != 1 or 'section="## Amend (#999): landed earlier"' not in combined:
            failures.append(
                f"existing-amend-removal: expected rc=1 flagging the existing Amend section, "
                f"got rc={proc.returncode}: {combined.strip()}"
            )

        # ⑯c 已存在的 Amend 段内追加行 → 报错（#951：已存在段一律逐行一致）
        amended_adr.write_text(
            FIXTURE_ADR + "\n## Amend (#999): landed earlier\n\n- amend body one\n"
            "- amend body two\n- amend body appended\n",
            encoding="utf-8",
        )
        proc = subprocess.run(
            [sys.executable, str(script), "--root", str(amended)],
            capture_output=True,
            text=True,
            errors="surrogateescape",
            check=False,
        )
        combined = proc.stdout + proc.stderr
        if (
            proc.returncode != 1
            or 'section="## Amend (#999): landed earlier" added_lines=1 removed_lines=0'
            not in combined
        ):
            failures.append(
                f"existing-amend-append: expected rc=1 flagging the appended line in the "
                f"existing Amend section, got rc={proc.returncode}: {combined.strip()}"
            )
        _git_ok(amended, "reset", "-q", "--hard", "HEAD")
        _git_ok(amended, "clean", "-qfd", ADR_DIR)

        # ⑯d #934 形态小夹具（自包含）：Decision 表格段追加一行 + 列表段追加一条说明
        #     → rc=1；恢复原文 + 文末新增 `## Amend (#999)` → rc=0。
        shape = Path(tmp) / "issue934"
        (shape / ADR_DIR).mkdir(parents=True)
        _git_ok(shape, "init", "-q", "-b", "main")
        _git_ok(shape, "config", "user.email", "selftest@example.com")
        _git_ok(shape, "config", "user.name", "selftest")
        shape_adr = shape / ADR_DIR / "0009-selftest-shape.md"
        shape_base = (
            "# ADR 0009: selftest #934 shape\n\n"
            "## Status\n\nAccepted\n\n"
            "## Context\n\n"
            "- context line one\n\n"
            "## Decision\n\n"
            "| frame | meaning |\n"
            "|---|---|\n"
            "| DZ_FRAME_TD_POSITION | position snapshot |\n"
            "\n"
            "- decision bullet one\n"
            "\n"
            "## Consequences\n\n"
            "- consequence line one\n"
        )
        shape_adr.write_text(shape_base, encoding="utf-8")
        _git_ok(shape, "add", "-A")
        _git_ok(shape, "commit", "-qm", "chore(#999): issue-934 shape baseline")
        _git_ok(shape, "switch", "-q", "-c", "feat/issue-999-shape")
        shape_adr.write_text(
            shape_base.replace(
                "| DZ_FRAME_TD_POSITION | position snapshot |\n",
                "| DZ_FRAME_TD_POSITION | position snapshot |\n"
                "| DZ_FRAME_TD_BANK_BALANCE | bank balance snapshot |\n",
            ).replace(
                "- decision bullet one\n",
                "- decision bullet one\n- a clarifying note appended in place\n",
            ),
            encoding="utf-8",
        )
        proc = subprocess.run(
            [sys.executable, str(script), "--root", str(shape)],
            capture_output=True,
            text=True,
            errors="surrogateescape",
            check=False,
        )
        combined = proc.stdout + proc.stderr
        if (
            proc.returncode != 1
            or 'section="## Decision" added_lines=2 removed_lines=0' not in combined
        ):
            failures.append(
                f"issue-934-shape-inline-append: expected rc=1 flagging both inline appends, "
                f"got rc={proc.returncode}: {combined.strip()}"
            )
        shape_adr.write_text(
            shape_base + "\n## Amend (#999): issue-934 shape\n\n"
            "- the mapping row and the note moved here\n",
            encoding="utf-8",
        )
        proc = subprocess.run(
            [sys.executable, str(script), "--root", str(shape)],
            capture_output=True,
            text=True,
            errors="surrogateescape",
            check=False,
        )
        combined = proc.stdout + proc.stderr
        if proc.returncode != 0 or "adr-immutable: OK" not in combined:
            failures.append(
                f"issue-934-shape-amend-at-end: expected rc=0, got rc={proc.returncode}: "
                f"{combined.strip()}"
            )

        # ⑰ `--help` 必须自己说明规则 / 豁免 / 离线降级（AC1）。也是「模块注释 vs --help
        #     两处判据」的漂移闸：改规则时两处一起改，漏一处这里就红。
        proc = subprocess.run(
            [sys.executable, str(script), "--help"],
            capture_output=True,
            text=True,
            errors="surrogateescape",
            check=False,
        )
        help_text = proc.stdout + proc.stderr
        if proc.returncode != 0:
            failures.append(f"help: expected rc=0, got {proc.returncode}")
        for needle in (
            "Status",            # 规则：Status 段不检查
            "Amend",             # 规则：文末新增 Amend 段放行
            "段内",              # 规则：段内追加也报错
            "文末",              # 规则：只允许文末新段
            "adr-immutable-exempt",  # 豁免：文件内标记
            "--allow-text-only",     # 豁免：窄口子
            "SKIP",              # 离线降级
            "退出码",              # 0/1/2 语义
        ):
            if needle not in help_text:
                failures.append(f"help: missing {needle!r} (rules/exemptions/offline must be documented)")

        # ⑰b 旧口径短语不得出现在 --help 或脚本源码中（拼接构造，避免自爆）。
        stale_phrases = (
            "纯追加" + "放行",
            "只拦删除" + "行",
            "删行报错" + " / 追加放行",
        )
        source_text = script.read_text(encoding="utf-8")
        for stale_phrase in stale_phrases:
            if stale_phrase in help_text:
                failures.append(f"help: stale rule phrase {stale_phrase!r} still present")
            if stale_phrase in source_text:
                failures.append(f"source: stale rule phrase {stale_phrase!r} still present")

    if failures:
        for failure in failures:
            print(f"selftest FAIL: {failure}", file=sys.stderr)
        return 1
    print("selftest ok: ADR immutability rules (inline append/removal/rewrite flagged in all "
          "existing non-Status sections incl. existing Amend, only trailing new sections "
          "allowed, Status exempt, marker + text-only + offline degradation)")
    return 0


def build_parser() -> argparse.ArgumentParser:
    return argparse.ArgumentParser(
        prog="check_adr_immutable.py",
        description=(
            "已 Accepted 的 ADR 不可删改（docs/agents/domain.md「本仓 ADR 规则」的机械守卫）。"
            "对 base 上已存在的 docs/adr/NNNN-*.md 按二级标题切段：只有 Status 段不检查，"
            "其他已存在段（含已存在的 Amend/修订 段）必须逐行一致——段内新增/删除/改写行"
            "都报错，段顺序不可变；只允许在文末新增段（含 ## Amend）。"
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "规则：\n"
            "  Status 段不检查（Supersedes 引用写在这里，增/删/改/位置都不查）；\n"
            "  其他已存在于 base 的段必须逐行一致：段内新增/删除/改写行都报错（含已存在的\n"
            "  Amend/修订 段）；已存在非 Status 段的相对顺序不可变；\n"
            "  只允许在所有已存在非 Status 段之后（文末）新增段（含 `## Amend (#<issue>)` /\n"
            "  `## 修订`）；插在正文中间的新段、在已有同名段之外再插同名段（重复标题）报错。\n"
            "豁免：\n"
            "  ADR 文件内写 <!-- adr-immutable-exempt: <理由> -->（理由不得为空，"
            "代码围栏里的标记不算）；\n"
            "  --allow-text-only 忽略空白/换行差异（只够覆盖重排，改字仍会被拦；"
            "顺序与新段位置检查照常执行）。\n"
            "离线降级：\n"
            "  只在 base 上已存在的 ADR 上判定；origin/main 与 main 都不可解析时打印 SKIP "
            "并 exit 0（浅克隆 / 纯离线）。\n"
            "退出码: 0=通过（含离线降级），1=有决策内容被改，2=参数或环境错误"
        ),
    )


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    parser.add_argument("--root", type=Path, default=DEFAULT_ROOT, help="repository root")
    parser.add_argument(
        "--base",
        default=None,
        help="base ref to compare against (default: origin/main, then main)",
    )
    parser.add_argument(
        "--allow-text-only",
        action="store_true",
        help="ignore whitespace-only line changes (reflow / re-indent)",
    )
    parser.add_argument("--selftest", action="store_true", help="run fixture-based selftest")
    args = parser.parse_args(argv)

    if args.selftest:
        return run_selftest()

    root = Path(args.root).resolve()
    try:
        return run(root, args.base, args.allow_text_only)
    except EnvError as exc:
        print(f"adr-immutable: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
