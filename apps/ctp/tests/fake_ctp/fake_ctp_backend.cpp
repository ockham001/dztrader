#include "fake_ctp_backend.h"

namespace dztrader::ctp::test {

void FakeCtpBackend::reset() {
    cancel_requests.clear();
    cancel_return_code = 0;
    init_called = false;
    released = false;
    registered_spi = nullptr;
    registered_fronts.clear();
}

}  // namespace dztrader::ctp::test
