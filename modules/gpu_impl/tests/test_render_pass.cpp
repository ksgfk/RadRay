#include "gpu_test_fixture.h"

#include <gtest/gtest.h>
#include <radray/gpu/capabilities.h>
#include <radray/gpu/types.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/viewport.h>
#include <radray/nullable.h>

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <magic_enum/magic_enum.hpp>
#ifdef RADRAY_ENABLE_VULKAN
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/backend/vulkan_render_pass.h>
#include <vulkan/vulkan_core.h>
#include <radray/gpu_impl/rhi_validation.h>
#include <radray/scope_guard.h>
#endif

namespace radray::gpu {
namespace {

constexpr uint32_t Size = 4;
constexpr uint32_t DrawPushId = 0;

// Push block of data/graphics.hlsl.
struct DrawData {
    std::array<float, 4> Color;
    float Depth;
};

struct Target {
    unique_ptr<Texture> Image;
    unique_ptr<TextureView> View;
};

Target CreateRenderTarget(Device& device, uint32_t size, TextureFormat format, TextureUses usage, TextureViewUsage viewUsage) {
    Target target;
    target.Image = device.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = size, .Height = size, .DepthOrArraySize = 1, .MipLevels = 1,
                                         .SampleCount = 1, .Format = format, .Usage = usage})
                       .Unwrap();
    target.View = device.CreateTextureView({target.Image.get(), TextureDimension::Dim2D, format, {0, 1, 0, 1}, viewUsage}).Unwrap();
    return target;
}

class RenderPassTest : public test::BackendTest {
protected:
    Target CreateTarget(TextureFormat format, TextureUses usage, TextureViewUsage viewUsage) {
        return CreateRenderTarget(GetDevice(), Size, format, usage, viewUsage);
    }

    Target CreateColorTarget() {
        return CreateTarget(TextureFormat::RGBA8_UNORM, TextureUse::RenderTarget | TextureUse::CopySource, TextureViewUsage::RenderTarget);
    }

    struct Pipeline {
        unique_ptr<Shader> VS, PS;
        unique_ptr<PipelineLayout> Layout;
        unique_ptr<GraphicsPipelineState> State;
    };

    Pipeline CreateSolidPipeline(std::optional<DepthStencilState> depth, Nullable<PipelineCache*> cache = nullptr, VertexInputState input = {}) {
        auto& device = GetDevice();
        Pipeline pipeline;
        pipeline.VS = test::LoadShader(device, "graphics", "FullscreenVS", ShaderStage::Vertex).Unwrap();
        pipeline.PS = test::LoadShader(device, "graphics", "SolidPS", ShaderStage::Pixel).Unwrap();
        const PushConstantDescriptor push{.PushId = DrawPushId, .Size = sizeof(DrawData), .Stages = ShaderStage::Graphics,
                                          .D3D12 = PushConstantDescriptor::D3D12Location{0, 0},
                                          .Vulkan = PushConstantDescriptor::VulkanLocation{0}};
        pipeline.Layout = device.CreatePipelineLayout({{}, std::span{&push, 1}}).Unwrap();
        auto primitive = PrimitiveState::Default();
        primitive.Cull = CullMode::None;
        primitive.UnclippedDepth = false;
        const auto color = ColorTargetState::Default(TextureFormat::RGBA8_UNORM);
        pipeline.State = device.CreateGraphicsPipelineState({.PipelineLayout = pipeline.Layout.get(),
                                                             .VS = ShaderEntry{pipeline.VS.get(), "FullscreenVS"},
                                                             .PS = ShaderEntry{pipeline.PS.get(), "SolidPS"},
                                                             .VertexInput = input,
                                                             .Primitive = primitive,
                                                             .DepthStencil = depth,
                                                             .MultiSample = MultiSampleState::Default(),
                                                             .ColorTargets = std::span{&color, 1},
                                                             .Cache = cache})
                             .Unwrap();
        return pipeline;
    }

    static void Draw(GraphicsCommandEncoder& encoder, const DrawData& data) {
        EXPECT_TRUE(encoder.SetPushConstants(DrawPushId, 0, test::AsBytes(data)));
        encoder.Draw(3, 1, 0, 0);
    }

    static void SetFullViewport(GraphicsCommandEncoder& encoder) {
        encoder.SetViewport({0, 0, float(Size), float(Size), 0, 1});
        encoder.SetScissor({0, 0, Size, Size});
    }

    static vector<uint32_t> Fill(uint32_t texel) { return vector<uint32_t>(Size * Size, texel); }

    vector<uint32_t> ReadColor(Texture& texture) {
        return test::FromBytes<uint32_t>(test::ReadTexture(GetDevice(), texture, TextureSyncState::RenderTarget()));
    }
};

#ifdef RADRAY_ENABLE_VULKAN
TEST_P(RenderPassTest, ReportsPixelLocalUsageAndNativeTiledSupport) {
    auto& device = GetDevice();
    const auto format = TextureFormat::RGBA8_UNORM;
    const auto support = device.QueryTextureSupport({TextureDimension::Dim2D, format, TextureUse::PixelLocal});
    EXPECT_TRUE(support.Supported);
    if (device.GetBackend() == GpuBackend::D3D12) {
        EXPECT_FALSE(device.GetCapability(capabilities::SupportsNativeTiledPass));
        EXPECT_EQ(vulkan::RenderPassLayoutVulkan::QuerySupport(device, {.Subpasses = {{}}}).Status, vulkan::RenderPassStatusVulkan::Unsupported);
        auto recording = test::BeginRecording(device);
        EXPECT_FALSE(vulkan::BeginRenderPassVulkan(*recording.Commands, {.Width = Size, .Height = Size}, {}));
        EXPECT_FALSE(vulkan::CreateGraphicsPipelineStateVulkan(device, {}, {}));
        EXPECT_EQ(TakeRhiValidationErrors(), 2u);
        recording.Commands->End();
    }
}

class VulkanRenderPassTest : public test::GpuTest {};

TEST_F(VulkanRenderPassTest, ReservationSurvivesEvictionAndTransfersLifetimeToTheCommand) {
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto ext = device->GetExtension<VulkanExtension>();
    ASSERT_TRUE(ext);
    auto* native = static_cast<vulkan::DeviceVulkan*>(detail::UnwrapValidationObject(device.Get()).Get());
    auto target = CreateRenderTarget(*device, Size, TextureFormat::RGBA8_UNORM,
                                     TextureUse::RenderTarget | TextureUse::CopySource, TextureViewUsage::RenderTarget);
    RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {{0, 1, 0, 1}}};
    const RenderPassBeginDescriptor scope{.Colors = {&color, 1}, .Width = Size, .Height = Size};
    auto reserved = ext->PrepareRenderPass(scope).Release();
    ASSERT_TRUE(reserved);
    color.Load = LoadAction::DontCare;
    ASSERT_TRUE(ext->PrepareRenderPass(scope));
    // Evict the now idle alternative, prevent new render passes, and leave room for the framebuffer.
    native->RenderPassCache->SetBudget({.RenderPasses = 0, .Framebuffers = 1, .IdleRenderPasses = 0, .IdleFramebuffers = 0});
    EXPECT_FALSE(ext->PrepareRenderPass(scope));

    auto recording = test::BeginRecording(*device);
    auto* cmd = recording.Commands.get();
    test::Barrier(*cmd, {MakeTextureBarrier(target.Image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget())});
    {
        auto& create = native->Ftb.vkCreateRenderPass2;
        const auto saved = create;
        auto restore = MakeScopeGuard([&] { create = saved; });
        create = +[](VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*, VkRenderPass*) {
            ADD_FAILURE() << "reserved recording must never fall back to creating a render pass";
            return VK_ERROR_INITIALIZATION_FAILED;
        };
        EXPECT_FALSE(ext->BeginRenderPass(cmd, scope, *reserved));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        color.Load = LoadAction::Clear;
        auto encoder = ext->BeginRenderPass(cmd, scope, *reserved);
        ASSERT_TRUE(encoder);
        EXPECT_FALSE(ext->BeginRenderPass(cmd, scope, *reserved));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        reserved.Reset();
        native->RenderPassCache->Trim();
        cmd->EndRenderPass(encoder.Release());
    }
    target.View->Destroy();
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    EXPECT_TRUE(target.View->IsValid());
    test::SubmitAndWait(*device, recording);
    EXPECT_EQ(test::FromBytes<uint32_t>(test::ReadTexture(*device, *target.Image, TextureSyncState::RenderTarget())),
              vector<uint32_t>(Size * Size, 0xff00ff00));
}

