# 分诊标签

技能用五个规范分诊角色表述；本文件把角色映射到本仓 issue 载体的实际标签字符串。

| mattpocock/skills 中的标签 | 本仓标签          | 含义                       |
| -------------------------- | ----------------- | -------------------------- |
| `needs-triage`             | `needs-triage`    | 维护者需要评估此 issue     |
| `needs-info`               | `needs-info`      | 等待报告者补充信息         |
| `ready-for-agent`          | `ready-for-agent` | 规格完整，可交给 AFK agent |
| `ready-for-human`          | `ready-for-human` | 需要人来实现               |
| `wontfix`                  | `wontfix`         | 不会处理                   |

技能提到某角色（如「apply the AFK-ready triage label」）时，用本表对应的标签字符串。

## 拍板闭环

- **`ready-for-agent` 前置**：spec **无未拍板项**；有未拍板项时先拍板，并把决策写进 issue 正文——不要等实现会话中途再问。
- **`/implement` 遇 `needs-triage`**：先跑决策清单（列出待拍板项 → 问用户 → 把决策写回 issue 正文 → 换标签），不要边实现边等拍板（#203 等人工决策 79 min，占该票墙钟 30%）。
- **开票只用 `./scripts/issue-create.sh`**（#617）：它在 `gh issue create` 之前校验正文必须有**非空 `## 拍板记录`** + **至少一条 `- [ ]` AC**，缺则拒绝并打印模板。裸 `gh issue create` 不再作为正常路径（#574–#588 波 13 张实现票 11 张正文缺该段，收尾只能退回提问）。
- **机器可读的合并授权**：`## 拍板记录` 里写 `- **合并授权**：auto`（CI 绿 + 双轴审查通过即合并关单，**默认**）或 `- **合并授权**：manual`（对应「先不合并，PR 留给我审」）。`scripts/closeout.sh` 读这个 token 决定是否 arm auto-merge。旧式条件式叙述（如「CI 绿 + 双轴审查通过即合并关单」）兼容判 `auto`，**无法识别的 free-text 才拒绝**（`check_ledger.py --authorization` 的口径）。spec 母票无 PR 落地，写 `- **合并授权**：不需要（母票无 PR，不以合并落地）` → 解析为 `not_required`，`closeout.sh` 显式拒绝且绝不 arm。
- **spec 母票收口时点声明**：spec 母票（标题 `[spec]` / `spec:`）的 `## 拍板记录` 可写 `- **母票收口**：Lead（最终 retro 后）`（未声明或写 `末张子票 L1` = 默认由最后一张子票 L1 收口）。声明 `Lead` 时，最后一张子票 L1 不自行关闭母票，只交 Lead 在最终 retro 无新票后收口；`check_ledger.py` / `gate.sh ledger` 全仓体检只对声明 `Lead` 的母票豁免「spec 母票可收口」ERROR（输出 `[INFO]`）。详见 [ticket-closeout.md](ticket-closeout.md) §6。
- **R4 报警不是开工阻塞**：`python3 scripts/check_ledger.py --issue <n>` 报缺段时，**开工前问一次**合并授权（用户刚发 `/implement`，在线概率最高），或直接补写该段；**禁止拖到 PR 创建后再问**（#617 复盘：#574–#588 夜间四票的 ask 合计 45.7 ks = 74% 墙钟）。可复制模板：

```markdown
## 拍板记录

- **来源**：#NNN 复盘 / 用户当面拍板 / ADR NNNN 决策 N（写清决策从哪来）
- **合并授权**：auto
- **关单纪律**：AC 全部勾选后才关闭；确需真机 / 人工验证的项标 `- [ ] ⏳`
- **父票**：Part of #NNN（无母票则删掉本行）
```

  `auto` 与 `manual` 的取舍见上面一条（spec 母票写 `不需要`，见「合并授权」条）；模板里的 AC 段（`## 验收标准` 的 `- [ ]`）是开票守卫的另一半——只写拍板记录、没有 AC 的正文同样会被 `issue-create.sh` 拒绝（R6 收口时无法判断达成情况）。
