# ============================================================
# dzmarketstore：行情库（market.db）的共享存储层（STATIC 库）
#
# 职责：行情库四张表的 schema **唯一**定义 —— `instruments` 合约字典（声明 + 记录类型 +
# 写端契约校验/行绑定，`instruments.h` / `instrument_schema.h`）+ 交易小节三表
# （`trading_session_schema.h`：表声明；`trading_sessions.h`：建表/播种/内置种子）——以及
# `market.db` 的建库门面
# `ensure_market_db()`（WAL / 版本 / 改名重建）。写端 = master 建库期 + td 行情写入者；
# 读端 = 策略 SDK（`libs/strategy_api/src/trading_sessions.cpp`、`td_instrument_query.cpp`）。
# 两端必须共用同一份表名/列名/校验规则，所以单独成库而不是塞进任一 app——与 `dztdstore` /
# `dzsysmonstore` 同一条纪律。
#
# #646 起 `instruments` 的声明、`InstrumentRecord` 与写端契约从 `dztdstore` / td 持久化代码
# 整体迁入本库：行情表不再属于交易域（ADR 0073 决策 1）。表声明用 `dzdbschema` 的通用类型
# 表达（建表 DDL / upsert SQL / 策略可见列都由那份声明机械生成，不另写第二份列清单）。
#
# 依赖方向：
# - `dzdbschema`：通用表声明 + DDL/upsert SQL 生成（零第三方依赖）；
# - `dzcore`：写端契约要用的交易所注册表（`is_cn_futures`，instrument_id 命名空间守卫的
#   单一真相源）与平台日志；`dzcore` 同时传递 `strategy_api_headers`（`dztrader::Date`/`dztrader::OptionType`）；
# - SQLite3（C API，建库门面与小节查找）+ SQLiteCpp（合约表的命名参数行绑定）。
# **不**依赖 SDK 私有 DB 端口（ADR 0044 决策 1），也不依赖任何 apps/ 代码。
# ============================================================
add_library(dzmarketstore STATIC)
file(GLOB MARKETSTORE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
target_sources(dzmarketstore PRIVATE ${MARKETSTORE_SOURCES})
target_include_directories(dzmarketstore PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
# Conan 的 sqlite3 recipe 不传递 include dir（与 dzsysmonstore / apps/webui 同一处理）：
# 本库直接用 sqlite3 C API，消费方（SDK 私有实现、dzweb、测试）也要拿到 sqlite3.h。
find_package(SQLite3 REQUIRED)
find_path(SQLITE3_INCLUDE_DIR NAMES sqlite3.h REQUIRED)
target_include_directories(dzmarketstore PUBLIC ${SQLITE3_INCLUDE_DIR})
target_link_libraries(dzmarketstore
    PUBLIC dzdbschema
    # dzcore：写端契约要用的交易所注册表与平台日期类型（其 include 面经 dzcore 传递；
    # 与 dztdstore / dzsysmonstore 同一条链路约定）。
    PUBLIC dzcore
    PUBLIC SQLite::SQLite3
    # SQLiteCpp：`bind_instrument` 的公开签名收 `SQLite::Statement&`，消费方需要完整类型。
    PUBLIC SQLiteCpp
    # nlohmann_json：`import_summary_json.h` 的公开签名返回 `nlohmann::json`，消费方需要
    # 完整类型与 include 面（数据提供商工具、dzweb REST 层都直接读这份形状）。
    PUBLIC nlohmann_json::nlohmann_json
    # spdlog：仅在实现里记拒行 ERROR，不进公开头。
    PRIVATE spdlog::spdlog
)
if(WIN32)
    target_compile_definitions(dzmarketstore PUBLIC _CRT_SECURE_NO_WARNINGS)
endif()
# 将被链入 dztrader_sdk 动态库，静态库对象需 PIC（与 dzsdkdb / dztdstore 一致）。
set_target_properties(dzmarketstore PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ============================================================
# 单元测试：每个 *_test.cpp 独立编译运行
# ============================================================
file(GLOB MARKETSTORE_TESTS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")
foreach(testfile ${MARKETSTORE_TESTS})
    get_filename_component(testname ${testfile} NAME_WE)
    dz_add_test(dzmarketstore_${testname}
        SOURCES ${testfile} tests/test_main.cpp
        LABELS fast)
    # dztest_support 是 INTERFACE target、只 target_include_directories（见 libs/core/CMakeLists.txt），
    # 只提供 libs/core/tests 的 include 路径，不含任何链接依赖。
    target_link_libraries(dzmarketstore_${testname} PRIVATE
        dzmarketstore dztest_support GTest::gtest)
endforeach()

# `product_id` 的全量 oracle 回归（#815）从源目录读入库 fixture：CI 与构建树都没有开发库
# `.dztrader_dev/db/market.db`，oracle 由 `scripts/export_product_id_oracle.py` 机械导出成
# `tests/data/instruments_product_id_oracle.csv` 后随仓库入库。只给该测试 target 注入路径，
# 其它 marketstore 用例不依赖外部数据文件。
target_compile_definitions(dzmarketstore_product_id_test PRIVATE
    DZ_MARKETSTORE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
