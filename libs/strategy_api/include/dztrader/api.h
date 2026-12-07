/**
 * @file api.h
 * @brief dztrader 策略接口 — 纯 C 完整接口（ABI 兼容层）
 *
 * 包含所有 C 函数声明，通过 include 子文件获取类型和结构体定义：
 *   - version.h    — 版本号宏（CMake 生成）
 *   - data_type.h  — 宏、对齐、typedef、枚举、帧类型
 *   - error.h      — 错误码常量
 *   - struct.h     — 共享内存结构体、帧格式结构体
 *
 * 策略开发者通常通过 <dztrader.h> 获取完整接口。
 *
 * 字符串参数 NULL/"" 约定：
 *   身份标识类字符串参数（如 account_id、instrument_id），NULL 与空字符串 "" 语义相同。
 *   读侧（查询）：NULL/"" 表示不限定（通配）。
 *   写侧（设置）：NULL/"" 表示通配/清空所有。
 *   共享内存中统一用空字符串表示。
 */
#ifndef DZTRADER_API_H_
#define DZTRADER_API_H_

#include "data_type.h"

/* ==========================================================
 *  C 函数声明
 * ========================================================== */

DZ_BEGIN_C_DECLS

/** @brief 策略运行环境句柄（不透明指针） */
typedef struct DzContext DzContext;

/** @brief 结果集句柄 */
typedef struct DzResultSet DzResultSet;

/* ── 生命周期 ── */

/**
 * @brief 初始化运行环境
 *
 * 必须在调用其他任何函数之前调用。
 * 构造运行环境（事件通道读写器/信号量/订单ID元数据）。惰性幂等已废除：
 * 重复调用返回 NULL（调 dz_errcode() 获取错误码，为
 * DZ_EC_STRATEGY_ALREADY_INITIALIZED）；平台未启动（事件通道不可用）时
 * 返回 NULL，策略进程可安全报错退出而非崩溃。
 *
 * @return 非 NULL 为句柄，NULL 为失败（调 dz_errcode() 获取错误码）
 */
DZ_API DzContext* dz_init(void);

/**
 * @brief 释放策略运行环境
 *
 * 释放后不可再使用旧句柄；可重新调用 dz_init() 获得全新会话。
 * NULL 句柄为 no-op。
 *
 * @param ctx  句柄，可为 NULL
 */
DZ_API void dz_release(DzContext* ctx);

/* ── 句柄契约 ──
 * ctx 必须来自 dz_init() 返回值。传入 NULL 或野指针为未定义行为，SDK 不做检查。
 * 悬垂句柄（release 后使用）、重复 release、非本进程句柄均属用户错误，不设防。
 * dz_release 恰好调用一次，且只能传当前会话句柄（dz_init 最近一次成功返回的指针）；
 * 对非当前句柄调用 dz_release 属未定义行为。
 * 生命周期由单线程保证，SDK 不做线程同步（dz_init/dz_release 非线程安全）。
 * release 后重新 dz_init() 获得全新会话；事件信号量为同名复用（不重置计数），
 * 若 release 前有未消费的通知，新会话首次 dz_wait 可能立即返回（dz_next_event 排空自愈）。 */

/* ── 事件循环 ──
 * 标准主循环（C++ 引擎 run_strategy 即此形态）：
 *   for (;;) {
 *       while ((frame = dz_next_md(ctx)) != NULL) handle_md(frame);
 *       while ((frame = dz_next_event(ctx)) != NULL) handle_event(frame);
 *       dz_wait(ctx);   // 双通道取空后阻塞，直到新数据到达或定时器到期
 *   }
 * dz_wait 只等待不取帧；dz_next_md/dz_next_event 非阻塞推进游标；
 * 定时器推进唯一在 dz_next_event（无用户帧时触发并返回定时器帧）；
 * 后台线程置用户退出标志后可调 dz_wakeup(ctx) 唤醒事件循环。 */

/**
 * @brief 阻塞等待，直到有新数据可读或最近一个定时器到期
 *
 * 返回后通过 dz_next_md() / dz_next_event() 逐帧读取数据。
 * 高频模式下可不调用此函数，直接轮询 dz_next_md() / dz_next_event()。
 *
 * 等待行为（纯等待，不做定时器触发）：
 *   - 无待触发定时器：无限阻塞，仅被信号量 notify 唤醒（CPU=0）
 *   - 有待触发定时器：等待至最近到期时间返回；已到期则立即返回（免系统调用）
 *
 * 定时器推进点唯一在 dz_next_event()：到期定时器由 dz_next_event 触发
 * （通道无用户帧时）并经其返回。契约要求策略调用 dz_next_event 消费
 * 事件流——定时器是事件流的一部分，不调用则不触发（不设防）。
 */
DZ_API void dz_wait(DzContext* ctx);

