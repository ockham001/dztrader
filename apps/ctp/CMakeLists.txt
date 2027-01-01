# ============================================================
# CTP 行情网关（dzmd_ctp）
# 第三方 CTP API 在 third_party/ctp/<plat>/：Windows 用 SHARED IMPORTED 目标封装，
# Linux 用 INTERFACE 目标封装裸文件名链接 + RPATH（厂商 .so 无 SONAME，ADR 0081 决策 4）
# 输出到构建目录根（DZ_OUTPUT_DIR），运行时 CTP DLL/SO 在同目录
# 唯一例外：openctp TTS 变体 dztd_ctp_tts 住 <output>/dztd_ctp_tts/ 子目录（ADR 0081 决策 5）
# ============================================================

# 事件释放 switch 编译期穷尽检查 (#1296 / ADR 0097 Amend): MSVC 的 C4062 (无 default 时
# 漏枚举成员) 默认关闭, 以 /w44062 按其默认 level 4 启用 (Release 的 /WX 使其致命,
# Debug 仍仅告警), 新增事件枚举成员漏改 MdEvent::delete_data / TdEvent::delete_data 时
# 编译失败; GCC/Clang 由既有 -Wall 中的 -Wswitch 覆盖. 两处 delete_data 的 switch 不得
# 加回 default.
if(MSVC)
    add_compile_options(/w44062)
endif()

# 平台相关 CTP 目录
if(WIN32)
    set(CTP_DIR ${CMAKE_SOURCE_DIR}/third_party/ctp/windows)
    set(CTP_MD_LIB ${CTP_DIR}/thostmduserapi_se.lib)
    set(CTP_MD_DLL ${CTP_DIR}/thostmduserapi_se.dll)
else()
    set(CTP_DIR ${CMAKE_SOURCE_DIR}/third_party/ctp/linux)
    set(CTP_MD_SO ${CTP_DIR}/thostmduserapi_se.so)
endif()

# 封装目标：CTP 行情 API（thostmduserapi_se）
if(WIN32)
    # Windows: SHARED IMPORTED 提供 import lib + DLL 位置
    add_library(dzmd_ctp_api SHARED IMPORTED)
    set_target_properties(dzmd_ctp_api PROPERTIES
        IMPORTED_LOCATION "${CTP_MD_DLL}"
        IMPORTED_IMPLIB "${CTP_MD_LIB}"
    )
    target_include_directories(dzmd_ctp_api INTERFACE ${CTP_DIR})
else()
    # Linux: 厂商 .so 无 SONAME（ADR 0081 决策 4）。IMPORTED_NO_SONAME 会把库名翻成
    # `-l<名>`，而厂商库无 `lib` 前缀 → `cannot find -lthostmduserapi_se`；IMPORTED_SONAME
    # 实测仍把绝对路径写进 DT_NEEDED，令 $ORIGIN 形同虚设。可行形态是 INTERFACE 目标：
    # 提供 include/链接目录 + `-l:<裸文件名>`，链接器在 NEEDED 里只记裸文件名。
    add_library(dzmd_ctp_api INTERFACE)
    # 厂商头文件里的内联虚函数带未使用参数（-Wunused-parameter）。原先 IMPORTED 目标的
    # include 目录默认按 SYSTEM 处理、告警被抑制；改成非 IMPORTED 的 INTERFACE 目标后
    # 默认不再是 SYSTEM，Release 的 -Werror 会把厂商头告警升级为编译失败，故显式声明 SYSTEM。
    target_include_directories(dzmd_ctp_api SYSTEM INTERFACE ${CTP_DIR})
    target_link_directories(dzmd_ctp_api INTERFACE ${CTP_DIR})
    target_link_libraries(dzmd_ctp_api INTERFACE "-l:thostmduserapi_se.so")
    # RPATH 而非 RUNPATH：LD_LIBRARY_PATH 会覆盖 RUNPATH、不覆盖 RPATH（ADR 0081
    # 决策 4）。cmake 默认用新 dtags，显式关掉才产出 DT_RPATH。
    target_link_options(dzmd_ctp_api INTERFACE "LINKER:--disable-new-dtags")
endif()

# 封装目标：CTP 交易 API (thosttraderapi_se)
if(WIN32)
    set(CTP_TD_LIB ${CTP_DIR}/thosttraderapi_se.lib)
    set(CTP_TD_DLL ${CTP_DIR}/thosttraderapi_se.dll)
else()
    set(CTP_TD_SO ${CTP_DIR}/thosttraderapi_se.so)
endif()

# 厂商头目录目标：只提供官方 CTP 头（SYSTEM，理由见 dzmd_ctp_api 注释），不链接任何运行库。
# 把「头文件编译契约」与「真实运行库」拆开（#906 / ADR 0085 决策 1）：只用到 CTP 结构体
# 定义的目标，以及测试用假 CTP 库都只链它；真实运行库目标 dztd_ctp_api 在其上叠加 .so/.lib。
add_library(dztd_ctp_headers INTERFACE)
target_include_directories(dztd_ctp_headers SYSTEM INTERFACE ${CTP_DIR})

