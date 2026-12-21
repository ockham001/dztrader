/**
 * @file atomic_file_test.cpp
 * @brief 配置落盘原语：原子写 / 损坏备份 / 读 object（ADR 0077）
 *
 * 本头是全仓 8 处配置写实现收敛后的唯一落盘实现，因此它的失败面必须比调用方的
 * 集成测试更完整——`bar_strategy_config_file_test.cpp` 只覆盖到调用方关心的路径，
 * 这里的断言直接打在原语契约上。
 *
 * 原子写的三条保证逐条验（`save_text_atomic` 直接契约 + `save_json_atomic` 经委托）：
 *   1. 正常写：2 空格缩进、不追加结尾换行、可读回、无 tmp 残留；
 *   2. 失败时旧文件逐字节不变、tmp 被清理（tmp 被目录占住 / 父目录缺失 / 目标是目录
 *      / 写入阶段 ENOSPC 四条路径，最后一条覆盖 flush 与显式 close 两段检查）；
 *   3. 损坏备份的命名与尽力而为语义。
 *
 * IO 失败用例不依赖权限（root 下 chmod 无效），统一用「tmp 位置被目录占住 / rename
 * 目标为目录 / 父目录不存在 / `/dev/full`」制造失败。
 */
#include <gtest/gtest.h>

#include <dztrader/io/atomic_file.h>
#include <dztrader/json.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "test_temp_dir.h"

namespace {

namespace fs = std::filesystem;

/// 读整个文件为字符串（不经过被测原语，避免同义反复）
std::string read_text(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    EXPECT_TRUE(stream.is_open()) << "cannot open " << path;
    return std::string{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

/// 直接写文本文件（构造夹具前提 / 伪造坏 JSON，不经过被测实现）
void write_text(const fs::path& path, std::string_view text) {
    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(stream.is_open()) << "cannot open " << path;
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    ASSERT_TRUE(stream.good()) << "cannot write " << path;
}

/// 子串断言辅助
bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

/// 原子写的临时文件路径（`<path>.tmp`）
fs::path temp_path_of(const fs::path& path) {
    fs::path temp = path;
    temp += std::string(dztrader::io::TMP_SUFFIX);
    return temp;
}

/// 目录里的普通文件列表（断言原子写不留下 tmp 等额外文件）
std::vector<fs::path> regular_files(const fs::path& directory) {
    std::vector<fs::path> files;
    for (const fs::directory_entry& entry : fs::directory_iterator(directory)) {
        if (entry.is_regular_file()) {
            files.push_back(entry.path());
        }
    }
    return files;
}

/// 断言 callable 抛 Exception 并返回 what()
template <typename Exception, typename Callable>
std::string capture_exception(Callable&& callable) {
    std::string message;
    try {
        callable();
    } catch (const Exception& error) {
        message = error.what();
    } catch (const std::exception& error) {
        ADD_FAILURE() << "unexpected exception type: " << error.what();
        message = error.what();
    }
    EXPECT_FALSE(message.empty()) << "expected exception was not thrown";
    return message;
}

/// 一份有嵌套结构、覆盖缩进与转义的 document
nlohmann::json sample_document() {
    return nlohmann::json::parse(R"json({
  "schema_version": 1,
  "items": ["a", "b"],
  "nested": {"k": 1, "s": "含空格 与\"引号\""}
})json");
}

class AtomicFileTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = dztrader::test::unique_temp_dir_tracked("dz_test_atomic_file");
        std::filesystem::remove_all(root_);
        std::filesystem::create_directories(root_);
    }

    fs::path path_in_root(std::string_view file_name) const {
        return root_ / std::string(file_name);
    }

    fs::path root_;
};

// ============================================================
// 原子写：成功路径
// ============================================================

// 2 空格缩进、不追加结尾换行、可读回、同目录无 tmp 残留。
TEST_F(AtomicFileTest, SaveCreatesIndentedFileWithoutTempResidue) {
    const fs::path path = path_in_root("cfg.json");
    const nlohmann::json document = sample_document();

    dztrader::io::save_json_atomic(path, document);

    ASSERT_TRUE(fs::exists(path));
    const std::string text = read_text(path);
    ASSERT_FALSE(text.empty());
    // dump(2) 的字节契约：2 空格缩进 + 无结尾换行（此前 8 处各写一次，是漂移点）
    EXPECT_EQ(text, document.dump(2));
    EXPECT_NE(text.back(), '\n');
    EXPECT_TRUE(contains(text, "\n  \""));
    EXPECT_EQ(dztrader::io::read_json_object(path), document);
    ASSERT_EQ(regular_files(root_).size(), std::size_t{1});
    EXPECT_EQ(regular_files(root_).front(), path);
    EXPECT_FALSE(fs::exists(temp_path_of(path)));
}