/**
 * @brief 取下一帧事件数据
 *
 * 非阻塞，推进游标返回下一帧指针。无新帧则返回 NULL。
 * 返回的指针指向 DzFrameHeader，按 frame_type 解析 payload。
 *
 * 处理优先级：回补帧 > 用户帧 > 定时器帧 > 内部帧。
 *   - 断档回补帧（SDK 按账户级 seq 水位从 td 库查回后合成）前置返回，先于任何实时帧；
 *     断档触发帧在回补行之后、后续实时帧之前返回（契约 td-data-sync §回补交付序）；
 *   - 用户帧（本策略 TD 回报、定向本策略的 UI_INPUT、SHUTDOWN）直接返回，零计时器开销
 *     （断档触发帧除外：在回补行之后返回，见上条）；
 *     ORDER_REPORT/TRADE_REPORT 按 payload strategy_id == 本策略裸名定向
 *     （空/保留策略标识/他策略拦截，见《帧契约：策略》「策略 SDK 事件拦截总则」）；
 *     POSITION_INFO/TRADING_ACCOUNT 不按策略过滤、全量放行，但先过账户级 ingest 过滤
 *     （seq ≤ 水位/重复成交不回传，断档由回补补齐）；UI_INPUT/SHUTDOWN 按 instance_id 定向；
 *     UI 域 TD 帧（风控拒绝/出入金/改密）由 SDK 直接丢弃，不返回策略用户；
 *   - 通道无用户帧时（通道空或 32 上限让位）触发到期定时器并返回定时器帧；
 *   - 平台内部帧（SHM 预加载通知、订阅者刷新、日志/SHM 配置等）由 SDK
 *     内部消费，不返回给策略；其中 PRELOAD_EVENT_SHM / PRELOAD_MD_SHM
 *     触发 SDK 内部随机延迟预加载，NOTIFY_MD_STARTED 触发自动补订阅。
 *   - SHUTDOWN（定向本策略）由 SDK 完成内部清理后放行。
 *   - 每次调用最多连续消费 32 条内部帧，超过则本次让位（优先返回已到期
 *     定时器帧，否则 NULL，下次调用继续处理），防止内部帧洪峰饿死 dz_next_md。
 *
 * ingest 语义（契约 strategy "SDK ingest 过滤职责"）：TD 推送帧在返回策略用户前
 * 完成账户级 seq 水位过滤/断档回补/成交去重/seq 倒退重置，策略回调语义不受影响。
 *
 * 定时器帧（DZ_FRAME_SCHEDULE，dz_schedule_* 触发）为 SDK 本地合成，
 * 指针仅在下次 dz_next_event / dz_release 调用前有效，需要留存请自行拷贝。
 * 调用约定：取完所有已就绪事件帧后再调用 dz_wait（dz_wait 只看堆定时器，
 * 不看已合成未领取的定时器帧）。
 *
 * @return 帧指针，无数据返回 NULL
 */
DZ_API const void* dz_next_event(DzContext* ctx);

/**
 * @brief 取下一帧行情数据
 *
 * 非阻塞，推进游标返回下一帧指针。无新帧则返回 NULL。
 * 返回的指针指向 DzFrameHeader，按 frame_type 解析 payload。
 *
 * @param ctx  策略运行环境
 * @return 帧指针，无数据返回 NULL
 */
DZ_API const void* dz_next_md(DzContext* ctx);

/**
 * @brief 唤醒事件循环：post 自身信号量
 *
 * 后台线程置位用户退出标志后调用，可让阻塞中的 dz_wait 立即返回；
 * 被唤醒后策略自行检查共享内存通道是否有新数据。
 *
 * 线程安全：可在任意线程调用（底层 sem_post/ReleaseSemaphore 线程安全），
 * 前提是 ctx 在调用期间存活（子线程 join 需先于 dz_release）。
 * 典型用法：后台线程（定时器/数据线程）唤醒主事件循环。
 */
DZ_API void dz_wakeup(DzContext* ctx);

/* ── 定时器 ──
 *
 * 单线程契约：定时器推进点唯一在 dz_next_event()（通道无用户帧时 tick），
 * dz_wait() 仅负责等待（无定时器无限阻塞 / 有定时器等待至最近到期）。
 * dz_schedule_* 必须在主循环线程调用（与句柄契约一致）。触发事件以
 * DZ_FRAME_SCHEDULE 帧经 dz_next_event() 返回，不写入共享内存。
 * SDK 内部任务（SHM 预加载随机延迟）与用户定时器共用队列，但内部 ID 对用户
 * 不可见，dz_schedule_cancel / dz_schedule_cancel_all 结构上无法误删内部定时器。 */

/**
 * @brief 一次性延时定时器
 *
 * @param ctx      策略运行环境
 * @param delay_ms 延迟毫秒数，必须 > 0
 * @return 定时器 ID（uint64）；失败返回 DZ_TIMER_INVALID（调 dz_errcode 获取错误码）
 */
DZ_API DzTimerId dz_schedule_after(DzContext* ctx, int32_t delay_ms);

/**
 * @brief 周期定时器
 *
 * 每 delay_ms 触发一次，不取消则一直触发。按「上次到期点 + interval」重排不漂移；
 * 策略停滞期间错过的整周期不再补触发。
 *
 * @param ctx      策略运行环境
 * @param delay_ms 触发间隔毫秒数，必须 > 0
 * @return 定时器 ID；失败返回 DZ_TIMER_INVALID
 */
