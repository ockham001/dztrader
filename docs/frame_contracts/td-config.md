# 帧契约：交易网关配置

本文件覆盖 `dztrader::FRAME_TD_REQ_MODIFY_CONFIG`（配置写请求）与 `dztrader::FRAME_TD_RTN_CONFIG`（配置全量回报）两个帧。总则见《帧契约：通用规则》。

两帧均使用 `dztrader::ExtInstFrameHeader` 扩展头：请求的 `instance_id` = 目标交易网关进程名，回报的 `instance_id` = 来源交易网关进程名（如 `"dztd_ctp"`）。

本契约仅覆盖**交易网关特有配置**（账户连接参数、查询间隔、柜台特有选项）。通用配置由各自独立契约覆盖：日志 → 契约 log；共享内存 → 契约 shm；进程管理 → 契约 process；自动登录/登出排程 → 契约 auto-login。账户登录状态见《帧契约：账户登录状态》；网关细状态见《帧契约：交易网关状态》。

**类型层真相源（CTP 类型，实现侧）**：`apps/ctp/td/td_config.h`（`TdConfig`/`TdConfigOp`/`TdConfigOpReq` 等）。JSON payload schema 以本契约为唯一语义真相源（总则 §6）。

**实现注记**：通用化（通用层 + `ext` 分层、进程级 `SetExt` 替代旧 `SetLockMode`）与启动主动推一次已随 #251 落地；旧 `SetLockMode` op 已按方案收敛规则删除，不留双实现。dzweb 已消费本帧：按 `instance_id` 维护配置镜像并 WS 推送（映射见契约 webui-ws），镜像域为 `td_config`。**旧扁平格式配置文件不再兼容**（账户连接参数从账户对象顶层移入 `ext`）：开发期无迁移义务，旧文件按 §6 校验失败处理。



---

## 1. 接口类型识别

交易网关配置帧的 payload 格式由**接口类型**决定。接口类型从 `instance_id`（进程名）派生，**payload 中不携带类型字段**。

### 派生算法

1. 去掉 `dztd_` 前缀得到 tail
2. tail 为空时不是合法的交易进程名（退化情况，不处理）
3. tail 中第一个 `_` 之前的部分为接口类型标识（`interface_type`）
4. tail 不含 `_` 时，`interface_type` = tail 本身

### 示例

| instance_id | tail | interface_type |
|---|---|---|
| `dztd_ctp` | `ctp` | `ctp` |
| `dztd_ctp_2` | `ctp_2` | `ctp` |
| `dztd_xtp` | `xtp` | `xtp` |

### 双侧约定

- **后台进程**：每个交易网关进程仅识别自身的接口类型，按自身类型的 schema 解析请求 payload、构造回报 payload；账户级通用字段（`account_id`/`account_name`/`enabled`/`trading_paused`/`risk_control_enabled`/`sync_instruments`/`compliance_thresholds`）与柜台特有字段（账户 `ext`）分层，新增接口类型不改通用层。
- **dzweb**：请求 payload 透传到目标进程（不解析、不校验柜台特有 `ext`），按 `instance_id` 路由；但**账户唯一性校验**读取通用层 `op`/`account_id`（§5）。收到回报后按 `instance_id` 定位进程，更新配置镜像并按网关整组 reconcile 账户注册表。

---

## 2. 数据结构（interface_type = `ctp`）

本节定义 CTP 类型的 JSON schema，是请求 / 回报 payload 的唯一语义真相源。通用层 + `ext` 的分层是跨接口类型约定：`ext` 内部键由各接口类型定义（本节为 CTP）。

### 2.1 配置操作（`op`）

