#pragma once

#include <cstdint>

namespace radray::shader::ipc {
enum Operation : uint32_t { QueryAbi = 1,
                            DiscoverContract,
                            CompileVariant,
                            ImportSpirv };
constexpr uint32_t MaxFrameBytes = 256u * 1024u * 1024u;
struct FrameHeader {
    uint32_t Operation;
    uint32_t ByteSize;
};
static_assert(sizeof(FrameHeader) == 8);
}  // namespace radray::shader::ipc
