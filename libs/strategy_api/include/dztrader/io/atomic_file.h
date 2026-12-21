/**
 * @file atomic_file.h
 * @brief 配置落盘原语：原子写 / 损坏备份 / 读 JSON object（ADR 0077）
 *
 * **供 SDK 与平台侧共用**：平台进程（`dztraderd` / `dzsysmon` / `dzweb` / `dztd_*` /
 * `dzmd_*`）与策略 SDK 都用这一个实现，取代此前各自复制的 8 份「写 tmp → 检查 →
 * rename」序列。语义变更按公开面流程走（ADR 0020 决策 2）。
 *
 * 四个入口：
 *
 *   - {@link save_text_atomic}：字节 / 文本落盘原语——同目录 `<path>.tmp` → 写全 →
 *     三步流状态检查 → `rename` 原子替换 → 失败清理 tmp、**旧文件保持原样**。
 *     **不创建父目录**、**不备份损坏文件**——这两项是调用方的策略差异（缺失自愈 vs
 *     严格拒绝），不在此处定夺。
 *   - {@link save_json_atomic}：在 `save_text_atomic` 之上做 `dump(2)` 序列化
 *     （2 空格缩进、不追加结尾换行），落盘语义完全委托前者。
 *   - {@link try_backup_corrupt_file}：把损坏文件改名为 `<path>.corrupt.<秒级时间戳>`，
 *     尽力而为（失败不抛，由调用方决定记日志还是忽略）。
 *   - {@link read_json_object}：读 + 解析 + 根必须是 object。
 *
 * 为什么这些事要共用：它们是「怎么把字节安全落到磁盘」的实现细节，与「写哪个
 * section / 整文件替换还是补丁」是两件事。此前 8 处各抄一遍，导致 `dump(2)` 的字节
 * 格式、三步检查、`.corrupt` 命名规则都可能各自漂移（ADR 0077 Context 有清单）。
 *
 * 落盘保证（ADR 0076 结论，与平台侧一致）：
 *   - **原子性**：不会出现半截文件——读者要么看到旧内容，要么看到新内容。
 *     `std::filesystem::rename` 在两平台上的语义都由标准规定为「目标存在则不可见地
 *     替换」（as if by the POSIX `rename`），不需要平台分支。
 *   - **写失败报错**：打开 / flush 后 / 显式 `close()` 后三步都查流状态。`ofstream`
 *     析构调用的 `close()` 会丢弃错误，不显式检查就会让磁盘满 / 配额耗尽的截断文件
 *     被 `rename` 提升为正式配置。
 *   - **不做 `fsync`**：`ofstream` 只到操作系统页缓存，掉电后的持久性**不在**本原语
 *     承诺内。若将来确需，应做平台级共享实现并全仓一起升，而不是只收紧某一处。
 *
 * 跨平台：纯标准库实现（`<fstream>` + `<filesystem>`），无 OS 头、无平台宏。
 * `std::ofstream` / `std::ifstream` 直接吃 `std::filesystem::path`，Windows 侧走原生
 * 宽路径，非 ASCII 目录名不丢，无需 `path.string()` 转换。
 *
 * JSON 依赖：经 `<dztrader/json.h>` 取用，自动继承「内置单头 / `DZTRADER_JSON_EXTERNAL`」
 * 双模（ADR 0026）。`nlohmann::json` 位于带版本号的 inline namespace（如
 * `json_abi_v3_12_0`），客户用自己的版本不会与本仓 ODR 冲突，故签名可直接吃
 * `nlohmann::json` 而不必退化成纯字节接口。
 */
#ifndef DZTRADER_IO_ATOMIC_FILE_H_
#define DZTRADER_IO_ATOMIC_FILE_H_

#include <dztrader/json.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace dztrader::io {

/// @brief 原子写的同目录临时文件后缀（`<path>.tmp`）
inline constexpr std::string_view TMP_SUFFIX = ".tmp";

