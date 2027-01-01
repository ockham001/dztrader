// 04-process 契约类型层测试：帧号、枚举、结构体、校验
#include <dztrader/core/core_data_type.h>  // 帧号常量
#include <dztrader/platform/process.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::test {

using namespace dztrader::platform;

// --- 帧号与帧头布局（契约 process：四个帧均使用 dztrader::ExtFrameHeader，无 instance_id）---

// 进程帧的编号分配不变量（值只写在 types.h / core_data_type.h; 这里只断言连号）
TEST(ProcessTest, FrameTypes) {
    EXPECT_EQ(dztrader::FRAME_RTN_PROCESS_STATUS, dztrader::FRAME_REQUEST_PROCESS_CONTROL + 1);
    EXPECT_EQ(dztrader::FRAME_SET_PROCESS_CONFIG, dztrader::FRAME_REQUEST_PROCESS_CONTROL + 2);
    EXPECT_EQ(dztrader::FRAME_RTN_PROCESS_CONFIG, dztrader::FRAME_REQUEST_PROCESS_CONTROL + 3);
}

// --- 枚举序列化（契约 process；PascalCase 字符串）---

TEST(ProcessTest, ProcessActionSerializesToPascalCase) {
    EXPECT_EQ(nlohmann::json(ProcessAction::Start).get<std::string>(), "Start");
    EXPECT_EQ(nlohmann::json(ProcessAction::Stop).get<std::string>(), "Stop");
    EXPECT_EQ(nlohmann::json(ProcessAction::Remove).get<std::string>(), "Remove");
}

TEST(ProcessTest, ChildStateSerializesToPascalCase) {
    EXPECT_EQ(nlohmann::json(ChildState::Starting).get<std::string>(), "Starting");
    EXPECT_EQ(nlohmann::json(ChildState::Running).get<std::string>(), "Running");
    EXPECT_EQ(nlohmann::json(ChildState::Stopping).get<std::string>(), "Stopping");
    EXPECT_EQ(nlohmann::json(ChildState::Stopped).get<std::string>(), "Stopped");
    EXPECT_EQ(nlohmann::json(ChildState::Crashed).get<std::string>(), "Crashed");
}

TEST(ProcessTest, ProcessEventSerializesToPascalCase) {
    EXPECT_EQ(nlohmann::json(ProcessEvent::StartSucceeded).get<std::string>(), "StartSucceeded");
    EXPECT_EQ(nlohmann::json(ProcessEvent::StartFailed).get<std::string>(), "StartFailed");
    EXPECT_EQ(nlohmann::json(ProcessEvent::StopSucceeded).get<std::string>(), "StopSucceeded");
    EXPECT_EQ(nlohmann::json(ProcessEvent::StopFailed).get<std::string>(), "StopFailed");
    EXPECT_EQ(nlohmann::json(ProcessEvent::RemoveSucceeded).get<std::string>(), "RemoveSucceeded");
    EXPECT_EQ(nlohmann::json(ProcessEvent::RemoveFailed).get<std::string>(), "RemoveFailed");
}

TEST(ProcessTest, EnumRoundTrip) {
    for (auto a : {ProcessAction::Start, ProcessAction::Stop, ProcessAction::Remove}) {
        EXPECT_EQ(nlohmann::json(a).get<ProcessAction>(), a);
    }
    for (auto s : {ChildState::Starting, ChildState::Running, ChildState::Stopping,
                   ChildState::Stopped, ChildState::Crashed}) {
        EXPECT_EQ(nlohmann::json(s).get<ChildState>(), s);
    }
    for (auto e :
         {ProcessEvent::StartSucceeded, ProcessEvent::StartFailed, ProcessEvent::StopSucceeded,
          ProcessEvent::StopFailed, ProcessEvent::RemoveSucceeded, ProcessEvent::RemoveFailed}) {
        EXPECT_EQ(nlohmann::json(e).get<ProcessEvent>(), e);
    }
}

TEST(ProcessTest, EnumRejectsInvalidString) {
    EXPECT_THROW(nlohmann::json("Restart").get<ProcessAction>(), nlohmann::json::exception);
    EXPECT_THROW(nlohmann::json("running").get<ChildState>(), nlohmann::json::exception);
    EXPECT_THROW(nlohmann::json("startsucceeded").get<ProcessEvent>(),
                 nlohmann::json::exception);  // 大小写敏感
}

// --- RestartPolicy（契约 process）---

TEST(ProcessTest, RestartPolicySerializes) {
    RestartPolicy p{.enabled = true, .max_attempts = 5, .backoff_sec = 10};
    nlohmann::json j = p;
    EXPECT_EQ(j["enabled"], true);
    EXPECT_EQ(j["max_attempts"], 5);
    EXPECT_EQ(j["backoff_sec"], 10);
    // 全量角色：三字段必填（契约 process），缺失任一抛异常
    EXPECT_THROW((nlohmann::json{{"enabled", true}, {"max_attempts", 3}}).get<RestartPolicy>(),
                 nlohmann::json::exception);
}

