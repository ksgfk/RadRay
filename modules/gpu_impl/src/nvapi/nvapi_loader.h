#pragma once

#include <bit>
#include <cstdint>
#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/platform/win32_headers.h>

namespace radray::gpu::nvapi {

class NvapiLoader final {
public:
    static Nullable<unique_ptr<NvapiLoader>> Create() noexcept;
    ~NvapiLoader() noexcept;
    NvapiLoader(const NvapiLoader&) = delete;
    NvapiLoader& operator=(const NvapiLoader&) = delete;

    template <class Fn>
    Fn Get(uint32_t id) const noexcept { return std::bit_cast<Fn>(_query(id)); }

private:
    using QueryInterface = void*(__cdecl*)(uint32_t);
    using Unload = int(__cdecl*)();
    NvapiLoader(HMODULE module, QueryInterface query, Unload unload) noexcept;
    HMODULE _module;
    QueryInterface _query;
    Unload _unload;
};
}  // namespace radray::gpu::nvapi