namespace atomic_file_internal {

/// @brief 日志/错误消息里的值：含空格 / 等号 / 引号的一律双引号包裹（`k="v"`）
[[nodiscard]] inline std::string quote_value(std::string_view value) {
    std::string quoted_value;
    quoted_value.reserve(value.size() + 2);
    quoted_value += '"';
    quoted_value += value;
    quoted_value += '"';
    return quoted_value;
}

/// @brief 路径值的消息形态：`path="..."`
[[nodiscard]] inline std::string quoted_path(const std::filesystem::path& path) {
    return quote_value(path.string());
}

/// @brief 流状态的符号形态：`badbit` / `failbit` / `eofbit`，多位置命中用 `|` 连接
///
/// 用符号名而非位掩码数字：数字对排障者不可读。空状态返回 `none`。
[[nodiscard]] inline std::string stream_state_name(std::ios_base::iostate state) {
    std::string name;
    if ((state & std::ios_base::badbit) != 0) {
        name += "badbit";
    }
    if ((state & std::ios_base::failbit) != 0) {
        name += (name.empty() ? "" : "|");
        name += "failbit";
    }
    if ((state & std::ios_base::eofbit) != 0) {
        name += (name.empty() ? "" : "|");
        name += "eofbit";
    }
    return name.empty() ? "none" : name;
}

/// @brief 清理自己创建的临时文件；失败忽略（清理不能掩盖原始写盘错误）
inline void remove_temp_file_best_effort(const std::filesystem::path& tmp_path) noexcept {
    std::error_code ec;
    // 只删自己创建的普通文件 / 符号链接：tmp 位置被目录占住时不得替用户删目录
    if (std::filesystem::is_regular_file(tmp_path, ec) ||
        std::filesystem::is_symlink(tmp_path, ec)) {
        std::filesystem::remove(tmp_path, ec);
    }
}

/**
 * @brief 把内容写满同目录临时文件并关闭（不 rename）
 *
 * 三步都必须检查，缺一个就会让「磁盘满 / 配额耗尽」静默产生截断文件、随后被 rename
 * 提升为正式配置：
 *   1. 打开：`!stream` → 抛；
 *   2. 写入后 `flush` + `!stream` → 抛（缓冲区到文件的写入失败在这里暴露）；
 *   3. **显式 `close()` 后再查一次** —— `ofstream` 析构调用的 `close()` 会丢弃错误。
 *
 * @param tmp_path 临时文件路径（调用方负责清理）
 * @param text     已序列化好的字节
 * @throw std::runtime_error 打开 / 写入 / close 失败
 */
inline void write_file_contents(const std::filesystem::path& tmp_path, std::string_view text) {
    const std::string path_clause = " path=" + atomic_file_internal::quoted_path(tmp_path);

    // 三段的失败面完全相同（prose + path + 流状态），只有触发时机不同
    const auto fail_write = [&path_clause](std::ios_base::iostate state) {
        throw std::runtime_error("config write failed |" + path_clause +
                                 " reason=" + atomic_file_internal::stream_state_name(state));
    };

    std::ofstream stream(tmp_path, std::ios::binary | std::ios::trunc);
    if (!stream) {
        fail_write(stream.rdstate());
    }
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    stream.flush();
    if (!stream) {
        fail_write(stream.rdstate());
    }
    stream.close();
    if (!stream) {
        fail_write(stream.rdstate());
    }
}

}  // namespace atomic_file_internal

/**
 * @brief 原子写任意文本 / 字节到文件（同目录 `<path>.tmp` + rename）
 *
 * 流程：同目录 `<path>.tmp` → 写满并显式 close（三步流状态检查，见
 * {@link atomic_file_internal::write_file_contents}）→ `std::filesystem::rename` 原子
 * 替换。失败清理 tmp、旧文件保持原样（不会出现半截文件）。**不创建父目录**
 * （缺失配置的父目录创建由调用方的缺失自愈逻辑负责）、**不备份损坏文件**
 * （是否备份由调用方按自己的策略决定，见 {@link try_backup_corrupt_file}）、
 * **不做 fsync**（持久性保证见文件头「落盘保证」与 ADR 0076 / ADR 0077）。
 *
 * 内容逐字节写入，不做换行 / 编码转换（`std::ios::binary`）。
 *
 * @param path 目标文件路径
 * @param text 要写入的文本 / 字节（UTF-8 或任意二进制均由调用方保证语义）
 * @throw std::runtime_error 打开 / 写入 / close / rename 失败
 */
inline void save_text_atomic(const std::filesystem::path& path, std::string_view text) {
    using namespace atomic_file_internal;

    std::filesystem::path tmp_path = path;
    tmp_path += std::string(TMP_SUFFIX);

    try {
        write_file_contents(tmp_path, text);
    } catch (...) {
        remove_temp_file_best_effort(tmp_path);
        throw;
    }

    std::error_code rename_error;
    std::filesystem::rename(tmp_path, path, rename_error);
    if (rename_error) {
        remove_temp_file_best_effort(tmp_path);
        throw std::runtime_error("config rename failed | from=" + quoted_path(tmp_path) +
                                 " to=" + quoted_path(path) +
                                 " error=" + quote_value(rename_error.message()));
    }
}