if(WIN32)
    add_library(dztd_ctp_api SHARED IMPORTED)
    set_target_properties(dztd_ctp_api PROPERTIES
        IMPORTED_LOCATION "${CTP_TD_DLL}"
        IMPORTED_IMPLIB "${CTP_TD_LIB}"
    )
    target_link_libraries(dztd_ctp_api INTERFACE dztd_ctp_headers)
else()
    # Linux 形态与 dzmd_ctp_api 相同（裸文件名 NEEDED + RPATH），理由见上方注释与 ADR 0081 决策 4。
    add_library(dztd_ctp_api INTERFACE)
    # 头目录经 dztd_ctp_headers 传播（SYSTEM 语义保持，语义同 dzmd_ctp_api）。
    target_link_libraries(dztd_ctp_api INTERFACE dztd_ctp_headers)
    target_link_directories(dztd_ctp_api INTERFACE ${CTP_DIR})
    target_link_libraries(dztd_ctp_api INTERFACE "-l:thosttraderapi_se.so")
    target_link_options(dztd_ctp_api INTERFACE "LINKER:--disable-new-dtags")
endif()

# ============================================================
# 假 CTP 库（测试专用静态库，ADR 0085 决策 1 / #906）
# 以真实厂商头为编译契约，实现 CThostFtdcTraderApi 全部 140 个纯虚方法与静态
# CreateFtdcTraderApi / GetApiVersion；只在测试目标里链接以替代真实 thosttraderapi_se。
# 不 install、不进生产部署包。只链 dztd_ctp_headers（不链真实库）；同一目标混链真实库
# 与假 CTP 库由 scripts/check_ctp_link_split.py 在 preflight 机械检查。
# 生成 stub：python3 scripts/gen_fake_ctp_stubs.py（生成结果已入库）。
# ============================================================
add_library(dztd_ctp_fake STATIC
    tests/fake_ctp/fake_ctp_backend.cpp
    tests/fake_ctp/fake_trader_api.cpp
    tests/fake_ctp/fake_trader_api_stubs.cpp
)
target_link_libraries(dztd_ctp_fake PUBLIC dztd_ctp_headers)

# ============================================================
# 假 CTP MD 库（测试专用静态库，ADR 0085 Amend (#1117) / #1129）
# 以真实厂商头 ThostFtdcMdApi.h 为编译契约，实现 CThostFtdcMdApi 全部纯虚方法（手写
# + 脚本生成，计数以 `python3 scripts/gen_fake_ctp_stubs.py --check` 输出为准）与静态
# CreateFtdcMdApi / GetApiVersion；只在 md 测试目标里链接以替代真实 thostmduserapi_se。
# 不 install、不进生产部署包。只链 dztd_ctp_headers（不链真实库）；同一目标混链真实库与
# 假 MD 库由 scripts/check_ctp_link_split.py 在 preflight 机械检查。生成 stub：
# python3 scripts/gen_fake_ctp_stubs.py（生成结果已入库）。
# ============================================================
add_library(dzmd_ctp_fake STATIC
    tests/fake_ctp/fake_md_backend.cpp
    tests/fake_ctp/fake_md_api.cpp
    tests/fake_ctp/fake_md_api_stubs.cpp
)
target_link_libraries(dzmd_ctp_fake PUBLIC dztd_ctp_headers)

# ============================================================
# openctp TTS 柜台（third_party/openctp/tts/<plat>/，版本 6.7.11）
# 只有交易侧（openctp 不提供行情库），与官方 CTP 交易 API 同形封装；供 dztd_ctp_tts
# 使用——与 dztd_ctp 同一套 apps/ctp/td/ 源码，各自链接自己的柜台库（ADR 0081 决策 1/6）。
# ============================================================
if(WIN32)
    set(OCTP_DIR ${CMAKE_SOURCE_DIR}/third_party/openctp/tts/windows)
    set(OCTP_TD_LIB ${OCTP_DIR}/thosttraderapi_se.lib)
    set(OCTP_TD_DLL ${OCTP_DIR}/thosttraderapi_se.dll)
else()
    set(OCTP_DIR ${CMAKE_SOURCE_DIR}/third_party/openctp/tts/linux)
    set(OCTP_TD_SO ${OCTP_DIR}/thosttraderapi_se.so)
endif()

# 封装目标：openctp TTS 交易 API（thosttraderapi_se）
if(WIN32)
    add_library(dztd_ctp_tts_api SHARED IMPORTED)
    set_target_properties(dztd_ctp_tts_api PROPERTIES
        IMPORTED_LOCATION "${OCTP_TD_DLL}"
        IMPORTED_IMPLIB "${OCTP_TD_LIB}"
    )
    target_include_directories(dztd_ctp_tts_api INTERFACE ${OCTP_DIR})