TEST(ProcessTest, RestartPolicyRoundTrip) {
    RestartPolicy p{.enabled = true, .max_attempts = 3, .backoff_sec = 1};
    EXPECT_EQ(nlohmann::json(p).get<RestartPolicy>().max_attempts, 3);
}

// --- ProcessConfig 全量角色（契约 process）---

TEST(ProcessTest, ProcessConfigSerializes) {
    ProcessConfig c;
    c.args = {"--name", "dzmd_ctp"};
    c.env = {{"PATH", "/usr/bin"}};
    c.restart = {.enabled = true, .max_attempts = 5, .backoff_sec = 5};
    c.display_name = "CTP行情源";
    nlohmann::json j = c;
    EXPECT_EQ(j["args"], nlohmann::json::array({"--name", "dzmd_ctp"}));
    EXPECT_EQ(j["env"]["PATH"], "/usr/bin");
    EXPECT_EQ(j["restart"]["enabled"], true);
    EXPECT_EQ(j["display_name"], "CTP行情源");
}

TEST(ProcessTest, ProcessConfigOmitsEmptyDisplayName) {
    // display_name 空串与 nullopt 均省略（RTN wire 等价，契约 process"缺失=未设置"）
    ProcessConfig c;
    c.args = {};
    c.env = {};
    c.restart = {};
    c.display_name = "";
    nlohmann::json j = c;
    EXPECT_FALSE(j.contains("display_name"));
}

TEST(ProcessTest, ProcessConfigRequiresFullFields) {
    // 全量角色 args/env/restart 必须出现（契约 process），缺失抛异常
    EXPECT_THROW((nlohmann::json{{"env", nlohmann::json::object()}, {"restart", RestartPolicy{}}})
                     .get<ProcessConfig>(),
                 nlohmann::json::exception);
}

TEST(ProcessTest, ProcessConfigRoundTrip) {
    ProcessConfig c;
    c.args = {"-a"};
    c.env = {{"K", "V"}};
    c.restart = {.enabled = false, .max_attempts = 0, .backoff_sec = 5};
    auto loaded = nlohmann::json(c).get<ProcessConfig>();
    EXPECT_EQ(loaded.args, c.args);
    EXPECT_EQ(loaded.env, c.env);
    EXPECT_EQ(loaded.restart.max_attempts, 0);
    EXPECT_FALSE(loaded.display_name.has_value());
}

TEST(ProcessTest, ProcessConfigEmptyDisplayNameRoundTripsToNullopt) {
    // "" 序列化省略 → 反序列化为 nullopt（wire 语义等价）
    ProcessConfig c;
    c.args = {};
    c.env = {};
    c.restart = {};
    c.display_name = "";
    EXPECT_FALSE(nlohmann::json(c).get<ProcessConfig>().display_name.has_value());
    // 但显式空串可反序列化为 ""（保留内部区分）
    nlohmann::json j = {{"args", nlohmann::json::array()},
                        {"env", nlohmann::json::object()},
                        {"restart", RestartPolicy{}},
                        {"display_name", ""}};
    EXPECT_EQ(j.get<ProcessConfig>().display_name.value_or("x"), "");
}

// --- ProcessControlReq（契约 process）---

TEST(ProcessTest, ProcessControlReqSerializes) {
    ProcessControlReq req{.action = ProcessAction::Start, .target = "dzmd_ctp"};
    nlohmann::json j = req;
    EXPECT_EQ(j["action"], "Start");
    EXPECT_EQ(j["target"], "dzmd_ctp");
    EXPECT_FALSE(j.contains("config"));  // 无 config 不写字段
}

TEST(ProcessTest, ProcessControlReqWithConfigSerializes) {
    ProcessControlReq req{.action = ProcessAction::Start, .target = "dzmd_ctp"};
    req.config = nlohmann::json{{"display_name", "CTP行情源"}};
    nlohmann::json j = req;
    EXPECT_EQ(j["config"]["display_name"], "CTP行情源");
}

TEST(ProcessTest, ProcessControlReqRejectsNullConfig) {
    // config: null 校验失败（契约 process），反序列化抛异常
    EXPECT_THROW((nlohmann::json{{"action", "Start"}, {"target", "dzmd_ctp"}, {"config", nullptr}})
                     .get<ProcessControlReq>(),
                 std::runtime_error);
}

// --- ProcessStatus（契约 process）---

TEST(ProcessTest, ProcessStatusSerializes) {
    ProcessStatus st{.name = "dzmd_ctp", .state = ChildState::Running, .pid = 12345};
    st.display_name = "CTP行情";
    st.message = "ok";
    st.event = ProcessEvent::StartSucceeded;
    st.restart_pending = true;
    nlohmann::json j = st;
    EXPECT_EQ(j["name"], "dzmd_ctp");
    EXPECT_EQ(j["state"], "Running");
    EXPECT_EQ(j["pid"], 12345);
    EXPECT_EQ(j["display_name"], "CTP行情");
    EXPECT_EQ(j["message"], "ok");
    EXPECT_EQ(j["event"], "StartSucceeded");
    EXPECT_EQ(j["restart_pending"], true);
}

