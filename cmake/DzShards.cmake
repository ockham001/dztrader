# ============================================================
# DzShards.cmake — Windows CI 并行分片的**唯一定义**（#597）
# ============================================================
#
# 为什么需要这个文件（不是风格偏好，是故障预防）：
#
# Windows job 的墙钟主要由「测试目标数」驱动而不是「改动规模」——248 次链接 + 233 次
# gtest 发现 + 4449 次测试进程启动，这些成本在 4 核 runner 上无法靠缓存消除，只能摊到
# 多台机器。分片是唯一免费的手段（公开仓标准 runner 免费不限量）。
#
# 但分片引入一个比慢更严重的风险：**漏掉一个目录 = 那些测试永不运行，而 CI 是绿的**。
# 所以本文件承担两件事：
#   1. 把「目录 → 片」的映射定义成唯一事实（不写在 ci.yml 里手抄——#289/#596 的教训：
#      两处定义必然漂移）；
#   2. 在 **configure 期**做完整性校验：每个被 `dz_add_test()` 登记过的目录必须
#      **恰好属于一片**，否则 `message(FATAL_ERROR)` 直接中断配置。
#
# 为什么用「dz_add_test 实际登记的目录」而不是扫构建树的 CTestTestfile.cmake：
#   - 扫描构建树依赖「已经 build 过」这个前提，configure 期可能还没有；
#   - `dz_add_test` 是测试目标的唯一构造入口（#227），它登记的集合就是权威集合；
#   - 扫目录会把「有 CTestTestfile 但没有测试目标」的目录也算进去。
#
# 与 scripts/check_ci_shards.py 的分工：
#   - 本文件：configure 期**硬失败**，拦住「加了测试目录但没更新分片」；
#   - 该脚本：preflight 的**离线确定性检查**，额外断言「父子目录同片」这类会造成
#     重复运行的形态（configure 期看不到 ctest 的 transclude 行为）。
# ============================================================

# 分片定义（唯一事实）。改这里即可调整分片，**不需要**动 ci.yml。
#
# 格式：每片 "显示名|目录1+目录2+..."
#   - 用 `+` 而非 `;` 分隔目录：CMake 的 list 本身就按 `;` 切分，用 `;` 会把一条
#     entry 拆成多个元素（实测：3 条 entry 被拆成 5 个）。
#   - 显示名进 GitHub matrix 的 job 名。本仓只 required `CI gate (required)`（#596 的
#     fan-in 设计），所以改显示名不会破坏 required check。
#   - 目录是相对仓库根的路径，需与 `dz_add_test()` 所在目录一致。
#
# 均衡依据（主仓实测 build 权重，2026-12-03）：
#   webui 30.9% / sysmon 18.7% / strategy_api 18.0% / ctp 16.4% / 其余合计 16%
#
# **不强行追平**：拆 webui 或 strategy_api 需要改目录结构，属另票。允许片间不均，
# 收益仍是大头（墙钟由最慢片决定：约 9.4min vs 现在 19min）。
#
# ⚠ 新增一个含测试的目录时，必须在这里给它分配一片 —— 否则 configure 直接失败。
#    这是有意设计的：静默漏掉 = 那些测试永远不跑。
set(DZ_CI_SHARDS
    "webui|apps/webui"
    "sysmon-api|apps/sysmon+libs/strategy_api"
    "ctp-master|apps/ctp+apps/master"
    "libs-rest|libs/core+libs/shm+libs/platform+libs/sysmonstore+libs/tdstore+libs/process+libs/log+strategies/demo+libs/trading"
    CACHE STRING
    "Windows CI shards for #597: semicolon-separated list of 'name|dir1+dir2' entries"
)

# dz_note_test_dir(<dir>) — 由 dz_add_test() 在每次登记测试目标时调用。
# 内部用；唯一调用点是 cmake/DzTest.cmake。
function(dz_note_test_dir dir)
    set(_dirs "${DZ_TEST_SOURCE_DIRS}")
    list(APPEND _dirs "${dir}")
    list(REMOVE_DUPLICATES _dirs)
    list(SORT _dirs)
    set(DZ_TEST_SOURCE_DIRS "${_dirs}" CACHE INTERNAL
        "source dirs that registered a test target (filled by dz_add_test)" FORCE)
endfunction()

