# ============================================================
# dzmarketstore：行情库（market.db）交易小节 / 集合竞价三表的共享存储层（STATIC 库）
#
# 职责：三张表的 schema **唯一**定义 + 内置种子（90 期货品种 + 3 交易所默认）+ 只读查找。
# 写端 = 建库方；读端 = 策略 SDK（`libs/strategy_api/src/trading_sessions.cpp`）。
# 两端必须共用同一份表名/列名/查找规则，所以单独成库而不是塞进任一 app——与
# `dztdstore` / `dzsysmonstore` 同一条纪律。
#
# 迁移状态（#641）：本票只完成「三张表归属从旧平台存储层迁到本层」；建库与读取的物理库
# 落点切换在 #642，当前调用方仍传 platform.db 连接。
#
# 本票只迁入三张 session 表（旧平台存储层整体并入后删除）；`instruments`
# 的声明与类型仍在 `dztdstore`，待后续票迁入本库。
#
# 依赖方向：sqlite3 C API（错误用 std::runtime_error 携带 sqlite 原文）；**不**依赖 SDK 私有
# DB 端口（ADR 0044 决策 1），也不依赖 dzcore / 任何 apps/ 代码。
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
    PUBLIC SQLite::SQLite3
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
    # dztest_support 之所以能给叶子库测试链：它是 INTERFACE target、只 target_include_directories
    # （见 libs/core/CMakeLists.txt），只提供 libs/core/tests 的 include 路径，不含任何链接依赖
    # ——不会把 dzcore 的 Boost::process PUBLIC 依赖拖进本库测试（#633 C6）。
    target_link_libraries(dzmarketstore_${testname} PRIVATE
        dzmarketstore dztest_support GTest::gtest)
endforeach()
