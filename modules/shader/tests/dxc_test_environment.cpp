#include "dxc_test_environment.h"

#include <cstdlib>
#include <string_view>

namespace radray::shader::test {

bool IsDxcRuntimeExpected() noexcept {
    const char* value = std::getenv("RADRAY_TEST_NO_DXC");
    return !value || std::string_view{value} != "1";
}

}  // namespace radray::shader::test
