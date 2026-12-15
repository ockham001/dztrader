#include "fake_ctp_backend.h"

namespace dztrader::ctp::test {

void FakeCtpBackend::reset() {
    cancel_requests.clear();
    cancel_return_code = 0;
    order_insert_requests.clear();
    order_insert_return_code = 0;
    order_insert_return_codes.clear();
    instrument_query_requests.clear();
    instrument_query_return_code = 0;
    position_query_requests.clear();
    position_query_return_code = 0;
    authenticate_requests.clear();
    authenticate_return_code = 0;
    user_login_requests.clear();
    login_return_code = 0;
    settlement_confirm_requests.clear();
    settlement_confirm_return_code = 0;
    settlement_info_query_requests.clear();
    settlement_info_query_return_code = 0;
    settlement_info_query_throw = false;
    trading_account_query_requests.clear();
    trading_account_query_return_code = 0;
    init_called = false;
    released = false;
    registered_spi = nullptr;
    registered_fronts.clear();
}

}  // namespace dztrader::ctp::test
