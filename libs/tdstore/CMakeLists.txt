# ============================================================
# dztdstore: 交易库 schema 平台自有声明 + 建库/重建门面（STATIC 库；当前 v5，ADR 0073/0071）
#
# schema 声明与建库/重建直连 SQLiteCpp（ADR 0041 决策 5）。表的声明类型与 DDL/upsert SQL
# 生成在 `dzdbschema`（与 `dzmarketstore` 共用一份通用实现，#646）；本库只声明交易库的
# 六张表（#933）。**不依赖 DB 端口**：`libs/strategy_api/src/db/`（SDK 私有 `dzsdkdb`）反向依赖
# 本目标的 `schema_catalog.h` 做投影，依赖方向是 SDK DB 层 → 平台声明，平台侧因此拿不到
# 端口/驱动（ADR 0044 决策 1）。本目标只被 SDK 与 master 使用。
# ============================================================
add_library(dztdstore STATIC)
file(GLOB TDSTORE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
target_sources(dztdstore PRIVATE ${TDSTORE_SOURCES})
target_include_directories(dztdstore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(dztdstore
    PUBLIC dzdbschema
    PUBLIC dzcore
    PUBLIC SQLiteCpp
)
if(WIN32)
    target_compile_definitions(dztdstore PUBLIC _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0602)
endif()
# 将被链入 dztrader_sdk 动态库，静态库对象需 PIC。
set_target_properties(dztdstore PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ============================================================
# 单元测试：每个 *_test.cpp 独立编译运行
# ============================================================
file(GLOB TDSTORE_TESTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")
foreach(testfile ${TDSTORE_TESTS})
    get_filename_component(testname ${testfile} NAME_WE)
    dz_add_test(dztdstore_${testname} SOURCES ${testfile} tests/test_main.cpp LABELS fast)
    target_link_libraries(dztdstore_${testname} PRIVATE dztdstore dztest_support GTest::gtest)
endforeach()
