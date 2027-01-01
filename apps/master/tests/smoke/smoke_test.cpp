/**
 * @file smoke_test.cpp
 * @brief 集成冒烟测试: master + dzmd_ctp + dztd_ctp + dzweb + stg_demo 真实进程组合验证。
 *
 * 流程: 临时 DZTRADER_HOME -> spawn 真实 dztraderd.exe -> master 拉起行情/交易网关 + dzweb +
 * 策略注册帧 E2E (#1015 S4: REQUEST_STRATEGY_REGISTER 注册 stg_demo -> Start ->
 * UI_INPUT/OUTPUT_UI 断言 -> strategy.db 落库可查 -> Stop) -> 事件通道帧回路断言 +
 * dzweb /health HTTP 探测 + 策略 UI 帧 E2E
 * (等 Running -> 写 UI_INPUT -> 读 OUTPUT_UI 断言 -> PROCESS_CONTROL 停止 -> Stopped)
 * -> 定向 SHUTDOWN (md/td/webui) -> 各进程 Stopped -> 终止 master -> 清理。
 *
 * 另有交易接口生命周期 E2E (#440, `SmokeTdLifecycleTest`): dztd_ctp 未注册起步 ->
 * POST start 动态注册 -> process_config + Running -> 加账户 RTN_TD_CONFIG/注册表 ->
 * 带账户 DELETE 409 -> 删账户 -> DELETE 移除 -> master 重启不再拉起。
 *
 * 注意:
 * - Windows NamedSemaphore 为机器全局命名空间 ("dz.sem.<name>"), 与并行测试/dev 栈互扰,
 *   故启动前检测 dz.sem.dzevent 占用: 默认 GTEST_SKIP, DZ_SMOKE_STRICT=1 时 FAIL (CI 使用)。
 * - ctest 中本测试 RUN_SERIAL (见 apps/master/CMakeLists.txt)。
 */

#include "child_process.h"
#include "config.h"
#include "tests/frame_test_support.h"
#include "tests/td_config_fixture.h"

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/env.h>
#include <dztrader/core/path.h>
#include <dztrader/core/this_process.h>
#include <dztrader/types.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/process.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <dztrader/marketstore/market_db.h>
#include <dztrader/platform/strategy_io.h>
#include <dztrader/tdstore/schema_catalog.h>

#include <gtest/gtest.h>
#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/buffers_to_string.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <sys/types.h>
#endif

namespace dztrader {
namespace {

using namespace std::chrono_literals;
using master::Category;
using master::ChildProcess;
using master::ChildState;
using master::ProcessEntry;

/// Boost.Beast 的命名空间在 boost:: 下; 冒烟测试里只用两三个类型, 用别名缩短书写。
namespace beast = boost::beast;

/// smoke 夹具专用 admin 口令（**不得改回默认口令**，见 SetUp 内注释）。
///
/// 为什么不能用默认的 `88888888`：dzweb 启动时若检出 admin 仍在用系统默认口令
/// （`WebuiConfig::admin_password_is_default`），会经 `force_password_change_if_default()`
/// 置 `users.must_change_password=1`；此后 JWT advice 除白名单路径外对**所有** `/api/*`
/// 回 403 `{"code":"password_change_required"}`，WS 也由 `ws_auth` + `session_guard` 拒连。
/// 登录本身仍回 200（这是 `/health` 与本测试历史断言一直没暴露该问题的原因）。
/// 配置**非默认**口令 = 生产部署的实际形态，强制改密门禁不介入。
///
/// 长度必须 ≥ `webui::kMinPasswordLength`(12)，否则自助改密路径会回 400；本夹具不触发
/// 改密，但仍沿用同一口径避免将来加"改密"用例时踩坑。
constexpr const char* kSmokeAdminPassword = "smoke_test_admin_pw_253";

/// 事件通道/行情进程信号量是否已被占用 (机器全局命名空间)。
/// 存在 = dev 栈、其他测试实例或上次运行遗留的孤儿进程, 冒烟测试会与之互扰。
bool event_channel_semaphore_exists() {
#ifdef _WIN32
    for (const char* name : {"dz.sem.dzevent", "dz.sem.dzmd_ctp"}) {
        HANDLE h = OpenSemaphoreA(SEMAPHORE_ALL_ACCESS, FALSE, name);
        if (h != nullptr) {
            CloseHandle(h);
            return true;
        }
    }
    return false;
#else
    return false;  // POSIX 下暂不检测 (v1 目标平台 Windows)
#endif
}

bool smoke_strict() { return env::get("DZ_SMOKE_STRICT") == "1"; }

/// 写最小 webui.json（三处冒烟夹具共用；仅 listen / 日志级别 / JWT secret / 通知缓存
/// 容量按夹具不同）。admin 口令固定为 `kSmokeAdminPassword`（非系统默认口令），
/// 理由见该常量注释；写失败返回 false，调用方用 ASSERT_TRUE 给出上下文。
bool write_webui_config(const std::filesystem::path& configs_dir,
                        int port,
                        std::string_view listen,
                        std::string_view log_level,
                        std::string_view jwt_secret,
                        int notify_cache_size) {
    std::ofstream ofs(configs_dir / "webui.json");
    ofs << "{\"server\":{\"listen\":\"" << listen << "\",\"port\":" << port << "},"
        << "\"log\":{\"level\":\"" << log_level << "\",\"flush_on\":\"" << log_level << "\"},"
        << "\"auth\":{\"jwt_secret\":\"" << jwt_secret << "\",\"token_ttl_sec\":3600},"
        << "\"admin\":{\"username\":\"admin\",\"password\":\"" << kSmokeAdminPassword << "\"},"
        << "\"notify\":{\"cache_size\":" << notify_cache_size << "}}";
    return static_cast<bool>(ofs);
}

/// 按 pid 强杀 (等价于 run-dev -Stop 的 Stop-Process -Force)。
/// 不用 ChildProcess::terminate: 外部强杀后其 async_wait 状态回调不触发, 判定不可靠。
void force_kill_pid(uint32_t pid) {
#ifdef _WIN32
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (h == nullptr) {
        std::fprintf(stderr, "--- smoke: OpenProcess(TERMINATE) failed pid=%u err=%lu ---\n", pid,
                     GetLastError());
        return;
    }
    if (!TerminateProcess(h, 1)) {
        std::fprintf(stderr, "--- smoke: TerminateProcess failed pid=%u err=%lu ---\n", pid,
                     GetLastError());
    } else {
        std::fprintf(stderr, "--- smoke: TerminateProcess ok pid=%u ---\n", pid);
    }
    CloseHandle(h);
#else
    ::kill(static_cast<pid_t>(pid), SIGKILL);
#endif
}

/// 进程是否存活 (句柄 SIGNALED = 已死)
bool process_alive(uint32_t pid) {
#ifdef _WIN32
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (h == nullptr) {
        return false;
    }
    const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
#else
    if (::kill(static_cast<pid_t>(pid), 0) != 0) {
        return false;  // ESRCH: 进程不存在
    }
    // SIGKILL 后的进程在被父进程 waitpid 回收前以僵尸态存在, kill(pid,0) 仍成功;
    // 读 /proc/<pid>/stat 状态位, 'Z' 视为已死亡 (与 Windows 句柄语义对齐)
    std::ifstream statf("/proc/" + std::to_string(pid) + "/stat");
    if (statf) {
        std::string line;
        std::getline(statf, line);
        // stat 格式: <pid> (<comm>) <state> ...; comm 可含空格/括号, 取最后一个 ')' 后第 2 个字符
        const auto rparen = line.rfind(')');
        if (rparen != std::string::npos && rparen + 2 < line.size()) {
            return line[rparen + 2] != 'Z';
        }
    }
    return true;
#endif
}

/// basic 帧 (定长结构体 payload 紧跟 dztrader::FrameHeader, 无 ext 头): 无法按 JSON 解析。
/// 策略/交易链路会在事件通道产生此类帧 (TD_ORDER_REQ=dztrader::FRAME_TD_ORDER_REQ /
/// ORDER_REPORT=dztrader::FRAME_ORDER_REPORT), 混在 ext 帧里, drain 时只记摘要跳过 payload 解析。
/// 注意: PRELOAD_MD_SHM 不是 basic (ext-inst 头, 契约 SHM 通道配置), 见 drain_available
/// 中的显式分支; 只有 PRELOAD_EVENT_SHM 是 basic。
bool frame_is_basic_struct(dztrader::FrameType t) {
    switch (t) {
        case dztrader::FRAME_TD_ORDER_REQ:
        case dztrader::FRAME_TD_ORDER_CANCEL_REQ:
        case dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS:
        case dztrader::FRAME_PRELOAD_EVENT_SHM:
        case dztrader::FRAME_ORDER_REPORT:
        case dztrader::FRAME_TRADE_REPORT:
        case dztrader::FRAME_POSITION_INFO:
        case dztrader::FRAME_TRADING_ACCOUNT:
        case dztrader::FRAME_TICK:
            return true;
        default:
            return false;
    }
}

/// 文本拆行 (OUTPUT_UI 单帧可多行: md dump)
std::vector<std::string> split_text_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t pos = text.find('\n', start);
        if (pos == std::string::npos) {
            if (start < text.size()) {
                lines.push_back(text.substr(start));
            }
            break;
        }
        lines.push_back(text.substr(start, pos - start));
        start = pos + 1;
    }
    return lines;
}

struct DecodedFrame {
    dztrader::FrameType type{};
    std::string instance_id;  // 空 = 无 instance_id 帧
    nlohmann::json payload;   // 空 payload 帧 -> null
    std::string text;         // 变长文本 payload (OUTPUT_UI)
    bool has_payload{false};
};

/// 失败诊断: 打印 home 下某前缀日志文件的尾部 (master/md 的日志在 TearDown 删除前抢救)
void dump_log_tail(const std::filesystem::path& dir, const std::string& prefix, int lines) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& name = it->path().filename().string();
        if (!name.starts_with(prefix)) {
            continue;
        }
        std::ifstream ifs(it->path());
        if (!ifs) {
            continue;
        }
        std::vector<std::string> tail;
        std::string line;
        while (std::getline(ifs, line)) {
            tail.push_back(std::move(line));
            if (tail.size() > static_cast<size_t>(lines)) {
                tail.erase(tail.begin());
            }
        }
        std::fprintf(stderr, "--- %s (last %d lines) ---\n", name.c_str(), lines);
        for (const auto& l : tail) {
            std::fprintf(stderr, "  %s\n", l.c_str());
        }
    }
}

/// 一套最小 HTTP 响应 (裸 TCP 客户端用): 状态码 + JSON body。
///
/// 为什么不引入 drogon HTTP client: dzweb 的 REST 只用到 GET/POST + Bearer header +
/// JSON body, 加起来不到 100 行; 拉入 drogon 客户端会把一个测试目标绑到框架的
/// 连接池/定时器语义上, 反而更难断言"原始 HTTP 状态行"。drogon 侧行为由 webui 的
/// 单测覆盖, 这里只要端到端"真的能通"。
struct HttpResponse {
    int status = 0;       ///< 0 = 连接/发送/解析失败 (不是 HTTP 状态)
    std::string body;     ///< 原始 body (Content-Length 截取)
    nlohmann::json json;  ///< body 解析结果; 解析失败 = null
    bool json_ok = false;
    std::string error;  ///< status == 0 时的失败原因 (诊断用)

    bool ok(int want = 200) const { return status == want; }
};

/// 极简 HTTP/1.1 客户端 (GET/POST + 自定义 header + JSON body)。
///
/// 连接语义: 每次调用独立建连、`Connection: close`、读到 EOF —— 与 `http_get_health`
/// 的单次探测同型, 不维护连接池 (REST 断言之间没有性能要求)。
class HttpClient {
public:
    HttpClient(boost::asio::io_context& ioc, int port)
        : ioc_(ioc),
          port_(port) {}

    /// GET; @param bearer 非空则带 `Authorization: Bearer <token>`
    HttpResponse get(const std::string& path, const std::string& bearer = {}) {
        return request("GET", path, {}, bearer);
    }

    /// POST JSON; @param body 已序列化的 JSON 文本
    HttpResponse post(const std::string& path,
                      const std::string& body,
                      const std::string& bearer = {}) {
        return request("POST", path, body, bearer);
    }

    /// DELETE（无 body，忽略请求体：契约 rest §2.9.7 的账户删除 / §2.10 的接口移除）
    HttpResponse del(const std::string& path, const std::string& bearer = {}) {
        return request("DELETE", path, {}, bearer);
    }

private:
    HttpResponse request(const std::string& method,
                         const std::string& path,
                         const std::string& body,
                         const std::string& bearer) {
        HttpResponse resp;
        boost::system::error_code ec;
        boost::asio::ip::tcp::resolver resolver(ioc_);
        const auto results = resolver.resolve("127.0.0.1", std::to_string(port_), ec);
        if (ec || results.empty()) {
            resp.error = "resolve failed: " + ec.message();
            return resp;
        }
        boost::asio::ip::tcp::socket sock(ioc_);
        sock.connect(*results.begin(), ec);
        if (ec) {
            resp.error = "connect failed: " + ec.message();
            return resp;
        }
        std::string req = method + " " + path + " HTTP/1.1\r\n";
        req += "Host: 127.0.0.1\r\n";
        req += "Connection: close\r\n";
        if (!bearer.empty()) {
            req += "Authorization: Bearer " + bearer + "\r\n";
        }
        if (method == "POST") {
            req += "Content-Type: application/json\r\n";
            req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        }
        req += "\r\n";
        req += body;
        boost::asio::write(sock, boost::asio::buffer(req), ec);
        if (ec) {
            resp.error = "write failed: " + ec.message();
            return resp;
        }
        // 读到 EOF (Connection: close) —— 服务端正常关闭时 read 以 EOF 收尾
        std::string raw;
        boost::system::error_code read_ec;
        char chunk[4096];
        while (true) {
            const std::size_t n = sock.read_some(boost::asio::buffer(chunk), read_ec);
            raw.append(chunk, n);
            if (read_ec) {
                break;  // eof / 连接关闭: body 已读全
            }
        }
        if (raw.empty()) {
            resp.error = "empty response";
            return resp;
        }
        // 状态行: "HTTP/1.1 200 OK"
        const std::size_t line_end = raw.find("\r\n");
        const std::string status_line = raw.substr(0, line_end);
        const std::size_t sp = status_line.find(' ');
        if (sp == std::string::npos) {
            resp.error = "malformed status line: " + status_line;
            return resp;
        }
        resp.status = std::atoi(status_line.c_str() + sp + 1);
        // body = headers 之后; 有 Content-Length 时按它截断 (头部大小写不敏感)
        const std::size_t hdr_end = raw.find("\r\n\r\n");
        if (hdr_end == std::string::npos) {
            resp.error = "no header terminator";
            resp.status = 0;
            return resp;
        }
        resp.body = raw.substr(hdr_end + 4);
        const std::size_t cl_pos = find_header(raw, "content-length");
        if (cl_pos != std::string::npos) {
            const std::size_t value_begin = raw.find(':', cl_pos);
            const std::string_view value(raw.data() + value_begin + 1,
                                         raw.find("\r\n", value_begin) - (value_begin + 1));
            const auto length = static_cast<std::size_t>(std::atoll(std::string(value).c_str()));
            if (length < resp.body.size()) {
                resp.body.resize(length);
            }
        }
        try {
            resp.json = nlohmann::json::parse(resp.body);
            resp.json_ok = true;
        } catch (const std::exception&) {
            // 非 JSON body (例如 /health 的 "ok") 不算错误: 调用方按需检查
        }
        return resp;
    }

    /// 在原始响应里查 header (大小写不敏感), 返回 header 名起始位置; 未找到 = npos。
    static std::size_t find_header(const std::string& raw, std::string_view name) {
        std::size_t pos = 0;
        while ((pos = raw.find("\r\n", pos)) != std::string::npos) {
            pos += 2;
            if (raw.size() - pos < name.size()) {
                return std::string::npos;
            }
            bool match = true;
            for (std::size_t i = 0; i < name.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(raw[pos + i])) !=
                    std::tolower(static_cast<unsigned char>(name[i]))) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return pos;
            }
        }
        return std::string::npos;
    }

    boost::asio::io_context& ioc_;
    int port_ = 0;
};

/// 最小 WebSocket 客户端 (Boost.Beast, header-only; 已实测与本 target 的
/// `Boost::boost` 传递依赖一起编译+链接通过)。
///
/// 用**同步** API: 冒烟测试的断言节奏是"发一个请求 → 轮询等一条消息", 同步 read 配上
/// `wait_until` 的轮询谓词已经够用, 且不引入 Beast 的异步完成令牌与 io_context 生命
/// 周期的耦合。读一帧只解析 envelope 的 `type` (契约 webui-ws §1/§2), payload 交给
/// 调用方按需取。
class WsClient {
public:
    WsClient(boost::asio::io_context& ioc, int port)
        : ioc_(ioc),
          port_(port) {}

    ~WsClient() { close(); }

    WsClient(const WsClient&) = delete;
    WsClient& operator=(const WsClient&) = delete;

