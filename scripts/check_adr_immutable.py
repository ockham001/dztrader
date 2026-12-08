#!/usr/bin/env python3
"""check_adr_immutable.py — 已 Accepted 的 ADR 不可删改的机械守卫（#687）

为什么需要：`AGENTS.md` §三「ADR」有一条硬约束——「一经 Accepted 不修改」，推翻要写新 ADR、
旧 ADR 只加 Supersedes 引用；唯一例外是修正失效链接与错别字。这条约束在本票之前**没有任何
机械守卫**（17 个 `scripts/check_*.py` 里没有 ADR 相关的），只能靠 review 人肉抓。#682 实测
就违反了它：ADR 0077 的 Decision 3 正文被从「7 处未接入」改写成「8 处已接入」，Standards 轴
审查才发现，之后按仓内先例（ADR 0006 / 0010 / 0051 的 `## Amend` 段）还原原文、变更移入文末
`## Amend (#682)`。

## 判据（可机械判定，不需要读懂语义）

按 Markdown 二级标题（`## `）切段，对**已经存在于 base 上**的 `docs/adr/NNNN-*.md`：

| 段 | 允许的改动 |
|---|---|
| `## Status` | 不检查（Supersedes 引用写在这里，是 AGENTS 的显式要求） |
| `## Amend*` / `## 修订*` | 不检查（本仓指定的变更记录位置，见「边界」） |
| 其他段（含文首 `# 标题`） | **删除行 → 报错**；纯追加放行 |

只认「删除行」不认「追加行」，这是票面拍板的取舍：删除意味着改变了原有决策的**表述**，追加
通常是补充说明；而且这条判据简单、在存量上误报为零（#687 实测：对 main 的 77 份 ADR 全绿）。

「纯追加」的两种形态都放行：段内追加（如 Consequences 多一条后果）、文末新增
`## Amend (#<issue>)` 段。文末新增**其他名字**的段同样是追加，一并放行——判据只问「有没有
删除行」，不问新增段叫什么。

段按标题文本配对（去掉首尾空白、合并内部空白、转小写），同名标题按出现次序配对。因此**改写
段标题**会被算成「旧段整段消失」→ 报错，这是有意的：标题也是这份决策的一部分。

## 边界：为什么 Amend 段整体豁免

Amend 段是这份 ADR 的**变更记录**，本来就是承载后续修订的地方——豁免它，才让「还原正文 +
变更移入 Amend」这条路可行（#682 的修正正是这么做的）。代价是：删掉或改写一个已存在的 Amend
段不会被拦。这个洞是有意的取舍：决策内容在 Context/Decision/Alternatives/Consequences 里，
删 Amend 不改变决策；真正的撤销要写新 ADR。

## 过度近似（有意）

本脚本**不判断「是不是错别字」**——那需要语义理解，必然误判（#535 的 `check_flow.py` 误拦
79% 的真实工单后被撤回，就是这个教训）。它只判断「非豁免段有没有删除行」，所以**合法的错别字
修正也会被拦**。两条放行路径：

1. ADR 文件内写豁免标记：`<!-- adr-immutable-exempt: <理由> -->`（理由不得为空；代码围栏里的
   标记不算数——围栏里可能只是示例文本）；
2. `--allow-text-only`：把两侧的空白差异归一化后重算——只够覆盖「行内容不变、仅空白/换行
   差异」的重排，改字仍然会被拦。票面明确了这一版「先做窄的」，够不着的部分走第 1 条。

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
"""

from __future__ import annotations

import argparse
import difflib
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]

ADR_DIR = "docs/adr"
# ADR 文件名约定：NNNN-<slug>.md（AGENTS §三「ADR」：编号只增不回收）。
ADR_NAME_RE = re.compile(r"^\d{4}-[^/]+\.md$")
HEADING_RE = re.compile(r"^##[ \t]+(.*?)[ \t]*$")
FENCE_RE = re.compile(r"^[ \t]*(```|~~~)")
EXEMPT_RE = re.compile(r"<!--[ \t]*adr-immutable-exempt[ \t]*:[ \t]*(?P<reason>.*?)[ \t]*-->")
# Status / Amend / 修订 段不参与删除判定（见模块注释的判据表）。
STATUS_HEADING_RE = re.compile(r"^status\b", re.IGNORECASE)
AMEND_HEADING_RE = re.compile(r"^(amend\b|修订)", re.IGNORECASE)