/**
 * @brief 原子写 JSON 文件（2 空格缩进、不追加结尾换行）
 *
 * 先 `dump(2)` 序列化，再委托 {@link save_text_atomic} 落盘（同目录临时文件 + 三步流
 * 状态检查 + `rename`；失败清理 tmp、旧文件保持原样、不创建父目录、不备份损坏文件）。
 * 先序列化再落盘保证 `dump` 失败（含非法 UTF-8）不会留下半截临时文件。
 *
 * 字节格式 `dump(2)` 在此收口：2 空格缩进、不追加结尾换行。此前 8 处各写一次，是
 * 格式漂移的隐患（ADR 0077）。
 *
 * @param path     目标文件路径
 * @param document 要写入的 JSON（整份 document 或调用方组装好的 section 对象）
 * @throw std::runtime_error 打开 / 写入 / close / rename 失败
 */
inline void save_json_atomic(const std::filesystem::path& path, const nlohmann::json& document) {
    // 先序列化再落盘：dump 失败（含非法 UTF-8）不会留下半截临时文件
    const std::string text = document.dump(2);
    save_text_atomic(path, text);
}

/**
 * @brief 尝试把损坏的配置文件改名为 `<path>.corrupt.<秒级时间戳>`
 *
 * 用于「解析失败 / 根不是 object」时保留现场，让用户能从备份恢复，而不是让后续写回
 * 静默清空其他 section。
 *
 * **尽力而为**：`rename` 失败（权限不足 / 路径不可写 / 源文件不存在）不抛异常，而是
 * 通过返回值报告——此时调用方通常仍要继续以空 document 起步，把「备份失败」判成致命
 * 错误会让进程无法启动。与 `std::filesystem::try_lock` / `try_open` 同族的 `try_`
 * 前缀：调用方看返回值决定是否记日志，不需要 try/catch。
 *
 * 返回 `std::error_code` 而非 `bool`（ADR 0077 决策 3 修订）：现有 6 处调用方里
 * `webui/settings_controller.cpp` 与 `log_config.cpp` 需要把 `ec.message()` 记进日志
 * （`backup corrupt config failed | path=... error="..."`），`bool` 会把原因丢掉。
 * 不需要原因的调用方按 `(void)` 忽略返回值即可。
 *
 * 注意**不是** `noexcept`：路径拼接与时间戳格式化都会分配内存，`std::bad_alloc` 应当
 * 照常传播，而不是在 `noexcept` 边界上触发 `std::terminate`。真正「不抛」的只有
 * `rename` 这一步（走 `error_code` 重载）。
 *
 * 时间戳取墙钟秒级：`<path>.corrupt.<ts>` 的命名规则在此收口（此前 6 处逐字重复）。
 *
 * @param path 损坏文件路径
 * @return 空 `error_code` = 已备份；非空 = 失败原因（源文件不存在也会返回非空，
 *         通常是 `no_such_file_or_directory`）
 */
[[nodiscard]] inline std::error_code try_backup_corrupt_file(const std::filesystem::path& path) {
    std::filesystem::path backup = path;
    backup +=
        ".corrupt." +
        std::to_string(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
    std::error_code ec;
    std::filesystem::rename(path, backup, ec);
    return ec;
}

/**
 * @brief 读取并解析 JSON object 文件
 *
 * @param path 文件路径（不存在也按打开失败报错——存在性检查由调用方负责）
 * @return 根 JSON object
 * @throw std::runtime_error 打开/读取失败、JSON 语法错误、根不是 object
 */
[[nodiscard]] inline nlohmann::json read_json_object(const std::filesystem::path& path) {
    using namespace atomic_file_internal;

    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        throw std::runtime_error("config read failed | path=" + quoted_path(path));
    }
    const std::string text{std::istreambuf_iterator<char>(stream),
                           std::istreambuf_iterator<char>()};
    if (stream.bad()) {
        throw std::runtime_error("config read failed | path=" + quoted_path(path) +
                                 " reason=" + stream_state_name(stream.rdstate()));
    }

    nlohmann::json document;
    try {
        document = nlohmann::json::parse(text);
    } catch (const std::exception& error) {
        throw std::runtime_error("config parse failed | path=" + quoted_path(path) +
                                 " error=" + quote_value(error.what()));
    }
    if (!document.is_object()) {
        throw std::runtime_error("config parse failed | path=" + quoted_path(path) +
                                 " reason=root_not_object");
    }
    return document;
}

}  // namespace dztrader::io

#endif  // DZTRADER_IO_ATOMIC_FILE_H_