    /// 建连 + 握手。`/ws?token=<jwt>` (契约 webui-ws §1)。
    bool connect(const std::string& token) {
        boost::system::error_code ec;
        boost::asio::ip::tcp::resolver resolver(ioc_);
        const auto results = resolver.resolve("127.0.0.1", std::to_string(port_), ec);
        if (ec || results.empty()) {
            error_ = "resolve failed: " + ec.message();
            return false;
        }
        stream_ = std::make_unique<beast::websocket::stream<beast::tcp_stream>>(ioc_);
        // 注意: expires_after 只对**异步**操作生效。Beast 文档明写
        // "Timeouts are not available when performing blocking calls"
        // (boost/beast/core/basic_stream.hpp 的 Blocking I/O 段), 下面用的是同步
        // connect/handshake/read, 所以本类**没有**真正的超时——失败靠 ctest 的
        // TIMEOUT 兜底(见 apps/master/CMakeLists.txt), 不靠这里的任何时长参数。
        stream_->next_layer().connect(*results.begin(), ec);
        if (ec) {
            error_ = "connect failed: " + ec.message();
            return false;
        }
        // Host 头必须带端口: drogon 的 WS 路由按 path+query 匹配, 但握手校验 Host
        const std::string host = "127.0.0.1:" + std::to_string(port_);
        const std::string target = "/ws?token=" + token;
        stream_->handshake(host, target, ec);
        if (ec) {
            error_ = "handshake failed: " + ec.message();
            return false;
        }
        connected_ = true;
        return true;
    }

    /// 读一条完整消息（**无限期阻塞**直到收到消息或连接关闭）。关闭/错误 = nullopt。
    ///
    /// @param timeout_ms **当前不生效**，保留是为了将来切异步读时直接可用：
    ///        Beast 的同步读不触发 `expires_after`（见 `connect` 内的说明）。调用方
    ///        因此不能靠它做"短超时轮询"——`pump_ws` 的返回值只表示"是否读到了一条"，
    ///        "读不到"会一直阻塞，由 ctest TIMEOUT 兜底为失败（而不是假绿）。
    std::optional<nlohmann::json> read_message(int timeout_ms) {
        (void)timeout_ms;  // 同步读不生效（见上）；保留参数便于将来切异步读
        if (!connected_) {
            return std::nullopt;
        }
        beast::flat_buffer buffer;
        boost::system::error_code ec;
        stream_->read(buffer, ec);
        if (ec) {
            error_ = "read failed: " + ec.message();
            return std::nullopt;
        }
        const std::string text = beast::buffers_to_string(buffer.data());
        try {
            return nlohmann::json::parse(text);
        } catch (const std::exception& e) {
            error_ =
                std::string("non-json ws message: ") + e.what() + " | text=" + text.substr(0, 200);
            return nlohmann::json{{"type", "__unparsable__"}, {"raw", text.substr(0, 200)}};
        }
    }

    void close() {
        if (!stream_) {
            return;
        }
        if (connected_) {
            boost::system::error_code ignored;
            stream_->close(beast::websocket::close_reason(beast::websocket::close_code::normal),
                           ignored);
            connected_ = false;
        }
        boost::system::error_code ignored;
        stream_->next_layer().socket().close(ignored);
        stream_.reset();
    }

    const std::string& error() const { return error_; }

private:
    boost::asio::io_context& ioc_;
    int port_ = 0;
    std::unique_ptr<beast::websocket::stream<beast::tcp_stream>> stream_;
    bool connected_ = false;
    std::string error_;
};

/// 冒烟夹具共用基座：临时 home / master 句柄 + 事件通道 / 轮询等待 / REST 原语。
///
/// 抽出的目的（#440）：主冒烟用例与交易接口生命周期 E2E 共用同一套「打开事件通道 →
/// 排空帧 → 轮询等待 → REST 登录 / 读端点」基础设施，不复制第二份实现。派生类负责
/// SetUp/TearDown 与用例本体的断言。
class SmokeFixtureBase : public ::testing::Test {
protected:
    /// 打开事件通道 writer/reader (master 启动后创建通道)。
    /// 5ms 快速轮询: 通道在 master 初始化时创建、早于子进程 spawn, 因此成功打开通常
    /// 早于策略启动; 但"打开即保证早于策略启动"并非硬契约 —— 极端调度下仍可能错过
    /// 一次性的 `策略就绪：` 横幅, 故就绪断言失败时输出已收 OUTPUT_UI 行供诊断。
    bool open_event_channel() {
        for (int i = 0; i < 4000; ++i) {  // 20s
            try {
                auto meta = shm::ChannelMeta::open_only(shm::channel_name("dzevent"), paths::shm());
                writer_ = std::make_unique<shm::MultiWriter>(shm::MultiWriter::create(
                    std::make_shared<shm::ChannelMeta>(std::move(meta)), "smoke_writer"));
                reader_ = std::make_unique<shm::Reader>(
                    shm::Reader::create(shm::channel_name("dzevent"), paths::shm(),
                                        "smoke_reader_" + std::to_string(this_process::pid())));
                return true;
            } catch (const std::exception&) {
                ioc_.run_for(5ms);  // 保持 io_context 推进 (子进程 spawn/管道回调)
            }
        }
        return false;
    }

    /// 写 QUERY_FULL_SNAPSHOT：master 重推 process_config + 各进程状态，网关重推自身
    /// 配置（契约 process / td-config 的"快照"响应），可作 wait_until 的周期性触发器。
    void send_full_snapshot_query() {
        if (!writer_) {
            return;
        }
        // 刷新订阅者快照: writer 创建时的快照可能早于 master 注册订阅者
        // (CI 负载下 master 拉起子进程更慢), 过期快照会漏唤醒目标进程
        writer_->refresh_subscribers();
        if (writer_->write_ext_frame(dztrader::FRAME_QUERY_FULL_SNAPSHOT, nullptr, 0)) {
            writer_->notify_subscribers();
        }
    }

    /// 排空 reader 当前可读的全部帧 (非阻塞), 并记录摘要用于失败诊断
    std::vector<DecodedFrame> drain_available(shm::Reader& reader) {
        std::vector<DecodedFrame> out;
        for (int i = 0; i < 256; ++i) {
            const auto* frame = reader.next_frame();
            if (!frame) {
                break;
            }
            shm::FrameView view(frame);
            DecodedFrame df;
            df.type = view.type();
            std::string summary = std::to_string(static_cast<int>(df.type));
            if (df.type == dztrader::FRAME_ACCOUNT_STATUS &&
                view.frame_size() >=
                    sizeof(dztrader::FrameHeader) + sizeof(dztrader::AccountStatus)) {
                // 账户状态 basic 广播帧 (契约 account-status): 定长 payload, 无扩展头,
                // 拷出累积 (帧指针在下次 next_frame 失效)
                dztrader::AccountStatus status;
                std::memcpy(&status, &view.payload<dztrader::AccountStatus>(), sizeof(status));
                account_status_frames_.push_back(status);
                summary += " acct=" + std::string(status.account_id) +
                           " gw=" + std::string(status.gateway_name) +
                           " state=" + std::to_string(static_cast<int>(status.state));
            } else if (df.type == dztrader::FRAME_UI_INPUT) {
                // 测试自身写出的 UI_INPUT 文本帧 (广播介质对所有读者可见): 非 JSON,
                // 只记摘要, 不进策略输出断言集合
                df.instance_id = std::string(view.ext_inst_id());
                const auto size = view.ext_inst_payload_size();
                df.text.assign(reinterpret_cast<const char*>(view.ext_inst_payload()), size);
                summary += " inst=" + df.instance_id + " ui_input=" + df.text;
            } else if (df.type == dztrader::FRAME_OUTPUT_UI) {
                // 策略上行文本帧 (契约 strategy: 变长 UTF-8 文本, 无固定 schema, 不是 JSON):
                // 只收 instance_id 属于已知策略的帧 (身份边界断言), 拷出累积供 UI E2E 断言
                df.instance_id = std::string(view.ext_inst_id());
                const auto size = view.ext_inst_payload_size();
                df.text.assign(reinterpret_cast<const char*>(view.ext_inst_payload()), size);
                if (!expected_ui_instances_.contains(df.instance_id)) {
                    ++unexpected_ui_instance_count_;
                    summary += " unexpected_ui_instance=" + df.instance_id;
                } else {
                    ui_frames_.push_back(df.text);
                    for (auto& line : split_text_lines(df.text)) {
                        ui_lines_.push_back(std::move(line));
                    }
                }
                summary += " inst=" + df.instance_id + " text=" + df.text;
            } else if (df.type == dztrader::FRAME_PRELOAD_MD_SHM) {
                // 《帧契约：SHM 通道配置》: PRELOAD_MD_SHM 是 ext-inst 帧 (instance_id =
                // 行情通道名), payload = struct dztrader::ShmPreload (非 JSON); 与 basic 的
                // PRELOAD_EVENT_SHM 布局不同, 不能按 basic 跳过, 也不能当 JSON 解析。
                df.instance_id = std::string(view.ext_inst_id());
                summary += " preload_md inst=" + df.instance_id;
                if (view.ext_inst_payload_size() >= sizeof(dztrader::ShmPreload)) {
                    dztrader::ShmPreload params{};
                    std::memcpy(&params, view.ext_inst_payload(), sizeof(params));
                    summary += " pages=" + std::to_string(params.pages) +
                               " bytes=" + std::to_string(params.bytes);
                } else {
                    summary += " short_payload";
                }
            } else if (frame_is_basic_struct(df.type)) {
                summary += " basic";
            } else if (dztrader::test::frame_has_instance_id(df.type)) {
                df.instance_id = std::string(view.ext_inst_id());
                summary += " inst=" + df.instance_id;
                const auto size = view.ext_inst_payload_size();
                if (size > 0) {
                    const auto* data = reinterpret_cast<const char*>(view.ext_inst_payload());
                    try {
                        df.payload = nlohmann::json::parse(data, data + size);
                        df.has_payload = true;
                    } catch (const std::exception&) {
                        summary += " undecodable_json";  // 布局错配/非 JSON: 只诊断不中断
                    }
                }
            } else {
                const auto size = view.ext_payload_size();
                if (size > 0) {
                    const auto* data = reinterpret_cast<const char*>(view.ext_payload());
                    try {
                        df.payload = nlohmann::json::parse(data, data + size);
                        df.has_payload = true;
                    } catch (const std::exception&) {
                        summary += " undecodable_json";
                    }
                }
            }
            if (df.has_payload) {
                summary += " payload=" + df.payload.dump();
            }
            frame_summary_.push_back(std::move(summary));
            out.push_back(std::move(df));
        }
        return out;
    }

    /// 轮询 + 驱动 io_context 直到谓词满足或超时。
    /// trigger 每 500ms 重发一次 (读者从通道尾部起步, 一次性启动帧可能早于
    /// reader 打开而错过; 用快照/SET 类触发帧周期性重发保证至少一次落在打开之后)
    template <typename Pred, typename Trigger>
    bool wait_until(Pred pred, int timeout_ms, Trigger trigger, int interval_ms = 100) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        int ticks = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            if (pred()) {
                return true;
            }
            if (++ticks % 5 == 0) {
                trigger();
            }
            ioc_.run_for(std::chrono::milliseconds(interval_ms));
        }
        return pred();
    }

    /// dzweb /health 探测: 裸 TCP GET, 200 即健康 (不引入 drogon HTTP 客户端依赖)
    bool http_get_health() {
        boost::system::error_code ec;
        boost::asio::ip::tcp::resolver resolver(ioc_);
        const auto results = resolver.resolve("127.0.0.1", std::to_string(webui_port_), ec);
        if (ec || results.empty()) {
            return false;
        }
        boost::asio::ip::tcp::socket sock(ioc_);
        sock.connect(*results.begin(), ec);
        if (ec) {
            return false;
        }
        const std::string req = "GET /health HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
        boost::asio::write(sock, boost::asio::buffer(req), ec);
        if (ec) {
            return false;
        }
        std::string resp;
        boost::asio::read_until(sock, boost::asio::dynamic_buffer(resp), "\r\n", ec);
        // read_until 服务器先关连接时以 EOF 结束 (ec 非 0 但 resp 可能已有状态行)
        return resp.starts_with("HTTP/1.1 200") || resp.starts_with("HTTP/1.0 200");
    }

    /// REST 登录并缓存 token (`POST /api/login`)。成功返回 true 且设置 auth_token_。
    /// 断言口径 (AC1-2): 200 且响应含非空 `token`。
    bool login() {
        HttpClient http(ioc_, webui_port_);
        const nlohmann::json body = {{"username", "admin"}, {"password", kSmokeAdminPassword}};
        const HttpResponse resp = http.post("/api/login", body.dump());
        if (!resp.ok()) {
            fprintf(stderr, "--- smoke: login failed | status=%d error=\"%s\" body=%s ---\n",
                    resp.status, resp.error.c_str(), resp.body.c_str());
            return false;
        }
        if (!resp.json_ok || !resp.json.contains("token") || !resp.json["token"].is_string() ||
            resp.json["token"].get<std::string>().empty()) {
            fprintf(stderr, "--- smoke: login response without token | body=%s ---\n",
                    resp.body.c_str());
            return false;
        }
        auth_token_ = resp.json["token"].get<std::string>();
        return true;
    }

    /// 带 Bearer token 的 GET, 断言 200 且 body 是 JSON (失败信息带 path/status/body)。
    std::optional<nlohmann::json> api_get_json(const std::string& path) {
        HttpClient http(ioc_, webui_port_);
        const HttpResponse resp = http.get(path, auth_token_);
        if (!resp.ok()) {
            fprintf(stderr, "--- smoke: GET %s failed | status=%d error=\"%s\" body=%s ---\n",
                    path.c_str(), resp.status, resp.error.c_str(), resp.body.c_str());
            return std::nullopt;
        }
        if (!resp.json_ok) {
            fprintf(stderr, "--- smoke: GET %s non-json body=%s ---\n", path.c_str(),
                    resp.body.c_str());
            return std::nullopt;
        }
        return resp.json;
    }

    // ── 成员 ────────────────────────────────────────────────────────────

    std::filesystem::path home_;
    std::filesystem::path out_dir_;
    std::filesystem::path master_exe_;
    std::optional<std::string> orig_home_;
    int webui_port_ = 0;
    boost::asio::io_context ioc_;
    std::shared_ptr<ChildProcess> master_;
    std::unique_ptr<shm::Reader> reader_;
    std::unique_ptr<shm::MultiWriter> writer_;
    std::vector<std::string> frame_summary_;
    /// 策略 OUTPUT_UI 帧与拆行后的文本 (UI E2E 断言用)
    std::vector<std::string> ui_frames_;
    std::vector<std::string> ui_lines_;
    /// 允许出现 OUTPUT_UI 的策略 ID 集合 (身份边界回归; 默认 stg_demo)
    std::set<std::string> expected_ui_instances_{"stg_demo"};
    /// instance_id 不在 expected_ui_instances_ 内的 OUTPUT_UI 帧数 (身份边界回归)
    std::size_t unexpected_ui_instance_count_ = 0;
    /// 契约 account-status: 排空中捕获的 dztrader::FRAME_ACCOUNT_STATUS 账户状态帧 payload
    /// (帧指针会失效, 拷出)
    std::vector<dztrader::AccountStatus> account_status_frames_;
    /// REST 登录后的 JWT (login() 填充; REST 读端点与 WS 建连共用)
    std::string auth_token_;
};

class SmokeTest : public SmokeFixtureBase {
protected:
    /// stg_demo 可执行路径 (注册帧 1a 的入口; 初始 dztraderd.json 的 strategy 数组为空)
    std::filesystem::path strategy_exe_;