TEST(ProcessTest, ProcessStatusOmitsEmptyAndNullopt) {
    // 空串省略（契约 process"缺省为空串"）；event 缺失 = 自发状态变化
    ProcessStatus st{.name = "dzmd_ctp", .state = ChildState::Stopped, .pid = 0};
    nlohmann::json j = st;
    EXPECT_FALSE(j.contains("display_name"));
    EXPECT_FALSE(j.contains("message"));
    EXPECT_FALSE(j.contains("event"));
    EXPECT_FALSE(j.contains("restart_pending"));
}

TEST(ProcessTest, ProcessStatusDefaultsOnMissing) {
    nlohmann::json j = {{"name", "dzmd_ctp"}, {"state", "Crashed"}, {"pid", 9}};
    auto st = j.get<ProcessStatus>();
    EXPECT_EQ(st.display_name, "");
    EXPECT_EQ(st.message, "");
    EXPECT_FALSE(st.event.has_value());
    EXPECT_FALSE(st.restart_pending);
}

TEST(ProcessTest, ProcessStatusNullEventMeansSpontaneous) {
    nlohmann::json j = {{"name", "dzmd_ctp"}, {"state", "Stopped"}, {"pid", 0}, {"event", nullptr}};
    EXPECT_FALSE(j.get<ProcessStatus>().event.has_value());
}

TEST(ProcessTest, ProcessStatusRoundTrip) {
    ProcessStatus st{.name = "dzmd_ctp", .state = ChildState::Crashed, .pid = 999};
    st.event = ProcessEvent::StartFailed;
    st.restart_pending = true;
    auto loaded = nlohmann::json(st).get<ProcessStatus>();
    EXPECT_EQ(loaded.name, "dzmd_ctp");
    EXPECT_EQ(loaded.state, ChildState::Crashed);
    EXPECT_EQ(loaded.pid, 999);
    EXPECT_EQ(loaded.event.value(), ProcessEvent::StartFailed);
    EXPECT_TRUE(loaded.restart_pending);
}

// --- SetProcessConfigReq（契约 process，payload 命名见设计文档）---

TEST(ProcessTest, SetProcessConfigReqSerializes) {
    SetProcessConfigReq req{.target = "dzmd_ctp", .config = {{"display_name", "CTP行情源"}}};
    nlohmann::json j = req;
    EXPECT_EQ(j["target"], "dzmd_ctp");
    EXPECT_EQ(j["config"]["display_name"], "CTP行情源");
}

TEST(ProcessTest, SetProcessConfigReqRejectsNullConfig) {
    EXPECT_THROW(
        (nlohmann::json{{"target", "dzmd_ctp"}, {"config", nullptr}}).get<SetProcessConfigReq>(),
        std::runtime_error);
}

// --- 校验：增量角色 validate_process_config_patch（契约 process）---

TEST(ProcessTest, ValidatePatchAcceptsLegalPatches) {
    // 合法：空 {}（无操作）；env 内部 null（删除 key）；display_name 空串（清空）
    EXPECT_FALSE(validate_process_config_patch(nlohmann::json::object()).has_value());
    EXPECT_FALSE(
        validate_process_config_patch(nlohmann::json{{"env", {{"OLD_VAR", nullptr}}}}).has_value());
    EXPECT_FALSE(validate_process_config_patch(nlohmann::json{{"display_name", ""}}).has_value());
    EXPECT_FALSE(validate_process_config_patch(nlohmann::json{{"args", nlohmann::json::array()}})
                     .has_value());
    EXPECT_FALSE(
        validate_process_config_patch(
            nlohmann::json{
                {"restart", {{"enabled", true}, {"max_attempts", 3}, {"backoff_sec", 10}}}})
            .has_value());
    EXPECT_FALSE(validate_process_config_patch(nlohmann::json{{"unknown_field", 42}})
                     .has_value());  // 未知字段忽略
}

TEST(ProcessTest, ValidatePatchRejectsNonObject) {
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json(nullptr)).has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json::array()).has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json("x")).has_value());
}

TEST(ProcessTest, ValidatePatchRejectsNullOutsideEnv) {
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"args", nullptr}}).has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"env", nullptr}}).has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"restart", nullptr}}).has_value());
    EXPECT_TRUE(
        validate_process_config_patch(nlohmann::json{{"display_name", nullptr}}).has_value());
}

TEST(ProcessTest, ValidatePatchRejectsBadTypes) {
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"args", "not-array"}}).has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"args", {1, 2}}}).has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"env", "not-object"}}).has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"env", {{"K", 1}}}}).has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"display_name", 7}}).has_value());
}

