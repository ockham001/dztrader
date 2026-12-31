# ============================================================
# dzweb: webui 后端可执行文件（drogon + msgpack + shm）
# 输出到构建目录根（DZ_OUTPUT_DIR），输出名 dzweb
# ============================================================
find_package(Drogon CONFIG REQUIRED)
find_package(msgpack-cxx CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
# Conan's sqlite3 recipe doesn't propagate include dirs on the imported target
find_path(SQLITE3_INCLUDE_DIR NAMES sqlite3.h REQUIRED)

# ============================================================
# dzweb_obj: OBJECT 库（编码器等可复用源文件）
# 测试可链接此 OBJECT 库，无需拉入 main.cpp
# ============================================================
add_library(dzweb_obj OBJECT
    msgpack_encoder.cpp
    config.cpp
    system_info.cpp
    spa_fallback.cpp
    jwt.cpp
    password_policy.cpp
    session_guard.cpp
    event_monitor.cpp
    event_preloader.cpp
    process_runner.cpp
    auth_controller.cpp
    ws_controller.cpp
    ws_log_tail.cpp
    ws_strategy_output.cpp
    db_init.cpp
    repository.cpp
    shm_writer.cpp
    user_controller.cpp
    security_controller.cpp
    market_source_controller.cpp
    market_source_query.cpp
    market_source_ops.cpp
    strategy_controller.cpp
    strategy_io_query.cpp
    strategy_files.cpp
    strategy_file_audit.cpp
    strategy_config.cpp
    strategy_domain_service.cpp
    log_service.cpp
    log_controller.cpp
    process_controller.cpp
    process_mirror.cpp
    logical_position_service.cpp
    position_matching.cpp
    position_matching_source.cpp
    system_alerts_checks.cpp
    system_alerts_service.cpp
    notify_controller.cpp
    settings_controller.cpp
    td_list_query.cpp
    td_row_json.cpp
    td_account_scope.cpp
    td_orders_query.cpp
    td_trades_query.cpp
    td_positions_query.cpp
    td_trading_accounts_query.cpp
    td_transfers_query.cpp
    td_read_db.cpp
    td_stats.cpp
    td_stats_query.cpp
    td_domain_service.cpp
    td_data_controller.cpp
    batch_cancel_service.cpp
    td_account_registry.cpp
    td_account_controller.cpp
    td_gateway_controller.cpp
    sysmon_controller.cpp
    sysmon_history_service.cpp
    data_browser_registry.cpp
    data_browser_query.cpp
    data_browser_delete.cpp
    data_browser_controller.cpp
    data_import_store.cpp
    data_import_service.cpp
    data_import_controller.cpp
    user_preference_schema.cpp
    user_preference_service.cpp
    user_preference_controller.cpp
)
target_link_libraries(dzweb_obj PUBLIC
    Drogon::Drogon
    msgpack-cxx
    dzshm
    dzprocess
    dzsysmonstore
    strategy_api_headers
    dzcore
    dzlog
    dzplatform_headers
    toml11::toml11
    yaml-cpp::yaml-cpp
    OpenSSL::Crypto
    SQLite::SQLite3
    spdlog::spdlog
)
# 数据浏览器（契约 rest §2.11）：注册表的列元数据来自行情库表声明（`dbschema`），
# 因此只需拿声明/类型，**不**引入建库门面的运行时使用（#698）。PRIVATE：消费方
# （dzweb 与测试目标）不需要 marketstore 的 include 面。
target_link_libraries(dzweb_obj PRIVATE dzmarketstore)
target_include_directories(dzweb_obj PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${SQLITE3_INCLUDE_DIR}
)

# ============================================================
# dzweb: 主可执行文件
# ============================================================
add_executable(dzweb main.cpp)
target_link_libraries(dzweb PRIVATE dzweb_obj)
set_target_properties(dzweb PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${DZ_OUTPUT_DIR}
)
install(TARGETS dzweb RUNTIME DESTINATION ${DZ_INSTALL_DIR})

# ============================================================
# 单元测试
# ============================================================
# 共用 test-base 注入的 DZTRADER_HOME/shm 中**固定名** dzevent 通道的用例。
# paths::shm() 对所有用例是同一目录，dzevent 是真实通道名（不是每用例唯一），
# 因此两个测试二进制并发时会写同一份 meta/页文件，并各自断言「下一次读到的
# 就是自己刚写的那一帧」——必须串行（#136，AC5）。
# 判据：读的是自己的帧且用共享通道名；用唯一 channel 名的测试不在此列。
# ============================================================
set(WEBUI_SHARED_CHANNEL_TESTS
    frame_router_test
    ws_log_report_test
)
# ============================================================
# process_runner_test_child: process_runner_test 的测试辅助进程（#816）
# 与测试二进制同目录（DZ_TESTS_DIR），测试用 this_process::exe_dir() 定位（与
# apps/master 的 test_worker 同款）。文件名不以 `_test.cpp` 结尾，因此不会被下面的
# tests/*_test.cpp glob 当成测试目标。
# ============================================================
add_executable(dzweb_process_runner_test_child tests/process_runner_test_child.cpp)
set_target_properties(dzweb_process_runner_test_child PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${DZ_TESTS_DIR}
)
file(GLOB WEBUI_TESTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")
foreach(testfile ${WEBUI_TESTS})
    get_filename_component(testname ${testfile} NAME_WE)
    if(testname IN_LIST WEBUI_SHARED_CHANNEL_TESTS)
        # 见上方 WEBUI_SHARED_CHANNEL_TESTS 注释：共享 dzevent 通道且断言自己刚写的帧
        set(test_properties RUN_SERIAL TRUE TIMEOUT 60)
    elseif(testname STREQUAL "process_runner_test")
        # 真子进程用例（#816）：所有等待都用条件变量 / 条件轮询且用例本身秒级完成；
        # TIMEOUT 只给「实现回归导致挂死」兜底，避免门禁无限等待。
        set(test_properties TIMEOUT 60)
    else()
        set(test_properties "")
    endif()
    dz_add_test(dzweb_${testname}
        SOURCES ${testfile} ../master/tests/test_main.cpp
        LABELS fast
        PROPERTIES ${test_properties})
    if(MSVC AND testname STREQUAL "strategy_controller_test")
        # #1316：该测试翻译单元含大量 TEST_F（gtest / nlohmann 宏展开节数），
        # MSVC 超过 COFF 节数上限（C1128）需 /bigobj；仅此目标加，不动全局编译选项。
        target_compile_options(dzweb_${testname} PRIVATE /bigobj)
    endif()
    target_link_libraries(dzweb_${testname} PRIVATE
        dzweb_obj
        dzshm_test_support
        GTest::gtest
    )
    target_include_directories(dzweb_${testname} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    if(testname MATCHES "^(td_|data_browser|data_import|position_matching|system_alerts_service)")
        # 契约 rest §2.9 / §2.11 / §2.12 的读写测试与 #1126 持仓匹配/评估集成测试必须用
        # **真 schema** 建库（tdstore / marketstore 单源声明）：手抄 DDL 会让 schema 漂移在
        # 测试里静默通过。data_browser_* 与 data_import_* 用例只用 marketstore 建行情库
        # （不建 trade.db），与 td_* 共用同一条件，保持「真 schema 建库」一处判定、不另立
        # 第二套链接规则。
        target_link_libraries(dzweb_${testname} PRIVATE dztdstore dzmarketstore)
    endif()
    # MSVC C4702（gtest + nlohmann::json）豁免已收敛到 cmake/DzTest.cmake 的
    # dz_add_test（所有测试目标的唯一构造入口，不会漏）。
endforeach()

# process_runner_test 的 helper 不是 ctest 用例：显式依赖，保证「定向构建测试 target」
# 与 CI 分片（按测试 target 列表构建）时 helper 一定被构建出来。
if(TARGET dzweb_process_runner_test AND TARGET dzweb_process_runner_test_child)
    add_dependencies(dzweb_process_runner_test dzweb_process_runner_test_child)
endif()

# ============================================================
# bench_td_read_path: 交易库读路径 report-only 基准（#253 AC4）
#
# 只报告数值、不做阈值断言：perf 标签、RUN_SERIAL、不进默认 fast 门禁
# （先例 libs/shm/tests/perf_bench.cpp、libs/strategy_api/tests/bench_*.cpp）。
# 被测代码是**生产实现**：TdOrdersQuery（dzweb_obj 内的 td_orders_query.cpp）+
# tdstore 建库门面/MAX(order_id)。建库走 dztdstore / dzmarketstore（schema 单一真相源；
# #644 起每次分页还打开行情库取 price_tick），插入/查询走 SQLiteCpp（dztdstore 已 PUBLIC
# 链接它）。
# 报告设施复用 libs/strategy_api/tests/bench_support.h（cpu/编译器/构建类型标识、
# 分布统计、--quick 解析）；本基准量的是毫秒级 SQL，计时用 steady_clock，不用那里的 RDTSC。
# 不链 GTest（基准不是单测）。
# ============================================================
add_executable(bench_td_read_path bench_td_read_path.cpp)
target_link_libraries(bench_td_read_path PRIVATE
    dzweb_obj
    dztdstore
    dzmarketstore
    strategy_api_headers
    SQLiteCpp
)
target_include_directories(bench_td_read_path PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    # 行情库夹具（td_market_db_fixture.h）：与 td_* 测试共用同一份建库/写合约实现。
    ${CMAKE_CURRENT_SOURCE_DIR}/tests
    ${CMAKE_SOURCE_DIR}/libs/strategy_api/tests
    ${SQLITE3_INCLUDE_DIR}
)
set_target_properties(bench_td_read_path PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${DZ_TESTS_DIR}
)
add_test(NAME bench_td_read_path COMMAND bench_td_read_path)
# RUN_SERIAL: 基准量的是毫秒级 SQL 耗时，并行跑会被同机其它测试的 CPU/IO 竞争污染
# （test.sh 默认 CTEST_PARALLEL_LEVEL=4）。
set_tests_properties(bench_td_read_path PROPERTIES LABELS perf RUN_SERIAL TRUE TIMEOUT 600)

# ============================================================
# 前端构建集成：npm + Vite -> frontend/dist/
# dzweb 可执行文件依赖前端构建产物
# ============================================================
find_program(NPM_EXECUTABLE NAMES npm.cmd npm)
if(NPM_EXECUTABLE)
    set(FRONTEND_DIR ${CMAKE_CURRENT_SOURCE_DIR}/frontend)
    set(FRONTEND_DIST ${FRONTEND_DIR}/dist)

    # 前端源文件（CONFIGURE_DEPENDS: 新增/删除文件时自动重生成构建系统）
    # 必须包含在 DEPENDS 中，否则只改 .vue/.ts/.css 源码时 CMake 会认为 dist 已是最新而跳过构建
    # 注意: 不能用 GLOB_RECURSE 匹配 ${FRONTEND_DIR}/index.html，否则会递归匹配到 dist/index.html (OUTPUT 自身) 形成依赖循环
    file(GLOB_RECURSE FRONTEND_SRC_SOURCES CONFIGURE_DEPENDS
        "${FRONTEND_DIR}/src/*.vue"
        "${FRONTEND_DIR}/src/*.ts"
        "${FRONTEND_DIR}/src/*.js"
        "${FRONTEND_DIR}/src/*.css"
    )
    file(GLOB FRONTEND_TOP_SOURCES CONFIGURE_DEPENDS
        "${FRONTEND_DIR}/index.html"
        "${FRONTEND_DIR}/vite.config.*"
        "${FRONTEND_DIR}/tsconfig*.json"
    )
    set(FRONTEND_SOURCES ${FRONTEND_SRC_SOURCES} ${FRONTEND_TOP_SOURCES})

    add_custom_command(
        OUTPUT ${FRONTEND_DIST}/index.html
        # 依赖安装门控：lockfile hash + node_modules 存在时跳过 npm ci（#134，脚本跨平台）
        COMMAND ${CMAKE_COMMAND}
            "-DNPM_EXECUTABLE=${NPM_EXECUTABLE}"
            "-DFRONTEND_DIR=${FRONTEND_DIR}"
            "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
            -P "${CMAKE_SOURCE_DIR}/scripts/npm-ci-if-needed.cmake"
        COMMAND ${NPM_EXECUTABLE} run build
        WORKING_DIRECTORY ${FRONTEND_DIR}
        DEPENDS ${FRONTEND_DIR}/package.json ${FRONTEND_DIR}/package-lock.json ${FRONTEND_SOURCES}
        COMMENT "Building Vue frontend (npm ci if needed + vite build)"
        VERBATIM
    )
    add_custom_target(dzweb_frontend ALL DEPENDS ${FRONTEND_DIST}/index.html)
    add_dependencies(dzweb dzweb_frontend)

    # 构建后把前端 dist 复制到 build 根 web/（与 dzweb.exe 同级）
    add_custom_command(TARGET dzweb_frontend POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${FRONTEND_DIST}" "${DZ_OUTPUT_DIR}/web"
        COMMENT "Copying frontend dist to output directory")
    # install 规则：前端 dist 安装到 install 根 web/
    install(DIRECTORY "${FRONTEND_DIST}/"
        DESTINATION ${DZ_INSTALL_DIR}/web)
else()
    message(WARNING "npm not found - frontend will not be built. Install Node.js to enable frontend build.")
endif()