BASE_CANDIDATES = ("origin/main", "main")

HINT_LINES = (
    "提示：已 Accepted 的 ADR 不改正文。把变更写进文末 `## Amend (#<issue>)` 段；",
    "      若是修正失效链接或错别字，加 --allow-text-only 重跑并在报告里说明。",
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
        """Status / Amend / 修订 段不参与删除判定。"""
        if self.heading is None:
            return False
        return bool(
            STATUS_HEADING_RE.match(self.key) or AMEND_HEADING_RE.match(self.key)
        )


@dataclass
class Violation:
    path: str
    section: str
    removed_lines: int

    def render(self) -> str:
        return (
            f'error: accepted ADR decision content changed | path={self.path} '
            f'section="{self.section}" removed_lines={self.removed_lines}'
        )


def _git(root: Path, *args: str) -> tuple[int, str, str]:
    proc = subprocess.run(
        ["git", "-C", str(root), *args],
        capture_output=True,
        text=True,
        errors="surrogateescape",
        check=False,
    )
    return proc.returncode, proc.stdout, proc.stderr


def _norm_key(text: str) -> str:
    """段标题的配对键：合并内部空白 + 转小写（CJK 不受影响）。"""
    return re.sub(r"\s+", " ", text).strip().lower()


def split_sections(text: str) -> list[Section]:
    """按 `## ` 切段；代码围栏里的 `## ` 不算标题（否则围栏里的示例会切错段）。"""
    sections: list[Section] = [Section(key="", heading=None)]
    in_fence = False
    fence_marker = ""
    for line in text.splitlines():
        fence = FENCE_RE.match(line)
        if fence:
            if not in_fence:
                in_fence = True
                fence_marker = fence.group(1)
            elif fence.group(1) == fence_marker:
                in_fence = False
            sections[-1].lines.append(line)
            continue
        if not in_fence:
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


def _keyed(sections: list[Section]) -> dict[tuple[str, int], Section]:
    """`(标题键, 第几次出现)` → 段。同名标题（如两次 `## Amend`）按次序配对。"""
    seen: dict[str, int] = {}
    keyed: dict[tuple[str, int], Section] = {}
    for section in sections:
        occurrence = seen.get(section.key, 0)
        seen[section.key] = occurrence + 1
        keyed[(section.key, occurrence)] = section
    return keyed


def _normalize(lines: list[str]) -> list[str]:
    """`--allow-text-only`：抹掉全部空白后比较（`git diff --ignore-whitespace` 的口径）。"""
    normalized = (re.sub(r"\s+", "", line) for line in lines)
    return [line for line in normalized if line]


def _removed_lines(base: list[str], new: list[str]) -> int:
    """base 侧被删除/替换掉的行数（difflib 的 delete + replace 左半）。"""
    matcher = difflib.SequenceMatcher(None, base, new, autojunk=False)
    removed = 0
    for tag, i1, i2, _j1, _j2 in matcher.get_opcodes():
        if tag in ("delete", "replace"):
            removed += i2 - i1
    return removed


def find_exempt_reason(text: str) -> tuple[bool, str]:
    """返回 (是否写了标记, 理由)。理由为空视为写了标记但理由缺失。"""
    found = False
    reason = ""
    in_fence = False
    fence_marker = ""
    for line in text.splitlines():
        fence = FENCE_RE.match(line)
        if fence:
            if not in_fence:
                in_fence = True
                fence_marker = fence.group(1)
            elif fence.group(1) == fence_marker:
                in_fence = False
            continue
        if in_fence:
            continue
        marker = EXEMPT_RE.search(line)
        if marker is not None:
            found = True
            reason = marker.group("reason").strip()
    return found, reason


def check_adr(
    path: str, base_text: str, new_text: str, allow_text_only: bool
) -> list[Violation]:
    """比对同一份 ADR 的 base 与现状，返回各段的删除行违规。"""
    base_sections = split_sections(base_text)
    new_by_key = _keyed(split_sections(new_text))
    violations: list[Violation] = []
    seen: dict[str, int] = {}
    for base_section in base_sections:
        occurrence = seen.get(base_section.key, 0)
        seen[base_section.key] = occurrence + 1
        if base_section.exempt():
            continue
        new_section = new_by_key.get((base_section.key, occurrence))
        removed = (
            len(base_section.lines)
            if new_section is None
            else _removed_lines(
                _normalize(base_section.lines)
                if allow_text_only
                else base_section.lines,
                _normalize(new_section.lines)
                if allow_text_only
                else new_section.lines,
            )
        )
        if removed:
            violations.append(
                Violation(path=path, section=base_section.display, removed_lines=removed)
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


def detect(root: Path, base: str, allow_text_only: bool) -> tuple[list[str], list[str]]:
    """返回 (违规行, 提示行)。只处理 base 上已存在、且本次确实改动了的 ADR。"""
    existing = base_adr_paths(root, base)
    violations: list[str] = []
    notes: list[str] = []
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
            violation.render()
            for violation in check_adr(old_path, base_text, new_text, allow_text_only)
        )
    return violations, notes


def run(
    root: Path, base_arg: str | None, allow_text_only: bool, out=sys.stdout, err=sys.stderr
) -> int:
    base = resolve_base(root, base_arg)
    if base is None:
        # 离线 / 浅克隆：没有基线就没有判据。不判红，但必须说清为什么跳过。
        print(
            "adr-immutable: SKIP - no base ref resolvable "
            "(tried origin/main and main; check an ADR change needs a base to compare)",
            file=out,
        )
        return 0

    violations, notes = detect(root, base, allow_text_only)
    for note in notes:
        print(note, file=out)
    for line in violations:
        print(line, file=out)

    if violations:
        for hint in HINT_LINES:
            print(hint, file=err)
        print(
            f"adr-immutable: FAIL | violations={len(violations)} base={base}",
            file=err,
        )
        return 1

    print(f"adr-immutable: OK | base={base} adrs={len(base_adr_paths(root, base))}", file=out)
    return 0


def _git_ok(repo: Path, *args: str) -> str:
    proc = subprocess.run(
        ["git", "-C", str(repo), *args],
        capture_output=True,
        text=True,
        errors="surrogateescape",
        check=False,
    )
    if proc.returncode != 0:
        raise EnvError(f'git {" ".join(args)} failed | error="{proc.stderr.strip()}"')
    return proc.stdout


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
    """临时 git 仓库夹具：先红后绿，锁住「删行报错 / 追加放行 / 豁免 / 离线降级」形态。"""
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

        def restore() -> None:
            # `--hard HEAD` 而非 `checkout --`：夹具里有 `git mv` + `git add` 的用例，
            # 只用 checkout 恢复工作区会把**已暂存的改名**留在 index 里，后续用例全被污染。
            _git_ok(repo, "reset", "-q", "--hard", "HEAD")
            _git_ok(repo, "clean", "-qfd", ADR_DIR)

        def rewrite(mutate) -> None:  # noqa: ANN001 - 夹具里的短 helper
            adr.write_text(mutate(FIXTURE_ADR), encoding="utf-8")

        # ① 改 Decision 段删行 → 报错
        rewrite(lambda text: text.replace("3. decision line three\n", ""))
        case("decision-removal-flagged", 1, 'section="## Decision" removed_lines=1')
        restore()

        # ② 只改 Status 段（Supersedes 引用是 AGENTS 的显式要求）→ 通过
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

        # ④ 纯追加 Consequences 一行 → 通过
        rewrite(
            lambda text: text.replace(
                "- consequence line one\n",
                "- consequence line one\n- consequence line two\n",
            )
        )
        case("consequences-append-passes", 0)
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

    if failures:
        for failure in failures:
            print(f"selftest FAIL: {failure}", file=sys.stderr)
        return 1
    print("selftest ok: ADR immutability rules (removal flagged, append allowed, "
          "Status/Amend exempt, marker + offline degradation)")
    return 0


def build_parser() -> argparse.ArgumentParser:
    return argparse.ArgumentParser(
        prog="check_adr_immutable.py",
        description=(
            "已 Accepted 的 ADR 不可删改（AGENTS §三「ADR」的机械守卫）。"
            "对 base 上已存在的 docs/adr/NNNN-*.md 按二级标题切段：Status 与 Amend/修订 段"
            "不检查，其他段「删除行 → 报错」，纯追加放行。"
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "豁免：\n"
            "  ADR 文件内写 <!-- adr-immutable-exempt: <理由> -->（理由不得为空，"
            "代码围栏里的标记不算）；\n"
            "  --allow-text-only 忽略空白/换行差异（只够覆盖重排，改字仍会被拦）。\n"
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