TEST(ProcessTest, ValidatePatchRejectsBadRestart) {
    // restart 三子字段必须全部出现（契约 process）
    EXPECT_TRUE(validate_process_config_patch(
                    nlohmann::json{{"restart", {{"enabled", true}, {"max_attempts", 3}}}})
                    .has_value());
    // enabled 必须为 JSON boolean（拒绝 0/1）
    EXPECT_TRUE(
        validate_process_config_patch(
            nlohmann::json{{"restart", {{"enabled", 1}, {"max_attempts", 3}, {"backoff_sec", 10}}}})
            .has_value());
    // max_attempts/backoff_sec 必须 >= 0 的整数
    EXPECT_TRUE(
        validate_process_config_patch(
            nlohmann::json{
                {"restart", {{"enabled", true}, {"max_attempts", -1}, {"backoff_sec", 10}}}})
            .has_value());
    EXPECT_TRUE(
        validate_process_config_patch(
            nlohmann::json{
                {"restart", {{"enabled", true}, {"max_attempts", 3}, {"backoff_sec", "10"}}}})
            .has_value());
    // 超出 int64 范围的 unsigned 拒绝（避免 get<int64_t>() 抛异常而非返回错误消息）
    EXPECT_TRUE(
        validate_process_config_patch(nlohmann::json{{"restart",
                                                      {{"enabled", true},
                                                       {"max_attempts", 18446744073709551615ULL},
                                                       {"backoff_sec", 1}}}})
            .has_value());
    // 整数值 double 可接受（02-shm 惯例）
    EXPECT_FALSE(
        validate_process_config_patch(
            nlohmann::json{
                {"restart", {{"enabled", true}, {"max_attempts", 3.0}, {"backoff_sec", 10.0}}}})
            .has_value());
    // 超出 int32 范围拒绝（契约字段类型为 int, 避免 get_to(int) 静默回绕）
    EXPECT_TRUE(validate_process_config_patch(
                    nlohmann::json{
                        {"restart",
                         {{"enabled", true}, {"max_attempts", 3000000000LL}, {"backoff_sec", 1}}}})
                    .has_value());
}

TEST(ProcessTest, ValidatePatchRejectsNonIntegerValues) {
    // 非整 double (3.5) 拒绝
    EXPECT_TRUE(
        validate_process_config_patch(
            nlohmann::json{
                {"restart", {{"enabled", true}, {"max_attempts", 3.5}, {"backoff_sec", 10}}}})
            .has_value());
    // NaN 拒绝（isfinite 检查）
    EXPECT_TRUE(validate_process_config_patch(
                    nlohmann::json{{"restart",
                                    {{"enabled", true},
                                     {"max_attempts", std::numeric_limits<double>::quiet_NaN()},
                                     {"backoff_sec", 10}}}})
                    .has_value());
    // 2^63（double 表示）拒绝（>= 2^63 上界）
    EXPECT_TRUE(
        validate_process_config_patch(nlohmann::json{{"restart",
                                                      {{"enabled", true},
                                                       {"max_attempts", 9.2233720368547758e18},
                                                       {"backoff_sec", 10}}}})
            .has_value());
}

TEST(ProcessTest, ValidatePatchRejectsNonObjectRestart) {
    // restart 必须为 object（数组/字符串/数字均拒绝）
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"restart", nlohmann::json::array()}})
                    .has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"restart", "x"}}).has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"restart", 3}}).has_value());
}

// --- 校验：全量角色 validate_process_config_full（契约 process）---

TEST(ProcessTest, ValidateFullAcceptsLegalConfig) {
    nlohmann::json cfg = {
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    EXPECT_FALSE(validate_process_config_full(cfg).has_value());
    cfg["display_name"] = "CTP行情源";  // display_name 可选
    EXPECT_FALSE(validate_process_config_full(cfg).has_value());
}

TEST(ProcessTest, ValidateFullRequiresArgsEnvRestart) {
    nlohmann::json cfg = {
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());  // 缺 args
    cfg["args"] = nlohmann::json::array();
    cfg.erase("env");
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());  // 缺 env
    cfg["env"] = nlohmann::json::object();
    cfg.erase("restart");
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());  // 缺 restart
}