else()
    # Linux 形态与 dztd_ctp_api 相同（裸文件名 NEEDED + RPATH，ADR 0081 决策 4）。
    # SYSTEM 不可漏：openctp 头与官方头同型（内联虚函数带未使用参数），非 SYSTEM 的
    # INTERFACE 目标会让 Release 的 -Werror 把厂商头告警升级为编译失败。
    add_library(dztd_ctp_tts_api INTERFACE)
    target_include_directories(dztd_ctp_tts_api SYSTEM INTERFACE ${OCTP_DIR})
    target_link_directories(dztd_ctp_tts_api INTERFACE ${OCTP_DIR})
    target_link_libraries(dztd_ctp_tts_api INTERFACE "-l:thosttraderapi_se.so")
    target_link_options(dztd_ctp_tts_api INTERFACE "LINKER:--disable-new-dtags")
endif()

# ============================================================
# dzmd_ctp: 行情网关可执行文件
# 输出到构建目录根（DZ_OUTPUT_DIR），与主进程同目录
# ============================================================
add_executable(dzmd_ctp
    md/md_main.cpp
    md/md_api.cpp
    md/md_api_config.cpp
    md/md_api_subscribe.cpp
    md/md_api_ctp.cpp
    md/md_api_scheduled.cpp
    md/md_api_pure.cpp
    md/md_spi.cpp
    md/md_state.cpp
    common/trading_calendar.cpp
    common/gateway_identity.cpp
    common/gateway_process.cpp
)
target_include_directories(dzmd_ctp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(dzmd_ctp PRIVATE dzlog dzshm dzcore dzplatform_headers dzmd_ctp_api)
if(WIN32)
    target_compile_definitions(dzmd_ctp PRIVATE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0602)
endif()

set_target_properties(dzmd_ctp PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${DZ_OUTPUT_DIR}
)
# Linux: rpath $ORIGIN，运行时加载同目录的 .so
if(UNIX)
    set_target_properties(dzmd_ctp PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
    )
endif()
install(TARGETS dzmd_ctp RUNTIME DESTINATION ${DZ_INSTALL_DIR})

# 构建后拷贝 CTP DLL/SO 到输出目录（运行时依赖）
if(WIN32)
    add_custom_command(TARGET dzmd_ctp POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CTP_MD_DLL}" "${DZ_OUTPUT_DIR}"
        COMMENT "Copying CTP MD DLL to output directory")
    install(FILES ${CTP_MD_DLL} DESTINATION ${DZ_INSTALL_DIR})
else()
    add_custom_command(TARGET dzmd_ctp POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CTP_MD_SO}" "${DZ_OUTPUT_DIR}"
        COMMENT "Copying CTP MD SO to output directory")
    install(FILES ${CTP_MD_SO} DESTINATION ${DZ_INSTALL_DIR})
endif()

# ============================================================
# dztd_ctp: 交易网关可执行文件（官方 CTP 6.7.13）
# ============================================================
# 源清单提到变量：dztd_ctp 与 dztd_ctp_tts 同源（ADR 0081 决策 1），只维护一份。
set(DZTD_CTP_SOURCES
    td/td_main.cpp
    td/td_state.cpp
    td/td_config.cpp
    td/td_api.cpp
    td/td_api_config.cpp
    td/td_api_scheduled.cpp
    td/td_api_pure.cpp
    td/td_persist_writer.cpp
    td/td_persist_rows.cpp
    td/td_position.cpp
    td/td_ctp_mapping.cpp
    td/td_order_plan.cpp
    td/td_trading_rules.cpp
    td/td_config_commit.cpp
    td/td_risk_gate.cpp
    td/td_compliance_stats.cpp
    td/td_account_session_pure.cpp
    td/td_account_session.cpp
    td/td_fund_operations.cpp
    td/td_persist_coordinator.cpp
    td/td_position_book.cpp
    td/td_query_channel.cpp
    td/td_login_flow.cpp
    td/td_order_manager.cpp
    td/td_spi.cpp
    td/td_report_filter.cpp
    td/td_day_load.cpp
    td/td_login_finalize.cpp
    td/td_query_pacer.cpp
    td/td_query_lane.cpp
    common/trading_calendar.cpp
    common/gateway_identity.cpp
    common/gateway_process.cpp
)
add_executable(dztd_ctp ${DZTD_CTP_SOURCES})
target_include_directories(dztd_ctp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# dzmarketstore：#646 起合约字典的记录类型/写端契约/表声明归行情存储层（行情写入者与
# td_ctp_mapping 的 to_instrument_record 都用它）。
target_link_libraries(dztd_ctp PRIVATE dzlog dzshm dzcore dztdstore dzmarketstore
    dzplatform_headers dztd_ctp_api)
if(WIN32)
    target_compile_definitions(dztd_ctp PRIVATE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0602)
endif()
set_target_properties(dztd_ctp PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${DZ_OUTPUT_DIR}
)
if(UNIX)
    set_target_properties(dztd_ctp PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
    )
endif()
install(TARGETS dztd_ctp RUNTIME DESTINATION ${DZ_INSTALL_DIR})

# 构建后拷贝 CTP TD DLL/SO 到输出目录
if(WIN32)
    add_custom_command(TARGET dztd_ctp POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CTP_TD_DLL}" "${DZ_OUTPUT_DIR}"
        COMMENT "Copying CTP TD DLL to output directory")
    install(FILES ${CTP_TD_DLL} DESTINATION ${DZ_INSTALL_DIR})
