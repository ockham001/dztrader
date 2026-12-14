# dzdp_gm —— 掘金量化数据提供商

dzdp_gm 是从**掘金量化（myquant）**第三方终端拉取合约元数据、补写本系统合约表的数据提供商
（设计与边界见 #812 与 [ADR 0082](../adr/0082-third-party-instrument-import-writer.md)，接线实现见 #819 起）。

本文档承载两部分：**#817 真机探针的四项「调用形态」结论**（2026-12-12 实测，§1–§7，是
实现票的直接依据）与 **#819 / #820 的 `dzdp_gm` 实现契约**（§8–§9：CLI / 退出码 / 批次状态 /
提交闭环（`commit` / `discard` / `gc`）/ 配置 / 下游接缝 / 真机验证记录）。文中每个探针结论
都附实测命令口径、**原始错误码与返回条数**；原始日志在 `.cache/817/`、`.cache/819/`、
`.cache/home_836/`（不入库，可按 §6 复现）。

结论一句话：**四项里三项与设计假设一致；一项（§3.3）与 AC 预期不符**——历史截面的回溯边界
**不会**报「超出业务授权范围」；§3.1 的「若报令牌错误则退回旧调用」是条件句，实测条件不成立。

---

## 1. 探针环境（结论的适用范围）

| 项 | 实测值 | 说明 |
|---|---|---|
| 探针日期 | 2026-12-12（周六，**非交易日**） | 截面类调用的「今天」语义与交易日不同，见 §3.2 |
| 终端地址 | `192.168.0.20:7001`（Windows 终端主机，主机名已脱敏） | 从 Linux 开发机经 SSH 隧道接入，见 §2 |
| 终端版本 | 3.23.0.9 | 掘金终端「关于」页 |
| 账号 | 基础版账号（手机号已脱敏），终端界面显示「基础版」 | **免费/基础版**；SDK 无权益查询接口，只能看界面 |
| Python SDK | `gm` **3.0.193**（包版本），C SDK **3.9.10** | 两个版本号不同，不要混用（见 §3 各表） |
| Python 环境 | `.cache/tq/venv`，Python 3.14.4 | 仅作对照验证，**不是产品依赖**；调用需 `PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION=python` |
| C++ SDK | `third_party/gm/linux`（3.9.10，含头文件与 `libgm3-c.so`） | #814 已入库；`get_version()` 返回 `3.9.10` |
| 连接方式 | `set_serv_addr("127.0.0.1:7001")` + `set_token(<token>)` 后**直接调用数据函数** | 无需 `Strategy::run()`（gmi_init 是 Python 封装内部初始化，vendored C++ 头文件无此符号）；C++ 侧实测（§4） |

本票四项结论都来自「同一份 `libgm3-c.so`」：Python 包内的动态库与 C++ SDK 入库的二进制哈希一致
（#812 已查实），因此 **Python 侧验证过的调用形态对 C++ 成立**；本文档另用一条独立 C++ 探针
（`g++` 直连 `libgm3-c.so`）复核了关键路径与返回结构（§4）。

---

## 2. 接入前置：7001 与 7050 两个端口都必须可达

### 2.1 只放行 7001 会「静默挂起」，不报错

Windows 终端机器上实际监听两组端口：

| 端口 | 进程 | 用途 |
|---|---|---|
| 7001–7004 | `goldminer3.exe`（主进程） | 终端服务 / 策略服务 |
| 7050–7051 | `goldminer3.exe`（数据服务进程） | **行情/数据服务** |

从 LAN 实测只有 **7001** 可达；7050 被 Windows 防火墙丢弃（TCP SYN 无响应）。后果不是错误码，
而是**所有数据查询在 C 层无限等待**（`get_version()` 是纯本地函数，会误判「已连通」）：

- 直连 `192.168.0.20:7001` 时，`ss` 观测到 SDK 向 `192.168.0.20:7050` 持续 `SYN-SENT`；
  `get_instruments(...)` 300 s 不返回、不抛错；
- 同时转发 7050 后，同一调用 **0.56 s** 返回（本票 Python/C++ 探针实测）。

### 2.2 可行接入形态（本票采用）

SDK 由 `set_serv_addr(…)` 传入地址的 **host** 推导数据服务端口（7001→7050）。因此：

```bash
# 本机同时转发两个端口，serv_addr 指向本机
ssh -F /dev/null -N -L 7001:127.0.0.1:7001 -L 7050:127.0.0.1:7050 <user>@<terminal-host>
# Python/C++ 侧
api.set_serv_addr("127.0.0.1:7001")   # C++: set_serv_addr("127.0.0.1:7001")
api.set_token(os.environ["GM_TOK"])    # C++: set_token(getenv("GM_TOK"))
```

**对 #819 的影响**：dzdp_gm 进程所在机器必须让 **7001 与 7050 同时可达**（放行规则或隧道），
否则表现为「无响应」而非「连接失败」，排查成本高。

### 2.3 token

- 取值：掘金终端「系统设置 → 密钥管理(Token)」，40 位十六进制串；用户另口述过一个 UUID 形态
  的串，与终端 Token 不匹配（更像策略 ID），本次**只用终端 Token 认证**。
- **只经环境变量传入**（`GM_TOK`），不写入仓库、配置模板或日志；异常消息落盘前替换为 `<TOKEN>`。
- 实测：同一 token 在 Python 与 C++ 侧均可认证（本次所有成功调用都经 §2.2 的 7001+7050 隧道）。

---

## 3. 四项结论

> 四项原文见 #812 §Further Notes「实现前必须完成的一次真机探针」。

### 3.1 项1：分类参数**不触发**令牌类错误；正确分类码是 1040 而不是常量 4

**结论**：主调用所需的分类参数（`sec_type1=…`/`sec_type2=…`）**不会**触发令牌类错误，
**不需要**退回旧调用。正确取值不是 Python 包里 `gm.enum.SEC_TYPE_FUTURE=4`（Python 侧枚举，非 C++ 头文件宏），而是**复合分类码**：

| sec_type1 | 含义 | 实测条数 |
|---|---|---|
| **1040** | 期货（含 659 个虚拟合约） | 11,321（静态）/ 10,690（最新截面） |
| 0 | 不过滤（全部大类） | 22,799（静态） |
| 104001 / 104003 / 104006 | sec_type2：股指 / 商品 / 国债期货 | 614 / 10,527 / 180 |

传 `sec_type1=4`（以及本次复测的 11 个其它非法值 1,2,3,5,6,7,8,10,20,100,4001）**不报错**：`status=0` + **0 行**，静默空结果。

**实测证据**：

| 调用（Python） | 结果 | 耗时 |
|---|---|---|
| `get_symbol_infos(sec_type1=1040)` | 11,321 行 | 1.28 s |
| `get_symbol_infos(sec_type1=0)` | 22,799 行 | 1.54 s |
| `get_symbol_infos(sec_type1=N)`，N∈{1,2,3,4,5,6,7,8,10,20,100,4001} | 全部 **0 行**、`status=0` | 3–7 ms |
| `get_symbols(sec_type1=1040, trade_date="2026-12-11")` | 1,511 行 | 0.73 s |

**关于令牌类错误 1026**（`ERR_UPDATE_ENTOKEN`「更新令牌错误」，定义在 `third_party/gm/linux/include/error.h`）：

- 历史上（12-07 会话）该错误确实在**新数据函数 `get_symbol_infos(…)` 路径**上出现过
  （`sec_type1=2/1010/1001` 三次均 1026），但当时**从未传过正确值 1040**；
- 本次复核旧会话的三个值：**1010 是新接口的有效码**（今天返回 5,684 行、无 1026，旧会话的 1026 更可能是
  偶发令牌刷新而非取值错误），`2` 复测为 0 行、无 1026，`1001` 未单独复测；另测 11 个非法值均
  `status=0` + 0 行、无 1026；用正确值 1040 正常返回 11,321 行；
- 本次上百次调用中 1026 仍出现 **2 次**，但都发生在**与分类参数无关**的调用上
  （`get_instruments()` 全量一次；`get_history_instruments(…)` 宽日期区间一次，10.05 s 后抛出），
  且**重试均成功**（同进程连打 6 次全量 `get_instruments(…)` 全部 OK，2.0–2.2 s/次）。

**与设计假设的差异**：设计假设是条件句「**若**主调用分类参数报令牌错误，**则**退回旧调用」；实测条件
**不成立**（不报错），因此**不需要退回**。另：1026 是**偶发、可重试**错误，不应按「鉴权失败/无权限」降级。

**对实现的影响**：直接用 `sec_type1=1040`；把 1026 归入「可重试（退避 1–2 次）」，
不要当永久失败、不要因此切旧接口。旧调用兜底路径仍成立（§3.2：`get_instruments()` 无参 20,895 行；Python 侧返回 36 列、数值为
`double`；C++ 老接口 `DataSet` 只有 17 列，见 §4），但**不是必需**。

### 3.2 项2：不给过滤条件的查询**包含已退市合约**，静态字段一趟拿全

**结论**：成立。省略时间/过滤的查询返回**最新截面（含已退市，每个标的的最后一条日频快照）**，不是「今天」：

| 调用 | 返回条数 | 说明 |
|---|---|---|
| `get_symbol_infos(sec_type1=0)`（静态） | **22,799**，1.5 s | 全部标的、全部历史；每条都带 `listed_date` 与 `delisted_date` |
| `get_symbols(sec_type1=0, trade_date 省略)`（最新截面，每标的一条） | **21,822**，3.27 s | 每个标的最后一条日频快照 |
| `get_symbols(sec_type1=1040, trade_date 省略)` | **10,690** | 期货类最新截面（10,031 期货 + 659 虚拟合约） |
| `get_instruments()`（老接口，无参） | **20,895**，2.1–2.7 s | 含已退市；比静态表少 1,904 个「从未产生日频快照」的标的 |

已退市证据（静态表）：

- 期货 11,321 条中**已到期 9,616 条、在市 1,705 条**；最早挂牌 `1995-01-01`、最早退市 `1995-05-15`；
- 已知已退市合约均在返回中：`SHFE.rb2210`（2022-10-17 到期）、`SHFE.rb1501`（2015-01-15）、
  `CZCE.WT901`（1999-01-21）。

**注意「不给过滤」的具体形态**：新接口 `get_symbol_infos(…)` / `get_symbols(…)` 的 `sec_type1=…` 是
**必填无默认**，所以「不过滤」要显式传 `sec_type1=0`；真正零参的是老接口 `get_instruments()`。

**与设计假设的差异**：无——与 #812 已查实事实「`trade_date` 省略 = 最新截面含已退市」一致，
本次把该断言升级为真机实测。

**对实现的影响**：静态字段**一趟拿全**（22,799 行，一次调用）；日频字段
（合约乘数、保证金率 `SymbolContent.margin_ratio`、涨跌停、结算价）仍必须第二趟（`SymbolContent` 专属，见 §4），
两趟设计成立。取数**不需要**按交易所/品种分批（§3.4）。

