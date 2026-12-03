#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>

#include <radray/platform.h>
#include <radray/gpu/external_resource.h>

#include <gtest/gtest.h>

#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/platform/win32_headers.h>
#endif

namespace radray::gpu {
TEST(GpuContract, EmptyExternalHandleReportsDuplicationError) {
    OwnedExternalHandle handle;
    EXPECT_FALSE(handle.IsValid());
    auto duplicate = handle.Duplicate();
    const auto* error = std::get_if<ExternalError>(&duplicate);
    ASSERT_NE(error, nullptr);
#if defined(RADRAY_PLATFORM_WINDOWS)
    EXPECT_EQ(error->NativeApi, ExternalNativeApi::Win32);
    EXPECT_EQ(error->NativeCode, ERROR_INVALID_HANDLE);
#endif
}

TEST(GpuContract, SwapChainContractDefaults) {
    SwapChainAcquireResult acquired;
    EXPECT_EQ(acquired.Status, SwapChainStatus::Error);
    EXPECT_FALSE(acquired.BackBuffer);
    EXPECT_EQ(acquired.BackBufferIndex, std::numeric_limits<uint32_t>::max());
    EXPECT_EQ(static_cast<int32_t>(SwapChainStatus::DeviceLost), 6);
    EXPECT_EQ(static_cast<int32_t>(SwapChainStatus::Unsupported), 7);
    const SwapChainDescriptor desc{};
    EXPECT_TRUE(desc.Flags.HasFlag(SwapChainFlag::Vsync));
    EXPECT_TRUE(desc.Flags.HasFlag(SwapChainFlag::Waitable));
    EXPECT_EQ(format_as(desc.Format), "BT709_G22_8BIT");
    EXPECT_EQ(GetBindingRegisterClass(BindingKind::Sampler), BindingRegisterClass::Sampler);
}
TEST(GpuContract, SwapChainEnumerationsPreserveWireValuesAndFormatting) {
    static_assert(std::is_same_v<std::underlying_type_t<NativeSurfaceType>, int32_t>);
    const SwapChainStatus statuses[]{SwapChainStatus::Error, SwapChainStatus::Success, SwapChainStatus::RetryLater,
                                     SwapChainStatus::RequireRecreate, SwapChainStatus::Suboptimal, SwapChainStatus::SurfaceLost, SwapChainStatus::DeviceLost,
                                     SwapChainStatus::Unsupported, SwapChainStatus::InvalidArgument};
    const std::string_view names[]{"Error", "Success", "RetryLater", "RequireRecreate", "Suboptimal", "SurfaceLost", "DeviceLost", "Unsupported", "InvalidArgument"};
    for (int32_t index = 0; index < static_cast<int32_t>(std::size(statuses)); ++index) {
        EXPECT_EQ(static_cast<int32_t>(statuses[index]), index);
        EXPECT_EQ(format_as(statuses[index]), names[index]);
    }
    EXPECT_EQ(format_as(NativeSurfaceType::Xlib), "Xlib");
    EXPECT_EQ(format_as(SwapChainFormat::BT2020_G2084_10BIT), "BT2020_G2084_10BIT");
    EXPECT_EQ(format_as(SwapChainFlag::AllowTearing), "AllowTearing");
    EXPECT_EQ(format_as(SwapChainScaling::OneToOne), "OneToOne");
    EXPECT_EQ(format_as(SwapChainGravity::Centered), "Centered");
    const auto flags = SwapChainFlag::Vsync | SwapChainFlag::Waitable;
    EXPECT_FALSE(flags.HasFlag(SwapChainFlag::AllowTearing));
    EXPECT_EQ((flags & SwapChainFlag::Waitable).value(), static_cast<uint32_t>(SwapChainFlag::Waitable));
}

}  // namespace radray::gpu