TEST_F(VulkanRenderPassTest, ReservationRejectsForeignDevicesInvalidViewsAndCommands) {
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    auto other = OpenDevice(GpuBackend::Vulkan, 1, false);
    if (!other) return;
    const auto ext = device->GetExtension<VulkanExtension>();
    const auto raw = other->GetExtension<VulkanExtension>();
    ASSERT_TRUE(ext && raw);
    auto target = CreateRenderTarget(*device, Size, TextureFormat::RGBA8_UNORM, TextureUse::RenderTarget, TextureViewUsage::RenderTarget);
    auto foreign = CreateRenderTarget(*other, Size, TextureFormat::RGBA8_UNORM, TextureUse::RenderTarget, TextureViewUsage::RenderTarget);
    const RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {}};
    const RenderPassColorAttachment otherColor{foreign.View.get(), LoadAction::Clear, StoreAction::Store, {}};
    const RenderPassBeginDescriptor scope{.Colors = {&color, 1}, .Width = Size, .Height = Size};
    const RenderPassBeginDescriptor foreignScope{.Colors = {&otherColor, 1}, .Width = Size, .Height = Size};
    auto invalid = scope;
    invalid.RenderArea = Rect{1, 0, Size, Size};
    EXPECT_FALSE(ext->PrepareRenderPass(invalid));
    EXPECT_FALSE(ext->PrepareRenderPass(foreignScope));
    EXPECT_EQ(TakeRhiValidationErrors(), 2u);
    EXPECT_FALSE(ext->PrepareRenderPass({}));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    auto pass = ext->PrepareRenderPass(scope);
    auto otherPass = raw->PrepareRenderPass(foreignScope);
    ASSERT_TRUE(pass && otherPass);
    auto recording = test::BeginRecording(*device);
    auto second = test::BeginRecording(*other);
    EXPECT_FALSE(ext->BeginRenderPass(second.Commands.get(), scope, *pass));
    EXPECT_FALSE(ext->BeginRenderPass(recording.Commands.get(), invalid, *pass));
    EXPECT_EQ(TakeRhiValidationErrors(), 2u);
    EXPECT_FALSE(ext->BeginRenderPass(recording.Commands.get(), scope, *otherPass));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    EXPECT_FALSE(raw->BeginRenderPass(second.Commands.get(), foreignScope, *pass));
    EXPECT_FALSE(ext->BeginRenderPass(nullptr, scope, *pass));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    auto mismatched = otherColor;
    mismatched.Load = LoadAction::DontCare;
    auto otherKey = foreignScope;
    otherKey.Colors = {&mismatched, 1};
    EXPECT_FALSE(raw->BeginRenderPass(second.Commands.get(), otherKey, *otherPass));
    auto valid = raw->BeginRenderPass(second.Commands.get(), foreignScope, *otherPass);
    ASSERT_TRUE(valid);
    second.Commands->EndRenderPass(valid.Release());
    recording.Commands->End();
    second.Commands->End();
    EXPECT_FALSE(ext->BeginRenderPass(recording.Commands.get(), scope, *pass));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    target.View->Destroy();
    EXPECT_FALSE(ext->PrepareRenderPass(scope));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
}

TEST_F(VulkanRenderPassTest, CompilesAndOwnsDependenciesPreserveAndCompatibilityKeys) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    RenderPassDescriptionVulkan desc;
    const AttachmentVulkan attachment{.Format = TextureFormat::RGBA8_UNORM, .Load = LoadAction::Clear};
    desc.Attachments.assign(4, attachment);
    desc.Subpasses = {
        {.Colors = {{0}, {1}}},
        {.Colors = {{2}}, .Inputs = {{1}}},
        {.Colors = {{3}}, .Inputs = {{0}, {}, {2}}}};
    desc.Subpasses[2].Inputs[1].StencilLayout = VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL;
    const auto layout = RenderPassLayoutVulkan::Create(*device, desc).Release();
    ASSERT_TRUE(layout);
    auto manual = layout->GetDesc();
    EXPECT_FALSE(manual.Subpasses[2].Inputs[1].StencilLayout);
    EXPECT_EQ(manual.Subpasses[1].Preserve, vector<uint32_t>{0});
    EXPECT_EQ(manual.Subpasses[2].Inputs[1].Attachment, VK_ATTACHMENT_UNUSED);
    EXPECT_EQ(layout->GetSignature(0).Colors.size(), 2u);
    EXPECT_TRUE(std::ranges::any_of(manual.Dependencies, [](const auto& d) {
        return d.Source == 0 && d.Destination == 2 && (d.DstAccess & VK_ACCESS_INPUT_ATTACHMENT_READ_BIT);
    }));
    manual.Mode = DependencyModeVulkan::Manual;
    auto same = RenderPassLayoutVulkan::Create(*device, manual).Release();
    ASSERT_TRUE(same);
    EXPECT_EQ(&same->GetPass(), &layout->GetPass());
    auto broken = manual;
    broken.Subpasses[1].Preserve.clear();
    EXPECT_EQ(RenderPassLayoutVulkan::QuerySupport(*device, broken).Status, RenderPassStatusVulkan::Invalid);
    broken = manual;
    broken.Dependencies.clear();
    EXPECT_EQ(RenderPassLayoutVulkan::QuerySupport(*device, broken).Status, RenderPassStatusVulkan::Invalid);
    broken = manual;
    broken.Subpasses[2].Inputs[0].Attachment = 4;
    EXPECT_EQ(RenderPassLayoutVulkan::QuerySupport(*device, broken).Status, RenderPassStatusVulkan::Invalid);
    broken = manual;
    broken.Subpasses[0].Preserve.push_back(0);
    EXPECT_EQ(RenderPassLayoutVulkan::QuerySupport(*device, broken).Status, RenderPassStatusVulkan::Invalid);
    desc.Attachments[0].Store = StoreAction::Discard;
    auto compatible = RenderPassLayoutVulkan::Create(*device, desc).Release();
    ASSERT_TRUE(compatible);
    EXPECT_NE(&compatible->GetPass(), &layout->GetPass());
    EXPECT_EQ(compatible->GetCompatibilityKey(), layout->GetCompatibilityKey());
    EXPECT_EQ((SubpassTargetVulkan{layout, 0}), (SubpassTargetVulkan{compatible, 0}));
    EXPECT_NE((SubpassTargetVulkan{layout, 0}), (SubpassTargetVulkan{layout, 1}));
    desc.Subpasses.clear();
    EXPECT_EQ(layout->GetDesc().Subpasses.size(), 3u);
}

TEST_F(VulkanRenderPassTest, PipelineTargetsPreserveReadOnlyPermissionsAndInputAspects) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    RenderPassDescriptionVulkan desc{
        .Attachments = {{.Format = TextureFormat::D32_FLOAT_S8_UINT, .Load = LoadAction::Load, .StencilLoad = LoadAction::Load, .Initial = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, .Final = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}},
        .Subpasses = {{.DepthStencil = {0}}}};
    const auto write = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    desc.Subpasses[0].DepthStencil.Layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    const auto read = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    EXPECT_EQ(write->GetCompatibilityKey(), read->GetCompatibilityKey());
    EXPECT_NE((SubpassTargetVulkan{write, 0}), (SubpassTargetVulkan{read, 0}));

    desc.Subpasses = {{.Inputs = {{.Attachment = 0, .Aspects = TextureAspect::Depth}}}};
    const auto depth = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    desc.Subpasses[0].Inputs[0].Aspects = TextureAspect::Stencil;
    const auto stencil = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    EXPECT_EQ(depth->GetCompatibilityKey(), stencil->GetCompatibilityKey());
    EXPECT_NE((SubpassTargetVulkan{depth, 0}), (SubpassTargetVulkan{stencil, 0}));
}

