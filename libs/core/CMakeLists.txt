# ============================================================
# dzcore: 基础设施（STATIC 库）
# 配置 + LastError + Exception
# 依赖策略接口层头文件获取类型/错误码
# ============================================================
add_library(dzcore STATIC)
target_sources(dzcore PRIVATE
    src/encoding.cpp
    src/env.cpp
    src/last_error.cpp
    src/path.cpp
    src/this_process.cpp
    src/timer_queue.cpp
    src/utf8.cpp
)
target_include_directories(dzcore PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(dzcore
    PUBLIC strategy_api_headers
    PUBLIC Boost::process spdlog::spdlog toml11::toml11
           nlohmann_json::nlohmann_json magic_enum::magic_enum
    # Unicode NFC：实现细节（utf8.h 不暴露 utf8proc 头），随静态库传递到最终链接
    PRIVATE utf8proc::utf8proc
)
# 可被链入 dztrader_sdk 动态库，静态库对象需 PIC（与 dzsdkdb/dztdstore/dztrading 同）。
# 缺此设置时：SDK 动态库一旦引用本库某个含外部数据符号直接寻址的 TU（如 env.cpp），
# 共享链接会以 "relocation R_X86_64_PC32 ... recompile with -fPIC" 失败（ADR 0016）。
set_target_properties(dzcore PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ============================================================
# 测试共用的临时资源唯一化头（tests/test_temp_dir.h），全仓测试目标复用。
# 放 dzcore 而非各业务模块：唯一性只需 pid + 随机数，不含模块依赖（#136）。
# 该性质由 #633 C6 落实：本头原先直接 include Boost.Process/Asio 与
# `<dztrader/core/this_process.h>`（只为 run_self_probe 服务），叶子库为复用一个目录名
# 就被迫拖进 Boost + dzcore。现在 Boost 版自派探针已拆到 tests/test_self_probe.h
# （dzcore 自己的测试才用），本 target 才真正只给 include 路径、零模块依赖。
# ============================================================
add_library(dztest_support INTERFACE)
target_include_directories(dztest_support INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests)

# ============================================================
# 单元测试：每个 *_test.cpp 独立编译运行
# ============================================================
file(GLOB CORE_TESTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")
foreach(testfile ${CORE_TESTS})
    get_filename_component(testname ${testfile} NAME_WE)
    dz_add_test(dzcore_${testname} SOURCES ${testfile} tests/test_main.cpp LABELS fast)
    target_link_libraries(dzcore_${testname} PRIVATE dzcore dztest_support GTest::gtest)
endforeach()