**字段差异陷阱**：`SymbolInfo`（静态）**有** `price_tick`/`listed_date`/`delisted_date`、**没有**
`multiplier`/`SymbolContent.margin_ratio`；`SymbolContent`（日频）**有** 合约乘数 / 保证金率 `SymbolContent.margin_ratio` 等
（`third_party/gm/linux/include/gmdef.h` 的 `SymbolInfo` / `SymbolContent` 结构）。C++ 老接口 `get_history_instruments(…)` 的
`DataSet` 只有 17 列动态字段，**不含** `price_tick`/`listed_date`/`delisted_date`/`SymbolInfo.sec_name`
等静态列——静态字段必须走 `get_symbol_infos(…)` 或 `get_instrumentinfos(…)`（§4）。

### 3.3 项3：历史截面回溯到 **2005 年**（数据覆盖边界），**不报**「超出业务授权范围」

**结论**：历史截面（`get_history_instruments(…)` / `get_history_symbol(…)`，即标的日频快照）**没有观察到
授权深度上限、没有 2002**；边界由**提供商的数据覆盖起点**决定，表现为 `status=0` + **0 行**。
超出覆盖范围**不会**看到「超出业务授权范围」类错误码。

**实测证据（历史截面，老/新接口一致）**：

| 标的 | 起始日期 | 结果 | 首行 |
|---|---|---|---|
| `SHFE.fu0506`（2005 到期） | 1990-01-01 | 93 行 | **2005-01-04** |
| `SHFE.cu0706`（2007 到期） | 1990-01-01 | 242 行 | 2006-06-19 |
| `SHFE.rb1501`（2015 到期） | 1990/2000/2005/2010 | 均 243 行 | 2014-01-17 |
| `SHFE.rb2210`（2022 到期） | 1990-01-01 | 243 行 | 2021-10-18 |
| `CZCE.WT901`（**1999** 到期） | 1990-01-01 | **0 行，status=0** | — |
| `SHFE.rb2701`（在市） | 1990-01-01 | 219 行 | 2026-01-16（上市日） |
| `CFFEX.IF2612`（在市） | 1990-01-01 | 160 行 | 2026-04-20（上市日） |

按交易日取历史截面（`get_symbols(sec_type1=1040, trade_date=…)`）：

| 交易日 | 返回条数 |
|---|---|
| 2026-12-11 | 1,511 |
| 2015-01-05 | 747 |
| 2010-01-04 | 304 |
| 2005-01-04 | 79 |
| 2000-01-04 | **0**（`status=0`，无数据） |

**对照：bar 行情路径确实有授权窗口且报 2002**。`history(symbol="SHFE.rb2701", frequency="60s",
start_time="2025-01-01", …)` →：

```
status=2002
message=超出业务授权范围; [ERR_NO_DATA_PERMISSION] rpc error: code = PermissionDenied
        desc = [ERR_NO_DATA_PERMISSION] 只允许下载[期货]品种的除今天外, 最近 180 个自然日的历史行情Bar数据,
        查询起始日期不早于 2026-06-15
```

（2002 = `ERR_PAPAM_PERMISSION_DENIED`「超出业务授权」；日线 bar 不受此限：`SHSE.000001` 从
1995-01-01 起返回 7,755 行、首行 1995-01-03。）

**与设计假设的差异（本票唯一一项不一致）**：AC 预期「超出时应看到超出授权范围类错误码」——
历史截面路径**不成立**，该错误码只出现在 bar/tick 行情路径。

**对实现的影响**：

- 不能靠 2002 判断历史截面越界；应把每合约的 `start_date` 取 `listed_date`（或统一 2005-01-01）、
  `end_date` 取 `delisted_date`，**以「0 行」判定无数据**并计入跳过统计，**不要重试**；
- 全量导入的「最早可导年份」实测是 **2005**（最早有日频截面的样本是 2005-01-04 的 `SHFE.fu0506`）；
  1999 年合约（`CZCE.WT901`）返回 0 行；历史交易日截面只抽测了 2000-01-04（0 行）与 2005-01-04（79 行），
  2001–2004 未直接抽测。静态字段不受此限（静态表覆盖到 1995 年挂牌合约）。

### 3.4 项4：「全部历史合约」单次调用**未见条数/请求体上限**，元数据取数不需要分批

**结论**：合约元数据两趟都能**单次拿全**，没有撞到任何上限：

| 调用 | 单次返回 | 耗时 | 分交易所求和对账 |
|---|---|---|---|
| `get_symbol_infos(sec_type1=0)` 静态全量 | **22,799** 行 | 1.5 s | 9 个交易所分别调用求和 = 22,799（相等，未截断） |
| `get_instruments()` 日频合并全量 | **20,895** 行 | 2.1–2.7 s | 9 个交易所分别调用求和 = 20,895（相等） |
| `get_symbols(sec_type1=0, trade_date 省略)` 最新截面 | **21,822** 行 | 3.27 s | — |
| 请求体：一次传 **20,895 个 symbols** 给 `get_instruments(symbols=…)` | 20,895 行 | 2.39 s | 未见请求体上限 |

**逐日历史截面的批量行为**（`get_history_instruments(symbols=…)`，全生命周期 1990→2026）：

| 标的数 | 返回行数 | 耗时 | 错误 |
|---|---|---|---|
| 10 | 734 | 0.69 s | 无 |
| 50 | 4,389 | 1.26 s | 无 |
| 100 | 9,482 | 1.89 s | 无 |
| 200 | 19,953 | 3.38 s | 无 |
| 400 | **39,634** | 6.48 s | 无（**已超过文档标注的 33,000 条**，未见截断） |
| 1,000 | **143,194** | 21.04 s | 无 |
| 3,000 | **592,423** | 80.63 s | 无 |
| 10,031（仅取 2026-12-11 单日截面） | 880 | 0.76 s | 无 |

> 同日截面口径差异：`get_history_instruments(…)`（只返回**真实存在日频记录**的合约）为 880 条，
> `get_symbols(sec_type1=1040, trade_date="2026-12-11")`（按静态登记的在市合约展开）为 1,511 条。
> 两套口径都可用，但取「最新合约清单」用前者、取「该日全量合约集合」用后者，不要混算。

> 官方文档写「`get_history_instruments(…)` 单次最多返回 33,000 条」，实测到 **592,423 条**仍正常返回，
> 说明该数字不是硬上限（或已过时）。但**不要用它做单次全量**：实测 3,000 标的 = 592,423 行
> （≈197.5 行/合约），全部 10,031 个期货合约的全生命周期约 **200 万行**——实测「10,031 标的 ×
> 全历史（1990→2026）」单次调用
> **700 s 内未返回**（超时中止，无错误码）。实现若需要逐日全历史，按「每合约一次」或按行数
> 预算分批；3,000 标的 / 592,423 行 / 80.6 s 可作可用性参考。

**与设计假设的差异**：无（AC 问「是否撞上限，若撞则需分批」；答案是**元数据不撞、不需要分批**，
逐日截面按预算分批）。

**对实现的影响**：dzdp_gm 的元数据取数 = **两次全量调用**（静态 + 日频），无需按交易所拆分；
真正的成本在逐日历史截面（如将来需要），那部分才需要分批。

---

## 4. Python → C++ 调用形态映射（#819 直接引用）

C++ 侧函数与结构体在 `third_party/gm/linux/include/gmapi.h` / `gmdef.h`；全部经下述 C++ 探针实测
（`g++ -std=c++17 -I third_party/gm/linux/include probe.cpp -lgm3-c`，跑通，返回条数与 Python 一致）。

| 用途 | Python `gm.api`（实测） | C++ `gmapi.h`（实测） | 返回结构 / 取值 |
|---|---|---|---|
| 连接 | `set_serv_addr(addr)` / `set_token(tok)` / `get_version()` | 同名 C 函数 | C++ `get_version()` = `3.9.10`（C SDK 版本）；Python `gm.__version__` = `3.0.193` |
| 静态基本信息（全历史） | `get_symbol_infos(sec_type1, sec_type2=0, exchanges=None, symbols=None)` | `DataArray<SymbolInfo>* get_symbol_infos(long long sec_type1, long long sec_type2=0, const char* exchanges=NULL, const char* symbols=NULL)` | `SymbolInfo`（`gmdef.h`）：`symbol, sec_type1, sec_type2, board, exchange, sec_id, sec_name, sec_abbr, price_tick, trade_n, listed_date, delisted_date, underlying_symbol, option_type, option_margin_ratio1/2, call_or_put, conversion_start_date, update_time, sec_type, delisting_begin_date` |
| 指定交易日截面（含日频动态） | `get_symbols(sec_type1, sec_type2=0, exchanges=None, symbols=None, skip_suspended=True, skip_st=True, trade_date="")` | `DataArray<SymbolContent>* get_symbols_by_date(long long sec_type1, long long sec_type2=0, const char* exchanges=NULL, const char* symbols=NULL, bool skip_suspended=true, bool skip_st=true, const char* trade_date=NULL)` | `SymbolContent`（`gmdef.h`）：`trade_date, is_adjusted, is_suspended, position, settle_price, pre_settle, pre_close, upper_limit, lower_limit, turn_rate, adj_factor, margin_ratio, conversion_price, exercise_price, multiplier, is_st` + 内嵌 `info`（`SymbolInfo`） |
| 单标的全生命周期日频 | `get_history_symbol(symbol, start_date="", end_date="")` | `DataArray<SymbolContent>* get_history_symbol(const char* symbol, const char* start_date=NULL, const char* end_date=NULL)` | 同 `SymbolContent`（实测 `SHFE.rb1501` 243 行，与老接口一致） |
| 老接口：合并截面（每标的一条） | `get_instruments(symbols=None, exchanges=None, sec_types=None, …)` | `DataSet* get_instruments(const char* exchanges=NULL, const char* sec_types=NULL, const char* fields=NULL)` | **C++ 老接口没有 `symbols` 参数**；`DataSet` 游标式：`status()/is_end()/next()/get_real()/get_long_integer()/get_string()`。17 列：`adj_factor, conversion_price, conversion_start_date, created_at, is_suspended, lower_limit, margin_ratio, multiplier, position, pre_close, pre_settle, sec_level, settle_price, strike_price, symbol, underlying_symbol, upper_limit` |
| 老接口：静态信息 | `get_instrumentinfos(…)` | `DataSet* get_instrumentinfos(const char* symbols=NULL, exchanges=NULL, sec_types=NULL, names=NULL, fields=NULL)` | 11 列：`conversion_price, conversion_start_date, delisted_date, exchange, listed_date, price_tick, sec_id, sec_name, sec_type, symbol, underlying_symbol` |
| 老接口：逐日历史截面 | `get_history_instruments(symbols, start_date=None, end_date=None, …)` | `DataSet* get_history_instruments(const char* symbols, const char* start_date, const char* end_date, const char* fields=NULL)` | 与 `get_instruments(…)` 同 17 列；**`created_at` 为 epoch 秒**（Python 侧转成 `trade_date` datetime） |
| 行情 bar | `history(symbol, frequency, start_time, end_time, …)` | `DataArray<Bar>* history_bars(const char* symbols, const char* frequency, const char* start_time, const char* end_time, …)` | `Bar`；实测条数与 Python 一致 |

要点：

1. **C++ 老接口 `DataSet` 的列是「动态字段子集」**（17 列），没有 `price_tick`/`listed_date`/
   `delisted_date`/`SymbolInfo.sec_name` 等静态列；静态字段用 `get_symbol_infos(…)`（`SymbolInfo`）或
   `get_instrumentinfos(…)`（11 列 DataSet）。
