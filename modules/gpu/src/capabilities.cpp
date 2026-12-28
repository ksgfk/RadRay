#include <radray/gpu/capabilities.h>

#include <functional>

namespace radray::gpu {

CapabilityTable::CapabilityTable() noexcept = default;
CapabilityTable::~CapabilityTable() noexcept = default;
CapabilityTable::CapabilityTable(const CapabilityTable&) = default;
CapabilityTable& CapabilityTable::operator=(const CapabilityTable&) = default;
CapabilityTable::CapabilityTable(CapabilityTable&&) noexcept = default;
CapabilityTable& CapabilityTable::operator=(CapabilityTable&&) noexcept = default;

size_t CapabilityTable::TransparentHash::operator()(std::string_view value) const noexcept {
    return std::hash<std::string_view>{}(value);
}

void CapabilityTable::Set(std::string_view name, CapabilityValue value) {
    if (const auto it = _entries.find(name); it != _entries.end()) {
        it->second = value;
        return;
    }
    _entries.emplace(string{name}, value);
}

CapabilityValue CapabilityTable::Query(std::string_view name) const noexcept {
    if (const auto it = _entries.find(name); it != _entries.end()) {
        return it->second;
    }
    return {};
}

}  // namespace radray::gpu
