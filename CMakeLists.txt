# ============================================================
# dztrader: 高性能量化交易系统
# 构建系统：CMake + Conan
# ============================================================
cmake_minimum_required(VERSION 3.28)

project(dztrader
    VERSION 0.1.0
    DESCRIPTION "高性能量化交易系统"
    LANGUAGES CXX)

# ============================================================
# 全局策略
# ============================================================

# C++20（非扩展模式）
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 关闭 C++20 module 扫描 (CMAKE_CXX_SCAN_FOR_MODULES=OFF)。
# 必需：CMake 3.28+ + C++20 + MSVC 会默认启用 CXX_SCAN 规则，即便项目无 module 声明。
# 启用后 CMake 不再生成 deps=msvc /showIncludes 头文件依赖追踪规则，
# 导致 .ninja_deps 中所有 .obj #deps 0，头文件改动不触发重编译。
# 典型症状: 头文件加字段后旧 obj 链接新 obj, sizeof 不一致, 运行时 AV 崩溃。
# 项目无 C++20 module (无 file_set CXX_MODULES), 关闭扫描回到传统 /showIncludes 依赖追踪。
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# 显式指定 MSVC /showIncludes 输出前缀（中文 Windows 必需）。
# 必需：CMake 自动检测 CMAKE_CL_SHOWINCLUDES_PREFIX 时按系统 ANSI 代码页 (ACP=936/GBK)
# 解码 cl.exe 输出，但 cl.exe 实际按控制台输出代码页 (chcp 65001=UTF-8) 编码，
# 两者不匹配导致检测到乱码前缀 (UTF-8 字节被当 GBK 解码)，写入 rules.ninja 的
# msvc_deps_prefix 是乱码 UTF-8 字节，ninja 字节级比较与 cl.exe 实际输出不匹配，
# 头文件依赖追踪失效 (#deps 0)，头文件改动不触发重编译。
# 显式设置正确前缀后，CMake 用 Encoding::ConsoleOutput (UTF-8) 写入 rules.ninja，
# 与 cl.exe UTF-8 输出字节一致，ninja 能正确匹配。
# 前提：configure 和 build 时控制台代码页必须一致 (Activate-MSVC.ps1 强制 chcp 65001)。
# VSLANG=1033 在 VS 18 (2026) 上对 cl.exe /showIncludes 输出无效，不能用于强制英文。
if(MSVC)
    set(CMAKE_CL_SHOWINCLUDES_PREFIX "注意: 包含文件:")
endif()

# Windows: 静态 CRT（MT/MTd），避免运行时依赖 vcredist
# conan profile 用 compiler.runtime=static
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(MSVC)
    # 禁用 windows.h 的 min/max 宏——drogon/trantor 拉入 windows.h 后,
    # std::numeric_limits<...>::max() 被宏打穿报 C2589/C2737 (GCC 无此问题)。
    add_compile_definitions(NOMINMAX)
endif()

# 警告：全部开启，Release 视为错误
if(MSVC)
    add_compile_options(/W4 /permissive- /utf-8)
    # C4100: 未引用参数（接口/回调常见噪音）
    add_compile_options(/wd4100)
    add_compile_options($<$<CONFIG:Release>:/WX>)
    # 调试信息形态：默认 /Zi（独立 PDB，Release 保留符号便于 crash dump 分析，不影响运行时性能）。
    # CI 编译缓存（#133）：sccache 作为编译器 launcher 时必须用 /Z7（调试信息嵌入 .obj）——
    # /Zi 会让并行 cl.exe 争用同一 PDB（C1041），且 sccache 无法缓存带 PDB 的编译输出。
    # 该开关只在 CI setup.ps1 启用 sccache 时打开，本地/普通构建行为不变。
    option(DZ_MSVC_EMBED_DEBUG_INFO
        "MSVC: embed debug info (/Z7) instead of separate PDB (/Zi); required for sccache in CI" OFF)
    if(DZ_MSVC_EMBED_DEBUG_INFO)
        add_compile_options(/Z7)
    else()
        add_compile_options(/Zi)
    endif()
    add_link_options(/DEBUG)
else()
    # -Wconversion: 收窄转换检查。MSVC 侧 /W4 的 C4244 已覆盖, GCC 需显式开启才能
    # 在 Linux 本地开发时同等可见(曾漏掉 int64_t->DzVolume=int32_t 真实窄化)。
    # 已知噪音面: std::chrono duration -> int32_t/int64_t, 已按各文件既有惯例显式收窄。
    add_compile_options(-Wall -Wextra -Wpedantic -Wconversion)
    add_compile_options($<$<CONFIG:Release>:-Werror>)
    # Release 带调试信息：CMake 默认的 CMAKE_CXX_FLAGS_RELEASE 只有 -O3 -DNDEBUG（无 -g），
    # 而 MSVC 侧已经 /Zi + /DEBUG 有 PDB。7x24 系统崩溃时 boost::stacktrace 需要行号，
    # 否则只能给出函数名。-g 不改变代码生成、不影响性能基线（历史基线本就是 Release 测得）。
    add_compile_options($<$<CONFIG:Release>:-g>)
