# ============================================================
# 数据提供商工具（dzdp_*，ADR 0082）
#
# 命名前缀 dzdp_ 与既有 dzmd_（行情源）、dztd_（交易接口）并列，语义是「数据提供商」。
# v1 只有掘金量化一家（dzdp_gm）；第二家提供商自然扩展为 dzdp_tqsdk 等。
#
# 单测覆盖：纯函数（参数解析 / 字段映射 / 错误分流）+ 暂存库（真实临时 SQLite）。
# GM SDK 连接层**不设自动化测试接缝**（#812 Testing Decisions：给闭源 SDK 造假实现成本高、
# 收益低，它只是薄封装），由一次真机取数验证取代，证据见 #819 的收尾评论。
# ============================================================
add_subdirectory(gm)

file(GLOB DZDP_TESTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")
foreach(testfile ${DZDP_TESTS})
    get_filename_component(testname ${testfile} NAME_WE)
    dz_add_test(dzdp_gm_${testname}
        SOURCES ${testfile} tests/test_main.cpp
        LABELS fast)
    # 测试直接包含 apps/dp/gm 下的头文件；实现逻辑在 dzdp_gm_core 里只编一份。
    target_include_directories(dzdp_gm_${testname} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/gm)
    target_link_libraries(dzdp_gm_${testname} PRIVATE
        dzdp_gm_core
        dzmarketstore dzdbschema dzcore dzplatform_headers dztest_support
        GTest::gtest nlohmann_json::nlohmann_json)
endforeach()