| op | params 字段 | 状态保护 | 说明 |
|---|---|---|---|
| `AddAccount` | `account_id`\*、`account_name`、`enabled`、`trading_paused`、`risk_control_enabled`、`sync_instruments`、`compliance_thresholds`、`ext`\* | 否 | 追加账户配置；`account_id` 在本进程配置内重复即拒绝（全局唯一由平台入口校验，§5）；`ext` 为该接口类型的连接参数 |
| `RemoveAccount` | `account_id`\* | 否 | 删除账户配置；**不删除交易数据**（ADR 0045）；若该账户有活跃会话，执行时销毁会话并推 Offline（ADR 0045 决策 5） |
| `UpdateAccount` | `account_id`\* + 以下通用字段/`ext` 的任意子集 | 见下文 | 字段级 merge：通用字段缺失保留旧值；`ext` 内字段缺失保留旧值，`password` 缺失/空串/`"****"` 保留旧值；`frontends` 提供则整体替换。**`account_name` 不受状态保护**（纯展示字段，任意会话状态可改）；仅当请求触及连接参数（`ext` 内任何键）时才要求目标账户 `Idle` |
| `SetAccountEnabled` | `account_id`\*、`enabled`\* | 否 | 启用/禁用只影响后续连接请求（禁用后连接被拒），不强制断开已有会话（断开由连接控制帧负责） |
| `SetAccountRiskControl` | `account_id`\*、`enabled`\* | 否 | 账户级风控开关（`enabled` = 是否启用风控） |
| `SetTradingPaused` | `account_id`\*、`paused`\* | 否 | **暂停 / 恢复交易**（合规文档 5.5.1 条，§2.2 的 `trading_paused`）：`paused=true` 后该账户新报单本地被拒，**撤单不受影响**。盘中可改，Accepted 后立即对下一笔生效。这是**暂停交易的第一种手段**；第二种是「强制账号退出」，复用既有登出链路（契约 rest §2.9.10 的 `POST /api/td/accounts/{account_id}/logout`），不新增 op |
| `SetQryIntervals` | `qry_min_interval_ms` | 否 | 查询通道最小发送间隔（毫秒）；缺失字段保留旧值，提供值必须 > 0（默认 1100）。同一账户任意两笔 CTP 查询请求的最小间隔，登录链与运行期资金刷新共用，热更新立即作用于后续调度（契约 td-data-sync §4.1 / [ADR 0055](../adr/0055-td-query-channel-event-driven-fund-refresh.md)）。**无周期查询**（[ADR 0049](../adr/0049-position-pure-incremental-no-periodic-query.md)） |
| `SetExt` | `ext`\* | 否 | 进程级柜台特有配置的字段级补丁（缺失字段保留旧值）；`ext.rules` 为**全局层交易规则**（§2.3.1） |
| `SetProductRules` | `product_id`\*、`rules`\* | 否 | **品种层**交易规则补丁（key = CTP `ProductID`，如 `IF`）；`product_id` 非空且 ASCII 可见字符、≤ 40 字节；`rules` 为规则补丁对象（§2.3.1）或 `null` |
| `SetInstrumentRules` | `instrument_id`\*、`rules`\* | 否 | **合约层**交易规则补丁（key = CTP `InstrumentID`，如 `IF2606`）；`instrument_id` 非空且 ASCII 可见字符、≤ 80 字节；`rules` 同 `SetProductRules` |

> `*` 标注的字段为必填，缺失或类型不匹配为校验失败。

> **已删除的 op**：`SetAccountCurrency` 已随 [ADR 0065](../adr/0065-account-currency-not-platform-config.md) 删除——**平台不持有账户币种**（资金回报的 `CurrencyID` 当前未映射，币种为未知）。该 op 从无生产方，残留值属**非法枚举**：payload 解码即失败，走「日志 + `NOTIFY_UI` 错误通知（默认只进消息中心）」，**不排 RTN**（前端以 pending 超时兜底）——这是解码失败路径，与 params 校验失败的四件套不同（§3）。

> **三层交易规则**（[ADR 0068](../../docs/adr/0068-trading-rules-tiered-config.md)）：全局层在 `ext.rules`（复用 `SetExt`）、品种层与合约层各一个 op。合并顺序为**合约层 > 品种层 > 全局层 > 出厂默认**，逐字段取第一个「写了」的层。**盘中可改**：规则只影响下一笔下单，不改变在飞委托的回报与撤单，因此这三个入口都不要求 Idle。**拍平的输入**（三层规则、账户风控开关）发生变化时一次性拍平，下单热路径读拍平结果（§4）；与规则无关的配置 op 不触发重拍。
>
> **合约层与品种层条目删除**：`rules: null` 删除该 key 的整层条目（回到继承上层）；把某条目的每个字段都清成「继承」后条目自动删除（空条目与「没配」等价）。没有删除语义就永远无法撤销一条覆盖，只能手改配置文件。
>
> **状态保护**：`UpdateAccount` 触及**连接参数**（`ext` 内任何键）时，目标账户存在活跃会话（登录中/已登录/断线重连中）即拒绝，仅 `Idle` 允许（连接参数不可热改）；只改通用层字段（`account_name` 等）时不要求 `Idle`——展示名不是连接参数，改名不该逼用户先登出。`RemoveAccount` 不受状态保护，删除时销毁会话并推 Offline。拒绝走总则 §8 四件套（回滚 + 日志 + NOTIFY_UI 错误通知（默认只进消息中心）+ 回 `RTN_TD_CONFIG` 旧值）。

### 2.2 账户配置（通用层）

