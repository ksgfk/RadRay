#include <concepts>

#include <radray/gpu/capabilities.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>

#include <radray/platform.h>
#include <radray/gpu/external_resource.h>

#include <gtest/gtest.h>

#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/win32_headers.h>
#endif

namespace radray::gpu {
static_assert(std::derived_from<Buffer, IBindableGpuResource>);
static_assert(std::derived_from<TextureView, IBindableGpuResource>);
static_assert(std::derived_from<Sampler, IBindableGpuResource>);
static_assert(!std::derived_from<Texture, IBindableGpuResource>);
static_assert(!std::derived_from<IBindableGpuResource, GpuObject>);
static_assert(std::derived_from<Buffer, Resource> && std::derived_from<Texture, Resource>);
static_assert(std::derived_from<TextureView, ResourceView>);

TEST(GpuContract, ObjectTagsRepresentCoreInheritance) {
    using Tag = GpuObjectTag;
    for (auto encoder : {Tag::GraphicsCmdEncoder, Tag::ComputeCmdEncoder}) {
        EXPECT_TRUE(GpuObjectTags{encoder}.HasFlag(Tag::CmdEncoder));
        EXPECT_FALSE(GpuObjectTags{encoder}.HasFlag(Tag::CmdAllocator));
    }
    for (auto pipeline : {Tag::GraphicsPipelineState, Tag::ComputePipelineState})
        EXPECT_TRUE(GpuObjectTags{pipeline}.HasFlag(Tag::PipelineState));
    EXPECT_TRUE(GpuObjectTags{Tag::Buffer}.HasFlag(Tag::Resource));
    EXPECT_TRUE(GpuObjectTags{Tag::Texture}.HasFlag(Tag::Resource));
    EXPECT_TRUE(GpuObjectTags{Tag::TextureView}.HasFlag(Tag::ResourceView));
    EXPECT_FALSE(GpuObjectTags{Tag::TextureView}.HasFlag(Tag::Resource));
    EXPECT_EQ(format_as(Tag::PipelineCache), "PipelineCache");
    EXPECT_EQ(format_as(Tag::GraphicsCmdEncoder), "GraphicsCmdEncoder");
    EXPECT_EQ(format_as(Tag::ComputeCmdEncoder), "ComputeCmdEncoder");
    EXPECT_FALSE(GpuDeviceCapabilities{}.CanRetainParameterBindings);
}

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
    EXPECT_EQ(acquired.Status, SwapChainResultCode::Error);
    EXPECT_FALSE(acquired.BackBuffer);
    EXPECT_EQ(acquired.BackBufferIndex, std::numeric_limits<uint32_t>::max());
    EXPECT_EQ(static_cast<int32_t>(SwapChainStatus::DeviceLost), 6);
    EXPECT_EQ(static_cast<int32_t>(SwapChainStatus::Unsupported), 7);
    const SwapChainDescriptor desc{};
    EXPECT_TRUE(desc.Vsync);
    EXPECT_FALSE(desc.HdrMetadata);
    EXPECT_FALSE(desc.D3D12.has_value());
    EXPECT_FALSE(desc.Vulkan.has_value());
    EXPECT_EQ(format_as(desc.Format), "BT709_G22_8BIT");
    EXPECT_EQ(GetBindingRegisterClass(BindingKind::Sampler), BindingRegisterClass::Sampler);
}
TEST(GpuContract, InvalidDisplayMeasurementsAllowHostFallback) {
    DisplayDescriptor desc{.MinLuminance = -1, .MaxLuminance = 200, .MaxFullFrameLuminance = 900, .SdrWhiteLevelNits = 203};
    desc.Sanitize();
    EXPECT_EQ(desc.MaxLuminance, 0);
    EXPECT_EQ(desc.MinLuminance, 0);
    EXPECT_EQ(desc.MaxFullFrameLuminance, 0);
    EXPECT_EQ(desc.WhitePoint.X, 0.3127f);
    EXPECT_EQ(desc.SdrWhiteLevelNits, 203);
    desc.MaxLuminance = 1000;
    desc.Sanitize();
    EXPECT_EQ(desc.MaxLuminance, 1000);
    auto metadata = desc.MakeHdr10Metadata(0, 0);
    EXPECT_TRUE(metadata.IsValid());
    EXPECT_EQ(metadata.MaxContentLightLevel, 1000);
    EXPECT_EQ(metadata.MaxFrameAverageLightLevel, 203);
    metadata = desc.MakeHdr10Metadata(450, 400);
    EXPECT_EQ(metadata.MaxContentLightLevel, 400);
    EXPECT_EQ(metadata.MaxFrameAverageLightLevel, 400);
}