// 覆盖旧内容（旧 key 不残留）。
TEST_F(AtomicFileTest, SaveReplacesExistingFile) {
    const fs::path path = path_in_root("cfg.json");
    dztrader::io::save_json_atomic(path, sample_document());

    const nlohmann::json updated = nlohmann::json{{"only", "new"}};
    dztrader::io::save_json_atomic(path, updated);

    const std::string text = read_text(path);
    EXPECT_EQ(text, updated.dump(2));
    EXPECT_FALSE(contains(text, "schema_version"));
    EXPECT_EQ(dztrader::io::read_json_object(path), updated);
    EXPECT_EQ(regular_files(root_).size(), std::size_t{1});
}

// save_text_atomic：字节 / 文本落盘原语，内容逐字节保留（多行、无结尾换行、引号 /
// 等号 / UTF-8）、覆盖已有文件、无 .tmp 残留、目录只有目标文件。
TEST_F(AtomicFileTest, SaveTextAtomicPreservesBytesAndReplacesExistingFile) {
    const fs::path path = path_in_root("cfg.ini");
    const std::string first = "[server]\nkey = a=b:c\nname = \"quoted\"\n中文 = 值";
    ASSERT_NE(first.back(), '\n');

    dztrader::io::save_text_atomic(path, first);

    ASSERT_TRUE(fs::exists(path));
    EXPECT_EQ(read_text(path), first);
    EXPECT_FALSE(fs::exists(temp_path_of(path)));
    ASSERT_EQ(regular_files(root_).size(), std::size_t{1});
    EXPECT_EQ(regular_files(root_).front(), path);

    // 覆盖已有文件：旧内容不残留，仍无 tmp 残留。
    const std::string second = "line1\nline2 = \"x\"\n\nno trailing newline";
    dztrader::io::save_text_atomic(path, second);
    EXPECT_EQ(read_text(path), second);
    EXPECT_FALSE(contains(read_text(path), "server"));
    EXPECT_FALSE(fs::exists(temp_path_of(path)));
    ASSERT_EQ(regular_files(root_).size(), std::size_t{1});
    EXPECT_EQ(regular_files(root_).front(), path);
}

// ============================================================
// 原子写：失败路径（旧文件必须逐字节不变、tmp 必须清理）
// ============================================================

// 打开阶段失败：tmp 位置被目录占住。
TEST_F(AtomicFileTest, SaveFailureKeepsOldFileWhenTempPathBlocked) {
    const fs::path path = path_in_root("cfg.json");
    const std::string original = sample_document().dump(2);
    write_text(path, original);
    const fs::path temp = temp_path_of(path);
    ASSERT_TRUE(fs::create_directory(temp));

    const std::string message = capture_exception<std::runtime_error>(
        [&] { dztrader::io::save_json_atomic(path, sample_document()); });

    EXPECT_TRUE(contains(message, "config write failed")) << message;
    EXPECT_TRUE(contains(message, temp.string())) << message;
    EXPECT_TRUE(contains(message, "reason=")) << message;
    EXPECT_EQ(read_text(path), original);
    EXPECT_FALSE(fs::is_regular_file(temp));
    ASSERT_EQ(regular_files(root_).size(), std::size_t{1});
    EXPECT_EQ(regular_files(root_).front(), path);
}

// save_text_atomic 打开阶段失败：tmp 位置被目录占住。
TEST_F(AtomicFileTest, SaveTextAtomicFailureKeepsOldFileWhenTempPathBlocked) {
    const fs::path path = path_in_root("cfg.ini");
    const std::string original = "[old]\nkey = value\n";
    write_text(path, original);
    const fs::path temp = temp_path_of(path);
    ASSERT_TRUE(fs::create_directory(temp));

    const std::string message = capture_exception<std::runtime_error>(
        [&] { dztrader::io::save_text_atomic(path, "new content"); });

    EXPECT_TRUE(contains(message, "config write failed")) << message;
    EXPECT_TRUE(contains(message, temp.string())) << message;
    EXPECT_TRUE(contains(message, "reason=")) << message;
    EXPECT_EQ(read_text(path), original);
    // tmp 位置是目录：清理不得替用户删目录，只清理原语自己创建的普通文件。
    EXPECT_TRUE(fs::is_directory(temp));
    ASSERT_EQ(regular_files(root_).size(), std::size_t{1});
    EXPECT_EQ(regular_files(root_).front(), path);
}