TEST(ProcessTest, ValidateFullRejectsBadValues) {
    nlohmann::json cfg = {
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    cfg["restart"]["max_attempts"] = -2;  // 范围越界（复用 patch 规则）
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    // env 内部 value 必须为 string（null 仅增量删除语义, 全量角色拒绝）
    nlohmann::json cfg2 = {
        {"args", nlohmann::json::array()},
        {"env", {{"K", nullptr}}},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    EXPECT_TRUE(validate_process_config_full(cfg2).has_value());
}

TEST(ProcessTest, FromJsonRequiresRequiredFields) {
    // ProcessControlReq: action/target 必填（契约 process）
    EXPECT_THROW((nlohmann::json{{"target", "dzmd_ctp"}}).get<ProcessControlReq>(),
                 nlohmann::json::exception);
    EXPECT_THROW((nlohmann::json{{"action", "Start"}}).get<ProcessControlReq>(),
                 nlohmann::json::exception);
    // ProcessStatus: name/state/pid 必填（契约 process）
    EXPECT_THROW((nlohmann::json{{"state", "Running"}, {"pid", 1}}).get<ProcessStatus>(),
                 nlohmann::json::exception);  // 缺 name
    EXPECT_THROW((nlohmann::json{{"name", "dzmd_ctp"}, {"pid", 1}}).get<ProcessStatus>(),
                 nlohmann::json::exception);  // 缺 state
    EXPECT_THROW((nlohmann::json{{"name", "dzmd_ctp"}, {"state", "Running"}}).get<ProcessStatus>(),
                 nlohmann::json::exception);  // 缺 pid
    // SetProcessConfigReq: target 必填（契约 process；config 缺失已在
    // SetProcessConfigReqRejectsNullConfig 覆盖 null, 此处覆盖缺失与 target 缺失）
    EXPECT_THROW((nlohmann::json{{"config", nlohmann::json::object()}}).get<SetProcessConfigReq>(),
                 nlohmann::json::exception);
}

TEST(ProcessTest, ValidateFullRejectsNonObject) {
    // full 输入必须为 object（null/数组/字符串均拒绝）
    EXPECT_TRUE(validate_process_config_full(nlohmann::json(nullptr)).has_value());
    EXPECT_TRUE(validate_process_config_full(nlohmann::json::array()).has_value());
    EXPECT_TRUE(validate_process_config_full(nlohmann::json("x")).has_value());
}

// --- apply_process_config_patch（契约 process选择性合并）---

TEST(ProcessTest, ApplyPatchOverridesArgsAndRestart) {
    nlohmann::json current = {
        {"args", {"--name", "dzmd_ctp"}},
        {"env", {{"A", "1"}, {"B", "2"}}},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    nlohmann::json patch = {
        {"args", {"-x"}},
        {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 1}}}};
    auto merged = apply_process_config_patch(current, patch);
    EXPECT_EQ(merged["args"], nlohmann::json::array({"-x"}));  // args 整体覆盖（契约 process）
    EXPECT_EQ(merged["restart"]["enabled"], false);            // restart 整体覆盖（契约 process）
    EXPECT_EQ(merged["restart"],
              patch["restart"]);         // 原子替换：结果与 patch 完全一致（契约 process整体覆盖）
    EXPECT_EQ(merged["env"]["A"], "1");  // env 未动
    EXPECT_EQ(merged["env"]["B"], "2");
    EXPECT_EQ(current["args"],
              nlohmann::json::array({"--name", "dzmd_ctp"}));  // current 不变（纯函数）
}

TEST(ProcessTest, ApplyPatchMergesEnvAndDeletesWithNull) {
    nlohmann::json current = {
        {"args", nlohmann::json::array()},
        {"env", {{"A", "1"}, {"B", "2"}}},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    nlohmann::json patch = {{"env", {{"B", nullptr}, {"C", "3"}}}};
    auto merged = apply_process_config_patch(current, patch);
    EXPECT_EQ(merged["env"]["A"], "1");         // 保留（契约 process递归合并）
    EXPECT_FALSE(merged["env"].contains("B"));  // null 删除该 key
    EXPECT_EQ(merged["env"]["C"], "3");         // 新增
}

TEST(ProcessTest, ApplyPatchDisplayNameSemantics) {
    nlohmann::json current = {
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    auto m1 = apply_process_config_patch(current, nlohmann::json{{"display_name", "CTP行情"}});
    EXPECT_EQ(m1["display_name"], "CTP行情");  // 覆盖（契约 process）
    auto m2 = apply_process_config_patch(m1, nlohmann::json{{"display_name", ""}});
    EXPECT_FALSE(m2.contains("display_name"));  // 空串 = 清空（合并结果移除该字段）
}

TEST(ProcessTest, ApplyPatchEmptyAndUnknownFields) {
    nlohmann::json current = {
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    EXPECT_EQ(apply_process_config_patch(current, nlohmann::json::object()),
              current);  // 空 {} 无操作
    auto m = apply_process_config_patch(current, nlohmann::json{{"unknown_field", 42}});
    EXPECT_FALSE(m.contains("unknown_field"));  // 未知字段忽略
}

// --- 策略条目字段（#1005，契约 process ProcessConfig / 参数可改性）---

namespace {

nlohmann::json make_strategy_full_config() {
    return nlohmann::json{
        {"category", "strategy"},
        {"exe", "/opt/strategies/alpha"},
        {"kind", "native"},
        {"work_dir", "/opt/strategies"},
        {"md_source", "dzmd_ctp"},
        {"enabled", false},
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}};
}

nlohmann::json make_python_strategy_full_config() {
    auto cfg = make_strategy_full_config();
    cfg["exe"] = "/opt/strategies/alpha.py";
    cfg["kind"] = "python";
    return cfg;
}

}  // namespace

TEST(ProcessTest, ProcessConfigStrategyFieldsSerializeAndRoundTrip) {
    ProcessConfig c;
    c.args = {"--x"};
    c.env = {{"K", "V"}};
    c.restart = {.enabled = false, .max_attempts = 0, .backoff_sec = 5};
    c.category = "strategy";
    c.exe = "/opt/strategies/alpha.py";
    c.kind = "python";
    c.work_dir = "/opt/strategies";
    c.md_source = "dzmd_ctp";
    c.enabled = false;
    c.python = "/usr/bin/python3";
    c.config_path = "/opt/strategies/alpha/config.json";
    c.readme_path = "/opt/strategies/alpha/README.md";
    c.logs_dir = "/opt/strategies/alpha/logs";
    const nlohmann::json j = c;
    EXPECT_EQ(j["category"], "strategy");
    EXPECT_EQ(j["exe"], "/opt/strategies/alpha.py");
    EXPECT_EQ(j["kind"], "python");
    EXPECT_EQ(j["work_dir"], "/opt/strategies");
    EXPECT_EQ(j["md_source"], "dzmd_ctp");
    ASSERT_TRUE(j.contains("enabled"));  // enabled=false 也必须输出
    EXPECT_EQ(j["enabled"], false);
    EXPECT_EQ(j["python"], "/usr/bin/python3");
    EXPECT_EQ(j["config_path"], "/opt/strategies/alpha/config.json");
    EXPECT_EQ(j["readme_path"], "/opt/strategies/alpha/README.md");
    EXPECT_EQ(j["logs_dir"], "/opt/strategies/alpha/logs");
    EXPECT_FALSE(j.contains("display_name"));

    const auto loaded = j.get<ProcessConfig>();
    EXPECT_EQ(loaded.category.value_or(""), "strategy");
    EXPECT_EQ(loaded.exe.value_or(""), "/opt/strategies/alpha.py");
    EXPECT_EQ(loaded.kind.value_or(""), "python");
    EXPECT_EQ(loaded.work_dir.value_or(""), "/opt/strategies");
    EXPECT_EQ(loaded.md_source.value_or(""), "dzmd_ctp");
    ASSERT_TRUE(loaded.enabled.has_value());
    EXPECT_FALSE(*loaded.enabled);
    EXPECT_EQ(loaded.python.value_or(""), "/usr/bin/python3");
    EXPECT_EQ(loaded.config_path.value_or(""), "/opt/strategies/alpha/config.json");
    EXPECT_EQ(loaded.readme_path.value_or(""), "/opt/strategies/alpha/README.md");
    EXPECT_EQ(loaded.logs_dir.value_or(""), "/opt/strategies/alpha/logs");
}

TEST(ProcessTest, ProcessConfigOmitsUnsetStrategyFields) {
    ProcessConfig c;
    const nlohmann::json j = c;
    for (const char* field : {"category", "exe", "kind", "work_dir", "md_source", "enabled",
                              "python", "config_path", "readme_path", "logs_dir"}) {
        EXPECT_FALSE(j.contains(field)) << field;
    }
    const auto loaded = j.get<ProcessConfig>();
    EXPECT_FALSE(loaded.category.has_value());
    EXPECT_FALSE(loaded.enabled.has_value());
}

TEST(ProcessTest, ValidatePatchAcceptsStrategyModifiableFields) {
    const auto current = make_strategy_full_config();
    EXPECT_FALSE(validate_process_config_patch(nlohmann::json::object(), current).has_value());
    EXPECT_FALSE(validate_process_config_patch(
                     nlohmann::json{{"args", {"-x"}}, {"env", {{"K", "V"}}}}, current)
                     .has_value());
    EXPECT_FALSE(validate_process_config_patch(nlohmann::json{{"md_source", "dzmd_other"}}, current)
                     .has_value());
    EXPECT_FALSE(validate_process_config_patch(nlohmann::json{{"work_dir", "/tmp/work"}}, current)
                     .has_value());
    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        EXPECT_FALSE(validate_process_config_patch(nlohmann::json{{field, "/abs/path"}}, current)
                         .has_value())
            << field;
        EXPECT_FALSE(
            validate_process_config_patch(nlohmann::json{{field, ""}}, current).has_value())
            << field;
    }
    // python 仅 kind=python 可出现（空串=清除，允许）
    const auto py_current = make_python_strategy_full_config();
    EXPECT_FALSE(
        validate_process_config_patch(nlohmann::json{{"python", "/usr/bin/python3"}}, py_current)
            .has_value());
    EXPECT_FALSE(
        validate_process_config_patch(nlohmann::json{{"python", ""}}, py_current).has_value());
}

TEST(ProcessTest, ValidatePatchRejectsStrategyImmutableFields) {
    const auto current = make_strategy_full_config();
    for (const auto& [field, value] : std::vector<std::pair<std::string, nlohmann::json>>{
             {"name", "other"},
             {"category", "strategy"},
             {"exe", "/opt/strategies/beta"},
             {"kind", "native"},
             {"enabled", true},
             {"display_name", "显示名"},
         }) {
        const auto patch = nlohmann::json{{field, value}};
        EXPECT_TRUE(validate_process_config_patch(patch, current).has_value()) << field;
    }
    // 策略条目 patch 中 null 同样拒绝
    for (const char* field : {"category", "exe", "kind", "enabled", "display_name"}) {
        EXPECT_TRUE(
            validate_process_config_patch(nlohmann::json{{field, nullptr}}, current).has_value())
            << field;
    }
}

TEST(ProcessTest, ValidatePatchNonStrategyRejectsStrategyFields) {
    nlohmann::json current = {
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    const std::vector<std::pair<std::string, nlohmann::json>> fields = {
        {"category", "strategy"},
        {"exe", "/opt/a"},
        {"kind", "native"},
        {"work_dir", "/opt"},
        {"md_source", "dzmd_ctp"},
        {"enabled", false},
        {"python", "/usr/bin/python3"},
        {"config_path", "/opt/a.json"},
        {"readme_path", "/opt/README.md"},
        {"logs_dir", "/opt/logs"},
    };
    for (const auto& [field, value] : fields) {
        const auto patch = nlohmann::json{{field, value}};
        EXPECT_TRUE(validate_process_config_patch(patch, current).has_value()) << field;
        // 单参重载（当前视作非策略）同样逐个拒绝
        EXPECT_TRUE(validate_process_config_patch(patch).has_value()) << field;
    }
    EXPECT_TRUE(
        validate_process_config_patch(nlohmann::json{{"name", "other"}}, current).has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"name", "other"}}).has_value());
}

