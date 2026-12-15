#ifndef DZTRADER_CORE_TESTS_UNREADABLE_FILE_GUARD_H_
#define DZTRADER_CORE_TESTS_UNREADABLE_FILE_GUARD_H_

#include <filesystem>
#include <system_error>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace dztrader::test {

/// 把一个已存在的普通文件临时变成「路径存在但无法打开/读取」。
///
/// 两种形态跨平台覆盖：
/// - POSIX 非 root：保留原文件，记录权限位后改为 `perms::none`；析构恢复原权限。
/// - Windows 或 POSIX root：删除原文件并在原路径放一个目录占位；析构 `remove_all`。
///   Windows 的独占文件锁会让 `std::filesystem::exists` 自身因共享冲突返回 false，
///   无法构造「exists 为真但打不开」的普通文件；root 不受 POSIX 权限位约束。
///   目录占位与 `apps/master/tests/market_db_test.cpp` 的不可用路径先例同型：Windows
///   上 ifstream 打不开目录（open failed），Linux 上打开后读取失败（read failed），
///   两者都落到被测实现的「不可用」致命路径，不以空对象覆盖原路径。
///
/// 守卫依赖作用域析构恢复现场：调用方必须保证对象离开作用域时被析构。
class UnreadableFileGuard {
public:
    explicit UnreadableFileGuard(const std::filesystem::path& path)
        : path_(path) {
#if !defined(_WIN32)
        if (::geteuid() != 0) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(path_, ec) && !ec) {
                const auto st = std::filesystem::status(path_, ec);
                if (!ec) {
                    original_perms_ = st.permissions();
                }
                if (!ec) {
                    std::filesystem::permissions(path_, std::filesystem::perms::none,
                                                 std::filesystem::perm_options::replace, ec);
                    if (!ec) {
                        active_ = true;
                        keeps_original_file_ = true;
                        return;
                    }
                }
            }
        }
#endif
        // Windows / POSIX root（或权限位设置失败）：目录占位，保证路径存在且不可读。
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        ec.clear();
        std::filesystem::create_directory(path_, ec);
        active_ = !ec;
        keeps_original_file_ = false;
    }

    ~UnreadableFileGuard() {
        std::error_code ec;
        if (keeps_original_file_) {
            std::filesystem::permissions(path_, original_perms_,
                                         std::filesystem::perm_options::replace, ec);
        } else {
            std::filesystem::remove_all(path_, ec);
        }
    }

    UnreadableFileGuard(const UnreadableFileGuard&) = delete;
    UnreadableFileGuard& operator=(const UnreadableFileGuard&) = delete;
    UnreadableFileGuard(UnreadableFileGuard&&) = delete;
    UnreadableFileGuard& operator=(UnreadableFileGuard&&) = delete;

    bool active() const { return active_; }
    bool keeps_original_file() const { return keeps_original_file_; }

private:
    std::filesystem::path path_;
    std::filesystem::perms original_perms_ = std::filesystem::perms::unknown;
    bool active_ = false;
    bool keeps_original_file_ = false;
};

}  // namespace dztrader::test

#endif  // DZTRADER_CORE_TESTS_UNREADABLE_FILE_GUARD_H_
