#include "nvapi_loader.h"

#include <bit>
#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/win32_headers.h>  // IWYU pragma: keep
#include <libloaderapi.h>
#include <minwindef.h>
#include <nvapi.h>
#include <nvapi_lite_common.h>

namespace radray::gpu::nvapi {
NvapiLoader::NvapiLoader(HMODULE module, QueryInterface query, Unload unload) noexcept
    : _module(module), _query(query), _unload(unload) {}

Nullable<unique_ptr<NvapiLoader>> NvapiLoader::Create() noexcept {
    const auto module = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return nullptr;
    const auto query = std::bit_cast<QueryInterface>(GetProcAddress(module, "nvapi_QueryInterface"));
    // Interface IDs published in the pinned SDK's nvapi_interface.h.
    const auto initialize = query ? std::bit_cast<decltype(&NvAPI_Initialize)>(query(0x0150e828)) : nullptr;
    const auto unload = query ? std::bit_cast<Unload>(query(0xd22bdd7e)) : nullptr;
    if (!initialize || !unload || initialize() != NVAPI_OK) {
        FreeLibrary(module);
        return nullptr;
    }
    return unique_ptr<NvapiLoader>{new NvapiLoader(module, query, unload)};
}

NvapiLoader::~NvapiLoader() noexcept {
    _unload();
    FreeLibrary(_module);
}
}  // namespace radray::gpu::nvapi