DZ_API DzTimerId dz_schedule_every(DzContext* ctx, int32_t delay_ms);

/**
 * @brief 一次性定点定时器（wall clock）
 *
 * 在下一个本地时间点触发一次。time_of_day_ms 为距午夜毫秒数，
 * 如 14:55:00 → 53,700,000。已过的时间点次日触发。
 *
 * @param ctx            策略运行环境
 * @param time_of_day_ms 距午夜毫秒数，[0, 86_399_999]
 * @return 定时器 ID；失败返回 DZ_TIMER_INVALID
 */
DZ_API DzTimerId dz_schedule_at(DzContext* ctx, int32_t time_of_day_ms);

/**
 * @brief 每日定点定时器（wall clock）
 *
 * 每天该时间点触发，不取消则一直触发；每次触发后重算次日时间点，
 * 自动适应时区/夏令时变化。
 *
 * @param ctx            策略运行环境
 * @param time_of_day_ms 距午夜毫秒数，[0, 86_399_999]
 * @return 定时器 ID；失败返回 DZ_TIMER_INVALID
 */
DZ_API DzTimerId dz_schedule_daily(DzContext* ctx, int32_t time_of_day_ms);

/**
 * @brief 取消指定定时器
 *
 * @param ctx      策略运行环境
 * @param timer_id 定时器 ID（dz_schedule_* 返回值）
 * @return true 已取消；false 定时器不存在（无效/已触发/内部定时器 ID），
 *         调 dz_errcode 获取错误码（DZ_EC_TIMER_NOT_FOUND）
 */
DZ_API bool dz_schedule_cancel(DzContext* ctx, DzTimerId timer_id);

/**
 * @brief 取消全部用户定时器
 *
 * 仅清用户定时器（含已合成未领取的定时器帧）；SDK 内部定时器不受影响。
 *
 * @param ctx 策略运行环境
 * @return true 成功
 */
DZ_API bool dz_schedule_cancel_all(DzContext* ctx);

/**
 * @brief 获取策略可执行文件所在目录路径
 *
 * 路径以 / 或 \ 结尾。
 *
 * @return 目录路径字符串
 */
DZ_API const char* dz_strategy_home(DzContext* ctx);

/**
 * @brief 获取策略ID
 *
 * 策略ID全局唯一，用于 IPC 命名、配置、日志、展示。
 *
 * @return 策略ID字符串
 */
DZ_API const char* dz_strategy_id(DzContext* ctx);

/* ── 交易接口 ── */

/**
 * @brief 下单
 *
 * 订单 ID 由平台生成，通过 DzOrderReport 推送返回。
 *
 * @param account_id       账户标识
 * @param instrument_id    合约代码
 * @param direction        买卖方向（DZ_DIRECTION_LONG / DZ_DIRECTION_SHORT）
 * @param price_type       价格类型（DZ_PRICE_LIMIT / DZ_PRICE_MARKET 等）
 * @param price            限价/触发价（市价单传 0）
 * @param volume           委托量
 * @param position_effect  开平仓
 * @return >= 0 为订单 ID，< 0 表示失败（调 dz_errcode() 获取错误码）
 */
DZ_API DzOrderId dz_place_order(DzContext* ctx,
                                const char* account_id,
                                const char* instrument_id,
                                DzDirection direction,
                                DzPriceType price_type,
                                double price,
                                DzVolume volume,
                                DzPositionEffect position_effect);

/**
 * @brief 撤单
 *
 * @param account_id  账户标识（与下单时一致，网关按此路由撤单帧）
 * @param order_id    要撤销的订单 ID
 * @return true 成功，false 失败（调 dz_errcode() 获取错误码）
 */
DZ_API bool dz_cancel_order(DzContext* ctx, const char* account_id, DzOrderId order_id);

/**
 * @brief 订阅行情合约
 *
 * @param ctx               策略运行环境
 * @param instruments       合约代码数组，NULL 或 count=0 为无效调用
 * @param count             合约数量
 * @param replace_previous  true=先取消该策略在当前行情源的所有旧订阅，再订阅新合约
 * @return true 请求已写入事件通道且 SDK 期望集合已同步；false 失败（调 dz_errcode() 获取错误码）
 */
DZ_API bool dz_subscribe(DzContext* ctx,
                         const char* const instruments[],
                         uint32_t count,
                         bool replace_previous);

/**
 * @brief 取消订阅行情合约
 *
 * instruments 为 NULL 或 count 为 0 时，取消该策略在当前行情源的所有订阅。
 *
 * @param ctx          策略运行环境
 * @param instruments  合约代码数组，NULL 或 count=0 表示取消所有订阅
 * @param count        合约数量
 * @return true 请求已写入事件通道且 SDK 期望集合已同步；false 失败（调 dz_errcode() 获取错误码）
 */
DZ_API bool dz_unsubscribe(DzContext* ctx, const char* const instruments[], uint32_t count);

