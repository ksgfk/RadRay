#include "gpu_test_fixture.h"
#include <radray/gpu/types.h>
#include <radray/types.h>
#include <limits>
#include <utility>
#include <gtest/gtest.h>
#include <variant>

#include <radray/platform.h>

#include <radray/logger.h>
#include <radray/gpu/external_resource.h>

namespace radray::gpu {
namespace {

// Opaque handles are only defined for Vulkan to Vulkan; every other route shares a D3D12 resource handle.
struct Route {
    GpuBackend Source, Destination;
    ExternalMemoryHandleType Handle{ExternalMemoryHandleType::D3D12Resource};
};

constexpr Route AllRoutes[]{{GpuBackend::D3D12, GpuBackend::D3D12},
                            {GpuBackend::D3D12, GpuBackend::Vulkan},
                            {GpuBackend::Vulkan, GpuBackend::D3D12},
#ifdef RADRAY_PLATFORM_LINUX
                            {GpuBackend::Vulkan, GpuBackend::Vulkan, ExternalMemoryHandleType::OpaqueFd}};
#else
                            {GpuBackend::Vulkan, GpuBackend::Vulkan, ExternalMemoryHandleType::OpaqueWin32}};
#endif

auto RouteName(const testing::TestParamInfo<Route>& info) {
    const auto name = [](GpuBackend backend) { return backend == GpuBackend::D3D12 ? "D3D12" : "Vulkan"; };
    return std::string{radray::format("{}To{}", name(info.param.Source), name(info.param.Destination))};
}

constexpr uint32_t BufferSize = 256;
constexpr uint32_t TextureSize = 4;

const BufferDescriptor SharedBuffer{.Size = BufferSize, .Memory = MemoryType::DeviceLocal, .Usage = BufferUse::CopySource | BufferUse::CopyDestination};
const TextureDescriptor SharedTexture{.Dim = TextureDimension::Dim2D, .Width = TextureSize, .Height = TextureSize, .DepthOrArraySize = 1, .MipLevels = 1,
                                      .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Memory = MemoryType::DeviceLocal,
                                      .Usage = TextureUse::CopySource | TextureUse::CopyDestination};

vector<byte> Pattern(size_t size, uint8_t seed) {
    vector<byte> bytes(size);
    for (size_t i = 0; i < size; ++i) bytes[i] = static_cast<byte>(seed + i * 13);
    return bytes;
}

template <class T>
unique_ptr<T> Take(ExternalResult<unique_ptr<T>> result) {
    if (auto* error = std::get_if<ExternalError>(&result)) {
        ADD_FAILURE() << "external resource error: " << error->Message << " (native " << error->NativeCode << ")";
        return nullptr;
    }
    return std::get<unique_ptr<T>>(std::move(result));
}

template <class T>
std::optional<T> TakeExport(ExternalResult<T> result) {
    if (auto* error = std::get_if<ExternalError>(&result)) {
        ADD_FAILURE() << "external resource error: " << error->Message << " (native " << error->NativeCode << ")";
        return std::nullopt;
    }
    return std::get<T>(std::move(result));
}

// Vulkan VK_ERROR_FORMAT_NOT_SUPPORTED is a capability answer; other native codes are query failures.
testing::AssertionResult QuerySucceeded(const ExternalSupport& support) {
    const auto& reason = support.Reason;
    if (reason.NativeApi == ExternalNativeApi::None || reason.NativeCode == 0 ||
        (reason.NativeApi == ExternalNativeApi::Vulkan && reason.NativeCode == -11))
        return testing::AssertionSuccess();
    return testing::AssertionFailure() << "support query failed: " << reason.Message << " (native " << reason.NativeCode << ")";
}

// Each side writes a pattern for the other and reads what the other wrote.
// The source creates and exports the resource; the destination imports it.
class ExternalResourceTest : public test::GpuTest, public testing::WithParamInterface<Route> {
protected:
    void SetUp() override {
        _source = OpenDevice(GetParam().Source).Get();
        if (!_source) return;
        _destination = OpenDevice(GetParam().Destination).Get();
        if (!_destination) return;
        _exporter = _source->GetExtension<ExternalResourceExtension>();
        _importer = _destination->GetExtension<ExternalResourceExtension>();
        if (!_exporter || !_importer) GTEST_SKIP() << "external resource extension is unavailable";
        const auto sourceIdentity = _exporter->GetDeviceIdentity();
        const auto destinationIdentity = _importer->GetDeviceIdentity();
        for (const auto* identity : {&sourceIdentity, &destinationIdentity})
            if (const auto* error = std::get_if<ExternalError>(identity)) GTEST_SKIP() << error->Message;
        if (std::get<ExternalDeviceIdentity>(sourceIdentity) != std::get<ExternalDeviceIdentity>(destinationIdentity))
            GTEST_SKIP() << "devices are on different adapters";
    }

