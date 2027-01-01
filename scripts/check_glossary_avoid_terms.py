#!/usr/bin/env python3
"""check_glossary_avoid_terms.py — GLOSSARY 避免词机械检查（#915 / #1081）

## 为什么需要

#906 首轮 Standards 审查的唯一 BLOCKING 是术语漂移：17 处把 `GLOSSARY.md` 定义的
「假 CTP 库」写成了被标记为 `_避免_` 的旧称。这类漂移编译、单测、docs links 都拦不住，
只能在 review 里靠人眼碰见；而 `GLOSSARY.md` 的 `_避免_` 行只是给人看的规范，不是可执行
检查。

本检查器只做**显式高信号词表**的机械拦截，刻意**不**自动全量启用 `GLOSSARY.md` 的
`_避免_` 词表：其中大量词是通用技术名词或短语，在正常
文本里有合法用法，全量启用会制造海量误报与绕过性改写。`ENFORCED` 词表只收语义无歧义、
出现即应改的高信号避免词；**词表增补是人工决定**，每条都对应 `GLOSSARY.md` 的词条
（假 CTP 库 / 测试后端 / 固定核心列），维护时对照词条的 `_避免_` 行取舍，不在这里抄全量词表。

## 词表与扫描面（#1081）

- **全仓词表 `ENFORCED`**（`假 CTP 库` / `测试后端` / `固定核心列` 词条的 `_避免_` 旧称，8 词）：
  扫描全部 tracked 文本文件，口径同 #915，**未削弱**。其中「固定核心列」旧口径（#1385）为
  `不可隐藏 / 排序`、`不可隐藏/排序`、`不可隐藏或排序`、`不可隐藏 / 不可排序` 四个变体，建议词
  指向新口径「不可隐藏 / 不可调整列顺序（列顺序）；可参与行排序」；合法新口径
  `不可隐藏 / 调整列顺序`、`不可隐藏、不可调整列顺序`、`不可隐藏或调整列顺序` 与「不可排序列
  （工具列 / 操作列）无排序入口」「管理员操作列无行排序入口」不含这些旧口径短语，不误报。
- **代码路径限定词表 `CODE_PATH_ENFORCED`**（`策略名` -> `策略 ID`，来自 `GLOSSARY.md`
  「策略」词条 `_避免_` 行）：**只扫代码路径** `apps/`、`libs/`、`strategies/` 下的
  tracked 文本文件。选择限定扫描面而不是「全仓 + 文件级豁免」的理由：`GLOSSARY.md`
  正文的「仓库内没有『策略名』一说」、`docs/frame_contracts/{general,strategy}.md` 的
  同义否定性表述，以及不可变 ADR 0066 / 0090 的既有行都是合法且必须保留的（ADR 不允许
  改）；限定到代码路径后它们天然不误报，也不引入静默绕过。`scripts/` 不在扫描面内
  （检查器自身与自测夹具必然写出该词字面量，且本票没有 `scripts/` 存量的清理诉求）。
- 匹配/输出/退出码口径不变：`file:line: <term> -> <建议词>`，任一命中 exit 1；0 命中
  exit 0 并打印 `OK: <N> tracked text file(s) scanned, 0 avoided-term hits`。`<N>` 仍是
  全部被扫描的 tracked 文本文件数（含不在代码路径、不参与代码路径词表扫描的文件）。

## 判定口径

- 扫描面：`git ls-files -z` 列出的 tracked 文本文件（路径相对仓库根）。只扫版本控制内
  的文件，天然跳过 build/、install/、.cache/ 等运行产物。
- 词表生效面：全仓词表对每个被扫描文件生效；代码路径限定词表只对
  `apps/`、`libs/`、`strategies/` 前缀的文件生效（`CODE_PATH_PREFIXES`）。
- 排除：`third_party/` 前缀（vendored 厂商源码/文档）；二进制文件（读 bytes 含 NUL 或
  UTF-8 解码失败即视为非文本跳过）；检查器自身（`CHECKER_REL_PATH`，与
  `scripts/check_docs_links.py` 的 `CHECKER_REL_PATH` 同形态——本脚本的 `ENFORCED`
  表与模块注释必须逐字写出这些避免词，不排除自己就会永远自红）。
- GLOSSARY 豁免：`GLOSSARY.md` 中**以 `_避免_` 开头的行**整行跳过——那是词表本身要
  列举的禁用词，必须允许出现；`GLOSSARY.md` 的其它行照常扫描（定义/正文里误用避免词
  仍会报）。
- 匹配：按行做**字面子串**匹配（区分大小写、不解析词边界）；每行每个命中词报一条，
  同行的多个命中词按词名字典序，总体按 file、line、term 稳定排序。
- 命中输出逐字为 `file:line: <term> -> <建议词>`（一行一命中）；任一命中 exit 1。
  0 命中 exit 0，并打印 `OK: <N> tracked text file(s) scanned, 0 avoided-term hits`。

## 已知边界（有意不检查）

- 不做语义/上下文判断：合法引用（例如解释「为什么不用某个旧称」）同样命中，也没有
  文件级豁免标记——确有需要时按 `ENFORCED` 的人工流程调整词表，不留静默绕过口。
- 只检查当前 tracked 文件；未 `git add` 的新文件与 `.cache/` 等未跟踪文件不扫。
- 只匹配 `ENFORCED` 显式词表：`GLOSSARY.md` 「假 CTP 库」/「测试后端」/「固定核心列」词条
  `_避免_` 行里未进 `ENFORCED` 的词（如 `模拟柜台` / `模拟器` / `mock server`——其中
  `模拟柜台` 当前在 THIRD_PARTY_NOTICES.md 与一个测试注释里仍有非漂移用法）不拦，仍靠人工核对。
- 固定核心列旧口径按**字面子串**命中，不做上下文判断；`不可隐藏` 单独出现（冻结 / 列设置
  说明里的合法用法）不命中；合法新口径 `不可隐藏 / 调整列顺序` 等不命中。
- `CODE_PATH_ENFORCED` 的「策略名」只扫代码路径：`docs/`、`GLOSSARY.md`、`scripts/` 中
  的合法否定性表述或引用不报；其它 `_避免_` 词同样不自动展开，仍靠人工核对。

## 用法

  python3 scripts/check_glossary_avoid_terms.py              # 扫本仓 tracked 文本文件
  python3 scripts/check_glossary_avoid_terms.py --root <dir> # 覆盖仓库根（selftest/手工红绿）
  python3 scripts/check_glossary_avoid_terms.py --selftest   # 检查器自测（临时夹具，不碰工作区）

退出码: 0=通过, 1=命中避免词, 2=参数或环境错误（`--root` 不存在 / `git ls-files` 失败）
"""

