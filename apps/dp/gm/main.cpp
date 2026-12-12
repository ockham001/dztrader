/**
 * @file main.cpp
 * @brief `dzdp_gm` 命令行入口（#819）：`argv[1]` 子命令、`usage()` 打 stderr、
 *        文档化退出码、`DZTRADER_HOME` 未设 / 非法即拒绝启动
 *
 * CLI 约定沿用既有 `dz_live_cli` 先例（ADR 0082 / #812 Implementation Decisions）：
 * 子命令 + 分类退出码 + 文件头 / usage / 常量三处同源。与 `dz_live_cli` 的区别是本工具
 * **随部署物分发**（dzweb 的导入端点 spawn 它），因此进 `install/`（产物在
 * `install/<plat>/<arch>/<cfg>/dzdp_gm/`，GM SDK 运行库同目录）。
 *
 * 退出码表见 `provider_error.h`（唯一真相源）与 `fetch_usage()` 文本。
 */
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/core/env.h>

#include "fetch_command.h"
#include "fetch_options.h"
#include "provider_error.h"

namespace {

void usage() {
    std::fputs(
        "dzdp_gm — third-party data provider tool (v1: gm / myquant)\n"
        "\n"
        "usage:\n"
        "  dzdp_gm fetch [options]     fetch contract metadata into a staging batch (ready)\n"
        "  dzdp_gm -h | --help        print this help\n"
        "\n"
        "subcommands:\n"
        "  fetch   fetch from the provider into data_import_staging and mark the batch ready;\n"
        "          commit / discard / gc are added by #820\n"
        "\n"
        "environment:\n"
        "  DZTRADER_HOME   required; absolute path of the project data home (never the real home)\n"
        "\n"
        "exit: 0 ok, 2 usage, 3 DZTRADER_HOME invalid, 4 provider config unusable,\n"
        "      5 invalid credentials, 6 no data permission, 7 scope exceeded,\n"
        "      8 provider transient failure after retries, 9 provider error,\n"
        "      10 local timeout, 11 staging/internal error, 1 unclassified\n"
        "\n"
        "run 'dzdp_gm fetch --help' for fetch options\n",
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
    if (command == "fetch") {
        std::vector<std::string_view> args;
        args.reserve(static_cast<std::size_t>(argc > 2 ? argc - 2 : 0));
        for (int i = 2; i < argc; ++i) {
            args.emplace_back(argv[i]);
        }
        return dztrader::dp::gm::run_fetch(args);
    }
    std::fprintf(stderr, "error: unknown subcommand | command=\"%s\"\n",
                 std::string(command).c_str());
    usage();
    return dztrader::dp::gm::kExitUsage;
}