| 字段 | 类型 | 说明 |
|---|---|---|
| `account_id` | string | **柜台真实投资者代码**，不可变 key，全局唯一（跨接口类型，ADR 0045 / ADR 0056）。它是账户身份：下单 / 撤单路由键、交易库各表键（六张表的主键 / 唯一键都含 `account_id`，含 #739 的 `settlement_statements`、#933 的 `transfer_serials`）、账户级 `instance_id`（总则 §5）。字符集 ASCII 可见字符 `0x21`–`0x7E`（禁空格、禁 `:`、禁 `/`、禁 `\`、禁 `.`；后三者因 td 网关以 `account_id` 作每账户 CTP 流文件目录名，ADR 0057）；平台侧 ≤ 31 字节，CTP 侧 ≤ 12 字节（§2.3） |
| `account_name` | string | **展示名**，选填。留空 = 显示时回落 `account_id`（**不做写入时规范化**）。`trim` 后 ≤ 64 字节 UTF-8，无控制字符；比较前 NFC 规范化、字节精确比较（大小写敏感）。全局唯一且与 `account_id` **展平判定**（任意两账户的 id 与 name 两两不等；留空按 `account_id` 参与判定）。纯展示字段：**不参与路由、不进交易库、任何情况下不得影响交易**；取不到就回落 `account_id`。可修改 |
| `enabled` | bool | 是否启用，默认 `true`；禁用后连接请求被拒（**连接**语义，不影响已建立的会话） |
| `trading_paused` | bool | **暂停交易开关**（合规文档 5.5.1 条「限制账号交易权限」方式，[ADR 0070](../adr/0070-td-compliance-risk-control.md) 决策 7），默认 `false`。`true` 时该账户的**新报单在本地被拒**（推 `ORDER_REPORT(status=Rejected)`，`remark` 说明原因；不写 `dztrader::FRAME_TD_RISK_REJECT`——它不是风控拦截，见契约 td-risk-reject）。**只拦报单、不拦撤单**：暂停的目的是应急处置，而应急时往往更需要撤单来降低敞口，一起拦掉会在最需要降风险的时刻堵死唯一手段。与 `enabled` 的区别：`enabled=false` 拦的是**连接**（不接受新会话），`trading_paused=true` 拦的是**报单**（会话保持在线，行情/回报/查询/撤单全部正常）。盘中可改（不要求 Idle），Accepted 后立即对下一笔生效；不参与三层拍平、不进规则块 |
| `risk_control_enabled` | bool | 账户级风控开关，默认 `false` |
| `sync_instruments` | bool | **合约字典持久化开关**，默认 `false`（[ADR 0071](../adr/0071-instrument-schema-v2.md) 决策 5）。`true` = 该账户登录时查询到的合约**写入行情库**（`market.db`）的 `instruments` 表（[ADR 0073](../adr/0073-market-db-split-and-version-policy.md) 决策 1——合约字典属行情域元数据，自 #646 起不再住交易库 `trade.db`）；`false`（默认）= 照常查询、照常填内存合约表（下单要用），**只是不落库**。**默认 `false` 的理由**：`instruments` 是**全量覆盖**的字典表，行情写入者是**多账户共享**的——多个账户同时登录时同一 `instrument_id` 会被写 N 遍、`updated_at` 被反复刷新。通常只配一个账户为 `true`，其余按 `false` 作备用。与 `trading_paused` 一样属账户级输入（不进三层拍平），但**不支持盘中热改**：它决定的是登录期装载行为，改后下一次登录生效（改动本身不要求 `Idle`，也不影响已有会话）。第三方导入（《帧契约：rest》§2.12）也写同一张 `instruments` 表：td 的下次全量同步会 upsert 覆盖这些行（退市合约行 td 不再返回，可长期保留）——这是导入语义的已知边界，不是 `sync_instruments` 开关的职责。 |
| `compliance_thresholds` | object | 合规监测阈值（合规文档 5.2.2 条 / 合规文档 5.2.3 条 的日累计计数阈值，[ADR 0070](../adr/0070-td-compliance-risk-control.md) 决策 8/10）：`{order_count, order_cancel_count, duplicate_count}`，三个 int，**各自默认 0 = 不检查，且必须 ≥ 0**（负数没有语义：日累计计数恒 ≥ 0，阈值永远不会触发；负值按校验失败拒绝、不静默归 0——「配了 -1」与「没配」必须可区分，见 §7）。日累计计数达到或**超过**阈值时经 `NOTIFY_UI` 弹窗预警（不拒单）。可盘中热改（不要求 Idle）；Accepted 后立即对下一笔生效。字段级 merge：补丁缺失的键保留旧值 |
| `ext` | object | 该接口类型的连接参数（CTP schema 见 2.3） |

> **账户币种不在本层**：平台不持有账户币种（[ADR 0065](../adr/0065-account-currency-not-platform-config.md)）。资金回报自带的 `CurrencyID` **当前未映射**，因此平台内币种是**未知**——不展示、不猜。旧配置 / 旧请求里残留的 `currency_id` 键按《帧契约：通用规则》§8「未知字段忽略」丢弃，无需迁移（启动只解码不写回，下一次配置 op 落盘时消失）。

### 2.3 CTP `ext`