    void SetUp() override {
        // 冲突检测 (NamedSemaphore 机器全局): 开发机跑着 dev 栈时 Skip 不误报;
        // CI 设 DZ_SMOKE_STRICT=1, 冲突即失败 (防止冒烟被静默跳过造成假绿)
        if (event_channel_semaphore_exists()) {
            if (smoke_strict()) {
                FAIL() << "dz.sem.dzevent already exists (dev stack running?) - DZ_SMOKE_STRICT=1";
                return;
            }
            GTEST_SKIP() << "dz.sem.dzevent already exists (dev stack running?); "
                            "set DZ_SMOKE_STRICT=1 to fail instead of skip";
        }

        home_ = std::filesystem::temp_directory_path() /
                ("dz_smoke_" + std::to_string(this_process::pid()));
        std::error_code ec;
        std::filesystem::remove_all(home_, ec);
        std::filesystem::create_directories(home_ / "configs", ec);
        ASSERT_FALSE(ec) << "create temp home failed: " << ec.message();
        orig_home_ = env::get("DZTRADER_HOME");
        env::set("DZTRADER_HOME", home_.string());

        // 测试 exe 在 <out>/tests/, master/网关/策略 exe 在 <out>/
        out_dir_ = this_process::exe_dir().parent_path();

        // 最小 dztraderd.json: 注册 dzmd_ctp + dztd_ctp + dzweb (strategy 数组留空,
        // stg_demo 由 1a 的 REQUEST_STRATEGY_REGISTER 帧动态注册, 契约 process)
        // (网关段模板与 ProcessControlFrameTest 一致; td/webui 段见 config.cpp parse_master_json)
        // 不写 configs/dzmd_ctp.json: 顺带回归"配置缺失自愈"路径 (历史崩溃 bug, td 侧
        // TdConfig::load 对缺失文件走 exists 短路, 冒烟由 md 覆盖共享模式即可)。
        // auto_login 段同样缺失, 但仍有内置默认排程 (契约 auto-login): 调度不随配置缺失而
        // 停摆, 08:55 / 20:55 的登录尝试在 no_current_broker 处被拒 (无经纪商配置), 不建
        // 会话; 自动调度非用户发起, 故只留一条 WARN、不发 NOTIFY_UI。因此「无会话拒单」
        // 闭环与测试恰好运行在哪个时刻无关 —— 不必为 md 写配置文件 (那会牺牲整文件缺失的
        // 覆盖)。注意 AutoLoginConfig::load 在 md 构造里最后执行, 会把归一后的默认表
        // 材料化写回 dzmd_ctp.json: 文件在 md 启动后**会**出现, 但 md/log/shm 三个 section
        // 的 load 都在它之前, 已经完整走过"整文件缺失"分支, 回归意图不受影响。
        // 约束: 后续断言**不得**假设 dzmd_ctp.json 仍缺失 —— 材料化会在 md 启动后创建它。
        // td 侧则必须显式关闭 (见下方 dztd_ctp.json): 其默认排程在 08:45 / 20:45 会走到
        // no_frontends 拒绝并**无条件**发 NOTIFY_UI 错误通知, 与"从不连接"的前提表述冲突。
        // 策略: exe 名即策略ID (stg_demo), 注册帧只登记 exe/md_source (ID/kind 由 exe 派生);
        // 常驻策略不传 args (不再有 CLI 模式), md_source 必填且 ready 后 master 才拉起策略
        {
            strategy_exe_ = out_dir_ /
                            "stg_demo"
#ifdef _WIN32
                            ".exe"
#endif
                ;
            nlohmann::json cfg = {
                {"log", nlohmann::json::object()},
                {"master", nlohmann::json::object()},
                {"shm",
                 {{"meta_file_size", 1048576},
                  {"event",
                   {{"page_size_mb", 1},
                    {"preload_points", nlohmann::json::object()},
                    {"check_interval_min", 5},
                    {"check_pages", 1},
                    {"check_bytes", 0}}}}},
                {"md",
                 {{"dzmd_ctp",
                   {{"args", nlohmann::json::array()},
                    {"env", nlohmann::json::object()},
                    {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}},
                    {"display_name", "CTP行情"}}}}},
                {"td",
                 {{"dztd_ctp",
                   {{"args", nlohmann::json::array()},
                    {"env", nlohmann::json::object()},
                    {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}},
                    {"display_name", "CTP交易"}}}}},
                {"webui",
                 {{"args", nlohmann::json::array()},
                  {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}}},
                {"strategy", nlohmann::json::array()},
            };
            std::ofstream ofs(home_ / "configs" / "dztraderd.json");
            ofs << cfg.dump();
            ASSERT_TRUE(static_cast<bool>(ofs)) << "write dztraderd.json failed";
        }

        // dzweb 配置: 随机高位端口 (避免与 dev 栈/其他实例冲突; 机器全局端口空间)
        webui_port_ = 20000 + (this_process::pid() % 30000);
        // admin 口令**必须是 kSmokeAdminPassword（非系统默认口令）**，理由见该常量注释：
        // 用默认的 88888888 会让 dzweb 启动即置 must_change_password=1，之后所有 /api/*
        // 与 WS 都被 403 password_change_required 拦住（#253 实测）。别改回默认值。
        ASSERT_TRUE(write_webui_config(home_ / "configs", webui_port_, "0.0.0.0", "info",
                                       "smoke_test_secret", 100))
            << "write webui.json failed";

        // dztd_ctp 配置: 空账户闭环 — 配置账户 CTP001 但从不连接, 会话懒创建于 connect
        // 不会发生; 下单走 no_session 拒单回报。
        // auto_login 段**显式关闭** (#390-2): 网关内置默认排程装好即启用, 08:45 / 20:45
        // 会自动 connect_account_by_id。本夹具的账户没有前置地址, 那条路径在
        // no_frontends 处拒绝 (不建会话、不崩), 「无会话拒单」闭环本身仍成立, 但会多发
        // 一条 NOTIFY_UI 错误通知, 且"从不连接"的表述依赖测试恰好不在登录时点运行 ——
        // 显式关闭让闭环与运行时刻解耦。enabled=false 时调度器不触发任何动作。
        // 形态不手写: 走 apps/ctp/tests/td_config_fixture.h（单一真相源 = TdConfig::to_json）。
        // #251 把连接参数移入账户 ext 后，手写旧形态会让 dztd_ctp 启动即 CRITICAL 退出、
        // 冒烟超时；夹具让形状变更在构造它的测试 target 编译期就红。
        {
            dztrader::test::TdConfigSeed seed;
            seed.account_id = "CTP001";
            seed.account_name = "冒烟账户";
            seed.password = "";
            // 夹具只产 {"td": ...} (td section 的真相源), auto_login 是文件外层 section,
            // 在此合并。关闭自动登录只能靠 enabled=false —— 空表语义已改为「回落默认」
            // (#390-2), 少写 enabled 就等于启用网关默认排程; schedules 显式给空数组只是
            // 表达"不该有运维自定义时段", 网关加载时仍会归一为内置默认表并写回文件
            // (契约 auto-login「持久化与默认值」), 不影响 enabled=false 的关闭效果。
            auto cfg = dztrader::test::make_td_config_json(seed);
            cfg["auto_login"] = {{"enabled", false}, {"schedules", nlohmann::json::array()}};
            std::ofstream ofs(home_ / "configs" / "dztd_ctp.json");
            ofs << cfg.dump();
            ASSERT_TRUE(static_cast<bool>(ofs)) << "write dztd_ctp.json failed";
        }

        // master 可执行文件: 测试 exe 在 <out>/tests/, master 在 <out>/
        master_exe_ = out_dir_ /
                      "dztraderd"
#ifdef _WIN32
                      ".exe"
