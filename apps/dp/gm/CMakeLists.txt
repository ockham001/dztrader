# ============================================================
# dzdp_gm —— 掘金量化数据提供商工具（#819；#820 补 commit / discard / gc）
#
# 产物住 <output>/dzdp_gm/ **子目录**：GM SDK 的伴生库 thostmduserapi_se.so / .dll 与
# 根目录第三方 CTP 库**同名不同源**（SHA-256 不同，见 third_party/gm/VENDORED.md），
# 必须一进程一目录，否则构建树与 install 树里互相覆盖（照 dztd_ctp_tts 先例）。
#
# GM 库运行时形态（third_party/gm/VENDORED.md「运行时形态」）：
#   - linux：libgm3-c.so 有 SONAME、NEEDED 只有系统库；伴生库 libnats.so /
#     libthostmd_wrap.so 由 SDK 在需要时按裸名 dlopen，libthostmd_wrap.so 又裸名依赖
#     libthostmduserapi_se.so → 4 个 .so 必须与 exe 同目录；
#   - windows：gmsdk.dll + 伴生 DLL 同样按裸名加载 → 随 exe 同目录。
# 本目标负责把它们拷进构建树并随 install 分发（不修改厂商二进制）。
# ============================================================

# ------------------------------------------------------------
# 平台相关 GM SDK 目录（third_party/gm/<plat>/，见 third_party/gm/VENDORED.md）
# ------------------------------------------------------------
if(WIN32)
    set(DZDP_GM_SDK_DIR ${CMAKE_SOURCE_DIR}/third_party/gm/windows/gmsdk)
    set(DZDP_GM_MAIN_DLL ${DZDP_GM_SDK_DIR}/lib/win64/gmsdk.dll)
    set(DZDP_GM_IMPLIB ${DZDP_GM_SDK_DIR}/lib/win64/gmsdk.lib)
    set(DZDP_GM_RUNTIME_LIBS
        ${DZDP_GM_MAIN_DLL}
        ${DZDP_GM_SDK_DIR}/lib/win64/nats.dll
        ${DZDP_GM_SDK_DIR}/lib/win64/thostmd_wrap.dll
        ${DZDP_GM_SDK_DIR}/lib/win64/thostmduserapi_se.dll)
else()
    set(DZDP_GM_SDK_DIR ${CMAKE_SOURCE_DIR}/third_party/gm/linux)
    set(DZDP_GM_MAIN_SO ${DZDP_GM_SDK_DIR}/lib/libgm3-c.so)
    set(DZDP_GM_RUNTIME_LIBS
        ${DZDP_GM_MAIN_SO}
        ${DZDP_GM_SDK_DIR}/lib/libnats.so
        ${DZDP_GM_SDK_DIR}/lib/libthostmd_wrap.so
        ${DZDP_GM_SDK_DIR}/lib/libthostmduserapi_se.so)
endif()

# ------------------------------------------------------------
# 封装目标：掘金 C++ SDK（gmapi.h / gmdef.h / error.h）
# ------------------------------------------------------------
if(WIN32)
    # Windows: SHARED IMPORTED 提供 import lib + DLL 位置；头文件按 SYSTEM 引入，
    # 抑制厂商头内部的告警（本仓 Release 常开 -Werror）。
    add_library(dzgm_sdk SHARED IMPORTED)
    set_target_properties(dzgm_sdk PROPERTIES
        IMPORTED_LOCATION "${DZDP_GM_MAIN_DLL}"
        IMPORTED_IMPLIB "${DZDP_GM_IMPLIB}"
    )
    target_include_directories(dzgm_sdk SYSTEM INTERFACE ${DZDP_GM_SDK_DIR}/include)
