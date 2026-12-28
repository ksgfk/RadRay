#include "gpu_test_fixture.h"
#include <radray/gpu/capabilities.h>
#include <radray/gpu_impl/factory.h>
#if defined(RADRAY_ENABLE_VULKAN)
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/rhi_validation.h>
#endif

#include <radray/logger.h>
#include <radray/platform.h>
#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/win32_headers.h>
#endif
#if defined(RADRAY_ENABLE_D3D12)
#include <wrl.h>
#include <directx/d3d12.h>
#endif

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <ostream>

#include <radray/file.h>

namespace radray::gpu {

void PrintTo(GpuBackend backend, std::ostream* out) { *out << format_as(backend); }
void PrintTo(NativeSurfaceType type, std::ostream* out) { *out << format_as(type); }

}  // namespace radray::gpu

namespace radray::gpu::test {
namespace {

std::string_view EnvironmentValue(const char* name) noexcept {
    const char* value = std::getenv(name);
    return value ? std::string_view{value} : std::string_view{};
}

bool IsGpuValidationRequested() noexcept {
    return EnvironmentValue("RADRAY_TEST_GPU_VALIDATION") == "1";
}

// False when the variable is set but is not an unsigned integer.
bool ReadAdapterIndex(const char* variable, std::optional<uint32_t>& index) noexcept {
    const std::string_view text = EnvironmentValue(variable);
    if (text.empty()) return true;
    uint32_t value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) return false;
    index = value;
    return true;
}

void SkipTest(std::string_view reason) {
    GTEST_SKIP() << reason;
}

void FailTest(std::string_view reason) {
    GTEST_FAIL() << reason;
}

}  // namespace

bool IsInactiveTestDesktop() noexcept {
#ifdef RADRAY_PLATFORM_WINDOWS
    BOOL input{};
    return GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_IO, &input, sizeof(input), nullptr) && !input;
#else
    return false;
#endif
}

bool IsBackendRequired(GpuBackend backend) noexcept {
    const std::string_view expected = backend == GpuBackend::D3D12 ? "d3d12" : "vulkan";
    std::string_view list = EnvironmentValue("RADRAY_TEST_REQUIRED_BACKENDS");
    while (!list.empty()) {
        const size_t comma = list.find(',');
        std::string_view token = list.substr(0, comma);
        while (!token.empty() && token.front() == ' ') token.remove_prefix(1);
        while (!token.empty() && token.back() == ' ') token.remove_suffix(1);
        const bool matches = std::ranges::equal(token, expected, [](char a, char b) {
            return (a >= 'A' && a <= 'Z' ? static_cast<char>(a - 'A' + 'a') : a) == b;
        });
        if (matches) return true;
        if (comma == std::string_view::npos) break;
        list.remove_prefix(comma + 1);
    }
    return false;
}

const char* BackendParamName(const testing::TestParamInfo<GpuBackend>& info) {
    return info.param == GpuBackend::D3D12 ? "D3D12" : "Vulkan";
}