/**
 * @brief 设置策略逻辑持仓
 *
 * 逻辑持仓 = 策略认为应该持有的仓位，用于 UI 监控策略持仓与账户实际持仓的偏差。
 *
 * @param account_id     账户标识，NULL/"" 表示所有账户该策略的逻辑持仓设为 0（net_volume
 * 忽略，固定为 0）
 * @param instrument_id  合约代码，account_id 有效时 NULL/"" 表示该账户该策略的所有品种逻辑持仓设为
 * 0（net_volume 忽略，固定为 0）； account_id 为 NULL/"" 时此参数忽略
 * @param net_volume     净手数（DzLargeVolume 聚合量；正=多，负=空，0=无持仓）
 * @return true 成功，false 失败（调 dz_errcode() 获取错误码）
 */
DZ_API bool dz_set_logical_position(DzContext* ctx,
                                    const char* account_id,
                                    const char* instrument_id,
                                    DzLargeVolume net_volume);

/**
 * @brief 查询账户登录状态（异步, fire-and-forget）
 *
 * 写 TD_QUERY_ACCOUNT_STATUS basic 广播帧; td 网关按配置应答
 * DzAccountStatus(DZ_FRAME_ACCOUNT_STATUS) 帧（经 on_account_status 回调到达）。
 * 应答与主动推送为同一种帧, 无请求-响应关联。
 * 查不到任何运行中网关管理该账户时由 master 兜底应答
 * (该帧 gateway_name 为空串 = 平台生成, ADR 0058)。
 * 策略侧可把 gateway_name 当作只读运行态判断依据 (日志 / 告警 / 按接口聚合), 但它不是稳定
 * 标识 (网关名是运行期实例名, 改名 / 换实例 / 账户迁移即变), 只覆盖当前有网关在报的账户,
 * 且不改变下单路由 (下单帧按 account_id 归属路由, 平台不支持按网关下单)。
 * 历史帧不重放: 策略启动时初始状态必须经本函数获取 (契约 account-status)。
 *
 * @param account_id  账户标识，NULL/"" 表示查询所有账户
 * @return true 请求已写入事件通道，false 失败（调 dz_errcode() 获取错误码）
 */
DZ_API bool dz_query_account_status(DzContext* ctx, const char* account_id);

/* ── UI 通知 ── */

/**
 * @brief 向 UI 消息中心投递通知消息
 *
 * 策略名自动关联（取自 ctx），无需传参。
 *
 * @param level    消息级别（DZ_NOTIFY_INFO / DZ_NOTIFY_WARN / DZ_NOTIFY_ERROR）
 * @param message  消息内容（UTF-8，策略自行组织）
 * @param popup    是否弹窗
 * @return true 成功，false 失败（调 dz_errcode() 获取错误码）
 */
DZ_API bool dz_notify_ui(DzContext* ctx, DzNotifyLevel level, const char* message, bool popup);

/**
 * @brief 向 UI 发送输出数据
 *
 * 与 dz_notify_ui 的区别：
 *   dz_notify_ui  — 通知消息，有级别和弹窗，类似日志/告警（主动推送）
 *   dz_output_ui  — 自主输出，无级别无弹窗，类似 stdout
 *
 * 典型场景：策略主动向 UI 输出运行状态/自定义数据；也可作为对 UI 输入
 * （UI_INPUT）的响应。
 *
 * 策略名自动关联（取自 ctx），无需传参。
 *
 * @param data  输出数据（UTF-8 文本或 JSON，策略自行组织格式）
 * 数据超过单页可写上限时按字节截断；上限 = min(1MB, 通道页大小 - 帧头开销)，
 * 由 SDK 自动计算。通道页过小无法容纳任何 payload 时返回 false。
 * @return true 成功，false 失败（调 dz_errcode() 获取错误码）
 */
DZ_API bool dz_output_ui(DzContext* ctx, const char* data);

/* ── 数据库接口 ── */

/** @brief 不透明数据库句柄 */
typedef struct DzDatabase DzDatabase;

/**
 * @brief 打开数据库（显式路径；**过渡期入口**）
 *
 * 交易库按给定路径**只读打开**（库文件不存在时报错、不自动建库）；合约查询走的行情库
 * 仍按部署路径（`DZTRADER_HOME`）懒打开。**生产调用点已全部迁到 `dz_db_open_lazy()`**
 * （#648），本入口仅过渡期保留、随 #649 删除——ADR 0074 决策 1 取消了「调用方自带路径」
 * 这条语义。
 *
 * @param path  数据库文件路径（NULL / 空串 = 参数错误）
 * @return 非 NULL 为句柄，NULL 为失败（调 dz_errcode() 获取错误码）
 */
DZ_API DzDatabase* dz_db_open(const char* path);