endif()

# compile_commands.json（clangd 用）
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# 自动复制到项目根目录供 clangd 使用
add_custom_target(copy_compile_commands ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_BINARY_DIR}/compile_commands.json
        ${CMAKE_SOURCE_DIR}/compile_commands.json
    COMMENT "Copying compile_commands.json to source root for clangd")

# 启用 CTest（必须在顶层，子目录注册的测试才能被发现）
enable_testing()
include(GoogleTest)
# 测试注册的唯一入口（#227）：dz_add_test() 统一带 DISCOVERY_TIMEOUT，
# 见 cmake/DzTest.cmake 头部说明（Windows CI 两次 5s 发现超时变红的根因与取 30s 的依据）
include(cmake/DzTest.cmake)
# CI 并行分片定义（#597）：目录 → 片的唯一事实 + configure 期完整性校验。
# 必须在 DzTest 之后 include（dz_add_test 会调 dz_note_test_dir 累积目录），
# 且 dz_shards_write_json 必须在所有 add_subdirectory 之后调用（见文件末尾）。
include(cmake/DzShards.cmake)

# 默认构建类型
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# ============================================================
# 输出目录布局：build/<plat>/<arch>/<config>/
# 主进程/网关/webui/CTP DLL 均在根目录（扁平化），tests/ 子目录
# Ninja 单配置：binaryDir 已含 config（CMakePresets 里 binaryDir = build/<plat>/<arch>/<config>），
# DZ_OUTPUT_DIR 直接用 CMAKE_BINARY_DIR，不再追加 $<CONFIG>（否则 Release/Release 重复）
# ============================================================
set(DZ_OUTPUT_DIR ${CMAKE_BINARY_DIR})
set(DZ_TESTS_DIR ${DZ_OUTPUT_DIR}/tests)

# ============================================================
# 安装布局：install/<plat>/<arch>/<config>/（与 build 同结构）
# install(TARGETS) 只拷贝最终二进制，自动排除 .obj/CMakeFiles/.pdb 等中间产物
# Ninja 单配置：binaryDir 已含 config，install 不需 --config
# ============================================================
if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(DZ_PLATFORM "windows")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(DZ_PLATFORM "linux")
else()
    set(DZ_PLATFORM "${CMAKE_SYSTEM_NAME}")