void GpuTest::TearDown() {
    for (const auto& device : _devices) {
        if (device->IsValid()) DirectQueue(*device).Wait();
    }
    _devices.clear();
#if defined(RADRAY_ENABLE_D3D12)
    // The layer is process-wide. Keep it active until the test's devices retire,
    // then release it before another backend creates its own presentation queues.
    if (_dxgiFactory) {
        Microsoft::WRL::ComPtr<ID3D12Debug4> debug;
        if (SUCCEEDED(::D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->DisableDebugLayer();
    }
#endif
    _dxgiFactory.reset();
    _dxgiContext.reset();
    if (_vulkanInstance) {
        ShutdownVulkanEnv();
        _vulkanInstance = nullptr;
    }
    EXPECT_EQ(_nativeErrors.load(), 0u) << "native validation reported errors; see the log above";
    EXPECT_EQ(_rhiErrors.load(), 0u) << "RHI validation reported diagnostics the test did not expect";
}

Nullable<Device*> GpuTest::OpenDevice(GpuBackend backend, uint32_t directQueueCount, bool enableRhiValidation,
                                      [[maybe_unused]] uint32_t d3d12CopyQueueCount) {
    string reason;
    OpenStatus status = OpenStatus::Unavailable;
    if (backend == GpuBackend::D3D12) {
#if defined(RADRAY_ENABLE_D3D12)
        status = CreateD3D12Device(reason, directQueueCount, enableRhiValidation, d3d12CopyQueueCount);
#else
        reason = "D3D12 backend is not built";
#endif
    } else {
#if defined(RADRAY_ENABLE_VULKAN)
        status = CreateVulkanDevice(reason, directQueueCount, enableRhiValidation);
#else
        reason = "Vulkan backend is not built";
#endif
    }
    if (status == OpenStatus::Opened) return _devices.back().get();
    if (status == OpenStatus::UnsupportedTopology || (status == OpenStatus::Unavailable && !IsBackendRequired(backend)))
        SkipTest(reason);
    else
        FailTest(reason);
    return nullptr;
}

GpuTest::OpenStatus GpuTest::CreateD3D12Device(string& reason, [[maybe_unused]] uint32_t directQueueCount, [[maybe_unused]] bool enableRhiValidation, [[maybe_unused]] uint32_t copyQueueCount) {
#if defined(RADRAY_ENABLE_D3D12)
    if (!_dxgiFactory) {
        auto context = CreateDXGIDiagnosticContext();
        if (!context) {
            reason = "DXGI diagnostic context creation failed";
            return OpenStatus::Failed;
        }
        _dxgiContext = context.Release();
        auto factory = CreateDXGIFactory({.IsEnableDebugLayer = true,
                                            .IsEnableGpuBasedValid = IsGpuValidationRequested(),
                                            .LogCallback = OnNativeMessage,
                                            .LogUserData = this,
                                            .DiagnosticContext = _dxgiContext});
        if (!factory || !factory->IsValidationEnabled()) {
            reason = "DXGI factory with the D3D12 debug layer is unavailable";
            return OpenStatus::Unavailable;
        }
        _dxgiFactory = factory.Release();
    }
    std::optional<uint32_t> adapter;
    if (!ReadAdapterIndex("RADRAY_TEST_D3D12_ADAPTER_INDEX", adapter)) {
        reason = "RADRAY_TEST_D3D12_ADAPTER_INDEX must be an unsigned integer";
        return OpenStatus::Failed;
    }
    const auto adapters = _dxgiFactory->GetAdapters();
    if (adapter && std::ranges::none_of(adapters, [&](const auto& info) { return info.Index == *adapter; })) {
        reason = radray::format("D3D12 adapter {} does not exist", *adapter);
        return OpenStatus::Failed;
    }
    if (!adapter) adapter = _dxgiFactory->SelectHighPerformanceAdapter();
    if (!adapter) {
        reason = "no D3D12 adapter is available";
        return OpenStatus::Unavailable;
    }
    const D3D12DeviceDescriptor desc{.Factory = _dxgiFactory.get(), .AdapterIndex = adapter, .QueueCounts = {directQueueCount, 0, copyQueueCount}};
    return AddDevice(CreateDevice(desc, {.IsEnabled = enableRhiValidation, .LogCallback = OnRhiMessage, .LogUserData = this}), reason);
#else
    reason = "D3D12 backend is not built";
    return OpenStatus::Unavailable;
#endif
}

GpuTest::OpenStatus GpuTest::CreateVulkanDevice(string& reason, [[maybe_unused]] uint32_t directQueueCount, [[maybe_unused]] bool enableRhiValidation) {
#if defined(RADRAY_ENABLE_VULKAN)
    if (!_vulkanInstance) {
        _vulkanInstance = InitVulkanEnv({.AppName = "radray_render_test",
                                                   .EngineName = "radray",
                                                   .IsEnableDebugLayer = true,
                                                   .IsEnableGpuBasedValid = IsGpuValidationRequested(),
                                                   .IsEnableSynchronizationValidation = true,
                                                   .LogCallback = OnNativeMessage,
                                                   .LogUserData = this});
        if (!_vulkanInstance) {
            reason = "Vulkan 1.2 instance with validation is unavailable";
            return OpenStatus::Unavailable;
        }
        if (!_vulkanInstance->IsValidationEnabled()) {
            reason = "Vulkan validation layer is unavailable";
            return OpenStatus::Unavailable;
        }
    }
    std::optional<uint32_t> adapter;
    if (!ReadAdapterIndex("RADRAY_TEST_VULKAN_ADAPTER_INDEX", adapter)) {
        reason = "RADRAY_TEST_VULKAN_ADAPTER_INDEX must be an unsigned integer";
        return OpenStatus::Failed;
    }
    const auto adapters = _vulkanInstance->GetPhysicalDevices();
    if (adapter && std::ranges::none_of(adapters, [&](const auto& info) { return info.Index == *adapter; })) {
        reason = radray::format("Vulkan physical device {} does not exist", *adapter);
        return OpenStatus::Failed;
    }
    if (!adapter) adapter = _vulkanInstance->SelectHighPerformancePhysicalDevice();
    if (!adapter) {
        reason = "no Vulkan physical device is available";
        return OpenStatus::Unavailable;
    }
    if (directQueueCount > 1) {
        auto* instance = static_cast<vulkan::InstanceVulkanImpl*>(_vulkanInstance.Get());
        vector<VkPhysicalDevice> devices;
        if (vulkan::EnumerateVectorFromVkFunc(devices, vkEnumeratePhysicalDevices, instance->Instance) != VK_SUCCESS || *adapter >= devices.size()) {
            reason = "cannot enumerate physical devices for the queue topology";
            return OpenStatus::Failed;
        }
        vector<VkQueueFamilyProperties> families;
        vulkan::EnumerateVectorFromVkFunc(families, vkGetPhysicalDeviceQueueFamilyProperties, devices[*adapter]);
        vector<uint32_t> used(families.size());
        if (vulkan::AllocateQueueIndicesVulkan(QueueType::Direct, directQueueCount, families, used).size() != directQueueCount) {
            reason = "adapter has fewer independent Direct queues than the test needs";
            return OpenStatus::UnsupportedTopology;
        }
    }
    const VulkanCommandQueueDescriptor queues[]{{QueueType::Direct, directQueueCount}};
    const VulkanDeviceDescriptor desc{.PhysicalDeviceIndex = adapter, .Queues = queues};
    if (DisableSeparateDepthStencilLayouts) {
        auto features = vulkan::GetRhiFeatureRequestsVulkan();
        features.SeparateDepthStencilLayouts = vulkan::FeatureRequirementVulkan::Disabled;
        auto native = vulkan::CreateDeviceVulkan(desc, features);
        if (!native) return OpenStatus::Failed;
        return AddDevice(detail::CreateValidationDevice(native.Release(), {.IsEnabled = true, .LogCallback = OnRhiMessage, .LogUserData = this}), reason);
    }
    return AddDevice(CreateDevice(desc, {.IsEnabled = enableRhiValidation, .LogCallback = OnRhiMessage, .LogUserData = this}), reason);
#else
    reason = "Vulkan backend is not built";
    return OpenStatus::Unavailable;
#endif
}

GpuTest::OpenStatus GpuTest::AddDevice(Nullable<shared_ptr<Device>> device, string& reason) {
    if (!device) {
        reason = "device creation failed on an available adapter";
        return OpenStatus::Failed;
    }
    if (!device->GetCommandQueue(QueueType::Direct, 0)) {
        reason = "device has no direct queue";
        return OpenStatus::Failed;
    }
    _devices.push_back(device.Release());
    return OpenStatus::Opened;
}

void GpuTest::OnNativeMessage(LogLevel level, std::string_view message, void* userData) {
    if (level != LogLevel::Err && level != LogLevel::Critical && !(level == LogLevel::Warn && static_cast<GpuTest*>(userData)->FailOnNativeWarnings)) return;
    static_cast<GpuTest*>(userData)->_nativeErrors.fetch_add(1, std::memory_order_relaxed);
    RADRAY_ERR_LOG("native validation: {}", message);
}

void GpuTest::OnRhiMessage(LogLevel level, std::string_view message, void* userData) {
    if (level != LogLevel::Err && level != LogLevel::Critical) return;
    static_cast<GpuTest*>(userData)->_rhiErrors.fetch_add(1, std::memory_order_relaxed);
    RADRAY_WARN_LOG("RHI validation: {}", message);
}

void BackendTest::SetUp() {
    _device = OpenDevice(GetParam()).Get();
}

CommandQueue& DirectQueue(Device& device) {
    return *device.GetCommandQueue(QueueType::Direct, 0).Get();
}

Nullable<unique_ptr<Shader>> LoadShader(Device& device, std::string_view source, std::string_view entry, ShaderStages stages) {
    const bool dxil = device.GetBackend() == GpuBackend::D3D12;
    const auto path = std::filesystem::path{RADRAY_TEST_SHADER_DIR} / "shader_bytecode" /
                      radray::format("{}.{}.{}.bin", source, entry, dxil ? "dxil" : "spirv");
    const auto bytes = ReadBinaryFile(path);
    if (!bytes || bytes->empty()) {
        ADD_FAILURE() << "missing shader fixture " << path.string() << "; run tools/compile_test_shaders.py";
        return nullptr;
    }
    return device.CreateShader({*bytes, dxil ? ShaderBlobCategory::DXIL : ShaderBlobCategory::SPIRV, stages});
}

Nullable<unique_ptr<Buffer>> CreateUploadBuffer(Device& device, std::span<const byte> data, BufferUses usage) {
    auto buffer = device.CreateBuffer({.Size = data.size(), .Memory = MemoryType::HostUpload, .Usage = usage | BufferUse::MapWrite});
    if (!buffer) return nullptr;
    void* mapped = buffer->GetMappedData().Get();
    if (!mapped) return nullptr;
    std::memcpy(mapped, data.data(), data.size());
    if (!buffer->FlushMappedRange({0, data.size()})) return nullptr;
    return buffer;
}

Nullable<unique_ptr<Buffer>> CreateReadbackBuffer(Device& device, uint64_t size) {
    return device.CreateBuffer({.Size = size, .Memory = MemoryType::HostReadBack, .Usage = BufferUse::CopyDestination | BufferUse::MapRead});
}

vector<byte> MapAndRead(Buffer& readback) {
    const uint64_t size = readback.GetDesc().Size;
    const auto* mapped = static_cast<const byte*>(readback.GetMappedData().Get());
    if (!mapped || !readback.InvalidateMappedRange({0, size})) {
        ADD_FAILURE() << "readback memory unavailable";
        return {};
    }
    vector<byte> result(mapped, mapped + size);
    return result;
}

uint32_t CopyRowPitch(const Device& device, uint32_t width, uint32_t bytesPerTexel) noexcept {
    const uint32_t alignment = std::max(1u, device.GetCapability(capabilities::TextureDataPitchAlignment));
    return (width * bytesPerTexel + alignment - 1) / alignment * alignment;
}

Recording BeginRecording(Device& device) {
    Recording recording;
    recording.Allocator = device.CreateCommandAllocator(&DirectQueue(device)).Unwrap();
    recording.Commands = device.CreateCommandBuffer(recording.Allocator.get()).Unwrap();
    recording.Commands->Begin();
    return recording;
}

void SubmitAndWait(Device& device, Recording& recording) {
    recording.Commands->End();
    CommandBuffer* commands[]{recording.Commands.get()};
    auto& queue = DirectQueue(device);
    queue.Submit({.CmdBuffers = commands});
    queue.Wait();
}

void Barrier(CommandBuffer& commands, std::initializer_list<ResourceBarrierDescriptor> barriers) {
    commands.ResourceBarrier(std::span{barriers.begin(), barriers.size()});
}

vector<byte> ReadBuffer(Device& device, Buffer& buffer, BufferSyncState state, uint64_t size) {
    auto readback = CreateReadbackBuffer(device, size).Unwrap();
    auto recording = BeginRecording(device);
    auto& commands = *recording.Commands;
    Barrier(commands, {MakeBufferBarrier(&buffer, state, BufferSyncState::CopySource())});
    commands.CopyBufferToBuffer(readback.get(), 0, &buffer, 0, size);
    Barrier(commands, {MakeBufferBarrier(readback.get(), BufferSyncState::CopyDest(), BufferSyncState::HostRead())});
    SubmitAndWait(device, recording);
    return MapAndRead(*readback);
}

vector<byte> ReadTexture(Device& device, Texture& texture, TextureSyncState state, uint32_t layer) {
    const auto desc = texture.GetDesc();
    const uint32_t texelSize = GetTextureFormatBytesPerPixel(desc.Format);
    const uint32_t pitch = CopyRowPitch(device, desc.Width, texelSize);
    auto readback = CreateReadbackBuffer(device, uint64_t{pitch} * desc.Height).Unwrap();
    auto recording = BeginRecording(device);
    auto& commands = *recording.Commands;
    const SubresourceRange range{layer, 1, 0, 1};
    Barrier(commands, {MakeTextureBarrier(&texture, state, TextureSyncState::CopySource(), range)});
    commands.CopyTextureToBuffer(readback.get(), 0, &texture, range);
    Barrier(commands, {MakeBufferBarrier(readback.get(), BufferSyncState::CopyDest(), BufferSyncState::HostRead())});
    SubmitAndWait(device, recording);
    const auto pitched = MapAndRead(*readback);
    vector<byte> texels;
    const size_t rowSize = size_t{desc.Width} * texelSize;
    for (uint32_t y = 0; y < desc.Height && !pitched.empty(); ++y) {
        const auto row = pitched.begin() + ptrdiff_t(size_t{y} * pitch);
        texels.insert(texels.end(), row, row + ptrdiff_t(rowSize));
    }
    return texels;
}

void UploadTexture(Device& device, Texture& texture, TextureSyncState state, std::span<const byte> texels) {
    const auto desc = texture.GetDesc();
    const uint32_t rowSize = desc.Width * GetTextureFormatBytesPerPixel(desc.Format);
    const uint32_t pitch = CopyRowPitch(device, desc.Width, GetTextureFormatBytesPerPixel(desc.Format));
    vector<byte> pitched(size_t{pitch} * desc.Height);
    for (uint32_t y = 0; y < desc.Height; ++y)
        std::memcpy(pitched.data() + size_t{y} * pitch, texels.data() + size_t{y} * rowSize, rowSize);
    auto upload = CreateUploadBuffer(device, pitched, BufferUse::CopySource).Unwrap();
    auto recording = BeginRecording(device);
    auto& commands = *recording.Commands;
    Barrier(commands, {MakeBufferBarrier(upload.get(), BufferSyncState::HostWrite(), BufferSyncState::CopySource()),
                       MakeTextureBarrier(&texture, state, TextureSyncState::CopyDest())});
    commands.CopyBufferToTexture(&texture, {0, 1, 0, 1}, upload.get(), 0);
    SubmitAndWait(device, recording);
}

}  // namespace radray::gpu::test