from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]

# 检查器自身（#915）：ENFORCED 必须逐字写出避免词，不排除自己就必然自红；
# 与 scripts/check_docs_links.py 的 CHECKER_REL_PATH 同形态。
CHECKER_REL_PATH = "scripts/check_glossary_avoid_terms.py"
# GLOSSARY 的 `_避免_` 行是词表本身的禁用词清单，按行豁免；其它行照常扫描。
GLOSSARY_REL_PATH = "GLOSSARY.md"
AVOID_LINE_PREFIX = "_避免_"
# vendored 第三方目录：厂商文档/源码不在本仓术语口径的机械门禁范围。
EXCLUDED_PREFIXES = ("third_party/",)
# 代码路径限定词表的生效前缀（#1081）：只有这些路径参与额外词表扫描。
CODE_PATH_PREFIXES = ("apps/", "libs/", "strategies/")

# 固定核心列旧口径（#1385）统一建议词：列顺序不可调整（不可隐藏 / 不可调整列顺序）、
# 固定核心列可参与行排序；四个旧口径变体共用它。
FIXED_CORE_COLUMN_OLD_WORDING_SUGGESTION = "不可隐藏 / 不可调整列顺序（列顺序）；可参与行排序"

# 显式高信号避免词表：term -> 建议词（GLOSSARY.md 词条 `**<建议词>**`）。
# 增补是**人工决定**：先对照 GLOSSARY.md 词条（「假 CTP 库」/「测试后端」/「固定核心列」）
# 的 `_避免_` 行确认语义无歧义，再确认全仓没有中性/合法用法；不要自动展开 `_避免_` 全量清单。
# 刻意未收录「模拟柜台」「模拟器」「mock server」：#906 试点 seed 只提这 4 个，且
# 「模拟柜台」当前在 THIRD_PARTY_NOTICES.md 与一个测试注释里仍有非漂移用法。
# 本文件必然写出这些词的字面量（词表定义 + selftest 夹具），故扫描时自排除；复核全仓
# 无残留时 `git grep` 也需同样排除本文件（见 CHECKER_REL_PATH）。
ENFORCED: dict[str, str] = {
    "假库": "假 CTP 库",
    "mock 库": "假 CTP 库",
    "stub 库": "假 CTP 库",
    "假柜台": "测试后端",
    "不可隐藏 / 排序": FIXED_CORE_COLUMN_OLD_WORDING_SUGGESTION,
    "不可隐藏/排序": FIXED_CORE_COLUMN_OLD_WORDING_SUGGESTION,
    "不可隐藏或排序": FIXED_CORE_COLUMN_OLD_WORDING_SUGGESTION,
    "不可隐藏 / 不可排序": FIXED_CORE_COLUMN_OLD_WORDING_SUGGESTION,
}