账户级 `ext` 键：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `broker_id` | string | 是 | 经纪公司代码 |
| `password` | string | 是 | 登录密码；回报中脱敏为 `"****"`，请求中缺失/空串/`"****"` 表示保留旧值 |
| `product_info` | string | 否 | 产品信息，可空 |
| `frontends` | array\<Frontend\> | 否 | 前置地址列表，默认空数组；连接时至少一个 `enabled` 且地址非空的前置，否则拒连 |
| `auth_code` | string | 否 | CTP 认证码，可空 |
| `app_id` | string | 否 | CTP AppID，可空 |
| `flow_dir` | string | 否 | 流文件目录；空 = 由网关自动构造 `$DZTRADER_HOME/flow/<进程名>/<account_id>/`（`account_id` 字符集已排除路径分隔符与点号，可直接作单级目录名，ADR 0057） |

> CTP 的 `UserID`（登录 / 认证）与 `InvestorID`（下单 / 撤单 / 结算确认）**都取通用层 `account_id`**，没有独立字段（ADR 0056）。**CTP 层校验**：`account_id` ≤ 12 字节（`TThostFtdcInvestorIDType[13]` 可用长度）、`broker_id` 非空；超长必须报错拒绝，**不得静默截断**（截断会把订单打到不存在的账户）。配置加载与每次 `AddAccount`/`UpdateAccount` 都校验，手改配置文件不能绕过；失败走总则 §8 四件套。

`Frontend`：

| 字段 | 类型 | 说明 |
|---|---|---|
| `address` | string | 前置地址，非空，如 `"tcp://180.168.146.187:10131"` |
| `label` | string | 可选人类可读标签，可为空 |
| `enabled` | bool | 是否启用，默认 `true`；多个启用前置同时注册，由接口库自动故障切换 |

进程级 `ext` 键（`SetExt` 补丁目标）：

| 字段 | 类型 | 说明 |
|---|---|---|
| `rules` | object | **全局层交易规则**（§2.3.1），默认未配置（`{}` 等价于不写该键） |

> **已删除 `enable_lock_mode`**（ADR 0068 决策 10 / #584）：它的 `Lock` 模式（`Close` → 反向 `Open`）与 AUTO 顺序表尾部的 `Open` 在报文上完全相同。旧配置文件里的该键按《帧契约：通用规则》§8「未知字段忽略」继续可加载（不抛、不致命退出，下一次配置落盘时消失）；旧 `SetExt` 请求里带该键同样忽略，网关记一条 WARN，不报错。

#### 2.3.1 交易规则（三层配置的层内容）

三层（全局 `ext.rules` / 品种 `SetProductRules` / 合约 `SetInstrumentRules`）**结构相同**，每层每字段都是可选的：

| 字段 | 类型 | 说明 |
|---|---|---|
| `auto_sequence` | array\<string\> | AUTO 开平顺序表，元素取 `"Open"` / `"CloseToday"` / `"CloseYesterday"`（ADR 0069 决策 1）；长度 ≤ 3。**整表替换**（顺序是有序整体，不能逐元素补丁） |
| `max_order_volume` | int | 单笔手数上限，`0` = 不检查；≥ 0 |
| `max_order_value` | number | 单笔金额上限（`volume × price × volume_multiple`），`0` = 不检查；≥ 0 且有限。精度需覆盖 int32 之外（IF 100 手 × 4000 点 × 300 = 1.2 亿），实现用 `double` |

**补丁语义（请求方向）**——这是总则 §8「任何位置出现 `null` 均为校验失败」的**显式例外**，仅限规则补丁对象内部：

| 形态 | 含义 |
|---|---|
| 字段缺失 | 保留该字段现有值 |
| 字段为 `null` | **清除本层该字段的覆盖**，回到继承上层 |
| 字段有值 | 覆盖 |

**回报方向（`RTN_TD_CONFIG`）**：未配置的字段**不出现**（不写 `null`）——回报是配置镜像而非补丁，写 `null` 会与补丁语义混淆。

**出厂默认**：三层都未配置 `auto_sequence` 时取 `["CloseYesterday", "CloseToday", "Open"]`（ADR 0069 决策 4）。阈值没有出厂默认，缺省即 `0` = 不检查（[ADR 0068](../../docs/adr/0068-trading-rules-tiered-config.md) 决策 9：写错方向 = 上线即对所有账户拒单）。`risk_enabled` 不进三层——它是账户级 `risk_control_enabled` 经拍平后的**有效值**（两者是「输入」与「有效值」的关系，不是两个开关）。

> **AUTO 顺序表的语义校验**（非空 / 以 `Open` 结尾 / 不重复 / `Open` 不在非末尾）在配置写入期执行，落地于 #581；本层只拒绝「结构上无法解释」的值（未知元素名、长度 > 3）。

### 2.4 配置全量结构（回报 payload）

