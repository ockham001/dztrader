# REST API 契约：frontend ↔ dzweb

本文件规定 WebUI 前端与 dzweb 后端之间的 REST 端点约定（路径、方法、与 SHM 帧/镜像的联动、生效信号）。总则见《帧契约：通用规则》。

REST 是**请求入口与大数据查询**；状态推送一律走 WS（契约 webui-ws）。REST 端点是总则 §4.2 形态 1/2/3 的前端入口。设置类请求的生效信号是 WS 领域消息（RTN 推送），REST 响应只表示"请求已被 dzweb 处理"。

交易数据读端点（§2.9）直查交易库，不读镜像、不走帧：dzweb 不保留委托/成交/持仓/资金记录镜像，库是唯一真相源（ADR 0043）。

> **实现注记**：`TdDataService` 记录镜像已随 #246 删除；委托列表端点（`GET /api/td/orders`）与 WS 委托事件 / 建连补发已随 #246 落地；统计端点（`GET /api/td/stats`，§2.9.5）与 dzweb 统计计数器已随 #247 落地（`apps/webui/td_stats{,_query}.{h,cpp}`，重算查询与委托列表共用只读连接抽取 `td_read_db.{h,cpp}`）；成交列表端点（`GET /api/td/trades`）与 WS 成交事件已随 #248 落地（`apps/webui/td_trades_query.{h,cpp}`，列表参数 / 游标抽为 `apps/webui/td_list_query.{h,cpp}`、行形状与派生字段抽为 `apps/webui/td_row_json.{h,cpp}`，委托与成交共用同一份）。持仓列表端点（`GET /api/td/positions`，§2.9.4）、WS 持仓事件 `td_position_info` 与 `td_recent` 持仓事件已随 #249 落地（`apps/webui/td_positions_query.{h,cpp}`；锚点日来源抽为 `apps/webui/td_account_scope.{h,cpp}`；账户范围已随 #736 收为在线集合；#792 / ADR 0079 Amend 起持仓/资金改为**仪表盘账户范围**（与交易账户页同源，含未登录 / 网关进程未运行的账户），委托/成交/统计仍为在线集合）。资金端点（`GET /api/td/trading_accounts`，§2.9.4）与 WS 资金事件 `td_trading_account`（含 `td_recent` 第四类事件）已随 #250 落地（`apps/webui/td_trading_accounts_query.{h,cpp}`，与持仓共用 `td_account_scope` / `td_row_json` / `td_read_db`；资金端点不分页，`limit`/`cursor` 被忽略）。账户注册表读端点（`GET /api/td/accounts`，§2.9.9）与账户配置写端点（§2.9.7）已随 #251 落地（`apps/webui/td_account_registry.{h,cpp}`）。


---

## 1. 通用约定

- 认证：除 `POST /api/login`、`POST /api/auth/refresh`、`POST /api/auth/logout`、`GET /health`、`GET /api/system/info` 外，全部 `/api/*` 需要访问令牌（`Authorization: Bearer <jwt>`）；失败回 401 `{"error":"unauthorized"}`（token 缺失）或 `{"error":"invalid_token"}`（校验失败）。这两个值是**历史遗留的固定标识**，属下条列出的已知例外，不适用 `code` 规则；前端不再把非登录接口的 401 一律判成会话失效——除登录 / 刷新 / 登出接口外，任何 REST 请求收到 401 先静默刷新一次并重试原请求，只有刷新被拒（刷新端点 401 `invalid_refresh_token`：刷新令牌过期 / 被吊销 / 被拒，或本地无刷新令牌）或刷新成功后重试仍 401 才清会话，刷新请求因网络错误 / 超时 / 5xx / 其它非 2xx / 响应畸形等瞬时（transient）失败未成功时不清会话（详见本节「访问令牌与刷新令牌」与 §4「WebUI 登录态与令牌刷新」）。`POST /api/auth/refresh` 与 `POST /api/auth/logout` 是全局 JWT advice 跳过路径（免 Bearer 鉴权），其自身 401 不触发递归刷新。
- 响应：JSON（`application/json`）。
- 错误：`{"error": message}` + 对应 HTTP 状态码；404 为 `{"error":"not found"}`。`error` 承载**人类可读消息**（小写英文开头、无句号），前端可直接兜底展示——**登录失败除外**（下条：其文案由 `code` 映射中文，不得展示 `error`）。
- 需要**机器可判别**的失败额外携带 `code`（snake_case 机器码）：`{"error": <human message>, "code": <snake_case_code>}`。`code` 是机器判别的唯一手段——前端分支只认 `code`，不得解析 `error` 文本；未登记 `code` 的普通错误体按通用失败处理。**当前登记的 `code` 清单**：登录失败（`invalid_credentials` / `account_disabled` / `ip_banned` / `account_locked`，见下条与 §2.1）、口令强度（`password_too_weak`，400）、自助改密旧密码错误（`invalid_old_password`，400）、强制改密门禁（`password_change_required`，403）——后三者见 §1「密码策略」「自助改密 vs 管理员重置」「强制改密」；刷新令牌失败（`invalid_refresh_token`，401，见 §2.1；`POST /api/auth/refresh` 与 `POST /api/auth/logout` 的请求体非法回 400 `{"error":"bad request"}`，**无 `code`**）；交易账户配置写（§2.9.7）新增 admin_required / invalid_gateway / gateway_not_running / account_exists / account_name_exists / account_not_found / invalid_account_id / invalid_account_name（状态码见该节）；资金刷新（§2.9.11）复用 account_not_found / gateway_not_running，新增 account_offline；手工下单（§2.9.12）复用 admin_required / account_not_found / gateway_not_running / account_offline 与 `invalid_strategy_id`（手输 `strategy_id` 非法，400，ADR 0100），手工撤单（§2.9.13）复用 admin_required / account_not_found / gateway_not_running / account_offline；两者其余请求体字段校验与通道/装配失败都不带 `code`；批量撤单（§2.9.15）复用同一套，同样**不新增** `code`（含 504 超时与 502 td 侧失败）；交易账户改密（§2.9.18）复用 admin_required / account_not_found / gateway_not_running / account_offline，**不新增** `code`（请求体校验与通道/装配失败都不带 `code`）；交易账户出入金（§2.9.19）复用 admin_required / account_not_found / gateway_not_running / account_offline，**不新增** `code`（请求体校验与通道/装配失败都不带 `code`）；交易账户银行余额查询（§2.9.21）复用 admin_required / account_not_found / gateway_not_running / account_offline，新增 `bank_balance_busy`（409，该账户已有在途查询）；第三方导入（§2.12）复用 admin_required / store_unavailable，新增 batch_not_found / invalid_import_request / invalid_provider / invalid_batch_state / batch_busy / preview_stale / staging_unavailable / provider_not_configured / provider_spawn_failed / commit_rolled_back / commit_unconfirmed / discard_failed / provider_config_failed（其中 commit_unconfirmed / preview_stale / batch_busy 分别承载「结果未确认」「预览过期」「正在处理中」三种判别；状态码见该节错误表）；用户偏好（§2.13）新增 invalid_preference_key / preference_store_failed（状态码见该节错误表）；策略与策略控制台（§2.14）复用 admin_required / invalid_body / invalid_json，新增 strategy_not_found / invalid_strategy_id / strategy_exists / invalid_strategy_entry / entry_not_executable / md_source_not_registered / python_not_executable / immutable_field / invalid_file_kind / file_not_registered / file_forbidden / invalid_config_syntax / unsupported_config_format / config_too_large / strategy_running / restart_pending / etag_mismatch / invalid_log_name / log_not_found / file_not_found / invalid_path / not_text_file / invalid_text_content / file_exists / strategy_read_only / confirmation_required / file_busy / file_too_large / range_not_satisfiable / too_many_transfers / file_write_failed / input_too_long / strategy_not_running / invalid_console_config / config_persist_failed（其中 config_persist_failed 仅经 WS strategy_register_result 回传，见契约 process；其余 HTTP 状态码见该节错误表）。将来需要机器判别时按本通用形状补 `code`。**已知的历史遗留例外**（不适用本形状、也不得再新增同类）：认证 401 的 `unauthorized`/`invalid_token`、以及若干端点把 `admin_only`/`no_user`/`update_failed` 之类的短标识放进 `error`——这些值是**既有实现**，清理需单独一票；新代码不得以它们为先例。
- 登录失败错误体（`POST /api/login` 专用）：`{"error": <human message>, "code": <snake_case_code>}`，HTTP 状态码表达类别（401 凭据/状态/封禁类，423 锁定）。请求体必须为 JSON 对象且 `username`/`password` 均为 string；请求体缺失/非法 JSON/非对象/字段类型错/缺用户名或密码时回 400 `{"error":"bad request"}`（**无 `code`**，前端按通用失败处理）。`account_locked` 额外携带 `locked_until`（**绝对 Unix 秒级时间戳**，与 `GET /api/user*` 的 `locked_until` 同语义；前端按 `locked_until - now` 计算剩余分钟，不得按剩余秒数解释；`locked_until <= now` 表示无剩余时间信息，前端只显示锁定文案、不显示分钟）。前端把 `code` 映射中文文案（单一真相源 `composables/loginErrors.ts`），**绝不把 `code` 或英文 `error` 回显给用户**；未知/缺失 `code` 统一回落「登录失败」。
- 权限：管理类端点需 admin 角色（服务端校验，非前端隐藏）。
- **交易数据端点通用规则**（§2.9）：
  - 游标分页：默认 200 行/页、上限 1000 行/页，**禁止 OFFSET 深翻页**；分页游标为不透明字符串，与查询作用域（端点 + 账户过滤 + 该端点的日期口径）绑定，作用域变化必须从首页重新开始（§2.9.2）。
  - 降级：只读端点读交易库失败时统一回 200 `{"available":false,"reason":<code>}`（§2.9.8），不返回 5xx、不阻塞 IO 线程。
  - 权限：读端点全部已认证用户可读全部账户（账户级过滤后续，ADR 0045）；账户配置写端点仅 admin（403 `code=admin_required`，§2.9.7）。
- **密码策略**：凡设置口令的端点（`POST /api/user`、`PUT /api/user/{id}/password`、`POST /api/auth/change-password`）一律由**服务端**强制最小长度 12（唯一常量 `kMinPasswordLength`，`apps/webui/password_policy.h`）；不合格回 400 `{"error":"password too weak","code":"password_too_weak"}`。前端只做提示与按钮禁用，**不是安全边界**。口令值永不出现在响应体、日志与任何用户可见文案中。
- **自助改密 vs 管理员重置**：前者（`POST /api/auth/change-password`）必须提交 `old_password` 并校验，失败回 400 `{"error":"invalid old password","code":"invalid_old_password"}`；后者（`PUT /api/user/{id}/password`）**不需要**旧密码（admin 已鉴权，属正常设计），但同样受强度策略约束。管理员重置成功后置 `must_change_password=1`；管理员创建用户不置位（口令由管理员当场设定）。
- **会话吊销**：访问令牌（JWT）载荷携带 `ver`（签发时刻用户的 `token_version`）。改密 / 管理员重置（`PUT /api/user/{id}/password`）/ 禁用账户（`PUT /api/user/{id}/status`）/ 角色变更（至少 admin→非 admin，`PUT /api/user/{id}`）/ 登出（有效刷新令牌，`POST /api/auth/logout`，见 §2.1）均使 `token_version` 自增，该用户**既有**的访问令牌、WS 连接与全部刷新令牌立即失效（REST 回 401 `{"error":"invalid_token"}`，WS 回 `auth failed` 并断开，刷新端点回 401 `{"error":"invalid refresh token","code":"invalid_refresh_token"}`）；删除用户清理其刷新令牌行。**自助改密后当前会话（含其刷新令牌）同样失效**——前端必须让用户用新口令重新登录，不得继续使用旧 token。禁用 / 重置 / 角色变更 / 删除同时保留既有踢 WS 连接行为。
- **强制改密**：`must_change_password=1` 的账户登录后只能调用 `POST /api/auth/change-password` 与 `GET /api/user/me`，其余非跳过路径的 `/api/*` 一律 403 `{"error":"password change required","code":"password_change_required"}`（`POST /api/auth/refresh` 与 `POST /api/auth/logout` 是全局 JWT advice 跳过路径，不受本门禁影响；改密成功后仍须重新登录，见「会话吊销」）；WS 连接以 `auth failed` 拒绝。自助改密成功后清除该标志。
- **访问令牌与刷新令牌**（ADR 0094；§2.1 / §2.7）：**访问令牌** = 现有 HS256 JWT（`sub`=用户名、`ver`=签发时 `token_version`、`exp`），有效期沿用 `webui.json` `[auth].token_ttl_sec`（默认 3600s，范围 60–604800s，热生效下次签发）；**刷新令牌** = 服务端生成的高熵不透明随机串（不经 JWT 签名），`POST /api/login` 成功时与访问令牌成对签发。服务端只在 `platform.db` 的 `refresh_tokens` 表保存其 SHA-256 哈希与元数据（永不明文落库、不进日志、不在响应外泄露）；每次刷新轮换旧令牌。改密 / 管理员重置 / 禁用 / 降权 / 登出 / 删除用户使刷新令牌失效（见「会话吊销」）。配置项 `refresh_ttl_sec` 默认 604800s、范围 3600–2592000s（§2.7）。`refresh_tokens` 表字段与索引见 §2.1 刷新 / 登出端点段的 DDL。
- 数据变更联动：变更 DB 的端点成功后由 dzweb 广播 `data_changed{scope}`（契约 webui-ws），前端按 scope 重新 REST 拉取。
- 设置类请求（转发 SHM 帧的端点）：响应只表示"已写事件通道"；生效以 WS 领域消息为准（对应帧契约的 RTN）。超时无 RTN 时按总则 §7 兜底。
- **客户端请求超时**（#572）：前端所有 REST 请求有统一超时（默认 10s，日志全文件扫描类端点显式放宽）。超时**不产生 HTTP 状态码**——它既不是服务端拒绝，也不能证明请求没被受理。因此：
  - 超时**不得**被当作任何一种 `code` 或 HTTP 状态处理，尤其**不得**归入「预检拒绝」那一档（契约 §2.9.12/§2.9.13 的预检 1–5 才保证「未写帧」，超时不保证）；
  - **写端点**（下单 / 撤单 / 账户配置写 / 会话控制）超时的语义是**「结果不明」**：请求可能已写入事件通道甚至已到柜台。前端文案只能说「未确认，请到列表/委托列表确认」，**不得**说成「失败」，也**不得**自动重试；
  - **读端点**超时可安全重试（无副作用），但本契约不规定重试策略。
  - 服务端不因客户端超时而取消已受理的请求——超时是**客户端单方面的判定**。

---

## 2. 端点清单

### 2.1 鉴权与进程自述

| 方法/路径 | 语义 |
|---|---|
| POST `/api/login` | 登录，返回访问令牌（HS256 JWT）与刷新令牌；失败计数与锁定策略见实现。失败错误体形状见 §1；机器码 `code`：`invalid_credentials`（用户名或密码错误）/ `account_disabled`（账户已禁用）/ `ip_banned`（IP 被封禁）→ 401；`account_locked`（账户锁定）→ 423 + `locked_until`（绝对 Unix 秒级时间戳）。`error` 为对应英文消息。成功响应另带 `default_password_warning`（`{"message": <中文告警文案>}` 或 `null`；仅 admin 仍在用系统默认口令且未确认告警时非 null，**文案由后端给出，前端不得自行硬编码**）与 **`must_change_password`**（本账户被管理员重置过口令，须先改密，见 §1「强制改密」），并新增 **`refresh_token`**（字符串，刷新令牌明文）与 **`refresh_expires_in`**（秒，刷新令牌有效期）；其余字段与错误形状不变 |
| POST `/api/auth/change-password` | 修改本人密码。请求体 `{ old_password, new_password }`：`old_password` 必填并校验（错误 → 400 `code=invalid_old_password`），`new_password` 受最小长度 12 约束（→ 400 `code=password_too_weak`）。成功后本账户 `token_version` 自增（既有访问令牌 / WS / 刷新令牌全部失效，含当前会话）并清除 `must_change_password`；响应 `{"ok":true}` 后前端须引导重新登录 |
| POST `/api/auth/refresh` | 免 Bearer（全局 JWT advice 跳过路径）。用刷新令牌换新访问令牌并轮换刷新令牌；请求 / 响应与错误见下文「刷新端点」；失败 401 `{"error":"invalid refresh token","code":"invalid_refresh_token"}` |
| POST `/api/auth/logout` | 免 Bearer（全局 JWT advice 跳过路径）。有效刷新令牌时使该用户全部访问令牌与刷新令牌失效并踢其 WS 连接；幂等 200 `{"ok":true}`；请求 / 响应与错误见下文「登出端点」 |
| GET `/api/system/info` | 免认证。dzweb 进程自述：`{"process_name": <exe 文件名不含扩展名>, "version": <SemVer 版本串>}`。`process_name` 供前端比对 logger 名以禁用自我日志 tail（支持重命名 `dzweb.exe` 部署）；`version` 为工程版本（根 `CMakeLists.txt` 的 `project(VERSION)`，经 `version.h` 的 `dztrader::VERSION_STRING` 生成，含 pre-release 后缀），供「关于」页显示，前端不得另存硬编码版本。仅新增只读字段，无帧往返 |

**刷新端点**（`POST /api/auth/refresh`，免 Bearer，全局 JWT advice 跳过路径；§1「访问令牌与刷新令牌」）：

- 请求体必须是 JSON 对象 `{"refresh_token": "<string>"}`；非法 JSON / 非对象 / 字段缺失或类型错 → 400 `{"error":"bad request"}`（**无 `code`**）。
- 刷新校验（全部满足才成功，任一不满足均按刷新失败处理）：`refresh_tokens` 行存在、`revoked_at IS NULL`、`expires_at > now`（绝对 Unix 秒）、行 `token_version` 等于该用户当前 `token_version`、用户存在且状态不是 `disabled`。
- 失败 → 401 `{"error":"invalid refresh token","code":"invalid_refresh_token"}`（未知、已轮换 / 已吊销、过期、`token_version` 不符、用户禁用 / 不存在一律同此，不区分原因）。
- 成功 → 200 `{"token": <新访问令牌（JWT）>, "expires_in": <秒>, "refresh_token": <新刷新令牌明文>, "refresh_expires_in": <秒>}`；旧刷新令牌行标记 `revoked_at` + `replaced_by`（指向新行 `token_hash`），插入新刷新令牌行（同一 `token_version`，`expires_at = now + refresh_ttl_sec`）；新访问令牌按当前 `token_version` 签发。

**登出端点**（`POST /api/auth/logout`，免 Bearer，全局 JWT advice 跳过路径）：

- 请求体必须是 JSON 对象 `{"refresh_token": "<string>"}`；非法 JSON / 非对象 / 字段缺失或类型错 → 400 `{"error":"bad request"}`（**无 `code`**）。
- 即使令牌已失效也**幂等**回 200 `{"ok":true}`；无效令牌无副作用。
- 若令牌有效（按刷新端点同口径校验）：使该用户 `token_version` 自增（全部既有访问令牌、WS 连接与刷新令牌失效）、吊销其全部刷新令牌行（置 `revoked_at`）、并踢该用户 WS 连接下线（沿用既有 kick 通道，见 §2.2）。

**错误表**：

| 语义 | 状态 | 响应 | 触发 |
|---|---|---|---|
| 请求体非法 | 400 | `{"error":"bad request"}` | 刷新 / 登出请求体非 JSON 对象、缺 `refresh_token` 或类型错；**无 `code`** |
| 刷新失败 | 401 | `{"error":"invalid refresh token","code":"invalid_refresh_token"}` | 令牌未知 / 已轮换或吊销 / 过期 / `token_version` 不符 / 用户禁用或不存在（`POST /api/auth/refresh`） |

**`refresh_tokens` 表**（`platform.db`，`CREATE TABLE IF NOT EXISTS` 幂等；DDL 如下）：

```sql
CREATE TABLE IF NOT EXISTS refresh_tokens (
  token_hash TEXT PRIMARY KEY,      -- SHA-256 哈希（不存明文）
  username TEXT NOT NULL,
  token_version INTEGER NOT NULL,
  expires_at INTEGER NOT NULL,      -- 绝对 Unix 秒
  created_at INTEGER NOT NULL,
  revoked_at INTEGER,               -- 可空；吊销 / 轮换时刻
  replaced_by TEXT                  -- 可空；轮换后的新 token_hash
);
CREATE INDEX IF NOT EXISTS idx_refresh_tokens_username ON refresh_tokens(username);
```

- `token_hash` 主键即刷新令牌的 SHA-256 哈希；`username` 关联用户、`token_version` 记录签发时版本、`expires_at` 为绝对 Unix 秒、`created_at` 为签发时刻、`revoked_at` 可空（轮换或吊销后写值）、`replaced_by` 可空（轮换时指向新行 `token_hash`）；按 `username` 建的索引用于登出 / 吊销时定位该用户全部刷新令牌行（DDL 见上）。

### 2.2 用户与安全

| 方法/路径 | 语义 |
|---|---|
| GET/POST `/api/user`，GET/PUT/DELETE `/api/user/{id}` | 用户 CRUD（admin）。POST 的 `password` 必填且受最小长度 12 约束（→ 400 `code=password_too_weak`）。PUT 角色变更（至少 admin→非 admin）**必须自增 `token_version`**（既有访问令牌 / WS 连接 / 刷新令牌全部失效，同时保留既有踢 WS 连接）；DELETE 清理该用户刷新令牌行 |
| GET `/api/user/me` | 当前登录用户自身信息（任意已认证用户）；前端在 WS 连接/重连成功后借此刷新缓存角色，使 `isAdmin` 与服务端实时一致（角色降级时后端踢其 WS 连接，重连即刷新） |
| PUT `/api/user/{id}/status` | 启用/禁用用户；禁用时强制断开其 WS 连接并自增 `token_version`（既有访问令牌与刷新令牌一并失效；REST 401 `invalid_token`，刷新端点 401 `invalid_refresh_token`） |
| PUT `/api/user/{id}/password` | 重置密码（admin）。不需要旧密码；`new_password` 受最小长度 12 约束（→ 400 `code=password_too_weak`）。成功后自增该用户 `token_version`（既有访问令牌、WS 与刷新令牌全失效）并置 `must_change_password=1`（下次登录强制改密） |
| GET/PUT `/api/security/config` | 安全配置（IP 限制/黑白名单模式等） |
| GET/POST `/api/security/blacklist`，DELETE `/api/security/blacklist/{id}` | 黑名单 |
| GET/POST `/api/security/whitelist`，DELETE `/api/security/whitelist/{id}` | 白名单 |
| GET `/api/security/login-history` | 登录历史 |
| POST `/api/security/ack-default-password` | 确认已知晓默认密码 |
| GET/PUT `/api/user/preferences/{key}` | 当前登录用户自己的偏好键（任意已认证用户；路径里没有用户标识，服务端取 JWT 主体。不存在的键回 200 `value=null`，写入是字段级合并、`ok` + 回读投影；形状 / 版本 / 错误见 §2.13） |

### 2.3 行情源

| 方法/路径 | 语义 | 帧/镜像联动 |
|---|---|---|
| GET `/api/market-sources` | 行情源列表（DB 真相源，返回 `is_added=1` 的 `dzmd_*` 行；运行状态由 WS `process_status` 表达） | 读取 DB（真相源，见 §3） |
| GET `/api/market-sources/available` | 扫描可用行情源 exe（`dzmd_*`）列表（`added` = DB 存在且 `is_added=1`）；交易接口见 §2.10 | 文件系统扫描 |
| GET `/api/market-sources/{id}` | 详情 | DB + 进程镜像 |
| POST `/api/market-sources` | 创建行情源条目 | DB；变更后广播 `data_changed{market_sources}` |
| PUT `/api/market-sources/{id}` | 更新条目（DB 显示名等字段） | DB；变更后广播 `data_changed{market_sources}` |
| DELETE `/api/market-sources/{id}` | 移除进程条目 | → `REQUEST_PROCESS_CONTROL{Remove}`（契约 process）；DB 主表记录保留（历史/审计），进程配置条目消失 = 移除完成的权威信号；成功下发后 DB 行标记 `is_added=0`（主表记录保留，列表不再返回；再次添加时复用该行并复位 `is_added=1`，display_name 保留 DB 现值不覆盖）；`is_added` 置 0 后广播 `data_changed{market_sources}` |
| POST `/api/market-sources/{id}/login` | 行情连接请求 | → `REQUEST_MD_CONNECT`（`instance_id` = 进程名）；生效信号：`progress`（契约 md-subscription） |
| POST `/api/market-sources/{id}/logout` | 行情断开请求 | → `REQUEST_MD_DISCONNECT`；生效信号同上 |
| PUT `/api/market-sources/{id}/auto-login` | 全量设置自动登录排程 `{enabled, schedules}` | → `SET_AUTO_LOGIN`；生效信号：`auto_login` 推送（契约 auto-login） |
| POST `/api/market-sources/{id}/brokers` | 添加经纪商 | → `SET_MD_CONFIG{AddBroker}`；生效信号：`md_rtn_config`（契约 md-config） |
| DELETE `/api/market-sources/{id}/brokers/{name}` | 删除经纪商 | → `SET_MD_CONFIG{RemoveBroker}` |
| PUT `/api/market-sources/{id}/brokers/{name}` | 更新经纪商 | → `SET_MD_CONFIG{UpdateBroker}` |
| PUT `/api/market-sources/{id}/brokers/{name}/frontends` | 更新前置地址 | → `SET_MD_CONFIG{SetFrontends}` |
| PUT `/api/market-sources/{id}/current-broker` | 切换当前经纪商 | → `SET_MD_CONFIG{SetCurrentBroker}` |
| PUT `/api/market-sources/{id}/subscribe-params` | 修改订阅参数 | → `SET_MD_CONFIG{SetSubscribeParams}`（契约 md-config，无状态保护，缺失字段保留旧值）；生效信号：`md_rtn_config` |
| PUT `/api/market-sources/{id}/shm-config` | 修改 SHM 行情通道配置 | → `SET_MD_SHM_CONFIG`（契约 shm，RFC 7386 递归合并；`page_size_mb` 不可变被网关跳过；`preload_points` 内 key 的 value 为 `null` 表示删除该时间点）；生效信号：`md_shm_config`（契约 shm） |
| POST `/api/market-sources/{id}/start` | 启动进程 | → `REQUEST_PROCESS_CONTROL{Start}`；生效信号：`process_status` 带 `event`（契约 process） |
| POST `/api/market-sources/{id}/stop` | 停止进程 | → `REQUEST_PROCESS_CONTROL{Stop}` |
| GET `/api/market-sources/{id}/config` | 读取行情配置 | 进程镜像（`md_config` 域） |
| POST `/api/market-sources/refresh` | 刷新（对账/重扫） | 实现定义 |

### 2.4 进程

| 方法/路径 | 语义 |
|---|---|
| GET `/api/processes` | 全部进程状态列表（读取进程镜像） |

### 2.5 日志

| 方法/路径 | 语义 | 帧/镜像联动 |
|---|---|---|
| GET `/api/logs/files` | 日志文件列表 | — |
| GET `/api/logs/content`、`/stats`、`/aggregate`、`/timeline` | 日志查询/统计 | — |
| POST `/api/logs/level` | 设置日志级别 | → `SET_LOG_CONFIG`；dzweb 自身直调；生效信号：`log_config` 推送（契约 log） |
| POST `/api/logs/flush` | flush 日志缓冲 | → `FLUSH_LOG`；无反馈（契约 log） |

### 2.6 通知

| 方法/路径 | 语义 |
|---|---|
| GET `/api/notifications` | 最近通知（读取 NotifyCache，契约 notify-ui）；返回 `{notifications: [...]}`，数组顺序保持缓存写入顺序（旧→新），每条含 `source`/`level`/`message`/`timestamp`/`popup`/`count`，以及可选的 `account_id`（账户维度，参与折叠指纹）与可选的 `recent`（折叠明细，最多 20 项、按发生时间升序的 `{timestamp, message}`，`count > 1` 时必须存在；形状与折叠语义以契约 notify-ui 为唯一真相源，ADR 0098 决策 6）。缓存内容**已按契约 notify-ui 的去重规则折叠**，与 WS 增量同形（含可选 `recent`） |

**基线重读**：前端在登录态变化与 WS 重连后重读本端点作通知基线补拉（契约 notify-ui「前端义务」、契约 webui-ws §5 第 26 条 / §6）：断线期间新产生的通知并入消息中心并标未读，本地已有通知保持原已读 / 未读状态，不补发旧即时提示；返回内容仍为缓存已折叠同形数据，缓存容量（默认 100 条）、内存缓存与 dzweb 重启清空边界不变，不新增分页 / 历史语义。

### 2.7 系统设置

| 方法/路径 | 语义 | 帧/镜像联动 |
|---|---|---|
| PUT `/api/settings/event-shm-config` | 事件通道 SHM 配置 merge patch（admin） | → `SET_EVENT_SHM_CONFIG`（契约 shm，`page_size_mb` 由 master 跳过）；生效信号：WS `event_shm_config`（`RTN_EVENT_SHM_CONFIG`，镜像挂 `dztraderd`）。前端当前仅提供 `check_interval_min`/`check_pages`/`check_bytes` 编辑，`preload_points` 仅展示（维护依赖配置文件） |
| GET `/api/settings/master` | 只读展示 dztraderd.json `[master]`/`[shm]` 段（admin）；固定读默认路径 `$DZTRADER_HOME/configs/dztraderd.json`，master 以 argv[1] 自定义配置启动时展示值不代表实际生效配置 | 直接读文件，清理策略/停止超时/`page_size_mb`/`meta_file_size` 仅配置文件可改 |
| GET/PUT `/api/settings/webui` | 读取 / 修改 webui.json（admin；仅 `token_ttl_sec`、`refresh_ttl_sec` 与 `notify_cache_size` 可改，`jwt_secret` 仅回传是否存在）。`refresh_ttl_sec` 默认 604800s（7 天）、范围 3600–2592000s（1 小时–30 天）；默认配置生成包含该字段；非法值按既有设置校验错误形状拒绝（400 `{"error": <校验文案>}`，**无 `code`**，范围错文案同形 `<字段> must be in [lo, hi]`，如 `refresh_ttl_sec must be in [3600, 2592000]`；非数字 / 不支持字段等保留既有形状） | `token_ttl_sec` 与 `refresh_ttl_sec` 热生效（下次登录签发 / 刷新按新值计算），`notify_cache_size` 持久化重启生效 |

### 2.8 资源监控

| 方法/路径 | 语义 | 帧/镜像联动 |
|---|---|---|
| GET `/api/sysmon/snapshot` | 当前系统监控快照（任意已认证用户）；镜像尚未就绪（dzsysmon 未上报）时回 `503 {"error":"sysmon snapshot not available"}` | 读取镜像 `sysmon_snapshot` 域（固定实例 `dzsysmon`，契约 sysmon §5）；由 `RTN_SYSMON_SNAPSHOT` 更新 |
| GET `/api/sysmon/config` | 当前生效的系统监控配置（任意已认证用户）；镜像尚未就绪时回 `503 {"error":"sysmon config not available"}`。只读镜像，不产生帧往返 | 读取镜像 `sysmon_config` 域（固定实例 `dzsysmon`，契约 sysmon §5）；由 `RTN_SYSMON_CONFIG` 更新 |
| PUT `/api/sysmon/config` | 运行期修改系统监控配置（admin）：body 为 RFC 7386 merge patch（任意位置 `null` 由 dzsysmon 判为非法）。响应仅表示"已写事件通道"（`{"ok":true,"message":"dispatched"}`）；`shm` 未就绪时 `503 {"error":"shm not available"}` | → `SET_SYSMON_CONFIG`（`instance_id=dzsysmon`，契约 sysmon §3）；生效信号：WS `sysmon_config`（`RTN_SYSMON_CONFIG` 全量回推，含失败时回推旧值）。监控页「配置」区下发差异 patch，pending 以 WS 回推清除 |
| POST `/api/sysmon/clock/probe` | 手动触发一次时钟探测（admin）：响应仅表示"已写事件通道"（`{"ok":true,"message":"dispatched"}`）；`shm` 未就绪时 `503 {"error":"shm not available"}`；非 admin `403 {"error":"admin required"}`。限流窗口内或探测在飞时 dzsysmon 直接忽略（只记日志，无错误响应） | → `dztrader::FRAME_QUERY_SYSMON_CLOCK`（`instance_id=dzsysmon`，契约 sysmon §1.1，形态 3 无 RTN）；生效信号：WS `sysmon_snapshot`（`RTN_SYSMON_SNAPSHOT` 的 `clock` 域更新；无独立 RTN 帧、镜像域或 WS 消息名） |
| GET `/api/sysmon/history` | 历史曲线查询（任意已认证用户）：按指标、时间范围与粒度返回 min / max / avg / last 包络及历史标记。历史库缺失、schema 版本不符或文件损坏时回 `200` + `{"available":false,"reason":...}`（**不**返回伪造或半截数据，也**不**当作 5xx）；参数非法回 `400 {"error":"bad request"}` | 只读打开历史库 `$DZTRADER_HOME/db/sysmon.db`（《帧契约：系统监控》§6.1）；**不走帧、不读镜像** |

### 2.9 交易数据

交易数据端点直查交易库（`$DZTRADER_HOME/db/trade.db`，ADR 0041/0043）：每请求独立只读连接、`busy_timeout` 200ms，游标分页、禁止 OFFSET 深翻页；dzweb 不保留委托/成交/持仓/资金记录镜像。端点分四类：只读直查（委托/成交/持仓/资金/转账流水）、内存计数器（统计）、账户配置写与会话控制、交易动作（资金刷新 / 下单 / 撤单）——后两类转发 SHM 帧；不读任何记录镜像。

**三个列表端点还要读行情库**（`$DZTRADER_HOME/db/market.db`）：委托 / 成交 / 持仓的价格小数位来自 `market.db.instruments.price_tick`（§2.9.6），因此每请求**再**开一条独立的行情库只读连接（`busy_timeout` 同样 200ms），不 `ATTACH`、不 JOIN（ADR 0073 决策 3/5）。行情库不可用是**精度降级**、不是功能降级（§2.9.8）：列表照常 `available:true`，只多一个可选字段 `market_reason`。资金端点与转账流水端点不取 `price_tick`，不碰行情库。

| 方法/路径 | 语义 | 帧/镜像联动 |
|---|---|---|
| GET `/api/td/orders` | 委托列表（缺省 = 在线账户 + 当前交易日；指定 `date` = 该交易日历史直查，含已删除账户；游标分页；可选 `sort` / `dir` 行排序，§2.9.2） | 直查交易库（§3） |
| GET `/api/td/trades` | 成交列表（口径同委托列表；可选 `sort` / `dir` 行排序，§2.9.2） | 直查交易库 |
| GET `/api/td/positions` | 持仓列表（缺省 = 仪表盘账户范围 + 各账户锚点日；指定 `date` = 该交易日历史直查；游标分页） | 直查交易库 |
| GET `/api/td/trading_accounts` | 资金列表（缺省 = 仪表盘账户范围 + 各账户锚点日；指定 `date` = 该交易日历史直查；不分页） | 直查交易库 |
| GET `/api/td/transfers` | 转账流水（任意已认证用户；缺省 = 全部账户 + 当前交易日；`accounts` 缺省 = 全部账户含已删除；指定 `date` = 该交易日历史直查；游标分页，§2.9.20；可选 `sort` / `dir` 行排序，§2.9.2） | 直查交易库（不读行情库；不注册 WS） |
| GET `/api/td/history/days` | 交易库中有数据的交易日列表（降序；历史页日期选择器用，§2.9.16） | 直查交易库 |
| GET `/api/td/history/accounts` | 交易库中出现过的账户列表（含 `deleted` 与展示名；历史页账户筛选用，§2.9.16） | 直查交易库 + dzweb 账户注册表（§2.9.9） |
| GET `/api/td/settlement_statements` | 结算单原文（历史视图；`account_id` 必填、`date` 缺省 = 该账户最近有记录的交易日；原文文本直出、无解析，§2.9.17） | 直查交易库（原文文本；不读行情库） |
| POST `/api/td/trading_accounts/{account_id}/refresh` | 手动刷新单账户资金快照（任意已认证用户；fire-and-forget） | → `dztrader::FRAME_TD_REFRESH_REQ`（契约 td-refresh）；生效信号 = WS `td_trading_account` |
| POST `/api/td/trading_accounts/refresh_all` | 手动刷新**全部在线账户**资金快照（任意已认证用户；fire-and-forget，离线账户跳过） | → 每个在线账户各一帧 `dztrader::FRAME_TD_REFRESH_REQ`（契约 td-refresh）；生效信号 = WS `td_trading_account`；响应 `{ok, requested, skipped[, failed]}`（§2.9.11） |
| POST `/api/td/orders` | 手工下单（admin；fire-and-forget，返回平台分配的 `order_id`） | → `dztrader::FRAME_TD_ORDER_REQ`（契约 td-order）；生效信号 = WS `td_order_report`（契约 webui-ws §2.5；pending 清除规则见 webui-ws §5 第 17 条） |
| POST `/api/td/orders/{order_id}/cancel` | 手工撤单（admin；fire-and-forget，**不分配新编号**） | → `dztrader::FRAME_TD_ORDER_CANCEL_REQ`（契约 td-order）；**无独立确认帧**，生效信号 = WS `td_order_report`（原 `order_id` 状态**离开可撤集合**——正常是转 `Cancelled`，也可能因在途成交转 `AllTraded`；pending 清除规则见 webui-ws §5 第 18 条），见 §2.9.13 |
| POST `/api/td/orders/batch_cancel` | **批量撤单**（admin；按账户/可选按合约，**同步等待计数**） | → `dztrader::FRAME_TD_BATCH_CANCEL_REQ`，等 `dztrader::FRAME_TD_BATCH_CANCEL_RSP`（契约 td-order「批量撤单」）；返回 `{matched, accepted, skipped, failed, leg_failed}`，见 §2.9.15 |
| GET `/api/td/stats` | 当日「未成交/总」统计（在线账户 + 当前交易日） | dzweb 统计计数器（§2.9.5） |
| GET `/api/td/risk/stats` | 当日合规计数（在线账户 + 当前交易日；报单 / 撤单 / 三类重复） | dzweb 镜像的 td 状态帧 `ext.compliance`（契约 td-status §2.3，§2.9.14） |
| GET `/api/td/accounts` | 账户注册表：`account_id → gateway` 全集（账户配置页的唯一性预检与网关解析） | dzweb 账户注册表（契约 td-config §5），内存优先 |
| POST `/api/td/accounts` | 添加交易账户配置（admin） | → `TD_REQ_MODIFY_CONFIG{AddAccount}`（契约 td-config §2.1/§3）；生效信号 = `RTN_TD_CONFIG` |
| PUT `/api/td/accounts/{account_id}` | 修改交易账户配置（admin，字段级 merge） | → `TD_REQ_MODIFY_CONFIG{UpdateAccount}` |
| DELETE `/api/td/accounts/{account_id}` | 删除交易账户配置（admin；不删除交易数据） | → `TD_REQ_MODIFY_CONFIG{RemoveAccount}` |
| POST `/api/td/accounts/{account_id}/login` | 登录交易账户（admin；建立会话并重走登录链） | → `TD_CONNECT`（契约 td-connection）；生效信号 = `progress` / `td_rtn_status` |
| POST `/api/td/accounts/{account_id}/logout` | 登出交易账户（admin；任意状态可发 = 强制中断） | → `TD_DISCONNECT`（契约 td-connection）；生效信号同上 |
| POST `/api/td/accounts/{account_id}/transfer` | 出入金（入金/出金，admin；fire-and-forget，返回 `request_id`） | → `dztrader::FRAME_TD_TRANSFER_REQ`（契约 td-account-ops）；结果 = WS `td_transfer_rsp`（即时失败）/ `td_transfer_rtn`（银行最终结果），见 §2.9.19 |
| POST `/api/td/accounts/{account_id}/bank-balance` | 银行余额查询（admin；fire-and-forget，返回 `request_id`；每账户单在途） | → `dztrader::FRAME_TD_BANK_BALANCE_REQ`（契约 td-account-ops）；结果 = WS `td_bank_balance_rsp`，见 §2.9.21 |

> WS 交易事件（契约 webui-ws §2.5）只承载增量，记录基线一律由本节端点拉取。

#### 2.9.1 口径与账户范围

- **真相源**：交易库为唯一真相源（master 建库/重建，dzweb 只读直查）。读端点不读镜像、不走帧；`gateway`/`ext` 等平台内部列不返回（ADR 0045）。
- **当前交易日**（信封 trading_day，缺省口径）：在线（Ready）账户 `date` 的最大值（会话交易日，不是自然日）；无在线账户时为 null。日切窗口内各账户可能短暂处于不同交易日，以最大值为准（列表只含已切到该日的账户，不混入上一交易日数据）。**历史直查（指定 `date`）时信封 trading_day = 请求日**，见下条。
- **在线账户集合**（信封 online_accounts）：`ACCOUNT_STATUS` 为 Ready 的账户；Ready/Offline 翻转与日切感知由 dzweb 维护（《帧契约：账户登录状态》）。
- **委托 / 成交 / 统计（缺省口径）**：只覆盖在线账户 + 当前交易日（记录 `date` = 当前交易日）。`accounts` 过滤与在线集合求交，缺省 = 全部在线账户。**指定 `date` 时**委托 / 成交 / 持仓 / 资金改为历史直查（见下条「交易日参数 `date`」）；统计**不接受** `date`，口径固定（§2.9.5）。
- **持仓 / 资金（缺省口径）**：账户范围 = **仪表盘账户范围**（与交易账户页同源，ADR 0079 Amend (#792)）：**账户注册表 ∪ 各网关配置镜像**，再与**已注册的交易网关进程**求交——账户是否启用、会话是否 Ready、网关进程是否 Running **都不参与判定**。因此**未登录 / 已登出 / 网关进程未运行的账户同样返回行**（各自最新快照；资金端点对无记录账户返回 `has_data:false` 占位行，§2.9.4）。`accounts` 过滤与**仪表盘账户范围**求交，缺省 = 全部范围账户；范围外（未注册）账户忽略。登出 / 断线 / 登录失败**不清除**该账户的行（前端把行转为离线样式，行为义务见契约 webui-ws §5）；只有**删除账户（含从配置消失）**才从实时列表移除——**库内交易数据一行不动**（ADR 0045 决策 5 / ADR 0079 决策 5）。按**账户锚点日**取该账户最新行；记录 `date` = 该账户锚点日。委托 / 成交 / 统计维持在线口径（见上一条）。历史查询入口是**交易数据页**：按交易日（`date` 参数）在交易库直查，可查已删除账户（ADR 0079 决策 1/3；两个历史辅助端点见 §2.9.16）——实时视图不再承担历史留档职责。
  - **仪表盘账户范围的来源**：「注册表 ∪ 配置镜像 ∩ 已注册交易网关进程」由**账户注册表投影一次给出**——注册表按 `RTN_TD_CONFIG` 整网关 reconcile，`main` 在 `RTN_PROCESS_CONFIG` 全量帧到达时 `prune_gateways_not_in(dztd_*)`（契约 td-config §5；存在即可，不看 Running）。端点只读该投影，**不在请求路径上重做求交**（同一事实两份定义）。注册表不可用（未收到配置帧且未从持久层恢复出条目）时退回在线集合——不拿不可信的空投影宣告「没有账户」（已知降级）。**已知限制（启动窗口）**：dzweb 重启时注册表可能先从 `platform.db` 恢复出「已移除网关」的条目，首个 `RTN_PROCESS_CONFIG` 全量帧 prune 并广播 `data_changed{td}` 后收敛；该窗口内交易账户页仍在等进程配置快照（展示加载态），因此不构成稳态下的两页分歧。
  - **范围账户无快照行**：账户出现在仪表盘账户范围中但库内无快照行时，持仓 items 不含它（无行），资金 items 仍返回 `has_data:false` 占位行（§2.9.4）。
  - **锚点日 = 该账户 `positions` 与 `trading_accounts` 两张快照表的 `MAX(date)`**（不含 `orders` / `trades` 追加流表；`null` = 该账户无任何快照行）。这两张表只在**完整成功的柜台查询**上写入（ADR 0045 决策 2/4，其中资金行的写入受 `position_query_ok_` 守卫），因此锚点日恒等于"最近一次成功查询所属交易日"。**仅缺省（无 `date`）路径使用锚点日**；指定 `date` 时按请求日在交易库直查，不做锚点推进。
  - **为什么不是四表 `MAX(date)`**：委托 / 成交是追加流，登录重放与实时回报会先于持仓 / 资金查询落库。若锚点含追加流表，登录当天只要有一笔委托/成交，锚点就推进到当日——而持仓查询失败时 `positions` 当日无行，列表将返回**空**。这与 ADR 0045 决策 3「登录不清零、不预置 0、首个成功查询前保留上次已知快照」直接冲突：读者看到的"空仓"是假断言，比带日期的旧快照更危险。改用两张快照表后，查询失败期锚点仍停在上一成功日，列表照常返回旧快照（前端以离线样式与行状态表达「这是旧快照」；历史视图按交易日查询）。
  - 当日全平后不显示昨日幽灵持仓仍然成立：平仓走整组原子替换（当日行删除），且资金行只在持仓查询成功后写入、二者同属快照表，锚点推进到当日 + 当日持仓行为空 = 真空仓。
- **转账流水（缺省口径）**：账户范围 = **全部账户**（**不与在线集合 / 仪表盘账户范围求交**，含离线 / 已删除账户），`accounts` 缺省 = 全部账户；缺省 `date` 只覆盖记录 `date == 当前交易日`（与上条同一「当前交易日」定义），无在线账户时 `trading_day` 为 null、`items=[]` 且 `available:true`（仍探测交易库可用性）；指定 `date` 时改为该交易日历史直查（`trading_day` = 请求日，`accounts` 缺省 = 该日全部账户）。详见 §2.9.20。
- **交易日参数 `date`（委托 / 成交 / 持仓 / 资金 / 转账流水接受，统计不接受）**：
  - 可选 query 参数 `date=YYYYMMDD`；空串等价缺省；非法格式或非日历日期 → 400 `{"error":"bad request"}`。缺省 = 上述实时口径（委托/成交为当前交易日、持仓/资金为各账户锚点日），行为与旧版完全一致（向后兼容）。
  - 指定 `date` = **历史直查**：行过滤为记录自身 `date == 请求 date`；账户范围**不再与仪表盘账户范围求交**——`accounts` 缺省 = 该日全部账户（含离线 / 已删除账户），指定时仅按该过滤生效（未知账户自然无行，不报错）；记录行 `date` 恒等于请求日；信封 `trading_day` = 请求日（账户全集以 items / §2.9.16 为准）。
  - 历史直查**不受在线账户集合影响**：无在线账户（`trading_day` 为 null）时仍可查询；该日无数据 = `available:true` + 空 items（不是降级）。
  - 历史直查的信封 `online_accounts` 仍是**实时在线集合**（字段语义不变，历史视图不依赖它）。
  - 交易数据页是历史视图（ADR 0079 决策 1/4）：页面数据一律 REST 直查，**不接 WS 实时增量**；实时推送只喂仪表盘。
- **权限**：全部已认证用户可读全部账户（账户级过滤后续，ADR 0045）；账户配置写端点仅 admin（§2.9.7）。
- **空语义**：items 空数组 = 无数据（不是错误）；缺省口径下资金无记录行 → has_data:false 且资金字段全为 null；持仓 volume=0 的行不返回（绝对态清零帧的库内残留，不是持仓事实）。**历史直查（指定 `date`）下资金只返回该日有记录的行，不生成 `has_data:false` 占位行**。
- **新鲜度**：交易库是已提交数据（异步持久化，ADR 0042）。WS 交易事件可能先于库提交到达，同一记录按 `seq` 合并（契约 webui-ws §5）；REST 稍后可见属预期，不是丢数据。
- **交易日表示与命名**：帧/DB 内部交易日为 `dztrader::Date`（距纪元天数）或 DB TEXT，REST/WS JSON 一律输出 `"YYYYMMDD"` 字符串（ADR 0041 决策 4 表示层约定）。记录行键名统一为 `date`（记录自身交易日）；信封键名 trading_day 表达**列表作用域的当前交易日**，是 ADR 0041 决策 4「REST/WS 键统一 date」的**登记例外**（非记录字段；改名需新 ADR/契约修订）。委托/成交/统计记录的 `date` 恒等于 trading_day，持仓/资金行 `date` 取该账户锚点日。**历史直查（指定 `date`）时**：四类记录行 `date` 恒等于请求的 `date`，信封 `trading_day` = 请求日（缺省路径的 `trading_day` 语义不变）。

#### 2.9.2 响应信封与游标分页

读列表端点的可用响应（不含统计，统计见 §2.9.5）：

```json
{
  "available": true,
  "trading_day": "20260808",
  "online_accounts": ["00001", "00002"],
  "items": [],
  "next_cursor": null
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| available | bool | true = 交易库可读；false = 降级（此时响应只有 available 与 reason，§2.9.8） |
| market_reason | string | **可选**；只在行情库不可用时出现（`price_decimals` 走兜底）。取值见 §2.9.8；与 `reason` 不同时出现 |
| trading_day | string\|null | 列表作用域日期 "YYYYMMDD"：缺省 = 当前交易日（§2.9.1），指定 `date` 时 = 请求日；缺省口径无在线账户时 null |
| online_accounts | array\<string\> | 在线（Ready）账户集合；顺序不承诺。指定 `date` 的历史直查下仍是**实时在线集合**，历史账户全集以 items / §2.9.16 为准。**持仓/资金的缺省口径账户范围不再等于该字段**（仪表盘账户范围，§2.9.1）；该字段始终只表达 Ready 集合 |
| items | array\<object\> | 行对象（§2.9.3 / §2.9.4 / §2.9.20）；空数组 = 无数据 |
| next_cursor | string\|null | 下一页游标；null = 没有更多 |

请求参数（列表端点）：

| 参数 | 类型 | 说明 |
|---|---|---|
| limit | int | 可选；默认 200，允许 1–1000；越界或非整数 → 400 `{"error":"bad request"}` |
| cursor | string | 可选；上一页返回的 next_cursor。与查询作用域（端点 + accounts + 该端点的日期口径 + 有效排序 (sort, dir)）绑定；作用域或排序变化必须从首页开始；资金端点忽略本参数；非法或作用域不符 → 400 bad request |
| accounts | string | 可选；逗号分隔账户过滤。空串等价缺省；每项去首尾空白、空项跳过、重复忽略；未知/越界账户忽略（不报错） |
| date | string | 可选；交易日 `"YYYYMMDD"`。空串等价缺省；缺省 = 当前交易日（委托 / 成交 / 转账流水）/ 各账户锚点日（持仓 / 资金）；指定时改为该交易日历史直查（§2.9.1）。非法格式或非日历日期 → 400 `{"error":"bad request"}`；资金端点同样适用（历史直查时仍忽略 limit/cursor） |
| sort | string | 可选；仅 `GET /api/td/orders` / `GET /api/td/trades` / `GET /api/td/transfers`（#1370 已落地；持仓 / 资金端点忽略本参数）。排序列名白名单（明列见下「行排序」）；`sort` 缺省 / 空串 = 既有默认行序（分页行为与既有游标坐标完全不变）；未知列 / 内部派生字段 / 非法值 → 400 `{"error":"bad request"}`（无 `code`，与 §2.11.3 参数错误同口径） |
| dir | string | 可选；`asc` / `desc`，缺省 `asc`，仅在给出 `sort` 时生效（合法 `dir` 无 `sort` 被忽略；持仓 / 资金端点忽略本参数）；非法值（含未给 `sort` 时）→ 400 `{"error":"bad request"}`（无 `code`） |

- 查询作用域 = 端点 + accounts + 该端点的日期口径 + **有效排序 `(sort, dir)`**：日期口径 = **请求的 `date`（若给出）**；未给出时 = 缺省口径（委托/成交/转账流水为当前交易日；持仓/资金为各账户锚点日集合）；有效排序 = 给出的 `sort` 与 `dir`（`sort` 缺省时 = 默认序）。作用域变化（含排序变化）必须丢弃 cursor 从首页重拉；跨 `date` 的游标 → 400（与缺省口径同日也不互通：实时模式与历史模式的游标不通用）；排序变化 / 跨排序带旧 `cursor` → 400 bad request；转账流水在无当前交易日时带 `cursor` → 400。
- **行排序（`sort` / `dir`，仅 `GET /api/td/orders`、`GET /api/td/trades`、`GET /api/td/transfers`；持仓 / 资金不分页、不在服务端排序范围）**：
  - 排序语义：`sort` 缺省 = 既有默认行序（分页行为与既有游标坐标完全不变）；给出 `sort` = `ORDER BY <sort 列键> <dir>, <业务唯一键> ASC`——沿用数据浏览器「末尾恒追加业务键升序作稳定 tie-break」口径（§2.11.3）。业务唯一键：委托 `order_id`；成交 `account_id` + `exchange_id` + `trade_id`；转账流水沿用其既有稳定业务键（`account_id` + 平台内部派生稳定业务键）。
  - `sort` 白名单（明列）：
    - 委托（`GET /api/td/orders`）：`date`、`account_id`、`order_id`、`strategy_id`、`instrument_id`、`exchange_id`、`direction`、`position_effect`、`price_type`、`status`、`price`、`volume`、`volume_traded`、`remark`、`time`、`avg_price`；
    - 成交（`GET /api/td/trades`）：`date`、`account_id`、`trade_id`、`order_id`、`strategy_id`、`instrument_id`、`exchange_id`、`direction`、`position_effect`、`price`、`volume`、`time`；
    - 转账流水（`GET /api/td/transfers`）：`account_id`、`time`、`direction`、`amount`、`status`，以及 `ext.<key>`（`<key>` = §2.9.20 列出的 27 个 `ext` 键；数字键按数值、其余按文本）。
    - 内部 / 派生字段（`sort_key`、`seq`、`price_decimals`、`avg_price_decimals`）不接受；工具 / 操作列不在白名单。未知列 / 非法 `dir` / 非法 `sort` → 400 `{"error":"bad request"}`（无 `code`）。
  - 比较序：数值按数值；文本按 UTF-8 字节序（SQLite 默认二进制序）；枚举按其**定义序** = §2.9.3 枚举取值表的列示顺序（`Unknown` 最后）/ §2.9.20 字段表的取值顺序（`unknown` 最后）。转账 `ext.<key>` 缺失 / 空串 / `ext` 非法 JSON 或非对象按空值参与排序（升序排最前、降序排最后）；委托 `avg_price` 在未成交（`volume_traded=0`）时按空值参与排序（升序最前、降序最后）；`date` 按 `YYYYMMDD` 文本比较（单交易日作用域内恒等，仍按业务唯一键升序稳定排序）。
  - 时间列：`time` 的排序键统一为交易日 + 交易日内秒 `((time + 21600) % 86400)`——委托 / 成交先交易日、再交易日内秒（列表作用域单交易日时等价）；转账流水只按交易日内秒锚点；`time=-1`（缺失 / 非法）按 `-1` 参与排序；显示格式不变（HH:MM:SS），不得按显示字符串排序。
  - 游标：给出 `sort` 时游标坐标 = (排序键, 业务唯一键)（方向与 `ORDER BY` 一致，tie-break 固定升序），下一页从该坐标之后继续；游标作用域 = 端点 + accounts + 日期口径 + 有效排序 `(sort, dir)`；排序变化 / 跨排序带旧 `cursor` → 400 bad request；翻页不得重复或遗漏；`next_cursor` 仍为不透明字符串。
- 分页**禁止 OFFSET 深翻页**；各端点在未给出 `sort` 时（默认序）的游标坐标固定如下：
  - 委托 / 成交：坐标 = 与 sort_key 同源的 (排序时间, 业务唯一键) 降序；下一页从该坐标**之后**（排序更旧）继续；给出 `sort` 时坐标按上条「行排序」。
  - 持仓：坐标 = (account_id, instrument_id, direction) 升序元组，下一页从该元组之后继续。`direction` 的实际排序序是**存储文本序**（`positions.direction` 为 TEXT 列）：`Short("-1") < Unknown("-128") < Net("0") < Long("1")`——注意它与枚举数值序（Unknown(-128) < Short(-1) < Net(0) < Long(1)）不同，`"-128"` 在字典序上大于 `"-1"`。游标比较与 `ORDER BY` 使用同一序，因此分页仍然无重复、无遗漏；读端不得假定 direction 的排序等于枚举数值序。
  - 资金（trading_accounts）：不适用 cursor——不分页，返回账户范围内的全部账户（next_cursor 恒 null，limit/cursor 被忽略），按 account_id 升序。缺省口径 = 全部**仪表盘账户范围**账户（§2.9.1；无记录也返回 `has_data:false` 占位行，§2.9.4）；指定 `date` 的历史直查只返回该日有记录的行，不生成占位行。
  - 转账流水：未给出 `sort` 时坐标 = (交易日内秒锚点, account_id, 稳定业务键) 降序；同锚点按 `account_id` 降序，再按平台内部派生、不对外返回的稳定业务键降序。坐标与排序的具体构成以 §2.9.20 为准；给出 `sort` 时按上条「行排序」。
- 同一记录在翻页过程中不得重复或遗漏（同一无并发写入的数据快照下）；翻页期间新写入的委托 / 成交在默认时间降序下只会出现在首页之前、不影响已取页面；给出 `sort` 时新写入按排序键位置分布（可能出现在后续页，也可能落在已越过的页），不承诺其可见性。
- 历史直查的两个辅助端点（交易日列表 / 历史账户列表，均无参数、不分页）见 §2.9.16。

#### 2.9.3 委托行与成交行

**枚举取值**（字符串，值 = 帧枚举的 PascalCase 名；解析方按精确集合匹配）：

| 字段 | 取值 |
|---|---|
| direction | Long / Short / Net / Unknown |
| position_effect | Auto / Open / Close / CloseToday / CloseYesterday / Unknown |
| price_type | Limit / Market / Stop / Fak / Fok / Rfq / Unknown |
| status | Submitting / NotTraded / PartTraded / AllTraded / Cancelled / Rejected / PartTradedCancelled / Unknown |

枚举列的行排序按上表列示顺序（定义序，`Unknown` 最后），见 §2.9.2。

`PartTradedCancelled` 是**终态**：已无未成交余量、不可撤、不冻结持仓。它不由柜台状态码映射产生
（柜台回报描述的是单笔柜台报单），只由 td 内部的父单聚合转移产出；**不属于** §2.9.5 的未成交口径
（`unfilled_orders` / `unfilled_volume` 的集合仍是 `Submitting` / `NotTraded` / `PartTraded`）。

`Unknown` 表示**收到了不认识的柜台取值**（网关没跟上柜台，或柜台给了坏数据），不是「尚未确定」：

- 未知值必须**原样显示为未知**，不得映射到其他取值，也不得在统计口径里被归入某个真实取值
  （否则前端会把读不懂的数据当成可信数据）。
- `Unknown` 只出现在回报方向（柜台 → 平台）。出账方向（平台 → 柜台）拒绝未知取值：
  网关在发单前本地拒单，不会把不认识的价格类型/开平标志/方向发给交易所。
- `Unknown` 的 `status` 不是终态，**不计入** §2.9.5 的 `unfilled_orders`；`Unknown` 的
  `direction` 不参与持仓多空轧差与净仓计算。

**委托行**：

```json
{
  "account_id": "00001",
  "date": "20260808",
  "order_id": 10231,
  "strategy_id": "stg_demo",
  "instrument_id": "rb2601",
  "exchange_id": "SHFE",
  "direction": "Long",
  "position_effect": "Open",
  "price_type": "Limit",
  "status": "PartTraded",
  "price": 3512.5,
  "volume": 2,
  "volume_traded": 1,
  "remark": "",
  "time": 32400,
  "avg_price": 3512.3,
  "price_decimals": 1,
  "avg_price_decimals": 3,
  "seq": 1842,
  "sort_key": "opaque-sort-key"
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| account_id | string | 账户标识 |
| date | string | 交易日 "YYYYMMDD"（= 信封 trading_day） |
| order_id | int | 平台委托单 ID（全局唯一） |
| strategy_id | string | 策略 ID；非策略单为保留值 /external、/manual、/sync（契约 td-order） |
| instrument_id | string | 合约代码 |
| exchange_id | string | 交易所 ID |
| direction | string | 买卖方向（上表） |
| position_effect | string | 开平仓（上表） |
| price_type | string | 价格类型（上表） |
| status | string | 委托状态（上表） |
| price | number | 委托价（double 全精度；市价单为 0） |
| volume | int | 委托数量 |
| volume_traded | int | 已成交数量 |
| remark | string | 委托备注；无则空串 |
| time | int | 报单时间：距午夜秒数 0–86399（真实时钟，不含交易日偏移；前端格式化为 HH:MM:SS，不做时区转换；排序坐标见 §2.9.6） |
| avg_price | number\|null | 成交均价（Σ价×量/Σ量，double 全精度）；无成交（volume_traded=0）时为 null |
| price_decimals | int | 委托价显示小数位（§2.9.6） |
| avg_price_decimals | int | 成交均价显示小数位（§2.9.6） |
| seq | int | 不透明版本号（§2.9.6）：合并用，不显示、不参与业务 |
| sort_key | string | 排序键（§2.9.6）：字符串降序 = 列表顺序 |

**成交行**：

```json
{
  "account_id": "00001",
  "date": "20260808",
  "trade_id": "00000000001",
  "order_id": 10231,
  "strategy_id": "stg_demo",
  "instrument_id": "rb2601",
  "exchange_id": "SHFE",
  "direction": "Long",
  "position_effect": "Open",
  "price": 3512.3,
  "volume": 1,
  "time": 32405,
  "price_decimals": 1,
  "seq": 1843,
  "sort_key": "opaque-sort-key"
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| account_id | string | 账户标识 |
| date | string | 交易日 "YYYYMMDD" |
| trade_id | string | 交易所成交 ID（仅交易所内唯一） |
| order_id | int | 关联委托单 ID |
| strategy_id | string | 策略 ID；保留值语义同委托行 |
| instrument_id | string | 合约代码 |
| exchange_id | string | 交易所 ID（与 trade_id 组合唯一） |
| direction | string | 买卖方向 |
| position_effect | string | 开平仓 |
| price | number | 成交价（double 全精度） |
| volume | int | 成交量 |
| time | int | 成交时间：距午夜秒数 0–86399（同上格式化为 HH:MM:SS） |
| price_decimals | int | 成交价显示小数位（§2.9.6） |
| seq | int | 不透明版本号（§2.9.6） |
| sort_key | string | 排序键（§2.9.6） |

#### 2.9.4 持仓行与资金行

**持仓行**（positions；volume=0 的行不返回）：

```json
{
  "account_id": "00001",
  "date": "20260808",
  "instrument_id": "rb2601",
  "exchange_id": "SHFE",
  "direction": "Long",
  "volume": 2,
  "frozen_volume": 0,
  "today_volume": 1,
  "yd_volume": 1,
  "price": 3512.35,
  "open_price": 3510.0,
  "price_decimals": 1,
  "seq": 1844
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| account_id | string | 账户标识 |
| date | string | 记录自身交易日 "YYYYMMDD"：缺省口径 = 该账户锚点日；指定 `date` 时 = 请求日（§2.9.2） |
| instrument_id | string | 合约代码 |
| exchange_id | string | 交易所 ID |
| direction | string | 持仓方向（Long / Short / Net / Unknown） |
| volume | int | 总持仓（含今仓与昨仓） |
| frozen_volume | int | 冻结量 |
| today_volume | int | 今仓 |
| yd_volume | int | 昨仓 |
| price | number | 持仓均价（逐日盯市成本价；double 全精度） |
| open_price | number | 开仓均价（实际未平仓开仓成本；double 全精度）；`OpenCost` 不可用或合约乘数缺失时为 0（未知，不伪造） |
| price_decimals | int | 持仓均价与开仓均价共用的显示小数位（§2.9.6） |
| seq | int | 不透明版本号（§2.9.6） |

**策略字段不进入本端点**：`GET /api/td/positions` 不返回策略净仓 / 持仓差值；仪表盘持仓表的「策略净仓」「持仓差值」来自 WS `system_alerts.positions`（契约 webui-ws §2.6 / §5 第 25 条）。`price` 与 `open_price` 的口径与计算规则见《帧契约：TD 数据同步》§3 与 [ADR 0092](../adr/0092-position-open-price-and-position-price.md)。

**资金行**（trading_accounts）：缺省口径下**仪表盘账户范围**内每个账户一行（§2.9.1，含未登录 / 网关进程未运行的账户），无资金记录的账户同样返回一行；**指定 `date` 的历史直查只返回该日有记录的行，不补占位行**。

```json
{
  "account_id": "00001",
  "date": "20260808",
  "has_data": true,
  "balance": 100000.0,
  "available": 85000.0,
  "frozen": 0.0,
  "commission": 12.5,
  "margin": 15000.0,
  "withdraw_quota": 80000.0,
  "deposit": 0.0,
  "withdraw": 0.0,
  "seq": 1850
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| account_id | string | 账户标识 |
| date | string\|null | 记录自身交易日 "YYYYMMDD"：缺省口径 = 该账户锚点日（无资金记录时 null）；指定 `date` 时 = 请求日 |
| has_data | bool | false = 该账户在锚点日（缺省口径）无资金记录（如已登记但尚未查询成功、或离线账户从未成功查询过）；此时余额类字段全为 null。**历史直查（指定 `date`）下不返回无记录账户，因此消费方只在缺省口径见到 false** |
| balance | number\|null | 权益 |
| available | number\|null | 可用资金 |
| frozen | number\|null | 冻结资金 |
| commission | number\|null | 手续费 |
| margin | number\|null | 保证金占用 |
| withdraw_quota | number\|null | 可取资金 |
| deposit | number\|null | 入金金额 |
| withdraw | number\|null | 出金金额 |
| seq | int\|null | 不透明版本号（§2.9.6）；无记录时 null |

> 无记录账户仍返回一行（has_data:false、date/seq 与全部资金字段为 null），使前端能按账户全集展示「无数据」而不是缺失该账户。**占位行只属于缺省实时口径**：指定 `date` 的历史直查不生成占位行（该日无记录 = items 不含该账户，§2.9.2）。

#### 2.9.5 统计

`GET /api/td/stats` 读取 dzweb 的统计计数器（不直查库、不接受 `accounts` 过滤）：

```json
{
  "available": true,
  "trading_day": "20260808",
  "online_accounts": ["00001"],
  "stats": {
    "total_orders": 1240,
    "total_volume": 2480,
    "unfilled_orders": 12,
    "unfilled_volume": 21
  }
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| total_orders | int | 当前交易日在线账户的全部委托笔数（**含撤单、废单**，与未过滤的委托列表总行数一致） |
| total_volume | int | 上述委托的 volume 之和 |
| unfilled_orders | int | status ∈ {Submitting, NotTraded, PartTraded} 的委托笔数 |
| unfilled_volume | int | 上述委托的 (volume − volume_traded) 之和 |

- 口径固定为**全部在线账户 + 当前交易日**：stats 不接受 `accounts` 过滤（4 个计数器是全局口径）；账户级统计后续另定。stats 不是列表：无 items / next_cursor 字段。
- 计数器由 dzweb 维护：**增量来源** = 转发 `ORDER_REPORT` 交易事件（仅在线账户）。**首见判据 = 每账户 `order_id` 单调水位**（记作 max_order_id，一个 int64）：`order_id > max_order_id` ⇒ 真新委托（计入 `total_orders` / `total_volume`，水位推进）；否则 ⇒ 见过的委托（状态迁移或成交均价刷新帧），只按活动（未成交）委托表调整未成交口径，不改 `total_orders` / `total_volume`。`order_id` 由共享内存全局计数器单调分配、重启按交易库 `MAX(order_id)+1` 播种（ADR 0041 / ADR 0050）；同一委托的后续帧复用同一 `order_id`，故见过的委托的帧永远 ≤ 水位。判据隐含「新委托首帧的到达顺序与取号顺序一致」这一常态前提：本地单在下单时取号、首帧在 td 收到柜台回报时产生，跨进程 / 外部单并发造成的极窄倒序窗口下低号新单会少计到下一次全量重算（已知边界，详见 ADR 0050）。**重算触发** = 启动 / 账户 Ready（**无条件**，td 崩溃重启后的重同步点）/ 在线集合变化（账户 Offline 下线）/ 日切，从交易库全量重算；**无周期对账**。重算同时取得每账户两条水位的初始值：`seq` 重放水位（四表 `MAX(seq)`，只由重算写入、增量永不推进，帧 `seq ≤ 水位` 跳过——登录「重推最后一条」用原 seq，靠这条避免重复计数）与 `order_id` 水位（orders 表 `MAX(order_id)`，由重算覆盖、增量在其上推进）。两条水位的初始值只能来自交易库：`seq` 水位只由重算写入；`order_id` 水位不能用内存最大值代替（否则 DB 快照没纳入的未落库委托在重算后会永久丢计）。REST 只读；无 WS 推送，前端按需轮询（契约 webui-ws §5）。
- total_orders 与未过滤委托列表口径一致（同一交易日、同一在线账户集合、含撤单/废单）；异步持久化窗口内计数器可能短暂领先已提交数据，持久化追上后一致（无周期对账，也不需要）。
- **成交均价刷新帧**：已终态（全成交 / 已撤 / 废单）的委托仍可能收到 `ORDER_REPORT`——每笔成交使该单成交均价变化时，td 会以新 `seq` 刷新委托行并推帧（《帧契约：TD 数据同步》§3）。该帧 `order_id` ≤ 水位，按「见过的委托」处理：不改 total、不改未成交口径（终态委托已离开活动表）。旧实现按「不在活动委托表 = 新委托」会把它多计 1 笔 +volume；`order_id` 水位判据从源头消除这次多计（ADR 0050）。不得据此把终态委托重新计入未成交。
- available：true = 计数器已就绪；false = 尚未完成首次成功重算（或重算持续失败），reason=not_ready。计数器就绪后即使交易库暂时不可读也不降级（内存计数器仍有效），与 §2.9.8 的库失败降级区分。
- trading_day / online_accounts 语义同列表信封（§2.9.2）。

#### 2.9.6 精度、排序键与 seq

- 所有价格字段统一带显示精度（ADR 0043 决策 2 的精度语义适用于全部价格展示；委托行另有成交均价精度）。
- **价格小数位（price_decimals）**：由合约 `instruments.price_tick` 推导——取最小整数 d ∈ [0, 8]，使 `price_tick × 10^d` 与最近整数之差 ≤ 1e-9（浮点安全，不做字符串猜测）。**该 `price_tick` 来自行情库（`market.db`）的 `instruments` 表，不来自交易库**（ADR 0073 决策 1/5）。查不到合约或 `price_tick ≤ 0` 时，用**该行价格**（委托价 / 成交价 / 持仓均价 / 开仓均价；持仓行两者共用同一 `price_decimals`）的最短十进制表示的小数位数兜底；仍无法确定时取 0。**持仓行兜底取价优先级**：`price`（持仓均价）非 0 时用 `price`，否则回退 `open_price`（开仓均价），两者都不可用时取 0。**行情库不可用（缺失 / 版本不符 / 打开失败 / 繁忙）时同样走兜底**——这只是精度降级，列表照常返回 `available:true`（§2.9.8）。
  - 例：`price_tick` = 0.5 → 1；0.01 → 2；1 → 0；0.00001 → 5。成交均价小数位例：0.5 → 3；0.01 → 4；1 → 2；0.00001 → 6（封顶）。
- **取价方式（两段式，不是 JOIN）**：先在交易库完成分页（不 JOIN），再对**当页出现的合约**（≤ 分页上限）批量查行情库的 `price_tick`。两库**各开一条独立的只读连接，不用 `ATTACH`**（ADR 0073 决策 3）：`ATTACH` 下未限定表名按 `main` 优先解析，交易库残留旧同名 `instruments` 时会静默读到旧值、不报错也不降级。
- **成交均价小数位（avg_price_decimals，仅委托行）**：`clamp(price_decimals + 2, 2, 6)`。dzweb **不做字符串舍入**，只回原始数值与精度整数；前端用 `toFixed(price_decimals / avg_price_decimals)` 格式化（契约 webui-ws §5）。
- **sort_key（仅委托 / 成交行）**：不透明字符串，满足三条性质：
  1. 同一查询作用域内（同一端点 + 同一 accounts + 同一日期口径——当前交易日或请求的 `date`），**未给出 `sort` 时** items 按 sort_key **字符串降序**排列（首项最大），即默认列表顺序；给出 `sort` 时行序由 `sort` / `dir` 决定（§2.9.2），`sort_key` 值本身不随 `sort` 改变；
  2. 同一记录在 REST 与 WS 事件中 sort_key 相同（前端据此把增量事件插入正确位置）；
  3. 前端只可做字符串比较，不得解析其结构、不得跨作用域比较。

  未给出 `sort` 的默认序排序坐标 = `((time + 21600) % 86400)` **降序**（18:00 锚点：夜盘归入所属交易日且与日盘排序一致），同一秒按业务唯一键**降序**（委托：order_id 按数值降序；成交：依次按 account_id、exchange_id、trade_id 的 UTF-8 字节序降序）。编码格式由实现决定（契约只约束比较语义）。
- **seq**：不透明版本号（账户级、四类共享、跨日累积，契约 td-data-sync §1）。同一业务键 seq 大者胜；业务键：委托 order_id；成交 (account_id, date, exchange_id, trade_id)；持仓 (account_id, instrument_id, direction)；资金 account_id。seq 不显示、不参与业务判断，排序一律用 sort_key / 服务端顺序。

#### 2.9.7 账户配置写

写端点把配置操作转发到目标交易网关（`TD_REQ_MODIFY_CONFIG`，契约 td-config §3）；dzweb 是账户唯一性的**权威校验点**（契约 td-config §5）。

**请求体**：

- POST：`{"gateway": "dztd_ctp", "account": { ... }}`——`gateway` 为目标交易网关进程名；`account` 为契约 td-config §2.2 的账户配置（`account_id` 必填 = 柜台真实投资者代码；`account_name` 选填 = 展示名；`enabled`/`risk_control_enabled`/`sync_instruments`/`ext` 按该节默认与语义；`ext` 由目标网关按接口类型校验）。**无币种字段**：平台不持有账户币种（[ADR 0065](../adr/0065-account-currency-not-platform-config.md)）。
- PUT：body 为契约 td-config §2.1 `UpdateAccount` 的 params 子集（字段级 merge，缺失字段保留旧值）；**不得包含 account_id**（出现即 400 bad request，路径是唯一来源）。允许空对象 `{}`。dzweb 转发前以路径值**注入** `params.account_id` 后写帧（`{}` → `{"op":"UpdateAccount","params":{"account_id":<路径>}}`）。改名（`account_name`）走这个端点；改名不要求账户 `Idle`（契约 td-config §2.1 状态保护只作用于连接参数）。
- DELETE：无 body（忽略请求体）；dzweb 写 `{"op":"RemoveAccount","params":{"account_id":<路径>}}`。

**预检**（失败时不写帧）：

1. admin 角色；否则 403 `{"error":"admin required","code":"admin_required"}`。
2. 目标网关（POST 来自 body 的 `gateway`；PUT/DELETE 来自注册表解析结果）必须是已注册的交易网关进程（进程配置中的 `dztd_*`）；否则 400 `{"error":"invalid gateway","code":"invalid_gateway"}`。
3. 目标网关当前必须为 Running（`process_status`，契约 process）；否则 409 `{"error":"td gateway not running","code":"gateway_not_running"}`。
4. **通用层字段校验**（POST 与 PUT 都做，规则真相源：契约 td-config §2.2 / §7）：
   - `account_id` 非空、≤ 31 字节（`dztrader::AccountId` 容量）、ASCII 可见字符 `0x21`–`0x7E`（禁空格 / 禁 `:` / 禁 `/` / 禁 `\` / 禁 `.` / 禁控制字符；后三者因 td 网关以它作 CTP 流文件目录名，ADR 0057）、**不得等于任何已注册进程名**（`dztraderd`/`dzweb`/`dzsysmon`/`dzmd_*`/`dztd_*`/`stg.*`）——否则 400 `{"error":"invalid account id","code":"invalid_account_id"}`。
   - `account_name`（提供且非空时）：`trim` 后 ≤ 64 字节 UTF-8、无控制字符；否则 400 `{"error":"invalid account name","code":"invalid_account_name"}`。
5. POST 唯一性：`account_id` 已在账户注册表中（**任何**网关，含已禁用/离线账户）→ 409 `{"error":"account already exists","code":"account_exists"}`。`account_name` 与任何已登记账户的 `account_id` 或 `account_name` 冲突（**展平判定**；留空的名字按 `account_id` 参与判定，NFC 规范化后字节比较）→ 409 `{"error":"account name already exists","code":"account_name_exists"}`。
6. PUT / DELETE：`account_id` 由账户注册表解析网关（`account_id → gateway`）；注册表无该账户 → 404 `{"error":"account not found","code":"account_not_found"}`。PUT 改名的 `account_name` 唯一性同第 5 条（排除自身）。
7. 其余字段（含 `ext`）dzweb 不校验，透传给目标网关；业务校验失败由目标网关走四件套（契约 td-config §2、总则 §8）。**CTP 特有的是 `account_id` ≤ 12 字节（`InvestorID` 容量）：dzweb 不解析 `ext` 因此不查这一条，超限由网关报**（走 `NOTIFY_UI` 错误通知，不是 REST 错误码；默认只进消息中心）——这是分层的固有结果，不是遗漏。

**预检顺序的端点差异**：POST 严格按 1→2→3→4→5（`gateway` 来自 body，可先行判定）。PUT / DELETE 的 `gateway` **只能从注册表解析**，因此顺序是 1→6→2→3→4（admin → 注册表解析 404 → `dztd_*` 校验 400 → Running 409 → 字段与唯一性校验）；PUT 的字段校验（4）在 6 之后（需先定位账户才能排除自身）、DELETE 无字段校验。契约 §2.9.7 的编号是语义清单，不是 PUT/DELETE 的机械执行序。

**响应**：200 `{"ok":true}`——仅表示已写入事件通道，**不代表业务已生效**（与 §1 设置类请求语义一致）。生效/失败以 `RTN_TD_CONFIG`（契约 td-config §4）为准：成功推新值，失败推回滚旧值并经 `NOTIFY_UI` 错误通知（默认只进消息中心）；前端 pending 以该回报清除（WS 映射见契约 webui-ws §2.2）。

**写通道不可用**：dzweb 的事件通道 writer 未就绪或写帧失败时回 503 `{"error":"shm writer not available"}` / `{"error":"shm write failed"}`（**不带 `code`**）。这是"请求未被受理"的基础设施失败，不属于上面 6 条预检的 `code` 族——前端按通用失败处理（不得展示为预检失败或业务校验失败），pending 不设（没有帧会被写出，等不到 `RTN_TD_CONFIG`）。

**可观察效果**：配置回报到达后，dzweb 按网关整组 reconcile 账户注册表（契约 td-config §5）；账户集合增减时广播 `data_changed{scope:"td"}`（契约 webui-ws §2.3），持仓/资金列表随之重拉。

**约束**：

- 删除账户不删除交易数据（ADR 0045）；离线账户的持仓/资金不出现在实时列表（§2.9.1），历史数据仍保留在交易库中（ADR 0079 决策 1/2/5）。
- 手工修改配置文件可绕过平台校验，属用户自担风险（契约 td-config §5）。
- 持久化由目标网关负责（契约 td-config §6）。

#### 2.9.8 降级

读端点有两类降级，**故障域与后果都不同，原因码是两套、不复用**（ADR 0073 决策 7）：

**一、交易库不可用 → 功能降级**（本节原有语义不变）

- 读端点读交易库失败时统一回 **200** `{"available":false,"reason":<code>}`：响应只有 available 与 reason 两个键，不含 items / next_cursor / trading_day / online_accounts。
- reason 取值：not_found（库文件不存在/尚未建库）、schema_mismatch（库版本不符）、open_failed（打开失败，含只读 / 无法打开）、busy（200ms 内未取得读锁）、query_failed（查询执行失败）。
- 不使用 5xx、不阻塞 dzweb 单 IO 线程（ADR 0043）；前端按退避重试并展示统一降级提示（契约 webui-ws §5）。
- 转账流水端点（§2.9.20）同属本类功能降级（同五码）；不读行情库、无 `market_reason`。
- 写端点不经交易库读取，不因交易库降级而失败；stats 的降级条件（计数器未就绪，reason=not_ready）见 §2.9.5，不适用本节。

**二、行情库不可用 → 精度降级**（ADR 0073 决策 7）

- **不是功能降级**：委托 / 成交 / 持仓列表**照常返回 `available:true` 与完整 items**（数据在交易库，完好），只有 `price_decimals` / `avg_price_decimals` 按 §2.9.6 的价格兜底。
- 可用响应信封**新增可选字段 `market_reason`**，只在行情库不可用时出现，取值独立于上面的 `reason`：`not_found`（库文件不存在）、`schema_mismatch`（库版本不符）、`open_failed`（打开失败，含只读 / 无法打开）、`busy`（200ms 内未取得读锁）。**没有 `query_failed`**——行情库查询失败只让精度走兜底，不构成「行情库不可用」（合约表缺行、缺表按查不到处理）。
- **为什么不复用 `reason`**：它的 description 就是「交易库读端点降级原因」，塞入行情库的值会让一个枚举承载两个库的语义，运维无法判断该修哪个库。
- 哪些端点带该字段：`GET /api/td/orders`、`GET /api/td/trades`、`GET /api/td/positions`（三者都要取 `price_tick`）；资金端点与转账流水端点无价格精度依赖，不出现该字段。stats 也不出现。
- `market_reason` 与 `reason` **不同时出现**：前者只在 `available:true` 的信封上，后者只在 `available:false` 的降级体上。
- 前端据 `market_reason` 显示**轻提示**（不整页报错、不清空列表、不进入退避重试），文案与交互见契约 webui-ws §5 第 13 条。

#### 2.9.9 账户注册表读

`GET /api/td/accounts`——账户配置页的**唯一账户列表来源**（任意已认证用户；不是 admin 专属，与读端点权限一致）。

**为什么需要这个端点**：账户配置页要展示"跨网关"的账户全集并做唯一性预检（同一 `account_id` 不得属于两个网关，契约 td-config §5）。单网关的配置镜像（WS `td_rtn_config`）只有该网关自己的账户，拼不出全集；注册表是 dzweb 侧的权威投影（契约 td-config §5），必须能读。

**同时是本端点的另一个职责**：它是**账户显示名的服务端权威来源**（契约 td-config §8、ADR 0056）——`account_name` 不进四类交易推送帧、不进交易库。前端解析层的取值与回落规则见契约 webui-ws §5 第 16 条（本端点 + `td_rtn_config` 配置镜像，配置镜像整值覆盖注册表）；改名经配置帧到达即全站生效，无需等本端点重拉。

**响应**：200

```json
{
  "available": true,
  "accounts": [
    { "account_id": "00001", "account_name": "我的主账户", "gateway": "dztd_ctp", "enabled": true },
    { "account_id": "00002", "account_name": "", "gateway": "dztd_ctp_2", "enabled": false }
  ]
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| available | bool | true = 注册表可用；false = 降级（此时响应只有 available 与 reason） |
| accounts | array\<object\> | 账户注册表条目，按 `account_id` 升序；空数组 = 无已知账户 |
| accounts[].account_id | string | 账户 ID（柜台真实投资者代码，全局唯一） |
| accounts[].account_name | string | 展示名；**空串 = 未设置**，前端回落 `account_id`（不在服务端规范化） |
| accounts[].gateway | string | 拥有该账户的交易网关进程名（`dztd_*`）；是**当前已知**归属，配置帧到达后被 reconcile 覆盖 |
| accounts[].enabled | bool | 该账户当前是否启用。来自最近一次配置帧的通用层 `enabled`；注册表本身不持久化该字段（见下） |

**降级**（`available:false`）：只在注册表**尚不可用**时出现——注册表是纯内存投影 + `platform.db` 尽力持久化（契约 td-config §5），没有"读库失败"的单独 reason。reason 取值：

- `no_gateway_snapshot`：dzweb 启动后尚未收到任何 `TD_RTN_CONFIG`，且 `platform.db` 恢复加载也未提供条目——此时"无账户"是不可信的（与"确实没有账户"不可区分），必须降级而不是回空数组。

**约束**：

- 注册表是**投影**，真相源是各 td 网关配置文件（契约 td-config §6）；本端点不写任何东西。
- `available:false` 时前端**不得**把账户列表当作空（否则用户会以为账户被删了）——展示降级提示。
- `enabled` 的语义边界：注册表持久化在 `platform.db` 的是 `account_id → gateway` 与 `account_name`，**不含** `enabled`。dzweb 重启后从 `platform.db` 恢复的条目 `enabled` 未知 → 回 `true`（不把账户误标为禁用）；随后该网关的配置帧到达即 reconcile 出真实值。这是**已知降级**（重启窗口内禁用账户会被显示为启用），比"把启用账户显示成禁用"危害小。
- `account_name` 的语义边界：`platform.db` 恢复的旧行该列为空串（加列迁移），前端回落 `account_id`；配置帧到达即 reconcile 出真值。`account_name` **纯展示**——本端点任何字段缺失或非法都不得让调用方失败，调用方一律能用 `account_id` 兜底。
- 该端点**不**触发帧、**不**读交易库，因此不受 §2.9.8 交易库降级影响。

#### 2.9.10 账户会话控制（登录 / 登出）

写端点，把会话控制动作转发到目标交易网关（`TD_CONNECT` / `TD_DISCONNECT`，契约 td-connection）。动作名为「登录 / 登出」（ADR 0051）；帧名 CONNECT/DISCONNECT 是传输层命令，两者一一对应。

| 方法/路径 | 语义 | 帧/生效信号 |
|---|---|---|
| POST `/api/td/accounts/{account_id}/login` | 登录交易账户（admin）：建立该账户会话并重走完整登录链 | → `TD_CONNECT`（`instance_id` = 网关名，payload `{"account_id":…}`）；生效信号 = `progress`（契约 progress）与 `td_rtn_status`（契约 td-status） |
| POST `/api/td/accounts/{account_id}/logout` | 登出交易账户（admin）：结束会话；任意非未登录状态可发（= 强制中断） | → `TD_DISCONNECT`；生效信号同上 |

**预检**（失败时不写帧）：

1. admin 角色；否则 403 `{"error":"admin required","code":"admin_required"}`。
2. `account_id` 由账户注册表解析网关（§2.9.9）；注册表无该账户 → 404 `{"error":"account not found","code":"account_not_found"}`；注册表降级（`available:false`，无法解析归属）→ 503 `{"error":"account registry unavailable"}`（不带 `code`，前端按通用失败处理，不设 pending）。
3. 目标网关必须是已注册的 `dztd_*` 进程且当前 Running（`process_status` 镜像，契约 process）；否则 409 `{"error":"td gateway not running","code":"gateway_not_running"}`。
4. 写通道不可用：503 `{"error":"shm writer not available"}` / `{"error":"shm write failed"}`（不带 `code`，同 §2.9.7）。

**响应**：200 `{"ok":true}`——仅表示已写入事件通道，**不代表业务已生效**；成败以该账户的 `progress` / `td_rtn_status` 为准。业务拒绝（账户不在该网关配置 / 已禁用 / 无可用前置 / 当前状态不接受连接）由目标网关经 `NOTIFY_UI` 错误级通知表达（默认只进消息中心），无 RTN（契约 td-connection）。

**约束**：

- 按钮可用性与 pending 清除规则由契约 td-connection「前端义务」定义（登录仅完全未登录可用；登出任意非未登录态可用；ADR 0051）。
- 登录失败**不在同一次登录链内自动重试**（#406）：状态停在失败阶段，恢复路径 = 先登出、再登录（ADR 0051）；#791 起该两段式恢复由自动登录排程在**下一个登录时刻**自动执行（契约 auto-login「运行时排程语义」、契约 td-connection「登录失败自动恢复」）——排程每天多个登录时刻本身就是重试节奏，不做周期性定时重试、不做失败计数器。
- **柜台锁号例外**（#791）：柜台以锁号错误码拒绝（连续登录失败次数超限 / IP 被禁止登入 / 认证失败次数过多 IP 进入认证禁止列表，`ErrorID` = 75 / 143 / 4060）时，网关置进程级标记并**停止自动登录与自动恢复**（已在进行中的登录链不打断），同时推一条 ERROR 级 `NOTIFY_UI` 说明需人工处理；标记跨会话保持，只在登录成功后清除（契约 td-connection「柜台锁号停止重试」）。
- 登出不发送柜台登出请求，直接释放 API（契约 td-connection）；登出后账户回到 `Idle`，自动登录排程可在下一个 `login_time` 重新登录。
- 本端点不改变账户配置、不读交易库，不受 §2.9.8 降级影响。

#### 2.9.11 资金刷新

写端点，请求交易网关对账户做一次 CTP 资金查询（`dztrader::FRAME_TD_REFRESH_REQ`，契约 td-refresh）。与 §2.9.10 同属「写帧 + 生效信号」的 fire-and-forget 形态：响应只表示已写入事件通道。两个入口：单账户（路径参数）与**全部在线账户**（无路径参数，离线账户跳过、不报错）。

| 方法/路径 | 语义 | 帧/生效信号 |
|---|---|---|
| POST `/api/td/trading_accounts/{account_id}/refresh` | 手动刷新单个账户资金快照（**任意已认证用户**，非 admin） | → `TD_REFRESH_REQ`（payload `{"account_id":…}`）；生效信号 = WS `td_trading_account`（同账户 `seq` 前进，契约 webui-ws §2.5） |
| POST `/api/td/trading_accounts/refresh_all` | 手动刷新**全部在线账户**的资金快照（**任意已认证用户**，非 admin；离线账户跳过、不报错） | 每个在线账户各写一帧 `TD_REFRESH_REQ`（payload `{"account_id":…}`）；生效信号 = 各账户各自的 WS `td_trading_account` |

**预检**（失败时不写帧）：

单账户入口（`{account_id}`）：

1. 已认证用户；未认证按全局规则 401。**不需要 admin**——只读语义的按需刷新，与资金读端点权限一致。
2. `account_id` 由账户注册表解析网关（§2.9.9）；注册表无该账户 → 404 `{"error":"account not found","code":"account_not_found"}`；注册表降级（`available:false`）→ 503 `{"error":"account registry unavailable"}`。
3. 目标网关必须是已注册的 `dztd_*` 进程且当前 Running（`process_status` 镜像，契约 process）；否则 409 `{"error":"td gateway not running","code":"gateway_not_running"}`。
4. 账户必须在线（`ACCOUNT_STATUS` Ready，dzweb 在线集合）；离线账户无会话可查询 → 409 `{"error":"account offline","code":"account_offline"}`。前端不得对离线账户发起刷新（契约 webui-ws §5 第 15 条）。
5. 写通道不可用：503 `{"error":"shm writer not available"}` / `{"error":"shm write failed"}`（不带 `code`，同 §2.9.7）。

全部账户入口（`refresh_all`）：

1. 已认证用户；未认证按全局规则 401。**不需要 admin**——与单账户刷新同一权限。
2. 无路径/请求体参数。写帧对象 = dzweb 在线（`Ready`）账户集合（§2.9.1），因此**不做**账户注册表解析与网关 Running 预检（在线即代表网关会话存在）；离线账户不写帧、不报错，不因「存在离线账户」而失败。
3. 写通道不可用：503 `{"error":"shm writer not available"}`；在线集合非空但**全部**写帧失败 → 503 `{"error":"shm write failed"}`（均不带 `code`，同单账户入口）。

**响应**：

- 单账户：200 `{"ok":true}`。
- 全部账户：200 `{"ok":true,"requested":N,"skipped":M}`——`requested` = 成功写帧的在线账户数，`skipped` = 已配置（账户注册表，§2.9.9）但当前不在线的账户数（注册表不可用时为 0，不猜测）；在线集合为空 → 200 且 `requested:0`。**部分**写帧失败时在线账户仍照常写其余帧，响应另带 `failed`（在线账户中写帧失败的个数）并对每个失败账户记 WARN 日志，仍为 200（部分生效）。
- 两者均仅表示已写入事件通道；实际查询受 td 账户查询通道合并 / 限速（契约 td-data-sync §4.1），不保证立即发出。

**约束**：

- 不返回新鲜资金数据、不等待查询完成（避免 REST 长挂）；前端 pending 清除 = 同账户资金事件新 `seq` 到达，超时兜底 3s（契约 webui-ws §5）。
- dzweb 写帧时生成 `request_id`（当前固定 0 = 不追踪，仅日志预留字段）。
- 查询失败不产生 RTN：td 记日志 + 限频 ERROR 通知；UI 侧展示超时提示「刷新超时，稍后自动更新」。
- 两端点不改变账户配置、不读交易库、不受 §2.9.8 降级影响；重复点击 / 多客户端并发在 td 侧按最小间隔合并，不放大查询次数。
- 单账户入口是否可点由账户在线状态决定（前端义务，契约 webui-ws §5）。**仪表盘资金面板**标题行提供「刷新全部在线账户」按钮：对仪表盘账户范围内在线（`Ready`）且可刷新账户逐个调用单账户刷新端点，每账户独立 pending 与 3 秒超时语义、离线账户跳过、无可刷新账户时禁用并给 title、任一账户 pending 时按钮显示等待态且避免重复触发（契约 webui-ws §5 第 15 条）。
- `refresh_all` 批量入口**只在交易数据页资金 tab** 提供，且**仅当所选交易日 = 当前交易日**时可用，看历史日期时置灰并给 title 说明。批量入口同为 fire-and-forget：前端**不聚合 pending、不自动重拉**，点击后提示「已请求 N 个在线账户刷新资金，M 个离线已跳过」，由用户自行等待数秒后重新查询。

#### 2.9.12 手工下单

写端点，把一笔**运维态手工单**（契约 td-order 的 `dztrader::FRAME_TD_ORDER_REQ`）写入事件通道，由目标交易网关按 payload `account_id` 归属自取并发往柜台。与 §2.9.10/§2.9.11 同属「写帧 + 异步生效」形态：响应只表示已写入事件通道，**不等待柜台结果**。

| 方法/路径 | 语义 | 帧/生效信号 |
|---|---|---|
| POST `/api/td/orders` | 手工下单（admin），返回平台分配的 `order_id` | → `TD_ORDER_REQ`（basic 帧，payload `dztrader::OrderReq`，契约 td-order）；生效信号 = WS `td_order_report`（同 `order_id`，契约 webui-ws §2.5），pending 清除见 webui-ws §5 第 17 条 |

**请求体**（JSON object，字段缺失/类型不符/取值不在枚举集合 → 400 `{"error":"bad request"}`，不带 `code`）：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| account_id | string | 是 | 目标账户，非空且 ≤ 31 字节（`dztrader::AccountId` 容量 − 1）；由账户注册表解析网关（§2.9.9） |
| instrument_id | string | 是 | 合约代码，非空且 ≤ 87 字节（`dztrader::InstrumentId` 容量 − 1）；按平台 `instrument_id` 身份规则（契约 instrument §5）：国内期货所不加后缀、其余为 `<原生代码>.<交易所id>`。柜台原生代码 CTP 上限 80 字节；注册表内非国内期货所的后缀使加后缀形态落 ≤85 字节（80 + `.` + 交易所 id ≤4），87 字节上限保持；超过 87 的 ID 在 td 写端即被拒行（不截断），不会进库（复核结论随 #626）。合法性由柜台裁决，见「约束」 |
| direction | string | 是 | `Long` / `Short`（§2.9.3 枚举名前两个；`Net` / `Unknown` 不是合法出账方向） |
| position_effect | string | 是 | `Open` / `Close` / `CloseToday` / `CloseYesterday`（**本端点不接受** `Auto` / `Unknown`）：运维态手工单 v1 只出显式开平（ADR 0066）。**AUTO 在 td 网关侧已支持**——策略经 `TD_ORDER_REQ` 帧发 `Auto` 时由 td 按 AUTO 顺序表解析；**AUTO 特有**的本地拒单条件是合约被 fail-closed 覆盖（组合/套利、期权、TAS、未识别产品类型）或顺序表配置非法，未就绪 / 未知合约 / 未识别枚举 / 规划失败等**通用**本地拒单条件见同节「拒单的两条路径」（解析规则与代价见契约 td-order「AUTO 开平解析与父单拆单」、ADR 0069）；本端点不开放它属端点范围，不是 td 能力缺失 |
| price | number | 是 | 委托价（限价单），有限数字。不做 tick / 涨跌停校验，由柜台裁决 |
| volume | number | 是 | 手数，正整数（≤ `dztrader::Volume` 上限） |
| strategy_id | string | 否 | 策略标识 = 订单**归属**。**缺省**（字段缺失）→ 保留值 `/manual`（`dztrader::platform::STRATEGY_ID_MANUAL`）；**显式空串** → 保留值 `/external`（`dztrader::platform::STRATEGY_ID_EXTERNAL`），仅作历史透传（#787 之前落库、无归属字段的历史行与历史 `/external` 行的改价重报原样透传原归属；#786/#801：服务端不得把空串回落成手工单，下单板空值归一为 `/manual`）。手输非空值：只允许 `/manual` 作为保留值，拒绝 `/external`、`/sync` 及其他任何 `/` 开头值；非保留值须通过策略 ID 命名规则；按 ASCII 小写匹配已注册策略并规范化为注册表规范 ID，未匹配但合法则原样归属；非法 → 400 `invalid_strategy_id`。改价重报历史 `/external` 行以显式空串携带（服务端归一为 `/external`），不发送字面 `/external`（见 §4 改价、契约 webui-ws §5 第 19 条）。完整规则见下「`strategy_id` 规则」（ADR 0100） |

字段超长**一律 400，不静默截断**（截断会静默改掉订单归属或合约，属于把错误数据当正确数据）。

**`strategy_id` 规则**（ADR 0100；#1309 已落地；前后端同规则、后端权威）：

- **缺省 / 显式空串**：字段缺失 → `/manual`；显式空串 → `/external`（历史透传：历史空归属行与历史 `/external` 行的改价重报以显式空串携带、归一为 `/external`，不来自下单板；下单板空值归一为 `/manual`）。历史 `/external`、`/sync` 等行展示与导出原样保留，不提供历史策略候选；`/sync` 目前无生产者（契约 td-order），其历史行不具该透传通道，重报按手输规则拒绝（400 `invalid_strategy_id`，不改写归属）。
- **保留值与合法性**：手输值只允许 `/manual` 作为保留值，拒绝 `/external`、`/sync` 及其他任何 `/` 开头值。非保留值必须通过策略 ID 命名规则（与注册同源，唯一真相源为契约 process `dztrader::FRAME_REQUEST_STRATEGY_REGISTER` 与契约 strategy §身份边界）：1–63 字节（`dztrader::StrategyId` 容量 − 1）；仅 ASCII 字母 / 数字 / `_` / `-` / `.`；`.` 为分段符，每段以字母或数字开头和结尾、中间可含 `[A-Za-z0-9_-]`；禁止 `.` 开头 / 结尾与连续 `..`；第一段不得是 Windows 设备名（`con`/`prn`/`aux`/`nul`/`com1`–`com9`/`lpt1`–`lpt9`）；不得等于或命中系统保留进程名 / 前缀（`dztraderd`/`dzweb`/`dzsysmon`/`dzmd_`/`dztd_`，单一平台登记表，`stg.` 开头按普通合法策略 ID 处理）。
- **大小写匹配与规范化**：非保留输入先按 ASCII 小写（仅 A–Z 折叠）在已注册策略集合中查找；命中唯一策略则以注册表规范 ID 写入订单请求 / 帧 / 落库 / 回报（如输入 Demo_0、注册表为 demo_0 → 落为 demo_0）；未命中且语法合法则允许原样作为归属（下单板即时提示「未匹配到已注册策略，将按原样归属」，§4）；不得因大小写命中而接受非法字符。
- **错误**：`strategy_id` 非 string 属请求体形状错误（400 `bad request` 不带 `code`）；类型正确但值非法（保留值 / 非法字符或结构 / 超长 / Windows 设备名 / 系统保留名或前缀）→ 400 `{"error":"invalid strategy id","code":"invalid_strategy_id"}`（预检校验，不写帧）；与 `POST /api/strategies` 的 `invalid_strategy_id` 同码同规则（§2.14 错误表）。
- **身份分层不变**：已注册策略全局唯一性查重继续按 ASCII 小写不敏感；运行态查询、帧 `instance_id`、SDK 回报过滤继续精确字节比较；历史行不回改，不追溯修改历史订单归属。

`price_type` **不接受客户端指定**：本端点只发限价单（`dztrader::PriceType::Limit`）。市价单不在运维态手工单范围内（ADR 0066），需要时另立端点。

**预检**（失败时不写帧）：

1. admin 角色；否则 403 `{"error":"admin required","code":"admin_required"}`。
2. 请求体形状与字段校验（见上表）：字段缺失 / 类型不符 / 取值不在枚举集合 / 数值非法等请求形状错误 → 400 `{"error":"bad request"}`（不带 `code`——与 §2.9.7 的字段级 `code` 不同，本端点的形状校验是「请求无法解释」）；`strategy_id` 语义非法（保留值 / 命名规则 / 长度，见「`strategy_id` 规则」）→ 400 `{"error":"invalid strategy id","code":"invalid_strategy_id"}`。
3. **装配前置**：dzweb 的在线账户集合来源（`TdDomainService`）未装配 → 503 `{"error":"td domain unavailable"}`（不带 `code`，装配故障不由客户端修正）。
4. **账户在线守卫**（与 §2.9.11 同一实现，唯一真相源 `td_session_guard.h`）：
   - `account_id` 由账户注册表解析网关；注册表降级（`available:false`）→ 503 `{"error":"account registry unavailable"}`；注册表无该账户 → 404 `{"error":"account not found","code":"account_not_found"}`。
   - 目标网关必须是已注册的 `dztd_*` 进程且当前 Running；否则 409 `{"error":"td gateway not running","code":"gateway_not_running"}`。
   - 账户必须在线（`ACCOUNT_STATUS` Ready）；否则 409 `{"error":"account offline","code":"account_offline"}`。
   - 写通道不可用：503 `{"error":"shm writer not available"}`（不带 `code`）。
5. **委托编号分配**：`order_id` 由跨进程共享计数器（`OrderIdMeta`，`CHANNEL_NAME_ORDER_ID`）分配；master 启动时已按交易库 `MAX(order_id)+1` 播种（ADR 0041 §6）。dzweb **只打开并 `generate()`**，不自建计数器、不降级到本地分配——计数器不可用即视同写通道不可用：503 `{"error":"shm writer not available"}`（**不写帧**，见「响应」）。
6. 写帧失败：503 `{"error":"shm write failed"}`（不带 `code`，同 §2.9.7）。

**响应**：200 `{"ok":true,"order_id":<平台分配的委托编号>}`——`order_id` 是该笔委托的平台身份，前端据此把随后到达的 `td_order_report` 与本次提交关联。响应**只表示已写入事件通道**，不代表柜台已接受：接受/拒绝都经 WS `td_order_report` 异步到达（`status=Rejected`，原因在 `remark`）。

**拒单的两条路径**（契约 notify-ui；ADR 0093 / ADR 0098；账户阶段门 #1225 保持不变）：

- **柜台 / 交易所拒单**（`on_rsp_order_insert` / `on_err_rtn_order_insert`，只要 `ErrorID != 0`，如「平今仓位不足」）→ **账户处于 `Ready` 时**写 `NOTIFY_UI`（`WARNING`、`popup=true`：消息中心 + 常驻 toast；既有链路，契约 notify-ui / ADR 0093）；登录链未 `Ready` 期间（含断线重连重放）不产生 `NOTIFY_UI`，只留日志与委托回报处理（契约 notify-ui 账户阶段门 / ADR 0093 Amend #1226 / Amend #1225）。定位成功时沿用既有 `ORDER_REPORT`（`status=Rejected`，原因在 `remark`）。通知正文为纯 prose、以 `下单被拒：` 开头，含账户展示名（缺失回落账户 ID）、可得的合约与订单引用、`错误码 {ErrorID}：{ErrorMsg 原文}`（不做错误码分类 / 翻译）。定位不到本地委托（含 `OrderRef` 唯一匹配失败）或 `input_order` 缺失时在 `Ready` 后**仍发通知**但不写委托行；未 `Ready` 时零通知且同样不造委托行；`rsp_info` 缺失或 `ErrorID == 0` 静默；内部告警（如 `order_ref not found`、`no input_order`）只写日志。
- **网关本地拒单**（`place_order` 出账前校验：不支持的枚举、未就绪、未知合约、暂停交易、字段不支持、风控、AUTO 顺序表非法或合约被 fail-closed 覆盖、规划 / 映射失败、无会话等）→ 至少产生一条 `NOTIFY_UI`（ADR 0098 决策 3；#1310 实现），带可得定位字段（账户展示名 / 账户 ID、合约、订单引用 / 订单编号、错误码 / 原因）；`ReqOrderInsert` 返回非 0（整笔与部分 leg）、部分 leg 发送 / 映射失败、风控拦截（接线既有 `TD_RISK_REJECT` 或统一出口，一条不重复）同属补齐范围。本地输入 / 状态校验类默认 `popup=false` 只进消息中心；最终没发出 / 被拒或发送失败类可按 notify-ui popup 原则 `popup=true`。定位不到本地委托时**不伪造 `ORDER_REPORT` 委托行、不伪造订单**。`ORDER_REPORT` 仍是数据面：能定位时照旧推 `ORDER_REPORT`（`status=Rejected`，原因在 `remark`）。
- **撤单被拒**（`on_rsp_order_action` / `on_err_rtn_order_action`，`ErrorID != 0`）→ 账户 `Ready` 时保持既有 `popup=false`，只进消息中心、不弹 toast（见 §2.9.13）；未 `Ready` 时只留日志、不产生通知（ADR 0093 Amend #1226）。
- **前端不从回报派生 toast**：`ORDER_REPORT` 是数据面，只更新委托状态与关闭下单板等待态；前端不得由 `ORDER_REPORT(Rejected)` 的 `remark` 派生「委托被拒」本地 toast，也不得从 `remark` 现拼提示（ADR 0098 决策 1）。`dztrader::OrderReport` 没有 `error_id` 字段（td 侧的 `error_id` 只落交易库 `orders.ext`，不在行 schema 里），前端仍不标注「柜台拒绝 / 网关拒绝」；拒单的数据事实以委托行 `status=Rejected` + `remark` 为准，用户可见失败提示来自 `NOTIFY_UI`。非 `Ready` 期间被抑制的拒单仍可能推委托行而无通知，因此不得用「消息中心没有通知」推断无拒单。

**约束**：

- **不等待柜台结果、不查库、不返回新鲜委托行**（避免 REST 长挂）。委托出现在委托列表（§2.9.3）的时机 = 回报落库后，即前端下次拉基线或 WS 增量到达时。
- **不做 tick / 最小手数 / 涨跌停校验**（v1 明确不做，ADR 0066）：价格不在最小变动价位上由柜台裁决，账户 `Ready` 后收到的柜台拒单进消息中心并弹常驻 toast（未 `Ready` 期间只留日志）；郑商所对价格按 tick 静默截取是已知限制。
- **价格的服务端口径是「有限数字」，下单板（`#554`）在提交前额外要求 `price > 0` 且为十进制手输**：这是**客户端保持更严**的防呆（0/负价这类请求没有任何合法的限价单语义，柜台必然拒），不是协议差异——服务端校验不因此收紧，其它客户端按本节的「有限数字」口径仍合法。前端也不做 tick / 涨跌停校验（同上一条）。
- **未知合约**由 td 网关在发单前本地拒单（`status=Rejected`，`remark` 含「未知合约」）——那是网关侧的业务拒单，不是平台预检失败；属本地输入 / 状态校验类，默认 `popup=false` 只进消息中心、不弹 toast（#1310 补齐；契约 notify-ui / ADR 0098，见「拒单的两条路径」）。
- **策略标识表达归属，不表达来源**：以某个运行中策略的策略 ID 下单时，该策略进程会收到这笔它没下的 `ORDER_REPORT`（SDK 按 `strategy_id` 精确匹配投递）。BarStrategy v1 忽略全部回报；自定义策略若把 `order_report` 当「我的单确认」处理会误判——已知限制，记录于 ADR 0066。
- **不写 `SET_LOGICAL_POSITION`、不调用任何策略接口**：手工单是真实柜台单，只改变账户实际持仓，不推进策略虚拟台账。
- 本端点是**唯一**的手工报单入口；dzweb 是 `TD_ORDER_REQ` 的第二个合法发送方（此前只有策略进程），见契约 td-order。
- 与 §2.9.8 降级无关（不读交易库）；重复提交产生两笔独立委托（平台不做幂等去重——`order_id` 每次新分配）。

#### 2.9.13 手工撤单

写端点，把一笔**运维态手工撤单**（契约 td-order 的 `dztrader::FRAME_TD_ORDER_CANCEL_REQ`）写入事件通道，由目标交易网关按 payload `account_id` 归属自取并发往柜台。与 §2.9.11/§2.9.12 同属「写帧 + 异步生效」形态：响应只表示已写入事件通道，**不等待柜台结果**。

| 方法/路径 | 语义 | 帧/生效信号 |
|---|---|---|
| POST `/api/td/orders/{order_id}/cancel` | 手工撤单（admin）。路径 `order_id` = **既有**平台委托编号（不分配新编号） | → `TD_ORDER_CANCEL_REQ`（basic 帧，payload `dztrader::OrderCancelReq`，契约 td-order）；**无独立确认帧**，生效信号 = WS `td_order_report`（同 `order_id`，状态**离开可撤集合**——正常是转 `Cancelled`，在途成交则转 `AllTraded`；契约 webui-ws §5 第 18 条），见契约 td-data-sync §7「撤单」 |

**路径参数**：`order_id` = 平台委托编号，正整数（值域 `dztrader::OrderId` = int64）；非整数 / 非正 / 超值域 → 400 `{"error":"bad request"}`（不带 `code`）。

**请求体**（JSON object，字段缺失/类型不符 → 400 `{"error":"bad request"}`，不带 `code`）：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| account_id | string | 是 | 目标账户（撤单帧的路由与归属键），非空且 ≤ 31 字节（`dztrader::AccountId` 容量 − 1）；由账户注册表解析网关（§2.9.9） |

`account_id` 只用于路由与预检，**不与委托归属交叉校验**（见「不可撤 / 未知委托编号」）。字段超长一律 400，不静默截断。

**预检**（失败时不写帧，顺序与错误码与 §2.9.12 一致）：

1. admin 角色；否则 403 `{"error":"admin required","code":"admin_required"}`。
2. 路径与请求体校验（见上）；不合法 → 400 `{"error":"bad request"}`（不带 `code`）。
3. **装配前置**：dzweb 的在线账户集合来源（`TdDomainService`）未装配 → 503 `{"error":"td domain unavailable"}`（不带 `code`）。
4. **账户在线守卫**（与 §2.9.11/§2.9.12 **同一实现**，唯一真相源 `td_session_guard.h`）：
   - 注册表降级（`available:false`）→ 503 `{"error":"account registry unavailable"}`；注册表无该账户 → 404 `{"error":"account not found","code":"account_not_found"}`。
   - 目标网关必须是已注册的 `dztd_*` 进程且当前 Running；否则 409 `{"error":"td gateway not running","code":"gateway_not_running"}`。
   - 账户必须在线（`ACCOUNT_STATUS` Ready）；否则 409 `{"error":"account offline","code":"account_offline"}`。
   - 写通道不可用：503 `{"error":"shm writer not available"}`（不带 `code`）。
5. 写帧失败：503 `{"error":"shm write failed"}`（不带 `code`，同 §2.9.7）。

**响应**：200 `{"ok":true}`——仅表示已写入事件通道，不代表柜台已接受撤单；生效信号 = 该 `order_id` 的 `td_order_report` **状态离开可撤集合**（正常结局是转 `Cancelled`；若撤单在途时该单被成交吃掉则转 `AllTraded`；父单部分成交后全部撤销的聚合终态 `PartTradedCancelled` 同样表示已无未成交余量——前端均据此收口等待态。异步，无独立确认帧；契约 td-data-sync §7、webui-ws §5 第 18 条）。

**不可撤 / 未知委托编号**（`order_id` 不存在 / 不属于该账户 / 不是当日委托 / 没有任何撤单定位上下文）：

- 本端点**不查交易库**、不校验委托是否存在、归属与状态（与 §2.9.12 同款 fire-and-forget 口径）。因此这类请求同样回 200 并写帧。
- td 网关**只对当日、且内存中已有撤单定位上下文的委托**向柜台发撤单。定位上下文有三个登记点，**与委托来源无关**（契约 td-order「撤单定位语义」）：本平台下单成功、柜台回报到达（**本地单与外部单同一条路径**——外部单的首条回报即登记其定位字段），或登录日装载从当日委托行按 leg 重建（判据 = 该行有没有定位字段）。以下一律**本地失败**：未知编号、他账户编号、非当日委托，以及**没有任何定位字段的当日委托**（例如从未收到过回报的外部单、或登录日装载未重建的行）。柜台侧对不可撤状态的拒绝则走异步裁决（见「约束」）。
- 本地失败的可观察行为：**不发柜台请求、不产生 `ORDER_REPORT`、也不进消息中心**（只记日志；契约 td-order）。
- 因此这类请求的**可观察结果就是"没有结果"**——该 `order_id` 不会再有回报变化。前端必须用等待超时兜底（pending 超时文案，契约 webui-ws §5 第 18 条），**不得**把「200 + 无回报」当作撤单成功。
- **为什么不前置查库**：查库会把交易库只读路径引入写端点，库不可用时撤单会在监控盲区失败（§2.9.8 的降级语义只覆盖读端点）；委托编号合法、账户在线的请求已经足够下发——柜台侧对不可撤委托的拒绝本来就是异步语义。代价即上一段：未知编号与无定位上下文的委托静默。此取舍为**已知限制**，不在本端点补查库。

**约束**：

- **不等待柜台结果、不查库、不返回新鲜委托行**（避免 REST 长挂）；委托状态变化出现在委托列表（§2.9.3）的时机 = 回报落库后，即前端下次拉基线或 WS 增量到达时。
- **不幂等**：重复提交产生多次柜台撤单尝试（平台不做去重；`order_id` 复用，不分配新编号）。**入口开放与撤单动作是两个判定，都是前端义务**：撤单入口只对**非终态**开放（四个终态 `AllTraded` / `Cancelled` / `Rejected` / `PartTradedCancelled` 不提供入口）；撤单动作只对可撤集合 `Submitting` / `NotTraded` / `PartTraded` 开放（`Unknown` 可打开窗口但只展示原因、不给提交按钮）；来源不参与以上任何判定（契约 webui-ws §5 第 18 条）；本端点不校验委托状态。
- **撤单被柜台拒绝**（`on_rsp_order_action` / `on_err_rtn_order_action`，如「已成交」「不允许撤单」）→ 委托状态**不变**、不推 `ORDER_REPORT`，只记 WARN + 在账户 `Ready` 时写 `NOTIFY_UI` 进消息中心（`popup=false`，不弹 toast；既有链路，契约 notify-ui，本端点不新增通知）；未 `Ready` 时只记 WARN、不产生通知（ADR 0093 Amend #1226）。网关本地失败（无定位上下文 / 公共必填缺失）→ 只记日志，不回报、不进消息中心（契约 td-order）。
- 与 §2.9.8 降级无关（不读交易库）。
- 本端点是**唯一**的 WebUI 手工撤单入口；dzweb 是 `TD_ORDER_CANCEL_REQ` 的第二个合法发送方（此前只有策略进程），见契约 td-order。

---

#### 2.9.14 合规统计

`GET /api/td/risk/stats` 读取**在线（`Ready`）账户 + 当前交易日**的合规计数器（[ADR 0070](../adr/0070-td-compliance-risk-control.md) 决策 3 / [#585](https://github.com/ockham001/dztrader/issues/585)）。**不接受任何 query 参数**（传了也不 400，与 §2.9.5 同口径）。

```json
{
  "available": true,
  "trading_day": "20261204",
  "online_accounts": ["00001"],
  "accounts": [
    {
      "account_id": "00001",
      "order_count": 5,
      "cancel_count": 2,
      "duplicate_open_count": 1,
      "duplicate_close_count": 0,
      "duplicate_cancel_count": 0
    }
  ],
  "totals": {
    "order_count": 5,
    "cancel_count": 2,
    "duplicate_open_count": 1,
    "duplicate_close_count": 0,
    "duplicate_cancel_count": 0
  }
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| `order_count` | int | 报单笔数：**按柜台报文数（一个 leg 算一笔）计**，一笔 AUTO 拆 3 leg 计 3（合规文档 5.2.2 条） |
| `cancel_count` | int | 撤单笔数：按实际发出的撤单报文（leg）计（合规文档 5.2.2 条） |
| `duplicate_open_count` / `duplicate_close_count` / `duplicate_cancel_count` | int | 重复报单三类分开计（合规文档 5.2.3 条；文档二口径更宽）：判定键 = 合约 + 买卖方向 + 委托数量 + 委托价格四元组全等（同一父单拆出的多个 leg 之间不算重复，见契约 td-status §2.3），日累计、日切清零。开关关闭期间不再新增（该项在风控开关后面；已累计值不归零） |
| `totals` | object | 上述五个计数在 `accounts` 上的求和（全在线账户口径） |

**信封语义**：`available` 与降级规则同 §2.9.8；`trading_day` / `online_accounts` 语义同 §2.9.2（无在线账户时 `trading_day` 为 `null`、`online_accounts` 为空数组）；`accounts` 顺序 = `online_accounts` 的顺序（即 `account_id` 升序，§2.9.1 的在线集合口径），`totals` 为 `accounts` 的求和。

**口径（ADR 0070 决策 3，UI 必须标注）**：本端点按**柜台报文数**计，与 §2.9.5 的 `total_orders`（按 `order_id` 父单水位计）**并存且必然不同**——一笔 AUTO 拆 3 leg 时 `total_orders` +1 而 `order_count` +3。不存在「哪个错了」，两个口径服务不同举证（列表行数 vs 报文数）。

**单字段缺失**：`ext.compliance` 对象存在、但其中某个计数键缺失或类型不是整数时，该计数按 0 处理（前向兼容：新老网关混跑时新增字段可能缺失）。`ext.compliance` 整个对象缺失（老网关，无本能力）的账户不出现在 `accounts` 里——「没有数据」与「数据是 0」在协议上可区分。

**数据源与实时性**：计数在 td 网关的账户会话内维护（日切清零），随状态帧 `ext.compliance`（契约 td-status §2.3）推送——计数变化会重新推一帧 `RTN_TD_STATUS`（不重复推进度帧），dzweb 按 `td_status` 镜像读取。因此本端点**不直查交易库**（计数无独立表），与 §2.9.5 的「读 dzweb 内存计数器」同一类读路径（ADR 0043 决策 1/4）。REST 为只读轮询方式；前端如需实时可消费 WS `td_rtn_status` 的 `ext.compliance`。

- **账户口径**：与 §2.9.5 一致——只含在线（`Ready`）账户、当前交易日。状态帧的 `date` 与当前交易日不一致（上一交易日残留帧）的账户不计入；未收到过状态帧、或老网关没有 `ext.compliance` 字段的账户**不出现在 `accounts` 里**（不用 0 冒充数据），`totals` 只统计真实上报的账户。
- **降级**：dzweb 的 `TdDomainService` / `TdStatusDomainService` 未装配 → `200 {"available":false,"reason":"not_ready"}`；不返回 5xx（§2.9.8 精神），也不返回伪造或半截数据。
- **阈值与预警不在本端点**：阈值是账户配置（契约 td-config §2.2 的 `compliance_thresholds`，经 §2.9.7 写入），超限预警走 `NOTIFY_UI` 弹窗（契约 notify-ui），**不产生** `ORDER_REPORT` / `dztrader::FRAME_TD_RISK_REJECT`（ADR 0070 决策 8）。

#### 2.9.15 批量撤单

写端点，撤掉某账户（可选只撤某合约）下的**全部可撤委托**（合规文档 5.5.2 条；UI 留证物入口见 [ADR 0070](../adr/0070-td-compliance-risk-control.md) 决策 4）。与 §2.9.11–§2.9.13 的 fire-and-forget 形态**不同**：本端点**同步等待** td 网关的计数响应（`dztrader::FRAME_TD_BATCH_CANCEL_RSP`），因为留证物要求「已受理 n 笔 / 已跳过 m 笔」（契约 td-order「批量撤单」）。

| 方法/路径 | 语义 | 帧/生效信号 |
|---|---|---|
| POST `/api/td/orders/batch_cancel` | 批量撤单（admin） | → `dztrader::FRAME_TD_BATCH_CANCEL_REQ`，等 `dztrader::FRAME_TD_BATCH_CANCEL_RSP`（同 `request_id`）；委托状态变化仍由 WS `td_order_report` 异步体现 |

**为什么是独立路径而不是 `/api/td/orders/{order_id}/cancel` 的批量版**：路径 `{order_id}` 段在本端点没有对应物——范围是**条件**（账户 + 可选合约），不是编号集合。把它做成 `POST /api/td/orders/batch_cancel` 而不是 `POST /api/td/orders?action=batch_cancel`，是因为后者会让「同一路径两种语义」的判别落到 query 上，而 REST 层的路由与预检全按路径分支。

**请求体**（JSON object，字段缺失/类型不符 → 400 `{"error":"bad request"}`，不带 `code`）：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| account_id | string | 是 | 目标账户，非空且 ≤ 31 字节（`dztrader::AccountId` 容量 − 1）；由账户注册表解析网关（§2.9.9） |
| instrument_id | string | 否 | 合约过滤。提供时须为字符串且 ≤ 87 字节（`dztrader::InstrumentId` 容量 − 1；超长 → 400，不静默截断）；**缺省 / 空串 / `null` = 该账户全部可撤委托**（空串是合法的「不过滤」值，不是「必填但可以为空」的自相矛盾） |

**预检**（失败时不写帧，与 §2.9.12/§2.9.13 同一套）：

1. admin 角色；否则 403 `{"error":"admin required","code":"admin_required"}`。
2. 请求体校验（见上）；不合法 → 400 `{"error":"bad request"}`（不带 `code`）。
3. **装配前置**：`TdDomainService` 未装配 → 503 `{"error":"td domain unavailable"}`（不带 `code`）。
4. **账户在线守卫**（唯一真相源 `td_session_guard.h`，与 §2.9.11–§2.9.13 同一实现）：
   - 注册表降级（`available:false`）→ 503 `{"error":"account registry unavailable"}`；
   - 注册表无该账户 → 404 `{"error":"account not found","code":"account_not_found"}`；
   - 目标网关必须已注册且 Running；否则 409 `{"error":"td gateway not running","code":"gateway_not_running"}`；
   - 账户必须在线（Ready）；否则 409 `{"error":"account offline","code":"account_offline"}`；
   - 写通道不可用：503 `{"error":"shm writer not available"}`（不带 `code`）。
5. 写帧失败：503 `{"error":"shm write failed"}`（不带 `code`）。

**响应**（200）：

```json
{"matched": 5, "accepted": 3, "skipped": 2, "failed": 0, "leg_failed": 0}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| `matched` | int | 条件匹配到的父单总数（`= accepted + skipped + failed`） |
| `accepted` | int | 已受理：至少一条撤单请求已发往柜台。**不等于已撤**——终态仍由 `td_order_report` 异步体现 |
| `skipped` | int | 已跳过：该父单全部 leg 已终态（已成交 / 已撤 / 部分成交后终止 / 本地拒单从未发出；重启后无定位字段可重建的终态行同样在此），无需发送 |
| `failed` | int | 发送失败：有可撤 leg 但一条撤单请求都没发出去（柜台拒绝发送 / 本地定位失败 / **该父单没有撤单定位上下文且无法证明已全部终态**——后者一条都没尝试，不得归入 `skipped`；已确认终态的仍归 `skipped`，契约 td-order「批量撤单」） |
| `leg_failed` | int | 发送失败的 leg 数。与 `accepted` **不互斥**：某父单 2 个 leg 中 1 个发出、1 个失败 → 计入 `accepted` 且 `leg_failed = 1` |

**计数口径 = 父单**（一笔逻辑委托 = 一个 `order_id`，与委托列表的行一一对应），与 §2.9.14 的报文数口径**不同**——本端点回答的是「列表里有多少行被处理」，§2.9.14 回答的是「柜台收到多少报文」。UI 必须标注（ADR 0070 决策 3 的两口径并存）。

**跳过是正常路径，不是错误**：`skipped > 0` 表示用户点的范围里包含了已结束的委托（列表刷新滞后、或批量撤单与成交并发）。前端应展示「已受理 n 笔 / 已跳过 m 笔」，不得把 `skipped` 报成失败。

**异步部分**：`accepted` 只表示请求已发出；每个父单的终态（`Cancelled` / `PartTradedCancelled` / 在途成交的 `AllTraded`）仍由既有 `td_order_report` 推送。前端**不得**据 `accepted` 直接把这 n 行标成已撤——要等回报（契约 webui-ws §5 第 18 条）。

**降级与超时**：dzweb 等待 RSP 有上界（实现常量 `kBatchCancelRspTimeoutMs` = 5s，**小于**客户端 10s 超时）；超时 → 504 `{"error":"batch cancel response timeout"}`（**不带 `code`**）。**内部编号空间耗尽/冲突**（进程内关联表异常，一条 RSP 都没等到也无从关联）→ 500 `{"error":"request id exhausted"}` / `{"error":"request id conflict"}`（**不带 `code`**）。这两种 500 都表示**帧未写出**（与 504 的「可能已写出」不同），可安全重试。此时撤单请求**可能已经发出**——超时既不能证明没受理，也不能证明已受理，前端文案必须是「结果未确认，请查看委托列表」，**不得**自动重试（重试会对同一批委托重复发撤单请求；单笔撤单端点同样不幂等，§2.9.13）。RSP 带 `error_id != 0`（td 侧无会话等）→ 502 `{"error":"batch cancel failed"}`（不带 `code`）。

**约束**：

- 不查交易库、不校验委托存在与状态——范围由 td 侧按进程内活委托表判定（§2.9.13 同款取舍）；范围不按来源筛选（外部单与本地单同路径）；没有撤单定位上下文且无法证明已全部终态的父单计入 `failed`（已确认终态的仍归 `skipped`，见上表与契约 td-order「批量撤单」）。
- 与 §2.9.8 降级无关（不读交易库）。

#### 2.9.16 历史直查辅助端点（交易日列表 / 历史账户列表）

两个只读端点服务**交易数据页（历史视图，ADR 0079 决策 1/3/4）**：单日交易日选择器与账户筛选。二者都直查交易库、**不读行情库**（无价格字段，不出现 `market_reason`）、不触发帧、不写任何数据；权限同 §2.9.1（全部已认证用户可读）。无请求参数。降级复用 §2.9.8：交易库不可读 → **200** `{"available":false,"reason":<code>}`（只有 available / reason 两键）；库可读但无数据 → `available:true` + 空数组（「没数据」与「库读不了」必须可区分）。

**`GET /api/td/history/days`**——交易库中有数据的交易日列表：

```json
{
  "available": true,
  "trading_day": "20261009",
  "days": ["20261009", "20261008"]
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| available | bool | true = 交易库可读；false = 降级（此时响应只有 available 与 reason） |
| trading_day | string\|null | **当前交易日** "YYYYMMDD"（§2.9.1：在线 Ready 账户会话交易日的最大值）；无在线账户时 null。与列表信封同义，供前端判断「今天」（历史查询本身不依赖它） |
| days | array\<string\> | 交易库五表（`orders` / `trades` / `positions` / `trading_accounts` / `transfer_serials`，#935 纳入转账流水）出现过的交易日并集，去重、**降序**；空数组 = 库可读但无任何数据 |

**`GET /api/td/history/accounts`**——交易库中出现过的账户列表：

```json
{
  "available": true,
  "accounts": [
    { "account_id": "00001", "account_name": "主账户", "deleted": false },
    { "account_id": "00002", "account_name": "", "deleted": true }
  ]
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| available | bool | true = 交易库与账户注册表都可用；false = 降级（此时响应只有 available 与 reason） |
| accounts | array\<object\> | 交易库五表（含 `transfer_serials`，#935）出现的 `account_id` 并集，去重、按 `account_id` **升序**；空数组 = 无数据 |
| accounts[].account_id | string | 账户 ID（柜台真实投资者代码） |
| accounts[].account_name | string | 展示名：账户注册表条目的 `account_name`；**空串 = 未设置或该账户已删除**，前端回落 `account_id`（与 §2.9.9 同一服务端/前端分工，服务端不规范化） |
| accounts[].deleted | bool | true = 该 `account_id` 不在账户注册表（ADR 0079 决策 3：已删除账户；注册表是当前投影，无删除历史） |

降级原因（`reason`）：

- 交易库不可读：§2.9.8 的五个原因码（`not_found` / `schema_mismatch` / `open_failed` / `busy` / `query_failed`），两个端点相同。
- `GET /api/td/history/accounts` 额外一种：**账户注册表尚未可用**（未装配，或 §2.9.9 的 `no_gateway_snapshot` 条件成立）→ `{"available":false,"reason":"no_gateway_snapshot"}`。此时「不在注册表」不等于「已删除」，**不得**伪造 `deleted` 值；前端应展示降级而不是把列表当作空（§2.9.9 同一原则）。
- `GET /api/td/history/days` 不受账户注册表状态影响。

约束：

- `days` 是交易库事实的投影：五表无滚动删除（ADR 0045 决策 5），交易日集合随时间单调增长；单次查询为全表扫描量级（不新增索引、不做分页性能优化）——端点供页面进入 / 刷新时一次拉取，**不在每次列表翻页时调用**。
- 五表并集包含 `transfer_serials`（#935）：只有转账流水的交易日 / 账户也能被选到；`accounts` 的 `deleted` / `account_name` 仍按账户注册表标注（注册表不可用整体降级，不伪造 `deleted`）。
- 前端义务（ADR 0079 决策 4）：交易数据页**不注册 `td_order_report` / `td_trade_report` 的 WS 订阅**，页面数据一律由 §2.9 的列表端点 REST 直查；WS 实时推送只喂仪表盘。

#### 2.9.17 结算单原文（历史视图）

`GET /api/td/settlement_statements?account_id=<id>&date=<YYYYMMDD>`——柜台结算单**原文**归档（`trade.db.settlement_statements`，由登录收尾的 `ReqQrySettlementInfo` 写入，见《帧契约：TD 数据同步》§4）。服务**交易数据页的「结算单」tab**（历史视图，ADR 0079 决策 1/4）：只读直查交易库，**不做任何解析 / 结构化**，命中即原样返回柜台报文文本；不读行情库（无价格字段、不出现 `market_reason`）、不触发帧、不写任何数据。

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `account_id` | string | 是 | 账户 ID（柜台真实投资者代码）；必填非空 |
| `date` | string | 否 | 交易日 `"YYYYMMDD"`。**空串等价缺省**；缺省 = **该账户**最近有记录的交易日的结算单（`ORDER BY date DESC LIMIT 1`）；非空时必须是合法 8 位日历日 |

参数非法（`account_id` 缺失 / 为空，或 `date` 非空但不是合法 8 位日历日）→ **400** `{"error":"bad request"}`。

响应按状态码分三种形态（不共用信封）：

| 形态 | 状态码 / Content-Type | body | 触发条件 |
|---|---|---|---|
| 命中 | `200`，`text/plain; charset=utf-8` | 结算单**原文**（逐字返回：不 trim、不改写、不加 JSON 包装） | 该账户在该日有归档；`date` 缺省时 = 该账户任一有记录的日 |
| 无记录 | `404`，`application/json` | `{"error":"not found"}` | 库可读，但该账户该日（或缺省时该账户任何日）无归档 |
| 交易库不可读 | `200`，`application/json` | `{"available":false,"reason":<code>}` | 见下 |

交易库不可读时按 §2.9.8 的**功能降级**：响应只有 `available` / `reason` 两键，`reason` 取 §2.9.8 的五个原因码（`not_found` / `schema_mismatch` / `open_failed` / `busy` / `query_failed`）。注意这里的 `reason=not_found` 指**交易库文件不存在**（§2.9.8 原义），不是「该日无结算单」——后者走上面的 404。端点不使用 5xx、不阻塞 dzweb 单 IO 线程。

**权限**：任意已认证用户可读**全部账户**的结算单（含离线 / 已删除账户的历史），与 §2.9.1 交易读端点同口径；不要求 admin，也不与在线集合求交。账户是否仍在账户注册表不影响查询——按 `account_id` 直查交易库，查不到即 404，不报错。

**约束**：

- **历史视图不接 WS**（ADR 0079 决策 4）：结算单是静态原文，页面数据一律由本端点 REST 直查；不注册 WS 订阅、不参与 `seq` 合并（该表不推帧、`seq` 不进水位，见《帧契约：TD 数据同步》§1/§4）。
- **原文逐字返回**：不解析、不结构化、不 trim、不改写；分片拼接与 GBK→UTF-8 转换是登录归档时的写入侧职责，读端点只把已归档 `content` 原样输出。
- **不新增索引**：查询形态只有主键 `(account_id, date)` 等值与「该账户按 `date` 降序取一行」两种，既有主键索引即可覆盖；单账户数据量小，不做分页与额外优化。
- **前端义务（ADR 0079 决策 4）**：结算单 tab **复用页面交易日**（`date` 取自交易数据页的日期选择器，不另建日历）、tab 内提供**单账户选择**（不是页面级账户多选）、以**等宽字体**展示原文（保留柜台报文排版）、提供**复制**按钮（复制原文全文）。

---

#### 2.9.18 交易账户改密

写端点（**仅 admin**）：请求交易网关修改交易登录密码（`password_type="U"`）或资金密码（`password_type="A"`）→ 写 `dztrader::FRAME_TD_PASSWORD_UPDATE_REQ`（契约 td-account-ops）。响应只表示已写入事件通道；柜台结果经 WS `td_password_update_rsp` 异步到达（契约 webui-ws §2.2 / §5 第 21 条），并由 td 另发一条 `NOTIFY_UI` 进消息中心（契约 notify-ui）。

`POST /api/td/accounts/{account_id}/password`

请求体 JSON 对象：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `password_type` | string | 是 | `"U"`=交易登录密码，`"A"`=资金密码；其它值 400 |
| `old_password` | string | 是 | 旧密码；非空且 ≤ 40 字节（CTP `TThostFtdcPasswordType[41]`）；敏感 |
| `new_password` | string | 是 | 新密码；非空且 ≤ 40 字节；敏感；**不套用 WebUI 用户口令的 12 位最小长度策略** |
| `currency_id` | string | 条件 | `password_type="A"` 时必填、非空且 ≤ 3 字节（CTP `TThostFtdcCurrencyIDType[4]`）；`"U"` 时忽略（不校验；帧内 `currency_id` 为空串） |

- 请求体必须为 JSON 对象；非法 JSON / 非对象 / 字段缺失、类型不符、空串、超长、非法 `password_type`、`"A"` 缺 `currency_id` → 400 `{"error":"bad request"}`（**不带 `code`**）；未知字段忽略。密码值不得出现在日志、响应体或错误文案中。
- `currency_id` 默认值由前端表单预填 `CNY` 并可编辑；服务端与 td 不写账户币种配置、不持有账户币种（ADR 0065）。

**预检顺序**（失败不写帧）：

1. 仅 admin：非 admin → 403 `{"error":"admin required","code":"admin_required"}`。
2. 请求体校验（上面）：非法 → 400 `{"error":"bad request"}`（不带 `code`）。
3. 装配：`td domain` 未装配 → 503 `{"error":"td domain unavailable"}`（不带 `code`）。
4. **账户在线守卫**（与 §2.9.11–§2.9.13 同一实现，契约 `td_session_guard.h`）：注册表降级 → 503 `{"error":"account registry unavailable"}`；账户未登记 → 404 `{"error":"account not found","code":"account_not_found"}`；目标网关非 Running → 409 `{"error":"td gateway not running","code":"gateway_not_running"}`；账户不在线（非 Ready）→ 409 `{"error":"account offline","code":"account_offline"}`；写通道不可用 → 503 `{"error":"shm writer not available"}`。**暂停交易（`trading_paused`）不阻止改密**（暂停只拦报单，不改变在线守卫判定）。
5. 分配正整数 `request_id`（dzweb 进程内唯一，返回调用方并写入帧）→ 写帧；写帧失败 → 503 `{"error":"shm write failed"}`（不带 `code`）。

**响应**：

- 成功：200 `{"ok":true,"request_id":<正整数>}`——只表示已写入事件通道，不等待柜台结果、不读数据库、不读配置镜像。HTTP 失败响应（400/403/404/409/503）保证未写帧。
- 结果由 WS `td_password_update_rsp`（payload = `PasswordUpdateRsp`，含同一 `request_id`）表达：`error_id==0` 成功、非 0 失败；`error_msg` 非空时优先展示，缺失时前端用带错误码的中文兜底。10 秒未收到结果只显示「结果未确认」且**不自动重试**；请求超时按「结果不明」处理，不得断言失败或自动重试（§1 客户端超时规则）。

**约束**：

- `password_type="A"` 不改账户配置、不改登录凭据、不影响登录会话；请求必须带 `currency_id` 并传 CTP `CurrencyID`。
- `password_type="U"` 成功后 td 同步当前会话内存密码与账户配置 `ext.password` 并原子落盘、**当前会话保持在线**、不广播 `RTN_TD_CONFIG`（契约 td-config §2.5）；落盘失败时保留会话与进程内新密码、磁盘保持旧值，另发消息中心错误通知，改密结果本身不改为失败。
- 每次改密结果（成功/失败，含 td 本地失败）由 td 发一条 `NOTIFY_UI`（带 `account_id`、`popup=false`）进消息中心；不新增 toast 白名单。
- 密码值只在 SHM 帧内明文传输（契约 td-account-ops 安全约束）；HTTP 响应、日志、WS 消息、通知与本地存储不得出现密码明文；前端密码字段不回显、不保存。
- 真实柜台改密与断线重连行为属 #930 的 `⏳` 真机验证项，不由单元测试/假 CTP 测试证明。

---

#### 2.9.19 交易账户出入金

写端点（**仅 admin**）：请求交易网关发起入金（银行→期货）或出金（期货→银行）→ 写 `dztrader::FRAME_TD_TRANSFER_REQ`（契约 td-account-ops）。响应只表示已写入事件通道；柜台/银行结果经 WS `td_transfer_rsp`（即时失败/拒绝，仅 `error_id != 0`）与 `td_transfer_rtn`（银行最终结果）异步到达（契约 webui-ws §2.2 / §5 第 22 条），并由 td 对每次最终结果另发一条 `NOTIFY_UI` 进消息中心（契约 notify-ui）。

`POST /api/td/accounts/{account_id}/transfer`

请求体 JSON 对象：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `direction` | string | 是 | `"in"`=入金（银行→期货）→ `trade_code="202001"`；`"out"`=出金（期货→银行）→ `trade_code="202002"`；其它值 400 |
| `amount` | number | 是 | 金额；有限 number 且 > 0，最多两位小数（整数/小数均可，不静默截断） |
| `bank_id` | string | 是 | 银行代码；非空且 ≤ 3 字节（CTP `TThostFtdcBankIDType[4]`） |
| `bank_account` | string | 是 | 银行账号；非空且 ≤ 40 字节（CTP `TThostFtdcBankAccountType[41]`） |
| `bank_password` | string | 是 | 银行密码；非空且 ≤ 40 字节（CTP `TThostFtdcPasswordType[41]`）；敏感 |
| `future_password` | string | 是 | 期货资金密码；非空且 ≤ 40 字节（CTP `TThostFtdcPasswordType[41]`）；敏感 |
| `currency_id` | string | 否 | 币种；缺省 `CNY`；若给出须非空且 ≤ 3 字节（CTP `TThostFtdcCurrencyIDType[4]`） |
| `cust_type` | int | 否 | 0=个人（缺省）/ 1=机构；其它值 400 |

- 请求体必须为 JSON 对象；非法 JSON / 非对象 / 字段缺失、类型不符、空串、超长、非法 `direction`/`cust_type`、金额非正/超两位小数 → 400 `{"error":"bad request"}`（**不带 `code`**）；未知字段忽略。密码值不得出现在日志、响应体或错误文案中。

**预检顺序**（失败不写帧）：

1. 仅 admin：非 admin → 403 `{"error":"admin required","code":"admin_required"}`。
2. 请求体校验（上面）：非法 → 400 `{"error":"bad request"}`（不带 `code`）。
3. 装配：`td domain` 未装配 → 503 `{"error":"td domain unavailable"}`（不带 `code`）。
4. **账户在线守卫**（与 §2.9.18 同一实现，契约 `td_session_guard.h`）：注册表降级 → 503 `{"error":"account registry unavailable"}`；账户未登记 → 404 `{"error":"account not found","code":"account_not_found"}`；目标网关非 Running → 409 `{"error":"td gateway not running","code":"gateway_not_running"}`；账户不在线（非 Ready）→ 409 `{"error":"account offline","code":"account_offline"}`；写通道不可用 → 503 `{"error":"shm writer not available"}`。**暂停交易（`trading_paused`）不阻止出入金**。
5. 分配正整数 `request_id`（dzweb 进程内唯一，返回调用方并写入帧）→ 写帧；写帧失败 → 503 `{"error":"shm write failed"}`（不带 `code`）。

**响应**：

- 成功：200 `{"ok":true,"request_id":<正整数>}`——只表示已写入事件通道，不等待柜台/银行结果、不读数据库。HTTP 失败响应（400/403/404/409/503）保证未写帧。
- 结果由 WS `td_transfer_rsp`（即时失败/拒绝，仅 `error_id != 0`）与 `td_transfer_rtn`（银行最终结果，`error_id != 0` 或 `transfer_status == "1"` 为失败/被冲正，其余 `error_id == 0` 视为成功）表达；前端按 `request_id` 关联（契约 webui-ws §5 第 22 条）。`error_msg` 非空时优先展示，缺失时前端用带错误码的中文兜底；30 秒未收到 RTN 只显示「结果未确认，请到转账流水/资金面板核对」，**不自动重试**；请求超时按「结果不明」处理，不得断言失败或自动重试（§1 客户端超时规则）。

**约束**：

- `trade_amount` 等字段按 CTP 容量校验、不截断；`direction` → `trade_code` 映射由 dzweb 完成（`"in"`→`"202001"`、`"out"`→`"202002"`）；`204002` 已从转账协议删除。
- 每次最终结果（RSP 拒绝、RTN 成功/失败/被冲正、td 本地失败）由 td 发一条 `NOTIFY_UI`（带 `account_id`、`popup=false`）进消息中心；不新增 toast 白名单。
- 密码值只在 SHM 帧内明文传输（契约 td-account-ops 安全约束）；HTTP 响应、日志、WS 消息、通知与本地存储不得出现密码明文；前端密码字段不回显、不保存。
- 真实柜台出入金与回调时序属 #930 的 `⏳` 真机验证项，不由单元测试/假 CTP 测试证明。

---

#### 2.9.20 转账流水

读端点（**任意已认证用户**）：直查交易库 `transfer_serials`（td 运行期 `ReqQryTransferSerial` 查询的落库结果，契约 td-data-sync §4.2；ADR 0088 决策 3）。历史 days / accounts 并集已包含 `transfer_serials`（#935，§2.9.16）；`accounts` 缺省 = 全部账户（**不与在线集合 / 仪表盘账户范围求交**，含离线 / 已删除账户）。

`GET /api/td/transfers`

请求参数（query）：

| 参数 | 类型 | 说明 |
|---|---|---|
| date | string | 可选；交易日 `"YYYYMMDD"`。空串等价缺省；非法格式或非日历日期 → 400 `{"error":"bad request"}` |
| accounts | string | 可选；逗号分隔账户过滤（语法与未知账户忽略规则同 §2.9.2）；支持已删除账户 |
| cursor | string | 可选；上一页 `next_cursor`，与作用域（端点 + accounts + 日期口径 + 有效排序 `(sort, dir)`）绑定；排序变化 / 跨排序带旧 `cursor` → 400；非法或作用域不符 → 400 `{"error":"bad request"}` |
| limit | int | 可选；默认 200，允许 1–1000；越界或非整数 → 400 `{"error":"bad request"}` |
| sort | string | 可选；排序列名白名单：`account_id` / `time` / `direction` / `amount` / `status` / `ext.<key>`（`<key>` = 上方列出的 27 个 `ext` 键；数字键按数值、其余按文本）；`sort` 缺省 = 既有默认序；未知列 / 内部派生字段 / 非法值 → 400 `{"error":"bad request"}`（无 `code`） |
| dir | string | 可选；`asc` / `desc`，缺省 `asc`，仅在给出 `sort` 时生效；非法值 → 400 `{"error":"bad request"}`（无 `code`） |

**日期口径**（与 §2.9.1 的「当前交易日」同一口径）：

- **缺省 `date`**：行过滤为该记录 `date == 当前交易日`；信封 `trading_day` = 当前交易日（在线 Ready 账户会话交易日最大值；无在线账户为 `null`）。无在线账户时 `items=[]`、`available:true`（仍探测交易库可用性）；`accounts` 缺省 = 全部账户。
- **指定 `date`**：行过滤为该记录 `date == 请求日`；信封 `trading_day` = 请求日；`accounts` 缺省 = 该日全部账户（含离线 / 已删除账户）；不受在线账户集合影响，该日无数据 = `available:true` + 空 items。
- 信封 `online_accounts` 始终是**实时在线（Ready）集合**（字段语义同 §2.9.1 / §2.9.2）。

响应信封同 §2.9.2（`available` / `trading_day` / `online_accounts` / `items` / `next_cursor`）；行对象示例：

```json
{
  "account_id": "00001",
  "date": "20261217",
  "time": 34200,
  "direction": "in",
  "amount": 10000.0,
  "status": "valid",
  "ext": {
    "bank_account": "6222020200112233445",
    "plate_serial": 123,
    "bank_serial": "B202612170001",
    "future_serial": 456,
    "error_msg": ""
  }
}
```

行字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| account_id | string | 账户 ID（柜台真实投资者代码） |
| date | string | 记录交易日 `"YYYYMMDD"` |
| time | int | 交易日内墙钟秒 0..86399；缺失 / 非法 = -1（前端显示 `—`） |
| direction | string | `"in"`=入金 / `"out"`=出金 / `"unknown"`=未知 |
| amount | number | 转账金额（double 全精度；非有限值不落库） |
| status | string | `"valid"`=有效 / `"reversed"`=已冲正 / `"unconfirmed"`=未确认 / `"unknown"`=未知 |
| ext | object | 柜台扩展字段（下方 27 键）；库内文本非法 JSON 或非对象 → `{}` |

`ext` 对象（27 个键，值为 CTP `CThostFtdcTransferSerialField` 原文，含映射到公共列的原始值；**绝不含密码**）：
`plate_serial`（int）、`trade_date`（str）、`trading_day`（str）、`trade_time`（str）、`trade_code`（str）、`session_id`（int）、`bank_id`（str）、`bank_branch_id`（str）、`bank_acc_type`（str）、`bank_account`（str）、`bank_serial`（str）、`broker_id`（str）、`broker_branch_id`（str）、`future_acc_type`（str）、`investor_id`（str）、`future_serial`（int）、`id_card_type`（str）、`identified_card_no`（str）、`currency_id`（str）、`trade_amount`（double）、`cust_fee`（double）、`broker_fee`（double）、`availability_flag`（str 单字符）、`operator_code`（str）、`bank_new_account`（str）、`error_id`（int）、`error_msg`（str）。

- **`ext` 容错与安全**：非法 JSON / 非对象 → `{}`；解析后删除任何键名（lower）含 `password` 的键（纵深防御，永不返回密码）。
- **不返回字段**：`gateway`、`serial_key`（平台内部派生业务键）、内部排序键与 `seq`；响应不出现密码明文。
- **排序**：`sort` 缺省时按交易日内秒锚点 `((time + 21600) % 86400)` 降序；同锚点按 `account_id` 降序、再按稳定业务键（平台内部派生，不对外返回）降序。给出 `sort` 时按 §2.9.2 的行排序语义：`ORDER BY <排序列键> <dir>, <account_id> ASC, <稳定业务键> ASC`（业务唯一键 = `account_id` + 稳定业务键，tie-break 固定升序）；`time` 按交易日内秒锚点、`time=-1` 按 `-1`；`ext.<key>` 缺失 / 空串按空值排序（升序最前、降序最后）；枚举定义序 = `direction` 的 `in` / `out` / `unknown`、`status` 的 `valid` / `reversed` / `unconfirmed` / `unknown`（`unknown` 最后）。唯一业务键保证全序稳定。
- **游标分页**：未给出 `sort` 时游标坐标 = (交易日内秒锚点, account_id, 稳定业务键) 降序，下一页从该坐标**之后**继续；给出 `sort` 时坐标 = (排序键, account_id, 稳定业务键)（排序方向与 `ORDER BY` 一致，业务唯一键 tie-break 固定升序），下一页从该坐标之后继续；禁止 OFFSET。游标作用域 = 端点 `GET /api/td/transfers` + accounts + 日期口径（指定 `date` = 该日期；缺省 = 当前交易日文本；**无当前交易日时带 `cursor` → 400**）+ 有效排序 `(sort, dir)`；排序变化 / 跨排序带旧 `cursor` → 400；作用域不符 / 非法游标 → 400；游标校验在空列表早退之前。翻页期间同一记录不重复、不遗漏。
- **降级**：交易库不可用 → 200 `{"available":false,"reason":<code>}`（五码：`not_found` / `schema_mismatch` / `open_failed` / `busy` / `query_failed`，§2.9.8 第一类）；**不读行情库**、不出现 `market_reason`；不返回 5xx、不阻塞单 IO 线程。
- **无帧 / 无镜像**：不注册 WS、不发帧、不写记录镜像；历史 days / accounts 并集见 §2.9.16（含 `transfer_serials`）。

---

#### 2.9.21 银行余额查询

写端点（**仅 admin**）：在入金 / 出金表单内按当前银行字段查询银行可用 / 可取金额 → 写 `dztrader::FRAME_TD_BANK_BALANCE_REQ`（契约 td-account-ops）。响应只表示已写入事件通道；查询结果经 WS `td_bank_balance_rsp` 异步到达（契约 webui-ws §2.2 / §5 第 23 条）。**结果不落库、不进消息中心、不触发资金刷新**。

`POST /api/td/accounts/{account_id}/bank-balance`

请求体 JSON 对象：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `bank_id` | string | 是 | 银行代码；非空且 ≤ 3 字节（CTP `TThostFtdcBankIDType[4]`） |
| `bank_account` | string | 是 | 银行账号；非空且 ≤ 40 字节（CTP `TThostFtdcBankAccountType[41]`） |
| `bank_password` | string | 是 | 银行密码；非空且 ≤ 40 字节（CTP `TThostFtdcPasswordType[41]`）；敏感 |
| `future_password` | string | 是 | 期货资金密码；非空且 ≤ 40 字节（CTP `TThostFtdcPasswordType[41]`）；敏感 |
| `currency_id` | string | 否 | 币种；缺省 `CNY`；若给出须非空且 ≤ 3 字节（CTP `TThostFtdcCurrencyIDType[4]`） |
| `cust_type` | int | 否 | 0=个人（缺省）/ 1=机构；其它值 400 |

- 请求体必须为 JSON 对象；非法 JSON / 非对象 / 字段缺失、类型不符、空串、超长、非法 `cust_type` → 400 `{"error":"bad request"}`（**不带 `code`**）；未知字段忽略；`account_id` 以路径为准（body 同名键忽略）；**无金额 / 方向字段**。密码值不得出现在日志、响应体或错误文案中。

**预检顺序**（失败不写帧）：

1. 仅 admin：非 admin → 403 `{"error":"admin required","code":"admin_required"}`。
2. 请求体校验（上面）：非法 → 400 `{"error":"bad request"}`（不带 `code`）。
3. 装配：`td domain` 未装配 → 503 `{"error":"td domain unavailable"}`（不带 `code`）。
4. **账户在线守卫**（与 §2.9.18 / §2.9.19 同一实现，契约 `td_session_guard.h`）：注册表降级 → 503 `{"error":"account registry unavailable"}`；账户未登记 → 404 `{"error":"account not found","code":"account_not_found"}`；目标网关非 Running → 409 `{"error":"td gateway not running","code":"gateway_not_running"}`；账户不在线（非 Ready）→ 409 `{"error":"account offline","code":"account_offline"}`；写通道不可用 → 503 `{"error":"shm writer not available"}`。**暂停交易（`trading_paused`）不阻止银行余额查询**。
5. **每账户单在途**：该账户已有在途查询 → 409 `{"error":"bank balance query in progress","code":"bank_balance_busy"}`。
6. 分配正整数 `request_id`（dzweb 进程内唯一，返回调用方并写入帧）→ 写 `dztrader::FRAME_TD_BANK_BALANCE_REQ`；写帧失败 → 503 `{"error":"shm write failed"}`（不带 `code`）并**立即释放**该账户在途占用。

**响应**：

- 成功：200 `{"ok":true,"request_id":<正整数>}`——只表示已写入事件通道，不等待柜台结果、不读数据库。
- 结果由 WS `td_bank_balance_rsp`（payload = `dztrader::platform::BankBalanceRsp` 10 字段）表达：成功 `error_id==0` 且 `bank_use_amount` / `bank_fetch_amount` 为数值、`time` 为查询时间（`-1` 显示 `—`）；失败 `error_id!=0`（CTP 错误码或 td 本地失败 1），两金额为 null，`time` 取 OnRtn 的解析值、无 CTP 时间字段时（OnRsp 错误 / OnErrRtn / 本地失败）为 `-1`。`error_msg` 非空时优先展示，缺失时前端用带错误码的中文兜底；10 秒未收到结果只显示「结果未确认」且**不自动重试**；请求超时按「结果不明」处理，不得断言失败或自动重试（§1 客户端超时规则）。

**约束**：

- **每账户单在途 + 10 秒超时清理**：dzweb 维护每账户至多一笔在途（`account_id → request_id`）；仅当收到该账户的 `dztrader::FRAME_TD_BANK_BALANCE_RSP` 且 `request_id` 与在途值匹配时清除占用（`request_id=0` 的无法关联结果原样转发前端忽略、**不清在途**——td 侧在途仍保留到自身 10 秒超时），或由 10 秒超时定时器清除（超时无帧、只清占用）；前端 10 秒未确认后可重新查询（旧查询仍在服务端在途时可能收到 409 `bank_balance_busy`，展示原因后可重试）。
- **结果不落库、不进消息中心、不触发资金刷新**：不写 `trade.db` / `platform.db`、不进资金表、不发 `NOTIFY_UI`；查询结果只经 WS 返回，不构成记录基线。
- **密码安全**：`bank_password` / `future_password` 只在 SHM 帧内明文传输（契约 td-account-ops 安全约束）；HTTP 响应、日志、WS 消息、通知与本地存储不得出现密码明文；日志只记 `account_id` / `request_id` / `error_id` 等非敏感字段。
- 真实柜台余额字段（`BankUseAmount` / `BankFetchAmount` 语义）、币种、权限与返回时序归 #930 的 `⏳` 真机验证项，不由单元测试/假 CTP 测试证明。

---

### 2.10 交易接口进程

交易接口（td 网关，`dztd_*`）是交易账户页的一级对象：进程可**零账户**存在并运行，账户是接口内部配置项（§2.9.7）；接口生命周期由页面显式管理（ADR 0053），与行情源页同构——添加即动态注册 + 启动，不提供持久的「停止但保留」，删除 = 停止 + 移除进程配置条目。接口**未运行时**的「启动进程」入口用于崩溃恢复（与行情源同款）。

| 方法/路径 | 语义 | 帧/生效信号 |
|---|---|---|
| GET `/api/td/gateways/available` | 可用交易接口列表：扫描 App Root 的 `dztd_*` exe（任意已认证用户） | 文件系统扫描 + 进程配置镜像（`added` / `running`） |
| POST `/api/td/gateways/{name}/start` | 添加/启动交易接口（admin）。`name` = 进程名（= exe stem）；body 可选 `{"display_name":…}` | → `REQUEST_PROCESS_CONTROL{Start}`（未注册时 master 动态注册并持久化，契约 process；`display_name` 走配置 patch）；生效信号 = WS `process_config` + `process_status` |
| POST `/api/td/gateways/{name}/stop` | 停止交易接口进程（admin；瞬态，不是持久期望态） | → `REQUEST_PROCESS_CONTROL{Stop}`；生效信号 = WS `process_status` |
| DELETE `/api/td/gateways/{name}` | 移除交易接口（admin）：停止进程 + 删除进程配置条目（master 重启后不再拉起） | → `REQUEST_PROCESS_CONTROL{Remove}`；生效信号：`process_config` 条目消失 = 移除完成的权威信号（契约 process） |
| GET `/api/td/gateways/{name}/auto-login` | 读取该接口的自动登录/登出排程（任意已认证用户） | 读进程镜像的 `auto_login` 域；镜像无该域时 200 + `source:"unavailable"`（网关未运行/尚未上报），**不编造内置默认排程**——默认表是网关知识，dzweb 复制一份必然漂移 |
| PUT `/api/td/gateways/{name}/auto-login` | **RFC 7386 增量**设置排程（admin；UI 发全量）。body `{enabled?, schedules?}`（契约 auto-login 的配置子集，缺失字段沿用当前值） | → `SET_AUTO_LOGIN`（帧头 `instance_id` = 网关进程名）；生效信号 = WS `auto_login` 推送。校验复用 `platform::AutoLoginConfig::validate`（契约 auto-login 的校验唯一真相源），非法 400 `invalid_auto_login`（**body 任意位置出现 `null` 均为非法**）；JSON 解析失败 400 `invalid_json`、非 object 400 `invalid_body`；网关未注册 404 `gateway_not_found` |

**排程是进程级、不是账户级**（契约 auto-login）：一个网关一份排程，登出会断开该网关**全部** session。因此端点挂在网关路径下、不带账户维度；UI 放在接口卡片级而非账户行级。

**`GET .../auto-login` 响应**：200 `{enabled, schedules, source}`；`source` 为 `"mirror"`（实时镜像）或 `"unavailable"`（值未知，UI 必须如实呈现而不是假装空排程）。

**`GET /api/td/gateways/available` 响应**：200，按 `name` 升序：

```json
[
  { "name": "dztd_ctp", "display_name": "CTP 交易接口", "added": true, "running": true }
]
```

| 字段 | 类型 | 说明 |
|---|---|---|
| name | string | 进程名（= exe stem = 接口身份，不可改名） |
| display_name | string | 已注册时取进程配置 `display_name`；未注册时回退 `name` |
| added | bool | 进程配置镜像中存在该 `dztd_*` 条目 |
| running | bool | `process_status` 为 Running |

**预检**（失败时不写帧）：

1. 写端点要求 admin 角色；否则 403 `{"error":"admin required","code":"admin_required"}`。
2. `name` 不是合法的交易接口进程名（不匹配 `dztd_*`，契约 process 命名）→ 400 `{"error":"invalid gateway","code":"invalid_gateway"}`。
3. `start`：目标既未注册、App Root 下也扫描不到同名 exe → 400 `invalid_gateway`（master 的动态注册只接受可扫描到的网关 exe）。
4. `stop` / `DELETE`：目标未注册 → 404 `{"error":"gateway not found","code":"gateway_not_found"}`（`Remove` 不幂等，已移除视为失败）。
5. `DELETE` 的 **guard**：该网关在账户注册表（§2.9.9）中存在任意账户（含已禁用 / 离线）→ 409 `{"error":"gateway has accounts","code":"gateway_has_accounts"}`；注册表降级（`available:false`，无法确认是否为空）→ 503 `{"error":"account registry unavailable"}`（不带 `code`），**不得在无法确认时移除接口**。
6. 写通道不可用：503 `{"error":"shm writer not available"}` / `{"error":"shm write failed"}`（不带 `code`，同 §2.9.7）。

**响应**：200 `{"ok":true}`——仅表示已写入事件通道，**不代表已生效**；成败以 WS `process_config` / `process_status` 为准（契约 process）。

**约束**：

- 接口身份 = 进程名 = exe stem；**不支持原地改名**（改名 = 删除后重新添加）。`display_name` 是进程配置字段，随 `dztraderd.json` 持久化，不是独立实体。
- 接口可零账户存在与运行；账户增删改**不改变**接口进程生命周期（§2.9.7 的写入前置仍是「网关已注册且 Running」，由页面在 Running 时提供账户操作入口）。
- 「停止」是瞬时状态：master 启动时按进程配置无差别拉起（契约 process 启动编排），故 `stop` 不是持久下线手段；持久下线 = `DELETE`。
- `DELETE` 前必须先清空该接口账户（预检 5）：账户配置持久化在接口自身配置文件（契约 td-config §6），进程条目移除不删除该文件——带账户移除会导致重新添加时账户复活，并造成 `account_id` 全局唯一校验窗口（ADR 0045 / 契约 td-config §5）。
- **已知边界（投影窗口）**：预检 5 基于账户注册表**投影**（§2.9.9）判定；预检通过到 `Remove` 下发之间若有另一客户端并发 `AddAccount`，仍可能出现「账户先加、进程后删」→ 重新添加接口时账户复活。这是投影边界而非平台 bug（平台不对跨请求串行化），属 ADR 0045 全局唯一校验窗口的同源已知限制。
- 未运行（Starting / Crashed / Stopped / Stopping）是瞬时 / 异常状态：崩溃按重启策略自动恢复，次数耗尽或 spawn 失败后由页面「启动进程」（本端点 `start`）人工恢复；不得以删除重加作为恢复手段。

前端义务见 §4。

---

### 2.11 数据浏览

「数据管理」页（路由 `/data`，侧边栏导航项）的**数据浏览器**：schema 驱动、按「可浏览表注册表」读取**行情库** `market.db` 的四张平台自有表——`instruments`（合约字典）与 `trading_sessions` / `trading_session_segments` / `auction_windows`（交易小节与集合竞价）。三个 REST 端点，全部直连 SQLite；**不新增任何帧**（不涉及跨进程协议、不占帧号）。

**权限**：两个 GET 端点对**所有已认证用户**可读（已认证由 §1 的全局规则保证，handler 不重复判权限，与 §2.9 读端点同型）；删除端点**仅 admin**（403 `{"error":"admin required","code":"admin_required"}`）。

**只读 + 删行**：**数据浏览器**对数据的写能力**只有删除**；不提供逐行新增、修改与单元格编辑——编辑一律用外部工具（如 DB Browser for SQLite）。（导入子页 `/data/import` 的第三方导入是 §2.12 的**批量补数通道**，不提供逐行编辑能力，也不改变本节浏览 / 删行语义。）删除**不广播** `data_changed`，是 §1「数据变更联动」的**已知例外**（其他客户端不会自动刷新；前端删除成功后自行刷新当前查询）。

**降级与真错误的分界**：读端点读行情库失败走 200 `{"available":false,"reason":<code>}`（与 §2.9.8 同形；**本节三个端点**只有行情库一个故障域，故字段名是 `reason`，取值就是行情库那套 not_found / schema_mismatch / open_failed / busy，**不含 query_failed**）。**删除失败必须是真错误**（4xx/5xx + `code`，见 §2.11.4），不得返回 `{available:false}` 降级体——「删了」与「以为删了」后果不同，降级语义会让用户误判。

#### 2.11.1 OFFSET 深翻页例外与边界

**例外**：本页行查询同时服务两种前端形态——桌面宽窗的**按结果集行号随机定位**（无过滤无排序时行号即表行序，默认按业务键升序；有过滤 / 排序时是结果集内的行序；滚动条映射 `total` 行号，拖到 60% 直接查第 60% 行起的一段）与窄屏的**顺序分页加载**（`offset` 从 0 按 `limit` 递增追加，见 §4）。两者都使用 `LIMIT/OFFSET`，因此本节端点**允许 OFFSET 深翻页**，作用域**仅限本节**：

- 只允许 `market.db` 的上述四张表；
- 只允许当前量级：最大的是 `instruments`（生产实测 29,816 行；第三方导入补历史合约后会继续增长，见 §2.12），其余三张是编译期种子（93 / 343 / 153 行）；3 万行档实测（WAL、2 MB cache、每请求新连接）`LIMIT 200 OFFSET 29000` = 1.11 ms、`COUNT(*)` = 0.01 ms，不需要锚点索引或游标。

**边界**：§1「交易数据端点通用规则」与 §2.9.2 的「禁止 OFFSET 深翻页」**原文不变、继续有效**，仍只约束 §2.9 交易数据列表。那条禁令的事实前提是「百万行 + dzweb 单 IO 线程 + 游标顺序分页」；本页前提不同（小表、行号定位是产品要求），故在本节说明例外，不改通则。**例外不是先例**：将来把 `trade.db`（百万行级）或任何超过 10 万行的表接进注册表，必须另立 ADR 并改用锚点 / 游标方案，不得直接复用本节的 OFFSET。

**深翻页护栏**：行查询在 `total` 超过 100,000 **且** `offset` 达到 100,000 **且** `offset < total` 时拒绝，回 **400** `{"error":"deep offset rejected, add filters first","code":"deep_offset_forbidden"}`，提示先加过滤缩小结果集；`offset >= total` 的请求直接返回空 items，不触发护栏。当前不触发（最大表 29,816 行），是为将来接入大表留的护栏；`limit` 不参与该判据。第三方导入会补入十年退市合约、使 `instruments` 显著增大——**一旦接近 100,000 行，须重新评估本节的 OFFSET 例外**（按 ADR 0078 决策 5「例外不是先例」，提前改用锚点 / 游标而不是抬高阈值）。

#### 2.11.2 表清单

`GET /api/data-browser/tables`——任意已认证用户。

返回可浏览表注册表。无请求参数；除 §1 全局认证的 401 外无其它错误。本端点**只读编译期声明、不打开行情库**，因此不降级（没有 `available` 字段）：

```json
{
  "tables": [
    {
      "name": "instruments",
      "label": "合约信息",
      "deletable": true,
      "empty_hint": "合约字典为空——td 的 sync_instruments 未开启，登录后才会同步",
      "columns": [
        { "name": "instrument_id", "type": "text", "primary_key": true, "not_null": true },
        { "name": "contract_size", "type": "real", "primary_key": false, "not_null": true }
      ]
    }
  ]
}
```

（示例省略了其余表与剩余列。）

| 字段 | 类型 | 说明 |
|---|---|---|
| tables | array\<object\> | 按注册表声明序：`instruments` → `trading_sessions` → `trading_session_segments` → `auction_windows`；四张表全部注册 |
| tables[].name | string | 真实表名（与 DB Browser 对照用） |
| tables[].label | string | 中文标签：合约信息 / 交易小节 / 小节时段 / 集合竞价 |
| tables[].deletable | bool | 该表是否允许删除行（删除端点的权威判据；四张表当前均为 true，字段为将来只读表预留） |
| tables[].empty_hint | string | 可选；表为空时展示给用户的说明（仅合约字典需要——空表可能是柜台未同步、也可能是尚未导入，但都不是页面故障）；缺省时前端显示通用空态 |
| tables[].columns | array\<object\> | 列元数据，顺序 = `TableSchema` 声明序；含平台内部列（与 DB Browser 可见列一致），前端不得过滤或重排 |
| tables[].columns[].name | string | 列名 |
| tables[].columns[].type | string | `text` / `integer` / `real`（列声明类型） |
| tables[].columns[].format | string | 可选；日期列声明：`date`（值 `YYYY-MM-DD`）或 `datetime`（值 UTC ISO8601 `YYYY-MM-DDTHH:MM:SSZ`）；缺省 = 普通列（无日期语义）。当前声明：`instruments.list_date` / `instruments.last_trade_date` 为 `date`（NA 哨兵分别为 `1900-01-01` / `9999-12-31`），`instruments.updated_at` 与 `trading_sessions.created_at` / `trading_sessions.updated_at` 为 `datetime` |
| tables[].columns[].primary_key | bool | 是否主键列（`business_key_columns()`；删除的行标识由它推导） |
| tables[].columns[].not_null | bool | 是否 `NOT NULL`（仅供前端提示，不参与请求构造） |

**列元数据来源**：`dbschema::TableSchema` / `ColumnSchema` 的编译期声明（`instruments_schema()` 与 `trading_session_schemas()`），**不用 `PRAGMA table_info` 运行时反射，前端不硬编码表名与列清单**。新增可浏览表 = 注册表加一条，不改前端。

**日期格式声明**：`format` 由可浏览表注册表补充声明（底层 `ColumnSchema` 仍是 `text`）；前端按 `format` 渲染日期起止控件，不得按列名或表名硬编码日期列。

**展示文案来源**：`label` / `empty_hint` 与 `deletable` 一样只由注册表声明（dzweb 侧 `DataBrowserTable`），前端按字段渲染、**不得按表名硬编码任何文案**；可选字段缺省即不展示该文案（新增可浏览表默认无空态说明）。删除语义不再通过本端点下发（§2.11.5）。

#### 2.11.3 行查询

`GET /api/data-browser/tables/{table}/rows`——任意已认证用户。

参数（query string）：

| 参数 | 类型 | 默认 | 说明 |
|---|---|---|---|
| offset | int | 0 | 结果集起始行号（过滤与排序之后），≥ 0；超过 `total` 返回空 items（不是错误） |
| limit | int | 200 | 单页行数，1–1000；越界或非整数 → 400 |
| sort | string | 业务键 | 排序列名，必须在列元数据内；缺省 = 业务键（`business_key_columns()`）升序 |
| dir | string | asc | `asc` / `desc`，仅在给出 `sort` 时生效 |
| filters | string | 空 | URL 编码的 JSON 数组（见下）；缺省或空数组 = 无过滤 |

**过滤（filters）**：JSON 数组，元素 `{"column": 列名, "op": 运算符, "value": 值}`，多列条件**叠加为 AND**。同一列最多一个条件（重复 → 400）。运算符按列类型与列 `format` 裁剪：

| 列类型 | 运算符 | value |
|---|---|---|
| text（无日期格式） | contains / eq / ne / begins / ends / is_null | 字符串；is_null 省略 value |
| date / datetime（`format` 声明，DB 类型为 text） | ge / le / between | `YYYY-MM-DD` 字符串；between 为 `[low, high]` 两元素数组，闭区间且 low ≤ high |
| integer / real | eq / ne / gt / ge / lt / le / between | JSON number；between 为 `[low, high]` 两元素数组，闭区间且 low ≤ high |

- 文本列（无日期格式）匹配按 **SQLite `LIKE` 语义**（ASCII 大小写不敏感）；用户输入中的 `%` / `_` 按字面量匹配（后端负责转义），不做通配符解释。
- 数值条件 value 必须是 JSON number（字符串 / null / 对象 → 400）；文本条件与日期单值条件（`ge` / `le`）必须是 JSON string，日期 `between` 为 `[low, high]` 两元素字符串数组。
- **日期条件语义**：`date` 按 `YYYY-MM-DD` 文本字典序比较（`ge` → `>=`、`le` → `<=`、`between` → 闭区间）；`datetime` 的 value 仍是 `YYYY-MM-DD`，按 UTC 日界解释——`ge` 比较 `value + "T00:00:00Z"`、`le` 比较 `value + "T23:59:59Z"`、`between` 的 low / high 分别取 `T00:00:00Z` / `T23:59:59Z`（终值含当天全天）。日期值必须是合法日历日；日期值非法或 low > high → 400 `bad request`。
- **NA 哨兵**：`list_date` 的 `1900-01-01`、`last_trade_date` 的 `9999-12-31` 是「无日期」哨兵；对某日期列带任一日期边界（`ge` / `le` / `between`）筛选时排除该列的哨兵值（筛选 `list_date` 排除 `list_date=1900-01-01`，筛选 `last_trade_date` 排除 `last_trade_date=9999-12-31`）；无日期条件时照常返回。
- 未知列名、未知运算符、运算符与列类型不符（含日期列使用范围外运算符）、between 只给一端或 low > high、日期列 / 非文本列传 is_null → 400 `{"error":"bad request"}`（无 `code`，与 §2.9.2 的参数错误同口径）。
- NULL 按 SQL 三值逻辑：值比较运算符（eq / ne / gt / …）**不匹配** NULL 行；文本列用 is_null 显式筛 NULL。

**响应**：200

```json
{
  "available": true,
  "total": 29816,
  "items": [
    { "instrument_id": "rb2601", "exchange_id": "SHFE", "contract_size": 10.0 }
  ]
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| available | bool | true = 行情库可读；false = 降级（此时响应只有 available 与 reason 两个键） |
| total | int | 当前过滤条件下的总行数（与 offset / limit 无关；桌面据此算滚动条比例，窄屏据此显示「已加载 X / 共 N 行」）；与 items 同源 |
| items | array\<object\> | 当前页行：键 = 列名，值按列类型映射（text → string、integer → JSON integer、real → JSON number、NULL → null）；空数组 = 无数据 |

- 排序：`ORDER BY <sort 列或业务键> <dir>`，**末尾恒追加业务键升序作为稳定 tie-break**，保证同一查询的分页无重复、无遗漏。文本排序按 SQLite 默认（二进制）序。
- `offset` 是**结果集**行号而非物理表行号；过滤或排序变化时前端必须把 offset 归零。
- `total` 与分页同条件、每次重算，不做缓存（删除后下一请求自然变小）。

**降级**（200 `{"available":false,"reason":<code>}`）：行情库不可用时响应只有这两个键，不含 items / total。reason 取值 = 行情库那套：not_found（库文件不存在 / 尚未建库）、schema_mismatch（版本不符）、open_failed（打开失败，含只读 / 无法打开）、busy（200 ms 内未取得读锁）。**没有 query_failed**——查询执行失败不是库不可用，见下。前端必须展示降级提示，**不得**用 0 行冒充。

**错误**：

| 状态 | 响应 | 触发 |
|---|---|---|
| 400 | `{"error":"invalid table","code":"invalid_table"}` | table 不在注册表 |
| 400 | `{"error":"bad request"}` | offset / limit / sort / dir / filters 非法（无 `code`） |
| 400 | `{"error":"deep offset rejected, add filters first","code":"deep_offset_forbidden"}` | 深翻页护栏（§2.11.1：`total` > 100,000 且 100,000 ≤ `offset` < `total`） |
| 500 | `{"error":"query failed"}` | 查询执行失败（无 `code`；不是降级——不返回 `{available:false}`） |
| 504 | `{"error":"query timeout, add filters first","code":"query_timeout"}` | 单次查询超过 5 s（服务端中止；3 万行内不会触发） |

服务端在 5 s 处中止慢查询并回 504，前端提示「排序太慢，请先加过滤」；不得无限等待（dzweb 只有单 IO 线程）。

#### 2.11.4 删除行

`POST /api/data-browser/tables/{table}/rows/delete`——**仅 admin**；非 admin → 403 `{"error":"admin required","code":"admin_required"}`。

用 POST 动作端点而不是 `DELETE` + body：行标识集合放在 JSON body（批量删多行），避免 DELETE 请求体在代理 / 客户端被丢弃；也不逐行发请求（批量会变成 N 次写锁）。

**请求体**：

```json
{ "rows": [ { "instrument_id": "rb2601" }, { "instrument_id": "rb2602" } ] }
```

- rows 为非空数组；每个元素是对象，**必须且只能**包含该表的业务键列（`business_key_columns()`：`instruments` 为单列 instrument_id；小节三表为 key，或 key + seq），值类型按列类型。
- 同一业务键重复出现不报错（集合语义，效果发生一次）。
- 单次上限 **1,000 行**，超过 → 400 `{"error":"too many rows, split into batches","code":"too_many_rows"}`。上限依据：一次删除持写锁，需在 15 s 写档与同库读端（200 ms）之间留余量；取值与行查询 limit 上限同档。
- WHERE 由后端按表声明的业务键推导，**前端不拼 SQL 条件**。

**响应**：200 `{"deleted": <int>}`——实际删除行数。deleted 可以小于 rows 长度，甚至为 0（行已被并发删除）：**0 不是错误**，前端刷新当前查询即可。删除在**单事务**内完成；成功后不广播 `data_changed`（见本节开头）。

**错误**（全部为真错误，不得降级）：

| 状态 | 响应 | 触发 |
|---|---|---|
| 403 | `{"error":"admin required","code":"admin_required"}` | 非 admin |
| 400 | `{"error":"invalid table","code":"invalid_table"}` | table 不在注册表或 deletable=false |
| 400 | `{"error":"invalid rows","code":"invalid_rows"}` | body 非 JSON object；rows 缺失 / 非数组 / 空数组；元素缺业务键、多出非业务键列或值类型不符 |
| 400 | `{"error":"too many rows, split into batches","code":"too_many_rows"}` | 单次超过 1,000 行 |
| 503 | `{"error":"market db unavailable","code":"store_unavailable","reason":<code>}` | 行情库不可用（not_found / schema_mismatch / open_failed / busy；其中 busy = 15 s 写档内未取得写锁，与读端「200 ms 内未取得读锁」同名不同档）；**不**返回降级体，也不创建或重建库 |
| 500 | `{"error":"delete failed","code":"delete_failed"}` | 事务执行或提交失败（结果未知：前端不得声称删除成功） |

**审计日志**：每次删除必须记日志，含表名、请求行数、实际删除行数、操作人；请求记 WARN（安全敏感操作），成功再记 INFO；失败记 WARN / ERROR 并带 code。格式遵循仓日志规范（小写英文开头、无句号、`prose | k=v`，`scripts/check_log_format.py` 机械校验）。

#### 2.11.5 写入路径与数据一致性

- **dzweb 直写 `market.db`**：这是 dzweb 对该库的首次写入，`market.db` 的写入者从 2 个（master 建库 / 播种、td 写合约）变为 3 个（ADR 0078），再由第三方导入增加第 4 个写入者——数据提供商工具在子进程里写 `instruments`（ADR 0082，端点见 §2.12；dzweb 自身**仍不写合约表**）。删除连接使用 **15 s 写档** `sqlite3_busy_timeout`（ADR 0073 决策 2 的写者档）；**只读路径的 200 ms 档不变**。
- **dzweb 仍不得建库或改名重建**（ADR 0073 决策 4 的边界不变）：行查询遇库不存在 / 版本不符只降级，删除只回 503；创建、播种与「改名保留 + 新建」仍只有 master 能在启动期执行。
- **删除语义不对称（必须写清）**：
  - `instruments` 的删除效果**按行的来源分档**：td 写入的行是**尽力而为**——td 下次全量同步会把它 upsert 回来（`build_upsert_sql` 语义写死）；导入补进来的**退市合约行** td 不会写回（td 只返回在市合约），删除接近持久，但**再次导入同一批历史会重新插入**。契约与 UI 都不得说成「永久删除」。
  - 三张小节表的删除是**持久的**：播种门禁按表判定、四张表齐全时 master 启动对 `market.db` 零写入；只有整张表缺失才重建并重新播种，**已删的行不会下次启动被种子复活**。
  - **以上语义是契约事实，但不再有 UI 载体**：前端不展示逐表删除语义提示（表对象的承载字段已删除，#734），删除确认框只展示**中性通用提示**——不得声称「删除后不可撤销」（该说法对 `instruments` 两种来源都不严格成立：td 行会被下次同步写回、导入的退市行要重新导入才恢复），也不得按表名硬编码逐表文案。
- **第三方导入写同一张表（先后覆盖关系）**：数据提供商工具按 ADR 0082 写 `instruments`，与 td 写入、本页删行共享同一张表；先后次序是**最后写入者胜**（同键整行 upsert）。td 下次全量同步会把在市合约行覆盖回柜台值（含 `gateway`），因此导入对在市合约的改写只维持到该次同步；退市合约行不会被 td 触碰（契约 instrument §2.1）。导入的成功/回滚语义在 §2.12，且与本节删除一样**不广播 `data_changed`**。
- 本页不提供新增 / 修改 / 单元格编辑。「删掉整张表 → 重启 master」是重新生成小节数据的唯一可靠入口（用外部工具删表，不经本页）。
- 删除是**低频 admin 操作**；写入者 4 个时 15 s 写档仍足以容纳锁竞争（ADR 0073 实施依据：20 写者才在 15 s 档下开始失败；删除与导入都是低频 admin 操作，ADR 0082 决策 4）。

**不新增任何帧**：本节端点都是 REST + SQLite 直连，不涉及跨进程协议、不需要 WS 广播（删除不推 `data_changed`）。

前端义务见 §4。

### 2.12 导入（第三方数据提供商）

「数据管理」的**第三方导入子页**（路由 `/data/import`；提供商凭据在 `/data/providers`，#846 拆页）：admin 手动从数据提供商（v1 只有掘金量化）拉取合约元数据，暂存后预览、再提交或取消。它**不是采集通道**——主力合约来源仍是 CTP 登录同步，导入是应急 / 补历史 / 修库手段（ADR 0082 决策 5）。

`market.db` 的写库动作全部由数据提供商工具在子进程中完成（ADR 0082 决策 1/3）；dzweb 只做「**写 `platform.db` 的批次头与批次状态**、读暂存与合约表、spawn 子进程、转发结果」，对 `market.db` 仍然**只读**（ADR 0078 决策 1 的边界不变）。本组端点**不新增任何帧**、不占帧号；dzweb 与子进程之间不引入帧协议（ADR 0078 已否决该形态）。

**权限**：批次与预览读端点 = 所有已认证用户**且仅限本人创建的批次**（属主语义见下）；写端点（创建 / 提交 / 取消 / 提供商配置）**仅 admin**（403 `{"error":"admin required","code":"admin_required"}`），其中提交 / 取消**还要求是批次属主**。**提供商配置读端点同样仅 admin**——它返回凭据的脱敏投影，凭据仅 admin 可见（#812 用户故事「仅 admin 才能看到和修改提供商凭据」）；#812「读 = 已认证」只覆盖批次与预览，配置读取不适用。

**批次状态机**：fetching（取数中）→ ready（就绪）→ committing（提交中）→ committed（已提交）；另有终态 discarded（已放弃，用户取消）、abandoned（已淘汰，gc 回收）、failed（失败）。非法状态迁移必须回明确错误（见各端点错误表）。批次头与暂存行住在 dzweb 的 `platform.db`（ADR 0082 决策 2）；暂存表的列定义从 `instruments` 表 schema 声明机械派生，并在启动时断言两张表列集合一致（实现票 #818）。

**端点一览**：

| 方法 / 路径 | 语义 | 权限 |
|---|---|---|
| GET `/api/data-import/providers` | 提供商目录 + 当前配置（凭据脱敏） | admin |
| PUT `/api/data-import/providers/{provider}` | 写提供商配置（字段级 merge） | admin |
| POST `/api/data-import/batches` | 创建批次并触发取数（异步） | admin |
| GET `/api/data-import/batches` | 最近批次列表（刷新后恢复在途批次用） | 已认证，仅本人批次 |
| GET `/api/data-import/batches/{batch_id}` | 批次详情 + 预览 | 已认证，仅属主 |
| POST `/api/data-import/batches/{batch_id}/commit` | 提交（暂存应用到合约表） | admin + 属主 |
| POST `/api/data-import/batches/{batch_id}/cancel` | 取消（只删暂存，合约表不动） | admin + 属主 |

**批次属主与可见性（#838）**：批次头带创建者标识 `created_by`（`platform.db` 的 `data_import_batches` 可空列，值 = 创建时 JWT 主体 `user_id` 原样落库）。属主是**端点级硬边界**，不是展示提示：

- **可见性**：`GET /batches` 只返回**当前用户创建的**批次（`limit` 在属主过滤之后生效），不泄露他人批次的存在与 ID；`GET /batches/{batch_id}` 只允许属主。
- **可操作性**：提交 / 取消要求 admin **且**属主。
- **非属主**：详情 / 提交 / 取消一律 403 `{"error":"batch not owned","code":"batch_not_owned"}`。判定**先于**状态机、版本比对、预览重算与「结果未确认」核对——非属主拿不到批次状态 / 预览 / 失败分类，也永远不会触发子进程。
- **无接管**：v1 **不提供**显式接管，也不做隐式接管（不因超时、不因同为 admin、不因批次在途过久而转移属主）。要接手另一个 admin 的在途批次，只能等属主取消 / 提交，或由运维用命令行工具处理（命令行不受本属主语义约束，见下条）。
- **系统 / CLI 批次**：`dzdp_*` 命令行直接创建（不带 `--batch-id`）的批次没有登录用户，`created_by` 为 **NULL**。这类批次对**所有** REST 用户都**不可见、不可操作**（与「属主是别人」同一 403 响应）——**NULL 不等于「所有人可用」**。CLI 的 `fetch` / `commit` / `discard` / `gc` 按批次号工作，**不做属主过滤**：命令行是受信运维路径，不是 REST 用户会话。
- **遗留行**：`created_by` 是 #838 新增的可空列，既有部署里的旧批次迁移后同为空 → 按上一条处理（批次是短生命周期数据：暂存由 gc 回收、批次头行保留；合约表不受影响）。这类行对 REST 永久失效，不会在后续迁移中自动认领。
- 属主比较是**字节相等**（JWT 主体原样落库、原样比较，不做大小写折叠或别名归一）。
- `created_by` 是**服务端内部字段，不出现在 REST 响应投影**（v1）：列表已按属主过滤、详情只可能是自己的批次，该字段对客户端没有信息量；新增接管能力时必须先改本节契约。

#### 2.12.1 提供商与配置

`GET /api/data-import/providers`（**仅 admin**）返回提供商目录与当前配置。`token` **始终脱敏为 `"****"`**，任何响应都不返回明文。

```json
{
  "providers": [
    {
      "id": "gm",
      "name": "掘金量化",
      "status": "configured",
      "config": { "token": "****", "endpoint": "192.168.0.20:7001" },
      "config_error": null,
      "sdk_version": "3.9.10",
      "product_classes": ["futures", "option", "equity", "fund", "bond"],
      "disabled_product_classes": [
        { "id": "index", "reason": "not imported in this release" },
        { "id": "concept", "reason": "no matching product class value" }
      ],
      "exchanges": ["SHFE", "DCE", "CZCE", "CFFEX", "INE", "GFEX", "SSE", "SZSE", "BSE"],
      "scopes": ["latest", "trading_day"],
      "modes": ["fill_gaps", "overwrite"]
    }
  ]
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| providers | array\<object\> | 编译期提供商注册表声明序；v1 只有 gm |
| providers[].id | string | 提供商标识，也是配置键与 `gateway` 后缀（`dzdp_<id>`，v1 即掘金量化的 dzdp_gm） |
| providers[].name | string | 展示名 |
| providers[].status | string | 三档状态，**服务端下发的事实**（前端不自行推导）：`configured` = 配置完整可用（token 与 endpoint 均非空）；`unconfigured` = 文件缺失 / 字段为空，尚无可用配置；`corrupt` = 配置文件读取（含缺失时的自愈落盘）或解析失败 |
| providers[].config | object / null | 凭据配置的脱敏投影；`unconfigured` / `corrupt` = null，token 恒为 `"****"` |
| providers[].config_error | string / null | 仅 `status=corrupt` 非 null：保留的损坏原因（配置文件路径 + 解析 / 字段类型错误说明，**不含 token 明文**），供运维定位 |
| providers[].sdk_version | string / null | 实际加载的提供商 SDK 版本（供排查时对齐版本）；SDK 缺失 = null |
| providers[].product_classes | array\<string\> | 可导入的**请求品类**（平台品类字典值；v1 掘金 = futures / option / equity / fund / bond）。它是请求侧的可选集，**不等于**行级 `product_class`：提供商按行类型码判定的证券细分（`etf` / `cb` / `repo` 等）出现在导入行上、但不作为请求 token（契约 instrument §6） |
| providers[].disabled_product_classes | array\<object\> | **不可导入**的品类及原因 `{id, reason}`，**服务端下发的事实**：`id` 一般是品类字典值（如 `index`），字典无对应值的提供商侧品类用其短名（如概念板块 `concept`）；`reason` 是英文短句，只陈述**真实**原因（本期不覆盖 / 无对应字典值），不得再出现「没有合约语义字段」这类已被实测推翻的断言。前端按目录禁用；原因由服务端下发，前端不得硬编码品类清单或与事实不符的说明，如需本地化只能是等价翻译、不得新增断言 |
| providers[].exchanges | array\<string\> | 可导入的交易所（**平台注册表值**；v1 = 国内六所 + `SSE` / `SZSE` / `BSE`）。取数时由提供商映射层转成提供商侧名称（`SHSE → SSE`，其余同名；契约 instrument §5），不是把平台 id 直接传给提供商 |
| providers[].scopes | array\<string\> | 支持的范围种类（见 §2.12.2） |
| providers[].modes | array\<string\> | 支持的模式：补缺 / 覆盖（字段语义见契约 instrument §4.2） |

**目录三数组是服务端事实，前端不硬编码**：`product_classes` / `disabled_product_classes` / `exchanges` 的内容由提供商注册表决定，前端只按目录渲染与禁用，不按品类 / 交易所名写死分支；新增或移除品类、交易所不改 REST 形状。禁用品类的 `reason` 必须与事实相符——旧文案「没有合约语义字段」已被真机探针推翻（证券行同时有 `price_tick` 与 `multiplier`，#843），不得复活。

**「配置损坏」与「未配置」是两个不同状态，不得合并**：前者表示配置文件存在但读失败 / 解析失败（此时**禁止**回落默认值，原因经 `config_error` 保留），后者表示确实没有可用配置。状态是逐条目的服务端事实：每个 `providers[]` 条目按自己的提供商投影，`config` 只投影给 `config.provider` 与条目 `id` 相同的提供商（不匹配 = `unconfigured`，一家提供商的配置不会显示到另一家的行上）。

**配置真相源**：独立配置文件（与交易接口配置同构：**明文存储、上报 / 序列化路径脱敏、仅 admin 可读写**；文件缺失时由进程自动生成默认值，仓库不保留模板文件）。REST 读取是投影。读端点**不因配置损坏而失败**（整页仍可用于查看其它提供商与定位原因），损坏只体现在该条目的 `status` / `config_error` 上。

`PUT /api/data-import/providers/{provider}`（**仅 admin**）写配置，请求体字段级 merge、缺失字段保留旧值：

```json
{ "token": "…", "endpoint": "192.168.0.20:7001" }
```

- `token` **缺失 / 空串 / `"****"` 均表示保留旧值**（与契约 td-config 的密码占位符同口径；用户真实 token 恰为 `"****"` 时无法经本端点设置）。
- 响应 200：`{"ok":true,"config":{…},"status":"configured"}`（config 为回读的脱敏配置，形状同 providers[].config；`status` 同为服务端回读事实——保存校验要求 token 非空、endpoint 合法，故成功保存后恒为 `configured`，前端不得自行推导）。配置在**下一次取数**时生效（取数子进程启动时读取），不需要重启 dzweb。
- 写端点遇到既有配置文件不可读 / 非法时回 500，**不静默回落默认值**——凭据是运维资产，静默清空 / 覆盖比明确报错更危险（与契约 td-config §6 的「非法即致命」同口径）；此时旧文件保持原样。读端点的损坏态处理见上（三档 `status`）。

**错误**：

| 状态 | 响应 | 触发 |
|---|---|---|
| 403 | `{"error":"admin required","code":"admin_required"}` | 非 admin |
| 400 | `{"error":"invalid provider","code":"invalid_provider"}` | PUT 的 provider 不在提供商目录 |
| 400 | `{"error":"bad request"}` | token / endpoint 类型或长度非法（无 `code`） |
| 500 | `{"error":"provider config failed","code":"provider_config_failed"}` | PUT 的配置文件读 / 写失败（**确定失败**：旧配置保持不变）；GET 仅服务端装配错误走这一行——配置损坏不在此列，见 `providers[].status` |

#### 2.12.2 创建批次

`POST /api/data-import/batches`（**仅 admin**）创建批次并触发取数。取数在数据提供商工具的子进程中执行（分钟级），端点**不等待取数完成**。

```json
{
  "provider": "gm",
  "product_classes": ["futures", "option"],
  "exchanges": ["CZCE", "SHFE"],
  "scope": { "kind": "latest" },
  "mode": "fill_gaps"
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| provider | string | 必填，提供商 id |
| product_classes | array\<string\> | 必填且非空；元素必须属于 providers[].product_classes |
| exchanges | array\<string\> | 必填且非空；元素必须属于 providers[].exchanges |
| scope | object | 必填；见下 |
| mode | string | 必填：fill_gaps（补缺）/ overwrite（覆盖）（契约 instrument §4.2） |

**scope 必须显式二选一**（两个语义**不得共用一个默认参数**）：

- `{"kind":"latest"}`：**最新截面**——返回提供商全部历史合约（**含已退市**）。
- `{"kind":"trading_day","date":"YYYY-MM-DD"}`：**指定交易日存活的合约集合**；date 格式非法或形状不符 → 400 invalid_import_request。

日期越出账号授权范围属**参数问题**（可重试：收窄范围），由取数子进程识别并把批次置 failed，错误分类随批次详情返回；不得把它误报成权限故障。

**品类与级联**：只选期权品类时，若某期权行的标的既不在本批暂存、也不在目标库，该行会被**整行拒绝**（原因 underlying_unresolved，见 §2.12.3）；补历史期权链时须同时选期货品类或先导入标的。**例外**：会被《帧契约：合约信息》§5.1 第 1 条改写的退市郑商所标的不能「先导入」，其期权链须与标的**同批**导入（判定口径见《帧契约：合约信息》§5.1）。

**响应**：202

```json
{ "batch_id": 7, "status": "fetching", "created_at": "2026-12-12T08:00:00Z", "poll_after_ms": 1000 }
```

- 202 只表示**批次已创建、取数在跑**，不是导入完成；前端按 poll_after_ms 轮询 `GET …/batches/{batch_id}`——这就是「正在处理中」语义的可轮询标识。
- 并发：允许多个批次同时存在（可并行补不同品类 / 交易所），同一提供商的多个批次互不干扰。

**创建者 = 属主**：批次头写入 `created_by`（本次请求的 JWT 主体，见 §2.12 属主段）。该值不接受请求体传入、也不响应回传；它决定本批次之后的可见性与可操作性。202 响应形状不变。

**错误**（全部为**确定失败**：不产生任何合约表写入）：

| 状态 | 响应 | 触发 |
|---|---|---|
| 403 | `{"error":"admin required","code":"admin_required"}` | 非 admin |
| 400 | `{"error":"bad request"}` | 请求体缺失 / 非法 JSON / 字段类型错 / 数组为空（无 `code`） |
| 400 | `{"error":"invalid import request","code":"invalid_import_request"}` | provider / 品类 / 交易所 / mode / scope 不在允许集或形状非法 |
| 409 | `{"error":"provider not configured","code":"provider_not_configured"}` | 提供商配置缺失或不可用 |
| 503 | `{"error":"staging unavailable","code":"staging_unavailable","reason":<code>}` | `platform.db` 暂存不可用（not_found / schema_mismatch / open_failed / busy）；批次未创建 |
| 502 | `{"error":"provider process failed to start","code":"provider_spawn_failed"}` | 取数子进程启动失败；批次行已置 failed 供追溯，合约表未动 |

#### 2.12.3 批次列表、详情与预览

`GET /api/data-import/batches`（已认证）返回**当前用户创建的**最近批次，按 batch_id 倒序；`limit` 默认 20、上限 100（在属主过滤之后生效）：

```json
{ "batches": [ { "batch_id": 7, "provider": "gm", "status": "ready", "mode": "fill_gaps", "created_at": "…", "updated_at": "…" } ] }
```

`GET /api/data-import/batches/{batch_id}`（已认证）返回批次详情；**仅属主可读**（非属主 403 `batch_not_owned`，判定先于状态机、预览重算与「结果未确认」核对）；`ready` 批次附带**预览**：

```json
{
  "batch": {
    "batch_id": 7,
    "provider": "gm",
    "status": "ready",
    "mode": "fill_gaps",
    "request": { "product_classes": ["futures", "option"], "exchanges": ["CZCE"], "scope": { "kind": "latest" } },
    "created_at": "…", "updated_at": "…",
    "summary": null,
    "failure": null,
    "skipped": { "virtual_contract": 659 }
  },
  "preview": {
    "insert": 120,
    "fill": 340,
    "unchanged": 29000,
    "reject": 5,
    "fill_fields": [ { "column": "instrument_name", "rows": 320 } ],
    "reject_reasons": [ { "code": "field_invalid", "field": "price_tick", "rows": 3 } ],
    "rejects": [ { "instrument_id": "MA601", "reason": "invalid field: price_tick" } ],
    "market_version": "…",
    "computed_at": "…"
  }
}
```

| 字段 | 说明 |
|---|---|
| batch.status | 状态机当前值 |
| batch.request | 创建时的请求参数原样回显 |
| batch.summary | 只对 committed 给出四个终态计数（形状同 preview）；其余状态为 null |
| batch.failure | 最近一次失败的分类（fetch 侧或 commit 侧，见下）；无失败为 null；结果未确认时也会有值 |
| batch.skipped | 映射期的**跳过统计**（object / 省略）：`{原因码: 行数}`，只列实际发生的原因（行数 ≥ 1）；无跳过 = **省略该键**（不写 `{}`、不写 `null`），`fetching` 阶段也可不出现。原因码是**独立固定词表**（与拒绝词表不共用）：`unsupported_exchange`（提供商交易所名未映射 / 未登记）、`virtual_contract`（虚拟 / 连续合约）、`unsupported_product_class`（该行类型码无对应品类字典值，或该细分本期不覆盖）、`missing_instrument_id`（行内取不到原生代码）、`option_type_unresolved`（期权看涨 / 看跌判定不出）。**词表闭合**：`batch.skipped` 的键只能是这五码之一，实现不得写入兜底 token 冒充原因（无法归类的行也必须归到具体码）。**跳过 = 映射期未进暂存**，与「拒绝」（进了暂存但落库被拒）是两个事实、两个数字。跳过统计**随批次落库**、刷新后仍可回看——不得只存在于取数子进程的 stdout |
| preview | 只在 ready 时出现；无该 key = 该状态没有预览 |
| preview.insert / fill / unchanged / reject | 将新增 / 可补 / 无变化 / 拒绝的行数。补缺模式下 fill = 有字段可填的已存在行数；覆盖模式下 fill = **值将发生替换**的已存在行数 |
| preview.fill_fields | 按列聚合的行数：补缺模式 = 可填的列；覆盖模式 = 在已存在行上将被替换的列及行数 |
| preview.reject_reasons | 拒绝原因分类计数，code 取值固定为：field_invalid（字段非法 / A 类缺失）、field_too_long（超长）、namespace_mismatch（命名空间不一致）、product_id_unresolved（无法重建）、underlying_unresolved（期权标的不可判定）、date_unresolvable（到期年推不出）；可选 field 指明字段，rows 为行数 |
| preview.rejects | 拒绝明细（前 100 条；超出按分类计数看，不回传全量以控制响应大小） |
| preview.market_version | **库版本令牌**（不透明字符串）：提交时必须原样带回；任何影响预览内容的合约表写入都应使它变化 |
| preview.computed_at | 预览计算时刻（UTC ISO8601；每次读取详情时重算并更新） |

**跳过与拒绝分开呈现（不得合并）**：`batch.skipped` 与 `preview.reject` / `batch.summary.reject` 描述不同事实——前者是映射期未进暂存，后者是进了暂存但整行落库被拒。**映射期能判定的失败一律进 `batch.skipped`，不占用拒绝词表**；拒绝词表只描述落库期失败（`preview.reject_reasons` 的固定取值不因品类 / 交易所扩容而增加，A 类字段缺失仍由 `field_invalid` + `field` 表达，例如静态快照有、日频快照无的证券行缺 `contract_size` → `field_invalid` + `field=contract_size`，它属**拒绝**不属跳过）。

**暂存 0 行时必须可区分**：`batch.skipped` 出现 = 跳过导致；`batch.skipped` 不出现 = 提供商在该请求范围内确实没有数据。界面不得把两种情况都说成「无数据」。

**失败批次的错误分类**（batch.failure.code，供前端给出**可操作**提示；不并入 §2.11 的降级码族）：invalid_credentials（令牌无效 / 未配置，去配置页修正）、provider_unreachable（终端地址连不通）、no_data_permission（账号无此数据包权限，**不重试**、直接降级）、scope_exceeded（日期超出账号授权范围，**可重试：收窄范围**）、rate_limited（提供商流控，重试需退避）、provider_error（其余提供商侧失败）、internal_error（本地异常）；commit 侧：commit_rolled_back（提交事务明确回滚）、commit_unconfirmed（提交结果未确认，见 §2.12.4）。**参数问题（scope_exceeded）与能力缺失（no_data_permission）必须分开报**——混为一谈会把可修的参数问题误报成权限故障，或让人对无权限的请求反复重试。

`ready` 批次的预览**不落库、不缓存**：每次读取详情时按当前合约表与暂存行重算（3 万行量级为百毫秒级），market_version 与 computed_at 随之更新。因此 **409 preview_stale 的恢复路径就是重新 GET 详情**（拿到新令牌）→ 用户确认 → 再提交；不存在「固化预览永远过期」的死循环。

**降级不冒充成功**：暂存不可用 → 503 `{"error":"staging unavailable","code":"staging_unavailable","reason":<code>}`（同 §2.12.2）；预览需要读合约表，行情库不可用 → 503 `{"error":"market db unavailable","code":"store_unavailable","reason":<code>}`（reason 取值同 §2.11.4：not_found / schema_mismatch / open_failed / busy）。**不得返回 0 行或空预览冒充结果**。批次不存在 → 404 `{"error":"batch not found","code":"batch_not_found"}`；批次存在但属主不是当前用户（含 CLI / 遗留无属主批次）→ 403 `{"error":"batch not owned","code":"batch_not_owned"}`。列表与详情都**不得**把无属主批次当作公共批次返回。

#### 2.12.4 提交

`POST /api/data-import/batches/{batch_id}/commit`（**仅 admin 且仅属主**）把暂存应用到合约表。提交由数据提供商工具在子进程中执行，**单事务**：失败则合约表一行不改、暂存仍在可重试（ADR 0082 决策 5）。

请求体：

```json
{ "market_version": "…" }
```

- market_version **必填**，取自已看过的预览。dzweb 提交前重算库版本并与它比对：不一致 → 409（预览过期，**确定失败、未写库**），前端必须重新拉预览，**不得直接重试提交**——这是「不基于过期预览盲改库」的唯一防线。
- 状态迁移：只允许 ready → committing → committed。**属主判定先于状态判定，状态判定先于版本校验**：非属主一律 403（不进入状态机，也不触发子进程）；对 committed 批次重复提交是**幂等**的（200 + 既有 summary，不产生二次改动，不再要求 market_version 与当前库一致）；discarded / abandoned / failed → 400（确定失败）；fetching / committing → 409（正在处理中，见下表）。
- 写库用 **15 s 写档** `sqlite3_busy_timeout`（ADR 0073 决策 2 的写者档）；等锁超时归 `store_unavailable`（reason=busy，**确定失败**：未写任何行）。
- **失败后的批次收敛**（不写清则「可重试」不可执行）：
  - **确定失败**（commit_rolled_back / preview_stale / invalid_batch_state / 404 / 503）：批次回到 `ready`，暂存保留；再提交前必须重新取预览（market_version 已变）。
  - **结果未确认**（commit_unconfirmed）：批次留在 `committing`。dzweb 在**下一次读取批次详情或执行 gc 时**核对结果：能确定已提交 → 置 `committed` 并补 summary；能确定未提交 → 置 `ready`（暂存保留）；仍无法判定 → 保持 `committing` 并在 batch.failure 标 commit_unconfirmed，由运维人工核对 `market.db` 后决定重试（重试前重新预览）。长期停在 `committing` 的批次由 gc 先核对再收敛，**不得静默删暂存**。

**响应**：200

```json
{ "batch_id": 7, "status": "committed", "summary": { "insert": 120, "fill": 340, "unchanged": 29000, "reject": 5 }, "committed_at": "…" }
```

提交成功后经**既有通知通道**推一条汇总通知（各计数 + 拒绝原因分类；不新增帧、不建新表）；**不广播 `data_changed`**（与 §2.11 数据浏览器删除同一已知例外——前端收到成功响应后自行刷新数据浏览器查询）。

**错误与三种失败语义**——必须区分，**不得把「结果未确认」说成成功**：

| 语义 | 状态 | 响应 | 触发 | 前端义务 |
|---|---|---|---|---|
| **确定失败** | 400 | `{"error":"invalid batch state","code":"invalid_batch_state"}` | 批次处于 discarded / abandoned / failed | 展示原因；只能重建批次 |
| **确定失败** | 400 | `{"error":"bad request"}` | 请求体非法 / 缺 market_version（无 `code`） | 按通用失败处理 |
| **确定失败** | 403 | `{"error":"batch not owned","code":"batch_not_owned"}` | 批次存在但属主不是当前用户（含 CLI / 遗留无属主批次）；**判定先于状态机与版本校验** | 展示不属主；不得重试 |
| **确定失败** | 404 | `{"error":"batch not found","code":"batch_not_found"}` | 批次不存在 | 展示不存在 |
| **确定失败** | 409 | `{"error":"preview is stale, re-preview required","code":"preview_stale"}` | 库版本与预览不符 | 重新拉预览后再提交，**不得自动重试提交** |
| **确定失败** | 500 | `{"error":"commit rolled back","code":"commit_rolled_back"}` | 工具**明确报告**事务未生效（已回滚）；不能确定是否生效时一律归 commit_unconfirmed，不得报 commit_rolled_back | 展示失败；批次回到 ready，重预览后可重试 |
| **确定失败** | 503 | `{"error":"staging unavailable","code":"staging_unavailable","reason":<code>}` 或 `{"error":"market db unavailable","code":"store_unavailable","reason":<code>}` | 暂存或行情库不可用 | 展示原因，按退避重试 |
| **结果未确认** | 504 | `{"error":"commit result unconfirmed","code":"commit_unconfirmed"}` | 提交已发起但没拿到确定结论（子进程超时 / 异常退出 / 退出码不可判） | **不得声称成功、不得自动重试**；文案只说「结果未确认」，先 GET 批次详情核对状态 |
| **结果未确认** | 500 | `{"error":"commit result unconfirmed","code":"commit_unconfirmed"}` | 同上（非超时的不可判形态，如子进程无退出码） | 同上 |
| **正在处理中** | 409 | `{"error":"batch is being processed","code":"batch_busy","status":"fetching\|committing","poll_after_ms":1000}` | 批次正在取数或提交 | 按 poll_after_ms 轮询详情，**不得连续重发写请求** |

#### 2.12.5 取消

`POST /api/data-import/batches/{batch_id}/cancel`（**仅 admin 且仅属主**）。取消**只删该批次的暂存行，合约表一行不动**。属主判定先于状态判定：非属主一律 403 `batch_not_owned`，不进入状态机、不删任何行。

- 允许状态：ready / failed → 清理暂存、状态置 discarded；discarded / abandoned 重复取消**幂等**（200，实际清理行数可能为 0）。
- committed → 400 `{"error":"invalid batch state","code":"invalid_batch_state"}`（已写入的数据不能靠取消回滚）；fetching / committing → 409 `{"error":"batch is being processed","code":"batch_busy"}`（正在处理中）。在途取数**不提供中止**：批次会自然进入 ready / failed，长期停在 fetching 的由 gc 回收为 abandoned。
- 响应 200：`{"batch_id": 7, "status": "discarded", "discarded_rows": 360}`（discarded_rows = 实际清理的暂存行数）。
- 错误：403 `{"error":"admin required","code":"admin_required"}`；403 `{"error":"batch not owned","code":"batch_not_owned"}`（批次存在但属主不是当前用户，含 CLI / 遗留无属主批次）；404 `{"error":"batch not found","code":"batch_not_found"}`；503 `{"error":"staging unavailable","code":"staging_unavailable","reason":<code>}`（**确定失败**）；500 `{"error":"discard result unconfirmed","code":"discard_failed"}`（**结果未确认**：暂存是否清干净未知，不得声称已删除，先查批次详情）。
- 取消成功后**不广播 `data_changed`**（同 §2.11 例外）。

**审计日志**：创建 / 提交 / 取消必须记日志，含批次号、提供商、模式、操作人、各计数；请求记 INFO，失败记 WARN / ERROR 并带 code。格式遵循仓日志规范（小写英文开头、无句号、`prose | k=v`，`scripts/check_log_format.py` 机械校验）。

### 2.13 用户偏好（按用户存储）

按用户保存的小型结构化偏好。与 §2.7 系统设置的区别：系统设置是**进程级 / 管理员级**配置（改一次影响所有用户），本节是**每个用户各一份**、只影响本人界面的偏好。当前消费者是八张数据密集表的列状态（§4「列定制」）与其余原生表格 / 数据浏览器的本地列宽页条（只存浏览器本地）；服务端只承载八表列状态中上行同步的 `order` / `visible`，列宽（含数据浏览器、其余原生表格及固定核心列的本地列宽）只存浏览器本地、不经本节。固定核心列（持仓合约代码 / 持仓差值 / 账户净仓 / 策略净仓、委托合约、资金账户）不进入列设置、不可隐藏 / 调整列顺序（行排序见 §4「行排序」；固定核心列可参与行排序），其列宽同样只存浏览器本地、不上行 `widths`；行排序状态按页面标识 + 用户只存浏览器本地、不上行、不跨设备（§4「行排序」）。存储形状刻意做成通用键值，后续同类偏好复用同一张表与同一个端点。

**权限**：任意**已认证**用户可读写**自己**的偏好。路径里没有用户标识，服务端一律以 JWT 主体（当前实现 = 用户名）为键，因此不存在「读别人偏好」的路径；未认证由全局 JWT advice 拦成 401（§1）。

| 方法/路径 | 语义 |
|---|---|
| GET `/api/user/preferences/{key}` | 读取当前用户某个已登记偏好键；不存在也是 200（`value=null`） |
| PUT `/api/user/preferences/{key}` | 以合并补丁写入当前用户某个已登记偏好键；200 回读投影 |

**存储**：`platform.db` 的 `user_preferences`（`user_id` / `pref_key` / `value_json` / `version` / `updated_at`，主键 `(user_id, pref_key)`）。DB 为真相源（§3）。`version` 是该偏好的**结构版本号**，由服务端按已登记键维护（当前只有 `table-column-state` = 1）；`updated_at` 为最后成功写入的 UTC ISO 8601 时间。

**GET 响应**（200）：

```json
{ "ok": true, "key": "table-column-state", "value": {}, "version": 1, "updated_at": "2026-12-14T12:34:56Z" }
```

- 无该行时 `value=null`、`updated_at=null`，`version` 仍为**当前结构版本**——客户端据此区分「空配置」与「旧版本结构」。
- 行版本落后于当前结构版本时，原样返回存储值与**存储的版本号**（不代客户端迁移）。

**PUT**：body 必须是 JSON 对象，作为该偏好值的**合并补丁**，语义同 RFC 7386：对象递归合并、数组与标量整体替换、`null` 删除该字段；未提供字段保留旧值。首次写入从空对象开始。**存储行版本落后于当前结构版本时不得把新结构合并进旧结构**：从空对象重新开始合并并写入当前版本（旧结构按不可解释丢弃，不做猜测式迁移）。

成功 200，**回读投影**（形状同 GET，`value` 为合并后的完整值）；`version` 由服务端决定，请求不得指定。

**已登记键 `table-column-state`**（列定制的跨设备部分，§4）：值为「页面标识 → 该页面的同步字段」：

```json
{ "trading-data:orders": { "order": ["price", "qty"], "visible": ["price"] } }
```

- `pageId`：`trading-data:orders` / `trading-data:trades` / `trading-data:positions` / `trading-data:funds` / `trading-data:transfers` / `dashboard:orders` / `dashboard:funds` / `dashboard:positions`（顺序 / 显隐跨设备同步）；`data-browser:<表名>`（数据浏览器本地列状态，仅列宽本地、不上行；`<表名>` 取自可浏览表注册表，§2.11.2）；其余原生表格只接列宽（本地模式、无显隐 / 列顺序调整、不上行、无列设置对话框；行排序仅限八张数据密集表）：`strategy:list`（策略页策略表）、`trading-accounts:interface-accounts`（交易账户卡片账户表）、`trading-accounts:transfer-serials`（出入金「当日流水」表）、`market-sources:frontends`（行情源前置表）、`risk:pause`（暂停交易 / 强制登出表）、`risk:stats-accounts`（报撤单统计账户表）、`risk:threshold-inputs`（阈值设置表）、`risk:threshold-alerts`（越限预警表）（#1179 交易与策略面）；`monitor:clock-servers`（系统监控时钟服务器表）、`user-management:users`（用户管理用户表）、`user-management:blacklist`（黑名单表）、`user-management:whitelist`（白名单表）、`user-management:login-history`（登录历史表）、`logs:error-aggregate`（日志分析错误聚合表）、`logs:level-control`（日志级别控制表）（#1180 管理与监控面）。清单的唯一真相源是各表组件；服务端只校验形状，不硬编码页面集合。
- `order` / `visible`：列 `key` 的字符串数组，元素不得重复、不得为空串；两者都是可选字段（合并补丁可只带一个）。数组顺序即用户顺序；`visible` 是 `order` 的子序列由客户端保证，服务端不强制。
- **`widths` 不参与同步**：任何页面对象里出现 `widths`（或其它未登记字段）→ 400。列宽只存浏览器本地（§4）。
- 上限（防滥用）：整个值序列化后 ≤ 64 KiB；页面数 ≤ 64；每个数组 ≤ 256 项；`pageId` / 列 `key` ≤ 128 字节（ASCII 标识符下与字符等价；按字节计更严格）。

**错误表**：

| 语义 | 状态 | 响应 | 触发 |
|---|---|---|---|
| 确定失败 | 400 | `{"error":"invalid preference key","code":"invalid_preference_key"}` | `{key}` 不是已登记偏好键（GET / PUT 同） |
| 确定失败 | 400 | `{"error":"bad request"}` | body 非法 JSON / 非对象 / 超过上限 / 合并后值不符合该键形状（含 `widths`）；**无 `code`**（与 §2.12.1 字段校验同口径） |
| 确定失败 | 500 | `{"error":"preference store failed","code":"preference_store_failed"}` | platform.db 读 / 写失败，或已存 `value_json` 损坏无法解释——**明确报错，不静默回落成空配置** |

**冲突与同步语义**：无版本前置条件（无 If-Match），**最后写入者赢**；同一 `(user_id, key)` 的写入按到达顺序串行落库（dzweb 单 IO 线程），不做冲突提示、不广播 `data_changed`、不新增帧。跨设备语义是「另一台设备改的，下次加载生效」，不承诺实时。成功响应是合并后的服务端值；客户端不据此做冲突裁决（最后写入赢，响应仅供核对 / 调试）。

### 2.14 策略与策略控制台

策略是可管理的独立对象：策略 ID 唯一并直接用于展示与帧身份（不写 `display_name`），**由入口文件名派生**（规则以契约 process `dztrader::FRAME_REQUEST_STRATEGY_REGISTER` 与契约 strategy §身份边界为唯一真相源），术语见 `GLOSSARY.md`；策略条目字段、期望运行态 `enabled` 与生命周期语义见契约 process。本节定义 REST 入口、响应形状、校验与错误表；WS 消息语义见契约 webui-ws，真相源归属见 §3，前端义务（含状态文案映射）见 §4。

**权限**：策略列表与状态（`GET /api/strategies`）对所有登录用户开放（读）；策略内容（入口源码、配置、简介、日志、控制台历史与实时输出）、策略路径浏览（`GET /api/strategies/path-browse`）、策略文件工作区（全部文件浏览 / 预览 / 下载 / 编辑 / 上传 / 新建 / 重命名 / 删除 / 恢复 / 审计查询）与输入、订阅、保留配置写操作全部仅 admin（服务端校验，非前端隐藏）；写操作仅 admin；`GET /api/strategy-console/config` 登录用户可读。非 admin 访问本节 admin 端点回 403 `{"error":"admin required","code":"admin_required"}`（§1）。所有带 `{id}` 的路径端点限定策略类别：目标不存在或不是策略条目（如网关 / 内部进程条目）一律 404 `{"error":"strategy not found","code":"strategy_not_found"}`。

| 方法/路径 | 权限 | 语义 | 帧/生效信号 |
|---|---|---|---|
| GET `/api/strategies` | 任意已认证 | 全部已注册策略（含 `enabled=false`）的条目元数据（不含文件内容）+ 实时状态；200 `{"items":[...]}`，按 `name` 升序 | 读 `process_config` / `process_status` 镜像（不新建真相源）；由 `RTN_PROCESS_CONFIG` / `RTN_PROCESS_STATUS` 更新 |
| GET `/api/strategies/path-browse?path=<绝对路径>` | admin | 只读路径浏览（管理员路径选择器用；任意绝对路径列目录与条目类型、无黑名单 / 白名单；不提供写能力、不写审计、不走帧；详见下文「路径浏览」） | 读磁盘（不走帧） |
| POST `/api/strategies` | admin | 预校验后请求注册策略条目；202 `{"request_id": <int>}` | → `REQUEST_STRATEGY_REGISTER`（帧 payload 见契约 process）；结果经 `RTN_STRATEGY_REGISTER` → WS `strategy_register_result {request_id, ok, code?, error?}`（契约 webui-ws）；成功后 `process_config` / `process_status` 全量推送完成界面刷新 |
| PATCH `/api/strategies/{id}` | admin | 修改策略条目可改元数据（ProcessConfig 增量 patch）；200 `{"ok":true}` | → `SET_PROCESS_CONFIG`（target=策略 ID）；生效信号 = WS `process_config` 全量 |
| POST `/api/strategies/{id}/start` | admin | 启动策略（`Start`：置 `enabled=true` 并持久化，语义见契约 process） | → `REQUEST_PROCESS_CONTROL`（`Start`，target=策略 ID）；结果经 `RTN_PROCESS_STATUS` / `RTN_PROCESS_CONFIG` → WS `process_status` / `process_config` |
| POST `/api/strategies/{id}/stop` | admin | 停止策略（`Stop`：置 `enabled=false` 并持久化，语义见契约 process） | → `REQUEST_PROCESS_CONTROL`（`Stop`，target=策略 ID）；结果经 `RTN_PROCESS_STATUS` / `RTN_PROCESS_CONFIG` → WS `process_status` / `process_config` |
| DELETE `/api/strategies/{id}` | admin | 移除策略（停止运行中进程并只删配置条目，不删磁盘文件） | → `REQUEST_PROCESS_CONTROL`（`Remove`，target=策略 ID）；条目从 WS `process_config` 消失 = 移除完成的权威信号 |
| GET `/api/strategies/{id}/file?kind=entry_source\|config\|readme` | admin | 旧快捷入口（映射到策略文件工作区同一实现）：读取登记入口源码（`exe`）/ 配置（`config_path`）/ 简介（`readme_path`）的文本；200 `{"content": <string>, "truncated": <bool>, "etag"?: <string>}`；二进制 → 400 `not_text_file`；`kind=config` > 1 MiB → 413 `config_too_large` | 读登记路径（不走帧）；`kind=config` 带 `etag` |
| GET `/api/strategies/{id}/file/stat?kind=entry_source\|config\|readme` | admin | 旧快捷入口（同一实现）：登记文件元数据（形状同工作区 `stat`；文本带 `etag` / `encoding` / `line_ending`） | 读登记路径（不走帧） |
| GET `/api/strategies/{id}/file/download?kind=entry_source\|config\|readme` | admin | 旧快捷入口（同一实现）：登记文件原始字节流式下载，支持单段 `Range`（同工作区 download） | 读登记路径（不走帧） |
| PUT `/api/strategies/{id}/config` | admin | 受控保存策略配置文件（可编辑判定 + 语法校验 + etag 乐观并发 + 原子写；与工作区保存同一实现，并产生版本快照与审计（已随 #1316 落地））；200 `{"ok":true, "etag": <新 etag>}` | 读进程镜像的权威字段判定可编辑条件（不走帧） |
| GET `/api/strategies/{id}/logs` | admin | 列出登记 `logs_dir` 下的 `*.log` 普通文件；200 `{"items":[{"name","size","mtime"}]}` | 读登记目录（不走帧） |
| GET `/api/strategies/{id}/logs/content?name=<file>` | admin | 读取 `logs_dir` 下指定 `*.log` 尾部约 256 KiB（按行对齐）；200 `{"content": <string>, "truncated": <bool>, "offset": <int>, "length": <int>, "size": <int>}` | 读登记目录（不走帧） |
| GET `/api/strategies/{id}/logs/download?name=<file>` | admin | 读取 `logs_dir` 下指定 `*.log` 原始字节流式下载，支持单段 `Range` | 读登记目录（不走帧） |
| GET `/api/strategies/{id}/files?path=&show_hidden=0\|1` | admin | 策略文件工作区：列目录（缺省根；隐藏文件默认不列）；200 `{path, state, shortcuts, entries}` | 读磁盘（不走帧） |
| GET `/api/strategies/{id}/files/stat?path=` | admin | 工作区：单个文件 / 目录元数据；200 同 entry + 文本 `etag` / `encoding` / `line_ending` | 读磁盘（不走帧） |
| GET `/api/strategies/{id}/files/content?path=&offset=&limit=&tail=` | admin | 工作区：读取文本内容（日志尾部 / 分段 / 其它文本 ≤1 MiB）；200 `{content, mode, offset, length, size, truncated, etag, encoding, line_ending}` | 读磁盘（不走帧） |
| PUT `/api/strategies/{id}/files/content` | admin | 工作区：保存已有文本文件（body `{path, content, etag, confirm?}`；配置目标复用配置保存规则）；200 `{"ok":true, "etag": <新 etag>}` | 写磁盘（worker；不走帧） |
| POST `/api/strategies/{id}/files/upload?path=&confirm=0\|1` | admin | 工作区：原始字节上传（body 非 JSON，≤4 MiB；新目标 201，替换 200） | 写磁盘（worker；不走帧） |
| GET `/api/strategies/{id}/files/download?path=` | admin | 工作区：原始字节流式下载，支持单段 `Range`（200 / 206）；写审计（已随 #1316 落地） | 读磁盘（worker；不走帧） |
| POST `/api/strategies/{id}/files/create` | admin | 工作区：新建空文件 / 目录（body `{path, kind}`；两态皆可）；201 `{"ok":true,"path"}` | 写磁盘（worker；不走帧） |
| POST `/api/strategies/{id}/files/rename` | admin | 工作区：同目录重命名（body `{path, name, confirm?}`；只改文件名，目录规则同文件）；200 `{"ok":true,"path": <新根相对路径>}` | 写磁盘（worker；不走帧） |
| POST `/api/strategies/{id}/files/delete` | admin | 工作区：删除文件 / 目录（body `{path, confirm?}`）；删除进回收站并写备份元数据与审计，响应仍严格 `{"ok":true}`（无 `backup_id`） | 写磁盘（worker；不走帧） |
| GET `/api/strategies/{id}/files/trash` | admin | 工作区：回收站 / 历史版本条目（按 `id` 倒序）；200 `{"items":[...]}`（已随 #1316 落地） | 读备份元数据（`platform.db`；不走帧） |
| POST `/api/strategies/{id}/files/restore` | admin | 工作区：从备份 / 回收站恢复（body `{backup_id, target?}`）；200 `{"ok":true,"path"}`（已随 #1316 落地） | 写磁盘 + 备份（worker；不走帧） |
| GET `/api/strategies/{id}/files/audit?before_id=&limit=` | admin | 工作区：文件操作审计查询（按 `id` 倒序游标分页）；200 `{"items":[...],"next_cursor"}`（已随 #1316 落地） | 读 `platform.db` 审计表（不走帧） |
| GET `/api/strategies/{id}/console/io?before_id=&limit=` | admin | 按 `id` 游标分页读取策略库中的策略 I/O 历史（最新在前）；200 可用信封见下 | 只读查询 `$DZTRADER_HOME/db/strategy.db`（不走帧） |
| POST `/api/strategies/{id}/console/input` | admin | 向 `state=Running` 的策略发送控制台输入；200 `{"ok":true}` | → `UI_INPUT`（帧头 `instance_id`=策略 ID，payload=content）；回显 = WS `strategy_output`（`direction="in"`，仅订阅连接，契约 webui-ws） |
| GET `/api/strategy-console/config` | 任意已认证 | 读取策略控制台保留配置（全量四字段对象）；镜像未就绪按 §2.8 先例回 503 | 读镜像 `strategy_console_config`（契约 process）；由 `RTN_STRATEGY_CONSOLE_CONFIG` 更新 |
| PUT `/api/strategy-console/config` | admin | 设置策略控制台保留配置（全量四字段对象）；200 `{"ok":true}` | → `SET_STRATEGY_CONSOLE_CONFIG`；生效信号 = WS `strategy_console_config`（契约 webui-ws） |

**策略列表**（`GET /api/strategies`，任意已认证）：

- 数据源 = 进程 `process_config` / `process_status` 镜像（不新建真相源）；响应不含任何文件内容（入口源码、配置、简介、日志走本节策略文件工作区 / 快捷入口端点）。
- 200 `{"items":[...]}`，按 `name` 升序；列表含全部已注册策略（含 `enabled=false`）。
- item = ProcessConfig 策略字段 + 实时状态字段：
  - 配置字段：`category`（恒为 `"strategy"`）/ `name`（派生策略 ID）/ `exe` / `kind`（派生）/ `md_source` / `work_dir` / `args` / `env` / `restart` / `enabled`；可选 `python` / `config_path` / `readme_path` / `logs_dir`。
  - 状态字段：`state` / `pid` / `restart_pending` / `message`（取 `process_status` 镜像；`restart_pending` 为 master 权威值）。
- 不出现 `display_name`（策略条目不以展示名区分，策略 ID 即身份）。

**路径浏览**（`GET /api/strategies/path-browse?path=<绝对路径>`，admin；ADR 0102；已随 #1379 落地）：

- **定位**：策略管理表单「路径选择器」的只读服务端文件系统浏览端点。**只读、不提供写能力、不写审计、不走帧**；**不设任何路径黑名单或白名单**（含 `$DZTRADER_HOME` 的系统数据目录与系统配置目录也可列；路径与权限由操作者自负）。不改变策略文件工作区 `/files` 端点的根相对路径与 containment / 符号链接 / 系统路径规则（工作区仍不开放任意绝对路径输入）。
- **权限**：仅 admin；非 admin 403 `{"error":"admin required","code":"admin_required"}`（§1）。
- **请求 query**：`path` 可选 string；绝对路径（POSIX `/…`、Windows `C:\…` 或 UNC）。缺省 / 空串：POSIX 默认起点 `/`（列 `/` 的 entries）；Windows 不进入某盘，响应 `path:null`、`entries:[]`，由 `roots` 选盘。非法（非绝对路径、含 NUL 等）→ 400 `invalid_path`；`path` 指向普通文件而非目录 → 400 `invalid_path`（调用方传目录）；不存在 / 不可访问 → 404 `file_not_found`；仅 OS 权限不足 → 403 `file_forbidden`（**仅文件系统权限拒绝，不是路径黑名单**）；其它读目录失败 → 500 `{"error":"path browse failed"}`（**无 `code`**）。不新增任何错误码。
- **请求示例**：`GET /api/strategies/path-browse?path=/data/strategies`（缺省 / 空串的值见上）。
- **响应 200**：

```json
{
  "path": "/data/strategies",
  "parent": "/data",
  "roots": ["/"],
  "entries": [
    { "name": "stg_demo", "path": "/data/strategies/stg_demo", "kind": "dir" },
    { "name": "stg_demo.py", "path": "/data/strategies/stg_demo.py", "kind": "file" }
  ]
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| path | string\|null | 当前目录绝对路径；Windows 缺省起点（未选盘）为 null |
| parent | string\|null | 上级绝对路径；根 / 盘符根 / `path:null` 时为 null |
| roots | array\<string\> | POSIX：`["/"]`；Windows：本机存在的盘符根（`C:\` 等，字母升序，支持切盘） |
| entries | array\<object\> | 目录**全部**条目（含隐藏项、无任何过滤 / 黑名单），按 `name` 升序；`kind` = `file` / `dir`（符号链接按目标类型归类；悬空链接与非文件 / 目录节点不列出）；`path` 为条目绝对路径 |

- 无 `show_hidden` / 模式过滤 / 写能力 / 搜索 / 收藏。

**错误码表**：

| 状态 | 响应 | 触发 |
|---|---|---|
| 403 | `{"error":"admin required","code":"admin_required"}` | 非 admin |
| 400 | `{"error":"invalid path","code":"invalid_path"}` | `path` 非绝对路径 / 含 NUL / 指向普通文件而非目录 |
| 404 | `{"error":"file not found","code":"file_not_found"}` | 目标目录不存在 / 不可访问 |
| 403 | `{"error":"file forbidden","code":"file_forbidden"}` | 仅 OS 权限不足（不是路径黑名单） |
| 500 | `{"error":"path browse failed"}` | 其它读目录失败（无 `code`） |

**注册策略**（`POST /api/strategies`，admin）：

- 请求体为 JSON 对象；非法 JSON → 400 `invalid_json`，非对象 → 400 `invalid_body`。
- 接受策略条目字段：`exe` / `work_dir` / `args` / `env` / `restart` / `md_source` + 可选 `python` / `config_path` / `readme_path` / `logs_dir`（字段语义与缺省见契约 process）。**不接受** `name` / `kind` / `enabled` / `category` / `display_name`（策略 ID 与 `kind` 由 `exe` 派生），出现即 → 400 `invalid_strategy_entry`。
- 路径字段限制放开（ADR 0102；已随 #1379 落地）：`work_dir` / `config_path` / `readme_path` / `logs_dir` 出现时只要求非空字符串，**不做路径内容校验**（不拒绝 `..`、不拒绝指向入口 exe、不拒绝指向 `dztraderd.json` / `webui.json` / 系统配置目录）；`exe` 仍要求存在且可执行、`python` 仍要求存在且可执行；直接写入 `dztraderd.json` 的路径同样不受限。工作区访问层既有根 containment / 系统路径规则不变（见下文「策略文件工作区」）。
- 预校验明显非法输入（失败时不写帧）：由 `exe` 文件名派生的策略 ID 非法（空、超长、非法字符/结构、Windows 设备名、系统保留名/前缀）→ 400 `invalid_strategy_id`；条目字段缺失 / 形状非法、出现 `name` / `kind` → 400 `invalid_strategy_entry`；`exe` 不存在 / 不可执行 → 400 `entry_not_executable`；`md_source` 未注册 → 400 `md_source_not_registered`；显式 `python` 不存在 / 不可执行 → 400 `python_not_executable`；重名（对镜像预检，按 ASCII 小写比较）→ 409 `strategy_exists`。
- 通过则生成正整数 `request_id`、写 `REQUEST_STRATEGY_REGISTER`，返回 **202** `{"request_id": <int>}`。校验权威在 master（镜像预检可能过期，并发注册在 master 侧拒绝）：最终结果经 `RTN_STRATEGY_REGISTER` 转 WS `strategy_register_result {request_id, ok, code?, error?}`（发给发起 `POST /api/strategies` 的用户的已连接 WS 连接，同用户多连接都收到；按 `request_id` 关联，契约 webui-ws）；失败时 `code` 取 `invalid_strategy_id` / `strategy_exists` / `invalid_strategy_entry` / `entry_not_executable` / `md_source_not_registered` / `python_not_executable` / `config_persist_failed`（见契约 process）；成功时同时以 `process_config` / `process_status` 全量推送完成界面刷新（不得把 202 当作注册成功）。
- 写事件通道失败 → 503（无 `code`），请求未到主进程。

**修改元数据**（`PATCH /api/strategies/{id}`，admin）：

- 目标必须为已注册策略（否则 404 `strategy_not_found`）；请求体为 JSON 对象，非法 JSON → 400 `invalid_json`，非对象 → 400 `invalid_body`。
- body 为 ProcessConfig 增量 patch（RFC 7386；语义与契约 process 的 `SET_PROCESS_CONFIG` 同源；可选字段 `python`/`config_path`/`readme_path`/`logs_dir` 空串=清除）。仅接受 `args` / `env` / `restart` / `md_source` / `work_dir` / `python` / `config_path` / `readme_path` / `logs_dir`；出现 `name` / `exe` / `kind` / `enabled` / `category` / `display_name` 任一 → 400 `immutable_field`。
- 路径字段（`work_dir` / `config_path` / `readme_path` / `logs_dir`）只要求非空字符串，不做路径内容校验（ADR 0102；已随 #1379 落地；不拒绝 `..`、入口文件、`dztraderd.json` / `webui.json` 或系统配置目录）；`python` 仍要求存在且可执行。
- 通过则写 `SET_PROCESS_CONFIG`（target=策略 ID），返回 200 `{"ok":true}`——**仅表示已写事件通道，不代表已生效**；生效以 WS `process_config` 全量为准。
- 主进程侧校验失败 / 持久化失败按总则 §8 四件套（旧值回推 + `NOTIFY_UI`；失败语义见契约 process 的 `SET_PROCESS_CONFIG`），不以 HTTP 4xx 回传；客户端不得用 200 判定成功。
- 写事件通道失败 → 503（无 `code`）。

**启动 / 停止 / 移除**（`POST /api/strategies/{id}/start`、`POST /api/strategies/{id}/stop`、`DELETE /api/strategies/{id}`，admin）：

- 限定策略类别：目标不存在或非策略条目 → 404 `strategy_not_found`。
- 分别写 `REQUEST_PROCESS_CONTROL`（`Start` / `Stop` / `Remove`，target=策略 ID）；语义见契约 process：`Start` 置 `enabled=true` 并持久化、`Stop` 置 `enabled=false` 并持久化、`Remove` 停止运行中进程并只删配置条目不删磁盘文件。
- 返回 200 `{"ok":true}`（**仅表示已写事件通道**）；结果走既有 `RTN_PROCESS_STATUS` / `RTN_PROCESS_CONFIG` → WS `process_status` / `process_config`（`Remove` 以 `process_config` 中条目消失为完成权威信号）。
- 写通道不可用 → 503（无 `code`）。

**文件读取快捷入口**（`GET /api/strategies/{id}/file?kind=entry_source|config|readme`、`GET /api/strategies/{id}/file/stat?kind=...`、`GET /api/strategies/{id}/file/download?kind=...`，admin；旧端点映射到策略文件工作区同一实现，ADR 0099）：

- 仅访问策略条目登记的路径：入口源码 = `exe`、配置 = `config_path`、简介 = `readme_path`；前端只传策略 ID 与 `kind`，不传任意路径；旧端点不是独立读取器（`/file` 文本内容、`/file/stat` 元数据、`/file/download` 原始字节下载，均走策略文件工作区同一实现）。
- 校验：`kind` 非 `entry_source|config|readme` 三值之一 → 400 `invalid_file_kind`；策略不存在或非策略条目 → 404 `strategy_not_found`；未登记对应路径 → 404 `file_not_registered`；登记路径在磁盘上不存在或不可读 → 404 `file_not_found`；路径规范化后越出登记路径（`..` 逃逸、符号链接 / 重解析点逃逸）、指向系统配置文件（`dztraderd.json`、`webui.json`、系统配置目录）或系统数据目录、或 `config` / `readme` 目标指向入口文件本身（即使旧配置已登记；入口源码 `kind=entry_source` 读取不在此限）→ 403 `file_forbidden`；打开时校验目标未被替换（句柄 / fstat 或等价）。
- 入口 `exe` 可读取元数据并下载；`/file` 读取二进制（原生 exe）→ 400 `not_text_file`（不再把原生 exe 当文本返回乱码）；文本入口（如 `.py`）按文本读取；入口 exe 文本保存仍禁止（403 `file_forbidden`，见工作区）。
- `/file` 200 响应 `{"content": <string>, "truncated": <bool>, "etag"?: <string>}`；`kind=config` 带 `etag`（由 mtime+size 或等价派生）；其余 `kind` 可带工作区同源 `etag`。`/file/stat` 返回工作区 `stat` 同形 entry（文本含 `etag` / `encoding` / `line_ending`）；`/file/download` 返回原始字节流（响应头、`Range` 与错误码同工作区 download）。
- 单次文本读取上限 1 MiB：非 `config` 的 `kind` 超出返回前 1 MiB 并 `truncated:true`；`config` 例外——超出不得截断后供编辑，返回 413 `config_too_large`。
- 简介（`readme_path`）返回原始 Markdown 文本；安全渲染是前端义务（§4）。

**配置保存**（`PUT /api/strategies/{id}/config`，admin；与策略文件工作区对登记配置路径的保存为同一实现）：

- 请求体 `{"content": <string>, "etag": <string>}`；非法 JSON → 400 `invalid_json`；非对象、缺字段或字段类型错 → 400 `invalid_body`。
- 目标必须为已注册策略（否则 404 `strategy_not_found`）；未登记 `config_path` → 404 `file_not_registered`；登记路径在磁盘上不存在或不可读 → 404 `file_not_found`；路径边界、系统配置文件 / 系统数据目录与入口文件保护 → 403 `file_forbidden`（入口文件不得作为配置保存目标）。
- 可编辑条件**仅按后端权威字段**判定：仅当 `enabled=false && state=Stopped`，或 `state=Crashed && restart_pending=false` 才允许保存；否则 409：`restart_pending=true` → `code=restart_pending`（优先）；其余不可编辑（`state ∈ {Starting, Running, Stopping}`，或 `enabled=true && state=Stopped`）→ `code=strategy_running`。
- `etag` 与当前配置 `etag` 不一致（乐观并发）→ 409 `etag_mismatch`；仅当可编辑条件满足才继续做 etag 与内容校验。
- 保存前校验（失败不落盘）：大小上限 1 MiB，超出 → 413 `config_too_large`；按登记的 `config_path` 扩展名校验格式——`.json` / `.toml` / `.ini` / `.yaml` / `.yml` 做语法校验，`.txt` 只校验 UTF-8 / 非二进制 + 大小，XML 及未知扩展名 → 400 `unsupported_config_format`；语法错误 → 400 `invalid_config_syntax`，尽可能附加 `line` / `column`（1 起始）与可读原因（`error` 文本）。
- 写盘用原子写（临时文件 + rename）；成功 200 `{"ok":true, "etag": <新 etag>}`；成功保存前保留旧版本快照并写审计；读取既有配置超过 1 MiB（无论 `GET .../file?kind=config`、`GET .../files/content?path=<config>` 还是保存前读取）→ 413 `config_too_large`（不得截断后编辑）。可编辑判定 / 门禁 / 语法校验 / 1 MiB / etag / 原子写只有这一份实现，工作区不另写第二套（ADR 0099 决策 4）。

**日志**（`GET /api/strategies/{id}/logs`、`GET /api/strategies/{id}/logs/content?name=<file>`、`GET /api/strategies/{id}/logs/download?name=<file>`，admin）：

- 只展示并读取登记 `logs_dir` 下的 `*.log` 普通文件；未登记 `logs_dir` → 404 `file_not_registered`；策略不存在或非策略条目 → 404 `strategy_not_found`；`logs_dir` 下仅 `*.log` 可读的既有规则保留。
- 列表 200 `{"items": [{"name": <file>, "size": <int>, "mtime": <string>}]}`（按 `name` 升序；`mtime` 与 `/api/logs/files` 同口径、ISO 8601 UTC）；无 `.log` 文件时 `items` 为空数组。
- 内容读取：`name` 必须是 `*.log` 单文件名（含路径分隔符、`..` 或非 `.log` 后缀 → 400 `invalid_log_name`）；不存在 → 404 `log_not_found`；规范化后越出 `logs_dir`（含符号链接逃逸）或指向系统配置 → 403 `file_forbidden`。
- 内容响应 `{"content": <string>, "truncated": <bool>, "offset": <int>, "length": <int>, "size": <int>}`：默认只读文件尾部约 256 KiB（按行对齐），`truncated` 表示是否省略了更早内容；完整文件可经 `GET .../logs/download?name=` 流式下载（支持单段 `Range`，响应头与错误同工作区 download）。
- 日志作为策略文件工作区的只读视图 / 固定快捷入口（`key:"logs"`、`kind:"log_dir"`）；首期只做 REST 列表 + 尾部内容读取 + 手动刷新 + 下载，**不提供实时 tail**；主进程转发的策略标准输出 / 错误仍留在主进程日志作为兜底。
- **策略 I/O 不是日志**：控制台历史来自策略库 `strategy_io` 表（策略 I/O 记录），不是策略 `logs_dir` 下的 `*.log`，也不是主进程日志；三者互不替代。

**策略文件工作区**（ADR 0099；只读浏览 / 预览 / 下载已随 #1313 落地，文本编辑 / 保存 / ETag 冲突已随 #1314 落地，文件管理与传输隔离已随 #1315 落地，审计 / 备份与回收站已随 #1316 落地，同目录重命名与行内 ⋯ 菜单已随 #1380 落地）：

- **形态与宿主**：管理员通过策略页打开非模态「策略文件工作区」浮窗（`FloatingWindow`，独立 `storageScope` `dzstrategyfiles`，跨路由常驻、单实例；宿主挂 App 顶层，参照策略控制台宿主模式）。旧 520px「查看内容」Modal 退役；原「源码 / 配置 / 简介 / 日志」四个入口变为工作区内的固定快捷入口 / 只读视图，不保留第二套可编辑 UI。界面义务见 §4。
- **权限与预检顺序**：全部端点仅 admin（非 admin 403 `admin_required`）。预检顺序固定：admin 403 `admin_required` → 策略目标 404 `strategy_not_found` → 查询 / 请求体形状 400（`invalid_json` / `invalid_body`）→ 路径 400 `invalid_path` / 403 `file_forbidden` → 目标存在 404 `file_not_found` → 状态门 409 `strategy_read_only`（配置目标保留 `restart_pending` / `strategy_running`）→ 确认门 409 `confirmation_required` → `etag_mismatch` 409 / 大小 413（`config_too_large` / `file_too_large`）→ IO 500（配置写失败保留既有 500 无 `code`；其它 `file_write_failed` 带 `code`）。写操作提交 worker 前按规范化目标路径登记应用层写目标占用（rename 占源路径 + 目标路径，delete / create / upload / save / config 占目标；同一路径有在途写含排队 → 409 `file_busy`，不依赖 OS 锁）；上传在 query 形状校验后先校验 body >4 MiB（413 `file_too_large`，不占传输槽），再占目标写占用与 `max_concurrent_transfers` 传输槽（满 → 429 `too_many_transfers`）；传输超时 → 504 `{"error":"transfer timeout"}`（无 `code`，WARN 日志；transfer 与 background 任务都受 `transfer_timeout_sec` 约束；控制台 3 端点保持同步不迁池）。错误不泄漏未授权路径。
- **根与快捷入口**：文件树根 = 策略 `work_dir`（缺省入口 `exe` 父目录，即运行期策略 home，契约 process）；工作区不开放任意绝对路径输入。已登记 `exe` / `config_path` / `readme_path` / `logs_dir` 若在根外，作为固定快捷入口（`shortcuts`：`key` = `entry_source` / `config` / `readme` / `logs`，`label` = 入口源码 / 配置 / 简介 / 日志，`kind` = `file` / `log_dir`，`in_root` 布尔，`registered` 布尔；`path` 仅根内条目为根相对路径，根外快捷入口不返回绝对路径；仅已登记项出现，`entry_source` 恒有）；根内登记文件在树中可见并固定显示（`registered:true`）。
- **路径安全**：路径参数为根相对 POSIX 路径（`/` 分隔、无前导 `/`；列目录根用空串）；拒绝绝对路径、盘符、UNC、`\`、NUL、空段、`.` / `..` 段、控制字符、>4096 字节 UTF-8、每段含 `< > : " | ? *`、每段以 `.` / 空格结尾、Windows 保留设备名（CON / PRN / AUX / NUL / COM1..9 / LPT1..9，大小写不敏感、可带扩展名）（400 `invalid_path`）。符号链接 / 重解析点不跟随（列目录可标 `type:"symlink"`；直接访问 / 下载 / 写入一律 403 `file_forbidden`）；规范化后必须仍在根内（containment）；禁止把系统数据目录（`configs` / `db` / `shm` / `logs` / `cache` / `flow` 等）作为根内可浏览区域；删除 / 重命名根路径 → 403 `file_forbidden`；重命名新名 `name` 须为单段文件名（不含 `/` 或 `\`、非空、不得 `.` / `..`、遵守上述每段语法，否则 400 `invalid_path`）；写目标可不存在，但父目录必须存在且为目录（缺父目录 → 404 `file_not_found`），目标为符号链接 → 403 `file_forbidden`。
- **权限状态机（应用层门禁，不依赖 OS 锁）**：
  - `writable` 当且仅当 `!enabled && state==Stopped`，或 `state==Crashed && !restart_pending`；其余（`Starting` / `Running` / `Stopping`、`restart_pending=true`、`enabled=true && Stopped`）为 `read_only`。缺状态条目按 `Stopped`（沿用现有 `strategy_status_state`）。
  - **只读（`read_only`）**：可列目录 / `stat` / 文本预览（受限）/ 日志 / 二进制元数据 / 下载 / 新建空文件 / 空目录 / 上传**新文件**（目标不存在）；禁止编辑已有文本、覆盖上传、删除、重命名（同目录）（写类操作 409 `strategy_read_only`）。
  - **可写（`writable`）**：允许对根内所有文件（含入口 exe、日志）文本编辑（文本类）、上传替换（二进制类）、删除、重命名（同目录）、新建、下载；入口 exe 只能二进制上传替换、不能文本保存（`PUT .../files/content` 对入口 exe → 403 `file_forbidden`）；入口 exe 替换保留 POSIX 可执行位 / 权限，使用同目录唯一临时文件原子替换；入口 exe / 已登记文件 / 日志（`logs_dir` 子树与任意 `.log`）的覆盖 / 保存 / 删除 / 重命名等破坏性操作需 `confirm:true`（缺失 → 409 `confirmation_required`；重命名 / 删除时含作为登记路径祖先的目录，重命名源或目标任一命中即算）；平台绝不由自己自动删除 / 重命名 / 覆盖运行中入口。
  - 登记 `config_path`（根内或根外快捷入口）的保存 / 上传始终复用既有配置可编辑门禁与错误码（`restart_pending` 优先，其次 `strategy_running`）、格式 / 语法校验、1 MiB 限制、etag 与原子写；工作区不另写第二套（见「配置保存」）。
- **文件类型与大文件**：按扩展名 + shebang / 首行 + 前 8KB 的 NUL 与严格 UTF-8 检查嗅探文本 / 二进制；未知扩展名文本回退 plaintext。文本 `≤1 MiB` 可编辑（仅可写态）；`>1 MiB` 只读预览前 1 MiB 并显示截断提示 + 下载完整文件，绝不把截断内容作为可编辑内容写回；日志只读预览尾部约 256 KiB（按行对齐）+ 手动刷新 + 下载完整文件；二进制不进入文本编辑器，仅回元数据 + 下载（修复入口 exe 乱码）。`mtime` 与日志同口径 ISO 8601 UTC；文本 stat / content 带 `etag`、`encoding:"utf-8"`、`line_ending:"lf"|"crlf"|"mixed"`；二进制下载 / 上传走流式与单段 `Range`，大文件不整体载入内存；上传 v1 上限 4 MiB（> 413 `file_too_large`）、不提高全局 JSON body 上限。
- **端点语义**（全部 admin；字段顺序不敏感）：

| 方法/路径 | 语义 | 响应 |
|---|---|---|
| GET `/api/strategies/{id}/files?path=&show_hidden=0\|1` | 列目录（缺省根；隐藏文件默认不列） | 200 `{path, state:"read_only"\|"writable", shortcuts:[{key,label,kind:"file"\|"log_dir",in_root,path?,registered}], entries:[entry]}`；`key` = `entry_source`/`config`/`readme`/`logs`，label = 入口源码/配置/简介/日志；仅已登记项出现（`entry_source` 恒有） |
| GET `/api/strategies/{id}/files/stat?path=` | 单个文件 / 目录元数据 | 200 同 entry + 文本时 `etag` / `encoding:"utf-8"` / `line_ending:"lf"\|"crlf"\|"mixed"`；entry 字段：`name,path,type:"file"\|"directory"\|"symlink",size?,mtime?,text?,binary?,is_log?,registered?,executable?,editable?,read_only_reason?`；`mtime` 与日志同口径 ISO 8601 UTC；`read_only_reason` ∈ `state_protected`/`binary`/`too_large`/`entry_exe`/`not_text`（可编辑时不出现） |
| GET `/api/strategies/{id}/files/content?path=&offset=&limit=&tail=` | 读文本内容；二进制 / 目录 → 400 `not_text_file`；`tail` 仅日志（1..1048576 字节，按行对齐），缺省：日志尾部 256 KiB（按行对齐）、其它文本从 0 起最多 1 MiB；显式 `offset`（≥0 字节）+ `limit`（1..1048576）分段，UTF-8 字符边界对齐（起点落在字符中取下一字符起始，终点不拆字符），返回实际 `offset`/`length`；登记配置路径 >1 MiB 仍 413 `config_too_large`（不截断供编辑，下载可取全量） | 200 `{content, mode:"full"\|"segment"\|"tail", offset, length, size, truncated, etag, encoding, line_ending}` |
| PUT `/api/strategies/{id}/files/content` | 保存已有文本文件；body `{path, content, etag, confirm?}`（`confirm` 非 bool → 400 `invalid_body`）；目标不存在 404 `file_not_found`；目录 / 二进制 400 `not_text_file`；入口 exe 403 `file_forbidden`；配置目标按共享配置保存核心：既有 >1 MiB 413 `config_too_large` → 状态门 409 `restart_pending`（优先）/ `strategy_running` → 需 `confirm:true` 否则 409 `confirmation_required` → `etag_mismatch` 409 → 校验 400 `invalid_config_syntax`（附 1 起始 `line`/`column` 与 `error`）/ `unsupported_config_format` / 413 `config_too_large` → 原子写（写前保留旧版本快照；成功 / 失败写审计）；非配置目标：既有文件 >1 MiB 413 `file_too_large`（只读，不得按截断视图写小）→ 只读态 409 `strategy_read_only` → 日志 / 登记文件（`.log` / `logs_dir` 子树 / 登记 readme）需 `confirm:true` 否则 409 `confirmation_required` → 409 `etag_mismatch` → 新内容 >1 MiB 413 `file_too_large` → 含 NUL 400 `invalid_text_content` → 原子写（写前保留旧版本快照；成功 / 失败写审计） | 200 `{ok:true, etag}`；配置写失败既有 500 `{"error":"config write failed"}`（无 `code`）；其它写失败 500 `{"error":"file write failed","code":"file_write_failed"}` |
| POST `/api/strategies/{id}/files/upload?path=&confirm=0\|1` | 原始字节上传（body 非 JSON，≤4 MiB，handler 校验 >4 MiB → 413 `file_too_large` 且不占槽，真实 HTTP 由 Drogon 全局 4 MiB body 上限兜底；不经 base64）；query `confirm` 缺省 0；存在但空串或非 0/1 → 400 `invalid_body`，`path` 空 → 400 `invalid_path`；传输槽满 429 `too_many_transfers`；worker：写目标解析（400 / 403 / 404）、已存在目标为非普通文件 400 `not_text_file`；目标已存在：配置目标复用配置门禁、格式 / 语法校验、1 MiB 与原子写（`save_registered_config_bytes`，状态门先于 confirm；缺 `confirm:true` → 409 `confirmation_required`）→ 200 `{ok:true, replaced:true, etag}`；非配置目标仅 writable（否则 409 `strategy_read_only`）、受保护登记集合缺 `confirm:true` → 409 `confirmation_required` → 原子写 200 `{ok:true, replaced:true, etag?}`；目标不存在：配置目标仍过配置门禁与校验（无需 confirm），其余两态皆可，201 `{ok:true, replaced:false, etag?}`（竞态冲突 409 `file_exists`）；入口 exe 替换仅原始字节并保留 POSIX 权限位 + 同目录唯一 `.dzweb-upload-*` 临时文件（`O_CREAT` / `O_EXCL`）+ rename 原子替换；失败清理临时文件、旧文件保持原样；`etag` 仅文本文件返回、二进制省略；写失败 500 `file_write_failed`（配置写失败 500 无 `code`）；替换已有目标写前保留旧版本快照（新目标不产生）；成功 / 失败写审计 | 新目标 201 `{ok:true, replaced:false, etag?}`；替换 200 `{ok:true, replaced:true, etag?}` |
| GET `/api/strategies/{id}/files/download?path=` | 原始字节流式下载；支持单段 `Range: bytes=start-end`；头 `Content-Type: application/octet-stream`、`Content-Disposition: attachment; filename*=UTF-8''<percent-encoded>`、`X-Content-Type-Options: nosniff`、`Accept-Ranges: bytes` | 200 / 206（带 `Content-Range`）；非法 / 多段 Range 416 `range_not_satisfiable`；下载写审计（成功 / 失败均记） |
| POST `/api/strategies/{id}/files/create` | body `{path, kind:"file"\|"directory"}`（缺字段 / 类型错 / `kind` 非 file/directory → 400 `invalid_body`）；两态皆可；`path` 空（根）→ 400 `invalid_path`；仅新建（目标存在 409 `file_exists`；父目录须存在且为目录，缺失 / 非目录 → 404 `file_not_found`；创建失败 500 `file_write_failed`）；写目标占用冲突 409 `file_busy` | 201 `{ok:true, path}` |
| POST `/api/strategies/{id}/files/rename` | body `{path, name, confirm?}`（缺字段 / 类型错 → 400 `invalid_body`）；`path` / `name` 路径语法 400 `invalid_path`（`name` = 新单段文件名：不含 `/` 或 `\`、非空 string、不得 `.` / `..`、遵守既有路径段语法——拒绝控制字符、`< > : " \| ? *`、尾随 `.` / 空格、Windows 保留设备名）；`path` 为空（根）403 `file_forbidden`；解析源（400 / 403 / 404 `file_not_found`）；目标 = 同父目录 + `name`；目标已存在（含与源同名）→ 409 `file_exists`；仅 writable（否则 409 `strategy_read_only`）；源或目标属于受保护登记集合（登记 exe / config / readme / logs_dir 本身、`logs_dir` 子树、任意 `.log`；含作为登记路径祖先的目录）缺 `confirm:true` → 409 `confirmation_required`；rename 失败 500 `file_write_failed`；写目标占用冲突（源与目标路径占位）409 `file_busy`；审计动作 `rename`（成功 / 失败均记） | 200 `{"ok":true,"path": <新根相对路径>}`（目录重命名同规则） |
| POST `/api/strategies/{id}/files/delete` | body `{path, confirm?}`（缺字段 / 类型错 → 400 `invalid_body`）；path 为空（根）403 `file_forbidden`；路径语法 400 `invalid_path`；解析（400 / 403 / 404）；仅 writable（否则 409 `strategy_read_only`）；受保护登记集合（登记 exe / config / readme / logs_dir 本身、`logs_dir` 子树、任意 `.log` 文件、作为这些登记路径祖先的目录）缺 `confirm:true` → 409 `confirmation_required`；删除进回收站：先备份到独立备份区并写备份元数据（`kind:"trash"`），再删原目标（文件 remove / 目录递归 remove_all）；备份失败不删原目标并 500 `file_write_failed`；删除失败清理备份内容并标 `purged`、500 `file_write_failed`；审计成功 / 失败均记（含 `backup_failed` / `write_failed`）；写目标占用冲突 409 `file_busy` | 200 `{"ok":true}`（**严格单字段，无 `backup_id`**；备份条目经 `GET .../files/trash` 获取） |
| GET `/api/strategies/{id}/files/trash` | 备份 / 回收站条目（`kind` = `version` 版本快照 / `trash` 回收站，按 `id` 倒序；`reason` 非空才出现、`expires_at` 有值才出现；已随 #1316 落地） | 200 `{items:[{id, kind:"version"\|"trash", original_path, size, sha256, actor, action, reason?, created_at, expires_at?, state:"active"\|"restored"\|"purged"}]}` |
| POST `/api/strategies/{id}/files/restore` | body `{backup_id, target?}`：`backup_id` 为备份行整数 id（正整数），`target` 可选 string；非法 JSON 400 `invalid_json`、非对象 / 字段类型错 / `backup_id` 非正整数 400 `invalid_body`；备份不存在或非 `active` 404 `file_not_found`；`target` 缺省用备份 `original_path`（根外登记原路径以 `kind:<key>` / `logs:<name>` 标识按登记位置还原）；`target` 空串或路径非法 400 `invalid_path` / 越界 403 `file_forbidden`；目标已存在 409 `file_exists`；仅 writable（否则 409 `strategy_read_only`）；目标为登记配置路径时配置门禁 409 `restart_pending`（优先）/ `strategy_running`；恢复原子（目标同目录唯一 `.dzweb-restore-*` 临时项 copy 后 rename）；备份内容缺失 / sha256 校验失配 / 写失败 500 `file_write_failed`；成功写审计 `restore` ok（`size` / `sha256` 取备份元数据），备份标 `restored` + `restored_at` 并删除备份内容（保留元数据）；失败也写审计（`file_exists` / `strategy_read_only` / `backup_not_active` / `backup_missing` / `backup_corrupt` / `write_failed` 等） | 200 `{ok:true, path}`（`path` 为目标审计标签：根内相对路径或 `kind:<key>` / `logs:<name>`） |
| GET `/api/strategies/{id}/files/audit?before_id=&limit=` | 审计查询（按 `id` 倒序游标分页）：`before_id` 可选十进制正整数（缺省最新一页），`limit` 缺省 200、合法 1–500；非法 / 非纯数字 / 越界 400 `invalid_body`；`ts` 为 UTC epoch 毫秒；`size` / `sha256` 可为 `null`；`reason` 非空才出现；`next_cursor` 为下一页 `before_id` 的十进制字符串或 `null`（仿控制台历史）；已随 #1316 落地 | 200 `{items:[{id, ts, actor, action, path, size, sha256, result:"ok"\|"failed", reason?}], next_cursor:"<十进制字符串>"\|null}` |
| 旧快捷入口（同一实现映射） | `GET .../file?kind=`（文本；二进制 400 `not_text_file`；配置 >1 MiB 413 `config_too_large`，保留原响应 `{content,truncated,etag?}`）；新增 `GET .../file/stat?kind=`、`GET .../file/download?kind=`；`GET .../logs`、`GET .../logs/content?name=`（尾部 256 KiB 行对齐；保留 `{content,truncated}` 并附 `offset,length,size`）、新增 `GET .../logs/download?name=`；`PUT .../config` 语义 / 错误码不变，另产生快照与审计（已随 #1316 落地）；`GET .../file/download` 与 `GET .../logs/download` 同样写 `download` 审计（path=`kind:<key>` / `logs:<name>`） | 同旧契约 + 新增 |

- **`POST /api/strategies/{id}/files/move` 整体删除（已随 #1380 落地）**：不保留兼容层、路由不存在；工作区只支持同目录重命名（`/files/rename`，对话框只改文件名）；`/files/move` 不再产生 `move` 审计（历史 `move` 行仍可展示，不迁移 / 不改写）。

- **配置（`webui.json`）**：`strategy_files` 段 5 字段均已落地：`max_concurrent_transfers`（默认 2，合法 1..64）、`transfer_timeout_sec`（默认 120，合法 1..3600）、`max_versions_per_file`（默认 5，合法 0..100，0 = 不留版本）、`version_retention_days`（默认 30，合法 1..3650）、`audit_retention_days`（默认 90，合法 1..3650）；进程启动时读取校验，非法字段逐字段独立回退默认并打 ERROR 日志（`strategy_files` 非对象整段回退默认，不拒绝启动、不抛异常）；`generate_default_config` 写出全部 5 字段；不暴露到 `/api/settings/webui` 写入面（进程级启动读取）。
- **审计与备份表（`platform.db`）**：`db_init.cpp` 启动时幂等建表与索引（不属于交易库 schema 版本；已随 #1316 落地）：
  - `strategy_file_audit`：`id INTEGER PRIMARY KEY AUTOINCREMENT, ts INTEGER NOT NULL, actor TEXT NOT NULL, strategy_id TEXT NOT NULL, path TEXT NOT NULL, action TEXT NOT NULL, size INTEGER, sha256 TEXT, result TEXT NOT NULL, reason TEXT`；索引 `(strategy_id, ts)`、`(ts)`；`ts` 为 UTC epoch 毫秒；`action` ∈ `save`/`upload`/`download`/`create`/`delete`/`rename`/`restore`（新写只产生 `rename`；`move` 仅历史行，`/files/move` 已删除，历史 `move` 行仍可展示、不迁移 / 不改写）；`result` ∈ `ok`/`failed`；失败也记录（`reason` 为失败码）；纯浏览 / 预览不记录；不存文件内容；`path` 根内用根相对路径，根外快捷入口用 `kind:<key>` 或 `logs:<name>`；`record_strategy_file_audit` 同时写结构化日志（ok=info、failed=warn；DB 写失败不改变 HTTP 响应）。
  - `strategy_file_backups`：`id INTEGER PRIMARY KEY AUTOINCREMENT, strategy_id TEXT NOT NULL, kind TEXT NOT NULL, original_path TEXT NOT NULL, backup_path TEXT NOT NULL, size INTEGER NOT NULL, sha256 TEXT NOT NULL, actor TEXT NOT NULL, action TEXT NOT NULL, reason TEXT, created_at INTEGER NOT NULL, expires_at INTEGER, state TEXT NOT NULL, restored_at INTEGER`；`kind` ∈ `version`/`trash`；`state` ∈ `active`/`restored`/`purged`；时间戳 `created_at` / `expires_at` / `restored_at` 均为 UTC epoch 毫秒；`backup_path` = `<strategy_id>/<backup_id>`（相对备份区根）；索引 `(strategy_id, created_at)`、`(state, expires_at)`。
  - **备份区与清理**：`$DZTRADER_HOME/strategy_file_backups/<strategy_id>/<backup_id>`（独立于 work_dir / db；文件名只用 `backup_id`，不拼接用户路径）；默认保留最近 5 版 / 30 天、审计 90 天（均可配）；`StrategyFileMaintenance` 维护线程随 `main.cpp` 启动即跑一次、之后每 10 分钟低频执行：审计按 `audit_retention_days` 清理过期行；过期备份（`kind=trash` 与 `kind=version` 均受 `version_retention_days` 约束）与超量版本（按 `(strategy_id, original_path)` 保留最多 `max_versions_per_file`，0 = 全清）先删文件再标 `purged`（保留元数据）；备份区与各策略工作区中 `.dzweb-backup-*` / `.dzweb-restore-*` / `.dzweb-upload-*.tmp` 过期临时项按 mtime 超过 1 小时递归清理（不跟随符号链接）；恢复先校验 `sha256` 与状态。v1 不引入 Git；大内容不塞 SQLite。
- **传输隔离**：worker 线程池（默认 `max(4, max_concurrent_transfers+2)` 线程，独立计时线程；不在 Drogon IO 线程）；上传 / 下载共享 `max_concurrent_transfers`（默认 2）在途槽位（入队即占、排队中也算并发；排队中超时任务不执行 work 且不再 complete；complete / on_timeout 恰一次），超限 429 `too_many_transfers`；所有文件 / 日志 / 配置读写 handler 的磁盘工作放 worker（transfer 与 background 任务均受 `transfer_timeout_sec` 约束；控制台 3 端点保持同步不迁池）；超时 504 `{"error":"transfer timeout"}`（无新 `code`，WARN 日志）；单文件上传 4 MiB（> 413 `file_too_large`；不提高全局 JSON body 上限）；写目标应用层占用表冲突 409 `file_busy`（不依赖 OS 锁）；失败清理临时文件、旧文件保持原样；下载 / 上传流式；文件传输不进入交易路径（核心交易执行仍走 SHM）。传输隔离由 #1315 落地，审计 / 备份由 #1316 落地。

**控制台历史**（`GET /api/strategies/{id}/console/io?before_id=&limit=`，admin）：

- 读策略库 `$DZTRADER_HOME/db/strategy.db`（dzweb 只读查询、**不重建**；真相源见 §3）；只按策略 ID 查询。
- 游标分页按 `id`（**禁止 OFFSET 深翻页**）；`items` 按 `id` 倒序（最新在前），条件恒为 `id < before_id`（缺省最新），清理造成的 `id` 空洞天然容忍。服务端返回顺序保持 `id` 倒序、分页契约不变；前端展示统一按时间正序（最旧在上、最新在下），实时输出与 `direction="in"` 回显按到达顺序追加底部——滚动 / 贴底 / 可调尺寸等前端义务见 §4「策略控制台」。
- 请求参数：`before_id` 可选正整数（十进制纯数字字符串按正整数解析；缺省最新一页）；`limit` 可选，默认 200，允许 1–1000；`before_id` / `limit` 越界或非整数（含非纯数字）→ 400 `{"error":"bad request","code":"invalid_body"}`。
- 200 可用响应（仿 §2.9.2 风格）：

```json
{
  "available": true,
  "items": [
    { "id": 1, "strategy_id": "stg_demo", "direction": "in", "ts": 1700000000123, "content": "..." }
  ],
  "next_cursor": null
}
```

- 行字段：`id`（整数）、`strategy_id`（策略 ID）、`direction`（`in` / `out`）、`ts`（UTC epoch 毫秒）、`content`（完整原文，不截断；原文可能已在 SDK 写侧按单页上限截断，最大约 1 MiB）。
- `next_cursor` 为下一页 `before_id` 的十进制整数字符串（只含数字，按正整数解析；客户端原样回传作为下一页 `before_id`）或 `null`（没有更多）。
- 策略不存在或非策略条目 → 404 `strategy_not_found`。策略库缺失 / 版本不符 / 损坏 / 读失败 → 200 `{"available": false, "reason": <code>}` 降级空态（仿 §2.9.8：响应只有 `available` 与 `reason` 两个键；`reason` 取 not_found / schema_mismatch / open_failed / busy / query_failed；不重建库、不返回 5xx）。

**控制台输入**（`POST /api/strategies/{id}/console/input`，admin）：

- 请求体 `{"content": <string>}`；非法 JSON → 400 `invalid_json`；非对象、缺 `content` 或 `content` 非 string → 400 `invalid_body`。
- 目标必须为已注册策略（否则 404 `strategy_not_found`）；仅 `state=Running` 受理，否则 409 `strategy_not_running`；`content` 超过单页上限（按契约 strategy「页大小约束与单页截断」的页感知公式；默认事件通道页下为 1 MiB）→ 400 `input_too_long`（**不静默截断**）。
- 通过则写 `UI_INPUT`（帧头 `instance_id`=策略 ID，payload=content），返回 200 `{"ok":true}`；dzweb 在接受输入时向订阅该策略的连接回显 WS `strategy_output`（`direction="in"`，仅订阅连接，契约 webui-ws），非订阅连接不收到。
- 写通道失败 → 503（无 `code`）且不回显。

**策略控制台保留配置**（`GET` 任意已认证 / `PUT` admin）：

- 四字段（全量对象，四字段均必填且为正整数）：`max_rows_per_strategy`、`max_age_days`、`max_total_rows`、`cleanup_interval_sec`。对象形状：`{"max_rows_per_strategy": <int>, "max_age_days": <int>, "max_total_rows": <int>, "cleanup_interval_sec": <int>}`（GET 响应与 PUT 请求体同形）。字段类型 / 校验 / 默认值 / 最小钳制以契约 process「strategy_console 配置段」为唯一真相源。
- `GET /api/strategy-console/config`：读取 `strategy_console_config` 镜像（契约 process 的 `RTN_STRATEGY_CONSOLE_CONFIG` 镜像；启动快照后即有默认值）；200 返回全量四字段对象。镜像未就绪按 §2.8 既有 config 端点先例回 503 `{"error":"strategy console config not available"}`（无 `code`）。
- `PUT /api/strategy-console/config`：body 为全量四字段对象；非法 JSON → 400 `invalid_json`，非对象 → 400 `invalid_body`；缺字段、非正整数或类型错误等明显非法 → 400 `invalid_console_config`；通过则写 `SET_STRATEGY_CONSOLE_CONFIG`，返回 200 `{"ok":true}`（**仅表示已写事件通道**）。生效信号 = WS `strategy_console_config`：主进程校验非法时旧值保留，经四件套回推全量旧值与 `NOTIFY_UI`（见契约 process）。

**错误表**：

| 语义 | 状态 | 响应 | 触发 |
|---|---|---|---|
| 确定失败 | 403 | `{"error":"admin required","code":"admin_required"}` | 非 admin 访问本节仅 admin 端点（§1） |
| 确定失败 | 400 | `{"error":"invalid json","code":"invalid_json"}` | 写端点请求体不是合法 JSON |
| 确定失败 | 400 | `{"error":"bad request","code":"invalid_body"}` | 请求体非对象、字段缺失 / 类型错，或 `console/io` / `files/audit` 的 `before_id` / `limit` 越界 / 非整数（含工作区 JSON body / 查询参数形状错误，另有专用码者从专用码） |
| 确定失败 | 404 | `{"error":"strategy not found","code":"strategy_not_found"}` | `{id}` 不存在或不是策略条目（所有 `{id}` 端点） |
| 确定失败 | 400 | `{"error":"invalid strategy id","code":"invalid_strategy_id"}` | 策略 ID 非法：`POST /api/strategies` 中由 `exe` 文件名派生的策略 ID 非法，或 `POST /api/td/orders` 手输 `strategy_id` 非法（空 / 超长 / 非法字符或结构 / Windows 设备名 / 系统保留名或前缀，或手输保留值 `/external`、`/sync` 及其他 `/` 开头；同一命名规则，§2.9.12） |
| 确定失败 | 400 | `{"error":"invalid strategy entry","code":"invalid_strategy_entry"}` | `POST /api/strategies` 条目字段缺失 / 形状非法，或出现 `name` / `kind` / `enabled` / `category` / `display_name`；路径字段内容不触发（`work_dir` / `config_path` / `readme_path` / `logs_dir` 仅要求非空字符串，ADR 0102） |
| 确定失败 | 400 | `{"error":"entry not executable","code":"entry_not_executable"}` | `exe` 不存在 / 不可执行 |
| 确定失败 | 400 | `{"error":"md source not registered","code":"md_source_not_registered"}` | `md_source` 不是已注册行情源 |
| 确定失败 | 400 | `{"error":"python not executable","code":"python_not_executable"}` | 显式 `python` 不存在 / 不可执行 |
| 冲突 | 409 | `{"error":"strategy exists","code":"strategy_exists"}` | `POST /api/strategies` 与已注册策略按 ASCII 小写比较重名（对镜像预检；最终以 master 结果为准） |
| 确定失败 | 400 | `{"error":"immutable field","code":"immutable_field"}` | `PATCH /api/strategies/{id}` 出现不可改字段 `name` / `exe` / `kind` / `enabled` / `category` / `display_name` |
| 确定失败 | 400 | `{"error":"invalid file kind","code":"invalid_file_kind"}` | `GET .../file` 的 `kind` 不是 entry_source / config / readme 三值之一 |
| 确定失败 | 404 | `{"error":"file not registered","code":"file_not_registered"}` | 未登记对应的 `config_path` / `readme_path` / `logs_dir` / 入口路径 |
| 确定失败 | 403 | `{"error":"file forbidden","code":"file_forbidden"}` | 路径逃逸（`..` / 符号链接 / 重解析点）、系统配置文件 / 系统数据目录（`dztraderd.json` / `webui.json` / `configs` / `db` / `shm` / `logs` / `cache` / `flow` 等）、入口 exe 文本保存（`PUT .../files/content`）、入口文件作为配置保存目标、删除 / 重命名根路径、日志名规范化后逃出 `logs_dir` 或指向系统配置、根外快捷入口越界；路径浏览端点仅 OS 权限不足（不是路径黑名单） |
| 状态保护 | 409 | `{"error":"strategy running","code":"strategy_running"}` | 保存登记配置（含工作区配置目标）时不满足可编辑条件且非挂起重启：`state ∈ {Starting, Running, Stopping}`，或 `enabled=true && state=Stopped` |
| 状态保护 | 409 | `{"error":"restart pending","code":"restart_pending"}` | 保存登记配置（含工作区配置目标）时 `restart_pending=true`（崩溃后挂起重启不可编辑；优先于 `strategy_running`） |
| 冲突 | 409 | `{"error":"etag mismatch","code":"etag_mismatch"}` | `PUT .../config` 或 `PUT .../files/content` 的 `etag` 与当前文件 / 配置不匹配（乐观并发） |
| 确定失败 | 400 | `{"error":"invalid config syntax","code":"invalid_config_syntax"}` | 配置语法校验失败（可附 `line` / `column`，1 起始）；不落盘 |
| 确定失败 | 400 | `{"error":"unsupported config format","code":"unsupported_config_format"}` | `config_path` 为 XML 或未支持扩展名（支持 `.json` / `.toml` / `.ini` / `.yaml` / `.yml` / `.txt`） |
| 确定失败 | 413 | `{"error":"config too large","code":"config_too_large"}` | 配置保存内容超过 1 MiB，或 `kind=config` / 工作区读取 / 上传登记配置超过 1 MiB（不得截断后编辑） |
| 写盘失败 | 500 | `{"error":"config write failed"}` | `PUT /api/strategies/{id}/config` 写盘 IO 失败或写后读回 etag 失败（非客户端输入错误；**无 `code`**；原子写失败时旧文件保持原样，写后读回失败时新内容已落盘） |
| 确定失败 | 400 | `{"error":"invalid log name","code":"invalid_log_name"}` | 日志名不是 `*.log` 单文件名（含路径分隔符 / `..` / 其它后缀） |
| 确定失败 | 404 | `{"error":"log not found","code":"log_not_found"}` | 登记 `logs_dir` 下不存在该 `.log` 普通文件 |
| 确定失败 | 404 | `{"error":"file not found","code":"file_not_found"}` | 工作区 / 快捷入口目标在磁盘上不存在或不可读（含保存时配置目标不可读、父目录缺失；恢复的备份不存在或非 active）；路径浏览目标目录不存在 / 不可访问 |
| 确定失败 | 400 | `{"error":"invalid path","code":"invalid_path"}` | 工作区路径参数非法：绝对路径 / 盘符 / UNC / `\` / NUL / 空段 / `.` / `..` 段 / 控制字符 / >4096 字节 UTF-8；每段含 `< > : " \| ? *`；每段以 `.` / 空格结尾；Windows 保留设备名（CON / PRN / AUX / NUL / COM1..9 / LPT1..9，大小写不敏感、可带扩展名）；重命名新名（`name`）非法：空串 / 含 `/` 或 `\` / `.` / `..` / 违反上述段语法；路径浏览的 `path` 非绝对路径 / 含 NUL / 指向普通文件而非目录 |
| 确定失败 | 400 | `{"error":"not text file","code":"not_text_file"}` | 读取 / 保存目标为二进制或目录（工作区 `content` 与旧 `file?kind=` 二进制入口）；上传已存在目标为非普通文件 |
| 确定失败 | 400 | `{"error":"invalid text content","code":"invalid_text_content"}` | 非配置文本保存内容含 NUL |
| 确定失败 | 409 | `{"error":"file exists","code":"file_exists"}` | 新建 / 重命名（目标已存在，含与源同名）/ 上传新目标竞态（`replace_existing=false`）/ 恢复的目标已存在（不静默覆盖） |
| 确定失败 | 409 | `{"error":"strategy read only","code":"strategy_read_only"}` | 运行 / 受保护态执行禁止的写操作（编辑已有文本、覆盖上传、删除、重命名（同目录）、恢复） |
| 确定失败 | 409 | `{"error":"confirmation required","code":"confirmation_required"}` | 保存 / 覆盖 / 重命名 / 删除受保护登记集合（登记 exe / config / readme / logs_dir 本身、`logs_dir` 子树、任意 `.log`；重命名 / 删除时含作为登记路径祖先的目录，重命名源或目标任一命中即算）或未带 `confirm:true` |
| 确定失败 | 409 | `{"error":"file busy","code":"file_busy"}` | 工作区写目标被并发写占用（应用层写目标占用表，不依赖 OS 锁） |
| 确定失败 | 413 | `{"error":"file too large","code":"file_too_large"}` | 工作区非配置文本保存 > 1 MiB，或单文件上传超过 v1 上限 4 MiB |
| 确定失败 | 416 | `{"error":"range not satisfiable","code":"range_not_satisfiable"}` | 下载 `Range` 非法或多段（仅支持单段 `bytes=start-end`） |
| 确定失败 | 429 | `{"error":"too many transfers","code":"too_many_transfers"}` | 并发上传 / 下载超过 `max_concurrent_transfers`（默认 2） |
| 传输超时 | 504 | `{"error":"transfer timeout"}` | 文件 / 日志 / 配置读写或上传 / 下载在 `transfer_timeout_sec` 内未完成（transfer 与 background 任务均受限；**无 `code`**；WARN 日志；排队中已超时任务不执行 work） |
| 写盘失败 | 500 | `{"error":"file write failed","code":"file_write_failed"}` | 工作区写盘 IO 失败（非配置目标；配置写失败保留既有 500 `{"error":"config write failed"}` 无 `code`） |
| 确定失败 | 500 | `{"error":"path browse failed"}` | 路径浏览端点读目录失败（非 OS 权限拒绝；**无 `code`**） |
| 确定失败 | 400 | `{"error":"input too long","code":"input_too_long"}` | 控制台输入 `content` 超过单页上限（按契约 strategy 页感知公式；默认事件通道页下为 1 MiB；不静默截断） |
| 状态保护 | 409 | `{"error":"strategy not running","code":"strategy_not_running"}` | 控制台输入时策略 `state != Running` |
| 确定失败 | 400 | `{"error":"invalid console config","code":"invalid_console_config"}` | 保留配置缺字段 / 非正整数 / 类型错误 |
| 基础设施不可用 | 503 | `{"error":"shm writer not available"}` / `{"error":"shm write failed"}` | 写事件通道不可用或写入失败（本节写端点）；**无 `code`**，可重试 |
| 读降级（非错误） | 200 | `{"available":false,"reason":<code>}` | 策略库缺失 / 版本不符 / 损坏 / 打开或查询失败；`reason` 取 §2.9.8 五码（not_found / schema_mismatch / open_failed / busy / query_failed）；不重建库、不返回 5xx |
| 镜像未就绪 | 503 | `{"error":"strategy console config not available"}` | `GET /api/strategy-console/config` 读镜像时镜像尚未就绪（§2.8 先例，**无 `code`**） |

---

## 3. 真相源声明

- **行情源列表**：DB（repository）为真相源。行情进程上报 `RTN_MD_CONFIG` 时，dzweb 对未入库的 `dzmd_*` 来源自动对账补录（幂等）。DB 与 master 进程配置（契约 process）的同步通过帧联动实现：添加行情源 + Start 由 master 动态注册（契约 process）。列表条目的生命周期由 DB `is_added` 标记承载（remove 下发成功置 0、再次添加复位 1）。
- **进程存在性与运行状态**：master 进程配置为真相源（契约 process）；REST 列表是投影。
- **配置与状态数据**：进程镜像（MirrorStore）为投影，真相源为对应帧契约的 RTN。
- **用户/安全**：DB 为真相源，变更经 `data_changed` 广播。
- **交易数据**：交易库 `trade.db` 是**账户交易数据**的唯一真相源（委托 / 成交 / 持仓 / 资金 / 结算单归档 / 转账流水六表），dzweb 只读直查（ADR 0043）；**行情元数据**（合约字典 `instruments`）的唯一真相源是行情库 `market.db`（ADR 0073），列表的 `price_decimals` 由它派生（§2.9.6）。WS 交易事件是帧转发（不落记录镜像），不构成记录快照；§2.9 的 REST 读端点是记录基线的唯一查询通路。
- **银行余额查询**：结果不落库（不写 `trade.db` / `platform.db`、不进资金表），只经 WS `td_bank_balance_rsp` 帧转发返回、不构成记录基线；没有查询结果基线可拉取，也不新增历史查询表。
- **交易接口进程**：master 进程配置（`$DZTRADER_HOME/configs/dztraderd.json`，契约 process）为存在性唯一真相源；dzweb 的进程配置镜像与 §2.10 列表是投影。
- **交易账户配置**：目标 td 网关的配置文件为真相源（契约 td-config §6）；dzweb 的配置镜像与账户注册表是投影（契约 td-config §5）。
- **第三方导入批次与暂存**：dzweb 的 `platform.db` 为真相源——批次头 + 暂存行（表定义归实现票 #818，库与表选择的理由见 ADR 0082 决策 2）；`market.db` 的 `instruments` 仍是合约数据的**唯一**真相源，导入只是它的第 4 个写入者（§2.12、契约 instrument §2.1）。
- **数据提供商配置**：独立配置文件为真相源（与交易接口配置同构：明文存储、上报脱敏、仅 admin 可读写；§2.12.1）；REST 读取是投影。
- **用户偏好**：`platform.db` 的 `user_preferences` 为真相源（按用户隔离，§2.13）；浏览器 `localStorage` 里的同一份列状态是**首帧兜底缓存**，不构成真相源——列宽只存在于浏览器本地。跨设备最终一致（最后写入赢），不承诺实时。

- **策略列表与状态**：master 进程配置（`process_config` / `process_status`）为真相源（`dztraderd.json` 由 master 单写者持久化，契约 process）；dzweb 镜像与 §2.14 的 `GET /api/strategies` 是投影。
- **策略库**：`$DZTRADER_HOME/db/strategy.db`（策略 I/O 记录，表 `strategy_io`）为唯一真相源；master 唯一写者，dzweb 只读查询、不重建；§2.14 控制台历史端点与 WS 控制台输出都从它派生。
- **策略控制台保留配置**：master 的 `dztraderd.json` `strategy_console` 段为真相源；dzweb 镜像（`strategy_console_config` 域）与 §2.14 端点读为投影；写入仅经 `SET_STRATEGY_CONSOLE_CONFIG` 由 master 校验并持久化。

---

## 4. 前端义务

- **WebUI 登录态与令牌刷新**（§1「访问令牌与刷新令牌」/ §2.1，ADR 0094）：`localStorage` 保存访问令牌与刷新令牌（沿用既有 `jwt_token` 载体，新增 `refresh_token` 键；不引入 cookie / CSRF 面）；登录成功同时写入两个令牌；登出先尽力调用 `POST /api/auth/logout`（带当前刷新令牌）再清空本地两个令牌与用户信息。到期前静默刷新（按 `expires_in` 提前，如到期前 60s 或有效期 80%）；标签页内 single-flight（并发 401 只刷新一次）；刷新成功更新两个令牌并通知其它标签页（`storage` 同步）；每次使用 / 刷新前从 `localStorage` 重读刷新令牌、成功写回。多标签页轮换竞态：刷新返回 401 时重读 `localStorage`，若已被其它标签页更新则用新令牌重试一次，仍失败才判失效。除登录 / 刷新 / 登出外，任何 REST 请求收到 401 先静默刷新并重试原请求一次；只有刷新被拒（刷新端点 401 `invalid_refresh_token`：刷新令牌过期 / 被吊销 / 被拒，或本地无刷新令牌）或刷新成功后重试仍 401 才清空两个令牌与用户信息并跳 `/login`；刷新请求因网络错误 / 超时 / 5xx / 其它非 2xx / 响应畸形等瞬时（transient）失败未成功时不清会话，等下次 REST 401 或 WS `auth failed` 再触发刷新（同 `apps/webui/frontend/src/api/authRefresh.ts` 的 `invalid` / `transient` 分类，与 ADR 0094 决策 2、契约 webui-ws §1 / §6 同义）；`POST /api/auth/refresh` 与 `POST /api/auth/logout` 自身 401 不触发递归刷新；登录 401 仍按凭据错误处理；`isAuthenticated` 仍以本地访问令牌存在判断（访问令牌过期但刷新令牌仍在时不提前跳登录，首次 REST / WS 触发刷新）；刷新成功后重试仍失败按原错误处理，不得无限重试。WS 侧 `auth failed` 先刷新再重连、普通断开不清会话与恢复探活见契约 webui-ws 与 ADR 0094（本契约仅约束 REST 侧）。
- 设置类 REST 请求成功后进入 pending，以对应 WS 领域消息清除（契约 webui-ws §5）；REST 响应成功≠已生效。
- `data_changed{scope}` 到达后按 scope 重新 REST 拉取对应列表；不得用本地缓存回填。
- **通知展示与反馈来源**（ADR 0098；#1310–#1312；契约 notify-ui / §2.6）：消息中心与仪表盘消息面板的主展示取 `recent` 最新一条（升序数组末项）+ `×count`；无 `recent`（旧数据 / 未折叠）时回落顶层 `message` 且不渲染展开入口；可展开查看最近 N 条（明细按最新在前显示每条 `timestamp` 与原始 `message`）；`count > recent.length` 时在展开入口旁显示「最近 N 条，共 count 次」；`count > 1` 仍不重复弹 toast。REST `/api/notifications` 与 WS `notify_ui` 同形（含可选 `recent`），不保留前后端两套解析。`ORDER_REPORT` 只做数据面（更新委托状态 / 关闭下单板等待态），**不派生任何 toast**——删除下单板由 `ORDER_REPORT(Rejected)` 的 `remark` 派生的「委托被拒」本地 toast，也不得从 `remark` 现拼后端失败提示；后端异步失败进 `NOTIFY_UI`（必进消息中心，`popup` 只决定是否常驻 toast）；纯前端校验、请求-响应失败与等待态超时等本地即时反馈保留。重连基线补拉不补发旧 toast（契约 notify-ui）。账户阶段门（#1225）保持不变。
- **列名、类型标签与手工单展示**（ADR 0100；#1306 / #1309）：仪表盘委托表「来源」、交易数据委托 / 成交「策略」、撤单对话框「策略」、导出表头、下单板字段与策略页名称列 / 编辑弹窗只读策略 ID 字段统一为「策略ID」；策略页列表类型列与编辑弹窗只读类型展示 `native` →「二进制可执行文件」、`python` →「Python 脚本」（API / 存储字段名仍 `strategy_id` / `native` / `python`；列 key 保持 `source` / `strategy` 不变）；通知抽屉中表示通知进程的「来源」保留原语义与标签不改。详情与导出对 `/manual`、`/external` 等保留值原样展示；历史行不回改，不提供历史策略候选。
- 行情源列表以 DB 为准（REST 拉取），进程卡片以 `process_config`/`process_status` 为准（WS 推送）。
- **交易接口卡片**（§2.10）：交易账户页的卡片列表从 WS `process_config` / `process_status` 的 `dztd_*` 条目派生（不新增列表端点）；「添加交易接口」用 `GET /api/td/gateways/available`，确认后调 `start`。
- 接口非 Running（启动中 / 崩溃重启窗口 / 重启耗尽 / spawn 失败 / 关机中）时展示「启动进程」（`start`），账户写操作禁用并说明原因（后端 §2.9.7 409 兜底）；**不得以删除重加代替恢复**。
- 删除接口的「接口下无账户」前置条件**不用禁用按钮表达**：前端已知卡片内有账户时按钮保持可点，点击打开**说明弹窗**（列出这些账户的名称 + 账户 ID、给出「先删除这些账户再移除接口」的解决路径，每条可跳转到卡片内对应账户行）；服务端 409 `gateway_has_accounts`（前端镜像过期）**复用同一说明弹窗**，不降级为普通错误提示。N 个账户取自已加载镜像，前端不复制后端规则，判定以后端为准。禁用态只保留给真正不可写的场景（非管理员入口不渲染；提交中）。
- 交易数据（委托/成交/持仓/资金）基线一律由 REST 拉取（§2.9）：WS 交易事件与 `snapshot` 都不能替代基线（`snapshot` 不含交易记录，WS 只推增量）。合并、有界窗口、批量刷新、日切清空、精度格式化等行为义务见契约 webui-ws §5。
- 账户筛选变化必须丢弃 cursor 从首页重拉；`available:false` 时展示统一降级提示（不得显示 0 冒充数据），按退避重试。
- **精度降级不是功能降级**（§2.9.8）：可用响应带 `market_reason` 时列表照常渲染，只展示一条轻提示说明价格小数位走兜底；不得把它当成降级/错误态、不得清空列表、不得退避重试（契约 webui-ws §5 第 13 条）。
- **交易数据页列与导出**（#848 / #854；#1229）：委托 / 成交 / 持仓 / 资金 / 转账流水五表的账户列 = 「账户名称」+「账户 ID」两列——名称列沿用既有口径（在线账户取账户注册表展示名，历史账户取历史端点 `account_name`；未起名时回落 `account_id`，不得出现空单元格），ID 列展示行内 `account_id`（可复制）；五表在任何宽度（含 `<768`）都默认显示「账户名称」与「账户 ID」两列——**取消窄屏默认隐藏账户 ID 列**（五表账户 ID 列不再声明 `hiddenBelow`）；列显隐仍只经「列」设置对话框控制且**只影响渲染**。CSV 与制表符导出**始终按全部列**（含被「列」设置隐藏的列），列顺序跟随当前生效列顺序。交易日只在页面顶部选择器显示，各 tab 区块内不重复显示「交易日 YYYY-MM-DD」；转账流水 tab 不重复显示交易日列。**交易数据页「转账流水」tab**（#935，§2.9.20）：在 `TAB_DEFS` 唯一出口追加（不新增一级导航 / 路由 / 仪表盘面板），按页面选中交易日 + 账户筛选纯 REST 直查 `GET /api/td/transfers`（不注册任何 WS handler）；列 = 公共字段（时间、账户名称 / 账户 ID、方向、金额、状态）+ 常见 CTP 明细（银行账号、平台流水号、银行流水号、期货流水号、错误信息等，来自 `ext`），界面与导出不含密码字段；加载中 / 空 / 失败 / `available:false` 降级态与既有数据页一致且互斥（降级不得当作空表）；交易日 / 账户筛选变化丢弃旧游标从首页重拉；游标分页与 §2.9.20 一致。
- **行排序**（八张数据密集表：仪表盘持仓 / 委托 / 资金 + 交易数据页委托 / 成交 / 持仓 / 资金 / 转账流水；#1369 已落地共享实现与四张全量加载表——仪表盘持仓 / 资金、交易数据页持仓 / 资金；#1370 已落地游标分页表——交易数据页委托 / 成交 / 转账流水（服务端 sort/dir + 游标坐标）；#1371 已落地仪表盘委托表——服务端 `sort`/`dir` 排序窗口的前 200 条 + WS 增量实时重排，同值以 `order_id` 数值升序 tie-break，取消排序回默认序）：按某列值改变数据行顺序的视图行为，与列顺序 / 列定制是两回事。
  - **列头三态**：点击可排序列头循环「升序 → 降序 → 取消回默认」；当前排序列与方向有可见指示及 `aria-sort`；列头点击区与列宽拖拽手柄分离（点排序不误拖列宽、拖列宽不误触排序）；不可排序列（工具列 / 操作列）无排序入口；固定核心列（持仓合约代码 / 持仓差值 / 账户净仓 / 策略净仓、委托合约、资金账户）可参与行排序，但仍不进列设置、不可隐藏 / 不可调整列顺序。
  - **默认与取消**：默认行序与分页行为不变（未开启排序时与现状完全一致，含各表分页行为）；取消排序回到默认顺序；排序只改行序，不改列顺序 / 显隐 / 列宽。
  - **持久化**：排序状态按页面标识 + 用户存本机（与列宽同类的本地存储；不上行、不跨设备、不进 §2.13 服务端偏好）；刷新 / 重开页面保留。
  - **比较语义**（与服务端 §2.9.2 同源）：数字按数值；文本按字节序（UTF-8 / SQLite 二进制序）；枚举按定义序（§2.9.3 / §2.9.20 的列示顺序，`Unknown` / `unknown` 最后）；`ext.<key>` 缺失 / 空串按空值（升序最前、降序最后）。
  - **时间列**：排序键统一为交易日 + 交易日内秒 `((time + 21600) % 86400)`（有 `date` 列的表先交易日再交易日内秒；无日期列的表只按交易日内秒）；`time=-1` 按 `-1` 排序；显示格式不变（HH:MM:SS），不得按显示字符串排序。
  - **全量加载表**（仪表盘持仓 / 资金、交易数据页持仓 / 资金）：前端内存排序。
  - **实时表**（仪表盘持仓 / 委托 / 资金，WS 驱动）：随 WS 更新按当前值实时重排；排序键未变的行不移动（按时间 / 合约 / 账户 / 价格等稳定列排序时，新成交 / 状态更新只改单元格内容）；同值用稳定 tie-break：委托 `order_id`、成交 `account_id` + `exchange_id` + `trade_id`、持仓 `account|instrument|direction`（仪表盘持仓可用 `account|instrument` 合并键）、资金 `account_id`、转账流水沿用既有默认业务键（`account_id` + 平台内部稳定业务键，不因缺失键抖动）；按状态、已成交、持仓差值、余额等可变列排序时值变化即时归位。
  - **游标分页表**（交易数据页委托 / 成交 / 转账流水 + 仪表盘委托窗口）：走服务端 `sort` / `dir`（§2.9.2）；默认不带参数时行为不变；排序切换重查并重置游标 / 虚拟列表从首页；仪表盘委托展示服务端排序后的前 200 条（不是对已加载窗口排序）；取消排序回到默认请求。
- **列定制与列宽**（ADR 0095；#854 / #858 / #859）：列宽全站统一，列显隐 / 顺序只在八张数据密集表提供；页面标识（`pageId`）清单见 §2.13。
  - **全站列宽统一规则**：全站所有真正表格（八张数据密集表——仪表盘持仓 / 资金 / 委托 + 交易数据页委托 / 成交 / 持仓 / 资金 / 转账流水——加数据浏览器与其余原生表格）接入**同一共享列宽引擎**（纯函数测量 / 归一化 + composable + 共享拖拽手柄与「重置列宽」入口）；新表接入只声明 `pageId` 与列元数据（key / label / 类型元数据 kind / 显式最小宽 minWidth / 固定宽 fixedWidth / 默认可见），不得再写第二套实现。默认宽度 = `clamp(ceil(max(表头宽 + extraHeaderWidth, 该列已加载行最宽值, 显式 minWidth) + 内边距), 64px, 640px)`——只按已加载行集合、不按可见行（虚拟表避免滚动抖动），数据 / 列变化时重算；列类型 `kind` 只作列元数据保留，不参与默认宽 / 最小宽计算；显式 `minWidth` 是唯一列最小宽来源（缺省 0），无行数据时只按表头 + 显式 `minWidth`；测量字体按列实际渲染字体同源：列元数据 `cellFont` 可覆盖调用方 `cellFont` 与引擎默认（仪表盘三表固定核心首列按 500 15px 测宽，其余列按 400 15px），自适应测宽与截断 `title` 判定使用同一字体；超 640px 的单元格省略号截断并以 `title` 悬停显示全文；保留横向滚动容器与首列 sticky 规则。工具列（表头复选框 / 选择列）固定窄宽、不参与自适应与拖拽；带输入控件或复合渲染（标签 / 状态点 / 图标 / 头像等）的列声明显式 `minWidth` 或把真实占位计入测宽；固定核心列（持仓合约代码 / 持仓差值 / 账户净仓 / 策略净仓、委托合约、资金账户）同样纳入本列宽引擎（自适应、超长省略 + `title`、拖拽 / 键盘覆盖、重置列宽），但不进入列设置、不可隐藏 / 调整列顺序（行排序见「行排序」；固定核心列可参与行排序），列宽覆盖只留本地不上行；非表格行列表（消息中心、日志查看器、仪表盘行情 / 策略 / 消息面板）与纯文本结算单不纳入。
  - **用户覆盖（列宽）**：拖拽列边界或键盘微调产生列宽覆盖，范围 `clamp(64px, 1200px)`（步长沿用 16px）；覆盖优先于自适应、不随后续新数据变化；双击列边界或「重置列宽」清除覆盖回自适应；共享列宽手柄的悬停 `title` 与可访问名说明「双击恢复自动列宽」。覆盖值只存浏览器本地、按用户隔离（见「本地持久化按用户隔离」），**不跨设备同步**（服务端继续拒绝上行 `widths`）。
  - **列显隐 / 列顺序范围**：仅八张数据密集表（仪表盘持仓 / 资金 / 委托，交易数据页委托 / 成交 / 持仓 / 资金 / 转账流水）提供；保留「列」对话框（显隐、上移 / 下移、重置列宽、恢复默认；恢复默认执行后以 toast 提供撤销入口）。其余原生表格只接入列宽（本地模式：无列设置对话框、不新增显隐 / 列顺序调整（行排序仅限八张数据密集表）；#1179 交易与策略面与 #1180 管理与监控面均已落地，见下「其余原生表格」）。交易数据页持仓 tab 的 `trading-data:positions` 现有列设置保持不动。
  - **仪表盘持仓表**（ADR 0095；#1229）：去掉「详情」勾选；可调 13 列 = 账户列 + 12 个多空持仓列（多总 / 多今 / 多昨 / 多冻结 / 多开仓均价 / 多持仓均价 + 空方同 6 列），默认顺序账户列在前、随后多 6 列、空 6 列；12 个多空列 `defaultVisible=false` 默认隐藏、账户列默认可见（列元数据支持 `defaultVisible`，缺省 true；规范化按它决定新列 / 缺失列可见性；持久化中已有 `visible` 优先、未知列忽略；不做旧数据迁移）；这 13 列可显隐、上移 / 下移、恢复默认。固定核心列（合约代码、持仓差值、账户净仓、策略净仓及将来动态出现的策略列）纳入共享列宽引擎（自适应 64–640px、超长省略 + `title`、拖拽 / 键盘覆盖 64–1200px、双击或「重置列宽」回自适应、覆盖只本地不上行），但仍不进入对话框、不可隐藏 / 调整列顺序（行排序见「行排序」；固定核心列可参与行排序）；管理员「操作」列不进入对话框、不可隐藏 / 调整列顺序、无行排序入口；可调 13 列始终渲染在固定核心列之后、操作列之前，其顺序只在 13 列内部生效；「隐藏匹配行」、账户筛选、聚合计数、双击 / Enter 打开下单板与管理员操作列规则保留；空态 `colspan` 按可见列数计算并保底 1；默认仅显示固定核心列 + 账户列。`dashboard:positions` 只同步 `order` / `visible`，列宽只留本地。**冻结前两列「合约代码」「持仓差值」**：第二列 `left` 动态跟随首列当前渲染宽度（自适应测量或用户拖宽变化时同步更新，不写死像素），两列背景不透明；不匹配图标位于「持仓差值」单元格、为内置 `warning-fill` 实心警示三角（12px、位于差值左侧、保留警示色）；差值涨跌色 / 警示色 / `title` 与 data-test/aria 语义保留；`thead` 层叠高于冻结数据格（表头行 > 冻结 td，冻结表头格在表头上下文内最高），纵向滚动时冻结数据行不得遮住表头。
  - **仪表盘三表（#1229 / spec #1228）**：持仓 / 资金 / 委托三表的「账户」列只保留一列，值显示账户名称（空回落账户 ID，悬停 `title` 显示账户 ID），**不新增账户 ID / 账户名称列**；委托表「账户」列同样改为账户名称（空回落 ID）。委托表「合约」、资金表「账户」为固定核心首列（不可隐藏 / 调整列顺序、不进列设置、冻结；可参与行排序，见「行排序」）；委托状态图标仍留在合约格；委托与资金两表其余可调列不再做动态首列冻结（粗指针解除规则移除），两表固定核心首列纳入共享列宽引擎（自适应 / 超长省略 / 拖拽或键盘覆盖 / 重置），列宽覆盖只本地不上行。三表首列（持仓合约代码 / 委托合约 / 资金账户）保持加粗 500 + 首列强调色，其余数据格统一常规字重（400）与同一文字色（委托「均价」列去掉单独加深）；表头字重、买卖红绿、持仓差值涨跌色、警示色、状态标签、离线 / 撤单 / 废单 / 未知 / 占位 / 合成行弱化等语义样式保留。账户展示名按 webui-ws §5 第 16 条解析，不改路由、筛选与业务判定。仪表盘面板作用域内的 `.ds-table` 使用 `border-collapse: separate; border-spacing: 0`（全局 `.ds-table` 仍保持 `collapse`）：单元格保留 1px 透明 `border-bottom` 占盒模型，可见底线由单元格自绘 inset `box-shadow`（`--border-neutral-l1`）承担，冻结列不声明 `will-change` 合成层；底线在静止 / 纵向滚动 / 横向滚动 / 空表 / 单行 / 冻结与非冻结列下均可见，且不改变表头高、行高、列宽与表宽（#1304 / #1368）。三表固定核心首列（持仓合约代码 / 委托合约 / 资金账户）的实际 500 字重按 500 15px 测宽；其中持仓合约代码与委托合约的截断 `title` 判定与该测宽字体同源（资金账户的 `title` 恒为账户 ID，见上「账户」列口径）（#1304）。
  - **数据浏览器**：迁入同一列宽引擎，`pageId` 为 `data-browser:<表名>`，本地键按用户隔离；旧全局键 `dztrader:data-browser:column-widths:v1` 退役（不迁移、不再使用单独一套旧列宽实现；交易数据页旧列宽实现及其持久化键已随 #858 退役）；日期筛选 / 窄屏加载 / 虚拟滚动等既有义务保留。
  - **其余原生表格**（#1179 交易与策略面已落地：`strategy:list`、`trading-accounts:interface-accounts`、`trading-accounts:transfer-serials`、`market-sources:frontends`、`risk:pause`、`risk:stats-accounts`、`risk:threshold-inputs`、`risk:threshold-alerts`；#1180 管理与监控面已落地：`monitor:clock-servers`、`user-management:users`、`user-management:blacklist`、`user-management:whitelist`、`user-management:login-history`、`logs:error-aggregate`、`logs:level-control`）：只接列宽（本地模式：无列设置对话框、不新增显隐 / 列顺序调整（行排序仅限八张数据密集表）），共用 `useNativeTableColumnWidths`（组合共享引擎纯函数 + `useColumnWidths` + 按用户命名空间的本地适配器）。原生 `.ds-table` 表头 13px / 500、单元格 15px / 400，单元格水平内边距合计 20px（`--spacer-8` = 10px ×2；`horizontalPadding` 与 `TableTextCell` 的 `max-width = 列宽 − 20` 同源；缺省内边距仍 24px，仪表盘 / 交易数据页 / 数据浏览器不变）；非 `.ds-table` 的自定义原生表按实际渲染字体在调用点传局部 `headerFont` / `cellFont` 与实测水平内边距（出入金当日流水 11px、表头 500 / 单元格 400；系统监控时钟表 11px、表头 400 sans / 单元格按列混合：主机名 mono 500、数值 metric、状态 sans，测宽按宿主行头实际字体 mono 500 并计入「采用」chip 占位；水平内边距均 20px）；表宽按内容（`width: max-content; min-width: 0`，窄表右侧留空、宽表在横向滚动容器内滚动）；工具列 / 操作列用 `fixedWidth` 固定、不参与自适应与拖拽；带输入控件或带头像 / 徽标 / 等宽 `<code>` 的复合列声明 `minWidth`，并把头像盒 + 间距、chip 或等宽字体差计入测宽与截断判定（`title` 返回真实文本）；文本单元格用 `TableTextCell`，超 640 省略号 + 截断时 `title` 全文（与测宽同字体 / 内边距判定，未截断不给 title）；覆盖按用户隔离写入 `dztrader:table-column-state:v1:<user_id>` 对应 `pageId` 页条、只留本地不上行；双击列边界回自适应（共享 `ColumnResizeHandle`），不新增列设置对话框。
  - **列状态对象**：前端维护一个**可序列化的列状态对象**（`version` / `order` / `visible` / `widths`），**一次读写、一处版本号**；列的稳定身份是列 `key`（不是序号、不是显示名）。八张表各自以页面标识（`trading-data:<tab>` / `dashboard:orders` / `dashboard:funds` / `dashboard:positions`）分条，**状态互不干扰**；列宽由共享引擎统一计算并只留本地。每张表的差异只允许是页面标识、列数组（与交易数据页的导出取值函数；仪表盘各表无导出）。持久化里出现**未知列 → 忽略**；**新增列 → 回落默认顺序与默认可见性**（`defaultVisible`，缺省 true）——两条都必须显式实现，否则升级后会把状态套到错误的列上（表现为「某列莫名其妙消失」或「宽度跑到别的列」）。
  - **本地持久化按用户隔离**：localStorage 键以当前用户为命名空间（`dztrader:table-column-state:v1:<user_id>`，`<user_id>` 取前端 `auth.user.id`；用户身份未知时回退到无后缀键）。同一浏览器换用户登录**不得**读到上一个用户的列配置；列宽只在本用户 + 本设备的命名空间里。
  - **顺序与显隐跨设备同步**（走 §2.13 的 `table-column-state` 键）：`write` = **本地即时写 + 上行**；本地写保留「写前重读、只替换当前页面」（各 tab 用 `v-show` 同时挂载，否则后保存的实例会覆盖别人的状态）。上行只含 `order` / `visible`，**不得上行 `widths`**（服务端对 `widths` 回 400）。上行失败不回滚本地、不弹提示——本地是首帧兜底，刷新后重试同步。
  - **加载顺序**：`read` 同步取本地状态作**首帧**（无闪烁）；服务端 `GET` 到达后经 `hydrate(raw)` 注入（唯一注入出口，仍过 `normalizeTableColumnState`，**不得**直接给状态赋值）。**服务端有该页面条目时以服务端为准**（另一台设备的修改刷新后生效）；服务端无该条目（新用户 / 从未改过）时保留本地。远端到达前用户已改过顺序 / 显隐的，不得用远端覆盖用户刚做的操作。服务端 `version` 与当前结构版本不符 → 按「无状态」回落默认（不猜测迁移）。
  - **冲突**：最后写入赢，**不做冲突提示**；不承诺实时。跨设备语义是「另一台设备改的，下次加载生效」。
  - **窄屏渲染规则**：`hiddenBelow: 'md'` 只影响渲染、不写进持久化（同前；交易数据页五表的账户 ID 列已不再声明 `hiddenBelow`，#1229 前置口径 / 实现票 #1233）；列宽覆盖并入同一对象但只留本地并提供「重置列宽」出口（细则见上「用户覆盖（列宽）」）。
  - 入口是表格工具条上的「列」按钮 → 对话框面板（复用 `Modal` 的焦点陷阱 / 滚动锁 / `Esc` 只关最上层 / body 滚动锁），八张数据密集表复用**同一个**面板组件；面板每行 = 显隐复选框 + 列名 + 「上移 / 下移」按钮 + 「重置列宽」入口——**上移 / 下移是强制项**（WCAG 2.2 SC 2.5.7 要求拖动类操作有单指针的非拖动替代，「只给键盘等效」不算通过），表头拖动不在本机制内。「恢复默认」直接执行、不弹二次确认（可逆、不破坏数据），执行后以 toast 提供撤销入口。不新增第三方拖拽库。
- 统计（§2.9.5）无 WS 推送：前端按需轮询，建议与列表批量刷新同节流（≤1Hz），日切或 `data_changed{scope:"td"}` 后必须重拉。
- **账户配置页**（§2.9.7/§2.9.9）：
  - 账户列表以 `GET /api/td/accounts` 的注册表为视角（跨网关全集），按网关分发到各交易接口卡片；`available:false` 时展示降级提示，**不得**当作"无账户"。
  - **唯一性预检**：添加账户前先查注册表，发现 `account_id` 已被任何网关占用（含已禁用/离线）→ 前端直接提示冲突并**不发请求**。这只是体验优化，权威校验在 dzweb（409 `account_exists`）——两个客户端同时添加时只有服务端能裁决。
  - **删除账户必须二次确认**：无论账户当前是否登录（任意会话状态），删除前都必须弹一次确认对话框，并写清影响范围（配置移除 / 活跃会话被销毁并推 Offline / 交易数据不删，ADR 0045）。不得按登录状态跳过确认，也不得以「先登出」作为删除前置——网关侧 `RemoveAccount` 不受状态保护（契约 td-config §2.1）。
  - 编辑/启停/删除的 pending 以 WS `td_rtn_config` 清除（契约 webui-ws §2.2）；配置帧到达后整体覆盖本地镜像（全量，后到覆盖先到），不得用返回的 200 当作已生效。
  - 账户表单字段按网关的 `interface_type`（从 `instance_id` 派生，契约 td-config §1）选择；不展示明文密码（回报中恒为 `"****"`）。
  - 细状态（登录态/交易日/登录时间/进度）以 WS `td_rtn_status` 与 `progress` 为唯一来源，不从 `td_rtn_config` 推导。
  - **会话控制**（§2.9.10）：登录/登出的按钮规则与 pending 清除见契约 td-connection「前端义务」与 ADR 0051（登录仅 `progress.current <= progress.min` 可用；登出在任意非未登录态可用）；不以 HTTP 200 或 WS ack 判定结果，pending 由 `progress` / `td_rtn_status` 清除。
  - **手工下单**（§2.9.12）：仅 admin 可见入口；字段标签「策略ID」；默认、重新打开与空值提交都发 `/manual`；候选只列运行中策略 ID（不提供历史策略候选）；允许手输任意合法策略 ID（含未注册 / 未运行）；前端按与注册同源的策略 ID 命名规则做即时校验与提示、后端为权威——手输只允许 `/manual` 作为保留值，拒绝 `/external`、`/sync` 及其他 `/` 开头值；非保留输入按 ASCII 小写（仅 A–Z 折叠）匹配已注册策略，命中唯一策略时以注册表规范 ID 提交（如输入 Demo_0、注册表 demo_0 → 落为 demo_0）；未命中且语法合法允许原样提交并即时提示「未匹配到已注册策略，将按原样归属」；非法值后端回 400 `invalid_strategy_id`（ADR 0100）。成功响应携带 `order_id`，据此设 pending 并等待同 `order_id` 的 `td_order_report`（超时兜底见契约 webui-ws §5）；提交失败按 `code` 分类展示（`account_not_found` / `gateway_not_running` / `account_offline` / `invalid_strategy_id` 是预检拒绝，不带 `code` 的 400/503 是请求不可解释或基础设施不可用）。**不等待、不轮询**柜台结果——回报异步到达。表单不做 tick / 手数 / 涨跌停校验。`ORDER_REPORT` 只做数据面（更新委托状态 / 关闭等待态），不得由 `ORDER_REPORT(Rejected)` 的 `remark` 派生「委托被拒」本地 toast；后端异步失败（柜台 / 交易所拒单、网关本地拒单与补齐范围）以 `NOTIFY_UI` 进消息中心，`popup` 决定是否常驻 toast（账户 `Ready` 后柜台拒单常驻 toast，本地输入 / 状态校验类默认只进消息中心；登录重放等未 `Ready` 期间的拒单不产生通知；契约 notify-ui / ADR 0098）。纯前端校验、请求提交失败与等待超时本地反馈保留。
  - **手工撤单**（§2.9.13）：仅 admin 可见入口；撤单入口只对**非终态**开放（四个终态不提供入口；`Unknown` 可打开窗口但只展示原因、不给提交按钮；撤单动作只对可撤集合 `Submitting` / `NotTraded` / `PartTraded`）；来源不参与判定——外部单同等可撤（契约 webui-ws §5 第 18 条）；200 只表示已写入事件通道，pending 由原 `order_id` 的 `td_order_report` **离开可撤集合**（正常是 `Cancelled`；在途成交则 `AllTraded`；也可能转终态 `PartTradedCancelled`）或等待超时清除；**不得**把「200 + 无回报」当作撤单成功——未知委托编号与没有任何撤单定位上下文的委托不会产生任何回报（§2.9.13「不可撤 / 未知委托编号」、契约 webui-ws §5 第 18 条）。撤单被柜台拒绝时账户 `Ready` 后只进消息中心（`popup=false`，不弹 toast），未 `Ready` 期间只记日志不发通知（契约 notify-ui 账户阶段门）、委托状态不变。
  - **改价**（§2.9.13 → §2.9.12 串行编排）：柜台不支持改价，改价 = 先撤、等原单确认撤销、再按**未成交余量**报新单，两步都是本节已有的写端点，**没有新端点、不新增帧**。可观察顺序与失败分类（超时绝不自动重报、只有 `Cancelled` 能继续、两种失败的对账后果必须分开说）见契约 webui-ws §5 第 19 条。
  - **批量撤单**（§2.9.15）：仅 admin 可见入口；成功响应直接携带 `{matched, accepted, skipped, failed, leg_failed}`，**必须展示「已受理 n 笔 / 已跳过 m 笔」**（合规留证物要求），并把 `skipped` 标注为「已结束，无需撤」而不是失败。`accepted` 只表示请求已发出——被受理的那 n 行要等 `td_order_report` 到达才离开可撤集合，**不得**据响应立即把行标成已撤。504 超时的文案是「结果未确认，请查看委托列表」，**不得**自动重试。
- **数据浏览器页**（§2.11）：表清单与列元数据一律来自 `GET /api/data-browser/tables`（前端零硬编码表名与列清单）；行查询 `available:false` 时展示降级提示、**不得**显示 0 行冒充数据，`available:true` 且 `total=0` 时展示空态——两者必须可区分，empty_hint 优先于通用空态文案；删除确认框只展示中性通用提示（**不得**声称「删除后不可撤销」——对 `instruments` 两种来源都不严格成立：td 行会被写回、导入的退市行要重新导入才恢复），不得按表名硬编码逐表语义文案。
- **数据浏览器日期筛选与窄屏加载**（§2.11）：列元数据 `format` 为 `date` / `datetime` 的列，过滤行渲染「起始 / 结束」两个输入框而不是运算符下拉 + 单值；两端空 = 无日期条件，只填起始 = `ge`，只填结束 = `le`，两端都填 = `between`（起始 > 结束前端阻止提交，后端仍 400 兜底）；输入格式 `YYYY-MM-DD`；`datetime` 列按 UTC 日界解释（结束含当天全天），UTC 语义由输入占位符 `YYYY-MM-DD（UTC）` 与输入框 `title` / `aria-label`（含「结束含当天全天」）承担，**不再要求过滤行内单独可见的 UTC 提示行**；不按本地时区换算。日期列仍为起始 / 结束上下两个输入框；过滤控件（下拉框、单值输入、日期输入）统一 24px 高，普通单值输入不再在列向容器里拉伸，只有 `between` 横向范围容器内两输入均分宽度，无日期列的表输入框同样 24px 不塌缩。窄屏（与布局同条件：`max-width: 1024px` 或 `max-height: 600px`）使用顺序分页：首屏 `offset=0`，随后以已加载行数作为 `offset` 请求下一页并追加（每页沿用 `limit=200`）；页面级滚动，距底部约一屏时自动触发下一页，底部保留显式「加载更多」按钮（加载中禁用、失败可重试、全部加载完显示「已全部加载」）；显示「已加载 X / 共 N 行」；过滤 / 排序 / 删除后重置回第一页；加载更多保留已选行（查询变化仍清空选择）。桌面宽窗保留既有随机定位虚拟滚动。
- 删除入口仅 admin 可用；删除失败必须按 `code` 展示真错误（尤其 500 delete_failed 的「结果未确认」，不得说成已删除），**不得**当作降级静默吞掉、不得自动重试；删除成功后前端自行刷新当前查询（本页删除不广播 `data_changed`）。
- **数据管理子页·第三方导入**（路由 `/data/import`，§2.12）：
  - 提供商凭据页（`/data/providers`）与导入页（`/data/import`）**仅 admin 可见**（服务端仍兜底 403）；token 只展示脱敏值 `"****"`，提交时未修改则回传占位符——不得把占位符当真实值写出，也不得在日志 / 页面展示明文。
  - 向导是**独立整页**（#852）：桌面 / 平板为左侧竖向步骤条 + 正文 + 底部「上一步 / 下一步」；手机（<768）为顶部「第 N / 6 步」+ 正文 + 底部**固定**主按钮（窄屏不做横向步骤条）。六步顺序（提供商 → 品类 → 交易所 → 范围 → 模式 → 预览）不变；离开路由**不取消**在途批次，重新进入按 `GET /api/data-import/batches` 恢复同一批次。
  - 向导按 providers 目录渲染品类 / 交易所 / 范围 / 模式；禁用品类按 `disabled_product_classes` 展示服务端下发的原因并禁用，不得发出对应请求（品类清单与原因随目录变化，前端不得硬编码会变假的品类说明）。第 1 步的提供商状态按目录的 `status` 三档呈现「已配置 / 未配置 / 配置损坏」（与凭据页同一套文案映射）；`corrupt` 展示 `config_error` 原文并禁用「下一步」。
  - 创建批次后按 poll_after_ms 轮询批次详情；**202 只表示取数在跑，不等于导入完成**。预览必须展示四个计数（新增 / 可补 / 无变化 / 拒绝）与拒绝原因分类，不得只展示总数或把 0 行当成功；**批次级跳过统计 `batch.skipped` 必须与拒绝分类分开呈现**（「跳过 N 行」与「拒绝 M 行」各自按原因展开），暂存 0 行时明确说明是跳过导致还是提供商无数据（§2.12.3）。
  - 提交只在预览之后开放；提交成功后前端回到数据浏览页 `/data`，本次批次的最终四计数（连同批次级跳过统计）以**常驻行内文本**展示（不弹 toast，ADR 0080 决策 4；明细见消息中心通知）。取消 / 失败的原因留在向导页面上可回看。**结果未确认**（504 / 500 commit_unconfirmed、500 discard_failed）时文案只说「结果未确认，请刷新批次状态」，**不得**声称成功、不得自动重试；409 batch_busy 时按 poll_after_ms 继续轮询，**不得**连续重发写请求。
  - 409 preview_stale 必须重新拉预览并经用户确认后再提交，不得静默重试提交；确定失败（commit_rolled_back 等）后批次回到 ready，可重新拉预览再提交。
  - 提交 / 取消成功后前端自行刷新数据浏览器当前查询；本组端点不广播 `data_changed`（同 §2.11 删除例外）。
- **交易账户页行操作「更多」菜单**（#931 改密 / #932 出入金；契约 rest §2.9.18 / §2.9.19）：交易账户行操作列提供共享「更多」触发器（`aria-haspopup="menu"` / `aria-expanded`；菜单 `role=menu`、项 `role=menuitem`；键盘可操作、Esc/点击外部关闭、关闭后焦点归还触发器）。菜单项按权限/在线状态禁用并给可读原因（仅 admin；目标网关 Running、账户 Ready；暂停交易不阻止改密与出入金）；既有行操作入口保留；「更多」菜单含「修改密码」与「出入金」项。
- **改密弹窗**（§2.9.18）：从「更多」菜单「修改密码」打开；顶部切换「交易登录密码 / 资金密码」；字段 = 旧密码、新密码、确认新密码（`type=password`、合适 `autocomplete`、label 配对）与资金密码场景的币种（默认 `CNY` 可编辑）；**不套用 WebUI 用户口令的 12 位最小长度策略**，仅基本校验（非空、两次一致等）；提交前二次确认并展示影响提示（交易登录密码成功 → 当前会话保持在线，下次登录/重连使用新密码；资金密码成功 → 不影响登录会话，影响后续出入金验证）；提交中禁用；成功清空敏感字段并展示常驻结果；失败优先展示 `error_msg`，空时用带错误码的中文兜底；10 秒未确认只显示「未确认」、**不自动重试**；按 `request_id` 关联 `td_password_update_rsp`（`request_id=0` 或未匹配到当前请求不修改 pending/终态；重复/迟到幂等）；`notify_ui` 永不作 pending 清除信号；密码字段永不保存、不回显、不进日志/通知/WS/REST/本地存储。
- **出入金弹窗**（§2.9.19 / §2.9.20）：从「更多」菜单「出入金」打开；`Modal`（焦点陷阱 / 滚动锁 / `Esc` 只关最上层 / label 配对 / `role=alert` / `role=status` / focus-visible，复用 `useFieldId`）；顶部切换「入金 / 出金 / 当日流水」三块（默认入金，中性选中态、不使用红涨绿跌色；选「当日流水」显示流水面板；重新打开弹窗回到入金）；入金 / 出金字段 = 金额、银行代码、银行账号、银行密码、资金密码、币种（默认 `CNY` 可编辑）、客户类型（个人默认 / 机构）；必填与金额 > 0 且最多两位小数的基本校验，**不校验可取上限 / 柜台规则**；提交前二次确认摘要（方向、金额、银行账号 / 代码、客户类型、币种），确认后才发请求；提交中禁用防重入；成功后显示常驻等待态（**不把 HTTP 200 当到账**）；`td_transfer_rsp` 失败（`error_id != 0`）立即展示失败，`td_transfer_rtn` 更新最终成功 / 失败 / 被冲正终态；30 秒未收到 RTN 只显示「结果未确认，请到转账流水/资金面板核对」、**不自动重试**、不自动关闭；迟到且匹配的 RTN 仍可更新当前弹窗终态；重复 / 未知 / `request_id=0` 结果不重复改终态；失败优先展示非空 `error_msg`，空时用带错误码的中文兜底，不展示机器码原文或密码；`notify_ui` 永不作为 pending 清除信号；非敏感字段（银行代码、银行账号、币种、客户类型）按当前用户 + 账户写 localStorage（用户隔离键，如 `dztrader:td-transfer-bank:v1:<user_id>`）并在重开时回填、切换账户不串数据；银行密码 / 资金密码永不保存、不回显、不进日志 / 通知 / WS / REST，成功提交或关闭清空。**银行余额查询**（#934，§2.9.21）：入金 / 出金表单内提供「查询银行余额」按钮（**不新增独立入口 / tab / 页面 / 路由 / 面板 / 持久化**），用当前表单银行字段（银行代码、银行账号、银行密码、资金密码、币种、客户类型）发起，字段校验与转账一致；查询中禁用按钮并显示状态（`role=status`）；成功展示银行可用金额、银行可取金额与查询时间（`time=-1` 显示 `—`）；失败优先展示非空 `error_msg`，空时用带错误码的中文兜底（`role=alert`）；10 秒未收到结果只显示「结果未确认」、**不自动重试**、按钮恢复可重新查询；任一银行字段变化后旧结果清空 / 视为过期；只认 `account_id` 匹配 + `request_id` 匹配的 `td_bank_balance_rsp`，`request_id=0` / 未知 / 迟到不匹配的结果不误改当前状态，重复幂等，未确认后迟到的匹配结果可更新当前查询终态一次；409 `bank_balance_busy` 按失败展示原因并可重试；密码不进日志 / WS / REST / 通知 / localStorage / sessionStorage / URL / aria 错误文本，非敏感银行字段沿用现有用户隔离键；结果不落库、不新增独立入口或面板。**当日流水 tab 前端义务**：读 `GET /api/td/transfers` 当前账户当前交易日（`accounts` 带当前账户，`date` 缺省 = 服务端当前交易日）、提供手动「刷新」；请求代次守卫（过期响应丢弃）；加载中 / 空（无流水）/ 失败（含重试）/ 降级（`available:false`，展示统一降级文案并允许重试）**互斥展示**，不得用 0 或空表冒充无数据；列 = 时间（`-1` 显示 `—`）、方向（入金 / 出金 / 未知）、金额、状态（有效 / 已冲正 / 未确认 / 未知）、银行账号、平台流水号、银行流水号、期货流水号、错误信息（空显示 `—`）；**该 tab 不注册 WS**，不新增一级导航或仪表盘面板，不改变入金 / 出金提交与结果行为。
- **日志页与系统设置「日志」页签**（§2.5）：日志页只负责浏览（文件列表 + 查看 / 分析）；日志级别控制与逐进程 Flush 在系统设置页的「日志」页签（#847）。级别是**进程级全局设置**（`targets` 为进程名），不是模块 / logger 级——界面须如实写明生效范围是进程，且运行时改级别影响不到进程内某些转发用的日志通道；写操作（改级别 / Flush）仅管理员可用，非管理员须看到只读态并说明原因（不得隐藏该页签）；不提供批量选择 / 批量下发。
  - **窄屏筛选形态**（<768，#853）：四个筛选条件（文件 logger / 日期、内容级别 / 关键字）收成一个带「已生效条件数」徽标的「筛选」按钮，点开在面板内修改；收起后以 chips **一行**显示已生效条件，每个 chip 可单独移除；桌面（≥768）形态不变。两处判定必须同宽：布局重排走 CSS `@media`、行为分支走 `useBreakpoint` 的 md=768，不新增断点。
  - **空列表口径**（#853）：列表为空时必须能区分「筛选过窄」与「本来就没有数据」——文件列表空态按 logger / 日期是否生效区分；日志行空态按内容筛选是否生效 + 该文件是否真的为空（文件大小 / 同一文件的未筛选统计）区分。不得把筛空说成无数据，也不得把空文件说成筛选所致。
  - **复制当前结果**（#853）：把当前查看器里的行复制为**制表符分隔**文本（粘贴即得一张表），复用前端既有剪贴板与 TSV 转义实现，不新写一套；成功不弹 toast（「已复制」是纯操作回执），失败必须可见。**不提供 CSV 导出**，也不做单行展开详情（会破坏定高虚拟滚动）。
- **策略页与策略控制台**（§2.14）：
  - **策略页**（替换占位页）：数据以 `process_config` / `process_status` 实时镜像为主（`GET /api/strategies` 只是这份镜像的 REST 投影）：镜像到达即视为策略列表就绪并可渲染，同时清除与之矛盾的旧 REST 错误，一次 `GET /api/strategies` 失败不得遮住已恢复的镜像策略；重连后仍补拉一次列表 REST 作刷新与无 WS 兜底，错误态提供「重试」（契约 webui-ws §5 第 26 条 / §6）；列表含全部策略（含 `enabled=false`）；管理员操作：添加、修改元数据、启动、停止、移除、打开策略文件工作区（查看 / 管理策略文件与日志）、打开控制台；非管理员只读列表与状态，内容入口与写操作隐藏或禁用并说明原因；添加表单提交后以 202 `request_id` 对应 WS `strategy_register_result` 清除 pending；Python 策略标注「Python SDK 未就绪」；状态展示以文本标签而非颜色单独指示，映射表由后端权威字段推导：`Running` → 运行中；`Starting` → 启动中（等待行情源）；`Stopping` → 停止中；`Crashed && restart_pending` → 等待重启（重启中）；`Crashed && !restart_pending` → 已崩溃；`Stopped && enabled=true` → 已退出；`Stopped && enabled=false` → 已停止。**同一事实的展示映射只在本节定义**，其它契约引用本节。
  - **添加 / 编辑策略表单**：策略 ID 与「类型」不作为输入项（编辑弹窗只读展示后端派生值；添加表单只显示「由入口文件名自动解析」说明）；前端不得自行生成/覆盖策略 ID（原 `strategyIdFromExe` 预填实现随本设计删除）；入口为 `.py`（大小写不敏感）才显示「Python 解释器」，原生策略不渲染该字段且切换后值清空/忽略，留空表示自动解析；行情源为已注册 `dzmd_*` 下拉（显示运行中 / 未运行；已登记但未运行可选并提示「已登记但未运行，启动策略后将等待其就绪」；编辑时当前未注册的旧值仍以带警告的选项显示，不得静默丢失；不提供自由文本输入；登记 / 修改仍由后端校验 `md_source_not_registered`，仅手改配置允许暂时不存在的源并进入等待态）；重启策略使用标准控件：复选框「崩溃后自动重启」（默认关）+ 数字「最大重启次数」（开启时 ≥1，默认 3；按契约 `enabled=true && max_attempts=0` 等价于不重启）+ 数字「退避基数（秒）」（默认 5，第 N 次等待 N × 基数秒，最少 1 秒）；关闭时数字框禁用但保留值；提交始终显式携带完整 `{enabled, max_attempts, backoff_sec}`；`args` / `env` 保持 JSON 文本域。**添加策略成功判据**仍是匹配当前 `request_id` 的 WS `strategy_register_result{ok:true}`（HTTP 202 仅是受理）：成功到达后立即关闭「添加策略」弹窗并重置注册状态与表单（下次打开为空表单），同时刷新策略列表（由随后 `process_config` / `process_status` 推送完成），不展示弹窗内成功文案、不弹成功 toast；HTTP 202 等待态与失败（HTTP 4xx / 503 / 超时、WS `ok:false`）保持弹窗打开并显示错误、允许重试；不匹配 / 迟到的 `request_id` 不改变当前弹窗；提交中禁止关闭的守卫保留。
  - **路径选择器与路径字段浏览**（§2.14「路径浏览」；ADR 0102；已随 #1379 落地）：策略表单 6 个路径字段各加「浏览」按钮——入口路径、工作目录、Python 解释器（仅 `.py` 策略显示）、配置文件路径、简介文件路径、日志目录；入口路径 / Python 解释器 / 配置文件路径 / 简介文件路径选文件，工作目录 / 日志目录选目录。共享路径选择器：任意绝对路径只读浏览、无任何路径黑名单或白名单、仅管理员（服务端 403 兜底）；从当前输入值所在目录开始（无效则默认起点）；进目录 / 回上级 / 面包屑与路径显示；Windows 可切盘符；选中只回填对应输入框且仍可手改（不自动提交）；触屏 44px 命中区。编辑态入口路径不可改时「浏览」按钮随字段禁用并说明原因。选择器只回填输入框，不改变后端对路径字段的校验（路径字段只要求非空字符串、不做路径内容校验，ADR 0102）。
  - **配置编辑**：经由策略文件工作区打开已登记配置（同一实现，不保留第二套可编辑 UI）；仅按后端可编辑条件（`enabled=false && state=Stopped` 或 `state=Crashed && !restart_pending`）开放编辑，运行中 / 挂起重启时禁编辑并说明原因；保存带 `etag`；按 `code` 分类展示 409（`strategy_running` / `restart_pending` / `etag_mismatch`），`etag_mismatch` 提示比较 / 重新加载 / 放弃；语法错误展示 `line` / `column` / 原因；支持 JSON / TOML / INI / YAML / TXT，XML 拒绝；1 MiB 上限（配置内容超过 1 MiB → 413 `config_too_large`，不得截断后编辑；完整文件可下载）；只展示已登记入口（`config_path` / `readme_path` / `logs_dir`），未登记不显示对应入口。
  - **简介与日志**：简介以 Markdown 安全渲染（`html:false`、禁止裸 `v-html`）；日志只来自登记 `logs_dir` 的 `*.log`，在工作区 / 固定快捷入口（`key:"logs"`）作为只读视图展示：尾部约 256 KiB（按行对齐）、手动刷新、下载完整文件，不做实时 tail，截断时提示；日志与登记入口的只读 / 可写状态遵循工作区状态机。
  - **策略文件工作区**（§2.14；ADR 0099；只读部分 #1313、文本编辑 / 保存 / ETag 冲突 #1314、文件管理与传输隔离 #1315、审计 / 回收站 / 版本恢复 #1316、同目录重命名与行内 ⋯ 菜单 #1380、工具栏移位 / 拖入粘贴 / 批量冲突对话框 #1381 均已落地）：管理员从策略页打开非模态「策略文件工作区」浮窗；旧 520px「查看内容」Modal 退役，原「源码 / 配置 / 简介 / 日志」成为工作区固定快捷入口 / 只读视图，不保留两套可编辑 UI。复用非模态 `FloatingWindow`，同一份 opt-in `resizable` 实现同时服务策略控制台与文件工作区；「最大化 / 还原」是共享浮窗的 opt-in 能力，当前仅文件工作区开启（策略控制台不开启最大化；见 DESIGN.md 浮窗段）；独立状态与宿主挂 App 顶层、跨路由常驻、单实例（参照策略控制台宿主模式），打开另一策略即切换并重置工作区状态；位置 / 尺寸（含最大化状态）按用户在本机 + 视口档位记忆，独立 storageScope `dzstrategyfiles`（`localStorage`，不跨设备同步）；桌面可拖拽 / 缩放，平板贴边，手机底部面板（默认接近全屏）；默认 880×640（桌面高度生效并夹 `min(640, 视口高 - 48)`）、最小 480×360、最大视口 − 48；下单板保持既有不可调尺寸、不新增最大化。文件树根 = 策略 `work_dir`；根外已登记路径（`exe` / `config_path` / `readme_path` / `logs_dir`）进入左侧「已登记快捷入口」固定分组，点击在**当前工作区**打开对应文件 / 日志 / 二进制元数据（页面内打开，不外部跳转）；根内已登记文件在树中可见并固定显示；不开放任意绝对路径输入；全部操作 admin-only（非管理员不渲染入口，服务端 403 兜底）。文件树 / 详情显示名称、类型、大小、最后修改时间、编码 / 行尾（文本）、权限、只读原因；按类型显示 Material Icon Theme 彩色子集（见 DESIGN.md；未知用通用文件图标），二进制 / 日志用 `BIN` / `LOG` 徽标、已登记文件保留已登记徽标，单色 UI 图标不变；隐藏文件默认隐藏并可切换显示；支持展开 / 折叠、搜索 / 过滤、刷新。状态门禁以服务端返回的 `state` 为准：运行 / 受保护态（只读）允许浏览 / 预览 / 下载 / 新建空文件与空目录 / 上传新文件（目标不存在），禁止编辑已有文本、覆盖上传、删除、重命名（同目录）；可写态（停止且未启用，或崩溃未挂起重启）允许对根内所有文件（含入口 exe、日志）编辑 / 上传替换 / 删除 / 重命名（同目录） / 新建 / 下载；入口 exe 只能用二进制上传替换（不进文本编辑器），入口 exe / 日志 / 已登记文件的覆盖与删除 / 重命名（同目录）等破坏性操作须强确认并提示风险；配置保存复用既有配置校验 / 可编辑门禁 / 1 MiB / etag / 原子写（同一实现）。文本入口（Python 等）用 CodeMirror 6 编辑：按扩展名 / shebang / 内容嗅探识别 Python、C/C++、JSON、YAML、TOML、INI、Markdown、Shell 与纯文本（未知扩展名 plaintext，语言包按需懒加载）；Markdown 用 SafeMarkdown 预览；不引入 Monaco / LSP / IntelliSense / Minimap。多标签显示不同文件、dirty 圆点、关闭 / 切换确认；**显式保存**（拦截 Ctrl/Cmd+S，避免浏览器保存网页）、**无自动保存**；保存带 ETag，服务端冲突 `etag_mismatch` 时提供比较 / 重新加载 / 放弃；写失败不损坏旧文件并按要求重试 / 刷新。大文件与二进制：`≤1 MiB` 文本可编辑，`>1 MiB` 只读预览前 1 MiB 并提示截断 + 下载完整文件（绝不把截断内容写回）；日志只读尾部约 256 KiB（按行对齐）+ 手动刷新 + 下载；二进制只显示元数据并允许下载，不进文本编辑器（修复入口 exe 乱码）；上传走原始字节（≤4 MiB，不经 base64）、下载流式并支持单段 Range、大文件不整体载入；并发传输上限 / `too_many_transfers` / 大小错误按 `code` 分类提示。#1315 已落地的文件管理能力保留（只读态新建空文件 / 空目录与上传新目标；可写态完整文件管理含 exe / 日志、上传替换二进制 / exe、删除 / 重命名（同目录）、强确认与后果提示、错误码分类）；**跨目录移动与每行「移动」/「替换」按钮移除**（`/files/move` 已删除；重命名只改文件名、同目录生效；替换只发生在拖入 / 粘贴 / 上传撞到同名目标时）。**工具栏与标题**：工作区内容标题行右侧图标按钮组 = 「新建文件 / 新建目录 / 上传」（保留单文件「上传」入口与上传对话框）；「操作记录 / 回收站」收进同一行右侧的「⋯」更多菜单（原 `strategy-file-action-audit` / `strategy-file-action-trash` 入口保留为菜单项，两态均可查看）；内容标题行与浮窗窗口标题栏重复的标题去重；**不修改 `FloatingWindow` 窗口标题栏**（不放文件操作进窗口 chrome、不加 header slot）；新建 / 上传对话框既有行为与权限门禁不变。**行内「⋯」菜单**：每个文件 / 目录行提供「⋯」菜单——文件 = 重命名（行聚焦时 F2 也可打开）、下载、删除；目录 = 重命名、删除（目录不提供下载）；桌面细指针在 hover / 键盘聚焦时显形，`(hover: none)` 触屏常显；靠底边向上翻转并夹在视口内、触屏 44px 命中区；删除项用危险色；删除先弹确认并说明进回收站可恢复，受保护文件走强确认；只读 / 受保护态保留行内按钮但禁用并写明原因；下载从行菜单直接触发（走既有流式下载端点，无需先打开文件），预览工具栏的下载保留（同一实现）；重命名对话框只改文件名（不能填目录），同目录生效。**拖入与粘贴上传**：支持从本机文件管理器拖入工作区（`dragover` / `drop`）与 Ctrl/Cmd+V 粘贴剪贴板文件；落点规则 = 拖到目录行 → 该目录；拖到空白 / 粘贴 → 当前选中目录（选中文件则其父目录；无选中则根目录）；一次多个文件先整批预检，有冲突弹一个对话框列出冲突文件——[替换] 覆盖冲突项并继续上传无冲突项、[取消] 整批放弃一个都不传；受保护文件仍走强确认；文件大小上限（4 MiB）、并发限制（2）与只读态门禁（新目标可上传、覆盖仅可写态）不变；落点 / 冲突逻辑与现有上传对话框统一，不产生第二套上传实现；单文件「上传」入口与上传对话框保留（手机无法拖拽的必需入口）；替换只发生在冲突对话框，不保留每行替换按钮。「操作记录 / 回收站 / 历史」面板（两态均可查看）在右侧打开对应面板（`strategy-file-audit-panel` / `strategy-file-trash-panel`，可切换 / 关闭；含加载中 / 失败可重试 / 空态 / 刷新）：操作记录按 `id` 倒序游标分页（`next_cursor` 非空显示「加载更多」，以 `before_id` 追加去重并保持倒序），历史 `move` 审计行仍可展示（不迁移 / 不改写）；回收站 / 历史展示 `version` / `trash` 与 `active` / `restored` / `purged` 状态，`active` 条目可「恢复」——打开内联恢复确认框（`strategy-file-restore-dialog`，`role="dialog"` / `aria-modal="true"` / `useFocusTrap` / Esc，纳入单模态互斥），说明原路径与默认目标，可选目标输入留空恢复原路径，成功后关闭确认框、刷新回收站并重拉文件树（关闭受影响标签），失败按错误码映射（如 409 `file_exists`）在框内显示并保留输入；删除移入回收站、覆盖 / 保存前保留旧版本快照（默认保留最近 5 版 / 30 天，服务端可配）；写操作成功 / 失败均可在审计与结果中反映，删除 / 保存 / 上传成功后若对应面板已打开则刷新。文件工作区数据全部走 REST（无 WS 推送）；切换 / 刷新后重拉目录与当前文件 etag；失败按 `code` 分类（`strategy_read_only` / `confirmation_required` / `file_exists` / `file_busy` / `file_too_large` / `range_not_satisfiable` / `too_many_transfers` / `file_forbidden` / `not_text_file` / `invalid_path` / `file_not_found` 等）。
  - **策略控制台**：复用通用非模态浮窗组件（桌面自由拖动、平板贴边、手机底部面板），但使用独立状态与宿主，不与下单板共用单例；单实例，打开另一策略即切换并加载其历史（退订旧策略、订阅新策略）；标题显示策略 ID；不做策略切换下拉器；输入 / 输出每条记录一行（一帧一条，不按换行拆分），以文本标签「输入」/「输出」+ `>` 提示符 + 强调色与背景色共同区分（颜色不是唯一指示）；滚动区 `role="log"`、可访问名 / `aria-live` 等价、可键盘聚焦；输入仅管理员、仅 `state=Running` 且 `enabled=true` 可用（`state != Running` 或 `enabled=false` 时禁用并显示可见原因）；输入发送经 `POST .../console/input`、回显经 WS `strategy_output`（`direction="in"`，仅订阅连接可见）；历史经 REST 游标分页加载（服务端按 `id` 倒序返回、最新在前，§2.14），实时输出经 WS 订阅（`subscribe_strategy_output`，见契约 webui-ws §3/§5）；订阅建立后加载最新一页历史，边界重复按方向与内容前端去重（历史行有 `id`，实时消息无 `id`）；断线重连后重拉历史并重新订阅；关闭控制台退订；单条输出可能已在 SDK 写侧按单页上限截断，控制台须提示；输入超单页上限返回 400 不静默截断；非管理员订阅被拒（WS `error`）不建立订阅。**展示顺序与滚动**：日志统一按时间正序展示（最旧在上、最新在下）；历史页（服务端倒序返回）前端反转为正序，实时输出（含 `direction="in"` 回显）按到达顺序追加到底部；边界重复按方向与内容去重不变。维护「是否在底部」判定（距底 ≤ 24px）：在底部时新输出 / 输入回显到达自动滚到底；用户上翻后不抢滚动并显示「回到底部」入口（有新输出时可提示），点击后滚到底并恢复跟随；打开 / 切换策略与自己发送输入时强制回到底部；匹配该次输入的自身回显（`direction="in"`）到达时同样强制回到底部并恢复跟随（即使此前已上翻）。「加载更多」按钮移到日志顶部、加载更早一页插到顶部并保持当前视口锚点（已读内容不跳动），末页隐藏按钮、失败保留已有数据。**可调尺寸**：共享非模态浮窗组件新增 opt-in `resizable` 能力（同一份实现），策略控制台与策略文件工作区开启可调尺寸；「最大化 / 还原」是共享浮窗的 opt-in 能力，仅策略文件工作区开启（策略控制台不开启最大化；文件工作区默认尺寸 / 位置 / 最大化见本节「策略文件工作区」）；默认 560×600（桌面高度真正生效并由 `min(600, 视口高 - 48)` 夹紧），最小 360×320，最大为视口 − 48；桌面 / 平板可拖右边缘、下边缘或右下角同时改宽高，缩放手柄可用方向键微调（10px，Shift 50px），重置按钮同时恢复默认位置与尺寸；拖动 / 缩放后位置按既有夹紧规则重新夹在视口内，可调窗口整体不越出视口（固定尺寸调用方保持既有「至少 48px 可见」规则）；标题栏固定，日志区自适应填满剩余高度并内部滚动（去掉 60vh 上限），输入区固定底部；手机底部面板保持现有停靠 / 展开行为、不可调尺寸（可调宿主在手机上仍铺满停靠高度，日志内部滚动 / 输入固定底部）；尺寸按窗口标识 + 视口档位（沿用浮窗位置记忆 scope 与档位规则）存 `localStorage`、不跨设备同步；下单板保持 `resizable=false` 不可调。
  - **仪表盘**：策略面板只用真实数据、只展示 `enabled=true` 的策略、崩溃显示原因；只读不启停；双击或 Enter 打开控制台（非管理员提示无权限）；移除演示数据 / 演示横幅 / 演示标签与 `strategyNames` 绑定；策略标题显示策略 ID。**持仓表策略列**：「策略净仓」「持仓差值」取自 WS `system_alerts.positions`（契约 webui-ws §2.6 / §5 第 25 条；不改 `/api/td/positions` 行 schema）：行集合 = 实际持仓分组行与 `system_alerts.positions` 的并集（仅策略逻辑非零时生成合成行）；`positions_ready=false` / `status="unknown"` / 未评估显示 `—`，不以 0 或「匹配」冒充。**禁选**：除「消息」面板外，仪表盘所有面板（持仓 / 资金 / 委托 / 行情 / 策略，含非表格行）禁用文本选择；消息面板保留可复制；表单控件不受影响。**行操作列与触屏**：持仓 / 委托表的 `操作` 列在精细指针桌面隐藏（双击 / Enter 打开：持仓=下单板预填，委托=撤单对话框），在触摸主指针（`pointer: coarse`：手机 / 平板）显示显式行内操作按钮（仅 admin），**不以长按作为唯一入口**；**资金表不再提供行内 `操作` 列与逐行刷新按钮**，刷新入口在资金面板标题行「刷新全部在线账户」（契约 webui-ws §5 第 15 条）。
  - **保留配置设置**（登录用户可读、仅 admin 可改）：读 `GET /api/strategy-console/config`，保存以 WS `strategy_console_config` 清除 pending / 为生效信号；非法值被主进程拒绝时展示失败原因（`NOTIFY_UI` / 错误）并保持旧值。
  - **异常处理**：503 表示请求未到主进程（可直接重试）；409 按 `code` 分类；策略库降级 `available:false` 展示统一降级提示、不得用空数组冒充无历史、不重建库。
- 为保护 dzweb 单 IO 线程：桌面拖拽滚动条**松手才发**行查询（拖拽期间不打请求）；窄屏顺序加载只在触底 / 点击「加载更多」时单次触发下一页请求，不因连续滚动重复发请求；过滤输入**回车或防抖 300 ms 后**才发请求；以最后一次查询为准丢弃过期响应。