# 代码路径限定词表（#1081）：term -> 建议词（GLOSSARY.md「策略」词条 `_避免_` 行的
# 策略身份旧称）。只在 apps/ libs/ strategies/ 扫描；原因见模块 docstring「词表与扫描面」。
# 不在这里展开其它 `_避免_` 词。
CODE_PATH_ENFORCED: dict[str, str] = {
    "策略名": "策略 ID",
}


@dataclass(frozen=True)
class Hit:
    """一处避免词命中。"""

    path: str
    line: int
    term: str
    suggestion: str

    def render(self) -> str:
        return f"{self.path}:{self.line}: {self.term} -> {self.suggestion}"


def tracked_files(root: Path) -> list[str]:
    """仓库 tracked 文件列表（相对仓库根，已按 git 输出顺序）。"""
    out = subprocess.run(
        ["git", "-C", str(root), "ls-files", "-z"],
        capture_output=True,
        check=True,
    ).stdout
    return [name for name in out.decode("utf-8").split("\0") if name]


def is_excluded(rel: str) -> bool:
    """检查器自身与 third_party/ 不进入扫描面。"""
    if rel == CHECKER_REL_PATH:
        return True
    return any(rel.startswith(prefix) for prefix in EXCLUDED_PREFIXES)


def is_code_path(rel: str) -> bool:
    """是否位于代码路径（决定 CODE_PATH_ENFORCED 词表是否生效）。"""
    return any(rel.startswith(prefix) for prefix in CODE_PATH_PREFIXES)


def read_text_or_none(path: Path) -> str | None:
    """读 UTF-8 文本；含 NUL 或解码失败的二进制文件返回 None（跳过）。"""
    try:
        data = path.read_bytes()
    except OSError:
        return None
    if b"\x00" in data:
        return None
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        return None


def scan_text(rel: str, text: str) -> list[Hit]:
    """按行扫描一个文本文件的避免词命中。"""
    terms = dict(ENFORCED)
    if is_code_path(rel):
        terms.update(CODE_PATH_ENFORCED)
    ordered_terms = sorted(terms)
    hits: list[Hit] = []
    for lineno, line in enumerate(text.splitlines(), 1):
        # GLOSSARY.md 的 `_避免_` 行是官方禁用词清单，整行豁免；其它行照常扫描。
        if rel == GLOSSARY_REL_PATH and line.startswith(AVOID_LINE_PREFIX):
            continue
        for term in ordered_terms:
            if term in line:
                hits.append(Hit(rel, lineno, term, terms[term]))
    return hits


def scan(root: Path) -> tuple[list[Hit], int]:
    """扫描 root 仓库全部 tracked 文本文件，返回 (稳定排序的命中, 扫描文件数)。"""
    rels = sorted(rel for rel in tracked_files(root) if not is_excluded(rel))
    hits: list[Hit] = []
    scanned = 0
    for rel in rels:
        text = read_text_or_none(root / rel)
        if text is None:
            continue
        scanned += 1
        hits.extend(scan_text(rel, text))
    hits.sort(key=lambda hit: (hit.path, hit.line, hit.term))
    return hits, scanned


def report(hits: list[Hit], scanned: int) -> int:
    if hits:
        for hit in hits:
            print(hit.render())
        return 1
    print(f"OK: {scanned} tracked text file(s) scanned, 0 avoided-term hits")
    return 0