else()
    add_custom_command(TARGET dztd_ctp POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CTP_TD_SO}" "${DZ_OUTPUT_DIR}"
        COMMENT "Copying CTP TD SO to output directory")
    install(FILES ${CTP_TD_SO} DESTINATION ${DZ_INSTALL_DIR})
endif()

# ============================================================
# dztd_ctp_tts: openctp TTS 兼容柜台交易网关（ADR 0081）
# 与 dztd_ctp 同源，只换柜台库/头文件目录。产物住**子目录**（部署布局「一进程一目录」，
# ADR 0081 决策 5）：根目录那份 thosttraderapi_se.so 是官方 6.7.13，同名不同源，绝不能
# 与它共用目录，否则互相覆盖。
# ============================================================
add_executable(dztd_ctp_tts ${DZTD_CTP_SOURCES})
target_include_directories(dztd_ctp_tts PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(dztd_ctp_tts PRIVATE dzlog dzshm dzcore dztdstore dzmarketstore
    dzplatform_headers dztd_ctp_tts_api)
if(WIN32)
    target_compile_definitions(dztd_ctp_tts PRIVATE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0602)
endif()
set_target_properties(dztd_ctp_tts PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${DZ_OUTPUT_DIR}/dztd_ctp_tts
)
if(UNIX)
    set_target_properties(dztd_ctp_tts PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
    )
endif()
install(TARGETS dztd_ctp_tts RUNTIME DESTINATION ${DZ_INSTALL_DIR}/dztd_ctp_tts)

# 构建后拷贝 openctp 柜台库到子目录（运行时依赖，exe 与它同目录，$ORIGIN 命中）
if(WIN32)
    add_custom_command(TARGET dztd_ctp_tts POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${OCTP_TD_DLL}" "${DZ_OUTPUT_DIR}/dztd_ctp_tts"
        COMMENT "Copying openctp TTS TD DLL to output directory")
    install(FILES ${OCTP_TD_DLL} DESTINATION ${DZ_INSTALL_DIR}/dztd_ctp_tts)
else()
    add_custom_command(TARGET dztd_ctp_tts POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${OCTP_TD_SO}" "${DZ_OUTPUT_DIR}/dztd_ctp_tts"
        COMMENT "Copying openctp TTS TD SO to output directory")
    install(FILES ${OCTP_TD_SO} DESTINATION ${DZ_INSTALL_DIR}/dztd_ctp_tts)
endif()

# ============================================================
# 单元测试: md 和 td 分离 glob, 避免编译冲突
# ============================================================
# md 测试 (dzmd_ctp_<testname>): 纯逻辑测试只编译 md_state/md_api_pure；
# gateway 场景测试（#1129）追加生产 md 源并链假 MD 库（不链真实 CTP 库）
file(GLOB MD_CTP_TESTS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/md_*_test.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/auto_sched_test.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/frame_types_test.cpp"
)
foreach(testfile ${MD_CTP_TESTS})
    get_filename_component(testname ${testfile} NAME_WE)
    dz_add_test(dzmd_ctp_${testname}
        SOURCES
            ${testfile}
            tests/test_main.cpp
            md/md_state.cpp
            md/md_api_pure.cpp
            common/trading_calendar.cpp
        LABELS fast)
    target_include_directories(dzmd_ctp_${testname} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(dzmd_ctp_${testname} PRIVATE
        dzcore dzplatform_headers dztest_support GTest::gtest
        spdlog::spdlog magic_enum::magic_enum nlohmann_json::nlohmann_json
    )
    # 测试用指定初始化器只填部分字段，豁免 -Wmissing-field-initializers
    # 该警告选项仅 GCC/Clang 支持，MSVC 不识别需跳过
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(dzmd_ctp_${testname} PRIVATE -Wno-missing-field-initializers)
    endif()
    if(WIN32)
        target_compile_definitions(dzmd_ctp_${testname} PRIVATE
            _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0602)
    endif()
    # 登录链 / 订阅 / 生命周期场景目标走真实 MdApi / MdSpi 源码（排除 md_main.cpp）。
    if(testname STREQUAL "md_login_chain_test" OR
       testname STREQUAL "md_subscription_test" OR
       testname STREQUAL "md_gateway_lifecycle_test")
        target_sources(dzmd_ctp_${testname} PRIVATE
            md/md_api.cpp
            md/md_api_config.cpp
            md/md_api_subscribe.cpp
            md/md_api_ctp.cpp
            md/md_api_scheduled.cpp
            md/md_spi.cpp)
    endif()
endforeach()

# ============================================================
# md 测试目标的 CTP 链接面（按字面目标名显式声明，#1129 / ADR 0085 Amend）
# - 既有 md 纯逻辑测试（md_api_pure_test / md_state_test 等）不链任何 CTP 运行库（保持现状）；
# - 假 MD 库自检与三个 gateway 场景目标 → 假 MD 库 dzmd_ctp_fake（不链真实库）；
# - 生产目标链接不变（dzmd_ctp 仍链 dzmd_ctp_api 即 thostmduserapi_se）。
# 同一目标同时链真实 MD 库与假 MD 库会被 scripts/check_ctp_link_split.py 在 preflight 拦下。
# ============================================================
target_link_libraries(dzmd_ctp_md_fake_ctp_lib_test PRIVATE dzmd_ctp_fake)
target_link_libraries(dzmd_ctp_md_login_chain_test PRIVATE
    dzshm dzshm_test_support dzmd_ctp_fake)
target_link_libraries(dzmd_ctp_md_subscription_test PRIVATE
    dzshm dzshm_test_support dzmd_ctp_fake)
target_link_libraries(dzmd_ctp_md_gateway_lifecycle_test PRIVATE
    dzshm dzshm_test_support dzmd_ctp_fake)
# md_events_test (#1293): 只依赖事件头、common/dzshm 头与 CTP 厂商头 (md_events.h include
# ThostFtdcUserApiStruct.h, common/event_queue.h include named_semaphore.h),
# 不链 CTP 运行库/假 CTP 库, 不依赖生产 MdApi 源码.
target_link_libraries(dzmd_ctp_md_events_test PRIVATE dztd_ctp_headers dzshm)

# td 测试 (dztd_ctp_<testname>): 编译 td 源文件, 不依赖 CTP 库
# td_state/td_config/td_api_pure 是纯逻辑, 无 CTP 依赖
file(GLOB TD_CTP_TESTS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/td_*_test.cpp"
)
foreach(testfile ${TD_CTP_TESTS})
    get_filename_component(testname ${testfile} NAME_WE)
    # 八个 AccountSession 测试目标（td_cancel_order_test #906 / td_place_order_validation_test
    # #907 / td_position_lifecycle_test #908 / td_login_chain_test #909 /
    # td_query_channel_test #909 / td_order_report_test #910 /
    # td_session_lifecycle_test #910 / td_bank_balance_test #934）与 #911 新增的装配/L3 专项目标
    # （td_api_assembly_test / td_l3_concurrency_test）均已改链假 CTP 库（ADR 0085）：
    # 导入表不含 thosttraderapi_se.dll，Windows 上不再需要在测试发现之前把真实 CTP DLL
    # 拷到 exe 旁边（否则 gtest_discover_tests 会报 STATUS_DLL_NOT_FOUND 0xc0000135）。
    dz_add_test(dztd_ctp_${testname}
        SOURCES
            ${testfile}
            tests/test_main.cpp
            td/td_state.cpp
            td/td_config.cpp
            td/td_api_pure.cpp
            td/td_trading_rules.cpp
            td/td_compliance_stats.cpp
            common/trading_calendar.cpp
        LABELS fast
    )
    target_include_directories(dztd_ctp_${testname} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(dztd_ctp_${testname} PRIVATE
        dzcore dztest_support GTest::gtest
        spdlog::spdlog magic_enum::magic_enum nlohmann_json::nlohmann_json
        # td_config.h include <dztrader/platform/ctp_md_config.h> (复用 BrokerEntry 等类型)
        dzplatform_headers
    )
    # CTP 头/库链接统一放在 foreach 之后按**字面目标名**显式声明：#906 起把
    # 「只用厂商头」（dztd_ctp_headers）、「真实运行库」（dztd_ctp_api）与
    # 「假 CTP 库」（dztd_ctp_fake）分开，同时让 scripts/check_ctp_link_split.py
    # 能静态解析每个目标的实际链接面。
    # td_events_test 还需要 dzshm 头 (event_queue.h include dztrader/shm/named_semaphore.h)
    if(testname STREQUAL "td_events_test")
        target_link_libraries(dztd_ctp_${testname} PRIVATE dzshm)
    endif()
    # 测试用指定初始化器只填部分字段，豁免 -Wmissing-field-initializers
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(dztd_ctp_${testname} PRIVATE -Wno-missing-field-initializers)
    endif()
    if(WIN32)
        target_compile_definitions(dztd_ctp_${testname} PRIVATE
            _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0602)
    endif()
    # td_persist_writer_test 需要 td_persist_writer.cpp + td_persist_rows.cpp + dztdstore
    # + dzmarketstore（#643：行情写入者用例要用 master 的建库门面造出 market.db 夹具）
    if(testname STREQUAL "td_persist_writer_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_persist_writer.cpp td/td_persist_rows.cpp)
        target_link_libraries(dztd_ctp_${testname} PRIVATE dztdstore dzmarketstore)
    endif()
    # td_position_test / td_position_holding_test / td_exchange_parse_test 需要
    # td_position.cpp (纯逻辑, 不需要 SDK DB 层)；后者钉 #623 的 parse_exchange_id 行为等价
    if(testname STREQUAL "td_position_test" OR testname STREQUAL "td_position_holding_test" OR
       testname STREQUAL "td_exchange_parse_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_position.cpp)
    endif()
    # td_ctp_mapping_test 需要 td_ctp_mapping.cpp (to_instrument_record 返回行情库记录)
    # + td_position.cpp (#578: to_instrument_brief 的交易所白名单复用 parse_exchange_id)
    # 仅依赖 CTP 头 struct 定义, 不链接 .lib; 记录类型与写端契约归行情存储层 (#646)
    if(testname STREQUAL "td_ctp_mapping_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_ctp_mapping.cpp td/td_position.cpp)
        target_link_libraries(dztd_ctp_${testname} PRIVATE dztdstore dzmarketstore)
    endif()
    # td_config_commit_test 需要 td_config_commit.cpp（配置原子提交时序: 拍平必须在保存
    # 成功之后，#579 / ADR 0068 决策 4/12）
    if(testname STREQUAL "td_config_commit_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_config_commit.cpp)
    endif()
    # td_trading_rules_test 需要 td_order_plan.cpp（断言出厂默认顺序表能通过规划层的顺序表
    # 校验）+ td_position.cpp（#580 起规划层读 `PositionHolding` 的可用今昨量，含 `side()`
    # 的越界链接符号）；td_trading_rules.cpp 已在上面所有测试的公共源里。
    if(testname STREQUAL "td_trading_rules_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_order_plan.cpp td/td_position.cpp)
    endif()
    # td_order_plan_test 需要 td_order_plan.cpp (拆单规划纯函数, #576) + td_ctp_mapping.cpp
    # (断言 leg 的开平经映射层产出预期的 CombOffsetFlag)。与 mapping 测试同型: 只用 CTP 头
    # struct 定义、不调 API; tdstore 记录需链 dztdstore。td_position.cpp 供 #578 起
    # td_ctp_mapping.cpp 的 parse_exchange_id 依赖。
    if(testname STREQUAL "td_order_plan_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_order_plan.cpp td/td_ctp_mapping.cpp
            td/td_position.cpp)
        target_link_libraries(dztd_ctp_${testname} PRIVATE dztdstore dzmarketstore)
    endif()
    # td_risk_gate_test 需要 td_risk_gate.cpp (纯逻辑, 不依赖 CTP)
    if(testname STREQUAL "td_risk_gate_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_risk_gate.cpp)
    endif()
    # td_account_session_pure_test 需要 td_account_session_pure.cpp (OrderRefMap + sync_order_ref 纯逻辑)
    if(testname STREQUAL "td_account_session_pure_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_account_session_pure.cpp)
    endif()
    # td_report_filter_test 需要 td_report_filter.cpp (OrderRecord/TradeRecord 组合 dztrader::OrderReport)
    # + td_account_session_pure.cpp（#581 起 leg 去重键复用 `normalize_order_ref`，与 OrderRefMap
    # 共享同一实现——两份实现必然漂移，本票收敛动作的一部分）
    if(testname STREQUAL "td_report_filter_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_report_filter.cpp
            td/td_account_session_pure.cpp)
    endif()
    # td_day_load_test 需要 td_day_load.cpp + dztdstore (schema migration, 独立只读连接)
    # + td_account_session_pure.cpp (#553: rebuild_order_mappings 重建 OrderRefMap/CancelContext)
    # + td_persist_writer.cpp / td_persist_rows.cpp (#583: `orders.ext.legs` 写读闭环用例 ——
    #   生产写端落数组、登录日装载读回，两边共用键常量，断开任一端都不能被纯 JSON 断言发现)
    if(testname STREQUAL "td_day_load_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_day_load.cpp
            td/td_account_session_pure.cpp
            td/td_persist_writer.cpp td/td_persist_rows.cpp)
        target_link_libraries(dztd_ctp_${testname} PRIVATE dztdstore dzmarketstore)
    endif()
    # td_login_finalize_test 需要 td_login_finalize.cpp (登录收尾状态机纯逻辑, 无 CTP 依赖)
    if(testname STREQUAL "td_login_finalize_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_login_finalize.cpp)
    endif()
    # td_query_pacer_test / td_query_lane_test: 查询通道纯逻辑（ADR 0055）
    if(testname STREQUAL "td_query_pacer_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_query_pacer.cpp)
    endif()
    if(testname STREQUAL "td_query_lane_test")
        target_sources(dztd_ctp_${testname} PRIVATE td/td_query_pacer.cpp td/td_query_lane.cpp)
    endif()
    # td_data_sync_integration_test 需要 td_persist_writer.cpp + td_persist_rows.cpp
    # + td_report_filter.cpp + td_day_load.cpp (进程内组装: PersistWriter 真线程 + ReportFilter
    # + TdIngestGate) + 链 dztdstore
    # TdIngestGate 由 dztrading 库提供（SDK 与 dzweb 共用的纯逻辑组件）。
    # td_account_session_pure.cpp: td_day_load.cpp 的 rebuild_order_mappings (#553) 调 OrderRefMap.
    if(testname STREQUAL "td_data_sync_integration_test")
        target_sources(dztd_ctp_${testname} PRIVATE
            td/td_persist_writer.cpp td/td_persist_rows.cpp td/td_report_filter.cpp
            td/td_day_load.cpp td/td_account_session_pure.cpp)
        target_link_libraries(dztd_ctp_${testname} PRIVATE dztdstore dzmarketstore dztrading)
    endif()
    # td_position_lifecycle_test / td_place_order_validation_test 需要**真实的 AccountSession**：
    # 持仓快照生命周期的决策点在 on_rsp_qry_investor_position → apply_position_query 里，
    # 只链 Writer 的目标测不到。这两个目标不连柜台（不调 open()）；生命周期目标（#908）
    # 经 TestHarness 构造工厂注入假 CTP 库并由测试后端记录构造出的握手/查询请求。
    # td_cancel_order_test 同理：撤单请求构造与登录日装载重建的判据都在 AccountSession 内
    # （#553）；#906 起该目标经构造工厂注入假 CTP 库并由测试后端记录真正构造出的请求，
    # 常规用例不调 open()，仅工厂缝用例验证 open() 经工厂创建 API（假 API 路径，不连柜台）。
    # td_place_order_validation_test（#907）同 #906 撤单目标：经构造工厂注入假 CTP 库并由
    # TestHarness 记录真正构造出的报单录入 / 查询请求，常规用例不调 open()。
    # td_login_chain_test / td_query_channel_test（#909）是登录链与查询通道的协议场景用例
    # （测试后端默认 happy path / 故障注入 / 显式脚本 + 测试端泵/虚拟时钟驱动），同样需要
    # 真实 AccountSession 与假 CTP 库。td_order_report_test / td_session_lifecycle_test
    # （#910）是报单回报与会话生命周期的协议场景用例，同一套装配与后端脚本/故障注入。
    if(testname STREQUAL "td_position_lifecycle_test" OR
       testname STREQUAL "td_place_order_validation_test" OR
       testname STREQUAL "td_cancel_order_test" OR
       testname STREQUAL "td_login_chain_test" OR
       testname STREQUAL "td_query_channel_test" OR
       testname STREQUAL "td_order_report_test" OR
       testname STREQUAL "td_session_lifecycle_test" OR
       testname STREQUAL "td_bank_balance_test")
        target_sources(dztd_ctp_${testname} PRIVATE
            td/td_account_session.cpp td/td_account_session_pure.cpp td/td_spi.cpp
            td/td_fund_operations.cpp td/td_persist_coordinator.cpp td/td_position_book.cpp
            td/td_query_channel.cpp td/td_login_flow.cpp td/td_order_manager.cpp
            td/td_ctp_mapping.cpp td/td_order_plan.cpp
            td/td_risk_gate.cpp td/td_compliance_stats.cpp
            td/td_position.cpp td/td_persist_writer.cpp td/td_persist_rows.cpp
            td/td_report_filter.cpp td/td_day_load.cpp td/td_login_finalize.cpp
            td/td_query_pacer.cpp td/td_query_lane.cpp)
    endif()
    # td_api_assembly_test / td_l3_concurrency_test（#911）走生产 `TdApi` 编排与真实事件通道
    # 帧（TdSpi → 事件队列 → TdApi 公开边界）：与 `dztd_ctp` 同源编译完整编排/持久化/会话
    # 实现（去掉 td_main.cpp 与上面基础源已含的 td_state/td_config/td_api_pure/
    # td_trading_rules/td_compliance_stats/trading_calendar）。不引入任何 TdApi 测试专用方法。
    if(testname STREQUAL "td_api_assembly_test" OR
       testname STREQUAL "td_l3_concurrency_test")
        target_sources(dztd_ctp_${testname} PRIVATE
            td/td_api.cpp td/td_api_config.cpp td/td_api_scheduled.cpp
            td/td_persist_writer.cpp td/td_persist_rows.cpp td/td_position.cpp
            td/td_ctp_mapping.cpp td/td_order_plan.cpp td/td_config_commit.cpp
            td/td_risk_gate.cpp td/td_account_session_pure.cpp td/td_account_session.cpp
            td/td_fund_operations.cpp td/td_persist_coordinator.cpp td/td_position_book.cpp
            td/td_query_channel.cpp td/td_login_flow.cpp td/td_order_manager.cpp
            td/td_spi.cpp td/td_report_filter.cpp td/td_day_load.cpp
            td/td_login_finalize.cpp td/td_query_pacer.cpp td/td_query_lane.cpp)
    endif()
endforeach()

# ============================================================
# td 测试目标的 CTP 链接面（按字面目标名显式声明，#906 / ADR 0085）
# - 只用到厂商头结构体定义的目标 → dztd_ctp_headers（不链任何运行库）；
# - 撤单（#906 首个试点）、报单校验（#907）、生命周期（#908）、登录链与查询通道新场景
#   （#909）、报单回报与会话生命周期新场景（#910）、银行余额查询（#934）这八个 AccountSession
#   测试目标，以及 TdApi 装配/L3 专项（#911）两个目标 → 假 CTP 库 dztd_ctp_fake（不链真实库）；
# - 生产目标链接不变（dzmd_ctp / dztd_ctp / dztd_ctp_tts / dz_live_cli 各自声明）。
# 同一目标同时链真实 CTP 库与假 CTP 库会被 scripts/check_ctp_link_split.py 在 preflight 拦下。
# ============================================================
target_link_libraries(dztd_ctp_td_events_test PRIVATE dztd_ctp_headers)
target_link_libraries(dztd_ctp_td_struct_test PRIVATE dztd_ctp_headers)
target_link_libraries(dztd_ctp_td_ctp_mapping_test PRIVATE dztd_ctp_headers)
target_link_libraries(dztd_ctp_td_order_plan_test PRIVATE dztd_ctp_headers)
target_link_libraries(dztd_ctp_td_fake_ctp_lib_test PRIVATE dztd_ctp_fake)
# dzmarketstore：夹具用 master 的建库门面造 market.db（#643 起会话持两个写入者）
target_link_libraries(dztd_ctp_td_position_lifecycle_test PRIVATE
    dztdstore dzmarketstore dzshm dzshm_test_support dztd_ctp_fake)
target_link_libraries(dztd_ctp_td_place_order_validation_test PRIVATE
    dztdstore dzmarketstore dzshm dzshm_test_support dztd_ctp_fake)
target_link_libraries(dztd_ctp_td_cancel_order_test PRIVATE
    dztdstore dzmarketstore dzshm dzshm_test_support dztd_ctp_fake)
target_link_libraries(dztd_ctp_td_login_chain_test PRIVATE
    dztdstore dzmarketstore dzshm dzshm_test_support dztd_ctp_fake)
target_link_libraries(dztd_ctp_td_query_channel_test PRIVATE
    dztdstore dzmarketstore dzshm dzshm_test_support dztd_ctp_fake)
target_link_libraries(dztd_ctp_td_order_report_test PRIVATE
    dztdstore dzmarketstore dzshm dzshm_test_support dztd_ctp_fake)
target_link_libraries(dztd_ctp_td_session_lifecycle_test PRIVATE
    dztdstore dzmarketstore dzshm dzshm_test_support dztd_ctp_fake)
target_link_libraries(dztd_ctp_td_bank_balance_test PRIVATE
    dztdstore dzmarketstore dzshm dzshm_test_support dztd_ctp_fake)
# #911：真实 TdApi 编排（自身创建 PersistWriter/OrderIdMeta/事件通道 reader+writer）+
# 夹具的 SHM 帧读取/清理工具；只链假 CTP 库（生产 open() 经静态 CreateFtdcTraderApi 创建假 API）。
target_link_libraries(dztd_ctp_td_api_assembly_test PRIVATE
    dzshm dztdstore dzmarketstore dzshm_test_support dztd_ctp_fake)
target_link_libraries(dztd_ctp_td_l3_concurrency_test PRIVATE
    dzshm dztdstore dzmarketstore dzshm_test_support dztd_ctp_fake)

# ============================================================
# dz_live_cli: 实机验证用的帧注入工具（#561）
#
# **不是生产进程**，不进 install/。用途: 「td 网关 → 柜台」这一段真机验证时直接写
# 契约帧（与策略 SDK 同形），免去每张票现写一次性探针；另带一个行情子命令用于选
# 「不会立刻成交」的限价。详见 apps/ctp/tools/ 与 docs/agents/ticket-closeout.md §8。
# 单独 target 而非 install 产物: 它只该由验证者从 build 树手动取用。
# ============================================================
add_executable(dz_live_cli
    tools/dz_live_cli.cpp
    tools/live_frame_build.cpp
)
target_include_directories(dz_live_cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# 同时链交易 API 库（place/cancel 走 td 帧）与行情 API 库（quote 子命令用 CThostFtdcMdApi）
# 注：这里的「行情 API 库」是 CTP 第三方动态库，与数据库 `market.db`（行情库）无关——见 GLOSSARY「行情库」词条。
target_link_libraries(dz_live_cli PRIVATE
    dzcore dzshm dzplatform_headers dztd_ctp_api dzmd_ctp_api
    spdlog::spdlog nlohmann_json::nlohmann_json
)
if(WIN32)
    target_compile_definitions(dz_live_cli PRIVATE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0602)
endif()
set_target_properties(dz_live_cli PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${DZ_OUTPUT_DIR})
if(UNIX)
    set_target_properties(dz_live_cli PROPERTIES BUILD_RPATH "$ORIGIN")
endif()

# 帧构造单测: 纯函数, 不需要 SHM / CTP 运行环境
dz_add_test(dzctp_td_live_frame_build_test
    SOURCES
        tests/live_frame_build_test.cpp
        tests/test_main.cpp
    LABELS fast)
target_sources(dzctp_td_live_frame_build_test PRIVATE tools/live_frame_build.cpp)
target_include_directories(dzctp_td_live_frame_build_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# 只链实际用到的: 纯函数 + gtest + platform 头文件（策略保留标识常量）。不复制 glob
# 循环里的 spdlog/nlohmann/magic_enum，也不需要 -Wno-missing-field-initializers
# （本文件无指定初始化器）。
target_link_libraries(dzctp_td_live_frame_build_test PRIVATE dzcore dzplatform_headers GTest::gtest)

# 网关实例身份/命名校验纯函数单测（#1280）：无需 SHM / CTP / DZTRADER_HOME 环境。
dz_add_test(dzctp_gateway_identity_test
    SOURCES
        tests/gateway_identity_test.cpp
        tests/test_main.cpp
        common/gateway_identity.cpp
    LABELS fast)
target_include_directories(dzctp_gateway_identity_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(dzctp_gateway_identity_test PRIVATE dzcore dzprocess GTest::gtest)