TEST(GpuContract, Hdr10MetadataRejectsInvalidChromaticityAndLuminance) {
    HdrMetadataDescriptor metadata{};
    EXPECT_TRUE(metadata.IsValid());
    metadata.WhitePoint.Y = 1.1f;
    EXPECT_FALSE(metadata.IsValid());
    metadata.WhitePoint.Y = 0.329f;
    metadata.MaxMasteringLuminance = 1000;
    metadata.MinMasteringLuminance = 1001;
    EXPECT_FALSE(metadata.IsValid());
    metadata.MinMasteringLuminance = 0;
    metadata.MaxFrameAverageLightLevel = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(metadata.IsValid());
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

TEST(GpuContract, CapabilityValueAndTableRoundTripAndRejectMismatches) {
    static_assert(sizeof(CapabilityValue) == 16);
    static_assert(std::is_standard_layout_v<CapabilityValue>);
    static_assert(std::is_trivially_copyable_v<CapabilityValue>);

    EXPECT_FALSE(CapabilityValue{});
    EXPECT_FALSE(CapabilityValue{}.TryAs<bool>().has_value());
    EXPECT_EQ(CapabilityValue{}.ValueOr<uint32_t>(7), 7u);

    const auto b = CapabilityValue::From(true);
    EXPECT_TRUE(b);
    EXPECT_EQ(b.TryAs<bool>(), std::optional<bool>{true});
    EXPECT_FALSE(b.TryAs<uint64_t>().has_value());

    const auto u = CapabilityValue::From<uint64_t>(uint64_t{std::numeric_limits<uint32_t>::max()} + 1);
    EXPECT_EQ(u.TryAs<uint64_t>(), std::optional<uint64_t>{uint64_t{std::numeric_limits<uint32_t>::max()} + 1});
    EXPECT_FALSE(u.TryAs<uint32_t>().has_value());
    EXPECT_FALSE(u.TryAs<int64_t>().has_value());

    const auto s = CapabilityValue::From<int32_t>(-42);
    EXPECT_EQ(s.TryAs<int32_t>(), std::optional<int32_t>{-42});
    EXPECT_FALSE(s.TryAs<uint32_t>().has_value());
    EXPECT_FALSE(CapabilityValue::From<int64_t>(-200).TryAs<int8_t>().has_value());

    const auto f = CapabilityValue::From<float>(2.5f);
    EXPECT_EQ(f.TryAs<float>(), std::optional<float>{2.5f});
    EXPECT_EQ(f.TryAs<double>(), std::optional<double>{2.5});
    EXPECT_FALSE(f.TryAs<uint32_t>().has_value());

    const ResolveModes modes = ResolveMode::Average | ResolveMode::Min;
    const auto mask = CapabilityValue::From(modes);
    EXPECT_EQ(mask.TryAs<ResolveModes>(), std::optional<ResolveModes>{modes});
    EXPECT_FALSE(mask.TryAs<bool>().has_value());

    CapabilityTable table;
    EXPECT_EQ(table.Get(capabilities::BufferCopyOffsetAlignment), 1u);
    table.Set(capabilities::MaxBufferSize, 1024);  // Checks literal int -> uint64_t deduction.
    table.Set(capabilities::DepthResolveModes, modes);
    EXPECT_EQ(table.Get(capabilities::MaxBufferSize), 1024u);
    EXPECT_EQ(table.Get(capabilities::DepthResolveModes), modes);
    EXPECT_EQ(table.Query(string{"radray.gpu.cap.max_buffer_size"}).TryAs<uint64_t>(), std::optional<uint64_t>{1024});
    table.Set(capabilities::MaxBufferSize, 4096);
    EXPECT_EQ(table.Get(capabilities::MaxBufferSize), 4096u);
    EXPECT_FALSE(table.Query("radray.gpu.cap.nonexistent"));
}

}  // namespace radray::gpu
