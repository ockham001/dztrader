# ============================================================
# dzdbschema：平台自有 SQLite 库的**表声明 + DDL/upsert SQL 机械生成**（STATIC 库）
#
# 职责：`TableSchema` / `ColumnSchema` 等声明类型，以及「声明 -> 建表 DDL / 建索引 DDL /
# 幂等 upsert SQL / 策略可见列 / 业务键列」的机械生成。**不含**任何具体库的表声明——
# 表集归各存储层（`dztdstore` / `dzmarketstore`）。
#
# 为什么单独成库：`instruments` 的声明从 `dztdstore` 迁入 `dzmarketstore`（ADR 0073
# 决策 1）后，两个存储层需要同一套声明类型与生成逻辑；留在任一 store 层会让另一个反向
# 依赖它，各抄一份则违反 AGENTS §三.1（同一能力两套实现）。
#
# 依赖方向：**零第三方依赖、零库依赖**（纯 `std::` 字符串与 span）。SDK 私有 DB 层
# （`dzsdkdb`）反向依赖本层做 `db::ResourceSchema` 投影（ADR 0044 决策 1），平台侧不需要
# 端口/驱动。
# ============================================================
add_library(dzdbschema STATIC)
file(GLOB DBSCHEMA_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
target_sources(dzdbschema PRIVATE ${DBSCHEMA_SOURCES})
target_include_directories(dzdbschema PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
# 将被链入 dztrader_sdk 动态库，静态库对象需 PIC（与 dztdstore / dzmarketstore 一致）。
set_target_properties(dzdbschema PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ============================================================
# 单元测试：每个 *_test.cpp 独立编译运行
# ============================================================
file(GLOB DBSCHEMA_TESTS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")
foreach(testfile ${DBSCHEMA_TESTS})
    get_filename_component(testname ${testfile} NAME_WE)
    dz_add_test(dzdbschema_${testname}
        SOURCES ${testfile} tests/test_main.cpp
        LABELS fast)
    target_link_libraries(dzdbschema_${testname} PRIVATE
        dzdbschema GTest::gtest)
endforeach()