2. **`created_at` vs `trade_date`**：C++ `DataSet` 列名是 `created_at`（epoch 秒，`get_long_integer(…)`），
   Python 侧同字段被转成 `trade_date`（`datetime`）。跨语言对照时不要按名字硬等。
3. **错误码获取**：C++ `DataArray<T>::status()` / `DataSet::status()` 返回与 Python
   `GmError.status` 相同的数值；错误文本用 `errer_msg()`。码表见 `error.h`（1026 = 更新令牌错误、
   2002 = 超出业务授权、1029 = 超出最大限制设置、3001 = 流控）。
4. **无需 `Strategy::run()`**：`set_serv_addr(…)` + `set_token(…)` 后直接调用数据函数即可（C++ 探针实测）；
   `Strategy::run()` 只影响 `subscribe`/回调类接口。

---

## 5. 额外事实（AC 建议记录项）

| 项 | 实测值 |
|---|---|
| 账号版本 | 终端界面「基础版」（免费）；SDK **无**权益查询接口（`get_version()` 只返回版本号） |
| SDK 版本 | Python 包 `3.0.193`；C SDK / C++ SDK `3.9.10`（`get_version()`） |
| 全市场期货合约量级 | 静态表 **11,321** 条（期货 1040；含 659 虚拟合约）；其中有日频快照的 **10,031** 条（已退市 9,130 / 在市 901）；最新截面 10,690；单交易日截面（2026-12-11）按 `get_symbols(…)` 为 1,511 / 按 `get_history_instruments(…)` 为 880（口径见 §3.4） |
| 分类码 | `sec_type1=1040`（期货）、`0`（不过滤）；`sec_type2=…` 104003 商品 / 104001 股指 / 104006 国债 |
| 限流配额（官方文档） | 通用数据接口 5 分钟 1,000 次 / 24 h 5 万次 / 日 60 万次 |
| 停牌/ST 过滤 | `skip_suspended=false`/`skip_st=false` 默认 `true`，要全量必须显式传 `false`（本次所有全量调用均传 false） |

---

## 6. 复现方式

探针脚本按纪律**不入库**（在 `.cache/817/`，本机证据目录）。复现最小步骤：

```bash
# 1) 端口隧道（见 §2.2）
ssh -F /dev/null -N -L 7001:127.0.0.1:7001 -L 7050:127.0.0.1:7050 <user>@<terminal-host>
# 2) token 只从环境变量传入（取自终端「密钥管理(Token)」）
export GM_TOK=<token>
# 3) 静态全量
.cache/tq/venv/bin/python -c "
import os; os.environ.setdefault('PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION','python')
import gm.api as api
api.set_serv_addr('127.0.0.1:7001'); api.set_token(os.environ['GM_TOK'])
r = api.get_symbol_infos(sec_type1=0)
print('static rows', len(r))
r2 = api.get_instruments()
print('merged rows', len(r2))
"
```

C++ 复核：`.cache/817/cpp/probe.cpp`（`g++ -std=c++17 -I third_party/gm/linux/include … -lgm3-c`）。

> **复现口径**：上述脚本与 `.cache/tq/venv` 均**不入库**（本机证据目录，可能被清理），复现需自建
> Python 环境（`gm==3.0.193` + `PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION=python`）并自备 token。
> 文中次生统计（9,616/1,705、614/10,527/180、9,130/901、1,904 等）由探针落盘的
> `symbol_infos_all.json` / `instruments_all.json` 复算，一手脚本与输出在 `.cache/817/`。

---

## 7. 未验证 / 遗留

- **1026 根因未定**：实现按「可重试」处理即可，不必再论证根因。两条路径的表现要分开看：
  §4 的直调路径（`get_instruments()` / `get_history_instruments()`）出现过 2 次 1026，重试后
  正常返回；但 §9 的 fetch 批次路径同样出现过 2 次 1026，**两次都是 4 次重试耗尽**（`attempt=4`
  放弃、exit 8、批次 `failed`），没有任何一次自动救回来——批次 145 是事后人工
  `--batch-id 145` 续跑才 `ready`，批次 199 至今仍 `failed`。「2 次」在两节指的不是同一批事件。
- **逐日历史截面的超大批量**：1,000 标的 143,194 行（21.0 s）、3,000 标的 592,423 行（80.6 s）
  均正常返回；「全部 10,031 标的 × 全历史」单次调用 **700 s 未返回**（超时中止，未取得错误码，
  不排除更长等待会返回）。实现若需要逐日全历史，按「每合约一次」或按行数预算分批。
- **证券品类（股票 / 基金 / 债券）自 #855 起导入**（2026-12-14）：分类码在 1000–1200 区间
  扫过一遍，非空的是 1010（静态 5,684 行 / 指定交易日截面 5,302 行）、1020（2,808；
  2026-12-13 扫描值，12-14 复测 2,811，见 §9.1）、
  1030（1,263）、1040（期货，11,321）与 1060（837）/ 1070（636）；**指数（1060）与概念板块
  （1070）本期仍不导入**（提供商目录 `disabled_product_classes` = `index` + `concept`），
  行级细分码 → `product_class` 的映射表与实测出处见 §8.6 / §9.1。只有 1050（期权）0 行，
  原因已单独查明（见下一条）。