else()
    # Linux: libgm3-c.so **有 SONAME**（`readelf -d` 实测），因此直接链接文件即让
    # DT_NEEDED 记裸名 libgm3-c.so，`$ORIGIN` 可命中；无需 CTP 那套 `-l:<裸文件名>`。
    # 但必须 `--disable-new-dtags`：cmake 默认写 DT_RUNPATH，而 check_elf_dynamic 要求
    # DT_RPATH（LD_LIBRARY_PATH 会覆盖 RUNPATH、不覆盖 RPATH，ADR 0081 决策 4）。
    add_library(dzgm_sdk INTERFACE)
    target_include_directories(dzgm_sdk SYSTEM INTERFACE ${DZDP_GM_SDK_DIR}/include)
    target_link_libraries(dzgm_sdk INTERFACE "${DZDP_GM_MAIN_SO}")
    target_link_options(dzgm_sdk INTERFACE "LINKER:--disable-new-dtags")
endif()

# ------------------------------------------------------------
# dzdp_gm_core：无 GM SDK 依赖的逻辑（可单测）
#   fetch_options   参数解析 / 两个范围的显式建模 / request_json
#   provider_mapping 提供商字段 -> 暂存记录（虚拟合约识别、期权字段、日期）
#   staging_store   platform.db 批次头 / 暂存行的唯一读写实现
#   provider_error  GM 错误码 -> 契约批次失败分类 + 重试策略 + 退出码
#   batch_options   commit / discard / gc 的参数解析与 usage（#820）
#   commit_command  提交 / 预览编排：状态机 + 版本比对 + 单事务应用 + 收尾（#820）
#   discard_command 取消：只删暂存，合约表不动（#820）
#   gc_command      过期批次回收与 committing 核对（#820）
# ------------------------------------------------------------
add_library(dzdp_gm_core STATIC
    fetch_options.cpp
    provider_mapping.cpp
    staging_store.cpp
    provider_error.cpp
    batch_options.cpp
    commit_command.cpp
    discard_command.cpp
    gc_command.cpp)
target_include_directories(dzdp_gm_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(dzdp_gm_core PUBLIC
    dzmarketstore
    dzdbschema
    dzcore
    strategy_api_headers
    nlohmann_json::nlohmann_json)

# ------------------------------------------------------------
# dzdp_gm_provider：GM SDK 连接层 + fetch 编排（不进单测）
# ------------------------------------------------------------
add_library(dzdp_gm_provider STATIC
    gm_client.cpp
    fetch_command.cpp)
target_include_directories(dzdp_gm_provider PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(dzdp_gm_provider PUBLIC
    dzdp_gm_core
    dzgm_sdk
    dzplatform_headers
    dzmarketstore
    dzdbschema
    dzcore
    nlohmann_json::nlohmann_json)

# ------------------------------------------------------------
# 可执行目标：dzdp_gm
# ------------------------------------------------------------
add_executable(dzdp_gm main.cpp)
target_link_libraries(dzdp_gm PRIVATE dzdp_gm_provider)
if(WIN32)
    target_compile_definitions(dzdp_gm PRIVATE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0602)
endif()
set_target_properties(dzdp_gm PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${DZ_OUTPUT_DIR}/dzdp_gm
)
if(UNIX)
    # RPATH（非 RUNPATH）指向 exe 同目录，命中随包分发的 libgm3-c.so
    set_target_properties(dzdp_gm PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
    )
endif()
install(TARGETS dzdp_gm RUNTIME DESTINATION ${DZ_INSTALL_DIR}/dzdp_gm)

# 构建后把 4 个 GM 运行库拷到 exe 同目录；随 install 分发（部署包必须自带，
# 不依赖宿主机上的厂商 SDK 安装）
add_custom_command(TARGET dzdp_gm POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${DZDP_GM_RUNTIME_LIBS} "${DZ_OUTPUT_DIR}/dzdp_gm"
    COMMENT "Copying GM SDK runtime libraries to dzdp_gm output directory")
install(FILES ${DZDP_GM_RUNTIME_LIBS} DESTINATION ${DZ_INSTALL_DIR}/dzdp_gm)
