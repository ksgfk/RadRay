#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/gpu/validation.h>

#include <cstdint>

#include <gtest/gtest.h>

namespace radray::gpu {
TEST(GpuContract, DescriptorsResolveRanges) {
    TextureDescriptor texture{};
    texture.Dim = TextureDimension::Dim2DArray;
    texture.Format = TextureFormat::RGBA8_UNORM;
    texture.DepthOrArraySize = 3;
    texture.MipLevels = 4;
    const auto range = NormalizeSubresourceRange(texture, SubresourceRange::AllSub());
    ASSERT_TRUE(range);
    EXPECT_EQ(range->ArrayLayerCount, 3u);
    EXPECT_EQ(range->MipLevelCount, 4u);
    EXPECT_EQ(GetBindingRegisterClass(BindingKind::CBuffer), BindingRegisterClass::CBV);
    auto invalid = *range;
    invalid.BaseMipLevel = 4;
    EXPECT_FALSE(NormalizeSubresourceRange(texture, invalid));
}

TEST(GpuContract, BufferSyncMergesReadScopesAndRejectsConflictingRoles) {
    using S = BufferSyncState;
    using P = PipelineStage;
    using A = AccessFlag;
    constexpr auto reads = MergeReadOnlyBufferSync(S::Index(), S::ShaderRead(P::VertexShader));
    constexpr auto usage = BufferUse::Resource | BufferUse::Index | BufferUse::UnorderedAccess;
    EXPECT_EQ(reads.Stages, P::VertexInput | P::VertexShader);
    EXPECT_EQ(reads.Access, A::IndexRead | A::ShaderRead);
    EXPECT_TRUE(ValidBarrierScope(reads.Stages, reads.Access));
    EXPECT_TRUE(BufferAccessMatchesUsage(reads.Access, usage));
    EXPECT_FALSE(BufferAccessMatchesUsage(reads.Access, BufferUse::Resource));
    EXPECT_FALSE(BufferAccessMatchesUsage(reads.Access | A::ShaderWrite, usage));
    EXPECT_FALSE(BufferAccessMatchesUsage(reads.Access | A::StorageRead, usage));
    EXPECT_TRUE(BufferAccessMatchesUsage(S::StorageReadWrite().Access, usage));
    EXPECT_FALSE(ValidBarrierScope(P::Copy, A::ShaderWrite));
    EXPECT_FALSE(ValidBarrierScope(P::AllCommands, A::ShaderWrite, SupportedStages(QueueType::Copy)));
    EXPECT_TRUE(ValidBarrierScope(P::AllCommands, A::ShaderWrite, SupportedStages(QueueType::Compute)));
    EXPECT_EQ(format_as(A::None), "None");
    EXPECT_EQ(format_as(A::StorageRead), "StorageRead");
}

TEST(GpuContract, TextureSyncDistinguishesAttachmentExitScopeAndSampledDepthPlane) {
    using S = TextureSyncState;
    using A = AccessFlag;
    using U = TextureUse;
    const auto mixed = S::DepthReadStencilWrite(PipelineStage::PixelShader);
    EXPECT_EQ(TextureSyncForAspect(mixed, TextureAspect::Depth), S::DepthStencilRead(PipelineStage::PixelShader));
    EXPECT_EQ(TextureSyncForAspect(mixed, TextureAspect::Stencil), S::DepthStencilWrite());
    EXPECT_FALSE(TextureSyncMatchesUsage(mixed, U::DepthStencilRead | U::DepthStencilWrite));
    EXPECT_TRUE(TextureSyncMatchesUsage(mixed, U::DepthStencilRead | U::DepthStencilWrite | U::Resource));
    auto exit = S::RenderTarget();
    exit.Layout = TextureLayout::CopySource;
    EXPECT_FALSE(TextureSyncMatchesUsage(exit, U::RenderTarget | U::CopySource));
    EXPECT_TRUE(TextureSyncMatchesUsage(exit, U::RenderTarget | U::CopySource, true));
    EXPECT_FALSE(TextureSyncMatchesUsage(exit, U::CopySource, true));
    exit.Access |= A::ShaderWrite;
    EXPECT_FALSE(TextureSyncMatchesUsage(exit, U::RenderTarget | U::CopySource | U::UnorderedAccess, true));
    EXPECT_EQ(format_as(mixed.Layout), "DepthReadStencilWrite");
}

TEST(GpuContract, NativeSurfaceHandleValidatesProtocolPayload) {
    int display{}, object{};
    const auto window = reinterpret_cast<const void*>(uintptr_t{1});
    EXPECT_FALSE(NativeSurfaceHandle{}.IsValid());
    EXPECT_FALSE((NativeSurfaceHandle{NativeSurfaceType::Unknown, &display, &object}).IsValid());
    EXPECT_TRUE((NativeSurfaceHandle{NativeSurfaceType::Win32, nullptr, &object}).IsValid());
    EXPECT_TRUE((NativeSurfaceHandle{NativeSurfaceType::Metal, nullptr, &object}).IsValid());
    EXPECT_TRUE((NativeSurfaceHandle{NativeSurfaceType::Wayland, &display, &object}).IsValid());
    EXPECT_FALSE((NativeSurfaceHandle{NativeSurfaceType::Wayland, nullptr, &object}).IsValid());
    EXPECT_TRUE((NativeSurfaceHandle{NativeSurfaceType::Xcb, &display, window}).IsValid());
    EXPECT_FALSE((NativeSurfaceHandle{NativeSurfaceType::Xcb, &display, nullptr}).IsValid());
    EXPECT_FALSE((NativeSurfaceHandle{NativeSurfaceType::Xcb, nullptr, window}).IsValid());
    EXPECT_TRUE((NativeSurfaceHandle{NativeSurfaceType::Xlib, &display, window}).IsValid());
    EXPECT_FALSE((NativeSurfaceHandle{NativeSurfaceType::Xlib, &display, nullptr}).IsValid());
    EXPECT_FALSE((NativeSurfaceHandle{NativeSurfaceType::Xlib, nullptr, window}).IsValid());
    if constexpr (sizeof(uintptr_t) > sizeof(uint32_t)) {
        const auto highWindow = reinterpret_cast<const void*>(static_cast<uintptr_t>(uint64_t{1} << 32));
        EXPECT_FALSE((NativeSurfaceHandle{NativeSurfaceType::Xcb, &display, highWindow}).IsValid());
    }
}
}  // namespace radray::gpu
