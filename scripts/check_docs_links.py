#!/usr/bin/env python3
"""Check Markdown internal links: relative-path existence, heading anchors,
backticked repo-path existence, and backticked code-symbol existence.

Usage: python scripts/check_docs_links.py [files...]
       python scripts/check_docs_links.py --selftest   # 检查器自测（临时目录，不碰工作区）
Default file set: tracked *.md (git ls-files). Exit 1 on any broken link.

Skipped: absolute URLs (http/https/mailto) and links into local-only archives
(docs/plans/, docs/specs/, docs/superpowers/) which are not version-controlled.

符号检查（issue #191）：活跃文档里反引号包裹的 snake_case 标识符必须是代码里存在的
符号。复盘 #158-#161 发现「文档仍列已删除函数」（#161 第 2 轮审查 HARD）反复出现；
路径检查只能覆盖文件名，覆盖不到符号名。

源码注释契约引用（issue #221）：apps/、libs/ 源码注释里的显式契约引用
（`契约 <name> §N` / `《帧契约：<name>》§N` / `总则 §N`）必须指向存在的契约且该契约声明了
这个编号小节。字符串/字符/原始字符串字面量以及代码本身不算注释——#207 的 blocking
finding 是 `stores/logs.ts` 注释引用 `契约 strategy §5`（该契约根本没有编号小节），
旧的「只扫 *.md」检查覆盖不到代码注释。

计划符号（issue #260）：契约先行流程里，先写进契约、代码尚未落地的名字会被上面的符号
检查误判成漂移。docs/frame_contracts/ 下的文件可用
<!-- pending-symbol: <name> (#<issue>) --> 标注待实现符号：标注只豁免**本文件**里同名
反引号符号的缺失错误，检查器同时汇总打印待实现清单；符号实现落地后标注必须移除（否则
报 stale 标注错误），标记出现在其它活跃文档或标注格式非法同样报错。判定口径、白名单与
冻结归档/ADR 豁免均不变。

CMake glob 测试 target（issue #1142）：`file(GLOB ... tests/*_test.cpp)` + `foreach` +
`get_filename_component(... NAME_WE)` + `dz_add_test(<prefix>_${testname})` 在 CMake
配置期拼出的测试目标名（如 dzweb_xxx_test）是 build 目标名、不是源码 token；旧符号
检查会把文档里的反引号引用误报为缺失符号。code_token_index 现在从各 CMakeLists.txt
按实际 glob 匹配到的文件推导这些目标名并入符号索引；推导要求目标确实由该 CMakeLists
的 foreach + dz_add_test 生成，伪造的 *_test 名与普通缺失符号仍报
`backticked symbol not found in code`。

符号检查扩展（issue #1360）：除裸 snake_case 外，反引号里带调用/模板后缀的 snake_case
（`round_trip<T>(value)` / `foo(arg)` 取函数名查存在性）与带下划线的全大写宏
（`DZ_DECLARE_ALIGNED_STRUCT`，也含 `MACRO(arg)` 调用形）同样要求代码里存在；
`PREFIX_*` 通配宏族（如 `DZ_FRAME_*`）要求代码 token 里有任一 `PREFIX_` 前缀 token。
边界：带命名空间的限定名（`dztrader::FRAME_*`）与单段通配（`FRAME_*`）不匹配，
`pending-symbol` 只认 snake_case（大写宏不能用待实现标记豁免）。活跃文档集合纳入根
`CONTRIBUTING.md` 与受版本控制的 `.opencode/skills/**/*.md`；非代码名词全部显式进
SYMBOL_ALLOWLIST（逐条理由注释），不放宽真实缺失符号检查。
"""

import glob
import os
import re
import subprocess
import sys
import tempfile
import urllib.parse

LOCAL_ARCHIVES = ("docs/plans/", "docs/specs/", "docs/superpowers/")
CONTRACT_DIR = "docs/frame_contracts/"
# Backticked repo paths in active docs must resolve. Scope mirrors check_ledger.py's
# "active documents" set: frozen local archives and ADRs are historical records and
# may legitimately name files that have since moved or been deleted.
ACTIVE_DOC_ROOTS = ("docs/components/", "docs/frame_contracts/", "docs/agents/",
                    ".opencode/skills/")
ACTIVE_DOC_FILES = ("README.md", "GLOSSARY.md", "CONTRIBUTING.md", "docs/README.md",
                    "docs/development-checklist.md", "docs/unit-test-standard.md")
REPO_TOP_DIRS = ("libs/", "apps/", "strategies/", "scripts/", "docs/", "cmake/",
                 ".github/", "third_party/", "tools/")
BACKTICK_PATH_RE = re.compile(
    r"`([A-Za-z0-9_./-]+\.(?:h|cpp|py|md|json|sh|ps1|txt|map|cmake|yml|yaml))`")
# 反引号里的 snake_case 标识符（函数/字段/配置键/工具名）。纯全大写、驼峰、带点路径不算。
BACKTICK_SYMBOL_RE = re.compile(r"`([a-z][a-z0-9_]{3,})`")
# 反引号里带调用/模板后缀的 snake_case（issue #1360）：`round_trip<T>(value)` / `foo(arg)`
# 取组 1（函数名）查存在性；旧的 BACKTICK_SYMBOL_RE 只认裸标识符，带后缀的形态匹配不到。
BACKTICK_CALL_SYMBOL_RE = re.compile(
    r"`([a-z][a-z0-9_]{3,})(?:<[^<>`]*>(?:\([^()]*\))?|\([^()]*\))`")
# 反引号里带下划线的全大写宏（issue #1360）：`DZ_DECLARE_ALIGNED_STRUCT`、`DZ_FRAME_*`，
# 以及带调用/模板后缀的宏形（`DZ_ASSERT_SHM_LAYOUT(Type, {...})`）。以 `_*` 结尾的通配宏族
# 取组 1 作前缀：base 在白名单，或代码 token 里有任一 `base_` 前缀。边界：带命名空间的
# 限定名（`dztrader::FRAME_*`）与单段通配（`FRAME_*`）不匹配；`pending-symbol` 只认
# snake_case（大写宏不可用待实现标记豁免）。
BACKTICK_MACRO_RE = re.compile(
    r"`([A-Z][A-Z0-9]*(?:_[A-Z0-9]+)+)(?:_\*|(?:<[^<>`]*>)?\([^()]*\))?`")
# 契约先行（issue #260）：docs/frame_contracts/ 下可用显式标记声明「计划符号」——契约
# 先写、实现后落的名字此时还不在代码里。一个标记声明一个符号，且只豁免本文件内同名
# 反引号符号的缺失错误；符号一旦实现（出现在代码 token 索引里）标注即失效，必须移除。
PENDING_SYMBOL_PREFIX_RE = re.compile(r"<!--\s*pending-symbol")
PENDING_SYMBOL_RE = re.compile(
    r"<!--\s*pending-symbol\s*:\s*([a-z][a-z0-9_]{3,})\s*\(#(\d+)\)\s*-->")
# 代码 token 索引的扫描范围（环境里可查的产物如 build/、node_modules/ 不扫；
# third_party 是 vendored 外部代码，扫进来会掩盖本仓符号缺失）。`.in` 是 CMake
# configure_file 模板（version.h.in）——生成头里的常量名（如 VERSION_PRERELEASE）须从
# 模板索引，否则干净检出（无忽略的生成头）下会把 README 的引用误报成缺失符号（CI）。
SYMBOL_SCAN_ROOTS = ("libs", "apps", "strategies", "scripts", "cmake", ".github")
SYMBOL_SCAN_ROOT_FILES = ("CMakeLists.txt", "CMakePresets.json", "conanfile.py", "package.json")
SYMBOL_SCAN_SUFFIXES = (".h", ".hpp", ".in", ".cpp", ".cc", ".c", ".py", ".sh", ".ps1",
                        ".js", ".ts", ".tsx", ".mjs", ".cmake", ".json", ".yml", ".yaml",
                        ".toml", ".txt")
SYMBOL_SCAN_SKIP_DIRS = {"node_modules", "dist", "build", "install", ".cache", ".git",
                         "third_party", ".worktrees", ".agents"}
# 源码注释契约引用检查（issue #221）的扫描范围与注释语法：C 系语言有 // 与 /* */
# （.vue 模板区另有 <!-- -->）；apps/libs 下没有 Python/shell 目标，唯一的 hash 行注释
# 文件是 CMakeLists.txt。
SOURCE_CONTRACT_ROOTS = ("apps", "libs")
C_LIKE_COMMENT_SUFFIXES = (".h", ".hpp", ".c", ".cc", ".cpp", ".ts", ".tsx", ".js", ".mjs",
                           ".vue")
HASH_COMMENT_FILES = ("CMakeLists.txt",)
# 本检查器源码不参与 token 索引（理由见 code_token_index）。
CHECKER_REL_PATH = "scripts/check_docs_links.py"
TOKEN_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
# CMake glob 生成的测试 target（issue #1142）：测试目标名由 file(GLOB ... tests/*_test.cpp)
# + foreach + get_filename_component(... NAME_WE) + dz_add_test(<prefix>_${testname}) 在
# CMake configure 期拼出，不是源码 token；文档用反引号引用时需从 CMakeLists.txt 推导。
# 只推导「实际 glob 匹配到的文件 × dz_add_test 里真实写出的前缀」——伪造的 *_test 名和
# 普通缺失符号仍按缺失符号报错，不能仅凭 *_test 后缀放行。
CMAKE_GLOB_RE = re.compile(
    r"\bfile\s*\(\s*GLOB\s+([A-Za-z0-9_]+)([^)]*)\)",
    re.IGNORECASE | re.DOTALL)
CMAKE_QUOTED_ARG_RE = re.compile(r'"([^"]+)"')
CMAKE_FOREACH_TOKEN_RE = re.compile(r"\b(foreach|endforeach)\s*\(", re.IGNORECASE)
CMAKE_FOREACH_HEAD_RE = re.compile(
    r"\s*([A-Za-z0-9_]+)\s+\$\{([A-Za-z0-9_]+)\}\s*$")
CMAKE_NAME_WE_RE = re.compile(
    r"\bget_filename_component\s*\(\s*([A-Za-z0-9_]+)\s+\$\{([A-Za-z0-9_]+)\}\s+"
    r"NAME_WE\s*\)", re.IGNORECASE)
