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
    init_called = false;
    released = false;
    registered_spi = nullptr;
    registered_fronts.clear();
}

}  // namespace dztrader::ctp::test
