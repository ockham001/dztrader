/**
 * @file main.cpp
 * @brief `dzdp_gm` 命令行入口（#819 fetch；#820 补 commit / discard / gc）
 *
 * `argv[1]` 子命令、`usage()` 打 stderr、文档化退出码、`DZTRADER_HOME` 未设 / 非法即拒绝启动。
 *
 * CLI 约定沿用既有 `dz_live_cli` 先例（ADR 0082 / #812 Implementation Decisions）：
 * 子命令 + 分类退出码 + 文件头 / usage / 常量三处同源。与 `dz_live_cli` 的区别是本工具
 * **随部署物分发**（dzweb 的导入端点 spawn 它），因此进 `install/`（产物在
 * `install/<plat>/<arch>/<cfg>/dzdp_gm/`，GM SDK 运行库同目录）。
 *
 * 每个子命令启动时先做一次 best-effort gc（契约 rest §2.12.4「长期停在 committing 的批次
 * 由 gc 先核对再收敛」）：失败只在 stderr 警告、不影响子命令结论；`-h/--help` 不触发。
 *
 * 退出码**取值**的唯一真相源是
 * `libs/marketstore/include/dztrader/marketstore/import_cli_exit_codes.h` （`provider_error.h` 的
 * `kExit*` 是别名）；usage 文本与组件文档同步引用。
 */
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/core/env.h>

#include "commit_command.h"
#include "discard_command.h"
#include "fetch_command.h"
#include "gc_command.h"
#include "provider_error.h"

namespace {

void usage() {
    std::fputs(
        "dzdp_gm — third-party data provider tool (v1: gm / myquant)\n"
        "\n"
        "usage:\n"
        "  dzdp_gm fetch [options]     fetch contract metadata into a staging batch (ready)\n"
        "  dzdp_gm commit [options]    preview or apply a staged batch to the instruments table\n"
        "  dzdp_gm discard [options]   drop the staged rows of a batch (instruments untouched)\n"
        "  dzdp_gm gc [options]        recycle expired batches and reconcile crashed commits\n"
        "  dzdp_gm -h | --help        print this help\n"
        "\n"
        "  Every subcommand runs one best-effort gc at startup.\n"
        "\n"
        "environment:\n"
        "  DZTRADER_HOME   required; absolute path of the project data home (never the real home)\n"
        "\n"
        "exit: 0 ok, 2 usage, 3 DZTRADER_HOME invalid, 4 provider config unusable,\n"
        "      5 invalid credentials, 6 no data permission, 7 scope exceeded,\n"
        "      8 provider transient failure after retries, 9 provider error,\n"
        "      10 local timeout, 11 staging/internal error, 12 batch not found,\n"
        "      13 invalid batch state, 14 batch busy, 15 preview stale,\n"
        "      16 market db unavailable / write lock timeout, 17 commit rolled back,\n"
        "      18 commit result unconfirmed, 19 discard result unconfirmed, 1 unclassified\n"
        "\n"
        "run 'dzdp_gm <subcommand> --help' for subcommand options\n",
        stderr);
}

/// `DZTRADER_HOME` 守卫：必须在任何 `paths::*()` 调用之前（它们会按 home 建 shm/db/cache）。
bool check_home(std::filesystem::path& home) {
    const std::optional<std::string> value = dztrader::env::get("DZTRADER_HOME");
    if (!value.has_value() || value->empty()) {
        std::fprintf(stderr,
                     "error: DZTRADER_HOME is not set | advice=\"point it at the project "
                     ".dztrader_dev or an isolated .cache/<name>_home\"\n");
        return false;
    }
    home = std::filesystem::path(*value);
    if (!home.is_absolute()) {
        std::fprintf(stderr, "error: DZTRADER_HOME must be an absolute path | path=\"%s\"\n",
                     value->c_str());
        return false;
    }
    if (!std::filesystem::is_directory(home)) {
        std::fprintf(stderr, "error: DZTRADER_HOME is not an existing directory | path=\"%s\"\n",
                     value->c_str());
        return false;
    }
    return true;
}

/// `-h` / `--help` 出现在任意位置都只打印用法，不碰数据库（不触发启动期 gc）。
bool help_requested(int argc, char** argv) {
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            return true;
        }
    }
    return false;
}

std::vector<std::string_view> collect_args(int argc, char** argv) {
    std::vector<std::string_view> args;
    if (argc > 2) {
        args.reserve(static_cast<std::size_t>(argc - 2));
    }
    for (int i = 2; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    return args;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return dztrader::dp::gm::kExitUsage;
    }
    const std::string_view command(argv[1]);
    if (command == "-h" || command == "--help") {
        usage();
        return dztrader::dp::gm::kExitOk;
    }
    std::filesystem::path home;
    if (!check_home(home)) {
        return dztrader::dp::gm::kExitHome;
    }
    if (command != "fetch" && command != "commit" && command != "discard" && command != "gc") {
        std::fprintf(stderr, "error: unknown subcommand | command=\"%s\"\n",
                     std::string(command).c_str());
        usage();
        return dztrader::dp::gm::kExitUsage;
    }
    const std::vector<std::string_view> args = collect_args(argc, argv);
    if (!help_requested(argc, argv)) {
        // 启动期 gc（best-effort；失败只警告，不影响子命令自身的退出码）
        dztrader::dp::gm::run_startup_gc();
    }
    if (command == "fetch") {
        return dztrader::dp::gm::run_fetch(args);
    }
    if (command == "commit") {
        return dztrader::dp::gm::run_commit_command(args);
    }
    if (command == "discard") {
        return dztrader::dp::gm::run_discard_command(args);
    }
    return dztrader::dp::gm::run_gc_command(args);
}