/**
 * @brief 打开本地交易库（固定路径；**过渡期入口**）
 *
 * **生产调用点已全部迁到 `dz_db_open_lazy()`**（#648），本入口仅过渡期保留、随 #649 删除
 * ——ADR 0074 决策 1：分库后「默认库」不唯一，保留它必然要在「默认打开哪个库」上做选择，
 * 而那是调用方的语义。
 *
 * 交易库固定为本地 SQLite `<DZTRADER_HOME>/db/trade.db`（ADR 0041），**只读打开**，
 * 库不存在时失败、不自动建库。路径只由 `DZTRADER_HOME` 决定：`database.json` 的
 * 交易段与 `DZTRADER_DB_*` 环境变量不再影响交易库选择（ADR 0044 决策 3）。
 *
 * 语义 = 无参入口的句柄 + 调用时立即打开交易库：每次调用返回**独立句柄**（各自一个只读
 * Session，可独立关闭/独立线程使用），库不可用时本次调用即失败。#648 起内部实现已收敛到
 * `dz_db_open_lazy()` 的同一套句柄（不再有进程级连接缓存）。
 * 注意 `dz_init` 并非"完全不碰 DB"——它为装载 ingest 水位会按 ingest 的懒打开路径只读
 * 访问一次交易库（失败则降级不过滤）；这里的"懒"专指**默认查询库入口**不提前建立。
 *
 * 不变量：同一部署内写端（td）与本读端必须指向同一文件——路径只由 `DZTRADER_HOME`
 * 决定，运行期不提供切换（写 A 读 B 会让水位/回补静默失效）。
 *
 * @return 非 NULL 为句柄（交由调用方，须传给 dz_db_close 释放），
 *         NULL 为失败（调 dz_errcode() 获取错误码：库不存在/非库/无权限 =
 *         `DZ_EC_DB_OPEN_FAILED`）
 */
DZ_API DzDatabase* dz_db_open_default(void);

/**
 * @brief 打开数据库句柄（不打开任何库；按域懒打开）
 *
 * **生产调用点唯一入口**（#648 迁移完成）；#649 删除两个旧入口后本函数更名为无参的
 * `dz_db_open()`。
 *
 * 返回**空句柄**：本函数不打开任何数据库文件，也不要求库已存在。句柄第一次访问某个域时
 * 才打开对应库并建立只读连接——账户交易数据查询（委托/成交/持仓/资金）→
 * `<DZTRADER_HOME>/db/trade.db`；合约查询 → `<DZTRADER_HOME>/db/market.db`。某个域从未被
 * 访问则始终不打开，因此只用一个域的策略不会被另一个库的不可用或版本不符牵连。
 *
 * 路径只由部署环境（`DZTRADER_HOME`）决定：本接口没有 path 参数，调用方无从指向别的文件，
 * 「写端与读端必须指向同一文件」由结构保证、运行期不提供切换。
 *
 * 线程模型：句柄内每个域一条**非线程安全**连接，句柄不可跨线程共享；策略各线程各持一个
 * 句柄即可（ADR 0074 决策 1）。
 *
 * 打开失败是**逐句柄**的：某域首次访问打开失败后，本句柄对该域的后续访问直接返回同一
 * 错误、不再重试；要重试请关闭句柄后重新打开（新句柄），或重启进程。失败错误码见
 * `dz_errcode()`，典型为 `DZ_EC_DB_OPEN_FAILED`（库不存在 / 非库 / 无权限）。
 *
 * @return 非 NULL 为句柄（交由调用方，须传给 dz_db_close 释放）；
 *         NULL 为系统级失败（如内存不足，调 dz_errcode() 获取错误码）
 */
DZ_API DzDatabase* dz_db_open_lazy(void);

/**
 * @brief 关闭数据库
 *
 * 释放句柄**及其已打开的全部库**（交易域/行情域各自独立，没被访问过的域自然没打开）；
 * 无失败路径，恒返回 true（NULL 为安全 no-op）。
 *
 * 句柄 = 本次调用独占的连接集合，不与其他句柄共享连接；关闭一个不影响其他仍在用的句柄。
 *
 * @param db  数据库句柄
 * @return 恒为 true
 */
DZ_API bool dz_db_close(DzDatabase* db);

/* ==========================================================
 *  DzResultSet — 查询结果集（不透明结构体 + 独立函数）
 *
 *  统一的二维表格结果集，逐行遍历、按列索引取值。
 *  适用于数据库查询（当前仅 td 库只读查询；无实时查询入口）。
 *  策略负责调用 dz_resultset_close() 释放。
 *
 *  使用模式：
 *  @code
 *    DzResultSet* rs = dz_db_query_order(db, NULL, NULL, DZ_DATE_NA);
 *    if (!rs || dz_resultset_status(rs) != 0) { // 错误处理 }
 *    while (dz_resultset_next(rs)) {
 *        int64_t order_id = dz_resultset_get_int64(rs, 0);
 *        double price     = dz_resultset_get_float64(rs, 1);
 *    }
 *    dz_resultset_close(rs);
 *  @endcode
 * ========================================================== */

/* ── 状态与遍历 ── */

/**
 * @brief 移到下一行记录
 *
 * 首次调用前游标位于第一行之前，首次调用移到第一行。
 *
 * @param rs  结果集句柄
 * @return true 当前有数据行，false 已到末尾
 */