| 字段 | 类型 | 说明 |
|---|---|---|
| `qry_min_interval_ms` | int | 查询通道最小发送间隔（毫秒），> 0，默认 1100；含义见 §2.1 / 契约 td-data-sync §4.1。字段 qry_account_interval_s / qry_flush_interval_ms 已随 ADR 0055 删除（从未接入 / 从未被消费） |
| `accounts` | array\<AccountConfig\> | 账户配置列表（2.2 + 2.3） |
| `ext` | object | 进程级柜台特有配置（2.3 进程级 ext，含全局层 `rules`） |
| `product_rules` | object\<string, Rules\> | 品种层交易规则（2.3.1），key = CTP `ProductID`。未配置为 `{}`；回报中**只出现已配置的品种** |
| `instrument_rules` | object\<string, Rules\> | 合约层交易规则（2.3.1），key = CTP `InstrumentID`。同上 |

```json
{
  "qry_min_interval_ms": 1100,
  "accounts": [{
    "account_id": "00001",
    "account_name": "我的主账户",
    "enabled": true,
    "trading_paused": false,
    "risk_control_enabled": false,
    "sync_instruments": false,
    "compliance_thresholds": {"order_count": 0, "order_cancel_count": 0, "duplicate_count": 0},
    "ext": {
      "broker_id": "9999",
      "password": "****",
      "product_info": "",
      "frontends": [{"address": "tcp://180.168.146.187:10131", "label": "telecom", "enabled": true}],
      "auth_code": "",
      "app_id": "",
      "flow_dir": ""
    }
  }],
  "ext": {
    "rules": {"auto_sequence": ["CloseYesterday", "CloseToday", "Open"], "max_order_volume": 100}
  },
  "product_rules": {
    "IF": {"auto_sequence": ["CloseYesterday", "Open"]},
    "rb": {"max_order_volume": 50}
  },
  "instrument_rules": {
    "IF2606": {"max_order_value": 120000000}
  }
}
```

> 上例读法：`IF2606` 的有效规则 = 合约层金额上限 + 品种 `IF` 的顺序表（`IF` 没配的阈值继承全局 `max_order_volume=100`）；`rb2701` = 全局顺序表 + 品种 `rb` 的手数上限 50。

### 2.5 登录密码内部回写（ADR 0086）

交易登录密码改密成功（`dztrader::FRAME_TD_PASSWORD_UPDATE_REQ` 且 `password_type="U"`；td 收到 `OnRspUserPasswordUpdate` 且 `ErrorID==0`，契约 td-account-ops）时，td 在本进程内同步登录凭据与配置（**不属于外部配置 op**，不经 `dztrader::FRAME_TD_REQ_MODIFY_CONFIG`）：

- **会话内存先更新**：立即把当前会话内存中的登录密码更新为新值；当前会话保持在线、不主动断开、不触发强制登出；该会话后续的断线重连、同进程内登出的再次登录，`ReqUserLogin` 都使用新密码。
- **内部回写配置**：以候选配置（复制当前 `TdConfig`，仅把目标账户 `ext.password` 置为新密码）→ 集中校验 `validate` → 原子落盘（`TdConfig::save`）→ 内存生效（`config_ = 候选`）的既有配置提交纪律执行；**不经过外部 `UpdateAccount` 的 Idle 状态保护**（账户在线时同样可回写），不受 `requires_idle` 约束，不改其它字段、不触发规则拍平/状态重推。
- **不广播 `RTN_TD_CONFIG`**：无论内部回写成功或失败，都不调用配置上报、不写 `RTN_TD_CONFIG`（也不在失败时回推旧配置）；密码在回报中恒为 `"****"`，推送无用且会清掉其它配置写操作的 pending。
- **落盘失败**：保留当前会话内存新密码，并让进程内 `config_` 中该账户的 `ext.password` 保持新值（避免本进程内登出后重登读旧配置）；**磁盘文件保持旧值**；td 发一条 `NOTIFY_UI` 错误通知（带 `account_id`、`popup=false`，只进消息中心）提示「登录密码已修改但本地配置未保存，请手工更新配置再重启」；改密结果本身不因落盘失败改判为失败。外部 `UpdateAccount` 的 Idle 保护与总则 §8 四件套回滚语义不变。
- **资金密码（`password_type="A"`）**：不触发本回写——不改账户配置、不改登录凭据、不影响登录会话、不写文件。
- **与配置镜像的关系**：`td_config` 镜像与 `td_rtn_config` 只由配置 op / 全量快照产生，本内部回写不更新镜像、不产生 `td_rtn_config`；镜像中的 `ext.password` 仍为脱敏占位 `"****"`。若之后发生成功的普通配置 op，本次内存中的新密码会随该次全量保存落盘。前端不得把 `td_rtn_config` 当作改密结果信号（改密结果只认 `td_password_update_rsp`）。
- **已知边界**：改密成功响应尚未到达前柜台断开时，本进程仍使用旧密码重连并可能停在既有登录失败态（ADR 0086 决策 5）；不做猜测性写入，由人工按失败提示处理。