CMAKE_DZ_ADD_TEST_RE = re.compile(r"\bdz_add_test\s*\(\s*([^\s)]+)", re.IGNORECASE)
# 显式白名单：文档有意引用、但代码里查不到的非代码名词——环境/工单/计划/外部工具，以及
# 帧名短称、已移除帧的历史记录（#1360）。判据与 check_backticked_paths 一致——只有
# 「环境里能查到，或明确是计划/外部名词」才豁免；新增项逐条行内注释写理由。
# 默认**不豁免**已实现后又删掉的符号（那正是要抓的漂移）；例外是文档把历史符号当作
# 示例/历史记录有意引用（见 watch_path），此时注释必须写明理由。
# 注意：本文件自身不参与 token 索引（见 code_token_index），否则白名单字面量会自我豁免。
SYMBOL_ALLOWLIST = {
    # CMake targets / 构建产物 / npm scripts（在 CMakePresets.json 或 package.json 里可查）
    "add_custom_command", "cmake_minimum_required", "copy_directory",
    "dz_on_md_started", "dz_preload_event", "dz_preload_md", "dz_wait_for",
    "dztest_support", "dz_shm_perf_bench", "dz_smoke_test",
    "dzmd_ctp_options", "ctp_2", "ctp_options", "frame_types_test", "alert_e2e",
    "stg_demo_test", "dztrader_sdk", "dztrader_sdk_static",
    # 计划中的基准项/文档示例（§10 基准清单）
    "bench_bar_close_dual_ma", "bench_bar_tick_daily", "bench_bar_tick_intraday",
    "bench_relocate", "bench_series_read", "bench_tick_update", "bench_warmup_replay",
    # 示例数据/平台遥测字段（文档示例，不是本仓符号）
    "bip_buffer", "ios_in_progress", "iwlwifi_1",
    # GitHub / DSH / issue 字段与宿主工具名（宿主提供的工具而非本仓符号）。spawn_teammate /
    # send_message / job_output 同理：
    # ticket-closeout §1 的审查派工流程必须按名字引用它们（#213）。
    "node_id", "package_id", "run_in_background", "wait_agent",
    "spawn_teammate", "send_message", "job_output", "interrupt_agent",
    "team_task_create", "team_task_update", "list_agents",
    # #289 新引用的宿主工具名（同一类）：closeout §1.10 的 teammate 恢复协议要查共享任务
    # 状态（team_task_list），§5 合并授权用 ask_user_question 提问——都不是本仓符号。
    "team_task_list", "ask_user_question",
    # team_task_create 的参数名（#237 起 closeout §1.7 要求用它登记票内并行写作用域）
    "write_scopes", "blocked_by",
    # DSH 宿主工具名（#509 复盘后 ticket-closeout §7/§8 引用停栈与隔离栈生命周期：
    # 验证栈由 background 作业持有、收尾用 job_kill——不是本仓符号）
    "job_kill",
    # 历史示例：review-checklist §2.3 用「已删除的 watch_path」说明漂移类 finding，
    # 该引用是有意保留的反例，不是当前符号
    "watch_path",
    # #1360 符号检查扩展：以下为文档有意引用、但代码索引里查不到的非代码名词。
    # 帧名短称 / 已移除帧的历史记录（契约与文档按简称或历史名引用；代码里是
    # FRAME_TD_* 全名或已删常量）：
    "BANK_BALANCE_REQ",  # 帧名短称：代码全名 FRAME_TD_BANK_BALANCE_REQ
    "PASSWORD_UPDATE_REQ",  # 帧名短称：代码全名 FRAME_TD_PASSWORD_UPDATE_REQ
    "TRANSFER_REQ",  # 帧名短称：代码全名 FRAME_TD_TRANSFER_REQ
    "TD_TRANSFER_RSP",  # 协议简称（帧契约 README 帧名表）
    "TD_TRANSFER_RTN",  # 协议简称（帧契约 README 帧名表）
    "TD_BANK_BALANCE_RSP",  # 协议简称（帧契约 README 帧名表）
    "RTN_STATUS",  # 帧名短称：代码全名 FRAME_TD_RTN_STATUS
    "SYS_SCHED",  # 已移除帧的历史记录（契约/组件文档保留旧名）
    "DZ_FRAME_SYS_SCHED",  # 已删历史帧常量（general.md 契约历史记录）
    "DZ_FRAME_TD_INSTRUMENT",  # 已删历史帧常量（instrument.md 契约历史记录）
    "DZ_FRAME_TD_QUERY_INSTRUMENT",  # 已删历史帧常量（instrument.md 契约历史记录）
    "REQUEST_SHUTDOWN_ALL",  # 已移除帧/协议名（strategy 契约历史记录）
    # 通配宏族前缀（review-checklist §2.4 协议取值命名族；`SYSMON_ALERT_*` 前缀在代码里
    # 查无，故按 base 白名单豁免整族）：
    "SYSMON_ALERT",  # 通配宏族 `SYSMON_ALERT_*` 的 base
    # 环境/宿主/外部 API 名（非本仓定义）：
    "GM_TOK",  # 外部掘金终端环境变量名，不入库（docs/components/dzdp_gm.md）
    "OPENCTP_USER",  # 凭据环境变量命名约定（.cache/<wave>/env.sh），不入库
    "SO_TIMESTAMPING",  # Linux socket API 常量
    "TEAM_MEMBER_NOT_FOUND",  # DSH 宿主工具错误码
    "TOOL_ARGUMENTS_INVALID",  # DSH 宿主工具错误码
    "TEST_PREFIX",  # gtest_discover_tests/ctest 协议名（外部工具）
    # 外部掘金 GM SDK 方法名（docs/components/dzdp_gm.md 记录 SDK 接口，非本仓定义）：
    "get_contract_expire_rest_days",  # GM SDK 方法
    "get_history_instruments",  # GM SDK 方法
    "get_history_symbol",  # GM SDK 方法
    "get_instrumentinfos",  # GM SDK 方法
    "get_instruments",  # GM SDK 方法
    "get_long_integer",  # GM SDK 方法
    "get_symbols",  # GM SDK 方法
    "option_get_symbols_by_exchange",  # GM SDK 方法
}


def is_active_doc(rel):
    """True when rel is an active (non-archived) document worth drift-checking."""
    return rel.startswith(ACTIVE_DOC_ROOTS) or rel in ACTIVE_DOC_FILES