# dz_note_test_target(<dir> <target>) — 由 dz_add_test() 调用，登记「目录 → 测试 target」。
# CI 分片把这些 target 传给 build.ps1 -Target（#597）。让 CMake 导出这个映射，避免
# PowerShell 侧解析 build.ninja / CTestTestfile.cmake（折行、转义、平台差异都不稳）。
function(dz_note_test_target dir target)
    set(_key "DZ_TARGETS_${dir}")
    set(_list "${${_key}}")
    list(APPEND _list "${target}")
    list(REMOVE_DUPLICATES _list)
    list(SORT _list)
    set(${_key} "${_list}" CACHE INTERNAL "test targets under ${dir}" FORCE)
    # 目录到 target 的全局索引（供 write_json 遍历）
    set(_alldirs "${DZ_TARGET_DIRS}")
    list(APPEND _alldirs "${dir}")
    list(REMOVE_DUPLICATES _alldirs)
    list(SORT _alldirs)
    set(DZ_TARGET_DIRS "${_alldirs}" CACHE INTERNAL "dirs that have test targets" FORCE)
endfunction()

# dz_shards_write_json(<out_path>) — 校验分片完整性并写出 shards.json。
# 在顶层 CMakeLists 的所有 add_subdirectory 之后调用一次。
function(dz_shards_write_json out_path)
    set(_all_dirs ${DZ_TEST_SOURCE_DIRS})
    list(SORT _all_dirs)

    set(_names "")
    set(_owners "")

    foreach(_entry IN LISTS DZ_CI_SHARDS)
        string(FIND "${_entry}" "|" _pipe)
        if(_pipe EQUAL -1)
            message(FATAL_ERROR
                "DZ_CI_SHARDS entry has no '|': '${_entry}' (expected \"name|dir1+dir2\")")
        endif()
        string(SUBSTRING "${_entry}" 0 ${_pipe} _name)
        math(EXPR _dir_start "${_pipe} + 1")
        string(SUBSTRING "${_entry}" ${_dir_start} -1 _dirs_joined)
        string(REPLACE "+" ";" _dirs "${_dirs_joined}")

        if(_dirs_joined STREQUAL "")
            message(FATAL_ERROR "DZ_CI_SHARDS shard '${_name}' has no directories")
        endif()
        if(_name IN_LIST _names)
            message(FATAL_ERROR "DZ_CI_SHARDS has duplicate shard name '${_name}'")
        endif()
        list(APPEND _names "${_name}")

        foreach(_d IN LISTS _dirs)
            string(STRIP "${_d}" _d)
            if(_d STREQUAL "")
                continue()
            endif()
            # 一个目录只能属于一片：否则它被并行跑两遍（浪费），且哪片失败算谁的变模糊。
            if(_d IN_LIST _owners)
                message(FATAL_ERROR
                    "DZ_CI_SHARDS: directory '${_d}' appears in more than one shard\n"
                    "every directory must belong to exactly one shard")
            endif()
            list(APPEND _owners "${_d}")
            set(_owner_of_${_d} "${_name}")
        endforeach()
        set(_shard_dirs_${_name} "${_dirs}")
    endforeach()

    # ---- 完整性校验：每个登记过测试的目录必须被某一片**覆盖** ----
    #
    # 关键语义（#597 实测教训）：分片的运行单元是**互不重叠的目录树根**，不是「每个
    # 目录各占一片」。ctest 的 CTestTestfile.cmake 会 `subdirs()` transclude 子目录——
    # 实测 `ctest --test-dir libs/strategy_api` 已包含 `libs/strategy_api/src/db` 的
    # 140 个测试。因此：
    #   - 把父目录列进分片 ⇒ 其整棵子树自动被覆盖，子目录**不能**再单列（否则重复跑）；
    #   - 完整性判定因此是「被某个分片目录**前缀覆盖**」，不是「精确等于某片目录」。
    set(_missing "")
    foreach(_d IN LISTS _all_dirs)
        set(_covered FALSE)
        foreach(_owner IN LISTS _owners)
            if(_d STREQUAL _owner)
                set(_covered TRUE)
                break()
            endif()
            # 子目录判定：`<owner>/` 前缀。用 "/" 保证 `libs/a` 不误配 `libs/ab`。
            string(FIND "${_d}" "${_owner}/" _pfx)
            if(_pfx EQUAL 0)
                set(_covered TRUE)
                set(_covered_by_${_d} "${_owner}")
                break()
            endif()
        endforeach()
        if(NOT _covered)
            list(APPEND _missing "${_d}")
        endif()
    endforeach()
    if(NOT _missing STREQUAL "")
        string(REPLACE ";" "\n  - " _missing_fmt "${_missing}")
        message(FATAL_ERROR
            "CI shards are incomplete (#597): these directories register test targets "
            "but are covered by no shard coverage root:\n  - ${_missing_fmt}\n"
            "add them (or one of their ancestors) to DZ_CI_SHARDS in cmake/DzShards.cmake. "
            "leaving them uncovered means those tests NEVER run in CI while it stays green.")
    endif()

    # ---- 校验：分片根之间不得有父子关系（否则子树的测试会被跑两遍） ----
    foreach(_a IN LISTS _owners)
        foreach(_b IN LISTS _owners)
            if(_a STREQUAL _b)
                continue()
            endif()
            string(FIND "${_b}" "${_a}/" _pfx)
            if(_pfx EQUAL 0)
                message(FATAL_ERROR
                    "DZ_CI_SHARDS: '${_b}' is a subdirectory of '${_a}' but both are shard roots.\n"
                    "ctest transcludes subdirectories, so the tests under '${_b}' would run twice.\n"
                    "list only the parent '${_a}' (its subtree is covered automatically).")
            endif()
        endforeach()
    endforeach()

    # ---- 提示：分片里配了但无测试目标的目录（空模块 / 路径拼错） ----
    foreach(_d IN LISTS _owners)
        if(NOT _d IN_LIST _all_dirs)
            message(STATUS
                "dz shards: '${_d}' is assigned to shard '${_owner_of_${_d}}' "
                "but has no test targets (empty module or typo?)")
        endif()
    endforeach()

    # ---- 写 shards.json ----
    #
    # 除了 shards 本身，还导出 `test_source_dirs`（全部登记过测试的目录全集）。
    # 这是给 scripts/check_ci_shards.py 做**完整性交叉验证**用的：脚本在 preflight
    # 里离线跑、看不到 CMake 的变量，若只给它分片列表，它无法区分「这个目录本来就不
    # 该被分片」与「有人把它从分片里删掉了」。有了全集，脚本就能断言
    # 「每个登记目录都被某个分片根覆盖」——这才是能抓到「漏配」的形态。
    set(_json "{\n  \"test_source_dirs\": [")
    set(_first_dir TRUE)
    foreach(_d IN LISTS _all_dirs)
        if(_first_dir)
            set(_first_dir FALSE)
        else()
            string(APPEND _json ", ")
        endif()
        string(APPEND _json "\"${_d}\"")
    endforeach()
    string(APPEND _json "],\n  \"shards\": [\n")

    set(_first TRUE)
    foreach(_name IN LISTS _names)
        set(_dirs ${_shard_dirs_${_name}})
        set(_dirs_json "")
        foreach(_d IN LISTS _dirs)
            string(STRIP "${_d}" _d)
            if(_d STREQUAL "")
                continue()
            endif()
            if(_dirs_json STREQUAL "")
                set(_dirs_json "\"${_d}\"")
            else()
                set(_dirs_json "${_dirs_json}, \"${_d}\"")
            endif()
        endforeach()
        if(_first)
            set(_first FALSE)
        else()
            string(APPEND _json ",\n")
        endif()
        # 该片覆盖的所有测试 target（按目录前缀覆盖语义收集）
        set(_shard_targets "")
        foreach(_td IN LISTS DZ_TARGET_DIRS)
            set(_is_covered FALSE)
            foreach(_root IN LISTS _dirs)
                string(STRIP "${_root}" _root)
                if(_td STREQUAL _root)
                    set(_is_covered TRUE)
                else()
                    string(FIND "${_td}" "${_root}/" _pfx)
                    if(_pfx EQUAL 0)
                        set(_is_covered TRUE)
                    endif()
                endif()
                if(_is_covered)
                    break()
                endif()
            endforeach()
            if(_is_covered)
                list(APPEND _shard_targets ${DZ_TARGETS_${_td}})
            endif()
        endforeach()
        list(REMOVE_DUPLICATES _shard_targets)
        list(SORT _shard_targets)
        set(_targets_json "")
        foreach(_t IN LISTS _shard_targets)
            if(_targets_json STREQUAL "")
                set(_targets_json "\"${_t}\"")
            else()
                set(_targets_json "${_targets_json}, \"${_t}\"")
            endif()
        endforeach()
        string(APPEND _json "    {\"name\": \"${_name}\", \"dirs\": [${_dirs_json}], \"targets\": [${_targets_json}]}")
    endforeach()
    string(APPEND _json "\n  ]\n}\n")

    get_filename_component(_out_dir "${out_path}" DIRECTORY)
    file(MAKE_DIRECTORY "${_out_dir}")
    file(WRITE "${out_path}" "${_json}")
    message(STATUS "dz shards: wrote ${out_path} (4 shards)")
endfunction()