DZ_API bool dz_resultset_next(DzResultSet* rs);

/* ── 列元信息 ── */

/**
 * @brief 获取列类型
 *
 * @param rs     结果集句柄
 * @param index  列索引
 * @return DzColumnType 枚举值，若该列为无效值或不存在则返回 DZ_COL_TYPE_NULL
 */
DZ_API DzColumnType dz_resultset_column_type(DzResultSet* rs, uint32_t index);

/* ── 当前行取值 ── */

/**
 * @brief 当前行指定列是否为 NULL
 *
 * @param rs     结果集句柄
 * @param index  列索引
 * @return true 值为 NULL/缺失，false 值有效
 */
DZ_API bool dz_resultset_is_null(DzResultSet* rs, uint32_t index);

/**
 * @brief 获取 int64 值
 *
 * @param rs     结果集句柄
 * @param index  列索引（0-based）
 * @return int64_t 值，类型不匹配或 NULL 则返回 INT64_MAX
 */
DZ_API int64_t dz_resultset_get_int64(DzResultSet* rs, uint32_t index);

/**
 * @brief 获取 float64 值
 *
 * @param rs     结果集句柄
 * @param index  列索引
 * @return double 值，类型不匹配或 NULL 则返回 DBL_MAX
 */
DZ_API double dz_resultset_get_float64(DzResultSet* rs, uint32_t index);

/**
 * @brief 获取字符串值
 *
 * @param rs     结果集句柄
 * @param index  列索引
 * @return 字符串指针，类型不匹配或 NULL 则返回 ""
 */
DZ_API const char* dz_resultset_get_string(DzResultSet* rs, uint32_t index);

/**
 * @brief 获取 bool 值
 *
 * @note 无法区分"值为 false"和"值为 NULL"，建议先调 dz_resultset_is_null 判断。
 *
 * @param rs     结果集句柄
 * @param index  列索引
 * @return bool 值，类型不匹配或 NULL 则返回 false
 */
DZ_API bool dz_resultset_get_bool(DzResultSet* rs, uint32_t index);

/* ── 生命周期 ── */

/**
 * @brief 关闭结果集，释放相关资源
 *
 * 关闭后不可再使用该句柄。NULL 安全。
 *
 * @param rs  结果集句柄，可为 NULL
 */
DZ_API void dz_resultset_close(DzResultSet* rs);

/**
 * @brief 获取结果集状态
 *
 * 0 表示成功，非 0 为错误码（与 DZ_EC_* 对齐）。
 *
 * @param rs  结果集句柄
 * @return 状态码，rs 为 NULL 返回 DZ_EC_INTERNAL
 */
DZ_API int32_t dz_resultset_status(DzResultSet* rs);

/**
 * @brief 获取列数
 *
 * @param rs  结果集句柄
 * @return 列数，rs 为 NULL 返回 0
 */
DZ_API uint32_t dz_resultset_column_count(DzResultSet* rs);

/**
 * @brief 获取列名
 *
 * 返回指针指向内部字符串，生命周期同 DzResultSet。
 *
 * @param rs     结果集句柄
 * @param index  列索引
 * @return 列名，index 越界或 rs 为 NULL 返回 ""
 */
DZ_API const char* dz_resultset_column_name(DzResultSet* rs, uint32_t index);

/* ── 查询接口（返回 DzResultSet） ── */

/**
 * @brief 查询委托（按交易日）
 *
 * 返回该交易日的委托行，列 = 业务列 + `seq`（**不含**平台内部列 `gateway`/`ext`），
 * 行序 = `seq` 升序。列名/列序与 `tdstore` schema 声明单源。
 *
 * @param db             数据库句柄
 * @param account_id     账户标识，NULL/"" 表示不限定
 * @param instrument_id  合约代码，NULL/"" 表示不限定
 * @param date           交易日（距纪元天数）；`DZ_DATE_NA` = **账户锚点日**
 *                       （该账户 `positions`/`trading_accounts` 两张快照表的 `MAX(date)`，ADR
 * 0046）
 * @return 非 NULL 为结果集（需 dz_resultset_close），NULL 为失败（调 dz_errcode() 获取错误码）
 */
DZ_API DzResultSet* dz_db_query_order(DzDatabase* db,
                                      const char* account_id,
                                      const char* instrument_id,
                                      DzDate date);

/**
 * @brief 查询成交（按交易日）
 *
 * 返回列/行序/`date` 语义同 {@link dz_db_query_order}（对应 `trades` 表）。
 *
 * @param db             数据库句柄
 * @param account_id     账户标识，NULL/"" 表示不限定
 * @param instrument_id  合约代码，NULL/"" 表示不限定
 * @param date           交易日（距纪元天数）；`DZ_DATE_NA` = 账户锚点日
 * @return 非 NULL 为结果集（需 dz_resultset_close），NULL 为失败（调 dz_errcode() 获取错误码）
 */
DZ_API DzResultSet* dz_db_query_trade(DzDatabase* db,
                                      const char* account_id,
                                      const char* instrument_id,
                                      DzDate date);