---

## 3. dztrader::FRAME_TD_REQ_MODIFY_CONFIG

**语义**：请求目标交易网关执行配置操作（op-based 增量更新）
**数据流**：形态 1（总则 §4.2）——dzweb → 目标交易网关（帧头 `instance_id` = 网关进程名）；dzweb 透传请求 payload（接口类型识别见 §1）；前端入口 = 账户配置写端点（契约 rest）；响应帧 `RTN_TD_CONFIG` → dzweb 配置镜像 → WS（映射见契约 webui-ws，随实现票同步）
**Payload**：JSON

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `op` | string | 是 | 操作类型，取值见 2.1 |
| `params` | object | 是 | 操作参数，字段随 `op` 变化（见 2.1） |

```json
{"op": "AddAccount", "params": {"account_id": "00001", "account_name": "我的主账户", "enabled": true, "ext": {"broker_id": "9999", "password": "123456", "product_info": ""}}}
{"op": "UpdateAccount", "params": {"account_id": "00001", "account_name": "改名后的账户名"}}
{"op": "UpdateAccount", "params": {"account_id": "00001", "ext": {"password": "****"}}}
{"op": "SetQryIntervals", "params": {"qry_min_interval_ms": 1000}}
{"op": "SetExt", "params": {"ext": {"rules": {"max_order_volume": 100}}}}
```

**时序**：前端提交触发 → 必回 `RTN_TD_CONFIG`（总则 §7 兜底适用）；**例外**是 payload 解码即失败（解析失败 / `op` 非法枚举），此时无 `TdConfigOpReq` 可执行，只走日志 + `NOTIFY_UI`，不排 RTN（见下「解码失败场景」）。

**约束**：

- op-based 语义：每个 op 仅修改自身语义范围内的字段；`account_id` 是不可变 key（真实账户号变了就是另一个账户）。
- **暂停交易只拦报单、不拦撤单**（§2.2 的 `trading_paused` / `SetTradingPaused`）：暂停的目的是应急处置，而应急时往往更需要撤单降敞口。暂停状态**不影响**：撤单、回报处理、持仓/资金查询、行情。实现上是「限制账号交易权限」（账户级 bool）而非断开连接——会话保持在线，因此无需重登即可恢复。**不做「暂停策略执行」**：那是策略进程职责，td 管不到（ADR 0070 决策 7）。
- **`null` 语义**：`params` 内任何位置出现 `null` 均为校验失败（总则 §8）。
- 校验失败场景（**params 级**，走四件套）：`params` 缺失或非 object；必填字段缺失或类型不匹配（如 `account_id` 为空串）；字段值违反约束（如查询间隔 <= 0；`account_id` 超长 / 含非法字符；`account_name` 超长 / 含控制字符；`account_name` 与任何已配置账户的 id 或 name 重复；`compliance_thresholds` 任一值为负或类型不是整数）；op 目标不存在（`UpdateAccount`/`RemoveAccount`/`SetAccountEnabled` 等的 `account_id` 不在本进程配置中）或已存在（`AddAccount` 重复）；状态保护拒绝。
- **解码失败场景（payload 级，不排 RTN）**：payload JSON 解析失败；`op` 缺失或非合法枚举值（含已删除的 `SetAccountCurrency`）。此时整帧无法构成 `TdConfigOpReq`，只有日志 + `NOTIFY_UI` 错误通知（默认只进消息中心），前端以 pending 超时兜底——**没有可回滚的旧值，也不存在「回 RTN」的语义**。
- 失败四件套：总则 §8（回滚旧值 + 日志 + NOTIFY_UI 错误通知 + 回 `RTN_TD_CONFIG` 旧值）。
- 持久化必须先于回报（§6）。

---

## 4. dztrader::FRAME_TD_RTN_CONFIG

**语义**：交易网关上报当前配置（全量，脱敏）
**数据流**：形态 4（总则 §4.2）——交易网关（帧头 `instance_id` = 来源）→ dzweb；无前端入口；配置镜像（key = `instance_id`）→ WS（映射见契约 webui-ws）
**Payload**：JSON，**始终全量**，schema 见 2.4

payload 为 2.4 结构的安全 JSON（每个账户 `ext.password` → `"****"`）。成功推新值，失败推回滚后的旧值，失败原因通过 `NOTIFY_UI` 传达。

**触发场景**：

1. `TD_REQ_MODIFY_CONFIG` 应用后（成功=新值，失败=回滚旧值）
2. **交易网关启动初始化完成后主动推一次**（含配置为空的账户集），供 dzweb 账户注册表启动快照
3. `QUERY_FULL_SNAPSHOT` 响应（总则 §7）