// 打开阶段失败：父目录不存在（本原语不创建父目录）。
TEST_F(AtomicFileTest, SaveFailureWhenParentDirectoryMissing) {
    const fs::path path = root_ / "missing" / "cfg.json";

    const std::string message = capture_exception<std::runtime_error>(
        [&] { dztrader::io::save_json_atomic(path, sample_document()); });

    EXPECT_TRUE(contains(message, "config write failed")) << message;
    EXPECT_FALSE(fs::exists(path));
    EXPECT_FALSE(fs::exists(root_ / "missing"));
}

// save_text_atomic 打开阶段失败：父目录不存在（本原语不创建父目录）。
TEST_F(AtomicFileTest, SaveTextAtomicFailureWhenParentDirectoryMissing) {
    const fs::path path = root_ / "missing" / "cfg.txt";

    const std::string message = capture_exception<std::runtime_error>(
        [&] { dztrader::io::save_text_atomic(path, "new content"); });

    EXPECT_TRUE(contains(message, "config write failed")) << message;
    EXPECT_TRUE(contains(message, temp_path_of(path).string())) << message;
    EXPECT_FALSE(fs::exists(path));
    EXPECT_FALSE(fs::exists(root_ / "missing"));
}

// rename 阶段失败：目标是目录。
TEST_F(AtomicFileTest, SaveFailureWhenTargetPathIsDirectory) {
    const fs::path path = path_in_root("cfg.json");
    ASSERT_TRUE(fs::create_directory(path));

    const std::string message = capture_exception<std::runtime_error>(
        [&] { dztrader::io::save_json_atomic(path, sample_document()); });

    EXPECT_TRUE(contains(message, "config rename failed")) << message;
    EXPECT_TRUE(contains(message, temp_path_of(path).string())) << message;
    EXPECT_TRUE(fs::is_directory(path));
    EXPECT_FALSE(fs::exists(temp_path_of(path)));
    EXPECT_TRUE(regular_files(root_).empty());
}

// 写入阶段失败（`<path>.tmp` 指向 /dev/full）：覆盖 flush 后与显式 close 后两段检查。
//
// 为什么必须单独覆盖：另外三条失败用例分别止于「打开」与「rename」，**open 之后的
// write / flush / close 三段检查在那里是零覆盖**——而那三段正是「磁盘满不得静默产生
// 截断文件」的全部依据。`/dev/full` 写入恒 ENOSPC，open 成功、写入失败。
//
// 覆盖边界的诚实说明（变异验证实测）：本用例只能证明「flush 后与 close 后两段检查
// **至少有一段**在工作」——两段都删才会红，删任一段仍然绿。原因是在 ENOSPC 场景下
// `flush()` 就已经置 badbit，`close()` 只是把它升级成 badbit|failbit，段 2 必然先命中，
// 段 3 在该场景下观测不到独立信号。要单独观测段 3 需要一个「flush 成功但 close 失败」
// 的文件系统（延迟上报写的网络 FS 之类），标准库接口无法注入。因此：
//   - 段 2 的事件覆盖 = 本用例（真覆盖）
//   - 段 3 的事件覆盖 = **无**（只能靠代码审查 + 平台侧既有注释佐证其必要性）
// 保留段 3 的理由是它防的是另一类故障（析构丢错误 / 延迟写错误），不是本用例能覆盖的。
TEST_F(AtomicFileTest, SaveFailureWhenDeviceIsFull) {
#if defined(__linux__)
    if (!fs::exists("/dev/full")) {
        GTEST_SKIP() << "/dev/full unavailable on this host";
    }
    const fs::path path = path_in_root("cfg.json");
    const std::string original = sample_document().dump(2);
    write_text(path, original);
    const fs::path temp = temp_path_of(path);
    // 把 tmp 路径做成指向 /dev/full 的符号链接：open 成功、写入才失败
    std::error_code link_error;
    fs::create_symlink("/dev/full", temp, link_error);
    ASSERT_FALSE(link_error) << link_error.message();

    const std::string message = capture_exception<std::runtime_error>(
        [&] { dztrader::io::save_json_atomic(path, sample_document()); });

    EXPECT_TRUE(contains(message, "config write failed")) << message;
    EXPECT_TRUE(contains(message, temp.string())) << message;
    EXPECT_TRUE(contains(message, "reason=")) << message;
    // 先确认 path 还是普通文件：实现若回归成「把截断内容 rename 到位」，path 会变成
    // 指向 /dev/full 的符号链接，直接 read_text 会无界读取挂死测试进程
    ASSERT_TRUE(fs::is_regular_file(path)) << "target replaced by a non-regular file";
    EXPECT_EQ(read_text(path), original);
    EXPECT_FALSE(fs::exists(temp));
    EXPECT_TRUE(fs::exists("/dev/full"));
    ASSERT_EQ(regular_files(root_).size(), std::size_t{1});
    EXPECT_EQ(regular_files(root_).front(), path);
#else
    GTEST_SKIP() << "/dev/full is Linux-only";
#endif
}