/**
 * @brief 查询持仓（按交易日）
 *
 * 返回列/行序/`date` 语义同 {@link dz_db_query_order}（对应 `positions` 表）。
 *
 * @param db             数据库句柄
 * @param account_id     账户标识，NULL/"" 表示不限定
 * @param instrument_id  合约代码，NULL/"" 表示不限定
 * @param date           交易日（距纪元天数）；`DZ_DATE_NA` = 账户锚点日
 * @return 非 NULL 为结果集（需 dz_resultset_close），NULL 为失败（调 dz_errcode() 获取错误码）
 */
DZ_API DzResultSet* dz_db_query_position(DzDatabase* db,
                                         const char* account_id,
                                         const char* instrument_id,
                                         DzDate date);

/**
 * @brief 查询交易账户资金（按交易日）
 *
 * 返回列/行序/`date` 语义同 {@link dz_db_query_order}（对应 `trading_accounts` 表）。
 *
 * @param db         数据库句柄
 * @param account_id 账户标识，NULL/"" 表示不限定
 * @param date       交易日（距纪元天数）；`DZ_DATE_NA` = 账户锚点日
 * @return 非 NULL 为结果集（需 dz_resultset_close），NULL 为失败（调 dz_errcode() 获取错误码）
 */
DZ_API DzResultSet* dz_db_query_trading_account(DzDatabase* db,
                                                const char* account_id,
                                                DzDate date);

/**
 * @brief 查询 K 线数据（归档域，**当前未实现**）
 *
 * 归档域（tick/bar 历史存储）尚未落地：本接口保留声明，但恒返回 NULL 且
 * `dz_errcode()` 为 `DZ_EC_NOT_IMPLEMENTED`。schema、生产者与查询语义随归档域
 * spec 一起设计（ADR 0018/0019）；策略侧实时 K 线由策略自行聚合，不经本接口。
 *
 * @param db             数据库句柄（当前忽略）
 * @param instrument_id  合约代码
 * @param bar_period     K 线周期（秒数）
 * @param adjust_type    复权方式（语义随归档域 spec 定稿）
 * @param start_date     起始日期（距纪元天数），0 表示不限定
 * @param end_date       结束日期（距纪元天数），0 表示不限定
 * @return 恒为 NULL（`DZ_EC_NOT_IMPLEMENTED`）
 */
DZ_API DzResultSet* dz_db_query_bar(DzDatabase* db,
                                    const char* instrument_id,
                                    int32_t bar_period,
                                    DzAdjustType adjust_type,
                                    DzDate start_date,
                                    DzDate end_date);

/**
 * @brief 查询合约信息
 *
 * @param db            数据库句柄
 * @param instrument_id 合约代码, NULL/""=全部
 * @param fields        逗号分隔列名, NULL/""=全部承诺列; 返回列序=请求顺序
 * @return 非 NULL 结果集 (需 dz_resultset_close); NULL 失败 (调 dz_errcode())
 */
DZ_API DzResultSet* dz_db_query_instruments(DzDatabase* db,
                                            const char* instrument_id,
                                            const char* fields);

/* ==========================================================
 *  交易小节与集合竞价窗口（platform.db；ADR 0018 决策 2/3 + ADR 0071 决策 6）
 * ========================================================== */

/** @brief 一张小节表的交易小节 / 集合竞价窗口容量（= SDK `bar::TradingSessionTable`） */
#define DZ_MAX_TRADING_SESSIONS 8
#define DZ_MAX_AUCTION_WINDOWS 8

/** @brief 集合竞价窗口类型（取值与 C++ `bar::AuctionKind` 一致） */
typedef int32_t DzAuctionKind;
/** @brief 开盘竞价：窗口内 tick 归后一小节首桶、`ctx.is_auction()` 为 true */
#define DZ_AUCTION_OPEN ((DzAuctionKind)0)
/** @brief 收盘竞价：按小节内普通 tick 处理 */
#define DZ_AUCTION_CLOSE ((DzAuctionKind)1)

/** @brief 交易小节（交易日内秒 = 18:00 锚点，端点含） */
typedef struct DzTradingSession {
    int32_t begin_sec;  ///< 小节开始（交易日内秒）
    int32_t end_sec;    ///< 小节结束（交易日内秒，端点含）
} DzTradingSession;

/** @brief 集合竞价窗口（交易日内秒，端点含；`session_index` = 归属小节的 `sessions` 下标） */
typedef struct DzAuctionWindow {
    DzAuctionKind kind;     ///< DZ_AUCTION_OPEN / DZ_AUCTION_CLOSE
    int32_t session_index;  ///< 归属交易小节下标
    int32_t begin_sec;      ///< 窗口开始（交易日内秒）
    int32_t end_sec;        ///< 窗口结束（交易日内秒，端点含）
} DzAuctionWindow;

/**
 * @brief 一次查询的交易小节表（定长 POD；容量不足时按 `INVALID` 处理，不截断）
 *
 * 字段语义 = C++ `bar::TradingSessionTable`（ADR 0031 决策 9），因此 SDK 加载器可直接逐字段
 * 搬进 POD、不二次解释。
 */