TEST_F(VulkanRenderPassTest, ValidatesInputsTransientUsageAndExplicitDependencyScopes) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto format = TextureFormat::RGBA8_UNORM;
    const TextureDescriptor inputOnly{.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = TextureUse::PixelLocal};
    auto image = device->CreateTexture(inputOnly).Unwrap();
    EXPECT_EQ(image->GetDesc().Usage, TextureUse::PixelLocal);
    EXPECT_EQ(GetTextureUsageVulkan(*image), VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
    auto view = device->CreateTextureView({image.get(), inputOnly.Dim, format, {0, 1, 0, 1}, TextureViewUsage::PixelLocal, TextureLayout::Common}).Unwrap();
    EXPECT_EQ(GetViewUsageVulkan(*view), VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
    EXPECT_EQ(GetInputLayoutVulkan(*view), VK_IMAGE_LAYOUT_GENERAL);
    EXPECT_EQ(view->GetDesc().Usage, TextureViewUsage::PixelLocal);
    EXPECT_EQ(view->GetDesc().PixelLocalLayout, TextureLayout::Common);
    auto transient = inputOnly;
    transient.Usage |= TextureUse::RenderTarget;
    transient.Hints = ResourceHint::Memoryless;
    auto attachment = device->CreateTexture(transient).Unwrap();
    EXPECT_TRUE(GetTextureUsageVulkan(*attachment) & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);
    transient.Usage |= TextureUse::CopySource;
    EXPECT_FALSE(device->CreateTexture(transient));
    EXPECT_FALSE(device->CreateTextureView({image.get(), inputOnly.Dim, format, {0, 1, 0, 1}, TextureViewUsage::PixelLocal, TextureLayout::RenderTarget}));
    EXPECT_FALSE(device->CreateTextureView({image.get(), inputOnly.Dim, format, {0, 1, 0, 1}, TextureViewUsage::PixelLocal}));
    EXPECT_FALSE(device->CreateTextureView({attachment.get(), inputOnly.Dim, format, {0, 1, 0, 1}, TextureViewUsage::RenderTarget, TextureLayout::Common}));
    EXPECT_EQ(TakeRhiValidationErrors(), 4u);
    const auto status = [&](const RenderPassDescriptionVulkan& desc) { return RenderPassLayoutVulkan::QuerySupport(*device, desc).Status; };
    RenderPassDescriptionVulkan input{.Attachments = {{.Format = format}}, .Subpasses = {{.Inputs = {{0}}}}};
    EXPECT_EQ(status(input), RenderPassStatusVulkan::Invalid);
    input.Attachments[0].Load = LoadAction::Load;
    EXPECT_EQ(status(input), RenderPassStatusVulkan::Invalid);
    input.Attachments[0].Initial = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    EXPECT_EQ(status(input), RenderPassStatusVulkan::Supported);
    input.Subpasses.front().Inputs.front().Aspects = TextureAspect::Depth;
    EXPECT_EQ(status(input), RenderPassStatusVulkan::Invalid);
    input.Subpasses = {{.Preserve = {0}}};
    EXPECT_EQ(status(input), RenderPassStatusVulkan::Invalid);
    input.Subpasses = {{.Colors = {{}, {0}}}, {.Inputs = {{0}}}};
    input.Dependencies = {{0, 1, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT}};
    EXPECT_EQ(status(input), RenderPassStatusVulkan::Invalid);
    input.Dependencies = {{0, 1, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT}};
    EXPECT_EQ(status(input), RenderPassStatusVulkan::Invalid);
    input.Dependencies = {{1, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT}};
    EXPECT_EQ(status(input), RenderPassStatusVulkan::Invalid);
    input.Dependencies = {{0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT}};
    EXPECT_EQ(status(input), RenderPassStatusVulkan::Invalid);
    input.Dependencies = {{0, 1, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                           VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT}};
    const auto layout = RenderPassLayoutVulkan::Create(*device, input).Unwrap();
    EXPECT_TRUE(layout->CoversDependency(input.Dependencies[0]));
    EXPECT_EQ(layout->GetSignature(0).Colors[0], TextureFormat::UNKNOWN);
    EXPECT_EQ(layout->GetSignature(0).Colors[1], format);
}

TEST_F(VulkanRenderPassTest, TransfersAnInputOnlyDepthImageWithoutDepthTargetUsage) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto format = TextureFormat::D32_FLOAT;
    const auto usage = TextureUse::CopyDestination | TextureUse::CopySource | TextureUse::PixelLocal;
    if (!device->QueryTextureSupport({TextureDimension::Dim2D, format, usage}).Supported) GTEST_SKIP() << "no input-only depth images";
    RenderPassDescriptionVulkan desc{
        .Attachments = {{.Format = format, .Load = LoadAction::Load, .Initial = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .Final = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL}},
        .Subpasses = {{.Inputs = {{0}}}}};
    auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    const auto& input = layout->GetDesc().Subpasses[0].Inputs[0];
    EXPECT_EQ(input.Layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    EXPECT_TRUE(layout->GetAttachmentUse(0).Input);
    auto image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = Size, .Height = Size, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = usage}).Unwrap();
    auto view = device->CreateTextureView({image.get(), TextureDimension::Dim2D, format, {0, 1, 0, 1}, TextureViewUsage::PixelLocal, TextureLayout::ShaderRead}).Unwrap();
    const vector<float> values(Size * Size, 0.375f);
    test::UploadTexture(*device, *image, TextureSyncState::Undefined(), std::as_bytes(std::span{values}));
    const BoundAttachmentVulkan bound{view.get()};
    const RenderPassInstanceVulkan instance{layout, {&bound, 1}};
    auto recording = test::BeginRecording(*device);
    auto pass = BeginRenderPassVulkan(*recording.Commands, {.Width = Size, .Height = Size}, instance).Unwrap();
    recording.Commands->EndRenderPass(std::move(pass));
    test::SubmitAndWait(*device, recording);
    EXPECT_EQ(test::FromBytes<float>(test::ReadTexture(*device, *image, TextureSyncState::CopySource())), values);
}

TEST_F(VulkanRenderPassTest, MultiviewClearsEachLayerOnFirstUseAndAcceptsOnlyDeclaredSelfBarriers) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto format = TextureFormat::RGBA8_UNORM;
    RenderPassDescriptionVulkan desc;
    desc.Attachments = {{.Format = format, .Load = LoadAction::Clear}};
    desc.Subpasses = {{.Colors = {{0}}, .ViewMask = 3}, {.Colors = {{0}}, .ViewMask = 6}};
    desc.CorrelatedViewMasks = {7};
    const SubpassDependencyVulkan barrier{0, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_VIEW_LOCAL_BIT};
    desc.Dependencies = {barrier};
    if (RenderPassLayoutVulkan::QuerySupport(*device, desc).Status == RenderPassStatusVulkan::Unsupported) GTEST_SKIP() << "multiview unavailable";
    auto invalid = desc;
    invalid.Dependencies[0].ViewOffset = 1;
    EXPECT_EQ(RenderPassLayoutVulkan::QuerySupport(*device, invalid).Status, RenderPassStatusVulkan::Invalid);
    invalid = desc;
    invalid.CorrelatedViewMasks = {3, 1};
    EXPECT_EQ(RenderPassLayoutVulkan::QuerySupport(*device, invalid).Status, RenderPassStatusVulkan::Invalid);
    invalid = desc;
    invalid.Subpasses[1] = {.Inputs = {{0}}, .ViewMask = 6};
    EXPECT_EQ(RenderPassLayoutVulkan::QuerySupport(*device, invalid).Status, RenderPassStatusVulkan::Invalid);
    auto layout = RenderPassLayoutVulkan::Create(*device, desc).Release();
    ASSERT_TRUE(layout);
    auto image = device->CreateTexture({.Dim = TextureDimension::Dim2DArray, .Width = Size, .Height = Size, .DepthOrArraySize = 3, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = TextureUse::RenderTarget | TextureUse::CopySource}).Unwrap();
    auto view = device->CreateTextureView({image.get(), TextureDimension::Dim2DArray, format, {0, 3, 0, 1}, TextureViewUsage::RenderTarget}).Unwrap();
    const BoundAttachmentVulkan bound{view.get(), {.color = {.float32 = {1, 0, 0, 1}}}};
    const RenderPassInstanceVulkan pass{layout, {&bound, 1}};
    auto recording = test::BeginRecording(*device);
    auto encoder = BeginRenderPassVulkan(*recording.Commands, {.Width = Size, .Height = Size}, pass).Unwrap();
    if (device->GetCapability(capabilities::TimestampQueries) && test::DirectQueue(*device).GetTimestampValidBits()) {
        auto one = device->CreateQueryPool({.Count = 1}).Unwrap();
        recording.Commands->WriteTimestamp({one.get(), QueryPipelineStage::Top, 0});
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
    EXPECT_TRUE(SubpassBarrierVulkan(*encoder, barrier));
    auto wrong = barrier;
    wrong.DstAccess = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    EXPECT_FALSE(SubpassBarrierVulkan(*encoder, wrong));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    EXPECT_FALSE(IsSubpassValidVulkan(*encoder));
    EXPECT_FALSE(NextSubpassVulkan(*encoder));
    EXPECT_EQ(TakeRhiValidationErrors(), 0u);
    recording.Commands->EndRenderPass(std::move(encoder));
    recording.Commands->End();
    auto validRecording = test::BeginRecording(*device);
    encoder = BeginRenderPassVulkan(*validRecording.Commands, {.Width = Size, .Height = Size}, pass).Unwrap();
    EXPECT_TRUE(NextSubpassVulkan(*encoder));
    EXPECT_TRUE(IsSubpassValidVulkan(*encoder, 1));
    EXPECT_FALSE(NextSubpassVulkan(*encoder));
    EXPECT_FALSE(IsSubpassValidVulkan(*encoder));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    validRecording.Commands->EndRenderPass(std::move(encoder));
    test::SubmitAndWait(*device, validRecording);
    for (uint32_t layer = 0; layer < 3; ++layer) {
        const auto pixels = test::FromBytes<uint32_t>(test::ReadTexture(*device, *image, TextureSyncState::RenderTarget(), layer));
        EXPECT_EQ(pixels, vector<uint32_t>(Size * Size, 0xff0000ffu));
    }
}