TEST(ProcessTest, ValidatePatchStrategyRejectsBadValues) {
    const auto current = make_strategy_full_config();
    const auto py_current = make_python_strategy_full_config();
    // md_source 格式规则与 config.cpp 同口径
    for (const auto& bad :
         {nlohmann::json(7), nlohmann::json(""), nlohmann::json("a/b"), nlohmann::json("a\\b"),
          nlohmann::json("a\nb"), nlohmann::json(nullptr)}) {
        EXPECT_TRUE(
            validate_process_config_patch(nlohmann::json{{"md_source", bad}}, current).has_value());
    }
    EXPECT_TRUE(
        validate_process_config_patch(nlohmann::json{{"md_source", std::string(64, 'a')}}, current)
            .has_value());
    // work_dir 必须非空 string
    for (const auto& bad : {nlohmann::json(7), nlohmann::json(""), nlohmann::json(nullptr)}) {
        EXPECT_TRUE(
            validate_process_config_patch(nlohmann::json{{"work_dir", bad}}, current).has_value());
    }
    // python 必须 string；非 kind=python 一律拒绝（含空串）
    for (const auto& bad : {nlohmann::json(7), nlohmann::json(nullptr)}) {
        EXPECT_TRUE(
            validate_process_config_patch(nlohmann::json{{"python", bad}}, py_current).has_value());
    }
    EXPECT_TRUE(
        validate_process_config_patch(nlohmann::json{{"python", "/usr/bin/python3"}}, current)
            .has_value());
    EXPECT_TRUE(validate_process_config_patch(nlohmann::json{{"python", ""}}, current).has_value());
    // 可选路径字段必须 string（非 null）
    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        for (const auto& bad :
             {nlohmann::json(1), nlohmann::json(nullptr), nlohmann::json::array()}) {
            EXPECT_TRUE(
                validate_process_config_patch(nlohmann::json{{field, bad}}, current).has_value())
                << field;
        }
    }
}