endif()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|amd64")
    set(DZ_ARCH "x86_64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
    set(DZ_ARCH "arm64")
else()
    set(DZ_ARCH "${CMAKE_SYSTEM_PROCESSOR}")
endif()
# 相对于 CMAKE_INSTALL_PREFIX 的路径（install 命令 DESTINATION 用相对路径）
# 用构建目录的叶子名而不是 $<CONFIG>：asan 档的 CMAKE_BUILD_TYPE 也是 Release，
# 若用 $<CONFIG> 它会和真正的 Release 目录撞车、覆盖部署产物。目录名天然区分
# （build/linux/x86_64/Release vs .../Asan）。
get_filename_component(DZ_BUILD_CONFIG_DIR "${CMAKE_BINARY_DIR}" NAME)
set(DZ_INSTALL_DIR ${DZ_PLATFORM}/${DZ_ARCH}/${DZ_BUILD_CONFIG_DIR})
# 默认安装前缀：项目根/install（用户未显式指定时）
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${CMAKE_SOURCE_DIR}/install" CACHE PATH "Install prefix" FORCE)
endif()

# ============================================================
# 第三方依赖（由 conan install 生成的 CMakeDeps 提供）
# 全部用 CONFIG 模式 + 导入目标，符合现代 CMake 最佳实践
# ============================================================
find_package(Boost CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
# spdlog header_only 模式下 conan 生成 spdlog::spdlog_header_only 而非 spdlog::spdlog
# 创建 ALIAS 保持现有代码 spdlog::spdlog 引用不变（CMake 3.18+ 支持 ALIAS 引用 IMPORTED target）
if(TARGET spdlog::spdlog_header_only AND NOT TARGET spdlog::spdlog)
    add_library(spdlog::spdlog ALIAS spdlog::spdlog_header_only)
endif()
find_package(toml11 CONFIG REQUIRED)
find_package(SQLiteCpp CONFIG REQUIRED)
find_package(magic_enum CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
# Unicode NFC 规范化（`account_name` 唯一性判定，ADR 0056 决策 4；实现在 libs/core）
find_package(utf8proc CONFIG REQUIRED)
# 策略配置在线编辑的 YAML 语法校验（#1009，契约 rest §2.14；实现在 apps/webui）
find_package(yaml-cpp CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)

# ============================================================
# MySQL 驱动（Boost.MySQL）内嵌开关 (ADR 0016 / ADR 0044)
#   ON  : 策略 SDK 私有 DB 层（dzsdkdb）编入 mysql 后端并静态链接其传递依赖
#         (boost_charconv/OpenSSL/ZLIB)，随策略 SDK 单文件分发；策略进程可直连 MySQL
#   OFF : 只保留 sqlite 后端，不引入 OpenSSL 依赖
# 平台进程（td / tdstore / dzweb）不链接该后端（ADR 0041 决策 5）。
# OpenSSL::Crypto 的 Conan 导入目标已传递 ZLIB::ZLIB，无需单独 find_package(ZLIB)
# ============================================================
option(DZ_WITH_MYSQL "Embed the Boost.MySQL backend into the strategy SDK db layer" ON)
if(DZ_WITH_MYSQL)
    find_package(OpenSSL REQUIRED)
endif()

# ============================================================
# version: 生成 version.h（header-only）
# 单一真相源为上方 project(VERSION)，通过变量映射保持 version.h.in 模板不改
# 生成到源码树 libs/strategy_api/include/dztrader/version.h（与 version.h.in 同目录），
# 该目录已在 strategy_api_headers 的 include 路径中，无需额外 target_include_directories。
# 生成物在 .gitignore 中，不会污染源码仓库。
# ============================================================
add_library(version INTERFACE)
set(VERSION_MAJOR ${PROJECT_VERSION_MAJOR})
set(VERSION_MINOR ${PROJECT_VERSION_MINOR})
set(VERSION_ALTER ${PROJECT_VERSION_PATCH})  # 兼容 version.h.in 模板变量名
set(VERSION ${PROJECT_VERSION})

# 预发布标识（ADR 0038）：SemVer 的 pre-release 部分，不带前导连字符。
# 由发布流水线从 tag 注入（`-DDZ_PRERELEASE=rc1` 构建出 "0.1.0-rc1"）；
# 本地日常构建恒为空串 —— 本地产物不带 rc 信息是预期行为。
set(DZ_PRERELEASE "" CACHE STRING
    "SemVer pre-release identifier without leading hyphen (e.g. rc1); empty for final builds")
# 完整版本串（含 pre-release），供 version.h 与 dz_version_string() 使用
if(DZ_PRERELEASE)
    set(VERSION_FULL "${PROJECT_VERSION}-${DZ_PRERELEASE}")
else()
    set(VERSION_FULL "${PROJECT_VERSION}")
endif()
message(STATUS "dztrader version: ${VERSION_FULL}")

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/libs/strategy_api/include/dztrader/version.h.in
    ${CMAKE_CURRENT_SOURCE_DIR}/libs/strategy_api/include/dztrader/version.h)

# ============================================================
# 构建身份 BUILD_INFO（#515）：install/<plat>/<arch>/<cfg>/BUILD_INFO
# 记 commit / dirty / built_at / version / config，让「install 里是哪一版」可验证——
# 此前产物没有任何 commit 标识，#508 关单时只能靠 mtime + sha256sum 手工推断，结论是
# 宿主栈跑着旧二进制而前端静态文件已被刷新（新旧混用，现象难解释）。
#
# 写两处：
#   1) build 树 BUILD_INFO：`dz_build_info` target（ALL，且每次构建都重跑——commit /
#      dirty / 构建时间都是构建期事实，ninja 无法从输入推出它们是否过期）；
#   2) install 树 BUILD_INFO：`install(CODE)` 在 install 期重写一次，让「直接
#      `cmake --install`」的路径（README 的本机安装、release.yml 的 Windows job）也拿到
#      当前 HEAD——只跑 build 不跑 install 的实现会让 install 树里的身份停在旧值，
#      比没有更误导。
#      注意这里**不用** `install(FILES)` 从 build 树拷贝：那要求先 build 再 install
#      （直接 `cmake --install` 会因文件不存在而报错），而 install(CODE) 自己写文件，
#      两种顺序都成立。
#
# 位置必须在 version 段之后：生成命令要注入 VERSION_FULL（含 pre-release）。
# 生成脚本见 cmake/write_build_info.cmake；解析/比对在 scripts/check_build_info.py。
# 变量命名：本文件里的配置变量用 `DZ_BUILD_INFO_*`；传给脚本的 -D 入参在脚本侧叫
# `DZ_BI_*`（脚本是独立可执行的 cmake -P 程序，不看本文件的变量）。
# ============================================================
find_package(Git QUIET)
if(Git_FOUND)
    set(DZ_BUILD_INFO_GIT "${GIT_EXECUTABLE}")
else()
    # 没有 git 时也照常传路径：脚本会把身份记为 unknown，不阻断 configure
    # （从 tarball / 无 git 环境构建是支持的）。
    set(DZ_BUILD_INFO_GIT "git")
endif()
set(DZ_BUILD_INFO_FILE "${DZ_OUTPUT_DIR}/BUILD_INFO")
set(DZ_BUILD_INFO_WRITER "${CMAKE_SOURCE_DIR}/cmake/write_build_info.cmake")

add_custom_target(dz_build_info ALL
    COMMAND ${CMAKE_COMMAND}
        -D "DZ_BI_OUT=${DZ_BUILD_INFO_FILE}"
        -D "DZ_BI_REPO=${CMAKE_SOURCE_DIR}"
        -D "DZ_BI_GIT=${DZ_BUILD_INFO_GIT}"
        -D "DZ_BI_VERSION=${VERSION_FULL}"
        -D "DZ_BI_CONFIG=${DZ_BUILD_CONFIG_DIR}"
        -P "${DZ_BUILD_INFO_WRITER}"
    BYPRODUCTS "${DZ_BUILD_INFO_FILE}"
    COMMENT "Writing build identity (BUILD_INFO)"
    VERBATIM)

# install 期重写 install 树那份。`DESTDIR` 一并带上：install(CODE) 里的
# ${CMAKE_INSTALL_PREFIX} **不含** DESTDIR，只看它会把文件写到 staged 树之外
# （install(TARGETS) 则自动加 DESTDIR）。当前仓库没有用 DESTDIR 的流程，这里补齐
# 是为了让两类 install 规则的语义一致，不留一个只在打包场景才暴露的坑。
install(CODE "
    execute_process(
        COMMAND \"${CMAKE_COMMAND}\"
            -D \"DZ_BI_OUT=\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${DZ_INSTALL_DIR}/BUILD_INFO\"
            -D \"DZ_BI_REPO=${CMAKE_SOURCE_DIR}\"
            -D \"DZ_BI_GIT=${DZ_BUILD_INFO_GIT}\"
            -D \"DZ_BI_VERSION=${VERSION_FULL}\"
            -D \"DZ_BI_CONFIG=${DZ_BUILD_CONFIG_DIR}\"
            -P \"${DZ_BUILD_INFO_WRITER}\"
        RESULT_VARIABLE _dz_bi_rc)
    # 失败要显式报错：execute_process 的结果码默认可被忽略，那样 install 会「成功」
    # 却留下旧身份或没有身份——比报错更误导。非致命是因为 install 本身已完成。
    if(NOT _dz_bi_rc EQUAL 0)
        message(WARNING \"build info rewrite failed at install time | rc=\${_dz_bi_rc}\")
    endif()
")

# ============================================================
# strategy_api_headers: header-only 策略接口头文件
# 零内部依赖，所有内部模块的头文件依赖此契约
# ============================================================
add_library(strategy_api_headers INTERFACE)
target_include_directories(strategy_api_headers INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/libs/strategy_api/include)
target_link_libraries(strategy_api_headers INTERFACE version)

# ============================================================
# 子模块（按依赖顺序逐步 add_subdirectory）
# ============================================================
add_subdirectory(libs/core)
add_subdirectory(libs/process)
add_subdirectory(libs/log)
add_subdirectory(libs/shm)
add_subdirectory(libs/dbschema)
add_subdirectory(libs/tdstore)
add_subdirectory(libs/marketstore)
add_subdirectory(libs/sysmonstore)
add_subdirectory(libs/trading)
add_subdirectory(libs/strategy_api)
add_subdirectory(libs/platform)
add_subdirectory(apps/master)
add_subdirectory(apps/ctp)
add_subdirectory(apps/webui)
add_subdirectory(apps/sysmon)
add_subdirectory(apps/dp)
add_subdirectory(strategies/demo)

# ============================================================
# CI 分片清单（#597）：必须在**所有** add_subdirectory 之后 —— 否则 dz_note_test_dir
# 还没收集到全部测试目录，完整性校验会漏判（漏判 = 那些测试永不进 CI 而门禁是绿的）。
# 校验失败会 FATAL_ERROR 中断 configure，这是有意的。
# ============================================================
dz_shards_write_json("${CMAKE_BINARY_DIR}/shards.json")