LINK_RE = re.compile(r"\[[^\]]*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
HEADING_RE = re.compile(r"^#{1,6}\s+(.*?)\s*#*\s*$")
NUMBERED_HEADING_RE = re.compile(r"^#{2,6}\s+(\d+(?:\.\d+)*)[.．、]?\s")
# 表格首列的编号条目（`| 1.3 | ... |`）也是可引用的小节目标，见 numbered_items()。
NUMBERED_ROW_RE = re.compile(r"^\|\s*(\d+(?:\.\d+)*)\s*\|")
SKIP_PREFIXES = ("http://", "https://", "mailto:")
# 契约内 §N 引用的三种实际写法（《帧契约：标题》§N / 契约 <文件名> §N / 总则 §N）；
# 裸 §N 按「本契约编号标题或总则编号标题」校验。见 docs/frame_contracts/general.md §11.2。
CONTRACT_REF_RES = (
    ("title", re.compile(r"《帧契约：([^》]+)》\s*§(\d+(?:\.\d+)*)")),
    ("stem", re.compile(r"(?<!《帧契约：)契约\s+([A-Za-z0-9_.-]+)\s*§(\d+(?:\.\d+)*)")),
    ("stemonly", re.compile(r"(?<![\w-])([a-z][a-z0-9-]+)\s+§(\d+(?:\.\d+)*)")),
    ("general", re.compile(r"总则\s*§(\d+(?:\.\d+)*)")),
)
# 指向本地归档设计文档（docs/specs/、未入库）的 §N 引用：无法验证，跳过裸 §N 校验。
EXTERNAL_SECTION_PREFIXES = ("设计", "方案", "计划")
# 指向**另一个**已编号文档的 §N：形如 `组件文档 §10`、`单元测试判据 §4.3`、
# `[单元测试判据 §5.2](...)`、`` `general.md` §11.3 ``、`见 §2`（指向本文）除外。
# 判据是「§N 前面紧邻一个文档名」——本文自己的裸 §N 前面是标点或空白。
CROSS_DOC_SECTION_RES = (
    # markdown 链接文本里的 §N：`[单元测试判据 §5.2](../unit-test-standard.md)`
    re.compile(r"\[[^\]]*?§\d+(?:\.\d+)*[^\]]*?\]\([^)]*\)"),
    # `组件文档 §10` / `单元测试判据 §4.3` / `closeout §2` / `build-appendix §N`
    re.compile(r"(?:[\w\u4e00-\u9fff.-]+\s*文档|判据|closeout|build-appendix|checklist|"
               r"review-checklist|ticket-closeout)\s*§\d+(?:\.\d+)*"),
    # `` `general.md` §11.3 ``（反引号文件名，契约检查已覆盖，这里再挡一遍防漏）
    re.compile(r"`[^`]+\.md`\s*§\d+(?:\.\d+)*"),
)
BARE_SECTION_RE = re.compile(r"§(\d+(?:\.\d+)*)")
# ``§N.M`` 形态但 M 是 markdown 有序列表的条目号：合法写法是 ``§N 第 M 条``，见
# ordered_list_item_hint（#284 复盘 AC8）。
ORDERED_LIST_REF_RE = re.compile(r"^(\d+)\.(\d+)$")
# 源码注释只认显式引用形式（标题式 / 文件名式 / 总则式）：stemonly（裸 `<小写词> §N`）
# 在散文里误报面太大，且源码注释里的裸 §N 无法机械判定指向哪份契约，不在此检查范围。
SOURCE_CONTRACT_REF_RES = tuple(
    (kind, pattern) for kind, pattern in CONTRACT_REF_RES
    if kind in ("title", "stem", "general"))


def strip_code_fences(text):
    """Blank out fenced code blocks so links inside them are ignored."""
    out, fence = [], False
    for line in text.splitlines():
        if line.lstrip().startswith("```"):
            fence = not fence
            out.append("")
            continue
        out.append("" if fence else line)
    return out


def slugify(text):
    """Approximate GitHub heading slug: lower, drop punctuation, spaces -> '-'."""
    text = text.strip().lower()
    text = re.sub(r"[`*]", "", text)
    text = re.sub(r"[^\w\s\u4e00-\u9fff-]", "", text, flags=re.UNICODE)
    text = re.sub(r"\s+", "-", text)
    return text


def heading_slugs(lines):
    return {slugify(m.group(1)) for line in lines for m in [HEADING_RE.match(line)] if m}


def numbered_headings(text):
    """Section numbers declared by numbered headings, e.g. {"2", "2.8", "6.1.1"}."""
    nums = set()
    for line in text.splitlines():
        m = NUMBERED_HEADING_RE.match(line)
        if m:
            nums.add(m.group(1))
    return nums


def numbered_items(text):
    """Section numbers declared by numbered table rows, e.g. ``| 1.3 | ... |`` -> {"1.3"}.

    Some active docs number their criteria as table rows rather than headings
    (``docs/unit-test-standard.md`` writes ``§1.3`` for the third row of section 1).
    Those rows are section targets just as headings are, so the reference check below
    must accept them -- otherwise every legit ``§N.M`` citation in such a doc is a
    false positive.
    """
    nums = set()
    for line in text.splitlines():
        m = NUMBERED_ROW_RE.match(line)
        if m:
            nums.add(m.group(1))
    return nums


def declared_sections(text):
    """Every section number a doc makes referenceable: numbered headings + numbered rows."""
    return numbered_headings(text) | numbered_items(text)


def ordered_list_item_hint(num, headings):
    """Return the "§N 第 M 条" hint for ``§N.M`` when M is an ordered-list item, else None.

    Some active docs number a section's items as a Markdown ordered list (``1.`` ...
    ``11.``) instead of giving each item its own heading. Citing the 11th item as
    ``§1.11`` then does not resolve (no such section), and the legal spelling is
    ``§1 第 11 条``; #284 spent ~2 min reading this checker's source to learn that
    (AC8). This only *appends* a hint to the existing missing-section error -- the
    reference is still reported, and the trigger stays narrow: ``num`` must be
    ``N.M`` and ``N`` must be a numbered heading this doc declares.
    """
    match = ORDERED_LIST_REF_RE.match(num)
    if match is None or match.group(1) not in headings:
        return None
    return (" (if §{n}'s items are an ordered list, the legal spelling is "
            "'§{n} 第 {m} 条')").format(n=match.group(1), m=match.group(2))


def contract_target(idx, raw):
    """Resolve a contract reference (title or file stem) to its path; None when unknown."""
    return idx["titles"].get(raw) or idx["stems"].get(raw)


def contract_index(root):
    """Map contract titles/file stems to relative paths, and collect referenceable sections."""
    idx = {"titles": {}, "stems": {}, "headings": {}}
    contract_dir = os.path.join(root, CONTRACT_DIR)
    if not os.path.isdir(contract_dir):
        return idx
    for name in sorted(os.listdir(contract_dir)):
        if not name.endswith(".md") or name == "README.md":
            continue
        rel = CONTRACT_DIR + name
        with open(os.path.join(root, rel), encoding="utf-8", errors="replace") as fh:
            text = fh.read()
        idx["stems"][name[:-3]] = rel
        first = text.split("\n", 1)[0].strip()
        if first.startswith("# ") and "：" in first:
            idx["titles"][first.split("：", 1)[1].strip()] = rel
        # declared_sections = numbered headings + numbered table rows; contracts currently
        # only use headings, but §N targets are resolved the same way as in active docs.
        idx["headings"][rel] = declared_sections("\n".join(strip_code_fences(text)))
    return idx


def check_contract_refs(files, root, idx):
    """Validate §N references in docs/frame_contracts/*.md against numbered headings."""
    errors = []
    general_rel = CONTRACT_DIR + "general.md"
    general_nums = idx["headings"].get(general_rel, set())
    for rel in files:
        if not rel.startswith(CONTRACT_DIR) or rel.endswith("README.md"):
            continue
        with open(os.path.join(root, rel), encoding="utf-8", errors="replace") as fh:
            text = "\n".join(strip_code_fences(fh.read()))
        own_nums = idx["headings"].get(rel, set())
        masked = list(text)
        for kind, pattern in CONTRACT_REF_RES:
            # 每类匹配后立即遮蔽已识别的 span，避免同一引用被后续规则重复报告。
            for m in pattern.finditer("".join(masked)):
                if kind == "general":
                    raw, num = None, m.group(1)
                    target = general_rel
                else:
                    raw, num = m.group(1), m.group(2)
                    target = contract_target(idx, raw)
                if kind == "stemonly" and target is None:
                    continue  # 不是已知契约名（例如正文提到某个缩写），不当作契约引用
                if target is None:
                    errors.append("%s:%d: unknown contract in §N ref -> %s"
                                  % (rel, text.count("\n", 0, m.start()) + 1, m.group(0)))
                    continue
                if num not in idx["headings"].get(target, set()):
                    hint = " (target has no numbered headings)" if not idx["headings"].get(target) else ""
                    errors.append("%s:%d: missing contract section -> %s%s"
                                  % (rel, text.count("\n", 0, m.start()) + 1, m.group(0), hint))
                masked[m.start():m.end()] = " " * (m.end() - m.start())
        bare_text = "".join(masked)
        for m in BARE_SECTION_RE.finditer(bare_text):
            num = m.group(1)
            if num in own_nums or num in general_nums:
                continue
            prefix = bare_text[max(0, m.start() - 4):m.start()].rstrip()
            if prefix.endswith(EXTERNAL_SECTION_PREFIXES):
                continue  # 指向本地归档设计文档的引用，不在本检查范围
            errors.append("%s:%d: missing section -> §%s"
                          % (rel, bare_text.count("\n", 0, m.start()) + 1, num))
    return errors


def check_active_doc_sections(files, root):
    """Validate bare ``§N`` references in active docs that number their own sections.

    ``check_contract_refs`` covers the frame contracts, where a bare ``§N`` means "a
    section of this contract, or of general.md". Every other active doc that numbers its
    sections uses ``§N`` the same way for *itself* -- and nothing checked those, so a
    rewrite that moved section 11's content to 13 left ``测试见 §13`` pointing at the
    wrong section (#163 shipped exactly that, caught only by a human reviewer; #213).

    Rules, deliberately narrow to avoid false positives on prose:
      - only active docs that declare at least one numbered section are checked; a doc
        without numbered sections can only be citing someone else, so it is skipped;
      - a reference resolves against the doc's own numbers *or* general.md's (the
        ``general.md §11.3`` idiom used from closeout/checklist/AGENTS);
      - the four explicit contract-reference forms are masked first, so
        ``《帧契约：X》§N`` / ``契约 x §N`` / ``总则 §N`` stay with their own checker;
      - ``§N`` behind 设计/方案/计划 points at a local archive spec that is not in
        version control, so it cannot be verified and is skipped;
      - a missing ``§N.M`` whose ``N`` is a numbered heading of this doc gets an
        extra hint that ordered-list items are cited as ``§N 第 M 条`` (#284 AC8);
        the error itself is unchanged.
    """
    general_rel = CONTRACT_DIR + "general.md"
    general_nums = set()
    general_path = os.path.join(root, general_rel)
    if os.path.isfile(general_path):
        with open(general_path, encoding="utf-8", errors="replace") as fh:
            general_nums = declared_sections("\n".join(strip_code_fences(fh.read())))

    errors = []
    for rel in files:
        if not is_active_doc(rel):
            continue
        if rel.startswith(CONTRACT_DIR) or rel.startswith(LOCAL_ARCHIVES):
            continue  # 契约内引用归 check_contract_refs；归档文档不在版本控制内
        with open(os.path.join(root, rel), encoding="utf-8", errors="replace") as fh:
            text = "\n".join(strip_code_fences(fh.read()))
        own_nums = declared_sections(text)
        if not own_nums:
            continue  # 本文不编号小节 → 只可能在引用别人的小节，不归本检查
        masked = list(text)
        # 先遮蔽「明确指向别处」的引用：契约四形态、跨文档标签、归档设计文档。
        for _kind, pattern in CONTRACT_REF_RES:
            for m in pattern.finditer("".join(masked)):
                masked[m.start():m.end()] = " " * (m.end() - m.start())
        for pattern in CROSS_DOC_SECTION_RES:
            for m in pattern.finditer("".join(masked)):
                masked[m.start():m.end()] = " " * (m.end() - m.start())
        bare_text = "".join(masked)
        own_headings = numbered_headings(text)
        for m in BARE_SECTION_RE.finditer(bare_text):
            num = m.group(1)
            if num in own_nums or num in general_nums:
                continue
            prefix = bare_text[max(0, m.start() - 4):m.start()].rstrip()
            if prefix.endswith(EXTERNAL_SECTION_PREFIXES):
                continue  # 指向本地归档设计文档，无法验证
            hint = ordered_list_item_hint(num, own_headings) or ""
            errors.append("%s:%d: missing section -> §%s%s"
                          % (rel, bare_text.count("\n", 0, m.start()) + 1, num, hint))
    return errors


TABLE_SEPARATOR_RE = re.compile(r"^\|\s*:?-{1,}:?\s*(\|\s*:?-{1,}:?\s*)*\|?\s*$")


def _strip_table_prefix(line):
    """Strip surrounding whitespace and blockquote markers before table checks."""
    stripped = line.strip()
    while stripped.startswith(">"):
        stripped = stripped[1:].strip()
    return stripped


def _unmasked_pipes(row):
    """Count table-cell separators, treating ``\\|`` inside cells as literal text."""
    count, i, n = 0, 0, len(row)
    while i < n:
        ch = row[i]
        if ch == "\\" and i + 1 < n:
            i += 2  # skip the escaped char so an escaped pipe is not counted
            continue
        if ch == "|":
            count += 1
        i += 1
    return count


def check_table_columns(files, root):
    """Flag markdown tables with a broken shape.

    A literal pipe inside a cell splits the row and silently drops trailing
    columns: ``| :--- | ``sync|nosync`` |`` renders as four cells, not three.
    Caught by a human review in #216; nothing checked table shape while the
    same file already had path/symbol/section checks (#237). Fenced code is
    blanked first, so pipes in code blocks never count.

    Each contiguous run of ``|`` rows is one table and its first row (the
    header) must be followed immediately by a ``TABLE_SEPARATOR_RE`` row
    (#1100). GFM ends a table at a blank line, so a trailing row after a blank
    line would otherwise be read as a fresh header and pass silently (#1091:
    the ``docs/agents/flaky-tests.md`` registration row split off by a blank
    line). A block without a separator row is reported at its header line.
    """
    errors = []
    for rel in files:
        if not rel.endswith(".md") or rel.startswith(LOCAL_ARCHIVES):
            continue
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            continue
        with open(path, encoding="utf-8", errors="replace") as fh:
            lines = strip_code_fences(fh.read())
        expected, header_lineno = None, 0
        for lineno, line in enumerate(lines, 1):
            # 引用块里的表格（`> | a | b |`）同样是表格：_strip_table_prefix 先剥掉
            # 前导 `>` 标记再判，否则整类形态静默漏检（#237 review）。
            stripped = _strip_table_prefix(line)
            if not stripped.startswith("|"):
                expected = None  # table block ended
                continue
            cells = _unmasked_pipes(stripped)
            if expected is None:
                expected, header_lineno = cells, lineno
                following = (_strip_table_prefix(lines[lineno])
                             if lineno < len(lines) else "")
                if not TABLE_SEPARATOR_RE.match(following):
                    errors.append(
                        f"{rel}:{lineno}: table header at line {lineno} is not "
                        "followed by a separator row (blank line breaks the table?)")
                continue
            if TABLE_SEPARATOR_RE.match(stripped):
                continue  # |---|---| must match by construction; tolerate any width
            if cells != expected:
                errors.append(
                    f"{rel}:{lineno}: table row has {cells} pipe(s), "
                    f"header (line {header_lineno}) has {expected}")
    return errors


def tracked_repo_paths(root):
    """All tracked file paths, for backticked-path drift detection."""
    out = subprocess.run(["git", "ls-files", "-z"], cwd=root,
                         capture_output=True, check=True).stdout
    return {p for p in out.decode().split("\0") if p}


def check_backticked_paths(files, root, tracked):
    """Flag backticked repo paths in active docs that no longer exist.

    Doc drift recurs in essentially every review round here, and the dominant shape is
    a `path/to/file` inside a code span surviving the file's rename or deletion -- a
    bare backticked path is not a link, so nothing above catches it. Only repo-shaped
    paths (starting with a known top-level dir) are checked, which keeps prose such as
    `config.json` out.

    A candidate counts as existing when it is tracked **or** present on disk. The disk
    check is not redundant: during a ticket the file a doc just started naming is
    usually still untracked, and a tracker-only rule reported it as "does not exist"
    -- which is how #165's doc calibration ended up monkeypatching this checker to prove
    the doc was fine (issue #213). On disk also still catches the drift this rule exists
    for: a renamed/deleted file is gone from both.

    **Elided paths (`libs/x/.../y.h`) are expanded, not skipped** (#670). The contract
    map in `docs/frame_contracts/README.md` names every truth-source header this way, so
    the old "any `...` -> continue" rule left that whole table uncheckable: #646 deleted
    `libs/tdstore/.../records.h` and the map kept citing it through a green CI. An elided
    candidate now matches when any tracked/on-disk path matches its glob; matching
    nothing still reports. A `...` that is not a whole path segment (`a...b`) is prose
    and keeps the old skip.
    """
    errors = []
    on_disk_cache = []  # built lazily: only docs that actually use an elided path pay for it
    for rel in files:
        if not is_active_doc(rel):
            continue
        with open(os.path.join(root, rel), encoding="utf-8", errors="replace") as fh:
            lines = strip_code_fences(fh.read())
        for lineno, line in enumerate(lines, 1):
            for tok in BACKTICK_PATH_RE.findall(line):
                candidate = tok.lstrip("./")
                if candidate.startswith(LOCAL_ARCHIVES):
                    continue
                if not candidate.startswith(REPO_TOP_DIRS):
                    continue  # prose like `config.json`
                if "..." in candidate:
                    if not _is_elided_path(candidate):
                        continue  # `a...b` is prose, not an elided path
                    if _elided_path_exists(candidate, tracked, root, on_disk_cache):
                        continue
                    errors.append(f"{rel}:{lineno}: elided path matches no file -> {tok}")
                    continue
                if candidate in tracked:
                    continue
                if any(t.endswith("/" + candidate) for t in tracked):
                    continue
                if os.path.isfile(os.path.join(root, candidate)):
                    continue  # untracked but already on disk (in-ticket addition)
                errors.append(f"{rel}:{lineno}: backticked path does not exist -> {tok}")
    return errors


def _is_elided_path(candidate):
    """True when `candidate` elides whole path segments (`libs/x/.../y.h`).

    `...` must be its own segment on at least one side of a `/`; an infix such as
    `a...b` is ordinary prose and stays skipped.
    """
    parts = candidate.split("/")
    for i, part in enumerate(parts):
        if part == "...":
            # Must be flanked by path material on both sides (not a bare leading/trailing
            # segment, which `BACKTICK_PATH_RE` would not produce anyway).
            return 0 < i < len(parts) - 1
    return False


def _elided_path_exists(candidate, tracked, root, cache):
    """Does any tracked or on-disk file match the elided path's glob?

    `...` means **zero or more** path segments (`libs/x/.../y.h` can name
    `libs/x/y.h` or `libs/x/a/b/y.h`). `fnmatch`'s `*` crosses `/`, so a single
    pattern cannot express "zero or more": emit one pattern per plausible segment count
    -- `*` (fnmatch swallows the separator too), then `*/**`-style expansions.
    """
    import fnmatch

    prefix, _, suffix = candidate.partition("/.../")
    patterns = [
        f"{prefix}/*/{suffix}",          # >= 1 intermediate segment
        f"{prefix}/{suffix}",            # zero intermediate segments
        f"{prefix}*/{suffix}",           # elided mid-name, e.g. libs/x/some.../y.h
    ]
    # `*` crossing `/` also lets `libs/x/*/y.h` swallow several levels at once, so the
    # three patterns above cover both the zero- and the many-segment cases.
    def matches(paths):
        return any(fnmatch.fnmatch(p, pat) for pat in patterns for p in paths)

    if matches(tracked):
        return True
    if not cache:
        cache.append(_walk_repo_files(root))
    return matches(cache[0])


def _walk_repo_files(root):
    """Repo-relative paths of every non-ignored file on disk.

    Uses `git ls-files` when `root` is a repo, so build output and ignored trees stay
    out. The selftest runs on a throwaway non-repo tree, where git is unavailable --
    fall back to a plain walk there (that tree is tiny, so the cost is irrelevant).
    """
    try:
        out = subprocess.run(
            ["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
            cwd=root, capture_output=True, check=True).stdout
        return {p for p in out.decode().split("\0") if p}
    except (subprocess.CalledProcessError, FileNotFoundError, OSError):
        found = set()
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = [d for d in dirnames if d not in (".git", "build", "node_modules")]
            for name in filenames:
                rel = os.path.relpath(os.path.join(dirpath, name), root)
                found.add(rel.replace(os.sep, "/"))
        return found


def _strip_cmake_comments(text):
    """Blank CMake `#` line comments outside quoted arguments, keeping text length."""
    out = []
    in_quote = False
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        if ch == '"' and (i == 0 or text[i - 1] != "\\"):
            in_quote = not in_quote
            out.append(ch)
        elif ch == "#" and not in_quote:
            end = text.find("\n", i)
            if end == -1:
                end = n
            out.append(" " * (end - i))
            i = end
            continue
        else:
            out.append(ch)
        i += 1
    return "".join(out)


def _cmake_foreach_blocks(text):
    """Yield ``(header, body)`` for each foreach()...endforeach() block."""
    stack = []
    for m in CMAKE_FOREACH_TOKEN_RE.finditer(text):
        if m.group(1).lower() == "foreach":
            close = text.find(")", m.end())
            if close == -1:
                continue
            stack.append((m.end(), close))
        elif stack:
            header_start, header_end = stack.pop()
            close = text.find(")", m.end())
            body_end = close if close != -1 else len(text)
            yield text[header_start:header_end], text[header_end + 1:body_end]


def cmake_glob_test_targets(cmake_dir, text, root):
    """Derive test target names created by CMake glob + foreach + dz_add_test.

    ``file(GLOB <var> ... tests/*_test.cpp)`` feeds ``foreach(<loop> ${<var>})``;
    inside, ``get_filename_component(<name> ${<loop>} NAME_WE)`` yields each file
    stem and ``dz_add_test(<prefix>${<name>} ...)`` builds the target name at
    configure time. Only targets backed by an actual glob-matched file are
    returned, so a forged ``*_test`` name cannot pass just by looking like one.
    """
    clean = _strip_cmake_comments(text)
    globs = {}
    for m in CMAKE_GLOB_RE.finditer(clean):
        patterns = CMAKE_QUOTED_ARG_RE.findall(m.group(2))
        if patterns:
            globs.setdefault(m.group(1), []).extend(patterns)
    if not globs:
        return set()
    cmake_dir = os.path.abspath(cmake_dir)
    root = os.path.abspath(root)
    targets = set()
    for header, body in _cmake_foreach_blocks(clean):
        head = CMAKE_FOREACH_HEAD_RE.match(header)
        if not head:
            continue
        loopvar, listvar = head.group(1), head.group(2)
        patterns = globs.get(listvar)
        if not patterns:
            continue
        name_match = CMAKE_NAME_WE_RE.search(body)
        if not name_match or name_match.group(2) != loopvar:
            continue
        namevar = name_match.group(1)
        stems = set()
        for pattern in patterns:
            resolved = (pattern
                        .replace("${CMAKE_CURRENT_SOURCE_DIR}", cmake_dir)
                        .replace("${CMAKE_CURRENT_LIST_DIR}", cmake_dir)
                        .replace("${CMAKE_SOURCE_DIR}", root)
                        .replace("${PROJECT_SOURCE_DIR}", root))
            if not os.path.isabs(resolved):
                resolved = os.path.join(cmake_dir, resolved)
            for path in glob.glob(resolved):
                if os.path.isfile(path):
                    stems.add(os.path.splitext(os.path.basename(path))[0])
        if not stems:
            continue
        placeholder = "${" + namevar + "}"
        for add in CMAKE_DZ_ADD_TEST_RE.finditer(body):
            raw = add.group(1).strip("\"'")
            if placeholder not in raw:
                continue
            if "${" in raw.replace(placeholder, ""):
                continue  # 其它未解析的 CMake 变量：宁可不推导也不猜
            for stem in stems:
                targets.add(raw.replace(placeholder, stem))
    return targets


def code_token_index(root):
    """Collect every identifier appearing in code/build/config text under root."""
    tokens = set()
    for name in SYMBOL_SCAN_ROOT_FILES:
        path = os.path.join(root, name)
        if not os.path.isfile(path):
            continue
        try:
            with open(path, encoding="utf-8", errors="replace") as fh:
                text = fh.read()
            tokens.update(TOKEN_RE.findall(text))
            if name == "CMakeLists.txt":
                tokens.update(cmake_glob_test_targets(root, text, root))
        except OSError:
            continue
    for scan_root in SYMBOL_SCAN_ROOTS:
        base_dir = os.path.join(root, scan_root)
        if not os.path.isdir(base_dir):
            continue
        for dirpath, dirnames, filenames in os.walk(base_dir):
            dirnames[:] = [d for d in dirnames if d not in SYMBOL_SCAN_SKIP_DIRS]
            for filename in filenames:
                rel = os.path.relpath(os.path.join(dirpath, filename), root)
                if rel.replace(os.sep, "/") == CHECKER_REL_PATH:
                    # 本文件含白名单字面量；扫进来会让所有白名单项「自我豁免」。
                    continue
                if not filename.endswith(SYMBOL_SCAN_SUFFIXES):
                    continue
                try:
                    with open(os.path.join(dirpath, filename), encoding="utf-8",
                              errors="replace") as fh:
                        text = fh.read()
                    tokens.update(TOKEN_RE.findall(text))
                    if filename == "CMakeLists.txt":
                        tokens.update(cmake_glob_test_targets(dirpath, text, root))
                except OSError:
                    continue
    return tokens


def check_pending_symbols(files, root, code_tokens=None):
    """Collect ``<!-- pending-symbol: name (#issue) -->`` markers in frame contracts.

    Contract-first workflow writes names into contracts before the code lands, which the
    symbol check below would flag as drift (#260). A marker declares one planned name for
    the containing file only; ``check_backticked_symbols`` receives the per-file mapping
    so the exemption cannot leak into another contract that uses the same name unmarked.

    A marker whose symbol is already in the code token index is stale: leaving it there
    would let a later deletion of the symbol escape the symbol check, so it is an error
    and the symbol is neither exempted nor listed as pending.

    Returns ``(errors, pending_by_file, pending)`` where pending is a list of
    ``(rel, lineno, name, issue)`` used for the awaiting-implementation summary.
    """
    if code_tokens is None:
        code_tokens = code_token_index(root)
    errors = []
    pending_by_file = {}
    pending = []
    for rel in files:
        if not is_active_doc(rel):
            continue
        in_contract_dir = rel.startswith(CONTRACT_DIR)
        with open(os.path.join(root, rel), encoding="utf-8", errors="replace") as fh:
            lines = strip_code_fences(fh.read())
        for lineno, line in enumerate(lines, 1):
            if not in_contract_dir:
                # 机制不扩散：标记只在 docs/frame_contracts/ 下生效，其它活跃文档
                # （components/agents 等）出现标记一律报错。
                for m in PENDING_SYMBOL_PREFIX_RE.finditer(line):
                    snippet = line[m.start():m.start() + 80].strip()
                    errors.append(
                        f"{rel}:{lineno}: pending-symbol markers are only allowed in "
                        f"docs/frame_contracts/ -> {snippet}")
                continue
            matches = list(PENDING_SYMBOL_RE.finditer(line))
            for m in matches:
                name, issue = m.group(1), m.group(2)
                if name in code_tokens:
                    errors.append(
                        f"{rel}:{lineno}: stale pending-symbol marker, symbol is already "
                        f"implemented in code, remove the marker -> {name}")
                    continue
                pending.append((rel, lineno, name, issue))
                pending_by_file.setdefault(rel, set()).add(name)
            # 有标记前缀但不构成完整语法（缺名称/缺 issue 号/一条多符号等）：报错并给出
            # 期望格式，避免写错的标记被静默忽略。
            for m in PENDING_SYMBOL_PREFIX_RE.finditer(line):
                if any(v.start() <= m.start() < v.end() for v in matches):
                    continue
                snippet = line[m.start():m.start() + 80].strip()
                errors.append(
                    f'{rel}:{lineno}: malformed pending-symbol marker, expected '
                    f'"<!-- pending-symbol: <snake_case_name> (#<issue>) -->" -> {snippet}')
    return errors, pending_by_file, pending


def pending_symbol_report(pending):
    """Render the awaiting-implementation summary printed by main() (never affects exit)."""
    lines = ["pending symbol(s) awaiting implementation: %d" % len(pending)]
    lines.extend("  %s:%d %s (#%s)" % (rel, lineno, name, issue)
                 for rel, lineno, name, issue in pending)
    return lines


def check_backticked_symbols(files, root, code_tokens=None, pending_by_file=None):
    """Flag backticked code identifiers/macros in active docs that code does not define.

    Covers bare snake_case names, snake_case call/template forms (``foo(arg)`` /
    ``foo<T>(...)`` -> ``foo``), and underscored ALL_CAPS macros (``PREFIX_*`` wildcard
    families match any ``PREFIX_`` token in the code index, #1360). ``pending_by_file``
    maps contract files to the planned symbols they declare (#260): such a marker exempts
    the snake name for **that file only**, so an unmarked use in another contract is
    still reported.
    """
    if code_tokens is None:
        code_tokens = code_token_index(root)
    pending_by_file = pending_by_file or {}
    errors = []
    for rel in files:
        if not is_active_doc(rel):
            continue
        with open(os.path.join(root, rel), encoding="utf-8", errors="replace") as fh:
            lines = strip_code_fences(fh.read())
        pending = pending_by_file.get(rel, set())
        for lineno, line in enumerate(lines, 1):
            for tok in BACKTICK_SYMBOL_RE.findall(line):
                if "_" not in tok or tok.endswith("_") or tok.startswith("_"):
                    continue
                if tok in SYMBOL_ALLOWLIST:
                    continue
                if tok in pending:
                    continue  # declared planned symbol in this contract (#260)
                if tok not in code_tokens:
                    errors.append(f"{rel}:{lineno}: backticked symbol not found in code -> {tok}")
            # #1360：带调用/模板后缀的 snake_case 取组 1 走同一判定（白名单/pending/索引）。
            for tok in BACKTICK_CALL_SYMBOL_RE.findall(line):
                if "_" not in tok or tok.endswith("_") or tok.startswith("_"):
                    continue
                if tok in SYMBOL_ALLOWLIST:
                    continue
                if tok in pending:
                    continue
                if tok not in code_tokens:
                    errors.append(f"{rel}:{lineno}: backticked symbol not found in code -> {tok}")
            # #1360：带下划线的全大写宏；`PREFIX_*` 通配族按 base 判定（宏不走 pending）。
            for match in BACKTICK_MACRO_RE.finditer(line):
                base = match.group(1)
                if match.group(0)[1:-1].endswith("_*"):
                    if base in SYMBOL_ALLOWLIST:
                        continue
                    if any(tok.startswith(base + "_") for tok in code_tokens):
                        continue
                    errors.append(
                        f"{rel}:{lineno}: backticked symbol not found in code -> {base}_*")
                else:
                    if base in SYMBOL_ALLOWLIST or base in code_tokens:
                        continue
                    errors.append(
                        f"{rel}:{lineno}: backticked symbol not found in code -> {base}")
    return errors


def c_like_comment_text(text):
    """Return text with only comment content kept; code and string literals blanked.

    Newlines are preserved so line numbers from the result match the source file.
    Handles // line comments, /* */ block comments, .vue <!-- --> comments, and blanks
    out string/char literals (including C++ raw strings and JS template literals) so a
    contract reference inside a string is not mistaken for a comment.
    """
    out = ["\n" if ch == "\n" else " " for ch in text]
    i, n = 0, len(text)
    state = "code"  # code | line | block | html | string
    quote = ""
    while i < n:
        ch = text[i]
        if state == "code":
            if ch == "/" and text.startswith("//", i):
                state = "line"
                i += 2
                continue
            if ch == "/" and text.startswith("/*", i):
                state = "block"
                i += 2
                continue
            if ch == "<" and text.startswith("<!--", i):
                state = "html"
                i += 4
                continue
            if ch == "R" and text.startswith('R"', i):
                # C++ raw string R"delim(...)delim": blank it to its closing sequence.
                j = i + 2
                while j < n and text[j] not in '(\n' and j - i < 20:
                    j += 1
                if j < n and text[j] == "(":
                    close = ")" + text[i + 2:j] + '"'
                    end = text.find(close, j + 1)
                    if end != -1:
                        i = end + len(close)
                        continue
            if ch in ('"', "'", "`"):
                state, quote = "string", ch
            i += 1
            continue
        if state == "string":
            if ch == "\\":
                i += 2  # escaped char in "..." / '...' / `...` (incl. \`)
                continue
            if ch == quote:
                state = "code"
            elif ch == "\n" and quote != "`":
                state = "code"  # unterminated single-line literal: recover
            i += 1
            continue
        if state == "line":
            if ch == "\n":
                state = "code"
            else:
                out[i] = ch
            i += 1
            continue
        if state == "block":
            if ch == "*" and text.startswith("*/", i):
                state = "code"
                i += 2
                continue
            out[i] = ch
            i += 1
            continue
        if ch == "-" and text.startswith("-->", i):  # html
            state = "code"
            i += 3
            continue
        out[i] = ch
        i += 1
    return "".join(out)


def hash_comment_text(text):
    """Return text with only hash line-comment content kept (CMakeLists.txt).

    Quoted values are blanked so a '#' inside a string is not treated as a comment;
    newlines are preserved for line numbers.
    """
    out = ["\n" if ch == "\n" else " " for ch in text]
    i, n = 0, len(text)
    state = "code"  # code | line | string
    quote = ""
    while i < n:
        ch = text[i]
        if state == "code":
            if ch in ('"', "'"):
                state, quote = "string", ch
            elif ch == "#":
                state = "line"
            i += 1
            continue
        if state == "string":
            if ch == "\\" and quote == '"':
                i += 2
                continue
            if ch == quote or ch == "\n":
                state = "code"  # closing quote, or unterminated value: recover
            i += 1
            continue
        if ch == "\n":
            state = "code"
        else:
            out[i] = ch
        i += 1
    return "".join(out)


def source_comment_files(root):
    """Yield (repo-relative path, comment-only text) for files whose comments may cite contracts."""
    for scan_root in SOURCE_CONTRACT_ROOTS:
        base_dir = os.path.join(root, scan_root)
        if not os.path.isdir(base_dir):
            continue
        for dirpath, dirnames, filenames in os.walk(base_dir):
            dirnames[:] = [d for d in dirnames if d not in SYMBOL_SCAN_SKIP_DIRS]
            for filename in filenames:
                if filename in HASH_COMMENT_FILES:
                    extract = hash_comment_text
                elif filename.endswith(C_LIKE_COMMENT_SUFFIXES):
                    extract = c_like_comment_text
                else:
                    continue
                path = os.path.join(dirpath, filename)
                try:
                    with open(path, encoding="utf-8", errors="replace") as fh:
                        text = fh.read()
                except OSError:
                    continue
                yield os.path.relpath(path, root).replace(os.sep, "/"), extract(text)


def check_source_contract_refs(root, idx):
    """Validate explicit contract §N references inside source comments (issue #221).

    A stale reference such as ``契约 strategy §5`` is invisible to the Markdown-only
    checks but misleads the next reader: #207 shipped exactly that in
    ``apps/webui/frontend/src/stores/logs.ts`` even though ``strategy.md`` declares no
    numbered sections. Only the explicit forms are checked -- a bare ``§N`` in a source
    comment names no contract, so it cannot be resolved mechanically (the doc-side
    rules for bare ``§N`` live in check_contract_refs / check_active_doc_sections).
    """
    general_rel = CONTRACT_DIR + "general.md"
    errors = []
    for rel, text in source_comment_files(root):
        for lineno, line in enumerate(text.splitlines(), 1):
            for kind, pattern in SOURCE_CONTRACT_REF_RES:
                for m in pattern.finditer(line):
                    if kind == "general":
                        num, target = m.group(1), general_rel
                    else:
                        raw, num = m.group(1), m.group(2)
                        target = contract_target(idx, raw)
                    if target is None:
                        errors.append("%s:%d: unknown contract in source comment -> %s"
                                      % (rel, lineno, m.group(0)))
                    elif num not in idx["headings"].get(target, set()):
                        errors.append("%s:%d: missing contract section in source comment -> %s"
                                      % (rel, lineno, m.group(0)))
    return errors


def selftest():
    """Self-test for the symbol check on a throwaway tree (worktree untouched)."""
    with tempfile.TemporaryDirectory(prefix="dz_docs_links_selftest_") as tmp:
        os.makedirs(os.path.join(tmp, "libs", "demo"))
        with open(os.path.join(tmp, "libs", "demo", "sample.h"), "w", encoding="utf-8") as fh:
            fh.write("struct Sample { int field_name = 0; };\nvoid real_symbol();\n")
        os.makedirs(os.path.join(tmp, "docs", "components"))
        doc = os.path.join(tmp, "docs", "components", "sample.md")
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "`real_symbol` 存在 → 通过；`field_name` 存在 → 通过。",
                "`dztrader_sdk` 白名单 → 通过。",
                "`ghost_symbol` 不存在 → 必须被抓到。",
                "```",
                "`fenced_ghost_symbol` 在代码块里 → 忽略。",
                "```",
                "",
            ]))
        errors = check_backticked_symbols(["docs/components/sample.md"], tmp)
        if len(errors) != 1 or "ghost_symbol" not in errors[0] or "fenced" in errors[0]:
            print("selftest FAIL: expected exactly one ghost_symbol error, got:", errors)
            return 1

        # 符号检查扩展（#1360）：大写宏、PREFIX_* 通配宏族、snake 调用/模板形。
        # 夹具只定义 DZ_KEEP_MACRO / DZ_FAMILY_ONE / live_helper，缺失形态仍必须报。
        with open(os.path.join(tmp, "libs", "demo", "symbols.h"), "w",
                  encoding="utf-8") as fh:
            fh.write("#define DZ_KEEP_MACRO 1\n#define DZ_FAMILY_ONE 1\n"
                     "void live_helper();\n")
        # CMake configure_file 模板（version.h.in 同类）里的生成常量名也必须入索引，
        # 否则干净检出（无生成的 version.h）下会误报 README 的 `VERSION_PRERELEASE`。
        with open(os.path.join(tmp, "libs", "demo", "generated.h.in"), "w",
                  encoding="utf-8") as fh:
            fh.write('inline constexpr char DZ_GENERATED_MACRO[] = "@VALUE@";\n')
        symbols_doc = os.path.join(tmp, "docs", "components", "symbols.md")
        with open(symbols_doc, "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "`DZ_KEEP_MACRO` / `DZ_KEEP_MACRO(flag)` / `DZ_GENERATED_MACRO` / "
                "`DZ_FAMILY_*` / `live_helper(arg)` / `live_helper<T>(arg)` 存在 → 通过。",
                "`GM_TOK` 与 `get_instruments(...)` 白名单（宏 + 调用形）→ 通过。",
                "`DZ_DELETED_MACRO` / `DZ_CALL_GHOST(arg)` / `DZ_GONE_*` / "
                "`round_trip<T>(value)` 缺失 → 必须报。",
                "```",
                "`DZ_FENCED_GHOST` 在代码块里 → 忽略。",
                "```",
                "",
            ]))
        sym_errors = check_backticked_symbols(["docs/components/symbols.md"], tmp)
        reported = [e.split("backticked symbol not found in code -> ")[-1]
                    for e in sym_errors]
        if (len(sym_errors) != 4
                or any("backticked symbol not found in code -> " not in e
                       for e in sym_errors)
                or sorted(reported) != ["DZ_CALL_GHOST", "DZ_DELETED_MACRO", "DZ_GONE_*",
                                        "round_trip"]):
            print("selftest FAIL: macro/call/template check must flag exactly "
                  "DZ_CALL_GHOST, DZ_DELETED_MACRO, DZ_GONE_*, round_trip; got:", sym_errors)
            return 1

        # CONTRIBUTING.md 纳入活跃文档集合（#1360）：存在/白名单通过，缺失必须报。
        with open(os.path.join(tmp, "CONTRIBUTING.md"), "w", encoding="utf-8") as fh:
            fh.write("`DZ_KEEP_MACRO` 存在；`GM_TOK` 白名单；`ghost_contrib` 缺失 → 必须报。\n")
        contrib_errors = check_backticked_symbols(["CONTRIBUTING.md"], tmp)
        if (len(contrib_errors) != 1
                or not contrib_errors[0].startswith("CONTRIBUTING.md:")
                or "ghost_contrib" not in contrib_errors[0]):
            print("selftest FAIL: CONTRIBUTING.md must be scanned and report only "
                  "ghost_contrib; got:", contrib_errors)
            return 1

        # .opencode/skills/ 纳入活跃文档集合（#1360）：受版本控制的 skill 文档同样扫描。
        os.makedirs(os.path.join(tmp, ".opencode", "skills", "demo"))
        with open(os.path.join(tmp, ".opencode", "skills", "demo", "SKILL.md"), "w",
                  encoding="utf-8") as fh:
            fh.write("`DZ_KEEP_MACRO` 存在；`DZ_SKILL_GHOST` / "
                     "`skill_ghost<T>(value)` 缺失 → 必须报。\n")
        skill_errors = check_backticked_symbols(
            [".opencode/skills/demo/SKILL.md"], tmp)
        joined = " ".join(skill_errors)
        if (len(skill_errors) != 2 or "DZ_SKILL_GHOST" not in joined
                or "skill_ghost" not in joined):
            print("selftest FAIL: .opencode/skills/ docs must be scanned and report "
                  "DZ_SKILL_GHOST and skill_ghost; got:", skill_errors)
            return 1

        # 路径检查回归用例（#191 验收要求「路径检查不回退」）：tracked 里有 sample.h，
        # 文档引用存在的路径通过、不存在的路径必须报。
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("`libs/demo/sample.h` 存在 → 通过；`libs/demo/missing.h` 不存在 → 必须报。\n")
        path_errors = check_backticked_paths(["docs/components/sample.md"], tmp,
                                             {"libs/demo/sample.h"})
        if len(path_errors) != 1 or "missing.h" not in path_errors[0]:
            print("selftest FAIL: expected exactly one missing path error, got:", path_errors)
            return 1

        # untracked-but-on-disk 回归用例（#213）：票内新增、还没 git add 的文件必须通过。
        # 反向仍要成立：既不在 tracked、也不在磁盘的路径照样被报（上一段已覆盖）。
        with open(os.path.join(tmp, "libs", "demo", "fresh.cpp"), "w", encoding="utf-8") as fh:
            fh.write("// in-ticket addition, not committed yet\n")
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("`libs/demo/fresh.cpp` 未跟踪但已落盘 → 必须通过。\n")
        fresh_errors = check_backticked_paths(["docs/components/sample.md"], tmp,
                                              {"libs/demo/sample.h"})
        if fresh_errors:
            print("selftest FAIL: untracked-but-present path must pass, got:", fresh_errors)
            return 1

        # 省略路径（`libs/x/.../y.h`）回归用例（#670）：契约地图整张表都用这种写法，
        # 旧规则「含 `...` 就 continue」让它从未被检查过——#646 删掉 records.h 后
        # README 仍在引用，CI 全绿。现在：匹配到文件 → 通过；匹配不到 → 必须报。
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("`libs/demo/.../sample.h` 匹配到 → 通过；"
                     "`libs/demo/.../ghost.h` 匹配不到 → 必须报。\n")
        elided_errors = check_backticked_paths(["docs/components/sample.md"], tmp,
                                               {"libs/demo/sample.h"})
        if len(elided_errors) != 1 or "ghost.h" not in elided_errors[0]:
            print("selftest FAIL: expected exactly one elided-path error, got:", elided_errors)
            return 1

        # 非「整段省略」的 `...`（如 `a...b`）是散文而不是路径 → 保持旧的跳过语义，
        # 否则会把正常行文判成漂移（误报比漏报更容易把检查器逼成日常豁免）。
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("行文里的 `libs/demo...sample` 不是路径 → 必须跳过。\n")
        prose_errors = check_backticked_paths(["docs/components/sample.md"], tmp,
                                              {"libs/demo/sample.h"})
        if prose_errors:
            print("selftest FAIL: infix `...` must stay skipped, got:", prose_errors)
            return 1

        # 未跟踪但已落盘的省略路径同样通过（与上面 fresh.cpp 同一条口径）。
        with open(os.path.join(tmp, "libs", "demo", "fresh_elided.h"), "w",
                  encoding="utf-8") as fh:
            fh.write("// in-ticket addition\n")
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("`libs/demo/.../fresh_elided.h` 未跟踪但已落盘 → 必须通过。\n")
        fresh_elided = check_backticked_paths(["docs/components/sample.md"], tmp,
                                              {"libs/demo/sample.h"})
        if fresh_elided:
            print("selftest FAIL: on-disk elided path must pass, got:", fresh_elided)
            return 1

        # 小节引用检查（#213）：组件文档的裸 §N 必须指向本文件声明的编号小节；
        # 表格行编号（| 1.3 |）算声明；契约引用形式与「设计 §N」豁免。
        os.makedirs(os.path.join(tmp, CONTRACT_DIR), exist_ok=True)
        with open(os.path.join(tmp, CONTRACT_DIR, "general.md"), "w", encoding="utf-8") as fh:
            fh.write("## 11. 规则\n\n### 11.3 变更 checklist\n")
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "## 1. 有效性",
                "",
                "| # | 判据 |",
                "|---|------|",
                "| 1.3 | 契约锚定 |",
                "",
                "引用 §1.3 存在；引用 general.md §11.3 存在；引用 设计 §9 豁免。",
                "引用 §13 不存在 → 必须被抓到。",
                "```",
                "引用 §99 在代码块里 → 忽略。",
                "```",
                "",
            ]))
        section_errors = check_active_doc_sections(["docs/components/sample.md"], tmp)
        if len(section_errors) != 1 or "§13" not in section_errors[0]:
            print("selftest FAIL: expected exactly one missing section (§13), got:",
                  section_errors)
            return 1

        # 跨文档 §N 不得被当成「本文的小节」（#213）：指向别的文档的引用一律先遮蔽，
        # 否则任何「[单元测试判据 §4.3](…)」「组件文档 §10」都会误报——误报多的检查
        # 最后会被关掉，那比没有检查更糟。
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "## 1. 有效性",
                "",
                "见 [单元测试判据 §4.3](../unit-test-standard.md)、组件文档 §10、"
                "`general.md` §11.3、设计 §9。",
                "本文裸引用 §13 不存在 → 仍必须被抓到。",
                "",
            ]))
        cross_errors = check_active_doc_sections(["docs/components/sample.md"], tmp)
        if len(cross_errors) != 1 or "§13" not in cross_errors[0]:
            print("selftest FAIL: cross-doc §N must be exempt, only §13 reported; got:",
                  cross_errors)
            return 1

        # §N.M 的「有序列表条目」提示（#284 复盘 AC8）：文档用 ## 1. 编号标题 + 有序列表
        # 11 条时，第 11 条的合法写法是 §1 第 11 条；写成 §1.11 仍报错（判定不变），
        # 但报错文案要追加提示，说明该形态与正确写法。触发条件窄：num 形如 N.M 且 N 是
        # 本文声明过的编号标题 —— 否则不加提示。
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "## 1. 有效性",
                "",
                "1. 第一条",
                "2. 第二条",
                "3. 第三条",
                "4. 第四条",
                "5. 第五条",
                "6. 第六条",
                "7. 第七条",
                "8. 第八条",
                "9. 第九条",
                "10. 第十条",
                "11. 第十一条",
                "",
                "见 §1.11。",
                "",
            ]))
        list_errors = check_active_doc_sections(["docs/components/sample.md"], tmp)
        if len(list_errors) != 1 or "§1.11" not in list_errors[0] \
                or "§1 第 11 条" not in list_errors[0]:
            print("selftest FAIL: ordered-list §N.M must still be reported with a "
                  "'§1 第 11 条' hint; got:", list_errors)
            return 1

        # 正常编号标题（## 1.3. xxx）不触发提示：§1.3 是本文声明的编号标题，直接通过。
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "## 1.3. 有效性",
                "",
                "1. 第一条",
                "2. 第二条",
                "",
                "见 §1.3。",
                "",
            ]))
        numbered_heading_errors = check_active_doc_sections(["docs/components/sample.md"], tmp)
        if numbered_heading_errors:
            print("selftest FAIL: a declared numbered heading §1.3 must pass without a "
                  "hint; got:", numbered_heading_errors)
            return 1

        # 窄触发：§2.11 里的 2 不是本文的编号标题 → 仍报错，但不追加有序列表提示。
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "## 1. 有效性",
                "",
                "1. 第一条",
                "",
                "见 §2.11。",
                "",
            ]))
        narrow_errors = check_active_doc_sections(["docs/components/sample.md"], tmp)
        if len(narrow_errors) != 1 or "§2.11" not in narrow_errors[0] \
                or "第 11 条" in narrow_errors[0]:
            print("selftest FAIL: hint must stay narrow to declared numbered headings; got:",
                  narrow_errors)
            return 1

        # 源码注释契约引用检查（#221）：注释里的显式契约 §N 引用必须指向存在的契约与
        # 编号小节；字符串（含原始字符串与模板字面量）、模板正文与代码本身不算注释。
        # 坏引用覆盖行注释 / 块注释 / .vue HTML 注释 / CMake hash 注释 / 未知契约名 /
        # 缺失总则小节六种形态；小节号取互不为前缀的数字，避免弱断言（#221 review）。
        with open(os.path.join(tmp, CONTRACT_DIR, "sample.md"), "w", encoding="utf-8") as fh:
            fh.write("# 帧契约：示例契约\n\n## 2. 规则\n\n### 2.1 小节\n")
        os.makedirs(os.path.join(tmp, "apps", "demo"), exist_ok=True)
        with open(os.path.join(tmp, "apps", "demo", "sample.cpp"), "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "// 契约 sample §2.1 存在（文件名式）→ 通过。",
                "// 《帧契约：示例契约》§2 存在（标题式）→ 通过。",
                "// 总则 §11.3 存在（总则式）→ 通过。",
                "/* 块注释：契约 sample §6 不存在 → 必须被抓到。 */",
                "// 契约 ghost §1 未知契约 → 必须被抓到。",
                'const char* text = "契约 sample §88 在字符串里 → 忽略。";',
                'const char* raw = R"(契约 sample §87 在原始字符串里 → 忽略)";',
                "auto value = 1; // 契约 sample §5 小节不存在 → 必须被抓到。",
                "// 总则 §99 不存在 → 必须被抓到。",
                "",
            ]))
        with open(os.path.join(tmp, "apps", "demo", "panel.vue"), "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "<template>",
                "  <!-- HTML 注释：契约 sample §7 不存在 → 必须被抓到。 -->",
                "  <div>模板正文：契约 sample §86 不是注释 → 忽略。</div>",
                "</template>",
                "",
            ]))
        with open(os.path.join(tmp, "apps", "demo", "panel.ts"), "w", encoding="utf-8") as fh:
            # 转义反引号不得提前结束模板字面量，其后的 // 不是注释（#221 review）。
            fh.write("const tpl = `路径 \\` // 契约 sample §85 在模板字面量里 → 忽略`;\n")
        with open(os.path.join(tmp, "apps", "demo", "CMakeLists.txt"),
                  "w", encoding="utf-8") as fh:
            fh.write("# 契约 sample §4 不存在（CMake hash 行注释）→ 必须被抓到。\n")
        source_errors = check_source_contract_refs(tmp, contract_index(tmp))
        expected_tokens = ("§4", "§5", "§6", "§7", "ghost", "总则 §99")
        if len(source_errors) != len(expected_tokens) or not all(
                any(token in err for err in source_errors) for token in expected_tokens):
            print("selftest FAIL: source comments must flag exactly "
                  "§4/§5/§6/§7/ghost/总则§99, got:", source_errors)
            return 1

        # 表格列数检查（#237）：裸竖线会把一行拆成多列并静默吞掉尾列（#216 的破表
        # finding 只能靠人读出来）。转义 ``\|`` 不是列分隔符；代码块里的竖线不算。
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "| 主题 | 行为 | 文件 |",
                "|------|------|------|",
                "| 好的行 | 普通内容 | `a.cpp` |",
                "| 破表行 | 裸竖线 `sync|nosync|market` 会拆列 | `b.cpp` |",
                "| 转义行 | 转义 `sync\\|nosync\\|market` 不算列分隔 | `c.cpp` |",
                "```",
                "| 代码块 | 里的 `x|y` | 不算表格 |",
                "```",
                "",
                "| 宽度为 1 的分隔行 | 容忍 |",
                "|-|",
                "",
                "> | 引用块表头 | b |",
                "> |---|---|",
                "> | 破表行 | `p|q` |",
                "",
            ]))
        table_errors = check_table_columns(["docs/components/sample.md"], tmp)
        # 两处该报：第 4 行（裸竖线）与第 15 行（引用块里的裸竖线）。
        # 不该报：转义行、围栏代码块、宽度 1 的分隔行。
        if len(table_errors) != 2 or not any(":4:" in e for e in table_errors) \
                or not any(":15:" in e for e in table_errors):
            print("selftest FAIL: expected broken rows at lines 4 and 15, got:",
                  table_errors)
            return 1

        # 空行截断表格（#1100 / #1091）：GFM 下空行终止表格，表末行之后隔一个空行的
        # 孤立 `| ... |` 行会被当成新表头。块首行后没有紧跟分隔行即报错并给行号；
        # 空行后的完整新表仍是合法表格，不得误报。
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "| 主题 | 平台 | 症状 |",
                "|---|---|---|",
                "| 表末行 | Linux | 已登记 |",
                "",
                "| 孤立行 | Linux | 被空行切开 |",
                "",
                "## 相关",
                "",
                "| 新表头 | 列 |",
                "|---|---|",
                "| 新数据 | 内容 |",
                "",
            ]))
        truncated_errors = check_table_columns(["docs/components/sample.md"], tmp)
        # 只有第 5 行的孤立块首行该报（后一行是空行）；第 9-11 行是空行后的完整新表。
        expected_header_error = (
            "docs/components/sample.md:5: table header at line 5 is not followed by a "
            "separator row (blank line breaks the table?)")
        if truncated_errors != [expected_header_error]:
            print("selftest FAIL: expected only the blank-line-truncated header error at "
                  "line 5, got:", truncated_errors)
            return 1

        # 计划符号机制（#260 §5）：契约先行时契约里先写的名字代码里还不存在，契约文件可用
        # <!-- pending-symbol: name (#246) --> 显式标注。标注豁免「本文件」里该符号的缺失
        # 错误、汇总进待实现清单；未标注符号仍被抓到；围栏代码块内不解析。
        contract_rel = CONTRACT_DIR + "sample_contract.md"
        other_contract_rel = CONTRACT_DIR + "other_contract.md"
        with open(os.path.join(tmp, contract_rel), "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "<!-- pending-symbol: planned_widget (#246) -->",
                "计划中的 `planned_widget` 由后续实现。",
                "`ghost_symbol` 未标注 → 仍必须被抓到。",
                "",
            ]))
        pending_errors, pending_by_file, pending = check_pending_symbols([contract_rel], tmp)
        pending_symbol_errors = check_backticked_symbols(
            [contract_rel], tmp, pending_by_file=pending_by_file)
        if pending_errors:
            print("selftest FAIL: pending-symbol marker must be accepted, got:", pending_errors)
            return 1
        expected_pending = [(contract_rel, 1, "planned_widget", "246")]
        if pending != expected_pending:
            print("selftest FAIL: expected pending symbol planned_widget, got:", pending)
            return 1
        if pending_by_file != {contract_rel: {"planned_widget"}}:
            print("selftest FAIL: pending-symbol exemption must be file-scoped, got:",
                  pending_by_file)
            return 1
        if len(pending_symbol_errors) != 1 or "ghost_symbol" not in pending_symbol_errors[0] \
                or "planned_widget" in pending_symbol_errors[0]:
            print("selftest FAIL: marked symbol must be exempt, unmarked ghost still flagged; "
                  "got:", pending_symbol_errors)
            return 1
        report = pending_symbol_report(pending)
        if report != ["pending symbol(s) awaiting implementation: 1",
                      "  %s:1 planned_widget (#246)" % contract_rel]:
            print("selftest FAIL: pending-symbol report format changed:", report)
            return 1

        # 文件作用域：同名符号标在契约 A、未标在契约 B → B 的缺失错误仍必须被抓到。
        with open(os.path.join(tmp, contract_rel), "w", encoding="utf-8") as fh:
            fh.write("<!-- pending-symbol: shared_widget (#248) -->\n"
                     "`shared_widget` 待实现。\n")
        with open(os.path.join(tmp, other_contract_rel), "w", encoding="utf-8") as fh:
            fh.write("`shared_widget` 未标注 → 仍必须被抓到。\n")
        scope_errors, scope_by_file, scope_pending = check_pending_symbols(
            [contract_rel, other_contract_rel], tmp)
        scope_symbol_errors = check_backticked_symbols(
            [contract_rel, other_contract_rel], tmp, pending_by_file=scope_by_file)
        if scope_errors or scope_pending != [(contract_rel, 1, "shared_widget", "248")] \
                or scope_by_file != {contract_rel: {"shared_widget"}}:
            print("selftest FAIL: file-scoped marker parsing changed; got:",
                  scope_errors, scope_by_file, scope_pending)
            return 1
        if len(scope_symbol_errors) != 1 \
                or not scope_symbol_errors[0].startswith(other_contract_rel + ":") \
                or "shared_widget" not in scope_symbol_errors[0]:
            print("selftest FAIL: pending-symbol exemption must stay file-scoped; got:",
                  scope_symbol_errors)
            return 1

        # 围栏代码块内的标记必须忽略：既不声明计划符号，也不豁免围栏外的反引号符号。
        with open(os.path.join(tmp, contract_rel), "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "```markdown",
                "<!-- pending-symbol: planned_widget (#246) -->",
                "```",
                "`planned_widget` 在围栏外未标注 → 必须被抓到。",
                "",
            ]))
        fenced_errors, fenced_by_file, fenced_pending = check_pending_symbols(
            [contract_rel], tmp)
        fenced_symbol_errors = check_backticked_symbols(
            [contract_rel], tmp, pending_by_file=fenced_by_file)
        if fenced_errors or fenced_by_file or fenced_pending:
            print("selftest FAIL: pending-symbol marker inside a code fence must be ignored; "
                  "got:", fenced_errors, fenced_by_file, fenced_pending)
            return 1
        if len(fenced_symbol_errors) != 1 or "planned_widget" not in fenced_symbol_errors[0]:
            print("selftest FAIL: fenced marker must not exempt the symbol outside it; got:",
                  fenced_symbol_errors)
            return 1

        # 实现落地后未清标注 → stale 标注错误（把标注留在契约里会让「删符号仍能被抓到」
        # 失效）。stale 标记不再进豁免表/待实现清单。
        with open(os.path.join(tmp, contract_rel), "w", encoding="utf-8") as fh:
            fh.write("<!-- pending-symbol: real_symbol (#249) -->\n`real_symbol` 已实现。\n")
        stale_errors, stale_by_file, stale_pending = check_pending_symbols([contract_rel], tmp)
        if len(stale_errors) != 1 or "stale" not in stale_errors[0] \
                or "real_symbol" not in stale_errors[0]:
            print("selftest FAIL: implemented symbol with marker kept must report a stale "
                  "marker; got:", stale_errors)
            return 1
        if stale_by_file or stale_pending:
            print("selftest FAIL: stale marker must not exempt/list the symbol; got:",
                  stale_by_file, stale_pending)
            return 1

        # 非法标记必须报错并说明期望格式（否则写错语法会静默失效，等于没有机制）。
        with open(os.path.join(tmp, contract_rel), "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "<!-- pending-symbol: planned_widget -->",  # 缺 issue 号
                "<!-- pending-symbol: (#250) -->",  # 缺名称
                "<!-- pending-symbol: planned_widget other_widget (#251) -->",  # 一条多符号
                "",
            ]))
        malformed_errors, malformed_by_file, malformed_pending = check_pending_symbols(
            [contract_rel], tmp)
        if len(malformed_errors) != 3 or not all(
                "malformed pending-symbol" in err for err in malformed_errors):
            print("selftest FAIL: each malformed marker must be reported; got:",
                  malformed_errors)
            return 1
        if not all("<!-- pending-symbol: <snake_case_name> (#<issue>) -->" in err
                   for err in malformed_errors):
            print("selftest FAIL: malformed-marker error must state the expected format; "
                  "got:", malformed_errors)
            return 1
        if malformed_by_file or malformed_pending:
            print("selftest FAIL: malformed markers must not exempt/list symbols; got:",
                  malformed_by_file, malformed_pending)
            return 1

        # 机制不扩散：计划符号标记只在 docs/frame_contracts/ 下生效，其它活跃文档
        # （docs/components/、docs/agents/ 等）出现标记必须报错。
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("<!-- pending-symbol: planned_widget (#246) -->\n`real_symbol` 正常。\n")
        misplaced_errors, misplaced_by_file, misplaced_pending = check_pending_symbols(
            ["docs/components/sample.md"], tmp)
        if len(misplaced_errors) != 1 \
                or "docs/frame_contracts/" not in misplaced_errors[0]:
            print("selftest FAIL: pending-symbol marker outside docs/frame_contracts/ must be "
                  "reported; got:", misplaced_errors)
            return 1
        if misplaced_by_file or misplaced_pending:
            print("selftest FAIL: misplaced marker must not exempt/list symbols; got:",
                  misplaced_by_file, misplaced_pending)
            return 1

        # CMake glob 生成的测试 target（#1142）：file(GLOB ... tests/*_test.cpp) + foreach +
        # dz_add_test(<prefix>_${testname}) 在 configure 期拼出的目标名不是源码 token，
        # 旧检查器把文档里的反引号引用误报为缺失符号。只接受由实际 glob 命中文件推导出的
        # 目标名；伪造 target 与普通缺失符号仍必须被报。
        with open(os.path.join(tmp, "apps", "demo", "CMakeLists.txt"),
                  "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "file(GLOB DEMO_TESTS CONFIGURE_DEPENDS",
                '    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")',
                "foreach(testfile ${DEMO_TESTS})",
                "    get_filename_component(testname ${testfile} NAME_WE)",
                "    dz_add_test(dzdemo_${testname} SOURCES ${testfile})",
                "endforeach()",
                "file(GLOB DEMO_PATTERN_TESTS CONFIGURE_DEPENDS",
                '    "${CMAKE_CURRENT_SOURCE_DIR}/tests/alpha_*_test.cpp"',
                '    "${CMAKE_CURRENT_SOURCE_DIR}/tests/widget_test.cpp")',
                "foreach(testfile ${DEMO_PATTERN_TESTS})",
                "    get_filename_component(testname ${testfile} NAME_WE)",
                "    dz_add_test(dzdemo_md_${testname} SOURCES ${testfile})",
                "endforeach()",
                "",
            ]))
        os.makedirs(os.path.join(tmp, "apps", "demo", "tests"))
        for fixture_test in ("widget_test.cpp", "other_test.cpp", "alpha_one_test.cpp"):
            with open(os.path.join(tmp, "apps", "demo", "tests", fixture_test),
                      "w", encoding="utf-8") as fh:
                fh.write("// fixture test source\n")
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "`dzdemo_widget_test` / `dzdemo_other_test` / `dzdemo_md_alpha_one_test` / "
                "`dzdemo_md_widget_test` 由 CMake glob 生成 → 通过。",
                "`dzdemo_md_other_test` 不匹配第二组 glob → 必须报。",
                "`dzdemo_forged_test` 无法由 glob 推导 → 必须报。",
                "`ordinary_missing_symbol` 普通缺失符号 → 必须报。",
                "",
            ]))
        glob_errors = check_backticked_symbols(["docs/components/sample.md"], tmp)
        if len(glob_errors) != 3 or not all(
                tok in " ".join(glob_errors) for tok in
                ("dzdemo_md_other_test", "dzdemo_forged_test",
                 "ordinary_missing_symbol")):
            print("selftest FAIL: glob-generated test target must pass while forged "
                  "target and ordinary missing symbols are still flagged; got:",
                  glob_errors)
            return 1
        if any("dzdemo_widget_test" in err or "dzdemo_other_test" in err
               or "dzdemo_md_alpha_one_test" in err
               or "dzdemo_md_widget_test" in err for err in glob_errors):
            print("selftest FAIL: derived glob test targets must not be reported; got:",
                  glob_errors)
            return 1

        # 实测命中的三个 dzweb 目标名（#1142）：临时复刻 apps/webui 的 glob + foreach
        # 写法验证它们可由 glob 推导，不依赖具体文档是否保留反引号。
        os.makedirs(os.path.join(tmp, "apps", "webui", "tests"))
        with open(os.path.join(tmp, "apps", "webui", "CMakeLists.txt"),
                  "w", encoding="utf-8") as fh:
            fh.write("\n".join([
                "file(GLOB WEBUI_TESTS CONFIGURE_DEPENDS",
                '    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")',
                "foreach(testfile ${WEBUI_TESTS})",
                "    get_filename_component(testname ${testfile} NAME_WE)",
                "    dz_add_test(dzweb_${testname}",
                "        SOURCES ${testfile} ../master/tests/test_main.cpp",
                "        LABELS fast)",
                "endforeach()",
                "",
            ]))
        for fixture_test in ("logical_position_service_test.cpp",
                             "system_alerts_checks_test.cpp",
                             "system_alerts_service_test.cpp"):
            with open(os.path.join(tmp, "apps", "webui", "tests", fixture_test),
                      "w", encoding="utf-8") as fh:
                fh.write("// fixture test source\n")
        with open(doc, "w", encoding="utf-8") as fh:
            fh.write("`dzweb_logical_position_service_test`、"
                     "`dzweb_system_alerts_checks_test`、"
                     "`dzweb_system_alerts_service_test` 由 CMake glob 生成 → 通过。\n")
        webui_errors = check_backticked_symbols(["docs/components/sample.md"], tmp)
        if webui_errors:
            print("selftest FAIL: glob-generated dzweb test targets must pass; got:",
                  webui_errors)
            return 1
    print("selftest OK: symbol check detects missing symbols; path check covers regression + "
          "untracked-but-present files; section check catches stale §N in active docs "
          "(including the '§N 第 M 条' hint for ordered-list items); "
          "source-comment check catches stale contract refs and ignores strings; "
          "table check catches unescaped column-splitting pipes and headers without a "
          "separator row (blank line breaks the table?); pending-symbol check "
          "accepts planned contract symbols and rejects stale/malformed/misplaced markers; "
          "CMake glob-generated test targets are accepted while forged targets and "
          "ordinary missing symbols are still flagged; macros, wildcard macro families "
          "and call/template forms are checked; CONTRIBUTING.md and .opencode/skills/ "
          "are active docs")
    return 0