TEST(ProcessTest, ValidateFullAcceptsLegalStrategyConfig) {
    EXPECT_FALSE(validate_process_config_full(make_strategy_full_config()).has_value());
    auto py = make_python_strategy_full_config();
    py["python"] = "/usr/bin/python3";
    py["config_path"] = "/opt/strategies/alpha/config.json";
    py["readme_path"] = "/opt/strategies/alpha/README.md";
    py["logs_dir"] = "/opt/strategies/alpha/logs";
    py["enabled"] = true;
    EXPECT_FALSE(validate_process_config_full(py).has_value());
    // 合法策略 roundtrip
    const auto loaded = py.get<ProcessConfig>();
    EXPECT_TRUE(loaded.enabled.value_or(false));
    EXPECT_EQ(loaded.exe.value_or(""), "/opt/strategies/alpha.py");
    EXPECT_EQ(loaded.python.value_or(""), "/usr/bin/python3");
}

TEST(ProcessTest, ValidateFullStrategyRequiresAllRequiredFields) {
    for (const char* field : {"category", "exe", "kind", "md_source", "work_dir", "enabled", "args",
                              "env", "restart"}) {
        auto cfg = make_strategy_full_config();
        cfg.erase(field);
        EXPECT_TRUE(validate_process_config_full(cfg).has_value()) << field;
    }
    auto cfg = make_strategy_full_config();
    cfg["display_name"] = "策略显示名";
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg = make_strategy_full_config();
    cfg["category"] = "other";
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg = make_strategy_full_config();
    cfg["category"] = nullptr;
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
}