**约束**：
- 始终全量：dzweb 直接整体覆盖该实例的配置镜像
- 脱敏：`password` 始终为 `"****"`，不暴露明文
- 回报先于/等于前端生效信号：前端 pending 由 `RTN_TD_CONFIG` 到达清除

**镜像**：dzweb 按 `instance_id` 维护交易网关配置镜像（供账户配置页），并按网关整组 reconcile 账户注册表（§5）；不进交易记录镜像。

---

## 5. 账户唯一性与注册表

`account_id` **全局唯一**（同一时刻一个账户只属于一个交易接口实例；跨接口类型也不冲突，ADR 0045）。`account_name` **同样全局唯一**，且与 `account_id` 展平判定（任意两账户的 id 与 name 两两不等，§2.2）——名字只是展示，但撞名会让界面出现两个同名账户，因此在平台入口一并拦截。

- **平台入口校验**：UI 添加/编辑账户时先查、dzweb 为权威校验点——按网关维护已知 td 配置，并持久化 `account_id → gateway` 注册表（`platform.db` 小表，尽力而为），使 dzweb 重启、网关停机期间仍能校验；已禁用/离线账户同样占位。写入请求帧前拒绝与任何已知账户重复的 `account_id`（同网关或跨网关）**以及重复 / 交叉冲突的 `account_name`**，拒绝不写 `TD_REQ_MODIFY_CONFIG`，失败经 REST 传达（契约 rest）。
- **注册表自愈**：配置回报（§4）到达时按网关整组 reconcile（以帧为权威，自愈错误状态）；内存优先、DB 写失败只记 ERROR、不阻塞账户操作；启动时加载注册表，加载失败则从空开始、随各网关配置回报重建（已知降级：最多少覆盖一个网关）；网关被移除时清掉该网关条目。
- **注册表内容**：持久化的列是 `account_id → gateway` 与 `account_name`（后者仅用于展示回落，不进任何业务判定；重启窗口内的空值回落 `account_id`）。
- **td 侧**：仅保留自身配置文件内的 `account_id` / `account_name` 查重（同一份配置内的自洽），不是跨网关防线。
- **启动期跨网关重复**：dzweb 收到配置帧时若发现同一 `account_id` 出现在两个网关，记 **CRITICAL** + `NOTIFY_UI` 弹窗提示用户处理（帧为权威，注册表按到达顺序改判归属，自愈到单一网关）；**不阻断网关启动、不自动登出**——这种状态只可能由手工修改配置文件造成，风险由改配置的人承担，平台的责任是检测并告警（ADR 0056）。
- **已知绕过**：手工修改配置文件、或从未被 dzweb 感知的网关配置可绕过平台校验——属用户自担风险（不因此引入跨进程锁 / 中心账户注册表 / master 协调，ADR 0045）。

---

## 6. 持久化与加载

- 请求应用成功后持久化到交易网关自身配置文件（默认 section `/td`）；保存失败先回滚内存再回 `RTN_TD_CONFIG` 旧值（四件套）。
- 进程启动时从文件加载并校验全量，分两级：
  - **文件缺失 / section 缺失**：用默认值并修复文件（自愈），不抛异常、不退出——这是"首次启动"的正常形态。
  - **内容非法 / 不可用**（JSON 解析失败 / 校验失败，含文件存在但无法打开或读取、含旧扁平格式、含已删除的 `ext.user_id` 之外的字段缺失、含 CTP `account_id` 超 12 字节）：**致命**——记 CRITICAL（含原因）后退出非零码，**不**回落默认值。理由：账户连接参数是运维资产，静默清空比启动失败更危险，且自愈后的空账户集无法被运维区分于"本来就空"。**旧格式不做迁移**：ADR 0056 硬切，删掉 `td` section 让进程自愈重生成后重新添加账户。
  - 两种情况下**启动都不发回报**；但启动初始化完成后仍按 §4 场景 2 主动推一次（当前生效值）。
- 查询通道最小间隔（`qry_min_interval_ms`）修改后立即生效——作用于登录链与运行期资金刷新的后续调度（持仓无周期查询，见 ADR 0049 / ADR 0055）；连接参数修改要求目标账户 `Idle`（§2.1 状态保护），`account_name` 不受该保护。
- 配置文件缺失时由进程自动生成默认配置（仓库不保留模板文件）。
- **回滚注意（三层规则键）**：`ext.rules` / `product_rules` / `instrument_rules` 是 #579 新增键。老版本读新文件不崩（未知字段按总则 §8 忽略），但老版本**首次保存配置时会整体重写 `td` section、静默丢掉这三个键**——升级后回滚需重配规则（或从备份恢复文件）。

---

## 7. 校验（仅写与总则不同的规则）