#endif
            ;

        ProcessEntry entry;
        entry.name = "dztraderd";
        entry.category = Category::GatewayMd;  // 类别不影响 ChildProcess 行为 (仅日志/命名)
        entry.exe = master_exe_;
        master_ = ChildProcess::create(ioc_, std::move(entry));
        boost::system::error_code spawn_ec;
        ASSERT_TRUE(master_->start(spawn_ec))
            << "master spawn failed | exe=" << master_exe_.string() << " error=\""
            << spawn_ec.message() << "\"";
    }

    void TearDown() override {
        // 断言提前失败时策略/网关可能仍在跑: 经事件通道补发定向 SHUTDOWN, 给 master
        // 一个回收窗口, 避免常驻 stg_demo 成为占全局信号量的孤儿进程 (Windows 还会
        // 阻塞临时 home 删除)。成功路径测试已自行停止策略, 不重复付出等待成本。
        if (::testing::Test::HasFailure() && writer_ && master_ && master_->pid() != 0 &&
            process_alive(static_cast<uint32_t>(master_->pid()))) {
            for (const char* target : {"stg_demo", "dzmd_ctp", "dztd_ctp", "dzweb"}) {
                platform::write_ext_inst_raw(*writer_, dztrader::FRAME_SHUTDOWN, target);
            }
            writer_->notify_subscribers();
            ioc_.run_for(1500ms);
        }
        reader_.reset();
        writer_.reset();
        // 兜底: 断言提前失败时 master 可能还活着 (A5 的强杀没走到), 按 liveness 清理
        // pid 必须非 0: spawn 失败时 pid()==0, Linux 下 kill(0, SIGKILL) 会
        // 误杀整个进程组 (含 ctest 自身), 只清理真实存活进程
        if (master_ && master_->pid() != 0 &&
            process_alive(static_cast<uint32_t>(master_->pid()))) {
            force_kill_pid(static_cast<uint32_t>(master_->pid()));
            ioc_.run_for(1s);
        }
        master_.reset();
        if (::testing::Test::HasFailure()) {
            std::fprintf(stderr, "--- smoke test: frames received ---\n");
            for (const auto& s : frame_summary_) {
                std::fprintf(stderr, "  %s\n", s.c_str());
            }
            std::fprintf(stderr, "--- smoke test: process logs ---\n");
            dump_log_tail(home_ / "logs", "dztraderd_", 40);
            dump_log_tail(home_ / "logs", "dzmd_ctp_", 40);
        }
        if (orig_home_) {
            env::set("DZTRADER_HOME", *orig_home_);
        } else {
            env::unset("DZTRADER_HOME");
        }
        std::error_code ec;
        if (env::get("DZ_SMOKE_KEEP_HOME") != "1") {
            std::filesystem::remove_all(home_, ec);
        } else {
            std::fprintf(stderr, "--- smoke test: kept temp home for diagnosis: %s ---\n",
                         home_.string().c_str());
        }
    }

    /// 写 UI_INPUT 文本命令给策略 (定向帧, instance_id = 裸策略 ID)
    bool send_ui_input(std::string_view command, std::string_view strategy = "stg_demo") {
        writer_->refresh_subscribers();  // 防过期订阅者快照漏唤醒策略
        const std::string instance(strategy);
        const bool ok =
            writer_->write_ext_inst_frame(dztrader::FRAME_UI_INPUT, instance.c_str(),
                                          reinterpret_cast<const std::byte*>(command.data()),
                                          static_cast<uint32_t>(command.size()));
        if (ok) {
            writer_->notify_subscribers();
        }
        return ok;
    }

    /// 写 REQUEST_PROCESS_CONTROL (Start/Stop/Remove; config 缺省 nullopt).
    bool send_process_control(platform::ProcessAction action, std::string_view target) {
        platform::ProcessControlReq req{
            .action = action, .target = std::string(target), .config = std::nullopt};
        const bool ok =
            platform::write_ext_json(*writer_, dztrader::FRAME_REQUEST_PROCESS_CONTROL, req);
        if (ok) {
            writer_->notify_subscribers();
        }
        return ok;
    }

    /// OUTPUT_UI 已收文本行中是否存在 "prefix 开头且含 needle" 的行 (只断言稳定锚点)
    bool saw_ui_line(std::string_view prefix, std::string_view needle) const {
        for (const auto& line : ui_lines_) {
            if (line.starts_with(prefix) && line.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    /// wait_until 谓词: 先排空事件通道, 再检查 OUTPUT_UI 行
    bool pump_and_saw_ui_line(std::string_view prefix, std::string_view needle) {
        (void)drain_available(*reader_);
        return saw_ui_line(prefix, needle);
    }

    /// 失败诊断: 已收 OUTPUT_UI 全文
    std::string dump_ui_lines() const {
        std::string out = "--- OUTPUT_UI lines ---\n";
        for (const auto& line : ui_lines_) {
            out += "  " + line + "\n";
        }
        return out;
    }

    /// 最近一条以 prefix 开头的 OUTPUT_UI 行 (用于"最新一条"类断言)
    std::optional<std::string> last_ui_line(std::string_view prefix) const {
        for (auto it = ui_lines_.rbegin(); it != ui_lines_.rend(); ++it) {
            if (it->starts_with(prefix)) {
                return *it;
            }
        }
        return std::nullopt;
    }

    /// 最近一条以 prefix 开头的 OUTPUT_UI 行是否含 needle
    bool last_line_contains(std::string_view prefix, std::string_view needle) const {
        const auto line = last_ui_line(prefix);
        return line.has_value() && line->find(needle) != std::string::npos;
    }

    /// 最近一条「开仓限价单已发送：」行的委托号 (nullopt = 未找到/解析失败)
    std::optional<int64_t> last_ui_order_id() const {
        constexpr std::string_view kPrefix = "开仓限价单已发送：";
        constexpr std::string_view kIdPrefix = "委托号 ";
        for (auto it = ui_lines_.rbegin(); it != ui_lines_.rend(); ++it) {
            if (!it->starts_with(kPrefix)) {
                continue;
            }
            const auto pos = it->find(kIdPrefix);
            if (pos == std::string::npos) {
                return std::nullopt;
            }
            std::size_t i = pos + kIdPrefix.size();
            int64_t value = 0;
            bool any = false;
            while (i < it->size() && (*it)[i] >= '0' && (*it)[i] <= '9') {
                value = value * 10 + ((*it)[i] - '0');
                ++i;
                any = true;
            }
            return any ? std::optional<int64_t>(value) : std::nullopt;
        }
        return std::nullopt;
    }

    /// 策略库落库断言 (#1015 S4 / 契约 strategy「策略 I/O 持久化与订阅」):
    /// `paths::strategy_db()` 指向临时 home 的 `db/strategy.db` 且已由 master 启动期建库
    /// (`user_version == kStrategySchemaVersion`, `journal_mode=wal`, `strategy_io` 表与
    /// 两个索引齐全); 指定策略已有 `direction=in content="info"` 与
    /// `direction=out` 含 `策略身份：` + `策略 ID <id>` 的记录, strategy_id 正确、ts 为正整数。
    /// 返回空串 = 通过，否则为失败描述 (便于 wait_until 轮询与 ASSERT 输出)。
    std::string check_strategy_io_db(std::string_view strategy_id) {
        const std::filesystem::path db_path = paths::strategy_db();
        const std::filesystem::path expected = home_ / "db" / "strategy.db";
        if (db_path != expected) {
            return "paths::strategy_db() = " + db_path.string() + " != " + expected.string();
        }
        std::error_code ec;
        if (!std::filesystem::exists(db_path, ec) || ec) {
            return "strategy db missing: " + db_path.string();
        }
        try {
            SQLite::Database db(db_path.string(), SQLite::OPEN_READONLY);
            const std::string mode = db.execAndGet("PRAGMA journal_mode").getString();
            if (mode != "wal") {
                return "journal mode " + mode + " != wal";
            }
            const int version = db.execAndGet("PRAGMA user_version").getInt();
            if (version != platform::kStrategySchemaVersion) {
                return "schema version " + std::to_string(version) +
                       " != " + std::to_string(platform::kStrategySchemaVersion);
            }
            for (const char* object :
                 {"strategy_io", "idx_strategy_io_sid_id", "idx_strategy_io_ts"}) {
                SQLite::Statement stmt(db, "SELECT COUNT(*) FROM sqlite_master WHERE name = ?");
                stmt.bind(1, std::string(object));
                stmt.executeStep();
                if (stmt.getColumn(0).getInt() != 1) {
                    return std::string("missing strategy db object: ") + object;
                }
            }
            const std::string sid(strategy_id);
            const std::string out_anchor = "策略 ID " + sid;
            SQLite::Statement stmt(
                db,
                "SELECT id, strategy_id, direction, ts, content FROM strategy_io "
                "WHERE strategy_id = ? ORDER BY id");
            stmt.bind(1, sid);
            bool saw_in_info = false;
            bool saw_out_info = false;
            while (stmt.executeStep()) {
                const std::string row_sid = stmt.getColumn(1).getString();
                const std::string direction = stmt.getColumn(2).getString();
                const int64_t ts = stmt.getColumn(3).getInt64();
                const std::string content = stmt.getColumn(4).getString();
                if (row_sid != sid) {
                    return "unexpected strategy_id row: " + row_sid;
                }
                if (ts <= 0) {
                    return "non-positive strategy_io ts: " + std::to_string(ts);
                }
                if (direction == "in" && content == "info") {
                    saw_in_info = true;
                }
                if (direction == "out" && content.find("策略身份：") != std::string::npos &&
                    content.find(out_anchor) != std::string::npos) {
                    saw_out_info = true;
                }
            }
            if (!saw_in_info) {
                return "strategy db missing direction=in content=info row";
            }
            if (!saw_out_info) {
                return "strategy db missing direction=out 策略身份 row for " + sid;
            }
        } catch (const std::exception& e) {
            return std::string("strategy db read failed: ") + e.what();
        }
        return {};
    }

    /// AC1-1 建库断言: 库文件存在、`PRAGMA user_version == kTdSchemaVersion`、
    /// schema 声明的全部表齐全, 且库路径与 `paths::trade_db()` 单一真相源一致。
    /// 返回空串 = 通过, 否则为失败描述 (便于 ASSERT_TRUE 输出)。
    std::string check_trade_db() {
        // 单一真相源: 断言用的路径就取自 products 的生产函数, 不手拼 db/trade.db
        const std::filesystem::path db_path = paths::trade_db();
        const std::filesystem::path expected = home_ / "db" / "trade.db";
        if (db_path != expected) {
            return "paths::trade_db() = " + db_path.string() + " != " + expected.string();
        }
        std::error_code ec;
        if (!std::filesystem::exists(db_path, ec) || ec) {
            return "trade db missing: " + db_path.string();
        }
        try {
            SQLite::Database db(db_path.string(), SQLite::OPEN_READONLY);
            const int version = db.execAndGet("PRAGMA user_version").getInt();
            if (version != tdstore::kTdSchemaVersion) {
                return "schema version " + std::to_string(version) +
                       " != " + std::to_string(tdstore::kTdSchemaVersion);
            }
            // 表清单取自 tdstore 的单源声明 (schema_catalog.h 的 tables()), 不在此手抄:
            // 将来新增表时 build_schema_ddl() 会自动建, 手抄清单会静默漏掉它。
            std::set<std::string> present;
            SQLite::Statement stmt(
                db, "SELECT name FROM sqlite_master WHERE type='table' ORDER BY name");
            while (stmt.executeStep()) {
                present.insert(stmt.getColumn(0).getString());
            }
            for (const auto& table : tdstore::tables()) {
                if (!present.contains(std::string(table.name))) {
                    return "missing table: " + std::string(table.name);
                }
            }
            // AC(#645): 交易库降为四张交易表 (#739 起为五张, #933 起为六张), 合约字典在行情库
            // -> 不得残留 instruments 表
            if (present.contains("instruments")) {
                return "trade db must not contain the instruments table";
            }
        } catch (const std::exception& e) {
            return std::string("trade db read failed: ") + e.what();
        }
        return {};
    }

    /// AC(#642/#646) 行情库建库断言: `market.db` 在 master 启动期由 `ensure_market_db` 建出,
    /// 与 `paths::trade_db()` / `platform_db()` 同级, `journal_mode=wal`,
    /// `user_version == kMarketSchemaVersion`, 四张表（合约字典 + 三张交易小节表）齐全且种子齐备。
    /// 返回空串 = 通过, 否则为失败描述。
    std::string check_market_db() {
        // 单一真相源: 路径取自产品函数, 不手拼 db/market.db
        const std::filesystem::path db_path = paths::market_db();
        const std::filesystem::path expected = home_ / "db" / "market.db";
        if (db_path != expected) {
            return "paths::market_db() = " + db_path.string() + " != " + expected.string();
        }
        std::error_code ec;
        if (!std::filesystem::exists(db_path, ec) || ec) {
            return "market db missing: " + db_path.string();
        }
        try {
            SQLite::Database db(db_path.string(), SQLite::OPEN_READONLY);
            // WAL 是库级持久属性 (ADR 0073 决策 2): 只读连接读到的也必须是 wal
            const std::string mode = db.execAndGet("PRAGMA journal_mode").getString();
            if (mode != "wal") {
                return "journal mode " + mode + " != wal";
            }
            const int version = db.execAndGet("PRAGMA user_version").getInt();
            if (version != marketstore::kMarketSchemaVersion) {
                return "schema version " + std::to_string(version) +
                       " != " + std::to_string(marketstore::kMarketSchemaVersion);
            }
            // 四张表：合约字典（#646 从交易库迁入）+ 三张小节表
            for (const char* table : {"instruments", "trading_sessions", "trading_session_segments",
                                      "auction_windows"}) {
                SQLite::Statement stmt(
                    db, "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name=?");
                stmt.bind(1, std::string(table));
                stmt.executeStep();
                if (stmt.getColumn(0).getInt() != 1) {
                    return std::string("missing table: ") + table;
                }
            }
            const int products = db.execAndGet(
                                       "SELECT COUNT(*) FROM trading_sessions WHERE "
                                       "key_type='product'")
                                     .getInt();
            if (products != 90) {
                return "seeded product sessions " + std::to_string(products) + " != 90";
            }
            const int exchanges = db.execAndGet(
                                        "SELECT COUNT(*) FROM trading_sessions WHERE "
                                        "key_type='exchange'")
                                      .getInt();
            if (exchanges != 3) {
                return "seeded exchange sessions " + std::to_string(exchanges) + " != 3";
            }
        } catch (const std::exception& e) {
            return std::string("market db read failed: ") + e.what();
        }
        return {};
    }

    /// AC1-3 列表信封断言: `available:true` + 五键齐全 + (可选) items 为空数组。
    /// @param expect_empty_items 无在线账户时 orders/trades/positions 的 items 必须为 []；
    ///        trading_accounts 会返回注册表占位行, 传 false 跳过该断言。
    std::string check_list_envelope(const std::string& path, bool expect_empty_items) {
        const auto body = api_get_json(path);
        if (!body.has_value()) {
            return path + ": request failed";
        }
        if (!body->is_object()) {
            return path + ": body is not an object";
        }
        if (body->value("available", false) != true) {
            return path + ": available != true | body=" + body->dump();
        }
        for (const char* key : {"trading_day", "online_accounts", "items", "next_cursor"}) {
            if (!body->contains(key)) {
                return path + ": missing envelope key " + key + " | body=" + body->dump();
            }
        }
        if (!(*body)["items"].is_array()) {
            return path + ": items is not an array";
        }
        if (expect_empty_items && !(*body)["items"].empty()) {
            return path + ": items not empty with no online account | body=" + body->dump();
        }
        // 无在线账户 -> 无当前交易日 (null 而不是错误)
        if (expect_empty_items && !(*body)["trading_day"].is_null()) {
            return path + ": trading_day not null with no online account | body=" + body->dump();
        }
        return {};
    }
};

/// 核心冒烟路径: 组合验证 4 条断言 (见设计 §3)
TEST_F(SmokeTest, MasterStartsMdFrameRoundTripAndGracefulShutdown) {
    ASSERT_TRUE(open_event_channel()) << "event channel not created by master within 20s";

    auto send_query_snapshot = [&] {
        // 刷新订阅者快照 + 写 QUERY_FULL_SNAPSHOT 的唯一实现见
        // SmokeFixtureBase::send_full_snapshot_query（交易接口生命周期 E2E 共用同一份）。
        send_full_snapshot_query();
    };

    // 1. master 成功拉起真实子进程: 快照驱动查询, master 对每个注册进程回一条
    //    RTN_PROCESS_STATUS (shm_manager_frame.cpp report_full_snapshot)
    const auto saw_running = [&](const std::string& name) {
        for (auto& f : drain_available(*reader_)) {
            if (f.type == dztrader::FRAME_RTN_PROCESS_STATUS &&
                f.payload.value("name", "") == name && f.payload.value("state", "") == "Running") {
                return true;
            }
        }
        return false;
    };
    const bool md_running =
        wait_until([&] { return saw_running("dzmd_ctp"); }, 30000, send_query_snapshot);
    ASSERT_TRUE(md_running) << "dzmd_ctp did not report Running within 30s";
    const bool td_running =
        wait_until([&] { return saw_running("dztd_ctp"); }, 15000, send_query_snapshot);
    ASSERT_TRUE(td_running) << "dztd_ctp did not report Running within 15s";

    // 1c-1. 网关内置默认排程端到端 (#393 AC2/AC3/AC4): 夹具把 dztd_ctp.json 的
    //     auto_login.schedules 写成空数组, 经 #392 空表归一 -> 网关内置默认表 -> 加载时
    //     材料化写回文件 (normalize_schedules 只看 schedules 是否为空, 不看 enabled,
    //     故 enabled=false 不影响材料化)。断言文件里落的是 td 侧两条默认区间。
    //     期望值用字面量而**不** include common/default_auto_login.h 反算 —— 否则测不出
    //     "网关构造实际注入了什么"(删掉 td_api.cpp 的实参时本断言必须红)。
    //     文件由 td 启动后的 AutoLoginConfig::load() 写出, 故用 wait_until 轮询容忍时序。
    const nlohmann::json expected_td_schedules = nlohmann::json::array({
        {{"login_time", "08:45"}, {"logout_time", "15:45"}},
        {{"login_time", "20:45"}, {"logout_time", "02:33"}},
    });
    std::string last_td_auto_login = "<file not read yet>";
    const auto td_schedules_materialized = [&] {
        std::ifstream ifs(home_ / "configs" / "dztd_ctp.json");
        if (!ifs) {
            last_td_auto_login = "<configs/dztd_ctp.json missing>";
            return false;
        }
        nlohmann::json file_json;
        try {
            ifs >> file_json;
        } catch (const std::exception& e) {
            // 原子写 (tmp + rename) 的中间态: 继续轮询
            last_td_auto_login = std::string("<unparsable> ") + e.what();
            return false;
        }
        if (!file_json.is_object() || !file_json.contains("auto_login")) {
            last_td_auto_login = "<auto_login section missing>";
            return false;
        }
        last_td_auto_login = file_json["auto_login"].dump();
        const auto& auto_login = file_json["auto_login"];
        return auto_login.contains("schedules") && auto_login["schedules"].is_array() &&
               auto_login["schedules"] == expected_td_schedules;
    };
    ASSERT_TRUE(wait_until(td_schedules_materialized, 10000, send_query_snapshot))
        << "dztd_ctp did not materialize built-in default auto-login schedules into "
           "configs/dztd_ctp.json; got auto_login="
        << last_td_auto_login
        << " — possible gateway ctor omitted default_schedules_td() (apps/ctp/td/td_api.cpp)";

    // 1c-2. 账户状态回路: td 配置了账户 CTP001 但从不连接 (dztd_ctp.json stub)
    //     -> td 启动读完配置应推 dztrader::FRAME_ACCOUNT_STATUS Offline 帧 (契约 account-status
    //     触发场景 1)。 dztrader::FRAME_ACCOUNT_STATUS 帧由 drain_available 统一捕获
    //     (account_status_frames_); 启动帧可能 早于 reader 打开被错过, 但 QUERY_FULL_SNAPSHOT 触发
    //     td 快照重推 Offline (force=true), 故用既有 wait_until + 快照触发轮询窗口兜底 (10s
    //     与本文件 其他轮询窗口一致; 负载下 3s 偏紧)。
    const auto saw_account_offline = [&] {
        (void)drain_available(*reader_);  // 排空并捕获 2018 payload 到 account_status_frames_
        for (const auto& s : account_status_frames_) {
            if (std::string(s.account_id) == "CTP001" &&
                s.state == dztrader::AccountState::Offline &&
                std::string(s.gateway_name) == "dztd_ctp" && s.date == dztrader::Date::INVALID) {
                return true;
            }
        }
        return false;
    };
    const bool account_offline = wait_until(saw_account_offline, 10000, send_query_snapshot);
    ASSERT_TRUE(account_offline)
        << "dztd_ctp did not publish OFFLINE account status for configured CTP001";

    const bool webui_running =
        wait_until([&] { return saw_running("dzweb"); }, 20000, send_query_snapshot);
    ASSERT_TRUE(webui_running) << "dzweb did not report Running within 20s";

    // 1a. 策略注册帧 E2E (#1015 S4 / 契约 process「dztrader::FRAME_REQUEST_STRATEGY_REGISTER」):
    //     初始 dztraderd.json 无策略条目; 经事件通道写注册请求 (只带必填
    //     exe/md_source, ID/kind 与 work_dir/args/env/restart 由 master 派生/缺省补齐) ->
    //     master 校验并单写者原子写入配置, 固定帧序: RTN_PROCESS_CONFIG 全量 ->
    //     RTN_PROCESS_STATUS(Stopped,pid=0,无 event) -> RTN_STRATEGY_REGISTER
    //     (request_id 原样回带, ok=true, 无 code/error)。
    (void)drain_available(*reader_);  // 清掉之前的快照残帧, 保证帧序断言只含本次注册
    std::vector<dztrader::FrameType> register_frame_order;
    bool saw_register_config_frame = false;
    bool saw_register_status_frame = false;
    bool saw_register_result_frame = false;
    bool register_config_ok = false;
    bool register_status_ok = false;
    bool register_result_ok = false;
    const auto drain_register = [&] {
        for (auto& f : drain_available(*reader_)) {
            if (f.type == dztrader::FRAME_RTN_PROCESS_CONFIG && f.has_payload &&
                f.payload.is_object() && f.payload.contains("stg_demo") &&
                !saw_register_config_frame) {
                saw_register_config_frame = true;
                const auto& entry = f.payload["stg_demo"];
                register_config_ok =
                    entry.is_object() && entry.value("category", "") == "strategy" &&
                    entry.value("exe", "") == strategy_exe_.string() &&
                    entry.value("kind", "") == "native" &&
                    entry.value("md_source", "") == "dzmd_ctp" && entry.contains("enabled") &&
                    entry["enabled"] == false && entry.contains("work_dir") &&
                    entry.value("work_dir", "") == strategy_exe_.parent_path().string() &&
                    entry.contains("args") && entry["args"].is_array() && entry.contains("env") &&
                    entry["env"].is_object() && entry.contains("restart") &&
                    entry["restart"].is_object() && !entry.contains("display_name");
                register_frame_order.push_back(f.type);
            } else if (f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.has_payload &&
                       f.payload.value("name", "") == "stg_demo" && !saw_register_status_frame) {
                saw_register_status_frame = true;
                register_status_ok = f.payload.value("state", "") == "Stopped" &&
                                     f.payload.value("pid", -1) == 0 &&
                                     !f.payload.contains("event");
                register_frame_order.push_back(f.type);
            } else if (f.type == dztrader::FRAME_RTN_STRATEGY_REGISTER &&
                       !saw_register_result_frame) {
                saw_register_result_frame = true;
                register_result_ok = f.has_payload && f.payload.value("request_id", 0) == 1 &&
                                     f.payload.value("ok", false) && !f.payload.contains("code") &&
                                     !f.payload.contains("error");
                register_frame_order.push_back(f.type);
            }
        }
    };
    const nlohmann::json register_payload = {
        {"request_id", 1},
        {"strategy", {{"exe", strategy_exe_.string()}, {"md_source", "dzmd_ctp"}}}};
    ASSERT_TRUE(platform::write_ext_json(*writer_, dztrader::FRAME_REQUEST_STRATEGY_REGISTER,
                                         register_payload))
        << "write REQUEST_STRATEGY_REGISTER failed";
    ASSERT_TRUE(wait_until(
        [&] {
            drain_register();
            return register_result_ok;
        },
        10000, [] {}))
        << "no RTN_STRATEGY_REGISTER(ok) within 10s";
    EXPECT_TRUE(register_config_ok) << "RTN_PROCESS_CONFIG full entry for stg_demo malformed";
    EXPECT_TRUE(register_status_ok)
        << "RTN_PROCESS_STATUS for registered strategy must be Stopped/pid=0/event-less";
    ASSERT_EQ(register_frame_order.size(), 3U)
        << "unexpected registration frame count (expected config -> status -> result)";
    EXPECT_EQ(register_frame_order[0], dztrader::FRAME_RTN_PROCESS_CONFIG);
    EXPECT_EQ(register_frame_order[1], dztrader::FRAME_RTN_PROCESS_STATUS);
    EXPECT_EQ(register_frame_order[2], dztrader::FRAME_RTN_STRATEGY_REGISTER);
    {
        std::ifstream ifs(home_ / "configs" / "dztraderd.json");
        nlohmann::json persisted;
        ASSERT_TRUE(static_cast<bool>(ifs)) << "dztraderd.json missing after register";
        ifs >> persisted;
        bool found = false;
        if (persisted.contains("strategy") && persisted["strategy"].is_array()) {
            for (const auto& entry : persisted["strategy"]) {
                if (entry.value("exe", "") != strategy_exe_.string()) {
                    continue;
                }
                found = true;
                EXPECT_EQ(entry.value("category", ""), "strategy");
                EXPECT_EQ(entry.value("exe", ""), strategy_exe_.string());
                EXPECT_EQ(entry.value("md_source", ""), "dzmd_ctp");
                EXPECT_TRUE(entry.contains("enabled"));
                EXPECT_FALSE(entry.value("enabled", true));
                EXPECT_FALSE(entry.contains("display_name"));
                EXPECT_FALSE(entry.contains("name"));
                EXPECT_FALSE(entry.contains("kind"));
            }
        }
        ASSERT_TRUE(found) << "persisted dztraderd.json strategy entry stg_demo missing";
    }

    // 1a-2. 启动策略: REQUEST_PROCESS_CONTROL Start (target=stg_demo; config 缺省)
    //       -> 契约 process: 受理即 enabled=true 并持久化; 随后等 Running (1b)。
    ASSERT_TRUE(send_process_control(platform::ProcessAction::Start, "stg_demo"))
        << "write REQUEST_PROCESS_CONTROL(Start stg_demo) failed";

    // 1b. 策略生命周期 + UI 帧 E2E: 1a 注册并在 md 源 ready 后 Start 的常驻 stg_demo
    //     -> 等 Running -> 写 UI_INPUT / 读 OUTPUT_UI 断言 -> 落库可查 ->
    //     PROCESS_CONTROL 停止 -> Stopped 且无 Crashed。策略不再解析 argv/退出码,
    //     旧 CLI 断言已删除。
    bool saw_strategy_crashed = false;
    bool saw_stop_succeeded_event = false;
    bool saw_stopping = false;
    bool saw_terminal_stopped = false;
    const auto drain_strategy_state = [&](const std::string& wanted) {
        for (auto& f : drain_available(*reader_)) {
            if (f.type != dztrader::FRAME_RTN_PROCESS_STATUS ||
                f.payload.value("name", "") != "stg_demo") {
                continue;
            }
            const std::string state = f.payload.value("state", "");
            const std::string event = f.payload.value("event", "");
            if (state == "Crashed") {
                saw_strategy_crashed = true;
            }
            if (state == "Stopping") {
                saw_stopping = true;
            }
            if (event == "StopSucceeded") {
                saw_stop_succeeded_event = true;
            }
            // 契约 process: 终态 Stopped 由进程退出触发, event 缺失 (区别于 StopFailed)
            if (state == "Stopped" && !f.payload.contains("event")) {
                saw_terminal_stopped = true;
            }
            if (state == wanted) {
                return true;
            }
        }
        return false;
    };
    const bool strategy_running =
        wait_until([&] { return drain_strategy_state("Running"); }, 30000, send_query_snapshot);
    ASSERT_TRUE(strategy_running) << "stg_demo did not report Running within 30s";
    ASSERT_FALSE(saw_strategy_crashed) << "stg_demo crashed on master spawn";

    // 1b-1. 就绪横幅: 启动后一次性的 策略就绪： 输出 (master 托管的常驻策略已进入事件循环)
    ASSERT_TRUE(wait_until([&] { return pump_and_saw_ui_line("策略就绪：", "策略 ID stg_demo"); },
                           5000, [] {}))
        << "stg_demo did not emit 策略就绪 banner\n"
        << dump_ui_lines();

    // 1b-2. UI 帧回路: Running 可能早于策略事件 reader 打开, 首帧有理论丢失窗口,
    //       故用可重发的 info 命令握手, 收到回执后再发一次性命令 (下同)
    bool info_ok = false;
    for (int i = 0; i < 60 && !info_ok; ++i) {
        ASSERT_TRUE(send_ui_input("info")) << "write UI_INPUT(info) failed";
        info_ok = wait_until([&] { return pump_and_saw_ui_line("策略身份：", "策略 ID stg_demo"); },
                             500, [] {});
    }
    ASSERT_TRUE(info_ok) << "stg_demo did not answer info within 30s";
    EXPECT_TRUE(saw_ui_line("策略身份：", "行情源 dzmd_ctp")) << "info missing 行情源";

    // 1b-2b. 策略库落库 E2E (#1015 S4): master 在 io_context 解析 UI_INPUT / OUTPUT_UI
    //        入队, 独立写线程落 strategy.db; 等待 info 输入与 策略身份： 输出记录可查。
    ASSERT_TRUE(wait_until([&] { return check_strategy_io_db("stg_demo").empty(); }, 10000, [] {}))
        << "strategy db assertion failed: " << check_strategy_io_db("stg_demo");

    // 1b-3. md 命令: 多合约增量订阅 + list 回显
    ASSERT_TRUE(send_ui_input("md add IF2606 IF2609")) << "write UI_INPUT(md add) failed";
    ASSERT_TRUE(wait_until(
        [&] {
            (void)drain_available(*reader_);
            const auto added = last_ui_line("订阅请求已发送：");
            return added.has_value() && added->find("IF2606") != std::string::npos &&
                   added->find("IF2609") != std::string::npos;
        },
        5000, [] {}))
        << "stg_demo did not answer md add with both instruments";
    ASSERT_TRUE(send_ui_input("md list")) << "write UI_INPUT(md list) failed";
    ASSERT_TRUE(wait_until(
        [&] {
            (void)drain_available(*reader_);
            // 只认最新一条 list 行: 之前的 订阅请求已发送： 行也含合约名, 不能作证
            const auto listed = last_ui_line("当前订阅合约");
            return listed.has_value() && listed->find("IF2606") != std::string::npos &&
                   listed->find("IF2609") != std::string::npos;
        },
        5000, [] {}))
        << "stg_demo md list missing subscribed instruments";

    // 1b-4. 非法命令 -> 中文错误句且进程不崩溃
    ASSERT_TRUE(send_ui_input("bogus")) << "write UI_INPUT(bogus) failed";
    ASSERT_TRUE(
        wait_until([&] { return pump_and_saw_ui_line("未知命令：", "bogus"); }, 5000, [] {}))
        << "stg_demo did not answer invalid command with 未知命令";

    // 1b-5. 空账户拒单闭环 (UI 驱动): order -> 开仓限价单已发送： 委托号 -> td no_session 推
    //       拒单回报 (strategy_id 定向 stg_demo) -> 策略输出 委托回报： 已拒单 行
    // 注意: 本断言只在临时 home 的 TD 库为空 (账户无 seq 水位) 时成立; 真实环境有历史
    // 水位时 no_session 拒单 seq=0 会被 ingest 吞掉 —— 见 #13, 修复后本条应改为
    // 「预置历史水位」场景 (修复前保留空库前提, 不做假绿覆盖)。
    ASSERT_TRUE(send_ui_input("order CTP001 IF2606 100.0 1")) << "write UI_INPUT(order) failed";
    ASSERT_TRUE(wait_until(
        [&] { return pump_and_saw_ui_line("开仓限价单已发送：", "账户 CTP001"); }, 10000, [] {}))
        << "stg_demo did not output 开仓限价单已发送 for order command";
    const auto order_id = last_ui_order_id();
    ASSERT_TRUE(order_id.has_value()) << "cannot parse order_id from 开仓限价单已发送 output";
    ASSERT_TRUE(
        wait_until([&] { return pump_and_saw_ui_line("委托回报：", "拒单"); }, 15000, [] {}))
        << "stg_demo did not output 拒单 委托回报";
    EXPECT_TRUE(saw_ui_line("委托回报：", "委托号 " + std::to_string(*order_id)))
        << dump_ui_lines();

    // 1b-6. cancel / account 有明确输出 (无连接账户: td 对撤单静默丢弃, 只断言请求回执)
    ASSERT_TRUE(send_ui_input("cancel CTP001 " + std::to_string(*order_id)))
        << "write UI_INPUT(cancel) failed";
    ASSERT_TRUE(wait_until(
        [&] {
            return pump_and_saw_ui_line("撤单请求已发送：", "委托号 " + std::to_string(*order_id));
        },
        5000, [] {}))
        << "stg_demo did not answer cancel";
    // 先排空并清掉查询前已收的输出行 (td 启动期/快照重推的 Offline 状态行不能当作
    // account 查询链路的证据), 再断言查询后的新增行
    (void)drain_available(*reader_);
    ui_lines_.clear();
    ASSERT_TRUE(send_ui_input("account CTP001")) << "write UI_INPUT(account) failed";
    ASSERT_TRUE(wait_until(
        [&] { return pump_and_saw_ui_line("账户状态查询已发送：", "账户 CTP001"); }, 5000, [] {}))
        << "stg_demo did not answer account";
    ASSERT_TRUE(wait_until([&] { return pump_and_saw_ui_line("账户状态：", "离线"); }, 5000, [] {}))
        << "stg_demo did not output account status for configured CTP001";
    ASSERT_TRUE(last_ui_line("账户状态：").has_value()) << dump_ui_lines();
    EXPECT_TRUE(last_line_contains("账户状态：", "账户 CTP001")) << dump_ui_lines();

    // 1b-7. 常驻性: 完成上述交互后策略仍处于 Running (未被交互/异常终止)
    ASSERT_TRUE(
        wait_until([&] { return drain_strategy_state("Running"); }, 5000, send_query_snapshot))
        << "stg_demo not Running before Stop";

    // 1b-8. PROCESS_CONTROL 停止策略: master 发 SHUTDOWN -> 策略 on_stop 输出 策略已停止： 且
    //       exit 0 -> master 推 Stopped (不能是 Crashed)
    ASSERT_TRUE(send_process_control(platform::ProcessAction::Stop, "stg_demo"))
        << "write REQUEST_PROCESS_CONTROL(Stop stg_demo) failed";
    const bool strategy_stopped =
        wait_until([&] { return drain_strategy_state("Stopped"); }, 15000, send_query_snapshot);
    ASSERT_TRUE(strategy_stopped) << "stg_demo did not reach Stopped within 15s after Stop";
    // 只有"经 master 正常停止"才同时具备: StopSucceeded 事件 + Stopping 中间态 +
    // 无 event 的终态 Stopped (StopFailed 也回 state=Stopped, 不能只断言 Stopped)
    EXPECT_TRUE(saw_stop_succeeded_event) << "no StopSucceeded event in RTN_PROCESS_STATUS";
    EXPECT_TRUE(saw_stopping) << "no Stopping intermediate state in RTN_PROCESS_STATUS";
    EXPECT_TRUE(saw_terminal_stopped) << "no terminal Stopped (event-less) status";
    EXPECT_FALSE(saw_strategy_crashed) << "stg_demo crashed on Stop (must exit 0)";
    (void)drain_available(*reader_);
    EXPECT_TRUE(saw_ui_line("策略已停止：", "收到停止指令"))
        << "stg_demo did not output 策略已停止 on shutdown";
    EXPECT_EQ(unexpected_ui_instance_count_, 0U)
        << "OUTPUT_UI frame with instance_id outside expected_ui_instances_ observed "
           "(identity boundary)";
    // 1b-9. Stop 受理即 enabled=false 并持久化 (契约 process 期望运行态),
    //       策略条目保留在 dztraderd.json (Stop 只停进程, 不删条目)。
    {
        std::ifstream ifs(home_ / "configs" / "dztraderd.json");
        nlohmann::json persisted;
        ASSERT_TRUE(static_cast<bool>(ifs)) << "dztraderd.json missing after Stop";
        ifs >> persisted;
        bool found = false;
        if (persisted.contains("strategy") && persisted["strategy"].is_array()) {
            for (const auto& entry : persisted["strategy"]) {
                if (entry.value("exe", "") != strategy_exe_.string()) {
                    continue;
                }
                found = true;
                EXPECT_TRUE(entry.contains("enabled"));
                EXPECT_FALSE(entry.value("enabled", true));
                EXPECT_FALSE(entry.contains("name"));
                EXPECT_FALSE(entry.contains("kind"));
            }
        }
        EXPECT_TRUE(found) << "strategy entry removed by Stop (must keep config)";
        EXPECT_EQ(check_strategy_io_db("stg_demo"), "") << "strategy db records lost after Stop";
    }

    // 2. 帧回路: SET_LOG_CONFIG 空 patch -> RTN_LOG_CONFIG (契约 log 回环, 配置缺失自愈路径)
    auto send_set_log_config = [&] {
        writer_->refresh_subscribers();  // 同上: 防过期订阅者快照漏唤醒
        platform::write_ext_inst_json_obj(*writer_, dztrader::FRAME_SET_LOG_CONFIG, "dzmd_ctp",
                                          nlohmann::json::object());
    };
    const bool got_rtn = wait_until(
        [&] {
            for (auto& f : drain_available(*reader_)) {
                if (f.type == dztrader::FRAME_RTN_LOG_CONFIG && f.instance_id == "dzmd_ctp") {
                    return true;
                }
            }
            return false;
        },
        10000, send_set_log_config);
    ASSERT_TRUE(got_rtn) << "no RTN_LOG_CONFIG from dzmd_ctp within 10s";

    // 2b. td 帧回路: SET_LOG_CONFIG -> RTN_LOG_CONFIG (td 配置缺失自愈路径 + 帧回路)
    auto send_set_log_config_td = [&] {
        writer_->refresh_subscribers();  // 防过期订阅者快照漏唤醒
        platform::write_ext_inst_json_obj(*writer_, dztrader::FRAME_SET_LOG_CONFIG, "dztd_ctp",
                                          nlohmann::json::object());
    };
    const bool got_rtn_td = wait_until(
        [&] {
            for (auto& f : drain_available(*reader_)) {
                if (f.type == dztrader::FRAME_RTN_LOG_CONFIG && f.instance_id == "dztd_ctp") {
                    return true;
                }
            }
            return false;
        },
        10000, send_set_log_config_td);
    ASSERT_TRUE(got_rtn_td) << "no RTN_LOG_CONFIG from dztd_ctp within 10s";

    // 3. QUERY_FULL_SNAPSHOT -> md 按契约上报 (至少 RTN_LOG_CONFIG)
    const bool got_snapshot = wait_until(
        [&] {
            for (auto& f : drain_available(*reader_)) {
                if (f.instance_id == "dzmd_ctp" && (f.type == dztrader::FRAME_RTN_LOG_CONFIG ||
                                                    f.type == dztrader::FRAME_RTN_MD_SHM_CONFIG)) {
                    return true;
                }
            }
            return false;
        },
        10000, send_query_snapshot);
    ASSERT_TRUE(got_snapshot) << "no snapshot RTN from dzmd_ctp within 10s";

    // 3b. dzweb HTTP 健康: GET /health -> 200 (drogon 服务器真实对外可用)
    const bool healthy = wait_until([&] { return http_get_health(); }, 30000, [] {});
    ASSERT_TRUE(healthy) << "dzweb /health not 200 within 30s (port=" << webui_port_ << ")";

    // ── 3c. AC1-1 建库与文件路径 (master 启动期地基, ADR 0041) ──────────────
    // master 在任何子进程之前建库/播种 order_id (main.cpp §6.5), 因此走到这里库必然已在;
    // 但仍用 wait_until 轮询: TearDown 之外没有别的时序保证, 保持"所有等待都走同一原语"。
    ASSERT_TRUE(wait_until([&] { return check_trade_db().empty(); }, 10000, [] {}))
        << "trade db assertion failed: " << check_trade_db();

    // ── 3c2. 行情库建库与文件路径 (ADR 0073 决策 4; #642) ──────────────────
    // 同样先于任何子进程 (main.cpp §6.6), 走到这里库必然已在; 保持"所有等待都走同一原语"。
    ASSERT_TRUE(wait_until([&] { return check_market_db().empty(); }, 10000, [] {}))
        << "market db assertion failed: " << check_market_db();

    // ── 3d. AC1-2 REST 登录 ─────────────────────────────────────────────
    ASSERT_TRUE(wait_until([&] { return login(); }, 10000, [] {}))
        << "POST /api/login did not return 200 with token within 10s";
    ASSERT_FALSE(auth_token_.empty());

    // ── 3d-2. 策略库可经 dzweb 只读查询 (#1015 S4 / 契约 rest §2.14 控制台历史) ──
    // dzweb 只读连接查询 strategy.db (不重建); 游标分页最新在前, 行字段齐全。
    {
        const auto io = api_get_json("/api/strategies/stg_demo/console/io?limit=200");
        ASSERT_TRUE(io.has_value()) << "GET /api/strategies/stg_demo/console/io failed";
        ASSERT_TRUE(io->value("available", false))
            << "console io unavailable | body=" << io->dump();
        ASSERT_TRUE(io->contains("items") && (*io)["items"].is_array())
            << "console io missing items array | body=" << io->dump();
        bool saw_in = false;
        bool saw_out = false;
        int64_t prev_id = std::numeric_limits<int64_t>::max();
        for (const auto& row : (*io)["items"]) {
            ASSERT_TRUE(row.is_object()) << "console io row not object: " << row.dump();
            ASSERT_TRUE(row.contains("id") && row["id"].is_number_integer())
                << "console io row missing integer id: " << row.dump();
            const int64_t row_id = row["id"].get<int64_t>();
            EXPECT_LT(row_id, prev_id) << "console io items not ordered by id descending";
            prev_id = row_id;
            EXPECT_EQ(row.value("strategy_id", ""), "stg_demo");
            EXPECT_TRUE(row.contains("ts") && row["ts"].is_number_integer() &&
                        row["ts"].get<int64_t>() > 0)
                << "console io row invalid ts: " << row.dump();
            const std::string direction = row.value("direction", "");
            const std::string content = row.value("content", "");
            ASSERT_TRUE(direction == "in" || direction == "out")
                << "console io row invalid direction: " << row.dump();
            if (direction == "in" && content == "info") {
                saw_in = true;
            }
            if (direction == "out" && content.find("策略身份：") != std::string::npos &&
                content.find("策略 ID stg_demo") != std::string::npos) {
                saw_out = true;
            }
        }
        EXPECT_TRUE(saw_in) << "console io missing direction=in content=info row";
        EXPECT_TRUE(saw_out) << "console io missing direction=out 策略身份 row";
    }

    // ── 3e. AC1-3 REST 交易数据 (Bearer token) ───────────────────────────
    // 契约 rest §2.9.2 信封: available/trading_day/online_accounts/items/next_cursor。
    // 无在线账户 = 空列表语义 (不是错误): trading_day 为 null、orders/trades/positions
    // 的 items 为空数组。
    // trading_accounts **不套用 items 空断言**: 契约 rest §2.9.4 规定无记录账户仍返回
    // 占位行 (has_data:false), 而注册表里的 CTP001 会给出一行 —— 断言 items 空会恒假。
    for (const char* path : {"/api/td/orders", "/api/td/trades", "/api/td/positions"}) {
        ASSERT_TRUE(check_list_envelope(path, /*expect_empty_items=*/true).empty())
            << path << ": " << check_list_envelope(path, true);
    }
    ASSERT_TRUE(
        check_list_envelope("/api/td/trading_accounts", /*expect_empty_items=*/false).empty())
        << "/api/td/trading_accounts: " << check_list_envelope("/api/td/trading_accounts", false);

    // stats: 计数器口径 (无在线账户 -> 全 0 但仍 ready, 不是 not_ready)
    {
        const auto stats = api_get_json("/api/td/stats");
        ASSERT_TRUE(stats.has_value()) << "GET /api/td/stats failed";
        ASSERT_TRUE(stats->value("available", false))
            << "stats unavailable | body=" << stats->dump();
        ASSERT_TRUE(stats->contains("stats")) << "stats body missing counters: " << stats->dump();
    }

    // ── 3f. AC1-4 WS 建连: snapshot -> td_recent -> data_changed{td} ─────
    // 全链路证据 (REST -> SHM 帧 -> td -> RTN_TD_CONFIG -> dzweb -> WS 广播):
    // 先连 WS, 再经 REST 新增账户, 断言收到 data_changed{scope:"td"}。
    // 这条是唯一的跨进程全链路验证, 不依赖真实 CTP 柜台 (账户配置存在即可, 不需登录柜台)。
    {
        WsClient ws(ioc_, webui_port_);
        ASSERT_TRUE(ws.connect(auth_token_)) << "ws connect failed: " << ws.error();
        std::vector<nlohmann::json> ws_messages;
        // 从 WS 读一条 (短超时); 超时 = 暂无新消息, 返回 false 交给 wait_until 继续轮询。
        const auto pump_ws = [&]() {
            const auto msg = ws.read_message(500);
            if (!msg.has_value()) {
                return false;
            }
            ws_messages.push_back(*msg);
            return true;
        };
        const auto has_type = [&](std::string_view type) {
            for (const auto& m : ws_messages) {
                if (m.value("type", "") == type) {
                    return true;
                }
            }
            return false;
        };
        // 建连后定向发送的两条 (契约 webui-ws §1/§2.5): 先 snapshot, 再 td_recent。
        ASSERT_TRUE(wait_until([&] { return pump_ws() && has_type("snapshot"); }, 15000, [] {}))
            << "WS did not deliver snapshot within 15s | ws=" << ws.error();
        ASSERT_TRUE(wait_until([&] { return pump_ws() && has_type("td_recent"); }, 15000, [] {}))
            << "WS did not deliver td_recent within 15s | ws=" << ws.error();
        // td_recent 形状: {"type":"td_recent","payload":{"events":[...]}}, 无事件时为空数组
        for (const auto& m : ws_messages) {
            if (m.value("type", "") == "td_recent") {
                ASSERT_TRUE(m.contains("payload") && m["payload"].contains("events"))
                    << "td_recent missing payload.events | msg=" << m.dump();
                ASSERT_TRUE(m["payload"]["events"].is_array())
                    << "td_recent.payload.events not array | msg=" << m.dump();
                break;
            }
        }

        // REST 新增一个账户 -> td 回 RTN_TD_CONFIG -> dzweb reconcile -> 广播 data_changed{td}
        {
            HttpClient http(ioc_, webui_port_);
            const nlohmann::json body = {{"gateway", "dztd_ctp"},
                                         {"account",
                                          {{"account_id", "SMOKE002"},
                                           {"account_name", "冒烟账户二"},
                                           {"enabled", true},
                                           {"risk_control_enabled", false},
                                           {"ext",
                                            {{"broker_id", "9999"},
                                             {"password", ""},
                                             {"product_info", ""},
                                             {"frontends", nlohmann::json::array()},
                                             {"auth_code", ""},
                                             {"app_id", ""},
                                             {"flow_dir", ""}}}}}};
            const HttpResponse resp = http.post("/api/td/accounts", body.dump(), auth_token_);
            ASSERT_TRUE(resp.ok()) << "POST /api/td/accounts failed | status=" << resp.status
                                   << " body=" << resp.body << " error=" << resp.error;
        }
        const auto saw_td_scope = [&] {
            for (const auto& m : ws_messages) {
                if (m.value("type", "") == "data_changed" && m.contains("payload") &&
                    m["payload"].value("scope", "") == "td") {
                    return true;
                }
            }
            return false;
        };
        ASSERT_TRUE(wait_until(
            [&] {
                while (pump_ws()) {
                    if (saw_td_scope()) {
                        return true;
                    }
                }
                return saw_td_scope();
            },
            20000, [] {}))
            << "WS did not broadcast data_changed{scope:\"td\"} within 20s after account add | ws="
            << ws.error();
        ws.close();
    }

    // 4. 定向 SHUTDOWN -> 全部子进程退出, master 推 Stopped (优雅退出路径)
    //    与 master 整体关闭同原语 (逆序逐批定向发送, 广播全员关闭帧不采用):
    //    触发帧 = 定向 SHUTDOWN (dzmd_ctp/dztd_ctp/dzweb) + QUERY_FULL_SNAPSHOT:
    //    快照让 master 重推每个注册进程的当前状态 (已退出进程回 Stopped),
    //    防止某进程的 Stopped 帧被前一断言窗口 drain 消费掉后其等待永不满足
    //    (md/dzweb/td 几乎同时退出, 帧会在同一窗口到达)
    auto send_shutdown_and_snapshot = [&] {
        writer_->refresh_subscribers();  // 防过期订阅者快照漏唤醒
        for (const char* target : {"dzmd_ctp", "dztd_ctp", "dzweb"}) {
            platform::write_ext_inst_raw(*writer_, dztrader::FRAME_SHUTDOWN, target);
        }
        if (writer_->write_ext_frame(dztrader::FRAME_QUERY_FULL_SNAPSHOT, nullptr, 0)) {
            writer_->notify_subscribers();
        }
    };
    // 回归守卫（#440 实测、#449 扩展）：td 的 ~TdApi 在 spdlog::shutdown() 之后才析构，
    // PersistWriter 的确认日志打到已为 null 的 default logger → SIGSEGV（退出码 11）→
    // master 上报 Crashed。md 侧原有同样的顺序缺陷（正常路径静默、只有异常路径才打日志，
    // 故单看进程级守卫会恒真）；#449 修复顺序并在 ~MdApi 入口补关停日志，使本守卫对 md
    // 同样可红。快照兜底的 Stopped 会掩盖该失败，故必须在**每一次 drain** 里记录
    // Crashed：Crashed 由 on_child_exit 写出，而快照兜底的 Stopped 由
    // report_full_snapshot 写出——master 是单线程 io_context，on_child_exit 写帧完成后
    // 快照才可能被处理，因此 Crashed 先于快照 Stopped，会被其之前/同一轮的 drain 消费；
    // 只在 Stopped 之后单独开窗会因 Crashed 已消费而恒真（审查 P1 指出的空守卫）。
    // 守卫实现不依赖该先后（逐轮记录），并在收尾留 1s 晚到观察窗。
    // 修复见 apps/ctp/common/gateway_process.h 里 spdlog::shutdown() 前的 api.reset()。
    std::set<std::string> crashed_gateways;
    const auto drain_status = [&](std::string_view wait_stopped_for) {
        bool stopped = false;
        for (auto& f : drain_available(*reader_)) {
            if (!f.has_payload || f.type != dztrader::FRAME_RTN_PROCESS_STATUS) {
                continue;
            }
            const std::string frame_name = f.payload.value("name", "");
            const std::string state = f.payload.value("state", "");
            if (state == "Crashed" && (frame_name == "dztd_ctp" || frame_name == "dzmd_ctp")) {
                crashed_gateways.insert(frame_name);
            }
            if (!wait_stopped_for.empty() && frame_name == wait_stopped_for && state == "Stopped") {
                stopped = true;
            }
        }
        return stopped;
    };
    const bool md_stopped =
        wait_until([&] { return drain_status("dzmd_ctp"); }, 15000, send_shutdown_and_snapshot);
    ASSERT_TRUE(md_stopped) << "dzmd_ctp did not stop within 15s after directed SHUTDOWN";
    const bool td_stopped =
        wait_until([&] { return drain_status("dztd_ctp"); }, 15000, send_shutdown_and_snapshot);
    ASSERT_TRUE(td_stopped) << "dztd_ctp did not stop within 15s after directed SHUTDOWN";
    const bool webui_stopped =
        wait_until([&] { return drain_status("dzweb"); }, 15000, send_shutdown_and_snapshot);
    ASSERT_TRUE(webui_stopped) << "dzweb did not stop within 15s after directed SHUTDOWN";
    // 收尾观察窗（1s）：覆盖「Crashed 晚于 Stopped 到达」的异步交错；窗口内一旦记录到
    // Crashed 即断言失败（三个子进程都已退出，窗口后不会再出现该进程的状态帧）。
    const bool crashed_on_shutdown = wait_until(
        [&] {
            (void)drain_status("");
            return !crashed_gateways.empty();
        },
        1000, send_shutdown_and_snapshot);
    std::string crashed_list;
    for (const auto& gateway : crashed_gateways) {
        crashed_list += (crashed_list.empty() ? "" : ",") + gateway;
    }
    EXPECT_FALSE(crashed_on_shutdown)
        << "gateway reported Crashed on graceful SHUTDOWN (must exit 0; check shared gateway "
           "process shell spdlog::shutdown ordering) | crashed="
        << crashed_list;

    // 5. 终止 master (master 常驻无自退出协议, 与 run-dev -Stop 同策略: 强杀)
    //    双轨判定: ChildProcess 状态回调 + 进程级 liveness (async_wait 在外部强杀后不触发)
    const auto master_pid = static_cast<uint32_t>(master_->pid());
    std::fprintf(stderr, "--- smoke: master pid=%u ---\n", master_pid);
    force_kill_pid(master_pid);
    bool master_dead = false;
    {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (master_->state() == ChildState::Stopped || !process_alive(master_pid)) {
                master_dead = true;
                break;
            }
            ioc_.run_for(100ms);
        }
    }
    EXPECT_TRUE(master_dead) << "master did not exit within 5s after terminate";
}

/// 降级路径 E2E（AC1-5，契约 rest §2.9.8）：交易库不存在时读端点必须回
/// `200 {"available":false,"reason":"not_found"}`，**不是** 5xx、不是空 items。
///
/// 为什么单起一个 fixture：本用例需要一个**没有 `db/trade.db`** 的 home，而主 fixture 的
/// master 启动期必然建库（ADR 0041），两者的前提互斥。这里只起 dzweb（不起 master）——
/// dzweb 找不到事件通道时进 api-only 模式（`main.cpp` 的 shm init failed 分支），REST 照常
/// 服务，正是"库缺失但服务在跑"的最小复现。
///
/// 注意：不经过 master 也就没有 NamedSemaphore 争用，本用例不参与 `DZ_SMOKE_STRICT`
/// 的信号量冲突判定（它本来就不会与其他栈互扰），但仍然 RUN_SERIAL（同为进程级测试）。
class SmokeDegradedTest : public ::testing::Test {
protected:
    void SetUp() override {
        home_ = std::filesystem::temp_directory_path() /
                ("dz_smoke_degraded_" + std::to_string(this_process::pid()));
        std::error_code ec;
        std::filesystem::remove_all(home_, ec);
        std::filesystem::create_directories(home_ / "configs", ec);
        ASSERT_FALSE(ec) << "create temp home failed: " << ec.message();
        orig_home_ = env::get("DZTRADER_HOME");
        env::set("DZTRADER_HOME", home_.string());

        out_dir_ = this_process::exe_dir().parent_path();
        port_ = 20000 + ((this_process::pid() + 7) % 30000);

        // 刻意**不建 db/ 目录**：读端点必须走 not_found 降级。
        // admin 口令同样必须非默认（否则 403 password_change_required 挡住 REST），
        // 理由见 SmokeTest 的 kSmokeAdminPassword 注释。
        ASSERT_TRUE(write_webui_config(home_ / "configs", port_, "127.0.0.1", "warn",
                                       "smoke_degraded_secret", 10))
            << "write webui.json failed";

        const auto webui_exe = out_dir_ /
                               "dzweb"
#ifdef _WIN32
                               ".exe"
#endif
            ;
        ProcessEntry entry;
        entry.name = "dzweb";
        entry.category = Category::WebUI;  // 类别不影响 ChildProcess 行为 (仅日志/命名)
        entry.exe = webui_exe;
        webui_ = ChildProcess::create(ioc_, std::move(entry));
        boost::system::error_code spawn_ec;
        ASSERT_TRUE(webui_->start(spawn_ec)) << "dzweb spawn failed | exe=" << webui_exe.string()
                                             << " error=\"" << spawn_ec.message() << "\"";
    }

    void TearDown() override {
        if (webui_ && webui_->pid() != 0 && process_alive(static_cast<uint32_t>(webui_->pid()))) {
            force_kill_pid(static_cast<uint32_t>(webui_->pid()));
            ioc_.run_for(1s);
        }
        webui_.reset();
        if (::testing::Test::HasFailure()) {
            dump_log_tail(home_ / "logs", "dzweb_", 40);
        }
        if (orig_home_) {
            env::set("DZTRADER_HOME", *orig_home_);
        } else {
            env::unset("DZTRADER_HOME");
        }
        std::error_code ec;
        if (env::get("DZ_SMOKE_KEEP_HOME") != "1") {
            std::filesystem::remove_all(home_, ec);
        }
    }

    /// 轮询 /health 直到 dzweb 起来 (drogon 真实对外可用)
    bool wait_health(int timeout_ms) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            HttpClient http(ioc_, port_);
            if (http.get("/health").ok()) {
                return true;
            }
            ioc_.run_for(100ms);
        }
        return false;
    }

    std::filesystem::path home_;
    std::filesystem::path out_dir_;
    std::optional<std::string> orig_home_;
    int port_ = 0;
    boost::asio::io_context ioc_;
    std::shared_ptr<ChildProcess> webui_;
};