TEST(ProcessTest, ValidateFullStrategyRejectsBadKindExeAndPython) {
    auto cfg = make_strategy_full_config();
    cfg["kind"] = "python";  // kind 与 exe 扩展名不一致
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg = make_python_strategy_full_config();
    cfg["kind"] = "native";  // kind 与 exe 扩展名不一致
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg = make_strategy_full_config();
    cfg["kind"] = "ruby";
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg["kind"] = 7;
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg = make_strategy_full_config();
    cfg["exe"] = "";
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg = make_strategy_full_config();
    cfg["work_dir"] = "";
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg = make_strategy_full_config();
    cfg["enabled"] = 1;  // 非 JSON bool
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    // python 仅 kind=python 可出现
    cfg = make_strategy_full_config();
    cfg["python"] = "/usr/bin/python3";
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg = make_python_strategy_full_config();
    cfg["python"] = "";
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg["python"] = 7;
    EXPECT_TRUE(validate_process_config_full(cfg).has_value());
    cfg = make_python_strategy_full_config();
    cfg["python"] = "/usr/bin/python3";
    EXPECT_FALSE(validate_process_config_full(cfg).has_value());
    // 可选路径字段全量角色出现时必须非空 string
    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        auto c = make_strategy_full_config();
        c[field] = "";
        EXPECT_TRUE(validate_process_config_full(c).has_value()) << field;
        c[field] = 7;
        EXPECT_TRUE(validate_process_config_full(c).has_value()) << field;
        c[field] = "/abs/path";
        EXPECT_FALSE(validate_process_config_full(c).has_value()) << field;
    }
}

TEST(ProcessTest, ValidateFullNonStrategyRejectsStrategyFields) {
    nlohmann::json base = {
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    for (const auto& field : strategy_only_fields()) {
        auto cfg = base;
        cfg[field] = (field == "enabled") ? nlohmann::json(false) : nlohmann::json("x");
        if (field == "category") {
            cfg[field] = "strategy";  // category=strategy 触发策略必填校验
        }
        EXPECT_TRUE(validate_process_config_full(cfg).has_value()) << field;
    }
    // display_name 可选 string，null/非 string 拒绝
    auto with_display = base;
    with_display["display_name"] = "网关";
    EXPECT_FALSE(validate_process_config_full(with_display).has_value());
    with_display["display_name"] = 7;
    EXPECT_TRUE(validate_process_config_full(with_display).has_value());
}

TEST(ProcessTest, ApplyPatchStrategyMergesFields) {
    auto current = make_python_strategy_full_config();
    current["python"] = "/usr/bin/python3";
    current["config_path"] = "/opt/strategies/alpha/config.json";
    current["readme_path"] = "/opt/strategies/alpha/README.md";
    current["logs_dir"] = "/opt/strategies/alpha/logs";
    const auto patch = nlohmann::json{
        {"args", {"--x"}},
        {"env", {{"A", "1"}}},
        {"restart", {{"enabled", true}, {"max_attempts", 2}, {"backoff_sec", 1}}},
        {"md_source", "dzmd_other"},
        {"work_dir", "/opt/other"},
    };
    auto merged = apply_process_config_patch(current, patch);
    EXPECT_EQ(merged["args"], nlohmann::json::array({"--x"}));
    EXPECT_EQ(merged["env"]["A"], "1");
    EXPECT_EQ(merged["restart"]["max_attempts"], 2);
    EXPECT_EQ(merged["md_source"], "dzmd_other");
    EXPECT_EQ(merged["work_dir"], "/opt/other");
    EXPECT_EQ(merged["python"], "/usr/bin/python3");  // 未出现保留
    EXPECT_EQ(merged["category"], "strategy");
    EXPECT_EQ(merged["exe"], "/opt/strategies/alpha.py");
    EXPECT_EQ(merged["kind"], "python");
    EXPECT_EQ(merged["enabled"], false);
    // 空串 = 清除可选字段
    const auto cleared = apply_process_config_patch(
        merged,
        nlohmann::json{{"python", ""}, {"config_path", ""}, {"readme_path", ""}, {"logs_dir", ""}});
    EXPECT_FALSE(cleared.contains("python"));
    EXPECT_FALSE(cleared.contains("config_path"));
    EXPECT_FALSE(cleared.contains("readme_path"));
    EXPECT_FALSE(cleared.contains("logs_dir"));
    // 策略条目防御：即使 patch 含 display_name 也不写入 merged
    auto defensive = apply_process_config_patch(make_strategy_full_config(),
                                                nlohmann::json{{"display_name", "x"}});
    EXPECT_FALSE(defensive.contains("display_name"));
    auto dirty = make_strategy_full_config();
    dirty["display_name"] = "旧名";
    EXPECT_FALSE(
        apply_process_config_patch(dirty, nlohmann::json::object()).contains("display_name"));
    // current 不变（纯函数）
    EXPECT_EQ(current["md_source"], "dzmd_ctp");
    EXPECT_EQ(current["work_dir"], "/opt/strategies");
}

}  // namespace dztrader::test