TEST_F(VulkanRenderPassTest, ResolvesColorAndDepthAndReusesTheResolvedColor) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto color = TextureFormat::RGBA8_UNORM;
    const auto depth = TextureFormat::D32_FLOAT;
    RenderPassDescriptionVulkan desc;
    desc.Attachments = {
        {.Format = color, .Samples = 4, .Load = LoadAction::Clear, .Store = StoreAction::Discard},
        {.Format = color, .Load = LoadAction::DontCare},
        {.Format = depth, .Samples = 4, .Load = LoadAction::Clear, .Store = StoreAction::Discard, .Final = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL},
        {.Format = depth, .Final = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
    desc.Subpasses = {
        {.Colors = {{0}}, .Resolves = {{1}}, .DepthStencil = {2}, .DepthStencilResolve = {3}, .DepthResolve = ResolveMode::SampleZero},
        {.Colors = {{1}}}};
    if (RenderPassLayoutVulkan::QuerySupport(*device, desc).Status == RenderPassStatusVulkan::Unsupported) GTEST_SKIP() << "4x depth resolve unavailable";
    auto layout = RenderPassLayoutVulkan::Create(*device, desc).Release();
    ASSERT_TRUE(layout);
    array<Target, 4> images;
    vector<BoundAttachmentVulkan> bindings;
    for (uint32_t i = 0; i < images.size(); ++i) {
        const auto& a = desc.Attachments[i];
        const auto usage = i < 2 ? TextureUse::RenderTarget : TextureUse::DepthStencilWrite;
        images[i].Image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = Size, .Height = Size, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = a.Samples, .Format = a.Format, .Usage = a.Samples > 1 ? TextureUses{usage} : usage | TextureUse::CopySource}).Unwrap();
        images[i].View = device->CreateTextureView({images[i].Image.get(), TextureDimension::Dim2D, a.Format, {0, 1, 0, 1}, i < 2 ? TextureViewUsage::RenderTarget : TextureViewUsage::DepthWrite}).Unwrap();
        bindings.push_back({images[i].View.get()});
    }
    bindings[0].Clear.color = {.float32 = {0, 1, 0, 1}};
    bindings[2].Clear.depthStencil = {0.5f, 0};
    const RenderPassInstanceVulkan pass{layout, bindings};
    auto recording = test::BeginRecording(*device);
    auto encoder = BeginRenderPassVulkan(*recording.Commands, {.Width = Size, .Height = Size}, pass).Unwrap();
    EXPECT_TRUE(NextSubpassVulkan(*encoder));
    recording.Commands->EndRenderPass(std::move(encoder));
    test::SubmitAndWait(*device, recording);
    EXPECT_EQ(test::FromBytes<uint32_t>(test::ReadTexture(*device, *images[1].Image, TextureSyncState::RenderTarget())),
              vector<uint32_t>(Size * Size, 0xff00ff00u));
    EXPECT_EQ(test::FromBytes<float>(test::ReadTexture(*device, *images[3].Image, TextureSyncState::DepthStencilWrite())),
              vector<float>(Size * Size, 0.5f));
}

class VulkanRenderPassBindingTest : public test::GpuTest, public testing::WithParamInterface<bool> {};