TEST_F(SmokeDegradedTest, TradeReadEndpointsDegradeToAvailableFalse) {
    ASSERT_TRUE(wait_health(30000)) << "dzweb /health not 200 within 30s (port=" << port_ << ")";
    // 库不存在的前置条件必须成立, 否则本用例测的就不是降级路径
    std::error_code ec;
    ASSERT_FALSE(std::filesystem::exists(home_ / "db" / "trade.db", ec))
        << "precondition violated: trade.db unexpectedly present";
    // AC(#642): 没有 master 就没有 market.db, dzweb 独立启动必须照常可用 —— 建库职责
    // 只在 master (ADR 0073 决策 4), dzweb 不建库也不因它缺失而失败。
    ASSERT_FALSE(std::filesystem::exists(home_ / "db" / "market.db", ec))
        << "precondition violated: market.db unexpectedly present";
    EXPECT_TRUE(std::filesystem::exists(home_ / "db" / "platform.db"))
        << "dzweb must still create its own platform.db in api-only mode";

    HttpClient http(ioc_, port_);
    const nlohmann::json login_body = {{"username", "admin"}, {"password", kSmokeAdminPassword}};
    HttpResponse login = http.post("/api/login", login_body.dump());
    ASSERT_TRUE(login.ok()) << "login failed | status=" << login.status << " body=" << login.body;
    ASSERT_TRUE(login.json_ok && login.json.contains("token"));
    const std::string token = login.json["token"].get<std::string>();

    // 契约 rest §2.9.8: 五个读端点统一降级体, 只有 available + reason 两键。
    // stats 例外（§2.9.5: 计数器未就绪 = not_ready），因此不在此列表。
    for (const char* path :
         {"/api/td/orders", "/api/td/trades", "/api/td/positions", "/api/td/trading_accounts"}) {
        const HttpResponse resp = http.get(path, token);
        ASSERT_TRUE(resp.ok()) << path
                               << ": expected HTTP 200 degraded body, got status=" << resp.status
                               << " body=" << resp.body << " error=" << resp.error;
        ASSERT_TRUE(resp.json_ok) << path << ": non-json body=" << resp.body;
        const auto& body = resp.json;
        // 只有 available 与 reason 两个键 (契约 §2.9.8: 不含 items/trading_day/...)
        ASSERT_EQ(body.size(), 2U)
            << path << ": degraded body must have exactly 2 keys | body=" << body.dump();
        ASSERT_FALSE(body.value("available", true))
            << path << ": available should be false | body=" << body.dump();
        ASSERT_TRUE(body.contains("reason")) << path << ": missing reason | body=" << body.dump();
        // 库文件不存在 -> not_found (不是 schema_mismatch/open_failed)
        ASSERT_EQ(body["reason"].get<std::string>(), "not_found")
            << path << ": unexpected reason | body=" << body.dump();
        ASSERT_FALSE(body.contains("items")) << path << ": degraded body must not carry items";
        ASSERT_FALSE(body.contains("next_cursor"))
            << path << ": degraded body must not carry next_cursor";
    }
}

