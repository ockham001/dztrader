#ifndef DZTRADER_CORE_JSON_SECTION_H_
#define DZTRADER_CORE_JSON_SECTION_H_

#include <dztrader/io/atomic_file.h>

#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace dztrader::core {

/// 从 JSON 文件的指定 section 加载 T。
/// 文件不存在或 section 缺失时返回默认构造的 T。
/// JSON 解析错误时抛 std::runtime_error。
/// sub_section 非空时读 section.sub_section (嵌套子段)。
template <typename T>
T load_json_section(const std::filesystem::path& path,
                    const std::string& section,
                    const std::string& sub_section = "") {
    if (!std::filesystem::exists(path)) {
        return T{};
    }
    std::ifstream ifs(path);
    if (!ifs) {
        return T{};
    }
    nlohmann::json full;
    try {
        ifs >> full;
    } catch (const std::exception& e) {
        throw std::runtime_error("json parse failed | path=" + path.string() + " error=\"" +
                                 e.what() + "\"");
    }
    if (!full.is_object() || !full.contains(section)) {
        return T{};
    }
    auto node = full[section];
    if (!sub_section.empty()) {
        if (!node.is_object() || !node.contains(sub_section)) {
            return T{};
        }
        node = node[sub_section];
    }
    return node.get<T>();
}

/// 原子写入 JSON 文件的指定 section (load-modify-save)。
/// 读现有文件: 不存在则空 object 起步; 打开或读取失败抛 std::runtime_error、拒绝写回;
/// JSON 损坏 (解析失败) 时备份原文件为 `<path>.corrupt.<ts>` 并以空 object 起步。
/// 更新 section, 再原子写回。
/// sub_section 非空时写 section.sub_section (嵌套子段, 保留 section 中其他字段)。
/// 落盘（三步流状态检查 + rename 原子替换 + 失败清理 tmp）走
/// `dztrader::io::save_json_atomic`，备份走 `try_backup_corrupt_file`（ADR 0077）。
/// @throws std::runtime_error 文件打开/读取失败、写入/close/rename 失败时抛出。
template <typename T>
void save_json_section(const std::filesystem::path& path,
                       const std::string& section,
                       const T& data,
                       const std::string& sub_section = "") {
    nlohmann::json full = nlohmann::json::object();
    if (std::filesystem::exists(path)) {
        bool corrupt = false;
        {
            // ifs 必须在备份 rename 与原子写回之前析构：Windows 上无法 rename 仍被打开的文件
            std::ifstream ifs(path);
            if (!ifs) {
                throw std::runtime_error("config read failed | path=" + path.string() +
                                         " error=\"open failed\"");
            }
            try {
                ifs >> full;
            } catch (const nlohmann::json::parse_error& e) {
                if (ifs.bad()) {
                    // 流读错误可能被解析器包装成 parse_error：按读失败处理，不备份、不写回。
                    throw std::runtime_error("config read failed | path=" + path.string() +
                                             " error=\"" + e.what() + "\"");
                }
                corrupt = true;
            } catch (const std::exception& e) {
                // 读失败不是「损坏」: 拒绝写回, 否则以空 object 起步会冲掉同文件其它 section。
                throw std::runtime_error("config read failed | path=" + path.string() +
                                         " error=\"" + e.what() + "\"");
            }
        }
        if (corrupt) {
            // 旧文件 JSON 损坏: 不能静默清空其他 section, 否则单 section 写入会丢失全部配置。
            // 备份损坏文件后用空 object 起步, 让用户能从备份恢复。
            full = nlohmann::json::object();
            // rename 失败不阻断 save (可能 permission denied), 但至少尝试备份
            (void)dztrader::io::try_backup_corrupt_file(path);
        }
    }
    if (sub_section.empty()) {
        full[section] = data;
    } else {
        if (!full.contains(section) || !full[section].is_object()) {
            full[section] = nlohmann::json::object();
        }
        full[section][sub_section] = data;
    }

    // 落盘走共享原语（ADR 0077）：三步流状态检查 + rename 原子替换 + 失败清理 tmp
    dztrader::io::save_json_atomic(path, full);
}

}  // namespace dztrader::core

#endif  // DZTRADER_CORE_JSON_SECTION_H_
