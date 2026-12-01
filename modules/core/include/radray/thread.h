#pragma once

#include <string_view>

namespace radray {
void SetCurrentThreadName(std::string_view name) noexcept;
}  // namespace radray