/// 交易接口生命周期 E2E（#440；契约 rest §2.10 / ADR 0053）。
///
/// 从「dztd_ctp 未注册」的干净 home 起步，验证页面级生命周期端点的跨进程语义：
///   GET available（未注册：added=false / running=false / display_name 回退进程名）
///   → POST start（带 display_name）→ process_config 条目出现 + process_status Running
///   → dztraderd.json td 段持久化 → 加账户 → RTN_TD_CONFIG + 账户注册表可见
///   → 带账户 DELETE 回 409 gateway_has_accounts → 删账户 → DELETE 移除
///   → process_config 条目消失 + 进程停止 + dztraderd.json td 段删除
///   → master 重启后 available 仍 added=false / running=false（不再拉起）。
///
/// 为什么独立 fixture：动态注册的前提是 dztd_ctp **不在** 启动配置里，而主冒烟用例的
/// home 预注册了 dztd_ctp（且带 CTP001 账户），两个前提互斥。本用例只需要 master +
/// dzweb（无 md / 策略），restart 的成本与干扰面都可控。
class SmokeTdLifecycleTest : public SmokeFixtureBase {
protected:
    void SetUp() override {
        // 冲突检测 (NamedSemaphore 机器全局): 与主冒烟用例同款口径 (CI 用 DZ_SMOKE_STRICT=1)
        if (event_channel_semaphore_exists()) {
            if (smoke_strict()) {
                FAIL() << "dz.sem.dzevent already exists (dev stack running?) - DZ_SMOKE_STRICT=1";
                return;
            }
            GTEST_SKIP() << "dz.sem.dzevent already exists (dev stack running?); "
                            "set DZ_SMOKE_STRICT=1 to fail instead of skip";
        }

        home_ = std::filesystem::temp_directory_path() /
                ("dz_smoke_td_lifecycle_" + std::to_string(this_process::pid()));
        std::error_code ec;
        std::filesystem::remove_all(home_, ec);
        std::filesystem::create_directories(home_ / "configs", ec);
        ASSERT_FALSE(ec) << "create temp home failed: " << ec.message();
        orig_home_ = env::get("DZTRADER_HOME");
        env::set("DZTRADER_HOME", home_.string());

        out_dir_ = this_process::exe_dir().parent_path();
        webui_port_ = 20000 + ((this_process::pid() + 11) % 30000);

        // dztraderd.json 只注册 dzweb：**刻意没有 td 段** —— 这是 POST start 走 master
        // 动态注册路径的前提（主冒烟用例的 home 预注册 dztd_ctp，不能复用那个夹具）。
        {
            const nlohmann::json cfg = {
                {"log", nlohmann::json::object()},
                {"master", nlohmann::json::object()},
                {"shm",
                 {{"meta_file_size", 1048576},
                  {"event",
                   {{"page_size_mb", 1},
                    {"preload_points", nlohmann::json::object()},
                    {"check_interval_min", 5},
                    {"check_pages", 1},
                    {"check_bytes", 0}}}}},
                {"webui",
                 {{"args", nlohmann::json::array()},
                  {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}}},
            };
            std::ofstream ofs(home_ / "configs" / "dztraderd.json");
            ofs << cfg.dump();
            ASSERT_TRUE(static_cast<bool>(ofs)) << "write dztraderd.json failed";
        }
        // 不写 configs/dztd_ctp.json：启动路径同时回归「配置文件缺失自愈 + 零账户运行」
        // （契约 td-config §6 / ADR 0053）。
        ASSERT_TRUE(write_webui_config(home_ / "configs", webui_port_, "0.0.0.0", "info",
                                       "smoke_td_lifecycle_secret", 100))
            << "write webui.json failed";

        master_exe_ = out_dir_ /
                      "dztraderd"
#ifdef _WIN32
                      ".exe"
#endif
            ;
        ASSERT_TRUE(start_master()) << "master spawn failed";
    }