TEST_P(VulkanRenderPassBindingTest, VerifiesFramebufferIdentityAtTheDestinationSlotBeforeDrawing) {
    using namespace vulkan;
    const bool validation = GetParam();
    auto device = OpenDevice(GpuBackend::Vulkan, 1, validation);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto format = TextureFormat::RGBA8_UNORM;
    RenderPassDescriptionVulkan desc;
    desc.Attachments.assign(3, AttachmentVulkan{.Format = format, .Load = LoadAction::Clear});
    desc.Subpasses = {{.Colors = {{0}, {1}}}, {.Colors = {{2}}, .Inputs = {{1}, {0}}}};
    auto layout = RenderPassLayoutVulkan::Create(*device, desc).Release();
    ASSERT_TRUE(layout);
    const array bindings{
        BindingDescriptor{.BindingId = 5, .Kind = BindingKind::Texture, .Stages = ShaderStage::Pixel, .Vulkan = VulkanBindingDescriptor{.Binding = 3, .InputAttachmentIndex = 1}},
        BindingDescriptor{.BindingId = 6, .Kind = BindingKind::Texture, .Stages = ShaderStage::Pixel, .Vulkan = VulkanBindingDescriptor{.Binding = 7, .InputAttachmentIndex = 0}}};
    auto group = device->CreateBindingGroupLayout({bindings}).Unwrap();
    const PipelineLayoutGroupDescriptor grp{0, group.get()};
    const PushConstantDescriptor push{.PushId = DrawPushId, .Size = sizeof(DrawData), .Stages = ShaderStage::Graphics, .Vulkan = PushConstantDescriptor::VulkanLocation{0}};
    auto pipelineLayout = device->CreatePipelineLayout({{&grp, 1}, {&push, 1}}).Unwrap();
    auto vs = test::LoadShader(*device, "graphics", "FullscreenVS", ShaderStage::Vertex).Unwrap();
    auto ps = test::LoadShader(*device, "graphics", "SolidPS", ShaderStage::Pixel).Unwrap();
    const auto color = ColorTargetState::Default(format);
    const SubpassTargetVulkan target{layout, 1};
    auto primitive = PrimitiveState::Default();
    primitive.UnclippedDepth = false;
    const auto makePipeline = [&](PipelineLayout* selected) {
        return CreateGraphicsPipelineStateVulkan(*device, {.PipelineLayout = selected, .VS = ShaderEntry{vs.get(), "FullscreenVS"}, .PS = ShaderEntry{ps.get(), "SolidPS"}, .Primitive = primitive, .MultiSample = MultiSampleState::Default(), .ColorTargets = {&color, 1}}, target);
    };
    auto pso = makePipeline(pipelineLayout.get()).Unwrap();
    auto otherLayout = device->CreatePipelineLayout({{&grp, 1}, {&push, 1}}).Unwrap();
    auto otherPso = makePipeline(otherLayout.get()).Unwrap();
    if (validation) {
        for (bool multisampled : {false, true}) {
            auto incompatible = bindings;
            if (multisampled)
                incompatible[0].Vulkan->MultisampledInput = true;
            else
                incompatible[0].Vulkan->InputType = VulkanBindingDescriptor::InputAttachmentType::Uint;
            auto wrongGroup = device->CreateBindingGroupLayout({incompatible}).Unwrap();
            const PipelineLayoutGroupDescriptor slot{0, wrongGroup.get()};
            auto wrong = device->CreatePipelineLayout({{&slot, 1}, {&push, 1}}).Unwrap();
            EXPECT_FALSE(makePipeline(wrong.get()));
            EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        }
        auto recording = test::BeginRecording(*device);
        const array<BoundTiledAttachment, 4> tooMany{};
        EXPECT_FALSE(layout->BeginTiledPass(*recording.Commands, {.Width = Size, .Height = Size}, tooMany));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        recording.Commands->End();
    }
    EXPECT_EQ(pso->GetLayout().Get(), pipelineLayout.get());
    array<Target, 3> attachments;
    vector<BoundAttachmentVulkan> bound;
    array<unique_ptr<TextureView>, 2> inputs;
    for (uint32_t i = 0; i < 3; ++i) {
        attachments[i].Image = device->CreateTexture({.Dim = TextureDimension::Dim2DArray, .Width = Size, .Height = Size, .DepthOrArraySize = 2, .MipLevels = 2, .SampleCount = 1, .Format = format, .Usage = TextureUse::RenderTarget | TextureUse::PixelLocal}).Unwrap();
        attachments[i].View = device->CreateTextureView({attachments[i].Image.get(), TextureDimension::Dim2DArray, format, {0, 1, 0, 1}, TextureViewUsage::RenderTarget}).Unwrap();
        bound.push_back({attachments[i].View.get()});
        if (i < 2) inputs[i] = device->CreateTextureView({attachments[i].Image.get(), TextureDimension::Dim2DArray, format, {0, 1, 0, 1}, TextureViewUsage::PixelLocal, TextureLayout::ShaderRead}).Unwrap();
    }
    auto mip = device->CreateTextureView({attachments[0].Image.get(), TextureDimension::Dim2DArray, format, {0, 1, 1, 1}, TextureViewUsage::PixelLocal, TextureLayout::ShaderRead}).Unwrap();
    auto layer = device->CreateTextureView({attachments[0].Image.get(), TextureDimension::Dim2DArray, format, {1, 1, 0, 1}, TextureViewUsage::PixelLocal, TextureLayout::ShaderRead}).Unwrap();
    auto general = device->CreateTextureView({attachments[0].Image.get(), TextureDimension::Dim2DArray, format, {0, 1, 0, 1}, TextureViewUsage::PixelLocal, TextureLayout::Common}).Unwrap();
    const RenderPassInstanceVulkan pass{layout, bound};
    enum class Case { Valid,
                      Swapped,
                      Stage,
                      Mip,
                      Layer,
                      Layout,
                      Missing,
                      PushRange,
                      BadIndirect,
                      LayoutSwitch };
    for (auto scenario : {Case::Valid, Case::Swapped, Case::Stage, Case::Mip, Case::Layer, Case::Layout, Case::Missing, Case::PushRange, Case::BadIndirect, Case::LayoutSwitch}) {
        if (!validation && scenario != Case::Valid) continue;
        SCOPED_TRACE(static_cast<int>(scenario));
        auto set = device->CreateShaderParameterSet({group.get()}).Unwrap();
        auto* first = scenario == Case::Swapped ? inputs[1].get() : scenario == Case::Mip  ? mip.get()
                                                                : scenario == Case::Layer  ? layer.get()
                                                                : scenario == Case::Layout ? general.get()
                                                                                           : inputs[0].get();
        ASSERT_TRUE(set->Set(5, 0, first));
        ASSERT_TRUE(set->Set(6, 0, inputs[scenario == Case::Swapped ? 0 : 1].get()));
        auto recording = test::BeginRecording(*device);
        auto encoder = BeginRenderPassVulkan(*recording.Commands, {.Width = Size, .Height = Size}, pass).Unwrap();
        if (scenario != Case::Stage) {
            EXPECT_TRUE(NextSubpassVulkan(*encoder));
        }
        encoder->BindGraphicsPipelineState(pso.get());
        if (scenario == Case::Missing)
            encoder->Draw(3, 1, 0, 0);
        else if (scenario != Case::Stage)
            encoder->BindShaderParameterSet(0, set.get());
        if (scenario == Case::LayoutSwitch) {
            encoder->BindGraphicsPipelineState(otherPso.get());
            encoder->Draw(3, 1, 0, 0);
        }
        const DrawData draw{};
        if (scenario == Case::PushRange) {
            EXPECT_FALSE(encoder->SetPushConstants(DrawPushId, 1, test::AsBytes(draw)));
        }
        if (scenario == Case::BadIndirect) encoder->DrawIndirect(nullptr, 0, 1);
        if (scenario != Case::Valid) {
            // The first error is sticky. Later commands neither reach the driver nor report cascading errors.
            EXPECT_FALSE(encoder->SetPushConstants(DrawPushId, 0, test::AsBytes(draw)));
            encoder->Draw(3, 1, 0, 0);
            encoder->DrawIndexed(3, 1, 0, 0, 0);
            encoder->DrawIndirect(nullptr, 0, 1);
            encoder->DrawIndexedIndirect(nullptr, 0, 1);
        }
        EXPECT_EQ(IsSubpassValidVulkan(*encoder), scenario == Case::Valid);
        EXPECT_EQ(TakeRhiValidationErrors(), validation && scenario != Case::Valid ? 1u : 0u);
        recording.Commands->EndRenderPass(std::move(encoder));
        recording.Commands->End();
    }
}
INSTANTIATE_TEST_SUITE_P(Validation, VulkanRenderPassBindingTest, testing::Bool());
#endif

TEST_P(RenderPassTest, RejectsAttachmentViewFromAnotherDevice) {
    auto target = CreateColorTarget();
    auto other = OpenDevice(GetParam());
    ASSERT_TRUE(other);
    auto recording = test::BeginRecording(*other);
    const RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {}};
    EXPECT_FALSE(recording.Commands->BeginRenderPass({.Colors = std::span{&color, 1}, .Width = Size, .Height = Size}));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    recording.Commands->End();
}

TEST_P(RenderPassTest, PipelineCacheRoundTripOwnsImportedBytes) {
    auto& device = GetDevice();
    auto cache = device.CreatePipelineCache().Unwrap();
    ASSERT_TRUE(CreateSolidPipeline(std::nullopt, cache.get()).State);
    auto bytes = cache->GetData();
    const bool persisted = !bytes.empty();
    if (GetParam() == GpuBackend::Vulkan) {
        ASSERT_TRUE(persisted);
    }
    cache.reset();
    auto imported = device.CreatePipelineCache(bytes).Unwrap();
    std::fill(bytes.begin(), bytes.end(), byte{0xa7});
    bytes.clear();
    bytes.shrink_to_fit();
    ASSERT_TRUE(CreateSolidPipeline(std::nullopt, imported.get()).State);
    EXPECT_EQ(!imported->GetData().empty(), persisted);
    const array invalid{byte{0x37}, byte{0xff}};
    auto fallback = device.CreatePipelineCache(invalid).Unwrap();
    EXPECT_TRUE(CreateSolidPipeline(std::nullopt, fallback.get()).State);
}

TEST_P(RenderPassTest, ClearColorIsStored) {
    auto& device = GetDevice();
    auto target = CreateColorTarget();

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeTextureBarrier(target.Image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget())});
    const RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {{0.0f, 1.0f, 0.0f, 1.0f}}};
    auto encoder = commands.BeginRenderPass({.Colors = std::span{&color, 1}, .Width = Size, .Height = Size}).Unwrap();
    commands.EndRenderPass(std::move(encoder));
    test::SubmitAndWait(device, recording);

    EXPECT_EQ(ReadColor(*target.Image), Fill(0xff00ff00));
}

TEST_P(RenderPassTest, FullscreenTriangleCoversTarget) {
    auto& device = GetDevice();
    auto target = CreateColorTarget();
    auto pipeline = CreateSolidPipeline(std::nullopt);

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeTextureBarrier(target.Image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget())});
    const RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {{0.0f, 0.0f, 0.0f, 1.0f}}};
    auto encoder = commands.BeginRenderPass({.Colors = std::span{&color, 1}, .Width = Size, .Height = Size}).Unwrap();
    encoder->BindGraphicsPipelineState(pipeline.State.get());
    SetFullViewport(*encoder);
    Draw(*encoder, {{1.0f, 0.0f, 0.0f, 1.0f}, 0.5f});
    commands.EndRenderPass(std::move(encoder));
    test::SubmitAndWait(device, recording);

    EXPECT_EQ(ReadColor(*target.Image), Fill(0xff0000ff));
}