def main(argv):
    if "--selftest" in argv:
        return selftest()
    root = subprocess.run(["git", "rev-parse", "--show-toplevel"],
                          capture_output=True, text=True, check=True).stdout.strip()
    if argv:
        files = argv
    else:
        out = subprocess.run(["git", "ls-files", "-z", "--", "*.md"],
                             capture_output=True, check=True).stdout
        files = [f for f in out.decode().split("\0") if f]

    # 工作区已删、还没 `git add` 的 tracked 文档会出现在 `git ls-files` 里却没有实体
    # （#265：暂存删除后 ls-files 就不再列出，所以只有「删了没暂存」命中）。此前直接
    # open() 抛整段 FileNotFoundError，信息量为零。跳过并提示，退出码语义不变。
    missing = [rel for rel in files if not os.path.isfile(os.path.join(root, rel))]
    if missing:
        print("note: %d tracked doc(s) missing from worktree (unstaged deletion?): %s"
              % (len(missing), ", ".join(missing[:5]) + (" ..." if len(missing) > 5 else "")))
        files = [rel for rel in files if rel not in set(missing)]

    errors = []
    slugs_cache = {}
    for rel in files:
        with open(os.path.join(root, rel), encoding="utf-8", errors="replace") as fh:
            lines = strip_code_fences(fh.read())
        for lineno, line in enumerate(lines, 1):
            for target in LINK_RE.findall(line):
                if target.startswith(SKIP_PREFIXES) or target.startswith("<"):
                    continue
                raw_path, _, frag = target.partition("#")
                decoded = urllib.parse.unquote(raw_path)
                if decoded:
                    resolved = os.path.normpath(
                        os.path.join(os.path.dirname(rel), decoded)).replace(os.sep, "/")
                else:
                    resolved = rel
                resolved = resolved.lstrip("/")
                if resolved.startswith(LOCAL_ARCHIVES):
                    continue  # local-only archives: not verifiable in CI
                if not os.path.exists(os.path.join(root, resolved)):
                    errors.append(f"{rel}:{lineno}: missing target -> {target}")
                    continue
                if frag and resolved.endswith(".md"):
                    if resolved not in slugs_cache:
                        with open(os.path.join(root, resolved), encoding="utf-8",
                                  errors="replace") as fh:
                            slugs_cache[resolved] = heading_slugs(strip_code_fences(fh.read()))
                    if slugify(urllib.parse.unquote(frag)) not in slugs_cache[resolved]:
                        errors.append(f"{rel}:{lineno}: missing anchor -> {target}")

    idx = contract_index(root)
    contract_errors = check_contract_refs(files, root, idx)
    errors.extend(contract_errors)
    errors.extend(check_active_doc_sections(files, root))
    errors.extend(check_backticked_paths(files, root, tracked_repo_paths(root)))
    code_tokens = code_token_index(root)
    pending_errors, pending_by_file, pending = check_pending_symbols(files, root, code_tokens)
    errors.extend(pending_errors)
    errors.extend(check_backticked_symbols(files, root, code_tokens, pending_by_file))
    errors.extend(check_source_contract_refs(root, idx))
    errors.extend(check_table_columns(files, root))

    if pending:
        for line in pending_symbol_report(pending):
            print(line)
    for err in errors:
        print(err)
    if errors:
        print(f"FAIL: {len(errors)} broken link(s)/contract ref(s)/stale path(s)/"
              "stale symbol(s)/table row(s)")
        return 1
    print(f"OK: {len(files)} markdown files + source comments scanned, "
          "no broken links/paths/symbols/contract refs/table rows")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
