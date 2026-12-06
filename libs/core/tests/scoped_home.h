#ifndef DZTRADER_CORE_TESTS_SCOPED_HOME_H_
#define DZTRADER_CORE_TESTS_SCOPED_HOME_H_

/**
 * @file scoped_home.h
 * @brief 测试内临时覆盖 `DZTRADER_HOME` 的 RAII（全仓测试共用，`docs/unit-test-standard.md`
 * §5.4 在册）
 *
 * 为什么共享（`docs/unit-test-standard.md` §5.2/§5.4）：master 的库/路径用例与 SDK 的
 * 「按部署路径打开行情库」用例都要「每个用例独占一个 home + 结束恢复」，逐份复制即重复
 * 基建，且恢复顺序（先清缓存、后恢复环境）会被各抄一份的副本写反。
 *
 * 语义：构造时建进程唯一临时目录、设 `DZTRADER_HOME` 并清路径缓存；析构时先清缓存再恢复
 * 原值（有则设回、无则 unset）并删目录。**必须保持「先 reset 缓存、后恢复环境」的顺序**：
 * 若先恢复环境而缓存仍是旧 home，下一次 `paths::*` 会读到已删除的目录。
 */
#include <dztrader/core/env.h>
#include <dztrader/core/path.h>

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

#include "test_temp_dir.h"

namespace dztrader::test {

/// 测试内临时覆盖 `DZTRADER_HOME`，析构时恢复原值并清空路径缓存。
class ScopedHome {
public:
    /// @param name 临时目录名前缀（各用例给不同的名字，便于残留排查）
    explicit ScopedHome(std::string_view name = "test_scoped_home")
        : home_(dztrader::test::unique_temp_dir(name)),
          original_(dztrader::env::get("DZTRADER_HOME")) {
        std::filesystem::create_directories(home_);
        dztrader::env::set("DZTRADER_HOME", home_.string());
        dztrader::paths::reset_for_test();
    }

    ~ScopedHome() {
        // 顺序是正确性前提：先清缓存，再恢复环境（见文件头注释）
        dztrader::paths::reset_for_test();
        try {
            if (original_) {
                dztrader::env::set("DZTRADER_HOME", *original_);
            } else {
                dztrader::env::unset("DZTRADER_HOME");
            }
        } catch (...) {
        }
        std::error_code ec;
        std::filesystem::remove_all(home_, ec);
    }

    ScopedHome(const ScopedHome&) = delete;
    ScopedHome& operator=(const ScopedHome&) = delete;

    [[nodiscard]] const std::filesystem::path& home() const { return home_; }

private:
    std::filesystem::path home_;
    std::optional<std::string> original_;
};

}  // namespace dztrader::test

#endif  // DZTRADER_CORE_TESTS_SCOPED_HOME_H_
