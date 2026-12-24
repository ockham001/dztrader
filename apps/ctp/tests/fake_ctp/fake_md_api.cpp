#include "fake_md_api.h"

#include <type_traits>
#include <utility>
#include <vector>

namespace dztrader::ctp::test {
namespace {

/// 收集 CTP 数组形参中的合约列表（空指针/非正计数按空列表处理）。
std::vector<std::string> collect_instruments(char* ppInstrumentID[], int nCount) {
    std::vector<std::string> instruments;
    if (ppInstrumentID == nullptr || nCount <= 0) {
        return instruments;
    }
    instruments.reserve(static_cast<std::size_t>(nCount));
    for (int i = 0; i < nCount; ++i) {
        if (ppInstrumentID[i] != nullptr) {
            instruments.emplace_back(ppInstrumentID[i]);
        }
    }
    return instruments;
}

}  // namespace

// 假类必须实现厂商头的全部纯虚方法；厂商头新增方法而未重生成 stub 时，这里先于
// 测试实例化报错（ADR 0085：新增纯虚方法 -> 假类编译失败）。
static_assert(!std::is_abstract_v<FakeMdApi>,
              "fake_md_api must implement every CThostFtdcMdApi pure virtual method; "
              "regenerate fake_md_api_stubs.* with scripts/gen_fake_ctp_stubs.py");

FakeMdApi::FakeMdApi(FakeMdBackend& backend)
    : backend_(backend) {}

void FakeMdApi::Release() {
    // 注意：`delete this` 之后不能再经 `this` 访问成员；先持后端引用加锁写完标志，出作用域
    // 解锁后再自我销毁。
    FakeMdBackend& backend = backend_;
    {
        auto guard = backend.lock();
        backend.released = true;
    }
    delete this;
}

void FakeMdApi::Init() {
    auto guard = backend_.lock();
    backend_.init_called = true;
}

void FakeMdApi::RegisterFront(char* pszFrontAddress) {
    auto guard = backend_.lock();
    if (pszFrontAddress != nullptr) {
        backend_.registered_fronts.emplace_back(pszFrontAddress);
    }
}

void FakeMdApi::RegisterSpi(CThostFtdcMdSpi* pSpi) {
    auto guard = backend_.lock();
    backend_.registered_spi = pSpi;
}

int FakeMdApi::SubscribeMarketData(char* ppInstrumentID[], int nCount) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeMdRequestKind::kSubscribeMarketData);
    auto instruments = collect_instruments(ppInstrumentID, nCount);
    backend_.subscribe_requests.push_back(FakeMdSubscribeRequest{instruments, backend_.now_ms()});
    if (ret == 0) {
        backend_.on_request(FakeMdRequestKind::kSubscribeMarketData, 0, instruments);
    }
    return ret;
}

int FakeMdApi::UnSubscribeMarketData(char* ppInstrumentID[], int nCount) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeMdRequestKind::kUnSubscribeMarketData);
    auto instruments = collect_instruments(ppInstrumentID, nCount);
    backend_.unsubscribe_requests.push_back(
        FakeMdUnSubscribeRequest{instruments, backend_.now_ms()});
    if (ret == 0) {
        backend_.on_request(FakeMdRequestKind::kUnSubscribeMarketData, 0, instruments);
    }
    return ret;
}

int FakeMdApi::ReqUserLogin(CThostFtdcReqUserLoginField* pReqUserLoginField, int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeMdRequestKind::kUserLogin);
    if (pReqUserLoginField != nullptr) {
        backend_.user_login_requests.push_back(
            FakeMdUserLoginRequest{*pReqUserLoginField, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeMdRequestKind::kUserLogin, nRequestID, {});
        }
    }
    return ret;
}

}  // namespace dztrader::ctp::test

namespace {

/// 链接期 `GetApiVersion()` 的版本串存储（函数内静态，避免静态初始化顺序问题）。
std::string& factory_api_version_storage() {
    static std::string version = "6.7.13";
    return version;
}

}  // namespace

dztrader::ctp::test::FakeMdBackend& dztrader::ctp::test::factory_backend() {
    static FakeMdBackend backend;
    return backend;
}

void dztrader::ctp::test::set_factory_api_version(std::string version) {
    factory_api_version_storage() = std::move(version);
}

void dztrader::ctp::test::reset_factory_api_version() { factory_api_version_storage() = "6.7.13"; }

CThostFtdcMdApi* CThostFtdcMdApi::CreateFtdcMdApi(const char*, const bool, const bool, bool) {
    return new dztrader::ctp::test::FakeMdApi(dztrader::ctp::test::factory_backend());
}

const char* CThostFtdcMdApi::GetApiVersion() { return factory_api_version_storage().c_str(); }