// ============================================================
// 读：成功与失败
// ============================================================

// 合法 object 文件返回 document（压缩格式不影响解析）。
TEST_F(AtomicFileTest, ReadObjectReturnsParsedObject) {
    const fs::path path = path_in_root("cfg.json");
    const nlohmann::json document = sample_document();
    write_text(path, document.dump());

    EXPECT_EQ(dztrader::io::read_json_object(path), document);
}

// 文件缺失 → runtime_error（含 path）。
TEST_F(AtomicFileTest, ReadObjectThrowsWhenFileMissing) {
    const fs::path path = path_in_root("absent.json");

    const std::string message =
        capture_exception<std::runtime_error>([&] { (void)dztrader::io::read_json_object(path); });

    EXPECT_TRUE(contains(message, "config read failed")) << message;
    EXPECT_TRUE(contains(message, path.string())) << message;
}

// 坏 JSON 语法 → runtime_error（含 path 与解析错误）。
TEST_F(AtomicFileTest, ReadObjectThrowsOnBrokenJson) {
    const fs::path path = path_in_root("broken.json");
    write_text(path, R"({"schema_version": 1, )");

    const std::string message =
        capture_exception<std::runtime_error>([&] { (void)dztrader::io::read_json_object(path); });

    EXPECT_TRUE(contains(message, "config parse failed")) << message;
    EXPECT_TRUE(contains(message, path.string())) << message;
}

// 根不是 object → runtime_error（含 reason=root_not_object）。
TEST_F(AtomicFileTest, ReadObjectThrowsOnNonObjectRoot) {
    const fs::path path = path_in_root("array.json");
    write_text(path, "[1, 2, 3]");

    const std::string message =
        capture_exception<std::runtime_error>([&] { (void)dztrader::io::read_json_object(path); });

    EXPECT_TRUE(contains(message, "config parse failed")) << message;
    EXPECT_TRUE(contains(message, "root_not_object")) << message;
    // 读失败不改文件
    EXPECT_EQ(read_text(path), "[1, 2, 3]");
}

// ============================================================
// 损坏备份
// ============================================================

// 备份成功后：原路径不存在、出现 `<path>.corrupt.<ts>`、内容逐字节保留。
TEST_F(AtomicFileTest, TryBackupCorruptFileRenamesWithTimestamp) {
    const fs::path path = path_in_root("cfg.json");
    const std::string corrupt = R"({"broken": )";
    write_text(path, corrupt);

    EXPECT_FALSE(dztrader::io::try_backup_corrupt_file(path)) << "empty error_code means success";

    EXPECT_FALSE(fs::exists(path));
    // 备份文件名 = `<原名>.corrupt.<秒级时间戳>`
    std::vector<fs::path> backups;
    for (const fs::directory_entry& entry : fs::directory_iterator(root_)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("cfg.json.corrupt.", 0) == 0) {
            backups.push_back(entry.path());
        }
    }
    ASSERT_EQ(backups.size(), std::size_t{1});
    EXPECT_EQ(read_text(backups.front()), corrupt);
}

// 备份失败（源文件不存在）→ 返回非空 error_code（带原因），不抛异常（尽力而为语义）。
//
// 返回 error_code 而非 bool 的理由：`webui/settings_controller.cpp` 与 `log_config.cpp`
// 需要把 `ec.message()` 记进日志（ADR 0077 决策 3 修订）。
TEST_F(AtomicFileTest, TryBackupCorruptFileReturnsErrorCodeWhenSourceMissing) {
    const fs::path path = path_in_root("absent.json");

    const std::error_code ec = dztrader::io::try_backup_corrupt_file(path);

    EXPECT_TRUE(ec) << "missing source must report an error";
    EXPECT_FALSE(ec.message().empty()) << "reason must be carried for log lines";
    EXPECT_FALSE(fs::exists(path));
}

}  // namespace