typedef struct DzTradingSessionTable {
    int32_t session_count;  ///< 有效小节数（1..DZ_MAX_TRADING_SESSIONS）
    int32_t auction_count;  ///< 有效竞价窗口数（0..DZ_MAX_AUCTION_WINDOWS）
    DzTradingSession sessions[DZ_MAX_TRADING_SESSIONS];
    DzAuctionWindow auctions[DZ_MAX_AUCTION_WINDOWS];
} DzTradingSessionTable;

/** @brief 交易小节查询结局 */
typedef int32_t DzTradingSessionStatus;
/** @brief 命中（品种级命中，或品种级未命中时交易所级默认命中） */
#define DZ_TRADING_SESSION_LOADED ((DzTradingSessionStatus)0)
/** @brief 数据源可用，但品种级与交易所级两级 key 都查不到（调用方按内置退化表降级） */
#define DZ_TRADING_SESSION_MISSING ((DzTradingSessionStatus)1)
/** @brief 数据源可用，但行内容无法构成合法小节表（调用方按内置退化表降级） */
#define DZ_TRADING_SESSION_INVALID ((DzTradingSessionStatus)2)
/** @brief 数据源不可用（platform.db 不存在 / 旧库无三张表 / 打开失败）= 部署级降级 */
#define DZ_TRADING_SESSION_SOURCE_UNAVAILABLE ((DzTradingSessionStatus)3)

/**
 * @brief 查询某个品种（或其交易所默认）的交易小节与集合竞价窗口
 *
 * 数据源是平台库 `<DZTRADER_HOME>/db/platform.db`（ADR 0018 决策 2/3）：只读、懒打开并
 * 进程内缓存。**库不存在或旧库没有三张表时返回 `SOURCE_UNAVAILABLE`**——这是部署级降级，
 * 策略启动不得因此失败（框架按内置退化表继续并声明已知限制）。
 *
 * 三级查找（ADR 0071 决策 6）：先按 `product_id` 查 `key_type='product'`；未命中再按
 * `exchange_id` 查 `key_type='exchange'`（股票按交易所级默认，不逐只配置）；都未命中返回
 * `MISSING`。
 *
 * 时间是**交易日内秒**（18:00 锚点，`bar::TradingTime`），与 DB 存储的墙钟秒的换算、竞价
 * 窗口的 `session_index` 推导、`bar::TradingSessionTable::valid()` 级别的结构校验都由本函数
 * 完成。`out` 在所有结局下都会被清零。
 *
 * 错误信息（`dz_errcode()` / `dz_errmsg()`）：`MISSING` 为 `DZ_EC_NOT_FOUND`（detail = 查找键
 * 明细）；`INVALID` 为 `DZ_EC_DB_QUERY_FAILED`（行内容非法）或 `DZ_EC_INVALID_PARAM`
 * （`out == NULL` 参数错误）；`SOURCE_UNAVAILABLE` 为 `DZ_EC_DB_OPEN_FAILED` /
 * `DZ_EC_DB_QUERY_FAILED`。参数错误与数据错误在状态上同为 `INVALID`，用 errcode 区分。
 *
 * @param product_id  品种代码（NULL/"" = 跳过品种级查找；SDK 从 `instruments.product_id` 取）
 * @param exchange_id 交易所代码（NULL/"" = 跳过交易所级查找；SDK 从 `instruments.exchange_id` 取）
 * @param out         输出表（非 NULL；容量见 `DZ_MAX_*`；函数拥有者零分配）
 * @return 查询结局（`DZ_TRADING_SESSION_*`）
 */
DZ_API DzTradingSessionStatus dz_db_query_trading_sessions(const char* product_id,
                                                           const char* exchange_id,
                                                           DzTradingSessionTable* out);

/* ── 错误信息三函数（SQLite3 风格） ── */

/**
 * @brief 获取最近错误码（thread-local），0 表示无错误
 */
DZ_API int32_t dz_errcode(void);

/**
 * @brief 错误码→描述字符串，始终非 NULL
 *
 * @param errcode  错误码
 */
DZ_API const char* dz_errstr(int32_t errcode);

/**
 * @brief 最近错误的上下文消息（thread-local），无错误返回 ""
 */
DZ_API const char* dz_errmsg(void);

/* ── 版本信息 ── */

/** @brief 获取主版本号 */
DZ_API int32_t dz_version_major(void);
/** @brief 获取次版本号 */
DZ_API int32_t dz_version_minor(void);
/** @brief 获取补丁版本号 */
DZ_API int32_t dz_version_patch(void);
/**
 * @brief 获取完整版本串（SemVer 2.0.0，含 pre-release）
 *
 * 返回静态字符串，无需释放。例："0.1.0"（正式版）、"0.1.0-rc1"（预发布）。
 * 需要数值比较时用 dz_version_major/minor/patch，不要解析本字符串。
 */
DZ_API const char* dz_version_string(void);

DZ_END_C_DECLS

#endif /* DZTRADER_API_H_ */