    void TearDown() override {
        // 断言提前失败时的兜底：先经事件通道定向 SHUTDOWN（与主用例同款），再按记录
        // 的 pid 清理 —— master 被强杀不会回收子进程，孤儿会占机器全局信号量/端口。
        if (::testing::Test::HasFailure() && writer_ && master_ && master_->pid() != 0 &&
            process_alive(static_cast<uint32_t>(master_->pid()))) {
            for (const char* target : {"dztd_ctp", "dzweb"}) {
                platform::write_ext_inst_raw(*writer_, dztrader::FRAME_SHUTDOWN, target);
            }
            writer_->notify_subscribers();
            ioc_.run_for(1500ms);
        }
        reader_.reset();
        writer_.reset();
        for (const auto& pid : {dztd_pid_, dzweb_pid_}) {
            if (pid.has_value() && process_alive(*pid)) {
                force_kill_pid(*pid);
            }
        }
        if (master_ && master_->pid() != 0 &&
            process_alive(static_cast<uint32_t>(master_->pid()))) {
            force_kill_pid(static_cast<uint32_t>(master_->pid()));
        }
        ioc_.run_for(1s);
        master_.reset();
        if (::testing::Test::HasFailure()) {
            dump_log_tail(home_ / "logs", "dztraderd_", 120);
            dump_log_tail(home_ / "logs", "dzweb_", 200);
            dump_log_tail(home_ / "logs", "dztd_ctp_", 120);
        }
        if (orig_home_) {
            env::set("DZTRADER_HOME", *orig_home_);
        } else {
            env::unset("DZTRADER_HOME");
        }
        std::error_code ec;
        if (env::get("DZ_SMOKE_KEEP_HOME") != "1") {
            std::filesystem::remove_all(home_, ec);
        } else {
            std::fprintf(stderr, "--- smoke test: kept temp home for diagnosis: %s ---\n",
                         home_.string().c_str());
        }
    }

    /// 启动（或重启）master：restart 复用同一 home / 配置文件 —— 这正是「重启后是否
    /// 再拉起」的验证方式（master 启动时按 dztraderd.json 无差别拉起）。
    bool start_master() {
        master_.reset();
        ProcessEntry entry;
        entry.name = "dztraderd";
        entry.category = Category::GatewayMd;  // 类别不影响 ChildProcess 行为 (仅日志/命名)
        entry.exe = master_exe_;
        master_ = ChildProcess::create(ioc_, std::move(entry));
        boost::system::error_code spawn_ec;
        if (!master_->start(spawn_ec)) {
            std::fprintf(stderr, "--- smoke: master spawn failed | exe=%s error=\"%s\" ---\n",
                         master_exe_.string().c_str(), spawn_ec.message().c_str());
            return false;
        }
        return true;
    }

    /// 轮询 /health 直到 dzweb 起来（首次启动与 restart 之后共用）。
    bool wait_health(int timeout_ms) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (http_get_health()) {
                return true;
            }
            ioc_.run_for(100ms);
        }
        return http_get_health();
    }

    // ── 帧投影：契约 §2.10 的三类生效信号 ───────────────────────────────

    /// 排空事件通道，并把本用例关心的三类帧投影为「最新状态」：
    /// - RTN_PROCESS_CONFIG 全量映射：条目增删的权威信号（契约 process）
    /// - RTN_PROCESS_STATUS：进程状态翻转（Running / Stopped + event）
    /// - RTN_TD_CONFIG：网关脱敏配置，accounts[] = 账户注册表 reconcile 的来源
    void pump_frames() {
        for (auto& f : drain_available(*reader_)) {
            if (!f.has_payload) {
                continue;
            }
            if (f.type == dztrader::FRAME_RTN_PROCESS_CONFIG) {
                latest_process_config_ = f.payload;
            } else if (f.type == dztrader::FRAME_RTN_PROCESS_STATUS) {
                latest_statuses_[f.payload.value("name", "")] = f.payload;
            } else if (f.type == dztrader::FRAME_TD_RTN_CONFIG) {
                latest_td_configs_[f.instance_id] = f.payload;
            }
        }
    }

    /// 最新 RTN_PROCESS_CONFIG 中某进程的配置条目（尚无帧/条目不存在 = nullopt）。
    std::optional<nlohmann::json> process_config_entry(const std::string& name) const {
        if (!latest_process_config_ || !latest_process_config_->is_object() ||
            !latest_process_config_->contains(name)) {
            return std::nullopt;
        }
        return (*latest_process_config_)[name];
    }

    /// 最新 RTN_PROCESS_STATUS 中某进程的状态载荷。
    std::optional<nlohmann::json> process_status_of(const std::string& name) const {
        const auto it = latest_statuses_.find(name);
        if (it == latest_statuses_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    bool process_state_is(const std::string& name, const std::string& state) const {
        const auto status = process_status_of(name);
        return status.has_value() && status->value("state", "") == state;
    }

    std::optional<std::uint32_t> process_pid_of(const std::string& name) const {
        const auto status = process_status_of(name);
        if (!status.has_value()) {
            return std::nullopt;
        }
        const int pid = status->value("pid", 0);
        if (pid <= 0) {
            return std::nullopt;
        }
        return static_cast<std::uint32_t>(pid);
    }

    /// 最新 RTN_TD_CONFIG 中该网关的 account_id 集合（账户注册表 reconcile 的输入）。
    std::set<std::string> td_config_account_ids(const std::string& gateway) const {
        std::set<std::string> ids;
        const auto it = latest_td_configs_.find(gateway);
        if (it == latest_td_configs_.end() || !it->second.is_object() ||
            !it->second.contains("accounts") || !it->second["accounts"].is_array()) {
            return ids;
        }
        for (const auto& account : it->second["accounts"]) {
            if (account.is_object() && account.contains("account_id") &&
                account["account_id"].is_string()) {
                ids.insert(account["account_id"].get<std::string>());
            }
        }
        return ids;
    }

    // ── REST 投影 ───────────────────────────────────────────────────────

    /// GET /api/td/gateways/available 中查一条（按 name）；请求失败或没有该条 = nullopt。
    std::optional<nlohmann::json> available_gateway(const std::string& name) {
        const auto body = api_get_json("/api/td/gateways/available");
        if (!body || !body->is_array()) {
            return std::nullopt;
        }
        for (const auto& item : *body) {
            if (item.is_object() && item.value("name", "") == name) {
                return item;
            }
        }
        return std::nullopt;
    }

    /// GET /api/td/accounts（账户注册表投影）中是否有该账户。
    bool registry_has_account(const std::string& account_id) {
        const auto body = api_get_json("/api/td/accounts");
        if (!body || !body->is_object() || !body->value("available", false) ||
            !body->contains("accounts") || !(*body)["accounts"].is_array()) {
            return false;
        }
        for (const auto& account : (*body)["accounts"]) {
            if (account.is_object() && account.value("account_id", "") == account_id) {
                return true;
            }
        }
        return false;
    }

    /// GET /api/processes（进程镜像投影）中某进程的状态条目。
    std::optional<nlohmann::json> rest_process_entry(const std::string& name) {
        const auto body = api_get_json("/api/processes");
        if (!body || !body->is_object() || !body->contains("processes") ||
            !(*body)["processes"].is_array()) {
            return std::nullopt;
        }
        for (const auto& process : (*body)["processes"]) {
            if (process.is_object() && process.value("name", "") == name) {
                return process;
            }
        }
        return std::nullopt;
    }

    /// 进程名集合（用于「重启后未复活」断言：新 master 的镜像只含它注册的进程）。
    std::set<std::string> rest_process_names() {
        std::set<std::string> names;
        const auto body = api_get_json("/api/processes");
        if (!body || !body->is_object() || !body->contains("processes") ||
            !(*body)["processes"].is_array()) {
            return names;
        }
        for (const auto& process : (*body)["processes"]) {
            if (process.is_object()) {
                names.insert(process.value("name", ""));
            }
        }
        return names;
    }

    // ── 配置文件投影（dztraderd.json 的 td 段 = 进程存在性真相源）───────────

    /// 读 dztraderd.json 中 td 段的条目映射（文件/段缺失 = 空 object）。
    nlohmann::json master_config_td_entries() const {
        std::ifstream ifs(home_ / "configs" / "dztraderd.json");
        if (!ifs) {
            return nlohmann::json::object();
        }
        nlohmann::json cfg;
        try {
            ifs >> cfg;
        } catch (const std::exception&) {
            return nlohmann::json::object();  // 原子写的中间态：调用方用 wait_until 重试
        }
        if (!cfg.is_object() || !cfg.contains("td") || !cfg["td"].is_object()) {
            return nlohmann::json::object();
        }
        return cfg["td"];
    }

    std::set<std::string> master_config_td_gateways() const {
        std::set<std::string> names;
        const auto entries = master_config_td_entries();
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            names.insert(it.key());
        }
        return names;
    }

    std::optional<nlohmann::json> master_config_td_entry(const std::string& name) const {
        const auto entries = master_config_td_entries();
        if (!entries.is_object() || !entries.contains(name)) {
            return std::nullopt;
        }
        return entries[name];
    }

    /// 失败诊断: 在 home/logs 下某前缀日志里找 needle，返回最多 max_lines 条匹配行。
    std::string grep_log(const std::string& prefix,
                         const std::string& needle,
                         int max_lines = 5) const {
        std::string out;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(home_ / "logs", ec), end; !ec && it != end;
             it.increment(ec)) {
            if (!it->path().filename().string().starts_with(prefix)) {
                continue;
            }
            std::ifstream ifs(it->path());
            std::string line;
            int found = 0;
            while (found < max_lines && std::getline(ifs, line)) {
                if (line.find(needle) != std::string::npos) {
                    out += "  " + line + "\n";
                    ++found;
                }
            }
        }
        return out.empty() ? std::string("  <no matching line>\n") : out;
    }

    // ── 成员 ────────────────────────────────────────────────────────────

    /// 最新全量 RTN_PROCESS_CONFIG（尚无帧 = nullopt）
    std::optional<nlohmann::json> latest_process_config_;
    std::map<std::string, nlohmann::json> latest_statuses_;
    std::map<std::string, nlohmann::json> latest_td_configs_;
    /// 供 TearDown 兜底清理的 pid（master 被强杀不会回收子进程）
    std::optional<std::uint32_t> dztd_pid_;
    std::optional<std::uint32_t> dzweb_pid_;
};

