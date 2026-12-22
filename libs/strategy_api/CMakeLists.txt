# ============================================================
# 策略接口 SDK: 同一源码,两种链接方式
#   dztrader_sdk        -> 对外交付形态: 自包含动态库 dztrader_sdk.dll/.so
#                            (DZ_API_EXPORTS; 第三方依赖全部静态吸收, 默认构建)
#   dztrader_sdk_static -> 仓内/平台内部使用 (DZ_API_COMPILE_STATIC), 非交付物
# 示例策略 stg_demo 是动态库的第一个消费者 (strategies/demo, ADR 0020)
# 测试直接测试内部类（result_set 等），不链接 api.cpp
# ============================================================

# 共享源码列表（static / shared 复用）
set(SDK_SOURCES
    src/api.cpp
    src/cursor_result_set.cpp
    src/vector_result_set.cpp
    src/db_database.cpp
    src/td_instrument_query.cpp
    src/td_schema.cpp
    src/trading_day.cpp
    # 行情库交易小节查询（#627；#650 起经句柄的行情域连接读，schema/种子声明在 dzmarketstore）
    src/trading_sessions.cpp
)

# 内部头文件目录（src 下的 .h 是内部实现头）
set(SDK_INTERNAL_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src)

# ============================================================
# SDK 私有数据库层（ADR 0044）：端口 + 驱动 + SQLite/MySQL 实现
# 目标名 dzsdkdb（原平台公共 `dzdb` 已并入 SDK）；平台进程不链接它。
# 必须先于本文件的两个 SDK 目标定义（它们 PUBLIC 链接 dzsdkdb）。
# ============================================================
add_subdirectory(src/db)

# ============================================================
# dztrader_sdk_static: 静态库，仓内/平台内部使用 (ADR 0020 保留)
# 交付形态切到动态库后仓内暂无消费者; 不作为对外交付物, 不承诺 CMake 暴露面。
# ============================================================
add_library(dztrader_sdk_static STATIC ${SDK_SOURCES})
target_include_directories(dztrader_sdk_static PRIVATE ${SDK_INTERNAL_INCLUDES})
target_compile_definitions(dztrader_sdk_static PUBLIC DZ_API_COMPILE_STATIC)
target_link_libraries(dztrader_sdk_static
    PRIVATE dztrading
    PUBLIC strategy_api_headers dzcore dzshm dzsdkdb dztdstore dzmarketstore dzdbschema
    PUBLIC Boost::boost nlohmann_json::nlohmann_json SQLiteCpp
)

# ============================================================
# dztrader_sdk: 自包含动态库 dztrader_sdk.dll/.so (对外交付形态, ADR 0020)
# 只有 strategy_api_headers 是公开接口: 内部库与第三方一律 PRIVATE, 消费者
# 只 include 公开头文件 + 链接本库, 不继承任何第三方 include/link 依赖。
# 输出到构建根:Windows DLL 用 RUNTIME_OUTPUT_DIRECTORY,Linux .so 用 LIBRARY_OUTPUT_DIRECTORY
# ============================================================
add_library(dztrader_sdk SHARED ${SDK_SOURCES})
target_include_directories(dztrader_sdk PRIVATE ${SDK_INTERNAL_INCLUDES})
target_compile_definitions(dztrader_sdk PRIVATE DZ_API_EXPORTS)

# SONAME 版本化（ADR 0038）：Linux 产出 libdztrader.so -> .so.${SOVERSION} -> .so.${VERSION}
# SOVERSION 取 MAJOR：C ABI 破坏时 SO 名变化，加载器据此拒绝旧策略二进制。
# 0.x 阶段不承诺 ABI（ADR 0038 决策 1），故 SOVERSION 恒为 0。
# 产物名与 target 名分离（ADR 0038 决策 5）：
#   target  = dztrader_sdk   （CMake 侧唯一标识，仓内链接用）
#   产物    = dztrader       → libdztrader.so / dztrader.dll
# 交付物名与命名空间、聚合头 <dztrader.h>、规划中的 Python 包保持一致。
set_target_properties(dztrader_sdk PROPERTIES
    OUTPUT_NAME dztrader
    RUNTIME_OUTPUT_DIRECTORY ${DZ_OUTPUT_DIR}
    LIBRARY_OUTPUT_DIRECTORY ${DZ_OUTPUT_DIR}
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
)

# 符号收敛（ADR 0038 决策 7）：只导出 dz_* C ABI，内部 C++ 与第三方符号全部本地化。
# 手段是链接器白名单而非 -fvisibility=hidden —— 后者要改公共头的 DZ_API 宏，
# 且对 header-only 模板入口（dztrader::run_strategy）有副作用。
# 实测：13038 -> 50 个导出符号。
if(UNIX AND NOT APPLE)
    target_link_options(dztrader_sdk PRIVATE
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exported_symbols.map
        -Wl,--exclude-libs,ALL
    )
    set_target_properties(dztrader_sdk PROPERTIES
        LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/exported_symbols.map)
