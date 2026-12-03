#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>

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
