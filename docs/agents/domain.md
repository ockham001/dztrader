# 域文档规则

本仓库的工程技能在探索代码库前按此消费域文档。

## 动手前读这些

- 根目录的 [`GLOSSARY.md`](../../GLOSSARY.md)（单上下文仓库；本仓无 `GLOSSARY-MAP.md`）
- [`docs/adr/`](../adr/)：读与你要动的区域相关的 ADR

这些文件暂时不存在时**静默继续**——不要提示缺失、不要建议先创建；术语与决策在真正解决时才由 `domain-modeling` 惰性补上。

## 使用术语表的词汇

输出里出现领域概念时（issue 标题、重构提案、假设、测试名），用 `GLOSSARY.md` 定义的词；不要漂移到它标记为 _避免_ 的同义词。

机械词表内的避免词由 `preflight` 的 `GLOSSARY avoided terms` 步（`scripts/check_glossary_avoid_terms.py`）拦截，其余 _避免_ 词仍人工核对；词表唯一维护处在脚本。

`GLOSSARY.md` 属活跃文档：反引号里的 snake_case 标识符必须已在代码中存在（`preflight` 的 `docs links` 步，`scripts/check_docs_links.py`），而 `pending-symbol` 标记只在 `docs/frame_contracts/` 生效、GLOSSARY 不能放（规则见 [general.md](../frame_contracts/general.md) §11.4）。所以**尚未在代码实现的字段/符号在 GLOSSARY 里不要加反引号**，写成纯文本（如「工作目录 work_dir」）；字段表与 `pending-symbol` 由契约承载，等实现落地后再加反引号。

当前态文档里的**交易库 schema 版本/表数**由 `preflight` 的 `td schema docs drift (#952)` 步（`scripts/check_td_schema_docs.py`）与 `libs/tdstore` 真相源机械对齐——规则、豁免与 allowlist 唯一维护在脚本头 docstring；升 schema 版本或增删交易表时，当前态文档（`GLOSSARY.md` / `README.md` / `docs/**`，不含 ADR 与归档目录）需同步，历史语境行按脚本判据豁免或显式登记。

概念不在表里是信号：要么你在发明项目不用的语言（重新考虑），要么确有缺口（留给 `domain-modeling` 补）。

## 本仓 ADR 规则（覆盖技能默认格式）

**何时必须写**：判据（三条触发条件）只在根 [AGENTS.md](../../AGENTS.md) §三「ADR」维护，此处不抄副本。

**写法**：`docs/adr/NNNN-<slug>.md`，编号**只增不回收**。模板 = Status / Context / Decision / Consequences（+ 需要时的 Supersedes 段，结构参考 0002、0003）。Decision 必须写明**为什么不用另一个方案**；20 行内讲清，超过说明决策不聚焦。

**约束**：一经 **Accepted 不修改** —— 推翻写新 ADR，旧 ADR 加 Supersedes 引用；契约重编号的 old→new 映射见 ADR 0003。历史文档（`docs/specs/`、`docs/plans/`）不改。**唯一例外**：修正失效链接指向与错别字（随提交说明，不改决策内容）。

**机械守卫（#687，判据于 #951 收紧）**：`preflight` 的 `adr immutability` 步（`scripts/check_adr_immutable.py`）对 base 上已存在的 `docs/adr/NNNN-*.md` 按二级标题切段——只有 `Status` 段不检查（Supersedes 引用写在那里）；其余已存在段（含已存在的 `## Amend` / `## 修订`）必须与 base 逐行一致，段内新增行、删除行、改写行一律报错，且已存在非 `Status` 段的相对顺序不可变；只允许在所有已存在非 `Status` 段之后（文末）新增段（含 `## Amend (#<issue>)`）。判据与豁免（文件内 `<!-- adr-immutable-exempt: <理由> -->` / `--allow-text-only`）只维护在脚本的模块注释里，本文件不抄副本。变更一律写进文末新的 `## Amend (#<issue>)` 段（先例：ADR 0006 / 0051 / 0077 用 `## Amend`，0010 用 `## 修订`，两种形态都按「文末新段」处理）。

**不引用本地归档路径**：`docs/plans/`、`docs/specs/`、`docs/superpowers/` 不在版本控制内（公开仓库不可见），新 ADR 引用它们等于制造悬空链接。

## 与 ADR 冲突时

输出与既有 ADR 矛盾时**显式指出**，不要静默覆盖：

> _与 ADR-0013（不做状态与费率）矛盾，但值得重开，因为……_