TEST_F(SmokeTdLifecycleTest, GatewayStartAccountGuardRemoveAndMasterRestart) {
    // 1. 基础设施就绪：webui 健康 → 事件通道 → REST 登录（与主冒烟用例同一套原语）
    ASSERT_TRUE(wait_health(30000))
        << "dzweb /health not 200 within 30s (port=" << webui_port_ << ")";
    ASSERT_TRUE(open_event_channel()) << "event channel not created by master within 20s";
    ASSERT_TRUE(wait_until([&] { return login(); }, 15000, [] {}))
        << "POST /api/login did not return 200 with token within 15s";

    // 2. 基线：dztd_ctp 在 App Root 可扫描但**未注册**（added=false / running=false，
    //    display_name 回退进程名）。start 之后 added/running 的翻转以这条为前提。
    {
        const auto gateway = available_gateway("dztd_ctp");
        ASSERT_TRUE(gateway.has_value()) << "GET /api/td/gateways/available missing dztd_ctp";
        EXPECT_EQ(gateway->value("display_name", ""), "dztd_ctp")
            << "unregistered gateway display_name must fall back to name | gateway="
            << gateway->dump();
        EXPECT_FALSE(gateway->value("added", true))
            << "dztd_ctp unexpectedly registered before start | gateway=" << gateway->dump();
        EXPECT_FALSE(gateway->value("running", true))
            << "dztd_ctp unexpectedly running before start | gateway=" << gateway->dump();
    }

    // 3. POST start（带 display_name）：master 动态注册 + 拉起。REST 200 只表示帧已写入，
    //    生效以 process_config / process_status 为准（契约 rest §2.10）。
    {
        HttpClient http(ioc_, webui_port_);
        const nlohmann::json body = {{"display_name", "CTP交易"}};
        const HttpResponse resp =
            http.post("/api/td/gateways/dztd_ctp/start", body.dump(), auth_token_);
        ASSERT_TRUE(resp.ok()) << "POST /api/td/gateways/dztd_ctp/start failed | status="
                               << resp.status << " body=" << resp.body << " error=" << resp.error;
        ASSERT_TRUE(resp.json_ok && resp.json.value("ok", false))
            << "start response is not {\"ok\":true} | body=" << resp.body;
    }
    const auto saw_started = [&] {
        pump_frames();
        const auto entry = process_config_entry("dztd_ctp");
        return entry.has_value() && entry->value("display_name", "") == "CTP交易" &&
               process_state_is("dztd_ctp", "Running");
    };
    ASSERT_TRUE(wait_until(saw_started, 30000, [&] { send_full_snapshot_query(); }))
        << "dynamic start did not yield process_config entry + Running within 30s | status="
        << (process_status_of("dztd_ctp") ? process_status_of("dztd_ctp")->dump()
                                          : std::string("<no RTN_PROCESS_STATUS>"));
    dztd_pid_ = process_pid_of("dztd_ctp");
    ASSERT_TRUE(dztd_pid_.has_value()) << "Running status carries no pid";

    // 3b. 持久化语义：dztraderd.json 的 td 段出现该条目（master 重启的输入 = 配置）。
    ASSERT_TRUE(wait_until(
        [&] {
            const auto entry = master_config_td_entry("dztd_ctp");
            return entry.has_value() && entry->contains("display_name") &&
                   (*entry)["display_name"] == "CTP交易";
        },
        10000, [] {}))
        << "dztraderd.json td.dztd_ctp missing after dynamic registration";
    // 3c. available 翻转（REST 投影与 process_config / process_status 同源）
    ASSERT_TRUE(wait_until(
        [&] {
            const auto gateway = available_gateway("dztd_ctp");
            return gateway.has_value() && gateway->value("added", false) &&
                   gateway->value("running", false) &&
                   gateway->value("display_name", "") == "CTP交易";
        },
        10000, [] {}));

    // 4. 加账户：POST /api/td/accounts → RTN_TD_CONFIG → 账户注册表可见（#438 端点 +
    //    #251 注册表 reconcile 的跨进程全链路）。
    //    POST 预检要求 dzweb 镜像里网关已 Running；它与上一步的帧异步，故失败时靠
    //    wait_until 重试（镜像后到，重试是幂等的：成功的第一次直接返回 true）。
    const nlohmann::json add_body = {{"gateway", "dztd_ctp"},
                                     {"account",
                                      {{"account_id", "SMOKE440"},
                                       {"account_name", "冒烟账户四四零"},
                                       {"enabled", true},
                                       {"risk_control_enabled", false},
                                       {"ext",
                                        {{"broker_id", "9999"},
                                         {"password", ""},
                                         {"product_info", ""},
                                         {"frontends", nlohmann::json::array()},
                                         {"auth_code", ""},
                                         {"app_id", ""},
                                         {"flow_dir", ""}}}}}};
    const std::string account_id = add_body["account"]["account_id"].get<std::string>();
    std::string add_account_error = "<not attempted>";
    const auto add_account = [&] {
        HttpClient http(ioc_, webui_port_);
        const HttpResponse resp = http.post("/api/td/accounts", add_body.dump(), auth_token_);
        add_account_error = "status=" + std::to_string(resp.status) + " body=" + resp.body;
        return resp.ok();
    };
    ASSERT_TRUE(wait_until(add_account, 15000, [] {}))
        << "POST /api/td/accounts failed | " << add_account_error;
    ASSERT_TRUE(wait_until(
        [&] {
            pump_frames();
            return td_config_account_ids("dztd_ctp").contains(account_id);
        },
        20000, [&] { send_full_snapshot_query(); }))
        << "RTN_TD_CONFIG does not carry the added account | td_config="
        << (latest_td_configs_.count("dztd_ctp") ? latest_td_configs_["dztd_ctp"].dump()
                                                 : std::string("<no RTN_TD_CONFIG>"))
        << " | last_account_post=" << add_account_error << " | dzweb dispatch log:\n"
        << grep_log("dzweb_", "td account config") << " | td modify log:\n"
        << grep_log("dztd_ctp_", "modify config");
    ASSERT_TRUE(wait_until([&] { return registry_has_account(account_id); }, 15000, [] {}))
        << "account registry does not expose the added account after RTN_TD_CONFIG";

    // 5. 带账户 DELETE：服务端 guard 回 409 gateway_has_accounts，且**不写 Remove 帧**
    //    （接口仍在 process_config 中、仍 Running）。拒绝是同步的，但「未写帧」的检查
    //    不能只看拒绝瞬间：若服务端误写 Remove 帧，进程状态/配置镜像会在随后 1s 内翻转，
    //    故用观察窗（快照查询触发收敛），窗口内任一条目消失或非 Running 即视为违规。
    {
        HttpClient http(ioc_, webui_port_);
        const HttpResponse resp = http.del("/api/td/gateways/dztd_ctp", auth_token_);
        ASSERT_EQ(resp.status, 409) << "DELETE with accounts must be rejected | body=" << resp.body;
        ASSERT_TRUE(resp.json_ok) << "409 body is not json | body=" << resp.body;
        EXPECT_EQ(resp.json.value("code", ""), "gateway_has_accounts") << "body=" << resp.body;
        const auto guard_violated = [&] {
            pump_frames();
            return !process_config_entry("dztd_ctp").has_value() ||
                   !process_state_is("dztd_ctp", "Running");
        };
        EXPECT_FALSE(wait_until(guard_violated, 1000, [&] { send_full_snapshot_query(); }))
            << "guard rejection must not write Remove frame / stop the gateway (1s window)";
    }

    // 6. 删账户：RTN_TD_CONFIG 去掉该账户 + 注册表不再可见。
    {
        HttpClient http(ioc_, webui_port_);
        const HttpResponse resp = http.del("/api/td/accounts/" + account_id, auth_token_);
        ASSERT_TRUE(resp.ok()) << "DELETE account failed | status=" << resp.status
                               << " body=" << resp.body;
    }
    ASSERT_TRUE(wait_until(
        [&] {
            pump_frames();
            return !td_config_account_ids("dztd_ctp").contains(account_id);
        },
        20000, [&] { send_full_snapshot_query(); }))
        << "RTN_TD_CONFIG still carries the removed account";
    ASSERT_TRUE(wait_until([&] { return !registry_has_account(account_id); }, 15000, [] {}))
        << "account registry still exposes the removed account";

    // 7. DELETE 移除接口：process_config 条目消失（移除完成的权威信号）+ 进程停止 +
    //    dztraderd.json td 段条目删除（master 重启的输入）。
    {
        HttpClient http(ioc_, webui_port_);
        const HttpResponse resp = http.del("/api/td/gateways/dztd_ctp", auth_token_);
        ASSERT_TRUE(resp.ok()) << "DELETE gateway failed | status=" << resp.status
                               << " body=" << resp.body << " error=" << resp.error;
    }
    ASSERT_TRUE(wait_until(
        [&] {
            pump_frames();
            return !process_config_entry("dztd_ctp").has_value();
        },
        20000, [&] { send_full_snapshot_query(); }))
        << "process_config entry did not disappear after DELETE";
    ASSERT_TRUE(wait_until(
        [&] {
            pump_frames();
            return process_state_is("dztd_ctp", "Stopped");
        },
        20000, [] {}))
        << "dztd_ctp did not reach Stopped after DELETE";
    const auto dztd_pid = dztd_pid_;
    ASSERT_TRUE(dztd_pid.has_value());
    ASSERT_TRUE(wait_until([&] { return !process_alive(*dztd_pid); }, 10000, [] {}))
        << "dztd_ctp process still alive after DELETE";
    ASSERT_TRUE(
        wait_until([&] { return !master_config_td_gateways().contains("dztd_ctp"); }, 10000, [] {}))
        << "dztraderd.json td section still contains dztd_ctp after DELETE";
    ASSERT_TRUE(wait_until(
        [&] {
            const auto gateway = available_gateway("dztd_ctp");
            return gateway.has_value() && !gateway->value("added", true) &&
                   !gateway->value("running", true);
        },
        10000, [] {}))
        << "available did not fall back to added=false/running=false after DELETE";

    // 8. master 重启后不再拉起（Remove 持久化语义）：先停 dzweb（定向 SHUTDOWN，避免重启
    //    窗口端口冲突），再强杀 master，用同一 home / 配置文件重新 spawn。
    const auto dzweb_status = rest_process_entry("dzweb");
    ASSERT_TRUE(dzweb_status.has_value()) << "GET /api/processes missing dzweb";
    const int dzweb_pid_value = dzweb_status->value("pid", 0);
    ASSERT_GT(dzweb_pid_value, 0) << "dzweb status carries no pid";
    dzweb_pid_ = static_cast<std::uint32_t>(dzweb_pid_value);
    const auto send_webui_shutdown = [&] {
        writer_->refresh_subscribers();
        platform::write_ext_inst_raw(*writer_, dztrader::FRAME_SHUTDOWN, "dzweb");
        writer_->notify_subscribers();
    };
    send_webui_shutdown();
    ASSERT_TRUE(wait_until([&] { return !process_alive(*dzweb_pid_); }, 15000, send_webui_shutdown))
        << "dzweb did not exit after directed SHUTDOWN within 15s";
    const auto master_pid = static_cast<std::uint32_t>(master_->pid());
    ASSERT_NE(master_pid, 0U);
    force_kill_pid(master_pid);
    ASSERT_TRUE(wait_until([&] { return !process_alive(master_pid); }, 10000, [] {}))
        << "master did not exit within 10s after force kill";

    // 重启前丢弃旧通道句柄与旧帧投影：新 master 的镜像必须从零观察。
    reader_.reset();
    writer_.reset();
    latest_process_config_.reset();
    latest_statuses_.clear();
    latest_td_configs_.clear();

    ASSERT_TRUE(start_master()) << "master restart failed";
    ASSERT_TRUE(wait_health(30000))
        << "dzweb /health not 200 within 30s after master restart (port=" << webui_port_ << ")";
    // 重开事件通道：TearDown 的失败兜底要靠 writer_ 定向 SHUTDOWN 新 dzweb。新 master
    // 的 child pid 在断言提前失败时可能还来不及从 /api/processes 记录，而旧 writer_ 指向
    // 被杀 master 的通道句柄也不可靠——故 restart 成功后立即重建 writer/reader 句柄。
    ASSERT_TRUE(open_event_channel()) << "event channel not reopened after master restart";
    auth_token_.clear();
    ASSERT_TRUE(wait_until([&] { return login(); }, 15000, [] {}))
        << "login after master restart failed";
    // 尽早（best-effort）记录重启后的 dzweb pid 供 TearDown 兜底清理：/api/processes
    // 镜像可能尚未填充，轮询 5s 收窄窗口；尾部在镜像确认填充后会再取一次并硬断言。
    (void)wait_until(
        [&] {
            const auto webui = rest_process_entry("dzweb");
            if (!webui.has_value()) {
                return false;
            }
            const int pid = webui->value("pid", 0);
            if (pid <= 0) {
                return false;
            }
            dzweb_pid_ = static_cast<std::uint32_t>(pid);
            return true;
        },
        5000, [] {});
    // 新 master 的进程镜像必须先被观察到（dzweb 在新 master 的配置条目里），否则
    // 「没有 dztd_ctp」可能只是镜像尚未填充 —— 先等 dzweb 出现，再断言它不存在。
    ASSERT_TRUE(wait_until([&] { return rest_process_names().contains("dzweb"); }, 30000, [] {}))
        << "GET /api/processes does not expose dzweb after restart (mirror not populated)";
    const auto names_after_restart = rest_process_names();
    ASSERT_TRUE(names_after_restart.contains("dzweb")) << "process mirror flapped after restart";
    EXPECT_FALSE(names_after_restart.contains("dztd_ctp"))
        << "dztd_ctp resurrected after master restart (Remove was not persisted)";
    {
        const auto gateway = available_gateway("dztd_ctp");
        ASSERT_TRUE(gateway.has_value()) << "GET /api/td/gateways/available missing dztd_ctp";
        EXPECT_FALSE(gateway->value("added", true))
            << "dztd_ctp registered again after master restart | gateway=" << gateway->dump();
        EXPECT_FALSE(gateway->value("running", true))
            << "dztd_ctp running after master restart | gateway=" << gateway->dump();
        EXPECT_EQ(gateway->value("display_name", ""), "dztd_ctp")
            << "after restart display_name must fall back to name | gateway=" << gateway->dump();
    }
    EXPECT_FALSE(master_config_td_gateways().contains("dztd_ctp"))
        << "dztraderd.json td section resurrected dztd_ctp after master restart";
    // 镜像此时必然已填充（上一等待成功）：记录重启后的 dzweb pid 供 TearDown 兜底清理。
    const auto new_webui = rest_process_entry("dzweb");
    ASSERT_TRUE(new_webui.has_value());
    const int new_webui_pid = new_webui->value("pid", 0);
    ASSERT_GT(new_webui_pid, 0) << "restarted dzweb status carries no pid";
    dzweb_pid_ = static_cast<std::uint32_t>(new_webui_pid);
}

/// 行情库建库失败**不阻塞 master 启动**（#642 AC / ADR 0073 决策 4）。
///
/// 构造：把 `db/market.db` 预先做成**目录**，于是 `ensure_market_db` 在
/// 「不是普通文件」处失败。断言的是进程级可观察行为，而不是函数返回值——
/// 这正是 AC 的措辞（「记 ERROR、进程不退」），此前的单测只到函数边界。
///
/// 为什么不与主 fixture 合并：主 fixture 的 master 启动期必然建库成功（ADR 0073），
/// 与本用例的前提互斥。这里只起 dztraderd，不配置任何子进程网关。
class SmokeMarketDbFailureTest : public ::testing::Test {
protected:
    void SetUp() override {
        home_ = std::filesystem::temp_directory_path() /
                ("dz_smoke_market_db_fail_" + std::to_string(this_process::pid()));
        std::error_code ec;
        std::filesystem::remove_all(home_, ec);
        std::filesystem::create_directories(home_ / "configs", ec);
        ASSERT_FALSE(ec) << "create temp home failed: " << ec.message();
        orig_home_ = env::get("DZTRADER_HOME");
        env::set("DZTRADER_HOME", home_.string());

        // 前置：market.db 的位置先是一个目录 —— 建库必然失败，且不该被改名/删除
        std::filesystem::create_directories(home_ / "db" / "market.db", ec);
        ASSERT_FALSE(ec) << "pre-create blocking directory failed: " << ec.message();

        // 最小 master 配置：不配置任何网关/策略，把无关启动路径压到最简
        {
            const nlohmann::json cfg = {
                {"log", nlohmann::json::object()},
                {"master", nlohmann::json::object()},
                {"shm",
                 {{"meta_file_size", 1048576},
                  {"event",
                   {{"page_size_mb", 1},
                    {"preload_points", nlohmann::json::object()},
                    {"check_interval_min", 5},
                    {"check_pages", 1},
                    {"check_bytes", 0}}}}},
            };
            std::ofstream ofs(home_ / "configs" / "dztraderd.json");
            ofs << cfg.dump();
            ASSERT_TRUE(static_cast<bool>(ofs)) << "write dztraderd.json failed";
        }

        out_dir_ = this_process::exe_dir().parent_path();
        const auto master_exe = out_dir_ /
                                "dztraderd"
#ifdef _WIN32
                                ".exe"
#endif
            ;
        ProcessEntry entry;
        entry.name = "dztraderd";
        entry.category = Category::GatewayMd;  // 类别不影响 ChildProcess 行为
        entry.exe = master_exe;
        master_ = ChildProcess::create(ioc_, std::move(entry));
        boost::system::error_code spawn_ec;
        ASSERT_TRUE(master_->start(spawn_ec)) << "master spawn failed | exe=" << master_exe.string()
                                              << " error=\"" << spawn_ec.message() << "\"";
    }

    void TearDown() override {
        if (master_ && master_->pid() != 0 &&
            process_alive(static_cast<uint32_t>(master_->pid()))) {
            force_kill_pid(static_cast<uint32_t>(master_->pid()));
            ioc_.run_for(1s);
        }
        master_.reset();
        if (::testing::Test::HasFailure()) {
            dump_log_tail(home_ / "logs", "dztraderd_", 60);
        }
        if (orig_home_) {
            env::set("DZTRADER_HOME", *orig_home_);
        } else {
            env::unset("DZTRADER_HOME");
        }
        std::error_code ec;
        if (env::get("DZ_SMOKE_KEEP_HOME") != "1") {
            std::filesystem::remove_all(home_, ec);
        }
    }

    /// 在 home/logs/dztraderd_*.log 里找一行含 needle 的日志（失败诊断用）
    [[nodiscard]] bool master_log_contains(const std::string& needle) const {
        std::error_code ec;
        for (std::filesystem::directory_iterator it(home_ / "logs", ec), end; !ec && it != end;
             it.increment(ec)) {
            if (!it->path().filename().string().starts_with("dztraderd_")) {
                continue;
            }
            std::ifstream ifs(it->path());
            std::string line;
            while (std::getline(ifs, line)) {
                if (line.find(needle) != std::string::npos) {
                    return true;
                }
            }
        }
        return false;
    }

    std::filesystem::path home_;
    std::filesystem::path out_dir_;
    std::optional<std::string> orig_home_;
    boost::asio::io_context ioc_;
    std::shared_ptr<ChildProcess> master_;
};

TEST_F(SmokeMarketDbFailureTest, StartupContinuesWhenMarketDbBuildFails) {
    const auto master_pid = static_cast<std::uint32_t>(master_->pid());
    ASSERT_GT(master_pid, 0);

    // AC：建库失败记 ERROR（日志行可查，文案见 main.cpp §6.6）
    bool logged = false;
    bool alive = false;
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (std::chrono::steady_clock::now() < deadline) {
        ioc_.run_for(100ms);
        logged = master_log_contains("market db init failed");
        alive = process_alive(master_pid);
        if (logged) {
            break;
        }
        // 进程若在建库失败后退出，就没有「继续启动」可言 —— 提前失败更易诊断
        ASSERT_TRUE(alive) << "master exited after market db build failure";
    }
    EXPECT_TRUE(logged) << "master did not log the market db init failure (ERROR line missing)";

    // AC：进程不退 —— 建库失败后 master 仍在运行（继续到 ShmManager/子进程阶段）
    EXPECT_TRUE(process_alive(master_pid))
        << "master exited after market db build failure (must continue starting)";

    // 失败路径不得破坏用户文件系统：占位的目录仍在，且没有半建出库文件
    EXPECT_TRUE(std::filesystem::is_directory(home_ / "db" / "market.db"))
        << "blocking directory was removed or renamed";
}

}  // namespace
}  // namespace dztrader