TEST_P(RenderPassTest, RejectsVertexSlotsMissingFromThePipelineAndInvalidIndexViews) {
    auto& device = GetDevice();
    auto target = CreateColorTarget();
    auto pipeline = CreateSolidPipeline(std::nullopt);
    auto buffer = device.CreateBuffer({.Size = 256, .Usage = BufferUse::Vertex | BufferUse::Index}).Unwrap();
    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeTextureBarrier(target.Image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget())});
    const RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {}};
    auto encoder = commands.BeginRenderPass({.Colors = {&color, 1}, .Width = Size, .Height = Size}).Unwrap();
    const VertexBufferBinding vertex{0, {buffer.get(), 0, 64}};
    encoder->BindVertexBuffers({&vertex, 1});
    encoder->BindGraphicsPipelineState(pipeline.State.get());
    encoder->BindVertexBuffers({&vertex, 1});
    encoder->BindIndexBuffer({buffer.get(), 1, 2});
    encoder->BindIndexBuffer({buffer.get(), 4, 3});
    encoder->DrawIndexed(3, 1, 0, 0, 0);
    EXPECT_EQ(TakeRhiValidationErrors(), 5u);
    commands.EndRenderPass(std::move(encoder));
    commands.End();
}

TEST_P(RenderPassTest, ValidationRejectsInstanceOverrunsForDirectAndIndexedDraws) {
    auto& device = GetDevice();
    auto target = CreateColorTarget();
    const VertexBufferLayout layout{0, 16, VertexStepMode::Instance};
    auto pipeline = CreateSolidPipeline(std::nullopt, nullptr, {.Buffers = {&layout, 1}});
    auto buffer = device.CreateBuffer({.Size = 256, .Usage = BufferUse::Vertex | BufferUse::Index}).Unwrap();
    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeTextureBarrier(target.Image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget())});
    const RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {}};
    auto encoder = commands.BeginRenderPass({.Colors = {&color, 1}, .Width = Size, .Height = Size}).Unwrap();
    encoder->BindGraphicsPipelineState(pipeline.State.get());
    const VertexBufferBinding instances{0, {buffer.get(), 0, 32}};
    encoder->BindVertexBuffers({&instances, 1});
    encoder->BindIndexBuffer({buffer.get(), 64, 2});
    EXPECT_EQ(TakeRhiValidationErrors(), 0u);
    encoder->Draw(3, 2, 0, 1);
    encoder->DrawIndexed(3, 2, 0, 0, 1);
    encoder->DrawIndexed(3, 2, 0, 0, std::numeric_limits<uint32_t>::max());
    EXPECT_EQ(TakeRhiValidationErrors(), 3u);
    commands.EndRenderPass(std::move(encoder));
    commands.End();
}

TEST_P(RenderPassTest, DirectIndexedDrawReadsTheRequestedMappedRange) {
    auto& device = GetDevice();
    auto target = CreateColorTarget();
    auto pipeline = CreateSolidPipeline(std::nullopt);
    auto indices = device.CreateBuffer({.Size = 8192, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::Index}).Unwrap();
    const array<uint16_t, 3> order{0, 1, 2};
    auto* mapped = static_cast<byte*>(indices->GetMappedData().Get());
    ASSERT_NE(mapped, nullptr);
    std::memcpy(mapped + 4096, order.data(), sizeof(order));
    ASSERT_TRUE(indices->FlushMappedRange({4096, sizeof(order)}));

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeTextureBarrier(target.Image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget()),
                             MakeBufferBarrier(indices.get(), BufferSyncState::HostWrite(), BufferSyncState::Index())});
    const RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {{0.f, 0.f, 0.f, 1.f}}};
    auto encoder = commands.BeginRenderPass({.Colors = std::span{&color, 1}, .Width = Size, .Height = Size}).Unwrap();
    encoder->BindGraphicsPipelineState(pipeline.State.get());
    SetFullViewport(*encoder);
    const DrawData draw{{1.f, 0.f, 0.f, 1.f}, 0.5f};
    ASSERT_TRUE(encoder->SetPushConstants(DrawPushId, 0, test::AsBytes(draw)));
    encoder->BindIndexBuffer({indices.get(), 4, 2});
    encoder->DrawIndexed(3, 1, 2046, 0, 0);
    commands.EndRenderPass(std::move(encoder));
    commands.End();

    CommandBuffer* raw[]{&commands};
    auto& queue = test::DirectQueue(device);
    ASSERT_TRUE(queue.Submit({.CmdBuffers = raw}));
    queue.Wait();
    EXPECT_EQ(ReadColor(*target.Image), Fill(0xff0000ff));
}

TEST_P(RenderPassTest, DepthTestKeepsNearestFragment) {
    auto& device = GetDevice();
    auto target = CreateColorTarget();
    auto depth = CreateTarget(TextureFormat::D32_FLOAT, TextureUse::DepthStencilWrite, TextureViewUsage::DepthWrite);
    auto depthState = DepthStencilState::Default();
    depthState.Format = TextureFormat::D32_FLOAT;
    auto pipeline = CreateSolidPipeline(depthState);

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeTextureBarrier(target.Image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget()),
                             MakeTextureBarrier(depth.Image.get(), TextureSyncState::Undefined(), TextureSyncState::DepthStencilWrite())});
    const RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {{0.0f, 0.0f, 0.0f, 1.0f}}};
    const RenderPassDepthStencilAttachment depthAttachment{.View = depth.View.get(), .DepthLoad = LoadAction::Clear, .DepthStore = StoreAction::Store,
                                                           .Clear = {0.5f, 0}};
    auto encoder = commands.BeginRenderPass({.Colors = std::span{&color, 1}, .DepthStencil = depthAttachment, .Width = Size, .Height = Size}).Unwrap();
    encoder->BindGraphicsPipelineState(pipeline.State.get());
    SetFullViewport(*encoder);
    // Red is behind the cleared depth, green passes and writes depth, blue is behind green.
    Draw(*encoder, {{1.0f, 0.0f, 0.0f, 1.0f}, 0.75f});
    Draw(*encoder, {{0.0f, 1.0f, 0.0f, 1.0f}, 0.25f});
    Draw(*encoder, {{0.0f, 0.0f, 1.0f, 1.0f}, 0.4f});
    commands.EndRenderPass(std::move(encoder));
    test::SubmitAndWait(device, recording);

    EXPECT_EQ(ReadColor(*target.Image), Fill(0xff00ff00));
}