def _init_repo(base: Path, files: dict[str, str | bytes]) -> Path:
    """在 base 建一个最小 git 仓库并把 files 加入 index（供 selftest 用）。"""
    for rel, content in files.items():
        path = base / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(content, bytes):
            path.write_bytes(content)
        else:
            path.write_text(content, encoding="utf-8")
    subprocess.run(["git", "init", "-q"], cwd=base, check=True)
    subprocess.run(["git", "add", "-A"], cwd=base, check=True)
    return base


def _run_checker(root: Path) -> subprocess.CompletedProcess[str]:
    """以子进程跑本检查器，拿真实退出码与 stdout/stderr。"""
    return subprocess.run(
        [sys.executable, str(Path(__file__).resolve()), "--root", str(root)],
        capture_output=True,
        text=True,
    )


def selftest() -> int:
    """检查器自测：临时 git 仓库夹具，断言真实退出码与逐行输出。

    覆盖：① 命中报红且输出逐字为 `file:line: term -> suggestion`（含排序）
    ② GLOSSARY.md 的 `_避免_` 行豁免 ③ 非 `_避免_` 行在 GLOSSARY.md 仍报
    ④ 建议词与正常词/未收录同义词不误报 ⑤ 0 命中绿 ⑥ third_party/、二进制、
    解码失败与检查器自身被排除 ⑦ 非 GLOSSARY 文件里以 `_避免_` 开头的行不豁免。
    ⑧ 代码路径 `apps/`/`libs/`/`strategies/` 命中「策略名」报红并输出 `策略 ID`
    ⑨ 建议词「策略 ID」不误报 ⑩ `策略名` 在 docs/ADR/GLOSSARY/scripts 不报。
    ⑪ 固定核心列旧口径四变体命中报红并输出统一建议词 ⑫ 新口径与 `_避免_` 行不误报。
    失败项逐条打印后 exit 1。
    """
    failures: list[str] = []
    case_count = 0

    def check(
        name: str,
        files: dict[str, str | bytes],
        expected_rc: int,
        expected_stdout: list[str] | None = None,
    ) -> None:
        nonlocal case_count
        case_count += 1
        with tempfile.TemporaryDirectory() as tmp:
            root = _init_repo(Path(tmp), files)
            proc = _run_checker(root)
            actual_lines = proc.stdout.splitlines()
            ok = proc.returncode == expected_rc
            if expected_stdout is not None:
                ok = ok and actual_lines == expected_stdout
            if not ok:
                failures.append(
                    f"case {case_count} ({name}): expected rc={expected_rc}, "
                    f"stdout={expected_stdout!r}; got rc={proc.returncode}, "
                    f"stdout={actual_lines!r}, stderr={proc.stderr.strip()!r}"
                )

    # ① 命中报红：四个显式词各命中一次；同文件同行按 term 排序，总体按 file/line 排。
    check(
        "hits red with exact file:line: term -> suggestion output",
        {
            "docs/guide.md": "正常文字\n这里说假库和 stub 库\n",
            "src/fake.cpp": "// mock 库\n// 假柜台\n",
        },
        expected_rc=1,
        expected_stdout=[
            "docs/guide.md:2: stub 库 -> 假 CTP 库",
            "docs/guide.md:2: 假库 -> 假 CTP 库",
            "src/fake.cpp:1: mock 库 -> 假 CTP 库",
            "src/fake.cpp:2: 假柜台 -> 测试后端",
        ],
    )

    # ② GLOSSARY.md 的 `_避免_` 行整行豁免（同一行不报）。
    check(
        "GLOSSARY _避免_ lines exempt",
        {
            GLOSSARY_REL_PATH: (
                "**假 CTP 库**：\n"
                "仅链接进测试二进制的替身。\n"
                "_避免_：假库、mock 库、模拟柜台、stub 库\n"
                "\n"
                "**测试后端**：\n"
                "按协议生成响应的部分。\n"
                "_避免_：模拟器、假柜台、mock server\n"
            ),
        },
        expected_rc=0,
        expected_stdout=["OK: 1 tracked text file(s) scanned, 0 avoided-term hits"],
    )

    # ③ GLOSSARY.md 非 `_避免_` 行仍会被报。
    check(
        "GLOSSARY non-_避免_ line still reported",
        {
            GLOSSARY_REL_PATH: (
                "**测试后端**：\n"
                "正文里误写了假库。\n"
                "_避免_：模拟器、假柜台、mock server\n"
            ),
        },
        expected_rc=1,
        expected_stdout=["GLOSSARY.md:2: 假库 -> 假 CTP 库"],
    )

    # ④ 建议词、正常词与未收录的同义词不误报（含 GLOSSARY 词条已列的其它 `_避免_` 词）。
    check(
        "suggestion terms, normal words and unenforced synonyms clean",
        {
            "docs/terms.md": (
                "假 CTP 库与测试后端是推荐术语。\n"
                "模拟柜台、模拟器、mock server 不在显式词表内。\n"
            ),
        },
        expected_rc=0,
        expected_stdout=["OK: 1 tracked text file(s) scanned, 0 avoided-term hits"],
    )

    # ⑤ 0 命中绿：计数按 tracked 文本文件数，不含被排除项。
    check(
        "zero hits green",
        {
            "README.md": "普通文档。\n",
            "src/main.cpp": "int main() { return 0; }\n",
        },
        expected_rc=0,
        expected_stdout=["OK: 2 tracked text file(s) scanned, 0 avoided-term hits"],
    )

    # ⑥ third_party/、含 NUL 的二进制、非 UTF-8 文件与检查器自身都被排除。
    check(
        "third_party, binary, bad-utf8 and checker itself excluded",
        {
            "README.md": "clean\n",
            "third_party/vendor/notes.txt": "假库\n",
            "assets/blob.bin": b"\x00\xe5\x81\x87\xe5\xba\x93\n",
            "assets/badutf8.bin": b"\xff\xfe\xe5\x81\x87\xe5\xba\x93\n",
            CHECKER_REL_PATH: "假库\n",
        },
        expected_rc=0,
        expected_stdout=["OK: 1 tracked text file(s) scanned, 0 avoided-term hits"],
    )

    # ⑦ 豁免只适用于 GLOSSARY.md：非 GLOSSARY 文件里的 `_避免_` 行照常报（防止把豁免
    # 放宽成全局或按子串匹配时测试仍全绿）。
    check(
        "non-GLOSSARY _避免_ line still reported",
        {
            "docs/other.md": "_避免_：假库\n",
        },
        expected_rc=1,
        expected_stdout=["docs/other.md:1: 假库 -> 假 CTP 库"],
    )

    # ⑧ 代码路径限定词表：apps/ libs/ strategies/ 下命中 `策略名` 报红，输出逐字
    #    `file:line: 策略名 -> 策略 ID`，并按 file/line 稳定排序。
    check(
        "code-path 策略名 hits red with 策略 ID suggestion",
        {
            "apps/foo.cpp": "// 裸策略名\n",
            "libs/bar.h": "// 策略名\n",
            "strategies/demo/stg_demo.cpp": "// 本策略名\n",
        },
        expected_rc=1,
        expected_stdout=[
            "apps/foo.cpp:1: 策略名 -> 策略 ID",
            "libs/bar.h:1: 策略名 -> 策略 ID",
            "strategies/demo/stg_demo.cpp:1: 策略名 -> 策略 ID",
        ],
    )

    # ⑨ 建议词「策略 ID」及由其衍生的表述不误报。
    check(
        "策略 ID suggestion term clean in code paths",
        {
            "apps/foo.cpp": "// 策略 ID / 裸策略 ID / stg.<策略 ID>\n",
            "strategies/demo/stg_demo.cpp": "// 策略 ID 自动关联（取自 ctx）\n",
        },
        expected_rc=0,
        expected_stdout=["OK: 2 tracked text file(s) scanned, 0 avoided-term hits"],
    )

    # ⑩ `策略名` 只在代码路径扫描：GLOSSARY.md 正文/_避免_行、不可变 ADR 既有行、
    #    frame_contracts 否定性表述、其它 docs/ 与 scripts/ 不报；既有 4 词照旧全仓（① 覆盖）。
    check(
        "策略名 only scanned in code paths (docs/ADR/GLOSSARY/scripts exempt)",
        {
            GLOSSARY_REL_PATH: (
                "仓库内没有「策略名」一说。\n"
                "_避免_：策略名、display_name、算法、机器人、bot\n"
            ),
            "docs/adr/0066-webui-product-boundary-ops-manual-orders.md": "以运行中策略名下单\n",
            "docs/adr/0090-strategy-management-and-strategy-library.md": "无「策略名」\n",
            "docs/frame_contracts/general.md": "策略只有策略 ID，无「策略名」\n",
            "docs/frame_contracts/strategy.md": "无「策略名」/display_name\n",
            "docs/other.md": "策略名\n",
            "scripts/helper.py": "# 策略名\n",
            "third_party/vendor/x.h": "策略名\n",
        },
        expected_rc=0,
        expected_stdout=["OK: 7 tracked text file(s) scanned, 0 avoided-term hits"],
    )

    # ⑪ 固定核心列旧口径短语（#1385）：四个显式变体各命中一次，输出逐字
    #    `file:line: term -> suggestion`，按 file/line 稳定排序。
    fixed_core_suggestion = "不可隐藏 / 不可调整列顺序（列顺序）；可参与行排序"
    check(
        "fixed-core-column old wording hits red",
        {
            "docs/old.md": (
                "固定核心列不可隐藏 / 排序\n"
                "不进列设置、不可隐藏或排序\n"
                "不进对话框、不可隐藏 / 不可排序\n"
                "无空格写法不可隐藏/排序\n"
            ),
        },
        expected_rc=1,
        expected_stdout=[
            f"docs/old.md:1: 不可隐藏 / 排序 -> {fixed_core_suggestion}",
            f"docs/old.md:2: 不可隐藏或排序 -> {fixed_core_suggestion}",
            f"docs/old.md:3: 不可隐藏 / 不可排序 -> {fixed_core_suggestion}",
            f"docs/old.md:4: 不可隐藏/排序 -> {fixed_core_suggestion}",
        ],
    )

    # ⑫ 合法新口径不误报：不可隐藏 / 不可调整列顺序（列顺序）、不可隐藏、不可调整列顺序、
    #    不可排序列（工具列 / 操作列）无排序入口、管理员操作列无行排序入口，以及
    #    GLOSSARY 固定核心列词条 `_避免_` 行（含旧口径字面量）均不进命中。
    check(
        "fixed-core-column new wording and _避免_ line clean",
        {
            GLOSSARY_REL_PATH: (
                "**固定核心列**：\n"
                "不进入列设置、不可隐藏 / 不可调整列顺序（列顺序）的列；固定核心列可参与行排序。\n"
                "不可隐藏、不可调整列顺序。\n"
                "不可隐藏 / 调整列顺序（列顺序）。\n"
                "不可隐藏或调整列顺序。\n"
                "_避免_：核心列、固定列、冻结列、不可隐藏 / 排序、不可隐藏/排序、"
                "不可隐藏或排序、不可隐藏 / 不可排序\n"
            ),
            "docs/guide.md": (
                "不可排序列（工具列 / 操作列）无排序入口\n"
                "管理员操作列无行排序入口\n"
                "固定核心列可参与行排序，但仍不进入列设置、不可隐藏 / 调整列顺序\n"
            ),
        },
        expected_rc=0,
        expected_stdout=["OK: 2 tracked text file(s) scanned, 0 avoided-term hits"],
    )

    if failures:
        for failure in failures:
            print(f"selftest FAIL: {failure}")
        return 1
    print(
        f"selftest OK: {case_count} cases (hits red / GLOSSARY _避免_ exemption / "
        "non-_避免_ line still reported / suggestions and normal words clean / "
        "zero-hit green / third_party+binary+self excluded / "
        "non-GLOSSARY _避免_ line reported / 策略名 code-path hits / "
        "策略 ID suggestion clean / 策略名 docs+ADR+scripts scope exempt / "
        "固定核心列旧口径 hits / 固定核心列新口径 clean)"
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=DEFAULT_ROOT,
                        help="仓库根目录（默认：脚本所在仓库）")
    parser.add_argument("--selftest", action="store_true",
                        help="检查器自测（临时夹具，不碰工作区）")
    args = parser.parse_args()

    if args.selftest:
        return selftest()

    root = args.root.resolve()
    if not root.is_dir():
        print(f"error: root is not a directory: {root}", file=sys.stderr)
        return 2
    try:
        hits, scanned = scan(root)
    except (OSError, subprocess.CalledProcessError) as exc:
        print(f"error: git ls-files failed under {root}: {exc}", file=sys.stderr)
        return 2
    return report(hits, scanned)


if __name__ == "__main__":
    sys.exit(main())