- **期权（`sec_type1=1050`）本账号取不到数据 —— 已确认是账号数据权益边界，不是接口能力边界，
  也不是取数入口选错**（#836）：
  - **接口本身覆盖期权**（这是先决事实，别和上一句混读）：官方 `get_symbol_infos` 词条把该函数
    标为「掘金公版（体验版/专业版/机构版）函数」，`sec_type1` 清单明文含 `1050: 期权`，
    sec_type2 含 `105001: 股票期权 / 105002: 指数期权 / 105003: 商品期权`，并给出
    「查询股票期权 `1050, 105001`」「查询上交所股票期权 `1050, 105001, "SHSE"`」等参数组合示例
    （[C++ 版文档](https://www.myquant.cn/docs2/sdk/cpp/数据查询函数/通用数据函数（免费）.html#get-symbol-infos-查询标的基本信息)）。
    所以**函数签名与分档没有排除期权**，0 行不能归因于「接口不查期权」。vendor 侧同样如此：
    `third_party/gm/linux/include/gmdef.h` 的 `SymbolInfo` 结构体自带 underlying_symbol /
    option_type / option_margin_ratio1 / option_margin_ratio2 / call_or_put 一组期权字段
    （即该结构体在设计上就准备承载期权标的），`gmapi.h` 有对应原型。
  - **分类码全扫**：1000–1200 逐个打一遍，**非空的只有** `1010`(5,684) / `1020`(2,808) /
    `1030`(1,263) / `1040`(11,321) / `1060`(837) / `1070`(636)；`1050` 及子码
    `105001`–`105006`（按文档分档逐个传）一律 0 行，且**底层 status=0**——不是被
    Python 侧状态检查吞掉的权限错误码（`error.h` 里该码是 `2001 ERR_PERMISSION_DENIED`，
    本轮从未出现）。服务端答的是「成功但结果为空」。
  - **对照排除了调用形态问题**：照文档示例逐个传参（`1050,105001` / `1050,105002` /
    `1050,105003` / `1050,105001,"SHSE"` / 七所 `exchanges` 逐个）全部 0 行；同一进程同一时刻
    `get_symbol_infos(sec_type1=1040)` 返回 11,321 行、`1040` 带 `symbols` 直查也能返回 1–2 行
    （含 0.00 s 的本地缓存命中）→ 排除网络、令牌、参数名（`exchanges` 复数）写错。
  - **平台合约库里确有期权，但标的信息接口对本账号不返回**：用免费函数
    `get_contract_expire_rest_days(...)` 对 `CFFEX.IO2701-C-4000`（当日 `days_to_expire=33`）、
    `SHFE.AG2701C10500`（12）、`SHSE.10002498`、`CZCE.SR701C5800` 均能算出到期日，伪造代码
    `SHSE.99999999` 则返回 0 行——说明**平台认识这些期权合约**，只是 `get_symbol_infos(1050)`
    这一路不吐数据。这两件事必须分开陈述，不能合并成「平台没有期权数据」。
  - **官方版本对比表是根因**：掘金终端版本对比表（[掘金终端](https://myquant.cn/terminal?intro=trial)）
    分两组，第一组「历史回测、仿真交易」即**数据权益**，其中「场内期权」一行为
    基础版 ✕、期货版 ✕、股票版 ✕、机构版 ✓（图标 `unsupport.png` = 灰叉 / `support.png`
    = 蓝勾，已下载核对语义）。同组对照：`股票、可转债、场内基金、指数` 四版全 ✓、
    `期货、期货连续合约、期货加权指数` 基础版也是 ✓ —— **这一组里只有场内期权对基础版是 ✕**，
    所以「取不到 1050」与「基础版能不能取股票/期货」是同一类边界，不是接口覆盖问题。
    第二组「券商实盘、期商实盘」里基础版对股票/期货/期权全 ✕（那是实盘交易权限，与本票无关，
    不要拿它当证据）。
    本终端账号为基础版 → 场内期权的**数据权益**不含，这与「函数是公版函数」并不矛盾：
    函数可调用，但期权这一类标的的数据不在基础版权益内，服务端因此返回空集而非报错。
    官方 FAQ 的数据接口清单里也没有任何期权数据包（股票/基金/可转债/期货各自成包，无期权）。
  - 旁证：① `get_instruments()` 全量 20,895 行的 `call_or_put` 列**非空行 = 0**，sec_type 分布
    里没有期权类别；② 按符号直查期权合约 `get_instruments(...)` / `get_history_instruments(...)`
    全 0 行；③ `get_symbols(sec_type1=1050, trade_date=2026-12-11)` 0 行；④ 期权行情
    `history(..., frequency='1d'/'60s')` 对活跃期权合约也是 0 行。
  - **未取得结论的一处**：`option_get_symbols_by_exchange(exchange=…)` 在 C 扩展层阻塞、
    Python 侧 `signal.alarm` 打断不了，各交易所均无返回，**该入口本身未取得结论**，
    既不能当「有数据」也不能当「没权限」的证据。
  - **结论**：期权路径（映射、`product_id_unresolved` 分布、退避重试）在此基础版账号下
    **无法真机验证**，`dzdp_gm` 侧只证实了「空结果是合法答案、不重试、批次仍 `ready`」（见 §9）。
    换成**机构版**账号后需重跑本票的 AC1/AC2——注意升级后要重新确认的正是「`1050` 是否开始
    返回行」，而不是改代码。
- **换账号版本后的预期**：上述结论属基础版；版本对比表里场内期权只有**机构版**打勾，
  期货版/股票版同样没有。换版本后要重验的不是调用形态（形态已验证可用），而是
  「`sec_type1=1050` 是否开始返回行」。
- **C++ 侧独立探针**只验证了调用形态；#819 已接线进 `dzdp_gm` 进程并在真实终端上跑过取数（见 §9）。

---

## 8. `dzdp_gm` 实现契约（#819 取数 / #820 提交闭环）

> 头文件与代码是实现细节的真相源；本节只写**代码里读不出来的约定**（CLI、退出码、状态迁移、
> 配置、下游接缝、部署形态）。变更这些约定等于改产品行为，必须同步本节与 issue。

### 8.1 可执行目标与部署形态

| 项 | 形态 |
|---|---|
| 目标 | `dzdp_gm`（`apps/dp/gm/`；`dzdp_gm_core` 纯逻辑 / `dzdp_gm_provider` SDK 层 / exe 三层） |
| 产物 | `build/<plat>/<arch>/<cfg>/dzdp_gm/` 与 `install/<plat>/<arch>/<cfg>/dzdp_gm/`；**随部署物分发**（#821 的导入端点 spawn 它），与刻意不 install 的 `dz_live_cli` 不同 |
| GM 运行库 | exe 同目录自带 4 个（linux：`libgm3-c.so` + `libnats.so` + `libthostmd_wrap.so` + `libthostmduserapi_se.so`；windows：同名 DLL，`gmsdk.lib` 仅链接期用）；linux `$ORIGIN` RPATH（`DT_RPATH` 而非 `DT_RUNPATH`），**不修改厂商二进制** |
| 目录隔离 | 与根目录 CTP 库**同名不同源**（`thostmduserapi_se.*` 两边 SHA-256 不同）→ 独立子目录（照 `dztd_ctp_tts` 先例），否则构建树与 install 树互相覆盖 |
| 链接形态 | `libgm3-c.so` 有 SONAME，`DT_NEEDED` 记裸文件名；`scripts/check_elf_dynamic.py` 的目标清单含 `dzdp_gm` |
| CI 分片 | 测试目标 `dzdp_gm_*_test`；`cmake/DzShards.cmake` 把 `apps/dp` 并入 `ctp-master` 片（不新增 CI job） |

单测面 = 纯函数（参数解析 / 字段映射 / 错误分流与退出码表）+ 暂存库（真实临时 SQLite）+
`commit` / `discard` / `gc` 的命令编排（`run_commit()` 等返回 `CommandResult`，可断言退出码与
stdout JSON 形状）；GM SDK 连接层 **不设**自动化接缝（#812 Testing Decisions：给闭源 SDK 造假
实现成本高、收益低），由 §9 的真机取数验证取代。

### 8.2 子命令与 CLI 契约

```
dzdp_gm fetch --product-class <futures|option|equity|fund|bond>[,...] [--exchange <EX>[,...]] \
              --scope <latest|trading_day> [--trade-date YYYY-MM-DD] \
              --mode <fill_gaps|overwrite> [--batch-id N] [--timeout-seconds N] [--provider gm]
dzdp_gm commit --batch-id N (--preview | --market-version <token>) [--busy-timeout-ms N]
dzdp_gm discard --batch-id N
dzdp_gm gc [--dry-run] [--batch-id N] [--fetching-stale-seconds N] \
           [--ready-stale-seconds N] [--committing-stale-seconds N]
dzdp_gm -h | --help
```

- `argv[1]` 子命令共四个（`fetch` / `commit` / `discard` / `gc`）；`usage()` 一律打 stderr；
  `-h` / `--help` 退出 0（出现在任意位置都只打印用法、不碰数据库，也不触发启动期 gc；顶层
  `dzdp_gm -h` 不需要 `DZTRADER_HOME`，子命令级 `-h` 仍先过 home 守卫）。
- `--scope` 与 `--mode` **无默认值**，必须显式给；`--trade-date` 与 `trading_day` 双向绑定
  （`latest` 带 `--trade-date` = 用法错误）——防「漏传日期静默变成全历史」。
- `--product-class` 必填，v1 开五个**请求家族**：`futures` / `option` / `equity` / `fund` /
  `bond`（行级细分 `etf` / `cb` / `repo` 不是请求 token，按行判定，见 §8.6）。
  `--exchange` 缺省 = **按请求品类家族**从 `libs/core` 的 `exchange_registry()` 派生（顺序 =
  注册表声明序）：`futures` → 国内六所 `SHFE INE CFFEX DCE CZCE GFEX`；`option` → **两族的
  并集**（商品期权在期货所、股票 / 指数期权在证券场所）；`equity` / `fund` / `bond` → 证券
  场所 `SSE SZSE BSE`；混合请求 = 两组的并集。请求方向由
  提供商映射层把平台 id 换成提供商侧名称（`SSE → SHSE`，其余同名；《帧契约：合约信息》§5），
  不把平台 id 直接传给提供商。
- fetch 的 `--batch-id N`：续跑既有批次（崩溃重试 / dzweb 创建后触发取数）。只接受
  `fetching` / `failed` 状态；`provider` 与 `mode` 必须与批次头一致；`ready` 及之后的状态归
  `commit` / `discard` / `gc`（§8.9–§8.11）。
- `commit`：`--batch-id` 必填；`--preview` 与 `--market-version` **互斥**（两个同给 = exit 2）
  且 `ready` 批次必须二选一（usage 文本同口径；`committed` 批次的幂等回放允许都不带——状态
  判定先于这项检查）。`--market-version` 的唯一合法取值是同一批次最近一次 `--preview` 输出里
  的 `preview.market_version`；`--busy-timeout-ms` 默认 15000（`0` = 不等待、上限 600000）。
- `discard`：只接受 `--batch-id`（必填）；语义见 §8.10。
- `gc`：`--dry-run` 只列候选不写库；`--batch-id N` 定向单批次（仍受阈值约束）；三个阈值单位
  是秒（默认 3600 / 604800 / 3600，见 §8.11）。**每个子命令启动时都先做一次 best-effort
  gc**（默认阈值；失败只在 stderr 警告，不影响子命令退出码）。
- 成功时 **stdout 单行 JSON**（fetch 见 §8.5，commit / discard / gc 见 §8.9–§8.11）；诊断、
  重试、警告一律 stderr，失败行首为 `error: <prose> | k=v`（token 永不出现——配置模块负责
  脱敏，见 §8.7）。

### 8.3 退出码（唯一真相源：`libs/marketstore/include/dztrader/marketstore/import_cli_exit_codes.h`）

| 码 | 含义 |
|---|---|
| 0 | 成功（fetch 置 `ready`；commit 应用成功置 `committed`；`committed` 重复提交 / 重复取消 / gc 幂等；0 行也是合法的「该范围无数据」） |
| 1 | 未分类内部错误 |
| 2 | 用法错误（参数非法 / 与批次头不一致 / `ready` 批次 commit 缺 `--preview` 与 `--market-version`） |
| 3 | `DZTRADER_HOME` 未设置 / 不是绝对路径 / 不是已存在目录 |
| 4 | 提供商配置缺失或不可用（token 空 / endpoint 非法 / 禁用 / 文件损坏） |
| 5 | 鉴权失败（`invalid_credentials`，GM 1000） |
| 6 | 账号无此数据包权限（`no_data_permission`，GM 2001）——**不重试** |
| 7 | 查询范围超出账号授权（`scope_exceeded`，GM 2002）——收窄范围后可重试 |
| 8 | 提供商暂时性失败重试耗尽（`rate_limited`：GM 1023 / 1026 / 3001） |
| 9 | 其它提供商错误（`provider_unreachable` / `provider_error`） |
| 10 | 本地看门狗超时（批次停在 `fetching`，可重试或丢弃） |
| 11 | 本地暂存 / 数据库错误（`internal_error`：`platform.db` 不存在或读写失败等） |
| 12 | 批次不存在（`batch_not_found`） |
| 13 | 批次状态非法（`invalid_batch_state`：终态上提交 / `committed` 上取消 / 批次头 provider 或 mode 非法） |
| 14 | 批次正在处理中（`batch_busy`：`fetching` / `committing`） |
| 15 | 预览过期（`preview_stale`：库版本令牌与当前库不符，需重新 `--preview`，**未写库**） |
| 16 | 行情库不可用（`store_unavailable`：not_found / schema_mismatch / open_failed / busy；含打开 / 探测阶段与提交事务内 `BEGIN IMMEDIATE` 的写锁等锁超时，见 §8.9） |
| 17 | 提交事务明确回滚（`commit_rolled_back`：合约表一行未改、暂存保留、批次回 `ready`） |
| 18 | 提交结果未确认（`commit_unconfirmed`：apply 已提交但收尾失败，批次留 `committing`，由 gc 收敛） |
| 19 | 取消结果未确认（`discard_failed`：暂存是否清干净未知，**不得声称已删除**） |

退出码**取值**的唯一真相源是 `libs/marketstore/include/dztrader/marketstore/import_cli_exit_codes.h`
（#821 引入）：这是 dzweb REST 端点与 `dzdp_*` 子进程之间的**进程间契约**，两侧各写一份字面量
必然在改一处时静默错位（把未确认说成成功正是这个特性最危险的错误）。`apps/dp/gm/provider_error.h`
的 `kExit*` 只是它的别名，CLI 调用点与 usage 文本一字不变。12–19 是 #820 按《帧契约：rest》
§2.12.4 与《帧契约：rest》§2.12.5 的错误分类拆出的码，0–11 的既有含义与取值不变；#821 的 REST 端点直接按
退出码映射 HTTP 状态（§8.8 的映射表），不解析 stderr 的人类可读文本（只从 `reason=` 取原因码）。

`--timeout-seconds`（默认 300，0 关闭）是本地看门狗：GM SDK 在 7001/7050 不可达时于 C 层
**无限等待**（§2.1），到点直接 `_Exit(10)`；**批次停在 fetching、不写库**——这正是异常安全
要求的状态（`fetch --batch-id` 可续跑，放弃则等 gc 过期回收为 `abandoned`），看门狗线程不碰
数据库连接。

### 8.4 两个范围的显式建模与两趟取数

- **范围**：`latest` = 省略 `trade_date`（最新截面，含已退市）；`trading_day` = 传
  `--trade-date`（该日存活合约集合）。两者是不同枚举值，不存在「空串 = 最新」的隐式默认。
- **两趟**：
  - `latest`：静态趟（`get_symbol_infos`）为基准（「全部历史合约」的超集），日频趟
    （`get_symbols_by_date(…, trade_date=NULL)`）按 `symbol` 补 `multiplier` / `margin_ratio` /
    `exercise_price`；静态趟有、日频趟无的合约照常暂存（`contract_size` 留空，由应用层拒行）。
  - `trading_day`：日频趟 = 该日存活集合（基准），静态趟只用来补静态字段；不在该日集合的
    静态行不暂存。
- **停牌 / ST**：日频趟（`get_symbols_by_date`，SDK 默认 `true/true`）显式传
  `skip_suspended=false, skip_st=false`——默认 true 会静默漏掉当日停牌合约；静态趟
  `get_symbol_infos` 没有这两个参数。
- **分类码**：期货 `sec_type1=1040`、期权 `1050`（§3.1；**不是** Python 枚举 4/5，传 4 会静默
  0 行）。`--exchange` 以逗号分隔串下推给提供商 `exchanges` 参数（C++ 实测有效）。
- **行数口径**（期货 / 六所，2026-12-13 真机实测）：`latest` 静态趟 11,321 行（含 659 虚拟）
  → 剔除虚拟后 **10,662** 暂存；日频趟 10,690 行（10,031 真实 + 659 虚拟）。
  `trading_day 2026-12-11`：日频趟 1,511 行（631 虚拟）→ 暂存 **880**；`2000-01-04`：日频
  0 行（数据覆盖边界外，不重试）。详见 §9。

### 8.5 暂存写入与批次状态

- 表 `data_import_batches`（12 列：`skipped_json` 承载映射期跳过统计 #857、`created_by` 承载批次
  REST 属主 #838）/ `data_import_staging`（16 列）与 `libs/marketstore` 的
  声明共用（`import_staging_schema.h`）；DDL 由 `dbschema::build_schema_ddl` 生成；打开后跑
  `assert_import_staging_schema()`。`platform.db` 不存在时创建文件 + `CREATE TABLE IF NOT EXISTS`
  （#812 用户故事 33「CLI 单独可跑」与 #820「纯命令行闭环」依赖它；**不碰** `market.db`、
  不切 journal_mode、不管其它表）；写者档 `busy_timeout=15000`。
- 批次头：无 `--batch-id` 时 `fetch` 自己 INSERT（`status=fetching`，`request_json` =
  《帧契约：rest》§2.12.2 的请求形状），成功后 UPDATE `status=ready`；dzweb 创建批次时传
  `--batch-id`。**`created_by` 留 NULL**（CLI 没有登录用户）：REST 的批次端点只把有属主的批次还给
  创建者，所以**CLI 直接创建的批次对 Web 不可见、不可提交 / 取消**（要经 Web 操作须由 Web 创建）；
  CLI 自己的 `fetch` / `commit` / `discard` / `gc` 按批次号工作、**不做属主过滤**（受信运维路径）。
- **写序（异常安全）**：先把暂存行单事务写入（先删本批旧行、再批量 upsert）→ 再单独把批次
  置 `ready`。两步之间崩溃 = 暂存行已落盘、批次停在 `fetching`：重跑同一 `--batch-id` 会先清
  旧行再重写（可重试），或由 `discard` / `gc` 丢弃（§8.10 / §8.11）。
- 失败：批次置 `failed` 并写
  `failure_json = {"code": <契约词表>, "message": ..., "retryable": bool, "provider_status": int}`；
  词表见 `libs/marketstore/include/dztrader/marketstore/import_batch_state.h`（写端 #819/#820
  与读端 #821 共用一份）。
- 成功输出（stdout 单行 JSON，供 #821 spawn 解析）：

```json
{"batch_id":1,"elapsed_ms":1602,"exchanges":["SHFE","INE","CFFEX","DCE","CZCE","GFEX"],
 "mode":"fill_gaps","product_classes":["futures"],"provider":"gm",
 "provider_rows":{"daily":10690,"merged":11321,"static":11321},
 "scope":{"kind":"latest"},"sdk_version":"3.9.10","skipped":{"virtual_contract":659},
 "staged_rows":10662,"status":"ready"}
```

`skipped` 是映射期跳过的行，键为契约 rest §2.12.3 的**五码闭合词表**（`unsupported_exchange` /
`virtual_contract` / `unsupported_product_class` / `missing_instrument_id` /
`option_type_unresolved`），值为行数；**无跳过时省略该键**（不写 `"skipped": {}`，与 REST
`batch.skipped` 的省略规则同源，消费方据此区分「跳过导致 0 行」与「提供商没有数据」）。
跳过统计同时随批次落库（`data_import_batches.skipped_json`，与 `status=ready` 同一条 UPDATE；
旧库由 `migrate_import_batch_schema()` 补列），刷新后可回看——不得只存在于 stdout。
`provider_rows.merged` 是两趟合并后的行数。

**纯命令行闭环（#820）**：不进 Web 也能走完「取数 → 预览 → 提交 → 清理」，最小序列（占位符
只是示例，**文档不记录真实令牌**）：

```
export DZTRADER_HOME=<项目内绝对路径>          # 未设 / 相对路径 / 不存在 → exit 3
dzdp_gm gc --dry-run                          # 可选：先看有哪些过期批次会被回收
dzdp_gm fetch --product-class futures --scope latest --mode fill_gaps
                                              # stdout JSON 里拿 batch_id
dzdp_gm commit --batch-id <N> --preview       # → preview.market_version
dzdp_gm commit --batch-id <N> --market-version <mv1-…>
                                              # → status=committed；重复执行幂等
dzdp_gm discard --batch-id <N>                # 可选（未提交时）：只删暂存，合约表不动
dzdp_gm gc                                    # 回收过期批次 / 收敛崩溃的 committing
```

- 令牌只能来自同一批次**最近一次** `--preview`；库被别人改过就重新 preview（否则 exit 15）。
- 每步 stdout 都是单行 JSON（形状见 §8.9–§8.11），失败看退出码（§8.3）；`discard` 只用于
  `ready` / `failed` / 已取消的批次——`committed` 批次取消是 exit 13（已写库不能靠取消回滚）。

### 8.6 记录映射（提供商字段 → 暂存行）

| `instruments` 列 | 来源 | 说明 |
|---|---|---|
| `instrument_id` | `sec_id`（缺失时从 `symbol` 拆） | 国内期货所不加后缀；**不做**郑商所规范化（应用层 #818 单一实现，含期权级联） |
| `exchange_id` | `exchange`（提供商侧名称） | 经**显式双向映射**换成平台注册表值（v1 掘金 `SHSE ↔ SSE`，其余同名）；未登记 / 未映射 fail-closed（跳过 `unsupported_exchange`） |
| `instrument_name` | `sec_name` | UTF-8 直通 |
| `product_class` | **行级证券类型码**（`sec_type1` 大类 + `sec_type2` / `sec_type` 细分） | 按行判定（不再取「本次请求的品类」）；映射表见本节下方；判不出的细分跳过 `unsupported_product_class`，不写 `unknown` |
| `product_id` | —（NULL） | 应用层按《帧契约：instrument》§5.2 重建；`equity` / `etf` / `fund` / `bond` / `cb` / `repo` 六类走正常排除（不重建、写 NULL、不拒行；#856 已落地） |
| `contract_size` | `SymbolContent.multiplier` | 日频趟；缺失 NULL（应用层拒行，不填占位值） |
| `step_size` | —（NULL） | 平台常量，应用层给新增行填 1.0 |
| `price_tick` | `SymbolInfo.price_tick` | 静态趟 |
| `list_date` | `listed_date` 前 10 字符 | `1900-01-01` 等哨兵 → NULL |
| `last_trade_date` | `delisted_date` 前 10 字符 | `2038-01-01` / `9999-12-31` → NULL（《帧契约：instrument》§4.2） |
| `option_type` | `call_or_put` → `option_type` | `C`/`call`/`看涨` 与 `P`/`put`/`看跌`；判定不出 → **跳过该行**（不写 0 冒充非期权） |
| `option_strike` | `SymbolContent.exercise_price` | 期权行权价 |
| `underlying_id` | `underlying_symbol` 按《帧契约：instrument》§5 命名空间规则 | 仅期权；期货的品种级 `SHFE.RB` 忽略 |
| `updated_at` / `gateway` | —（NULL） | 应用层写入；`gateway` = `provider_gateway_for`（`apps/dp/gm/provider_identity.h` 的唯一推导实现，取值 `dzdp_<provider>`，v1 = `dzdp_gm`） |

- **虚拟合约剔除（#855 改为按类型判）**：`sec_type=10` = 主力 / 连一 / 次主…虚拟合约
  （#855 探针静态 659 行；真实合约是 4），不是可交易合约，且不同变体共用同一 `sec_id`
  （写入会撞暂存表主键）→ 取数期跳过并计数。`sec_id` 无 ASCII 数字的启发式（#817 实测
  659/659 无数字）保留为**额外保险**，两者取或。
- **同一 `instrument_id` 出现两次**：整批失败（`provider_error`）——静默 upsert 会丢掉不同
  到期年的合约，比明确失败危险。
- **行级品类映射（#855 落地）**：判定键是提供商自己的证券类型码（`SymbolInfo.sec_type1` /
  `sec_type2` / `sec_type`，取数层原样带进 `ProviderRow`）。**两级同时使用**：基金大类含
  ETF / LOF / REITs，债券大类含可转债与国债逆回购，判不出的细分跳过（不猜、不写 `unknown`）。

  | `sec_type1`（大类） | `sec_type2`（细分） | `sec_type` | 静态行数 | `product_class` |
  |---|---|---|---|---|
  | 1010 股票 | 101001 A 股（board 分主板 / 创业板 / 科创板） | 1 | 5,569 | `equity` |
  | 1010 股票 | 101002 B 股 | 1 | 115 | `equity`（B 股无独立字典值） |
  | 1020 基金 | 102001 ETF（board 分股票 / 债券 / 商品 / QDII / 货币） | 2 | 1,882 | `etf` |
  | 1020 基金 | 102002 LOF | 2 | 477 | `fund` |
  | 1020 基金 | 102003 传统封闭式 / 102004 ETF 联接 / 102007 其他场内份额 | 2 | 352 | `fund` |
  | 1020 基金 | 102009 公募 REITs | 2 | 100 | `fund` |
  | 1030 债券 | 103001 可转债（含定向可转债） | 8 | 1,132 | `cb` |
  | 1030 债券 | 103008 国债逆回购 | 7 | 131 | `repo`（**不是** `bond`） |
  | 1040 期货 | 104001 股指 / 104003 商品 / 104006 国债 | 4 | 10,662 | `futures` |
  | 1040 期货 | 104001 / 104003 / 104006 的虚拟合约 | 10 | 659 | 跳过 `virtual_contract` |
  | 1050 期权 | 105001 股票 / 105002 指数 / 105003 商品 | 5 | 0（账号权益边界，见 §7） | `option` |
  | 1060 指数 | 106001 市场 / 106002 基金 / 106003 债券 / 106004 期货指数 | 3 | 837 | 跳过 `unsupported_product_class`（本期不导入） |
  | 1070 板块 | 107001 概念 / 行业 / 地域（`board` 恒 0） | 3 | 636 | 跳过 `unsupported_product_class`（字典无对应值） |
  | 0（未分类） | 0 | 0 | 250 | 跳过 `unsupported_product_class` |

  行数出处：§9.1 的 2026-12-14 全量探针（静态 `get_symbol_infos(0)` 22,802 行；行数随提供商
  数据变化，键值与语义是提供商事实）。**普通债券 `bond` 本快照 0 行**——1030 大类下只有可转债
  与逆回购，行级 `bond` 由其他提供商 / CTP 路径产生。
- 期权映射（`sec_type1=1050`）在当前**基础版账号取不到数据**（2026-12-13 C++ / Python 双侧
  0 行；#836 已查明这是场内期权的**数据权益**边界——官方版本对比表里该行只有机构版打勾，
  而函数本身是公版免费函数，见 §7），实现已就位但真机不可验证（标 ⏳）。期权列
  （`option_strike` / `call_or_put` / `underlying_id`）因此**一行真实数据都没被走过**，
  `underlying_id` 的命名空间推导也只有单测覆盖。

### 8.7 配置（#819 取数端 / #822 WebUI 共用同一份实现）

- 文件：`$DZTRADER_HOME/configs/dzdp_gm.json`，字段 `provider` / `enabled` / `endpoint` /
  `token`（明文存储：系统要拿它连提供商，不存在可逆加密的干净解法；仅 admin 可读写）。
- 读写 / 校验 / 脱敏只有一份实现：`libs/platform/include/dztrader/platform/data_provider_config.h`（#822 直接复用）。
  `data_provider_config_safe_json()` 是契约 rest §2.12.1 的 `config` 投影（只有
  `token` + `endpoint`，token 恒为 `kDataProviderTokenMask` = `"****"`）；
  `redact_data_provider_token()` 兜调用方自己拼的错误消息。
- 两套校验口径共用同一份字段实现：取数前的 `data_provider_config_problem()`（含
  `provider_disabled`）与写端点的 `data_provider_config_save_problem()`（不判 enabled）。
- 缺失 → 自动生成默认值（空 token / endpoint）；存在但非法 → **明确失败**（不静默回落默认
  值，否则真正原因被「未配置」掩盖）。WebUI 的目录投影把这条失败表达为
  `status:"corrupt"` + `config_error`（契约 rest §2.12.1，见 [dzweb](dzweb.md)），CLI 仍直接
  exit 4。取数前校验 `provider_unknown` / `provider_disabled` /
  `token_empty` / `endpoint_invalid`，错误信息给出去「数据管理页或改文件」的指引（exit 4；CLI 文案里的 data management page 指「数据管理」条目，提供商凭据在其子页 `/data/providers`，#846 拆页）。
- 写端点语义（#822）：字段级 merge；`token` 缺失 / 空串 / `"****"` = 保留旧值（与交易接口
  密码占位符同口径）；保存时只做基本校验（不探测连通性——那要真连终端且消耗配额，连通性
  错误在取数时暴露）。配置在下一次取数子进程启动时生效，无需重启 dzweb。

### 8.8 下游接缝（#820 已交付 / #821）

**#820 已交付**：`commit`（预览 / 应用）、`discard`、`gc` 三个子命令与退出码 12–19 落在
`apps/dp/gm/commit_command.cpp` / `apps/dp/gm/discard_command.cpp` / `apps/dp/gm/gc_command.cpp`；
参数解析与 usage 在 `apps/dp/gm/batch_options.cpp`，结果形状在 `apps/dp/gm/command_result.h`；
库版本令牌在 `libs/marketstore/include/dztrader/marketstore/market_version.h`，预览 / 提交汇总
序列化在 `libs/marketstore/include/dztrader/marketstore/import_summary_json.h`（#821 复用同一份，
不另写一套）。提供商标识与合约表 `gateway` 的推导在 `apps/dp/gm/provider_identity.h`：
`provider_gateway_for` 是 `dzdp_<provider>` 的唯一实现（commit 用本进程提供商 id，gc 按批次头
`provider` 推导，别处不写死 `dzdp_gm` 常量）。读暂存行用
`marketstore::load_import_staging_rows()`（唯一列→记录映射）；应用逻辑用
`plan_instrument_import()` / `apply_instrument_import()`（#818）；打开 / 建表断言 / 批次
CRUD 复用 `apps/dp/gm/staging_store.h` 的 `StagingStore`。

**#821 REST + spawn**：dzweb 侧**除预览外一律 spawn 子进程**（子进程是这些库的唯一写者），
预览不 spawn。命令表：

| REST 动作 | 子进程命令 | stdout 关键字段 |
|---|---|---|
| `POST /api/data-import/batches`（异步取数） | `dzdp_gm fetch --batch-id N <同一组选择参数>` | `staged_rows` / `skipped` / `provider_rows` |
| `POST …/batches/{id}/commit` | `dzdp_gm commit --batch-id N --market-version <preview.market_version>` | `summary` / `committed_at` / `idempotent` |
| `POST …/batches/{id}/cancel` | `dzdp_gm discard --batch-id N` | `status` / `discarded_rows` / `idempotent` |
| 后台 / 启动期回收 | `dzdp_gm gc [--dry-run] [--batch-id N]` | `scanned` / `recycled` / `reconciled` |
| `GET …/batches/{id}`（预览 / 重算） | **预览不 spawn**：dzweb 用 `plan_instrument_import()` + `market_version_token()` 自己算（《帧契约：rest》§2.12.3 的「每次读取重算」）；仅「结果未确认」批次核对时 spawn `gc`（见下） | — |

退出码 → REST 状态（#821 的唯一映射依据；**机器判别的码表**在
`libs/marketstore/include/dztrader/marketstore/import_cli_exit_codes.h`，本表是人读映射）。实现不解析 stdout 的结论文本；唯一读 stderr 的地方是从 `reason=` 提取 503 原因码（exit 11 / 16 把多种库不可用原因合并成一个码）：

| exit | 语义 | REST 映射 |
|---|---|---|
| 0 | 成功 / 幂等回放 | 200 |
| 1 / 2 / 其它未列码 | 未分类 / 用法错误（正常 argv 不会出现；提交已发起时是否生效不可判） | 归「结果未确认」：commit 504 / 500（500 用于子进程无退出码），discard 500（《帧契约：rest》§2.12.4「退出码不可判」） |
| 11 | 暂存不可用 / 本地错误 | 503（code 字段 staging_unavailable） |
| 12 | 批次不存在 | 404 `batch_not_found` |
| 13 | 批次状态非法 | 400 `invalid_batch_state` |
| 14 | 正在处理中 | 409 `batch_busy` |
| 15 | 预览过期 | 409 `preview_stale` |
| 16 | 行情库不可用 | 503 `store_unavailable` |
| 17 | 提交明确回滚 | 500 `commit_rolled_back` |
| 18 | 提交结果未确认 | 504 `commit_unconfirmed`（非超时的不可判形态按《帧契约：rest》§2.12.4 也可回 500） |
| 19 | 取消结果未确认 | 500 `discard_failed` |

**`committing` 收敛归 gc**：子进程超时 / 异常退出 / 结果不可判时批次停在 `committing`，由
`dzdp_gm gc` 重算 plan 后收敛（§8.11）。#821 的读详情路径**不复制**这套三分判定：对
`committing` + `failure.code=commit_unconfirmed` 的批次，dzweb 下一次读详情时 spawn
`dzdp_gm gc --batch-id N --committing-stale-seconds 0` 让 gc 收敛，再回读批次返回——收敛规则
只有 `gc_command.cpp` 一份实现。

**运行期细节（#821 实测）**：dzweb 用 #816 的 `ProcessRunner` 跑子进程，**取数 runner 超时
10 分钟**（大于 CLI 自己的 300 s 本地看门狗——CLI 看门狗到点直接 `_Exit(10)`、**不写库**，批次停在
`fetching`；dzweb 在完成回调里按退出码 10 归类为 `provider_unreachable` 并置 `failed`）；commit /
discard 的 runner 超时 2 分钟，读详情时的 gc 核对 1 分钟。`dzdp_gm` 可执行文件在 dzweb 同级的
`dzdp_gm/` 子目录（GM SDK 伴生库必须一进程一目录）；**先落批次头、再做可执行文件存在性预检**，
预检失败回 502 `provider_spawn_failed` 且批次行置 `failed` 供追溯。提交成功经既有 `notify_ui`
通道推一条汇总通知（各计数 + 拒绝原因分类，不新增帧 / 不建表）。

**已知缺口**：gc 对「已应用但未收尾」的批次收敛为 `committed` 时，`summary` 由重算 plan
**重建**（`insert=0` / `fill=0` / `unchanged=N`），不是原始 apply 的计数；#821 展示 summary 时
须知这一点（不影响「数据已写入」的判定）。

**#822**：配置模块同上；`data_provider_config_problem()` 的严格口径（`enabled=false` 也算
不可用）**已沿用**——取数端拒绝「能用但被禁用」的模糊态。写端点用另一份只判字段的口径
`data_provider_config_save_problem()`（停用是合法配置，不因 `enabled=false` 拒绝保存）。
WebUI 的 GET/PUT 投影、字段级 merge 与脱敏落点见 `docs/components/dzweb.md`「第三方导入」。

### 8.9 `commit`：预览与应用（状态机 / 版本令牌 / 失败边界）

**入口与状态判定**：`StagingStore::open_existing()` 只打开既有 `platform.db`（**绝不建库**；
缺失 → exit 11 `staging unavailable | reason=not_found`）；读批次头（不存在 → 12）。批次头
`provider` 不是 `gm` 或 `mode` 不是 `fill_gaps` / `overwrite` → 13（不猜测、不静默降级）。

状态判定**先于**参数检查与版本校验（《帧契约：rest》§2.12.4）：

```
committed                     → 幂等回放：不读暂存、不改库、不要求 market_version → 0
discarded / abandoned / failed → invalid_batch_state → 13
fetching / committing         → batch_busy → 14（committing 收敛归 gc，CLI 不盲重试）
ready                         → 必须 --preview 或 --market-version 之一 → 继续
```

`ready` 批次两个参数都缺 → exit 2（提示先 `--preview`）——「不允许无令牌盲改库」是唯一防线；
`committed` 批次允许都不带，是因为幂等回放不改任何东西（usage 文本同口径）。

**`--preview` 只读**：打开 `market.db` 写连接（只打开既有库；不存在 / schema 不符 / 探测失败
→ 16，reason 取 `not_found` / `schema_mismatch` / `open_failed` / `busy`）→
`load_import_staging_rows()` 读暂存 → `plan_instrument_import()` 算统计 →
`market_version_token()` 算令牌。**不写任何库、批次保持 `ready`**（连 `updated_at` 都不推进）。
每次调用都按当前库重算——预览不落库、不缓存。

stdout：

```json
{"batch_id":1,"status":"ready","preview":{"insert":0,"fill":0,"unchanged":10662,"reject":0,
 "fill_fields":[],"reject_reasons":[],"rejects":[],
 "market_version":"mv1-0123456789abcdef","computed_at":"2026-12-13T03:00:00Z","staged_rows":10662}}
```

**market_version 令牌语义**（`marketstore::market_version_token()`，唯一实现，`#821` 复用）：

- 形状 `mv1-<16 位小写十六进制>`（FNV-1a 64）；`mv1-` 是**算法版本**——将来换算法必须换前缀，
  让旧令牌明确失效而不是静默误判成「同一个库」；
- 是 `instruments` 表**内容**的确定性摘要：列清单从 `instruments_schema()` 机械生成（禁止手写
  15 列）、行按主键 `instrument_id` 排序、NULL 与空串区分，因此跨进程 / 重启 / 换连接对同一份
  内容必得同一令牌；任何 INSERT / UPDATE / DELETE 都改变令牌，空表也有稳定令牌；
- **只读**（不开事务，只读连接上可调用）；**不是安全哈希**——只用于「预览是否过期」这种
  自愈式判定，不用于鉴权 / 审计 / 签名；
- 令牌**不透明**：调用方只许原样回传 / 比较，不得解析或拼造。算法只有这一份实现，`#821` 的
  REST 预览必须调它——两侧算法漂移会让提交永久报 `preview_stale`。

**应用流程**（`--market-version`）：

1. 版本比对：与当前库重算的令牌不符 → exit 15（**未写任何库、批次仍 `ready`**）；恢复路径 =
   重新 `--preview` 拿新令牌（《帧契约：rest》§2.12.3：`preview_stale` 的唯一恢复就是重拉预览）。
2. `transition_status(ready → committing)`：单条条件 UPDATE，并发下唯一赢家；输了重新读批次
   （`committed` → 幂等 0，其余按状态归类 13 / 14）。
3. `apply_instrument_import()`：**单事务** `BEGIN IMMEDIATE` … `COMMIT`，按批次 `mode` 应用
   （《帧契约：instrument》§4.2），`gateway` = `provider_gateway_for(kProviderIdGm)`；抛异常 =
   事务已回滚 → 批次回 `ready` + `failure_json` 写 `commit_rolled_back`、暂存保留 → exit 17。
4. `finalize_commit()`：平台库**单事务**删本批暂存行 + 置 `committed` + 写 `summary_json` /
   `committed_at`、清 `failure_json` → stdout → 0。

**写锁档**：`market.db` 写连接 `busy_timeout` = `--busy-timeout-ms`（默认 15000 ms，与既有写
路径同档；`0` = 立即失败，供测试验「拿不到写锁」）。**所有**等锁超时都归 exit 16
（reason=busy，确定失败、未写任何行）：打开 / 探测阶段直接映射；`BEGIN IMMEDIATE` 在应用事务
内部等锁超时抛 `SQLITE_BUSY` / `SQLITE_LOCKED`，调用方同样按「行情库不可用」收敛——批次回
`ready`、暂存保留，不记 `commit_rolled_back`。这与《帧契约：rest》§2.12.4「等锁超时归 503
 `store_unavailable`（reason=busy）」一一对应，#821 按退出码映射（16 → 503）即可。

**三个中途失败边界**（`apply` 与 `finalize` 是两个库上的两个事务，边界就在它们之间）：

| 边界 | 现象 | 收敛 |
|---|---|---|
| ① 提交事务前崩溃 / 回滚（`BEGIN IMMEDIATE` 后、`COMMIT` 前进程退出） | `apply` 的单事务由 SQLite 回滚 ⇒ **合约表一行未改**；批次停在 `committing`、暂存完整 | 此时再 commit 只回 14；先等 gc 收敛回 `ready`（或用 `gc --batch-id N --committing-stale-seconds 0` 立即收敛）再重新 `--preview` 提交。gc 重算 plan 仍有 insert/fill ⇒ 判未提交 → 回 `ready`、暂存保留；plan 本就无 insert/fill ⇒ 按已提交收敛（该批 apply 无副作用） |
| ② `apply` 成功但收尾（`finalize_commit`）失败 | 合约表已改、批次留 `committing`、暂存残留；exit 18 `commit_unconfirmed`、`failure_json` 标 `commit_unconfirmed` | gc 重算 plan：无 insert/fill ⇒ `committed` + 补 `summary` + 清暂存；否则回 `ready`；行情库不可用 ⇒ 保持 `committing` 等重试 |
| ③ 预览后库被改（他人写入 `instruments`） | 版本令牌不符 → exit 15，**未写库**、批次仍 `ready` | 重新 `--preview` 拿新令牌后再提交 |

**stdout（成功）**：单行 JSON。应用成功：

```json
{"batch_id":1,"status":"committed","summary":{"insert":0,"fill":0,"unchanged":10662,"reject":0,
 "fill_fields":[],"reject_reasons":[],"rejects":[]},
 "committed_at":"2026-12-13T03:00:05Z","staged_rows":10662,"released_rows":10662,
 "elapsed_ms":4210}
```

`committed` 批次重复提交（幂等回放）额外带 `"idempotent":true`，且**不含** `staged_rows` /
`released_rows` / `elapsed_ms`（没重新读暂存、没重新计时）；`summary` / `committed_at` 直接回读
批次头，文本损坏时如实回 `null`，不伪造计数：

```json
{"batch_id":1,"status":"committed","summary":{…},"committed_at":"2026-12-13T03:00:05Z","idempotent":true}
```

`summary` 形状与 REST 预览一致（`instrument_import_summary_json()`，《帧契约：rest》§2.12.3）：
计数 `insert` / `fill` / `unchanged` / `reject` + `fill_fields` / `reject_reasons` / `rejects`。
`reject_reasons[]` 给机器码 `code`（+ 可选 `field`，空时省略键）；`rejects[]` 按《帧契约：rest》§2.12.3 的
示例给可读文本：`{"instrument_id":"MA601","reason":"invalid field: price_tick"}`。失败一律
stderr `error: <prose> | k=v`，stdout 无输出。

### 8.10 `discard`：只删暂存，合约表一行不动

- 唯一参数 `--batch-id`（必填）；`StagingStore::open_existing()` 缺失 → exit 11（**不建库**）；
  批次不存在 → 12；批次头 `provider` 不是 `gm` → 13。
- 状态矩阵（《帧契约：rest》§2.12.5）：
  - `ready` / `failed` → 单事务删本批暂存行 + 置 `discarded` → 0；
  - `discarded` / `abandoned` → **幂等**：清理残留暂存（可能 0 行）、状态保持 → 0
    （stdout `"idempotent":true`）；
  - `committed` → 13（已写进合约表的数据不能靠取消回滚）；
  - `fetching` / `committing` → 14（在途取数不提供中止；批次会自然进入 `ready` / `failed`，
    长期停留的由 gc 回收为 `abandoned`）。
- **合约表一行不动**：只碰 `platform.db` 的暂存行与批次状态，不打开 `market.db`。
- 单事务异常 → 先回读批次状态：若已被并发推进（如别人刚好 commit 成功）按新状态归 13 / 14；
  否则 exit 19 `discard_failed`（暂存是否清干净未知，**不得声称已删除**，先查批次详情）。
- stdout（成功，单行 JSON）：

```json
{"batch_id":7,"status":"discarded","discarded_rows":360,"idempotent":false}
```

`discarded_rows` = 实际清理的暂存行数（0 也合法）；`status` 是清理后回读的批次状态；失败时
stderr `error: <prose> | k=v`、无 stdout。

### 8.11 `gc`：过期批次回收与 `committing` 核对

**触发面**：手动 `dzdp_gm gc`，以及**每个子命令启动时**的一次 best-effort gc（`-h` / `--help`
不触发）。启动期 gc 用默认阈值，失败只在 stderr 打 `warning: startup gc incomplete | code=N`
（或 `warning: startup gc failed | ...`），**不影响子命令自身的退出码**。

**阈值**（实现定义，契约只写「长时间停留」）：判据是 `updated_at`（UTC ISO8601 文本、字典序
即时间序）早于 `now - 阈值`：

| 状态 | 默认阈值 | 动作 |
|---|---|---|
| `fetching` | 3600 s（1 h） | abandon：条件写命中后单事务删暂存 + 置 `abandoned` |
| `ready` | 604800 s（7 天） | abandon（就绪批次在等用户决定，回收太早会丢预览） |
| `committing` | 3600 s（1 h） | **先核对再收敛**，不得静默删暂存（见下） |

阈值单位秒、`0` 合法（立即收敛）、上限 366 天（防把毫秒误当秒）。`--batch-id N` 只处理该批次
（仍受对应阈值约束）——手工收敛崩溃残留用
`dzdp_gm gc --batch-id N --committing-stale-seconds 0`，不必扫全量。`--dry-run` 只列候选
（每条带 `action`），不写任何库。

**abandon 是条件写**（《帧契约：rest》§2.12.4「不得静默删暂存」）：回收语句同时匹配「候选
查询时的状态」与「同一个 `updated_at` 截止时间」，命中 0 行（候选查询之后批次被并发推进，
如 `ready` → `committing`）即回滚、不删任何暂存行，并记入 `errors` 供下次重跑。

**`committing` 先核对再收敛**（《帧契约：rest》§2.12.4「长期停在 committing 的批次由 gc 先核对
再收敛」）：只有存在过期 `committing` 批次时才打开 `market.db`，重算 `plan_instrument_import()`：
`gateway` = `provider_gateway_for(batch.provider)`（按批次头 provider 推导，批次可能由别的
`dzdp_*` 工具创建——别写死 `dzdp_gm`）：

- `insert == 0 && fill == 0` ⇒ 上次 `apply` 已生效 → `finalize_commit()`（补 `summary` + 删残留
  暂存）→ `committed`；
- 否则 ⇒ 未提交 → `mark_ready_clearing_failure()`（`committing` → `ready`、清 `failure_json`，
  **暂存保留**）；
- `market.db` 不可用 / 重算失败 / 状态竞态 ⇒ **保持 `committing`** + `write_failure()` 写
  `commit_unconfirmed`，记入 `reconciled`（带 `reason`），等行情库恢复后重跑。

> 已知缺口：按「无 insert/fill」判已提交是**重放判据**，收敛为 `committed` 时的 `summary` 由
> plan 重建（`insert=0` / `fill=0` / `unchanged=N`），不是原始 apply 计数；对「本来就无行可写」
> 的批次，apply 也确实不产生任何写入，判已提交不丢数据。

**stdout（单行 JSON）**：

```json
{"scanned":2,"dry_run":false,
 "recycled":[{"batch_id":3,"previous_status":"ready","new_status":"abandoned","released_rows":880}],
 "reconciled":[{"batch_id":5,"previous_status":"committing","new_status":"committed","released_rows":10662}],
 "errors":[{"batch_id":7,"action":"abandon","error":"abandon failed: …"}]}
```

- `scanned` = 命中阈值的候选总数；`recycled` = abandon 条目（dry-run 时带 `action`、无
  `released_rows`）；`reconciled` = `committing` 核对条目（未确认时 `new_status` 仍是
  `committing` 并带 `reason`）；`errors` 只在有条目时出现。
- `platform.db` 不存在 = 没有可回收批次：
  `{"scanned":0,"dry_run":false,"recycled":[],"reconciled":[]}` → exit 0（**不是错误**）。
- 部分条目失败仍返回已处理结果并给 exit 11（可重跑 gc）；`1` = 未分类内部错误。

---

## 9. 真机取数验证记录（#819 / #836，2026-12-13）

环境：Linux x86_64 / GCC 13 / Release（冻结 HEAD `aa436148` 构建，`dzdp_gm` sha256
`938b4b28…`）；终端 `192.168.0.20:7001`（版本 3.23.0.9，基础版账号，7001 与 7050 直连可达）；
隔离 home `.cache/home_819`（项目内绝对路径，**未写**用户开发库）。
原始日志与复现脚本在 `.cache/819/`（不入库）。**任何行数断言都要现取**，下列数字是本次实测。
#836 的复跑用另一份隔离 home `.cache/home_836`（同一可执行、同一终端、同一账号）。

| 场景 | 退出码 | 墙钟 | 批次状态 | 暂存行数 | 备注 |
|---|---|---|---|---|---|
| 期货 / 六所 / `latest`（全部历史含退市） | 0 | 2.2 s | `ready` | **10,662** | 静态 11,321 − 659 虚拟；日频 10,690（10,031 真实 + 659 虚拟） |
| 期货 / 六所 / `trading_day 2026-12-11` | 0 | 1.5 s | `ready` | **880** | 日频 1,511（631 虚拟）；880 与 §3.4 的同日 get_history_instruments 口径一致 |
| 期货 / 六所 / `trading_day 2000-01-04` | 0 | 1.0 s | `ready` | 0 | 数据覆盖边界外 = 0 行，**不重试**（§3.3） |
| `option` / `latest` | 0 | 0.7 s | `ready` | 0 | 本账号 `sec_type1=1050` 恒 0 行（基础版无场内期权数据权益，见 §7）→ 期权路径真机不可验证（⏳） |

**#836 追加（同一终端、同一账号，2026-12-13 20:09–20:24 本地时间）：**

| 场景 | 退出码 | 墙钟 | 批次状态 | 暂存行数 | 备注 |
|---|---|---|---|---|---|
| `option` / 六所 / `latest` | 0 | 0.54 s | `ready` | 0 | `provider_rows` 三档全 0（`static`/`daily`/`merged`）；stderr 有 `warn: provider returned no rows … an empty result is a valid provider answer and does not retry` |
| `option` / 单所（CFFEX、DCE、SHFE、CZCE 各一次） | 0 | 0.58–0.63 s | `ready` | 0 | 逐所拆分仍是 0 行，排除「交易所过滤把数据过滤掉了」 |
| `option` 批次 `commit --preview` | 0 | — | `ready` | — | `{"insert":0,"reject":0,"reject_reasons":[],"staged_rows":0}`：0 行批次不给 `product_id_unresolved`/`underlying_unresolved` 之类原因分布——**AC2 因此无从观测**，不是因为预览有问题 |

1026 退避重试的真机观测（#836 本轮首次拿到完整的「重试耗尽」路径）：

```
warn: provider call retry | operation="static" status=1026 attempt=1 delay_ms=1000
warn: provider call retry | operation="static" status=1026 attempt=2 delay_ms=3000
warn: provider call retry | operation="static" status=1026 attempt=3 delay_ms=6000
error: provider call failed | operation="static" status=1026 attempt=4 retryable=1 detail=""
error: fetch failed | batch_id=199 code="rate_limited" provider_status=1026 detail=""
```

- 命令行：`dzdp_gm fetch --product-class futures --scope latest --mode fill_gaps --timeout-seconds 60`，
  退出码 **8**（`kImportExitProviderTransient`），批次 `failed` + `failure_json=
  {"code":"rate_limited","provider_status":1026,"retryable":true}`、暂存 0 行；事后直查批次 199
  **至今仍是 `failed`**，本轮没有再对它续跑（可续跑性由批次 145 佐证，见下一条）。
- **触发条件**：单人正常取数撞不到。本轮 194 次 `futures` fetch 里共触发 2 次（批次 145、
  199），且两次都在**另一个进程以 `get_symbol_infos(sec_type1=1000..1200)` 全分类码高频
  轮询、同时多个 Python 压测并行打同一终端**时才进入 1026 成簇窗口——即 1026 是**终端侧
  令牌刷新/限流**，不是本项目调用形态问题。无并发压力时连续 40+ 次 fetch 零 1026。
  注意批次 145 的 `failed` 已被随后同批 `--batch-id 145` 续跑改写成 `ready`（`staged_rows=10,662`、
  `skipped={"virtual_contract":659}`，产物 `.cache/home_836/resume145.out`），所以事后直查
  `data_import_batches` 只看到批次 199 一条 `failed`；两次发作以 stderr 日志为准。
- **退避参数与实现一致**：3 次重试的实际间隔就是 `kProviderRetryDelayMs = {1000, 3000, 6000}`，
  第 4 次（`attempt=4`）放弃并归类 `rate_limited`（即 `kProviderMaxAttempts = 4`）。
  这与 `apps/dp/gm/provider_error.h` 的常量、以及其中「1026 会连续失败数秒后自愈」的注释吻合；
  救不回来时按 `rate_limited` 明确失败，不假装 `ready`。至于退避窗口的实际时长，本轮只取得
  「4 次重试耗尽」这一条完整路径，**未取得成簇后自愈的连续调用序列**，不自证。

- 批次直查（另开 sqlite 连接）：上表四个 #819 批次在 `data_import_batches` 均为
  `status=ready`、`summary_json`/`failure_json` 为 NULL；`data_import_staging` 按批次计数
  = 10,662 / 880 / 0 / 0。（`failure_json` 非 NULL 只出现在下面 1026 那条路径上。）
- 字段抽查：`list_date`/`last_trade_date` 真实日期（无哨兵）；`price_tick` 无 NULL；631 行
  `contract_size` 为 NULL（静态表有、日频快照无 → 照契约留空，由 `commit --preview` 按 A 类缺失拒行）；
  `product_id`/`step_size`/`updated_at`/`gateway` 全 NULL；期货行期权列全 NULL；中文名正常。
- 日频字段证据：stderr 计数行显示 `multiplier_rows=10,690`、`margin_ratio_rows=10,690`
  （合约乘数与保证金率**都能拿到**；`instruments` 无保证金率列，仅作取数证据）。
- 错误路径（详见 `.cache/819/evidence-summary.md`）：`DZTRADER_HOME` 未设 → 3；配置缺失 →
  4（自动生成默认文件并给可操作指引）；参数非法 → 2；真实遇到一次 1026（令牌刷新）连续
  3 次 → 批次 `failed` + `code=rate_limited`、退出 8，**同批重试后 ready**；终端不可达 +
  `--timeout-seconds 3` → 3.3 s 后退出 10、批次停在 `fetching`、暂存 0 行，改回可达地址后
  `--batch-id` 续跑成功（异常安全：可重试）。

### 9.1 证券品类探针（#843 设计会话，2026-12-13/14）

> 本节是 #843 / #844 契约修订与 #855 行级品类映射的**期望值出处**：证券品类放开所依据的
> 「旧理由被推翻」与三处人为边界来自设计会话的全量快照核对；行级类型码 → 字典值的映射表在
> §8.6（#855 落地）。原始输出不入库（本机 `.cache/` 证据，不进版本控制）；下表是探针转记，
> 行数是**当日快照**、会随提供商数据变化，不是恒定值——新用例引用本表时必须注明出自本节
> （#844 / #855）。**#855 已实现**：交易所双向映射、按行品类判定与 `repo` 字典值已落地；
> `product_id` 正常排除已落地（#856）、跳过统计落库归 #857。

| 事实 | 实测值 |
|---|---|
| 全量静态快照（`get_symbol_infos(0, …)`） | **22,799** 行（与 §3.1 / §5 同一次快照）；2026-12-14 复测 **22,802** 行（多 3 行基金） |
| 静态 `price_tick` 有值 | **22,799 / 22,799**（全部有值） |
| 日频快照（`get_instruments()` 老接口，无参） | **20,895** 行（§3.2：比静态表少 1,904 个「从未产生日频快照」的标的）；`multiplier` 有值 **20,895 / 20,895**（全部有值） |
| 乘数与最小变动价位取值 | 股票 / 基金乘数恒 1；`price_tick`：股票 0.01、B 股 0.001、基金 0.001 |
| 细分类型码 `sec_type=7` | 94 行 = 国债逆回购（`R001` / `GC001` / `TPR1M`）——**不是债券**。这是日频老接口口径；**静态全量表为 131 行**（见下方 2026-12-14 复测） |
| 细分类型码 `sec_type=8` | 592 行 = 可转债。同上，静态全量表为 **1,132 行** |
| 概念板块（`sec_type1=1070`） | 636 行，`sec_type2=107001`（`board` **恒 0**，不是 board 标识）：平台字典无对应品类值，映射期跳过（原因码 `unsupported_product_class`）。分类只能看 `sec_type1`（概念 / 行业 / 地域板块都是 107001，`board` 不承载分类） |
| 交易所名 | 股票类返回 `SHSE`；平台注册表是 `SSE`，全仓无别名映射 → 当时每行被 `unsupported_exchange` 丢弃 |
| 受影响的证券行 | **8,780** 行（当时 100% 静默丢弃；跳过计数只在导入工具 stdout，不入库、不进界面） |

**2026-12-14 全量复测（#855 实现期，C++ 只读探针 `.cache/855/probe.cpp`，不入库）**：

`get_symbol_infos(0)` 静态全量 **22,802 行 / 28 个 `(sec_type1, sec_type2, board, sec_type)`
四元组**；日频全量 21,822 行 / 26 个四元组，且 `SymbolContent.info` 的类型码与静态趟一致
（**两趟都带类型码**）。关键事实：

| 事实 | 静态行数 | 判定键 |
|---|---|---|
| A 股 | 5,569 | `sec_type2=101001`（`board` 10100101 主板 / 02 创业板 / 03 科创板） |
| B 股 | 115 | `sec_type2=101002`（SHSE 900xxx / SZSE 200·201xxx） |
| ETF | 1,882 | `sec_type2=102001`（`board` 再分股票 / 债券 / 商品 / QDII / 货币） |
| LOF | 477 | `sec_type2=102002` |
| REITs | 100 | `sec_type2=102009` |
| 其他场内基金 | 352 | `sec_type2=102003` / `102004` / `102007` |
| 可转债 | 1,132 | `sec_type2=103001`（`sec_type=8`；名称只是弱特征：仅 1,049 行含「转债」，其余是定向可转债） |
| 国债逆回购 | 131 | `sec_type2=103008`（`sec_type=7`；桶内混入 2 只标准券 `RR888880` / `RR131990`，仍属回购子类） |
| 期货（真实） | 10,662 | `sec_type1=1040` 且 `sec_type=4` |
| 虚拟合约 | 659 | `sec_type1=1040` 且 **`sec_type=10`**（608 商品 + 31 股指 + 20 国债） |
| 指数 | 837 | `sec_type1=1060`（本期不导入） |
| 概念 / 行业 / 地域板块 | 636 | `sec_type1=1070`（`board=0`） |
| 未分类 | 250 | `(0, 0, 0, 0)`：场外基金 217 / 优先股 32 / 单只 C 类份额 1（场外、无日频） |

口径与坑（新用例引用时别照旧记忆）：

- **94 / 592 与 131 / 1,132 指的不是同一批行**：前者是日频老接口 `get_instruments()`（20,895
  行）里的 `sec_type` 分布，后者是静态全量表（`get_symbol_infos(0)`）按四元组统计；静态表多出
  的转债 / 回购是「从未产生日频快照」的标的。
- **B 股 `price_tick` 不一概而论**：SHSE 900xxx = 0.001（55 行）、SZSE 200·201xxx = 0.01
  （60 行）——旧转记的「B 股 0.001」只在沪市成立。
- **普通债券 `bond` 本快照 0 行**：1030 大类下只有可转债与逆回购；行级 `bond` 由其他提供商 /
  CTP 路径产生，本提供商不产出该值。
- 指数（1060）与板块（1070）的 `sec_type` 同为 3，单看 `sec_type` 无法区分，必须叠加
  `sec_type1`——这是「大类 + 细分」两级判定必要性的直接证据。
- 平台侧映射表见 §8.6；本次探针的完整聚合在 `.cache/855/type_codes.json`（不入库）。

**结论（#844 契约据此定稿）**：

- 「证券品类没有合约语义字段（乘数、最小变动价位）」**不成立**——`price_tick` / `multiplier` 对
  证券行全部有值。当时真正挡住数据的是三处人为边界：请求品类白名单、交易所白名单、`product_id`
  的 CTP oracle 要求（前两者由 #855 解除，第三者由 #856 解除）。
- 国债逆回购有独立语义，不得按常识把 `sec_type=7` 映射成 `bond`；平台品类字典为此新增 `repo`
  （《帧契约：合约信息》§6）。
- 判定必须同时用**大类与细分**：同一大类下存在语义不同的细分（股票大类含 B 股、基金大类含
  ETF / LOF / REITs、债券大类含可转债与国债逆回购）。细分判定属于提供商映射层，具体映射表由
  已由 #855 落地，映射表见 §8.6。