TEST_P(RenderPassTest, CopiedSinglePlaneDepthOccludesOnlyTheNearHalf) {
    auto& device = GetDevice();
    for (auto format : {TextureFormat::D16_UNORM, TextureFormat::D32_FLOAT}) {
        auto color = CreateColorTarget();
        auto source = CreateTarget(format, TextureUse::DepthStencilWrite | TextureUse::CopySource, TextureViewUsage::DepthWrite);
        auto destination = CreateTarget(format, TextureUse::DepthStencilWrite | TextureUse::CopyDestination, TextureViewUsage::DepthWrite);
        auto depthState = DepthStencilState::Default();
        depthState.Format = format;
        auto pipeline = CreateSolidPipeline(depthState);
        auto recording = test::BeginRecording(device);
        auto& commands = *recording.Commands;
        test::Barrier(commands, {MakeTextureBarrier(source.Image.get(), TextureSyncState::Undefined(), TextureSyncState::DepthStencilWrite()),
                                 MakeTextureBarrier(destination.Image.get(), TextureSyncState::Undefined(), TextureSyncState::CopyDest()),
                                 MakeTextureBarrier(color.Image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget())});
        RenderPassDepthStencilAttachment depth{.View = source.View.get(), .DepthLoad = LoadAction::Clear, .DepthStore = StoreAction::Store, .Clear = {1.f, 0}};
        auto clear = commands.BeginRenderPass({.DepthStencil = depth, .Width = Size, .Height = Size}).Unwrap();
        commands.EndRenderPass(std::move(clear));
        depth.Clear.Depth = 0.25f;
        clear = commands.BeginRenderPass({.DepthStencil = depth, .Width = Size, .Height = Size, .RenderArea = Rect{0, 0, Size / 2, Size}}).Unwrap();
        commands.EndRenderPass(std::move(clear));
        test::Barrier(commands, {MakeTextureBarrier(source.Image.get(), TextureSyncState::DepthStencilWrite(), TextureSyncState::CopySource())});
        TextureCopyDescriptor copy{.Destination = destination.Image.get(), .Source = source.Image.get(), .Width = Size / 2, .Height = Size};
        commands.CopyTextureToTexture(copy);
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        copy.Width = Size;
        commands.CopyTextureToTexture(copy);
        test::Barrier(commands, {MakeTextureBarrier(destination.Image.get(), TextureSyncState::CopyDest(), TextureSyncState::DepthStencilWrite())});
        depth.View = destination.View.get();
        depth.DepthLoad = LoadAction::Load;
        const RenderPassColorAttachment attachment{color.View.get(), LoadAction::Clear, StoreAction::Store, {{0, 0, 0, 1}}};
        auto encoder = commands.BeginRenderPass({.Colors = {&attachment, 1}, .DepthStencil = depth, .Width = Size, .Height = Size}).Unwrap();
        encoder->BindGraphicsPipelineState(pipeline.State.get());
        SetFullViewport(*encoder);
        Draw(*encoder, {{1, 0, 0, 1}, 0.5f});
        commands.EndRenderPass(std::move(encoder));
        test::SubmitAndWait(device, recording);
        const auto pixels = ReadColor(*color.Image);
        ASSERT_EQ(pixels.size(), Size * Size);
        for (uint32_t y = 0; y < Size; ++y)
            for (uint32_t x = 0; x < Size; ++x)
                EXPECT_EQ(pixels[y * Size + x], x < Size / 2 ? 0xff000000u : 0xff0000ffu);
    }
}

TEST_P(RenderPassTest, RejectsTextureCopiesOfCombinedDepthStencil) {
    auto& device = GetDevice();
    for (auto format : {TextureFormat::D24_UNORM_S8_UINT, TextureFormat::D32_FLOAT_S8_UINT}) {
        const auto usage = TextureUse::DepthStencilWrite | TextureUse::CopySource | TextureUse::CopyDestination;
        if (!device.QueryTextureSupport({TextureDimension::Dim2D, format, usage}).Supported) continue;
        auto a = CreateTarget(format, usage, TextureViewUsage::DepthWrite);
        auto b = CreateTarget(format, usage, TextureViewUsage::DepthWrite);
        auto recording = test::BeginRecording(device);
        recording.Commands->CopyTextureToTexture({.Destination = b.Image.get(), .Source = a.Image.get(), .Width = Size, .Height = Size});
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        test::SubmitAndWait(device, recording);
    }
}

TEST_P(RenderPassTest, StencilReferenceIsDynamicAndResetsEachPass) {
    auto& device = GetDevice();
    auto target = CreateColorTarget();
    auto stencil = CreateTarget(TextureFormat::D32_FLOAT_S8_UINT, TextureUse::DepthStencilWrite, TextureViewUsage::DepthWrite);
    auto state = DepthStencilState::Default();
    state.Format = TextureFormat::D32_FLOAT_S8_UINT;
    state.DepthTestEnable = state.DepthWriteEnable = false;
    state.Stencil = StencilState::Default();
    state.Stencil->Front.PassOp = state.Stencil->Back.PassOp = StencilOperation::Replace;
    auto writer = CreateSolidPipeline(state);
    state.Stencil->Front.Compare = state.Stencil->Back.Compare = CompareFunction::Equal;
    state.Stencil->Front.PassOp = state.Stencil->Back.PassOp = StencilOperation::Keep;
    auto tester = CreateSolidPipeline(state);

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeTextureBarrier(target.Image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget()),
                             MakeTextureBarrier(stencil.Image.get(), TextureSyncState::Undefined(), TextureSyncState::DepthStencilWrite())});
    RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {{0.0f, 0.0f, 0.0f, 1.0f}}};
    RenderPassDepthStencilAttachment stencilAttachment{.View = stencil.View.get(), .DepthLoad = LoadAction::Clear, .DepthStore = StoreAction::Store,
                                                       .StencilLoad = LoadAction::Clear, .StencilStore = StoreAction::Store, .Clear = {1.0f, 0}};
    auto encoder = commands.BeginRenderPass({.Colors = std::span{&color, 1}, .DepthStencil = stencilAttachment, .Width = Size, .Height = Size}).Unwrap();
    SetFullViewport(*encoder);
    // Writes stencil 7 to the left half only; the right half keeps the cleared 0.
    encoder->SetStencilReference(7);
    encoder->BindGraphicsPipelineState(writer.State.get());
    encoder->SetScissor({0, 0, Size / 2, Size});
    Draw(*encoder, {{1.0f, 0.0f, 0.0f, 1.0f}, 0.5f});
    // Switching pipelines keeps the reference, so green passes on the left.
    encoder->SetScissor({0, 0, Size, Size});
    encoder->BindGraphicsPipelineState(tester.State.get());
    Draw(*encoder, {{0.0f, 1.0f, 0.0f, 1.0f}, 0.5f});
    encoder->SetStencilReference(3);
    Draw(*encoder, {{0.0f, 0.0f, 1.0f, 1.0f}, 0.5f});
    commands.EndRenderPass(std::move(encoder));

    test::Barrier(commands, {MakeTextureBarrier(target.Image.get(), TextureSyncState::RenderTarget(), TextureSyncState::RenderTarget()),
                             MakeTextureBarrier(stencil.Image.get(), TextureSyncState::DepthStencilWrite(), TextureSyncState::DepthStencilWrite())});
    color.Load = LoadAction::Load;
    stencilAttachment.DepthLoad = stencilAttachment.StencilLoad = LoadAction::Load;
    encoder = commands.BeginRenderPass({.Colors = std::span{&color, 1}, .DepthStencil = stencilAttachment, .Width = Size, .Height = Size}).Unwrap();
    SetFullViewport(*encoder);
    // A new pass starts with reference 0, which matches only the right half.
    encoder->BindGraphicsPipelineState(tester.State.get());
    Draw(*encoder, {{1.0f, 1.0f, 1.0f, 1.0f}, 0.5f});
    commands.EndRenderPass(std::move(encoder));
    test::SubmitAndWait(device, recording);

    vector<uint32_t> expected(Size * Size);
    for (uint32_t y = 0; y < Size; ++y) {
        for (uint32_t x = 0; x < Size; ++x) expected[y * Size + x] = x < Size / 2 ? 0xff00ff00 : 0xffffffff;
    }
    EXPECT_EQ(ReadColor(*target.Image), expected);
}

struct LineProgram {
    explicit LineProgram(Device& device)
        : VS(test::LoadShader(device, "lines", "LineVS", ShaderStage::Vertex).Unwrap()),
          PS(test::LoadShader(device, "lines", "LinePS", ShaderStage::Pixel).Unwrap()),
          Layout(device.CreatePipelineLayout({}).Unwrap()) {}

    Nullable<unique_ptr<GraphicsPipelineState>> CreatePipeline(Device& device, PrimitiveTopology topology, LineRasterizationMode lineMode, Nullable<PipelineCache*> cache = nullptr) const {
        auto primitive = PrimitiveState::Default();
        primitive.Topology = topology;
        primitive.Cull = CullMode::None;
        primitive.UnclippedDepth = false;
        primitive.Poly = topology == PrimitiveTopology::TriangleList ? PolygonMode::Line : PolygonMode::Fill;
        primitive.LineRasterization = lineMode;
        const auto color = ColorTargetState::Default(TextureFormat::RGBA8_UNORM);
        return device.CreateGraphicsPipelineState({.PipelineLayout = Layout.get(), .VS = ShaderEntry{VS.get(), "LineVS"},
                                                   .PS = ShaderEntry{PS.get(), "LinePS"}, .Primitive = primitive,
                                                   .MultiSample = MultiSampleState::Default(), .ColorTargets = {&color, 1}, .Cache = cache});
    }

    unique_ptr<Shader> VS, PS;
    unique_ptr<PipelineLayout> Layout;
};