endif()

target_link_libraries(dztrader_sdk
    PUBLIC strategy_api_headers
    PRIVATE dztrading dzcore dzshm dzsdkdb dztdstore dzmarketstore dzdbschema
    PRIVATE Boost::boost nlohmann_json::nlohmann_json SQLiteCpp
)
# 安装: 动态库与示例可执行同目录 (Linux $ORIGIN rpath / Windows DLL 同目录)。
# 带 SONAME 后 Linux 会装三个文件（.so 符号链接 / .so.N / .so.N.M.P），供链接与运行。
# 头文件、导入库、许可声明等完整分发包仍属 #7。
install(TARGETS dztrader_sdk
    RUNTIME DESTINATION ${DZ_INSTALL_DIR}
    LIBRARY DESTINATION ${DZ_INSTALL_DIR}
)

# ============================================================
# 单元测试：每个 *_test.cpp 独立编译
# 测试只编译内部类（不含 api.cpp，避免导出符号；测试 result_set 等）
# 例外：notify_ui_test / trade_api_test 链接真实 SDK (api.cpp)，
#       覆盖 dz_* C 接口的完整写入/错误路径。
# ============================================================
set(SDK_TEST_SOURCES
    src/vector_result_set.cpp
    src/cursor_result_set.cpp
)

# 链接 api.cpp 的测试 (覆盖 C 接口完整路径)
set(SDK_API_TESTS
    notify_ui_test
    trade_api_test
    md_api_test
    schedule_api_test
    strategy_engine_test
    db_test
    db_instruments_test
    db_query_date_test
    # 无参入口 + 按域懒打开（#647）：临时 DZTRADER_HOME + 真实 trade.db / market.db
    db_handle_lazy_test
    td_ingest_wiring_test
    td_ingest_nodb_test
    td_ingest_watermark_test
    # CloseIsSafe 经公开 API dz_resultset_close 断言 -> 需链接 api.cpp
    result_set_test
    # BarStrategy 框架端到端 (Seam A): 真实帧通道 + run_bar_strategy + 临时 DZTRADER_HOME
    bar_strategy_framework_test
    # 行情库交易小节 C API（#627/#650）：真实 market.db 临时库 + 临时 DZTRADER_HOME + 句柄
    trading_sessions_test
    # 策略身份环境变量优先级（#1014）：DZTRADER_STRATEGY_ID/HOME 优先、缺省回落 exe stem/dir
    strategy_identity_env_test
)

# 直接测 SDK 私有 DB 层（`dztrader/db/*` 头）的测试：只需链 dzsdkdb + dztdstore
# 满足 include/链接面，不编入 api.cpp（不碰 C ABI/通道）。
set(SDK_DB_LAYER_TESTS
    td_instrument_query_test
)

# 只需要在**链接期**解析 API 符号、但不碰真实通道/临时 home 的测试。
# 与 SDK_API_TESTS 的区别**只在测试属性**，不在构建方式（两者都编入 src/api.cpp）：
# SDK_API_TESTS 的用例共用机器全局 SHM 通道名，-j 并行必须 RUN_SERIAL 且要 60s 兜底；
# 这一组是纯单元、不碰通道，串行化它只会白白拉长门禁时间，超时兜底也没有对应风险。
# 之所以不直接复用 SDK_API_TESTS：那会把「只需要符号」的测试和「需要通道隔离」的测试
# 绑成同一组，将来两者任一变化都要在两个关注点之间做取舍。
set(SDK_HEADER_LINK_API_TESTS
    # 台账单元测试构造真实 InstrumentContext：ctx 的执行出口直接调 dz_place_order /
    # dz_set_logical_position（#160 的单一出口），即使用例走的是虚拟台账路径（dz_ == nullptr）
    # 也要在链接期解析这些符号。与 framework_test 的差别是它不需要串行化。
    bar_strategy_position_test
    # 内部依赖缝的默认实现（#161）：真实行情库走 dz_db_open / dz_db_query_instruments；
    # 归档域 stub 走 dz_db_query_bar。库文件在 SetUp 内自管的临时目录里，不碰 SHM 通道。
    bar_strategy_dependencies_test
)