- `account_id`：非空、ASCII 可见字符 `0x21`–`0x7E`（禁空格、禁 `:`、禁 `/`、禁 `\`、禁 `.`、禁控制字符；后三个禁字符因 td 网关以它作每账户 CTP 流文件目录名，见 ADR 0057），平台侧 ≤ 31 字节；CTP 侧 ≤ 12 字节（§2.3）。**分层**：dzweb 校验通用层（长度 / 字符集 / 全局唯一），td 网关校验 CTP 层（12 字节）——dzweb 不解析 `ext`（§1 分层约定），因此 CTP 超限只能由网关报（四件套）。
- `account_name`（通用层，dzweb 权威校验；td 侧也自检同一份配置内不重复）：`trim` 后 ≤ 64 字节 UTF-8、无控制字符（ASCII < 0x20 与 `\t\r\n` 非法）；比较前 NFC 规范化、之后字节精确比较（大小写敏感）；与 `account_id` 展平判定唯一。
- **`trading_paused`**：`bool` 类型（`SetTradingPaused` 的 `paused` 同）；非 bool 按「内容非法」拒绝，不静默转 `false`——把「配了非 bool」静默当成「恢复交易」会在应急时反向执行。
- **`sync_instruments`**：`bool` 类型；非 bool 按「内容非法」拒绝，不静默转 `false`——静默转 `false` 会让「配了落库」的账户悄悄停止更新合约表，而该字段存在的理由正是区分「谁负责写合约表」。
- `account_id` **不得等于任何已注册进程名**（`dztraderd` / `dzweb` / `dzsysmon` / `dzmd_*` / `dztd_*` / `stg.*`）：账户级帧的 `instance_id` 就是 `account_id`，与进程级 `instance_id` 共用同一个镜像顶层键空间，同名会让两类实例的 `progress` 域互相覆盖。
- `frontends` 元素：`address` 非空才注册；无任何 `enabled` 且地址非空的前置时连接请求被拒（WARN + NOTIFY_UI）。
- **合规监测阈值（§2.2 的 `compliance_thresholds`）**：三个 int 字段均 ≥ 0（负值按「内容非法」拒绝，不静默归 0）。
- **交易规则（§2.3.1）**：层内阈值 ≥ 0 且 `max_order_value` 有限（非 NaN/inf——非有限值在比较里恒假，等于「配置看着生效却没拦住任何东西」）；`auto_sequence` 元素名只接受 `Open` / `CloseToday` / `CloseYesterday`（未知名字**拒绝**，不得静默丢弃：丢弃会让「配了平今」变成「没配」，而默认顺序方向与它相反），长度 ≤ 3；`product_id` / `instrument_id` 非空、ASCII 可见字符 `0x21`–`0x7E`、分别 ≤ 40 / 80 字节；空条目（每个字段都是「继承」）与「没配」等价，**网关写入时自动删除**（配置 op 的 `rules: null` 或逐字段清空都会删条目），回报里不得出现空条目；文件里手写空条目按「内容非法」致命退出（§6，不静默当作没配）。
- 接口实现必须显式校验 JSON 类型（`NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT` 会把缺失字段回退默认值、整体 `null` 解码为全默认结构且不抛错），不得依赖解码错误代替本节校验。

---

## 8. 镜像与前端义务

- dzweb：按 `instance_id`（= 网关进程名）更新镜像 domain `td_config` 并 WS 推送 `td_rtn_config`（映射见契约 webui-ws §2.2）；收到回报后按 §5 整组 reconcile 账户注册表。账户注册表的用途是账户配置页的唯一账户列表来源与唯一性预检（§5；契约 rest §2.9.9 与契约 rest §2.9.7），同时是**仪表盘账户范围**（持仓 / 资金实时列表）的投影来源——网关移除时 prune 到 `RTN_PROCESS_CONFIG` 里的 `dztd_*` 已注册进程（#792 / ADR 0079 Amend，契约 rest §2.9.1）；委托 / 成交 / 统计仍只覆盖在线（Ready）账户。
- 前端：配置页按 `interface_type`（从 `instance_id` 派生）选择账户表单字段；保存后以 `RTN_TD_CONFIG` 清除 pending 并整体覆盖本地镜像；不得展示明文密码；未知字段忽略（总则 §8）。
- 账户配置页的账户列表以注册表（经 REST 读端点返回的账户全集）为视角，而不是单网关的配置镜像——同一页面要同时展示多个交易网关的账户（契约 td-config §5 的跨网关唯一性）。
- 前端展示 `account_name`（留空回落 `account_id`），解析层在契约 rest §2.9.9 / webui-ws §5 定义；`account_name` 只在展示与表单出现，不用于任何路由或过滤。
- **改密内部回写（§2.5）不更新镜像**：`td_rtn_config` 不承载改密结果；前端改密弹窗只按 `td_password_update_rsp`（`request_id` 关联）清 pending/展示结果，不因配置镜像更新改变改密态；密码字段不回显、不保存。

---

## 9. 变更流程

本契约随交易网关配置实现演进；修改必须执行总则 §11.3 变更 checklist。