TEST_P(RenderPassTest, ExplicitNarrowLineCreationMatchesDeviceCapability) {
    auto native = OpenDevice(GetParam(), 1, false);
    if (!native) return;
    for (Device* device : {&GetDevice(), native.Get()}) {
        LineProgram program{*device};
        ASSERT_TRUE(program.CreatePipeline(*device, PrimitiveTopology::LineList, LineRasterizationMode::Default));
        const bool supported = device->GetCapability(capabilities::NarrowQuadrilateralLines);
        EXPECT_EQ(bool(program.CreatePipeline(*device, PrimitiveTopology::LineList, LineRasterizationMode::RectangularNarrow)), supported);
        EXPECT_EQ(TakeRhiValidationErrors(), !supported && device == &GetDevice() ? 1u : 0u);
    }
}

TEST_P(RenderPassTest, ValidationRejectsUnknownColorWriteBits) {
    auto device = OpenDevice(GetParam());
    if (!device) return;
    LineProgram program{*device};
    auto color = ColorTargetState::Default(TextureFormat::RGBA8_UNORM);
    color.WriteMask = static_cast<ColorWrite>(16);
    EXPECT_FALSE(device->CreateGraphicsPipelineState({.PipelineLayout = program.Layout.get(), .VS = ShaderEntry{program.VS.get(), "LineVS"}, .PS = ShaderEntry{program.PS.get(), "LinePS"}, .Primitive = PrimitiveState::Default(), .MultiSample = MultiSampleState::Default(), .ColorTargets = {&color, 1}}));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
}

INSTANTIATE_TEST_SUITE_P(Backends, RenderPassTest, testing::ValuesIn(test::AllBackends), test::BackendParamName);

using D3D12GraphicsPipelineTest = test::GpuTest;

TEST_F(D3D12GraphicsPipelineTest, NativeCreationRejectsUnrepresentableState) {
    auto device = OpenDevice(GpuBackend::D3D12, 1, false);
    if (!device) return;
    LineProgram program{*device};
    auto color = ColorTargetState::Default(TextureFormat::RGBA8_UNORM);
    GraphicsPipelineStateDescriptor desc{
        .PipelineLayout = program.Layout.get(), .VS = ShaderEntry{program.VS.get(), "LineVS"}, .PS = ShaderEntry{program.PS.get(), "LinePS"},
        .Primitive = PrimitiveState::Default(), .MultiSample = MultiSampleState::Default(), .ColorTargets = {&color, 1}};
    ASSERT_TRUE(device->CreateGraphicsPipelineState(desc));
    desc.Primitive.Poly = PolygonMode::Point;
    EXPECT_FALSE(device->CreateGraphicsPipelineState(desc));
}

class NarrowLineTest : public test::GpuTest {};

TEST_F(NarrowLineTest, D3D12PipelineLibraryRoundTripsBothLineModes) {
    auto device = OpenDevice(GpuBackend::D3D12);
    if (!device) return;
    if (!device->GetCapability(capabilities::NarrowQuadrilateralLines)) GTEST_SKIP() << "narrow lines unavailable";
    LineProgram program{*device};
    auto cache = device->CreatePipelineCache().Unwrap();
    if (cache->GetData().empty()) GTEST_SKIP() << "native pipeline library unavailable";
    const auto create = [&](LineRasterizationMode mode) {
        return program.CreatePipeline(*device, PrimitiveTopology::LineList, mode, cache.get());
    };
    ASSERT_TRUE(create(LineRasterizationMode::Default));
    const auto defaultSize = cache->GetData().size();
    ASSERT_TRUE(create(LineRasterizationMode::RectangularNarrow));
    const auto bytes = cache->GetData();
    ASSERT_GT(bytes.size(), defaultSize);
    cache.reset();
    cache = device->CreatePipelineCache(bytes).Unwrap();
    ASSERT_EQ(cache->GetData().size(), bytes.size());
    ASSERT_TRUE(create(LineRasterizationMode::RectangularNarrow));
    ASSERT_TRUE(create(LineRasterizationMode::Default));
    EXPECT_EQ(cache->GetData().size(), bytes.size());
}

vector<uint32_t> DrawLinePixels(Device& device, GraphicsPipelineState& pipeline, uint32_t count) {
    constexpr uint32_t extent = 32;
    auto target = CreateRenderTarget(device, extent, TextureFormat::RGBA8_UNORM, TextureUse::RenderTarget | TextureUse::CopySource, TextureViewUsage::RenderTarget);
    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeTextureBarrier(target.Image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget())});
    const RenderPassColorAttachment color{target.View.get(), LoadAction::Clear, StoreAction::Store, {{0, 0, 0, 0}}};
    auto encoder = commands.BeginRenderPass({.Colors = {&color, 1}, .Width = extent, .Height = extent}).Unwrap();
    encoder->BindGraphicsPipelineState(&pipeline);
    const bool flipY = device.GetBackend() == GpuBackend::Vulkan;
    encoder->SetViewport({0, flipY ? float(extent) : 0.f, float(extent), flipY ? -float(extent) : float(extent), 0, 1});
    encoder->SetScissor({0, 0, extent, extent});
    encoder->Draw(count, 1, 0, 0);
    commands.EndRenderPass(std::move(encoder));
    test::SubmitAndWait(device, recording);
    return test::FromBytes<uint32_t>(test::ReadTexture(device, *target.Image, TextureSyncState::RenderTarget()));
}

class NarrowLinePixels : public test::GpuTest, public testing::WithParamInterface<bool> {};

TEST_P(NarrowLinePixels, BackendsMatchCoverageAndPerspectiveInterpolation) {
    auto dx = OpenDevice(GpuBackend::D3D12, 1, GetParam());
    if (!dx) return;
    auto vk = OpenDevice(GpuBackend::Vulkan, 1, GetParam());
    if (!vk) return;
    for (auto device : {dx, vk}) {
        if (!device->GetCapability(capabilities::NarrowQuadrilateralLines)) GTEST_SKIP() << format_as(device->GetBackend()) << " lacks narrow lines";
    }
    LineProgram dxProgram{*dx}, vkProgram{*vk};
    for (auto topology : {PrimitiveTopology::LineList, PrimitiveTopology::LineStrip, PrimitiveTopology::TriangleList}) {
        SCOPED_TRACE(magic_enum::enum_name(topology));
        auto dxPso = dxProgram.CreatePipeline(*dx, topology, LineRasterizationMode::RectangularNarrow);
        auto vkPso = vkProgram.CreatePipeline(*vk, topology, LineRasterizationMode::RectangularNarrow);
        ASSERT_TRUE(dxPso);
        ASSERT_TRUE(vkPso);
        const uint32_t count = topology == PrimitiveTopology::TriangleList ? 3 : 4;
        const auto expected = DrawLinePixels(*dx, *dxPso, count);
        const auto actual = DrawLinePixels(*vk, *vkPso, count);
        ASSERT_EQ(expected.size(), 32u * 32u);
        ASSERT_EQ(actual.size(), expected.size());
        // Transparent clear and opaque fragments encode coverage independently of the red varying.
        EXPECT_EQ(expected.front(), 0u);
        // Sample centers inside the unit rectangle, beyond the aliased line's minor-axis width.
        EXPECT_EQ(expected[6 * 32 + 8] >> 24, 255u);
        if (topology == PrimitiveTopology::TriangleList)
            EXPECT_EQ(expected[16 * 32 + 20] >> 24, 255u);
        else
            EXPECT_EQ(expected[20 * 32 + 12] >> 24, 255u);
        const uint32_t middle = expected[8 * 32 + 14];
        EXPECT_EQ(middle >> 24, 255u);
        EXPECT_NEAR(middle & 255u, 84, 2);  // Halfway along the first edge, with W = 1 and 2.
        size_t coverageDifferences = 0, interpolationDifferences = 0;
        for (size_t i = 0; i < actual.size(); ++i) {
            if ((actual[i] >> 24) != (expected[i] >> 24)) ++coverageDifferences;
            else if (actual[i] != expected[i]) ++interpolationDifferences;
        }
        EXPECT_EQ(coverageDifferences, 0u);
        EXPECT_EQ(interpolationDifferences, 0u);
    }
}

INSTANTIATE_TEST_SUITE_P(Devices, NarrowLinePixels, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) { return info.param ? "RhiValidation" : "Native"; });

}  // namespace
}  // namespace radray::gpu