# 穷举/慢速用例单独成 target, 打 slow 标签; 默认 fast 门禁只跑对应抽样版。
set(SDK_SLOW_TESTS
    date_exhaustive_test
    date_time_exhaustive_test
    # issue #92 差分验收全量档: 旧版查表语义 oracle × 多 seed / 多周期 / 多日流
    # 对应 fast 抽样版是 bar_diff_test.cpp（每条路径各跑一次，进默认门禁）
    bar_diff_exhaustive_test
)
# Series 层的 Debug 断言（DZTRADER_SERIES_ASSERT，组件文档 §4.2「Debug 抛前有 assert」）
# 先于异常触发。系列测试要断言的是「抛 std::out_of_range」这一行为，若断言生效会先 abort，
# 用例永远到不了 EXPECT_THROW —— 因此为 series 测试关闭断言。Release（NDEBUG）本就编译掉，
# 默认门禁因此不受影响；这里只影响 Debug/ASan 档。
set(SDK_SERIES_TESTS
    series_test
    series_window_test
)
# series_debug_assert_test 相反：**不**关闭断言，用 EXPECT_DEATH 验证「抛前有 assert」（AC2）。
# 下方构建时显式校验两个集合不相交——否则把 series_debug_assert_test 误加进
# SDK_SERIES_TESTS 会让断言被关掉、death 测试静默退化成 EXPECT_THROW（AC2 失去覆盖）。
set(SDK_SERIES_ASSERT_TESTS
    series_debug_assert_test
)
foreach(assert_test ${SDK_SERIES_ASSERT_TESTS})
    if(assert_test IN_LIST SDK_SERIES_TESTS)
        message(FATAL_ERROR
            "${assert_test} must not be in SDK_SERIES_TESTS: that set disables the "
            "DZTRADER_SERIES_ASSERT debug assertions this test exists to verify")
    endif()
endforeach()