    // Skips when either side reports the route as unsupported.
    void RequireSupport(const ExternalSupport& source, const ExternalSupport& destination) {
        ASSERT_TRUE(QuerySucceeded(source));
        ASSERT_TRUE(QuerySucceeded(destination));
        if (!source.CanCreateExportable || !destination.CanImport)
            GTEST_SKIP() << "route unsupported: " << source.Reason.Message << " " << destination.Reason.Message;
    }

    Device* _source{nullptr};
    Device* _destination{nullptr};
    Nullable<ExternalResourceExtension*> _exporter;
    Nullable<ExternalResourceExtension*> _importer;
};

// One side's turn. With `acquire` it takes ownership and returns the current content;
// otherwise the content is undefined and the first write initializes it. A non-empty
// `next` is then written and ownership is released for the other side.
vector<byte> BufferTurn(Device& device, Buffer& shared, bool acquire, std::span<const byte> next) {
    auto readback = test::CreateReadbackBuffer(device, BufferSize).Unwrap();
    unique_ptr<Buffer> upload;
    if (!next.empty()) upload = test::CreateUploadBuffer(device, next, BufferUse::CopySource).Unwrap();
    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    auto extension = device.GetExtension<ExternalResourceExtension>();
    const ExternalResourceBarrier ownership[]{ExternalBufferBarrier{&shared}};
    if (acquire) {
        EXPECT_TRUE(extension->AcquireOwnership(&commands, ownership));
        test::Barrier(commands, {MakeBufferBarrier(&shared, BufferSyncState::Common(), BufferSyncState::CopySource())});
        commands.CopyBufferToBuffer(readback.get(), 0, &shared, 0, BufferSize);
        test::Barrier(commands, {MakeBufferBarrier(readback.get(), BufferSyncState::CopyDest(), BufferSyncState::HostRead())});
    }
    if (upload) {
        test::Barrier(commands, {MakeBufferBarrier(&shared, acquire ? BufferSyncState::CopySource() : BufferSyncState::Undefined(), BufferSyncState::CopyDest()),
                                 MakeBufferBarrier(upload.get(), BufferSyncState::HostWrite(), BufferSyncState::CopySource())});
        commands.CopyBufferToBuffer(&shared, 0, upload.get(), 0, BufferSize);
        test::Barrier(commands, {MakeBufferBarrier(&shared, BufferSyncState::CopyDest(), BufferSyncState::Common())});
        EXPECT_TRUE(extension->ReleaseOwnership(&commands, ownership));
    }
    test::SubmitAndWait(device, recording);
    return acquire ? test::MapAndRead(*readback) : vector<byte>{};
}

vector<byte> TextureTurn(Device& device, Texture& shared, bool acquire, std::span<const byte> next) {
    constexpr uint32_t rowSize = TextureSize * 4;
    const uint32_t pitch = test::CopyRowPitch(device, TextureSize, 4);
    vector<byte> pitched(size_t{pitch} * TextureSize);
    for (uint32_t y = 0; y < TextureSize && !next.empty(); ++y) std::memcpy(pitched.data() + y * pitch, next.data() + y * rowSize, rowSize);
    auto upload = test::CreateUploadBuffer(device, pitched, BufferUse::CopySource).Unwrap();
    auto readback = test::CreateReadbackBuffer(device, pitched.size()).Unwrap();
    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    auto extension = device.GetExtension<ExternalResourceExtension>();
    const ExternalResourceBarrier ownership[]{ExternalTextureBarrier{&shared}};
    if (acquire) {
        EXPECT_TRUE(extension->AcquireOwnership(&commands, ownership));
        test::Barrier(commands, {MakeTextureBarrier(&shared, TextureSyncState::Common(), TextureSyncState::CopySource())});
        commands.CopyTextureToBuffer(readback.get(), 0, &shared, {0, 1, 0, 1});
        test::Barrier(commands, {MakeBufferBarrier(readback.get(), BufferSyncState::CopyDest(), BufferSyncState::HostRead())});
    }
    if (!next.empty()) {
        test::Barrier(commands, {MakeTextureBarrier(&shared, acquire ? TextureSyncState::CopySource() : TextureSyncState::Undefined(), TextureSyncState::CopyDest()),
                                 MakeBufferBarrier(upload.get(), BufferSyncState::HostWrite(), BufferSyncState::CopySource())});
        commands.CopyBufferToTexture(&shared, {0, 1, 0, 1}, upload.get(), 0);
        test::Barrier(commands, {MakeTextureBarrier(&shared, TextureSyncState::CopyDest(), TextureSyncState::Common())});
        EXPECT_TRUE(extension->ReleaseOwnership(&commands, ownership));
    }
    test::SubmitAndWait(device, recording);
    if (!acquire) return {};
    const auto read = test::MapAndRead(*readback);
    vector<byte> texels;
    for (uint32_t y = 0; y < TextureSize && !read.empty(); ++y) {
        const auto row = read.begin() + ptrdiff_t(size_t{y} * pitch);
        texels.insert(texels.end(), row, row + rowSize);
    }
    return texels;
}

class ExternalOwnershipTest : public test::BackendTest {};

TEST_P(ExternalOwnershipTest, ValidationRejectsInvalidCommandsObjectsAndRanges) {
    auto other = OpenDevice(GetParam(), 1, false);
    if (!other) return;
    const BufferDescriptor desc{.Size = 64, .Usage = BufferUse::Resource};
    const TextureDescriptor image{.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 2, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::Resource};
    auto foreign = other->CreateBuffer(desc).Unwrap();
    auto foreignImage = other->CreateTexture(image).Unwrap();
    auto foreignRecording = test::BeginRecording(*other);
    {
        auto* local = &GetDevice();
        auto ext = local->GetExtension<ExternalResourceExtension>();
        ASSERT_TRUE(ext);
        auto buffer = local->CreateBuffer(desc).Unwrap();
        auto texture = local->CreateTexture(image).Unwrap();
        auto allocator = local->CreateCommandAllocator(&test::DirectQueue(*local)).Unwrap();
        auto cmd = local->CreateCommandBuffer(allocator.get()).Unwrap();
        const ExternalResourceBarrier good = ExternalBufferBarrier{buffer.get(), {32, 32}};
        const auto reject = [&](CommandBuffer* command) {
            EXPECT_FALSE(ext->AcquireOwnership(command, {&good, 1}));
            EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        };
        EXPECT_TRUE(ext->AcquireOwnership(nullptr, {}));
        EXPECT_TRUE(ext->ReleaseOwnership(cmd.get(), {}));
        reject(nullptr);
        reject(cmd.get());
        reject(foreignRecording.Commands.get());
        cmd->Begin();
        const ExternalResourceBarrier invalid[]{
            ExternalBufferBarrier{}, ExternalTextureBarrier{},
            ExternalBufferBarrier{foreign.get()}, ExternalTextureBarrier{foreignImage.get()},
            ExternalBufferBarrier{buffer.get(), {0, 0}}, ExternalBufferBarrier{buffer.get(), {64, BufferRange::All()}},
            ExternalBufferBarrier{buffer.get(), {1, std::numeric_limits<uint64_t>::max() - 1}},
            ExternalTextureBarrier{texture.get(), {1, 1, 0, 1}}, ExternalTextureBarrier{texture.get(), {0, 1, 1, 2}},
            ExternalTextureBarrier{texture.get(), {0, 1, 0, 1, TextureAspect::Stencil}}};
        for (const auto& bad : invalid) {
            const ExternalResourceBarrier batch[]{good, bad};
            EXPECT_FALSE(ext->ReleaseOwnership(cmd.get(), batch));
            EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        }
        auto encoder = cmd->BeginComputePass().Unwrap();
        reject(cmd.get());
        cmd->EndComputePass(std::move(encoder));
        texture->Destroy();
        const ExternalResourceBarrier dead[]{ExternalTextureBarrier{texture.get()}};
        EXPECT_FALSE(ext->ReleaseOwnership(cmd.get(), dead));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        buffer->Destroy();
        reject(cmd.get());
        cmd->End();
        reject(cmd.get());
        {
            // A failed batch must not retain its valid prefix in the command's submission checks.
            CommandBuffer* commands[]{cmd.get()};
            auto& queue = test::DirectQueue(*local);
            EXPECT_TRUE(queue.Submit({.CmdBuffers = commands}));
            queue.Wait();
        }
    }
    foreignRecording.Commands->End();
}

TEST_P(ExternalOwnershipTest, DescriptorErrorsAreDiagnosedBeforeExternalAllocationOrImport) {
    auto& device = GetDevice();
    auto ext = device.GetExtension<ExternalResourceExtension>();
    ASSERT_TRUE(ext);
    auto buffer = SharedBuffer;
    buffer.Size = 0;
    auto texture = SharedTexture;
    texture.Format = TextureFormat::UNKNOWN;
    const auto badFence = static_cast<ExternalFenceHandleType>(255);
    const auto invalid = [&](auto result) {
        EXPECT_TRUE(std::holds_alternative<ExternalError>(result));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    };
    // Capability queries report an unsupported request without logging or creating an object.
    EXPECT_FALSE(ext->QueryBufferSupport(buffer).CanCreateExportable);
    EXPECT_FALSE(ext->QueryTextureSupport(texture).CanImport);
    EXPECT_FALSE(ext->QueryFenceSupport(badFence).CanCreateExportable);
    EXPECT_EQ(TakeRhiValidationErrors(), 0u);
    invalid(ext->CreateExportableBuffer(buffer));
    ExternalBufferInfo bufferInfo{};
    bufferInfo.Descriptor = buffer;
    invalid(ext->ImportBuffer({}, bufferInfo));
    invalid(ext->CreateExportableTexture(texture));
    ExternalTextureInfo textureInfo{};
    textureInfo.Descriptor = texture;
    invalid(ext->ImportTexture({}, textureInfo));
    invalid(ext->CreateExportableFence({badFence}));
    ExternalFenceInfo fenceInfo{};
    fenceInfo.HandleType = badFence;
    invalid(ext->ImportFence({}, fenceInfo));
    invalid(ext->CreateExportableFence({.InitialValue = std::numeric_limits<uint64_t>::max()}));
    texture = SharedTexture;
    texture.Usage = TextureUse::RenderTarget;
    texture.Hints = ResourceHint::Memoryless;
    invalid(ext->CreateExportableTexture(texture));
    invalid(ext->CreateExportableBuffer(SharedBuffer, {static_cast<ExternalMemoryHandleType>(255)}));
}

TEST_P(ExternalOwnershipTest, EmptyOwnershipBatchesSucceedOnBothPaths) {
    auto raw = OpenDevice(GetParam(), 1, false);
    if (!raw) return;
    for (auto* device : {raw.Get(), &GetDevice()}) {
        auto ext = device->GetExtension<ExternalResourceExtension>();
        ASSERT_TRUE(ext);
        EXPECT_TRUE(ext->AcquireOwnership(nullptr, {}));
        EXPECT_TRUE(ext->ReleaseOwnership(nullptr, {}));
    }
}

TEST_P(ExternalOwnershipTest, ExportRejectsMissingHandlesAndInvalidObjects) {
    auto raw = OpenDevice(GetParam(), 1, false);
    if (!raw) return;
    auto& wrapped = GetDevice();
    for (bool validation : {false, true}) {
        SCOPED_TRACE(validation);
        auto& device = validation ? wrapped : *raw;
        auto& other = validation ? *raw : wrapped;
        auto ext = device.GetExtension<ExternalResourceExtension>();
        auto foreign = other.GetExtension<ExternalResourceExtension>();
        ASSERT_TRUE(ext);
        ASSERT_TRUE(foreign);
        auto buffer = device.CreateBuffer(SharedBuffer).Unwrap();
        auto texture = device.CreateTexture(SharedTexture).Unwrap();
        auto fence = device.CreateFence().Unwrap();
        const auto reject = [&](ExternalResourceExtension& extension, Buffer* b, Texture* t, Fence* f, uint32_t diagnostics) {
            EXPECT_TRUE(std::holds_alternative<ExternalError>(extension.ExportBuffer(b)));
            EXPECT_TRUE(std::holds_alternative<ExternalError>(extension.ExportTexture(t)));
            EXPECT_TRUE(std::holds_alternative<ExternalError>(extension.ExportFence(f)));
            EXPECT_EQ(TakeRhiValidationErrors(), diagnostics);
        };
        if (validation) reject(*ext, nullptr, nullptr, nullptr, 3u);
        reject(*ext, buffer.get(), texture.get(), fence.get(), 0u);
        if (!validation) reject(*foreign, buffer.get(), texture.get(), fence.get(), 3u);
        buffer->Destroy();
        texture->Destroy();
        fence->Destroy();
        if (validation) reject(*ext, buffer.get(), texture.get(), fence.get(), 3u);
    }
}

INSTANTIATE_TEST_SUITE_P(Backends, ExternalOwnershipTest, testing::ValuesIn(test::AllBackends), test::BackendParamName);

TEST_P(ExternalResourceTest, MappableDomainsCannotBeShared) {
    for (auto memory : {MemoryType::DeviceUpload, MemoryType::HostUpload, MemoryType::HostReadBack}) {
        const BufferDescriptor buffer{.Size = BufferSize, .Memory = memory,
                                      .Usage = memory == MemoryType::HostReadBack ? BufferUse::MapRead : BufferUse::MapWrite};
        const auto bufferSupport = _exporter->QueryBufferSupport(buffer, {.HandleType = GetParam().Handle});
        EXPECT_FALSE(bufferSupport.CanCreateExportable);
        EXPECT_FALSE(bufferSupport.CanImport);
        auto texture = SharedTexture;
        texture.Memory = memory;
        const auto textureSupport = _exporter->QueryTextureSupport(texture, {.HandleType = GetParam().Handle});
        EXPECT_FALSE(textureSupport.CanCreateExportable);
        EXPECT_FALSE(textureSupport.CanImport);
    }
}

TEST_P(ExternalResourceTest, BufferRoundTrip) {
    const ExternalResourceDescriptor external{.HandleType = GetParam().Handle};
    RequireSupport(_exporter->QueryBufferSupport(SharedBuffer, external), _importer->QueryBufferSupport(SharedBuffer, external));
    if (IsSkipped() || HasFatalFailure()) return;
    const auto forward = Pattern(BufferSize, 1);
    const auto backward = Pattern(BufferSize, 2);
    auto exported = Take(_exporter->CreateExportableBuffer(SharedBuffer, external));
    ASSERT_TRUE(exported);
    BufferTurn(*_source, *exported, false, forward);
    auto handle = TakeExport(_exporter->ExportBuffer(exported.get()));
    ASSERT_TRUE(handle);
    auto imported = Take(_importer->ImportBuffer(handle->Handle.Borrow(), handle->Info));
    ASSERT_TRUE(imported);
    EXPECT_TRUE(std::holds_alternative<ExternalError>(_importer->ExportBuffer(exported.get())));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    EXPECT_TRUE(std::holds_alternative<ExternalError>(_importer->ExportBuffer(imported.get())));
    handle.reset();

    _destination->Destroy();
    ASSERT_TRUE(_destination->IsValid());
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    EXPECT_EQ(_destination->GetExtension<ExternalResourceExtension>().Get(), _importer.Get());
    EXPECT_EQ(BufferTurn(*_destination, *imported, true, backward), forward);
    EXPECT_EQ(BufferTurn(*_source, *exported, true, {}), backward);
    imported.reset();
    _destination->Destroy();
    EXPECT_FALSE(_destination->IsValid());
}

TEST_P(ExternalResourceTest, TextureRoundTrip) {
    const ExternalTextureDescriptor external{.HandleType = GetParam().Handle};
    RequireSupport(_exporter->QueryTextureSupport(SharedTexture, external), _importer->QueryTextureSupport(SharedTexture, external));
    if (IsSkipped() || HasFatalFailure()) return;
    const auto forward = Pattern(TextureSize * TextureSize * 4, 3);
    const auto backward = Pattern(TextureSize * TextureSize * 4, 4);
    auto exported = Take(_exporter->CreateExportableTexture(SharedTexture, external));
    ASSERT_TRUE(exported);
    TextureTurn(*_source, *exported, false, forward);
    auto handle = TakeExport(_exporter->ExportTexture(exported.get()));
    ASSERT_TRUE(handle);
    auto imported = Take(_importer->ImportTexture(handle->Handle.Borrow(), handle->Info));
    ASSERT_TRUE(imported);
    EXPECT_TRUE(std::holds_alternative<ExternalError>(_importer->ExportTexture(exported.get())));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    EXPECT_TRUE(std::holds_alternative<ExternalError>(_importer->ExportTexture(imported.get())));
    handle.reset();

    EXPECT_EQ(TextureTurn(*_destination, *imported, true, backward), forward);
    EXPECT_EQ(TextureTurn(*_source, *exported, true, {}), backward);
}

#ifdef RADRAY_PLATFORM_LINUX
using OpaqueFdTest = test::GpuTest;
TEST_F(OpaqueFdTest, UnsupportedOpaqueFdFenceReturnsAnError) {
    auto* device = OpenDevice(GpuBackend::Vulkan).Get();
    if (!device) return;
    auto extension = device->GetExtension<ExternalResourceExtension>();
    ASSERT_TRUE(extension);
    const auto support = extension->QueryFenceSupport(ExternalFenceHandleType::OpaqueFd);
    ASSERT_TRUE(QuerySucceeded(support));
    if (support.CanCreateExportable) GTEST_SKIP() << "Driver supports timeline semaphore FD export";
    EXPECT_FALSE(support.Reason.Message.empty());
    auto result = extension->CreateExportableFence({ExternalFenceHandleType::OpaqueFd, 0});
    ASSERT_TRUE(std::holds_alternative<ExternalError>(result));
    EXPECT_EQ(std::get<ExternalError>(result).Message, support.Reason.Message);
}
#endif

TEST_P(ExternalResourceTest, FenceRoundTrip) {
    const auto type = GetParam().Handle == ExternalMemoryHandleType::OpaqueFd ? ExternalFenceHandleType::OpaqueFd : GetParam().Handle == ExternalMemoryHandleType::OpaqueWin32 ? ExternalFenceHandleType::OpaqueWin32
                                                                                                                                                                               : ExternalFenceHandleType::D3D12Fence;
    RequireSupport(_exporter->QueryFenceSupport(type), _importer->QueryFenceSupport(type));
    if (IsSkipped() || HasFatalFailure()) return;

    constexpr uint64_t initialValue = 7;
    auto exported = Take(_exporter->CreateExportableFence({type, initialValue}));
    ASSERT_TRUE(exported);
    auto handle = TakeExport(_exporter->ExportFence(exported.get()));
    ASSERT_TRUE(handle);
    auto imported = Take(_importer->ImportFence(handle->Handle.Borrow(), handle->Info));
    ASSERT_TRUE(imported);
    EXPECT_TRUE(std::holds_alternative<ExternalError>(_importer->ExportFence(exported.get())));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    EXPECT_TRUE(std::holds_alternative<ExternalError>(_importer->ExportFence(imported.get())));
    handle.reset();
    EXPECT_EQ(imported->GetCompletedValue(), initialValue);

    // The importing device must see the initial value and subsequent signals made by its peer.
    auto& queue = test::DirectQueue(*_destination);
    for (const auto value : {initialValue, initialValue + 1}) {
        if (value != initialValue) {
            ASSERT_TRUE(exported->Signal(value));
        }
        ASSERT_EQ(imported->GetCompletedValue(), value);
        const FenceSignalDescriptor stale{imported.get(), value};
        EXPECT_FALSE(queue.Submit({.SignalFences = {&stale, 1}}));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
    const FenceSignalDescriptor next{imported.get(), initialValue + 2};
    ASSERT_TRUE(queue.Submit({.SignalFences = {&next, 1}}));
    queue.Wait();
    EXPECT_EQ(exported->GetCompletedValue(), next.Value);
}

INSTANTIATE_TEST_SUITE_P(Routes, ExternalResourceTest, testing::ValuesIn(AllRoutes), RouteName);

}  // namespace
}  // namespace radray::gpu