file(GLOB SDK_TESTS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")
foreach(testfile ${SDK_TESTS})
    get_filename_component(testname ${testfile} NAME_WE)
    # SDK API 测试 (md/notify/trade/engine) 使用固定 DZTRADER_HOME + 机器全局 SHM 通道名,
    # gtest_discover_tests 把每个用例注册为独立 ctest 测试, -j 并行时同二进制
    # 多进程共用同一通道文件互相踩踏 -> RUN_SERIAL 串行化;
    # 均为秒级用例, TIMEOUT 60 防挂死兜底失效时拖死 CI
    # 测试分层标签: fast = 默认门禁; slow = 显式穷举/慢速档, 与 RUN_SERIAL/TIMEOUT 正交
    if(testname IN_LIST SDK_SLOW_TESTS)
        set(test_labels slow)
        set(test_properties "")
    elseif(testname IN_LIST SDK_API_TESTS)
        set(test_labels fast)
        set(test_properties RUN_SERIAL TRUE TIMEOUT 60)
    else()
        set(test_labels fast)
        set(test_properties "")
    endif()
    dz_add_test(dztrader_sdk_${testname}
        SOURCES ${testfile} tests/test_main.cpp ${SDK_TEST_SOURCES}
        LABELS ${test_labels}
        PROPERTIES ${test_properties})
    target_include_directories(dztrader_sdk_${testname} PRIVATE ${SDK_INTERNAL_INCLUDES})
    target_link_libraries(dztrader_sdk_${testname} PRIVATE
        dztrading strategy_api_headers dzcore dzshm dztest_support GTest::gtest
        Boost::boost nlohmann_json::nlohmann_json)
    if(testname IN_LIST SDK_DB_LAYER_TESTS)
        # 被测对象是 SDK 私有 DB 层胶水（未进任何库, 只编入 SDK 目标与 API 测试）,
        # 故在此显式编入; 不编 api.cpp（不碰 C ABI/通道）。
        target_sources(dztrader_sdk_${testname} PRIVATE
            src/td_instrument_query.cpp src/td_schema.cpp src/trading_day.cpp)
        # 合约表声明/记录类型归行情存储层（#646）：投影与编解码要它的头与类型。
        target_link_libraries(dztrader_sdk_${testname} PRIVATE dzsdkdb dztdstore dzmarketstore)
    endif()
    if(testname IN_LIST SDK_SERIES_TESTS)
        # Debug 断言会 abort，遮蔽 EXPECT_THROW（见上方 SDK_SERIES_TESTS 注释）
        target_compile_definitions(dztrader_sdk_${testname} PRIVATE
            DZTRADER_SERIES_NO_DEBUG_ASSERT)
    endif()
    if(testname IN_LIST SDK_API_TESTS OR testname IN_LIST SDK_HEADER_LINK_API_TESTS)
        target_sources(dztrader_sdk_${testname} PRIVATE
            src/api.cpp src/db_database.cpp src/td_instrument_query.cpp src/td_schema.cpp
            src/trading_day.cpp src/trading_sessions.cpp)
        # api.cpp 直接编入测试可执行文件（自包含, 不经 DLL 导出）,
        # 语义同 dztrader_sdk_static: DZ_API 展开为空。
        # 缺此定义时 MSVC 落到 dllimport 分支, 库内定义函数体报 C2491。
        target_compile_definitions(dztrader_sdk_${testname} PRIVATE DZ_API_COMPILE_STATIC)
        # api.cpp/db_database.cpp 经 SDK 私有 DB 层查询（dzsdkdb, PUBLIC 传递 SQLiteCpp;
        # db_test 直接读库也靠它）; instruments 查询与 schema 投影在 SDK 源码内
        # （td_instrument_query.cpp / td_schema.cpp 已随上面 target_sources 编入）,
        # 合约表声明/记录类型在 dzmarketstore（#646），交易表声明在 dztdstore；
        # 行情库交易小节声明也来自 dzmarketstore（#627/#650）。
        target_link_libraries(dztrader_sdk_${testname} PRIVATE dzsdkdb dztdstore
            dzmarketstore)
    endif()
endforeach()

# ============================================================
# dztrader_sdk_bar_perf_bench: tick→bar 热路径基准 (#93, ADR 0031 决策 10)
# 分别报告 update / 新 bar / 跨日 / 竞价四条路径的 ns/tick 与 p99,
# 只输出数值不做阈值断言 (report-only, 阈值待数值稳定后升级为 CI 门禁)。
# 被测组件是 header-only, 直接编译进基准, 不链接任何内部库或第三方依赖。
# ============================================================
add_executable(dztrader_sdk_bar_perf_bench tests/bar_perf_bench.cpp)
target_link_libraries(dztrader_sdk_bar_perf_bench PRIVATE strategy_api_headers)
set_target_properties(dztrader_sdk_bar_perf_bench PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${DZ_TESTS_DIR}
)
add_test(NAME BarPerfBench COMMAND dztrader_sdk_bar_perf_bench)
# perf = 无阈值基准项, 不进默认 fast 门禁; ctest --preset <plat>-<config>-perf
# RUN_SERIAL: 基准量的是 p99, 并行跑会让同机其它基准/测试的 CPU 竞争污染数值
# (test.sh 默认 CTEST_PARALLEL_LEVEL=4); 串行后 perf 档总时长仍是秒级。
set_tests_properties(BarPerfBench PROPERTIES LABELS perf RUN_SERIAL TRUE)

# ============================================================
# BarStrategy 框架性能基准 (#164)：五个独立可执行文件, perf 标签, report-only
#
#   bench_tick_update        框架 tick 路径 (聚合 + 分发)
#   bench_bar_close_dual_ma  bar close 路径 (回调 + 双均线 + 意图 fanout + 上报, 不含 shm 写)
#   bench_series_read        Series 读路径 ([n] 与 span())
#   bench_relocate           18:00 回卷成本 (memmove 布局变换)
#   bench_warmup_replay      历史预热回放吞吐
#
# 可执行文件名用 issue #164 AC 指定的裸名（bench_*），不套仓内单测的 dztrader_sdk_ 前缀：
# AC 明确列了这五个名字，基准也不是 gtest 单测。ctest 名与可执行名一致, 便于 perf 档过滤。
#
# 与 dztrader_sdk_bar_perf_bench 同一条口径: 只输出数值、不做阈值断言 (report-only),
# 不进默认 fast 门禁, 手动/CI 经 perf 标签跑 (ctest --preset <plat>-<config>-perf)。
#
# 三个框架路径基准在 SDK/C API 边界打桩 (bench_framework_harness.h), 因此**不链接**
# dztrading/dzcore 等内部库; 打桩需要 DZ_API_COMPILE_STATIC (否则 Windows 上
# __declspec(dllimport) 与定义冲突, 见 SDK_API_TESTS 的同一注释)。
# 两个纯 ctx 基准 (series/relocate) 只经 ContextAccess 构造, 不接触任何 SDK 入口。
# ============================================================
set(DZ_BAR_STRATEGY_BENCH_FRAMEWORK
    bench_tick_update
    bench_bar_close_dual_ma
    bench_warmup_replay
)
set(DZ_BAR_STRATEGY_BENCH_CTX
    bench_series_read
    bench_relocate
)
foreach(bench ${DZ_BAR_STRATEGY_BENCH_FRAMEWORK} ${DZ_BAR_STRATEGY_BENCH_CTX})
    add_executable(${bench} tests/${bench}.cpp)
    target_link_libraries(${bench} PRIVATE strategy_api_headers)
    set_target_properties(${bench} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${DZ_TESTS_DIR}
    )
    add_test(NAME ${bench} COMMAND ${bench})
    # RUN_SERIAL: 同 BarPerfBench——p99 基准不能与其它进程并行 (test.sh 默认并行度 4)
    set_tests_properties(${bench} PROPERTIES LABELS perf RUN_SERIAL TRUE)
endforeach()
foreach(bench ${DZ_BAR_STRATEGY_BENCH_FRAMEWORK})
    # DZ_API_COMPILE_STATIC: 在 SDK/C API 边界打桩 (bench_framework_harness.h) 需要
    #   DZ_API 展开为空, 否则 Windows 上 __declspec(dllimport) 与定义冲突 (同上文 SDK_API_TESTS)
    # _CRT_SECURE_NO_WARNINGS: 夹具用 std::getenv 读 DZTRADER_HOME; MSVC /W4 /WX 会把
    #   C4996 (getenv 不安全) 当错误。这些 target 不是「下游工程等价探针」(那是
    #   json_sdk_probe_*), 加此宏不影响那条保证。
    target_compile_definitions(${bench} PRIVATE
        DZ_API_COMPILE_STATIC _CRT_SECURE_NO_WARNINGS)
endforeach()

# ============================================================
# Time 文本化/解析对比基准 (#659, ADR 0075「性能护栏」): perf 标签, report-only
#
# 对照「我们 vs 标准库」的同形态路径：格式化 `Time::to_string` vs `std::vformat`（运行时
# 格式串）、解析 `Time::from_string` vs `std::chrono::parse`（流式 API）。只报告数值、
# 不做阈值断言, 与上面六个 perf 基准同口径 (LABELS perf + RUN_SERIAL, 不进默认 fast 门禁)。
#
# `std::chrono::parse` 是 C++20 <chrono> 的解析设施：libstdc++ 到 GCC 14 才实现（GCC 13
# 的 bits/chrono_io.h 里 from_stream 还是 TODO, 只有格式化）, 本仓 Linux 钉 GCC 13、Windows
# 是 MSVC。故用 check_cxx_source_compiles 探测真实的 API 表达式（不靠编译器版本宏）并传
# -DDZ_HAS_CHRONO_PARSE：不支持时基准照常构建运行、只是标准库解析半边不打印。**不静默换成
# `std::get_time`**——那是 `std::tm` + locale 的另一条路径, 与 `string_view` 解析不可比,
# #659 明确排除；也不因此跳过整个基准（格式化半边在 GCC 13 起即完整可用）。
# ============================================================
include(CheckCXXSourceCompiles)
check_cxx_source_compiles([=[
#include <chrono>
#include <sstream>
int main() {
    std::istringstream stream{"093015"};
    std::chrono::seconds parsed{};
    stream >> std::chrono::parse("%H%M%S", parsed);
    return parsed.count() == 34215 ? 0 : 1;
}
]=] DZ_HAS_CHRONO_PARSE)
message(STATUS "bench_time_format_parse: std::chrono::parse available = ${DZ_HAS_CHRONO_PARSE}")
add_executable(bench_time_format_parse tests/bench_time_format_parse.cpp)
target_link_libraries(bench_time_format_parse PRIVATE strategy_api_headers)
set_target_properties(bench_time_format_parse PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${DZ_TESTS_DIR}
)
# 探测结果转成 0/1 传给源码里的 #if（源码侧缺这个宏会 #error, 不允许静默降级）
target_compile_definitions(bench_time_format_parse PRIVATE
    DZ_HAS_CHRONO_PARSE=$<BOOL:${DZ_HAS_CHRONO_PARSE}>)
add_test(NAME bench_time_format_parse COMMAND bench_time_format_parse)
# RUN_SERIAL: 同 BarPerfBench——p99 基准不能与其它进程并行 (test.sh 默认并行度 4)
set_tests_properties(bench_time_format_parse PROPERTIES LABELS perf RUN_SERIAL TRUE)

# ============================================================
# 「仅凭 SDK include 路径可编译」双模检查 (#154, ADR 0026 决策 6)
#
# builtin 探针只链 strategy_api_headers 也能编译 + 运行, 即证明外部策略作者把 SDK 的
# include 目录加进头文件路径就能解析 JSON, 不需要 Conan 或额外安装:
#   builtin  : 默认模式, 用 SDK 内置单头 (dztrader/json.h 的内置分支); 只链
#              strategy_api_headers (编译命令里没有第三方 include 路径)
#   external : 定义 DZTRADER_JSON_EXTERNAL, 用外部 <nlohmann/json.hpp>; 两个探针之间
#              只有它额外链 nlohmann_json::nlohmann_json 提供外部头路径,
#              模拟策略作者自带版本 (本文件其它 target 也链它, 是内部库用途)
# 两者都跑起来(不只编译)以证明取到的是能工作的 nlohmann, 不是只有预处理通过的空壳。
# 均为百分之一秒级用例, 进默认 fast 门禁; 不用 gtest (无断言框架需求, 减少依赖面)。
#
# 「只链 strategy_api_headers」还有第二个用途 (#157 起): 它等价于下游策略作者自己的工程
# ——没有内部 target 传播的宏 (典型 _CRT_SECURE_NO_WARNINGS)。所以 json_sdk_probe 直接
# 包含 libs/strategy_api/include/ 下的**每个**公开头, 让它们都按下游方式编译一次;
# public_header_coverage_test.cpp 断言这份清单与目录内容一致, 新增公开头却忘了纳入会直接
# 失败, 而不是等到 Windows CI (#157 的 _wfopen C4996 正是这种「没人覆盖到」的盲区)。
# 这两个探针必须继续只链 strategy_api_headers (+ nlohmann): 任何内部库都会把
# _CRT_SECURE_NO_WARNINGS 之类带进来, 让上述保证静默失效。
# ============================================================
add_executable(dztrader_sdk_json_probe_builtin tests/json_sdk_probe.cpp)
target_link_libraries(dztrader_sdk_json_probe_builtin PRIVATE strategy_api_headers)
# 遮蔽门禁（-Wshadow / MSVC C4458）只加在两个 SDK-only 探针上：它们包含 libs/strategy_api/
# include/ 下的**每个**公开头、且只链 strategy_api_headers，正是「下游策略工程」的等价 TU。
# 2026-10-28 #159 的 Windows CI 因 `Volume volume` 参数遮蔽 `InstrumentContext::volume`
# 价格序列成员（C4458 -> /WX -> C2220）而红，Linux 的 -Wall -Wextra -Wconversion 看不到
# （GCC 只有 -Wshadow 才报）——加在这里后同类遮蔽在 Linux 侧即红，不必等 35 分钟 Windows job。
# 不加在全部 SDK 测试目标上：那些目标编入 src/api.cpp（内部实现），会把既有内部代码的遮蔽
# （如 strategy_context.h 的构造函数）一并卷进来，超出「公开头门禁」的范围。
if(MSVC)
    set(DZ_SDK_HEADER_PROBE_WARNINGS /we4458)
else()
    set(DZ_SDK_HEADER_PROBE_WARNINGS -Wshadow)
endif()

add_executable(dztrader_sdk_json_probe_external tests/json_sdk_probe.cpp)
target_link_libraries(dztrader_sdk_json_probe_external PRIVATE
    strategy_api_headers nlohmann_json::nlohmann_json)
# 测试专用宏: 让探针能断言「外部宏真的生效了」而不是静默回退内置模式
target_compile_definitions(dztrader_sdk_json_probe_external PRIVATE
    DZTRADER_JSON_EXTERNAL DZ_JSON_PROBE_EXPECT_EXTERNAL)

foreach(sdk_only_probe
    dztrader_sdk_json_probe_builtin
    dztrader_sdk_json_probe_external)
    target_compile_options(${sdk_only_probe} PRIVATE ${DZ_SDK_HEADER_PROBE_WARNINGS})
endforeach()

# 聚合头隔离检查: <dztrader.h> 不得引入内置 JSON 单头 (#154 验收项)
add_executable(dztrader_sdk_aggregate_header_probe tests/aggregate_header_probe.cpp)
target_link_libraries(dztrader_sdk_aggregate_header_probe PRIVATE strategy_api_headers)

foreach(probe
    dztrader_sdk_json_probe_builtin
    dztrader_sdk_json_probe_external
    dztrader_sdk_aggregate_header_probe)
    set_target_properties(${probe} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${DZ_TESTS_DIR})
    add_test(NAME ${probe} COMMAND ${probe})
    set_tests_properties(${probe} PROPERTIES LABELS fast)
endforeach()

# ============================================================
# 公开头逐头自包含编译检查 (#688)
#
# 缺口：上面的 json_sdk_probe 把**所有**公开头塞进同一 TU，只证明「每个头被某个 TU
# 包含过」，**不证明「每个头能独立编译」**——头 A 少 include 了 `<stdexcept>`，只要
# 它在探针里排在恰好（传递）提供该头的头 B 之后，探针依旧绿；而下游策略作者单独
# include A 时编译失败。本检查为 include/ 下每个公开头生成一个**只包含它**的 TU，并只链
# `strategy_api_headers`（编译命令里没有任何内部 / 第三方 include 路径），即「下游策略
# 作者自己的工程」等价环境——与上面两个探针相同的连接口径，并沿用同一份遮蔽门禁
# （DZ_SDK_HEADER_PROBE_WARNINGS）。
# 逐头独立 target（而非一个 target 多 source）是**失败形态**要求：某个头坏掉时 ninja
# 输出里的 target 名直接就是哪个头，例如 sdk_hdr_selfcontained_io_atomic_file。
#
# 判据边界（#688 审查补充）：本检查证明的是「单独 include 该头能编译」。头**自己的**
# include 图（如 atomic_file.h → json.h → 内置 nlohmann 单头）提供的符号不算缺陷——那是
# 该头声明的依赖面，下游同样会拿到。所以失败注入要删「没有其它传递来源的 include」：
# 实测删 atomic_file.h 的 `<string>` 仍绿（json.h 传递提供），删 `<fstream>` 才红。
# #678 的 `<stdexcept>` 事故（`bar_strategy/config_file.h`，它本身也是公开头）属于
# 「头自己的 include 图掩盖缺失」，本检查看不到——那是 include-what-you-use 的范畴，
# 票面明确不做；本检查专治「靠探针里其它头先被包含」这种**下游单独 include 会失败**的
# 形态，而本仓探针顺序固定、永远发现不了它。
#
# 覆盖范围**只有** libs/strategy_api/include/：内部头（libs/core 等）依赖 Conan 提供的
# `<nlohmann/json.hpp>` 等路径，没有 Conan 上下文编不过，不适用本检查（#688 范围说明）。
#
# 排除清单的**单一真相源是 DZ_SDK_PUBLIC_HEADER_EXCLUDED_FRAGMENTS**：configure 期把
# 「实际检查的公开头」与「被排除的非公开头」两份**分类结果**生成成
# sdk_public_header_check_manifest.h；public_header_coverage_test.cpp 只读这份清单，
# C++ 侧不再重复实现排除判据（review-checklist §2.4：同一判定不许两处定义）。
#
# version.h **纳入**：它是上方 version 段 configure_file 生成到源码树的公开头，
# libs/strategy_api 在其后 add_subdirectory，故本段 glob 时它已存在；内容只有版本宏，
# 逐头编译应恒绿。不排除它——外部策略作者会 include 它，排除等于漏掉一个真实门面。
# ============================================================
set(DZ_SDK_PUBLIC_HEADER_EXCLUDED_FRAGMENTS "third_party/")
set(DZ_SDK_HEADER_CHECK_DIR "${CMAKE_BINARY_DIR}/header_selfcontained")
file(MAKE_DIRECTORY "${DZ_SDK_HEADER_CHECK_DIR}")

# 只在内容变化时写生成文件：configure 每次都会跑，无条件 file(WRITE) 会刷新 mtime，
# 让「只改了无关 CMakeLists」的 reconfigure 也把全部生成 TU 重编一遍（#688 审查）。
# 生成物内容只依赖头文件路径列表，不变则 mtime 保持，增量构建不被打断。
function(dz_sdk_write_if_different path content)
    if(EXISTS "${path}")
        file(READ "${path}" existing_content)
        if(existing_content STREQUAL "${content}")
            return()
        endif()
    endif()
    file(WRITE "${path}" "${content}")
endfunction()

# 公开头分类：include 名包含排除片段 → 非公开面；其余逐个进入自包含编译检查
file(GLOB_RECURSE DZ_SDK_PUBLIC_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h")
set(DZ_SDK_HEADER_CHECK_INCLUDE_NAMES "")
set(DZ_SDK_HEADER_CHECK_EXCLUDED_NAMES "")
foreach(header IN LISTS DZ_SDK_PUBLIC_HEADERS)
    file(RELATIVE_PATH include_rel "${CMAKE_CURRENT_SOURCE_DIR}/include" "${header}")
    set(is_excluded FALSE)
    foreach(fragment IN LISTS DZ_SDK_PUBLIC_HEADER_EXCLUDED_FRAGMENTS)
        string(FIND "${include_rel}" "${fragment}" fragment_pos)
        if(NOT fragment_pos EQUAL -1)
            set(is_excluded TRUE)
        endif()
    endforeach()
    if(is_excluded)
        list(APPEND DZ_SDK_HEADER_CHECK_EXCLUDED_NAMES "${include_rel}")
    else()
        list(APPEND DZ_SDK_HEADER_CHECK_INCLUDE_NAMES "${include_rel}")
    endif()
endforeach()
list(SORT DZ_SDK_HEADER_CHECK_INCLUDE_NAMES)
list(SORT DZ_SDK_HEADER_CHECK_EXCLUDED_NAMES)
list(LENGTH DZ_SDK_HEADER_CHECK_INCLUDE_NAMES _dz_checked_count)
list(LENGTH DZ_SDK_HEADER_CHECK_EXCLUDED_NAMES _dz_excluded_count)

# 生成共用清单头（CMake → C++ 的唯一交接面）：两份清单都是**最终分类结果**，C++ 侧
# 只做集合一致性与探针覆盖断言，不再实现排除判据。
set(_dz_checked_entries "")
foreach(include_name IN LISTS DZ_SDK_HEADER_CHECK_INCLUDE_NAMES)
    string(APPEND _dz_checked_entries "    \"${include_name}\",\n")
endforeach()
set(_dz_excluded_entries "")
foreach(include_name IN LISTS DZ_SDK_HEADER_CHECK_EXCLUDED_NAMES)
    string(APPEND _dz_excluded_entries "    \"${include_name}\",\n")
endforeach()
dz_sdk_write_if_different("${DZ_SDK_HEADER_CHECK_DIR}/sdk_public_header_check_manifest.h"
"// 由 libs/strategy_api/CMakeLists.txt 在 configure 期生成 (#688)，不要手改。
//
// 公开头逐头自包含编译检查（CMake 侧）与 public_header_coverage_test.cpp（C++ 侧）的
// 唯一交接面：本次 configure 实际编译检查的公开头清单 + 被排除的非公开头清单。
// 划分判据（排除片段）只存在于 CMake 变量 DZ_SDK_PUBLIC_HEADER_EXCLUDED_FRAGMENTS。
#ifndef DZTRADER_SDK_PUBLIC_HEADER_CHECK_MANIFEST_H_
#define DZTRADER_SDK_PUBLIC_HEADER_CHECK_MANIFEST_H_

#include <array>
#include <string_view>

namespace dztrader::sdk_header_check {

/// @brief 逐头自包含检查实际编译的公开头（include 名，已排序）
inline constexpr std::array<std::string_view, ${_dz_checked_count}> SDK_CHECKED_INCLUDES = {
${_dz_checked_entries}};

/// @brief 被排除的非公开头（include 名，已排序）；划分判据见 CMake 侧
inline constexpr std::array<std::string_view, ${_dz_excluded_count}> SDK_EXCLUDED_INCLUDES = {
${_dz_excluded_entries}};

}  // namespace dztrader::sdk_header_check

#endif /* DZTRADER_SDK_PUBLIC_HEADER_CHECK_MANIFEST_H_ */
")

# 每个待检查公开头一个独立 TU + 独立 OBJECT target（只链 strategy_api_headers + 遮蔽门禁）
set(DZ_SDK_HEADER_CHECK_TARGETS "")
foreach(include_name IN LISTS DZ_SDK_HEADER_CHECK_INCLUDE_NAMES)
    # include 名 → target / 生成 TU 的文件名：
    #   `dztrader/io/atomic_file.h` → `io_atomic_file`（与票面示例一致，去掉公共根）
    #   聚合头 `dztrader.h` 去掉 .h 会与公共根同名，故保留 `_h`（dztrader_h）
    string(REGEX REPLACE "^dztrader/" "" header_stem "${include_name}")
    string(REGEX REPLACE "\\.h$" "" header_stem "${header_stem}")
    if(header_stem STREQUAL "dztrader")
        set(header_stem "dztrader_h")
    endif()
    string(REPLACE "/" "_" header_stem "${header_stem}")
    set(check_target "sdk_hdr_selfcontained_${header_stem}")
    set(generated_tu "${DZ_SDK_HEADER_CHECK_DIR}/${header_stem}.cpp")
    dz_sdk_write_if_different("${generated_tu}"
"// 由 libs/strategy_api/CMakeLists.txt 在 configure 期生成 (#688)，不要手改。
// 逐头自包含检查：本 TU 只包含一个公开头，target 只链 strategy_api_headers。
#include <${include_name}>
")
    add_library(${check_target} OBJECT "${generated_tu}")
    target_link_libraries(${check_target} PRIVATE strategy_api_headers)
    target_compile_options(${check_target} PRIVATE ${DZ_SDK_HEADER_PROBE_WARNINGS})
    list(APPEND DZ_SDK_HEADER_CHECK_TARGETS ${check_target})
endforeach()
message(STATUS "sdk public header self-contained check: ${_dz_checked_count} checked, ${_dz_excluded_count} excluded")

# 公开头覆盖探针与逐头自包含检查是同一道门禁的两半：
#   - 本测试 include 生成清单（分类结果），断言「清单里的每个头都被探针包含」+
#     「清单与目录内容一致」+「被排除的头不出现在公开面探针里（防误排除）」；
#   - CI 分片只构建本片 target（`cmake --build --target` 不构建 ALL，见
#     cmake/DzShards.cmake），「在 ALL 里」不等于「在 PR CI 里」。把逐头检查挂到本片
#     的测试上，分片构建它时也会编译这些 TU —— 否则改坏公开头要等 main push 的全量
#     构建才发现，PR 与固定顺序的探针都还是绿的（本票要消除的正是这种盲区）。
#     `gate build` 全量构建天然覆盖，此处只补分片路径。
# 刻意不用 if(TARGET ...) 兜底：测试目标由上方 SDK_TESTS 循环按文件 glob 创建，若源文件
# 改名，configure 期直接报「target 不存在」比静默少挂依赖更早、更明确。
target_include_directories(dztrader_sdk_public_header_coverage_test PRIVATE
    "${DZ_SDK_HEADER_CHECK_DIR}")
add_dependencies(dztrader_sdk_public_header_coverage_test
    ${DZ_SDK_HEADER_CHECK_TARGETS})
