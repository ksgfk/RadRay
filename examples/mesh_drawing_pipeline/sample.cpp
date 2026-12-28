#include <radray/profiler.h>
#include "sample.h"

#include <numbers>
#include <charconv>
#include <cstring>

#include <radray/logger.h>
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/mesh_batch.h>
#include <radray/runtime/scene.h>

#include "gpu_support.h"
#include "pipeline.h"

// 阅读入口：RunSample 准备场景并运行多槽帧循环；Processor 与 MeshDrawingFramePipeline 在 pipeline.cpp。
// UE 对照基线：本地 UnrealEngine 5.8.4，以下源码位置均相对 Engine/Source/Runtime。

namespace radray::examples::mesh_drawing {
int RunSample(gpu::GpuBackend backend, const std::filesystem::path& shaderDirectory,
              const std::filesystem::path& output, uint32_t slotCount, uint32_t frameCount, bool hotReload) {
    if (slotCount == 0 || frameCount < (hotReload ? 3u : 2u)) return 2;
    if (!PrepareOutputDirectory(output)) return 2;
    GpuResources gpu;
    std::optional<shader::Client> compiler;
    if (hotReload) compiler.emplace();
    if (!gpu.Initialize(backend, shaderDirectory, compiler ? &*compiler : nullptr)) return 3;

    // 步骤 1：准备一份立方体几何，再把索引分成两个 Section。
    // 为什么：submesh 是索引范围与材质槽，所有立方体和 Section 都能共享同一份顶点缓冲。
    // UE5 对照：Engine/Public/StaticMeshResources.h 的 FStaticMeshLODResources / FStaticMeshSection。
    // 本例简化：八个 POSITION 顶点、36 个索引，无资产加载、法线、UV 或 LOD；材质用纯色表示。
    const array<array<float, 3>, 8> vertices{{{-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}, {-0.5f, -0.5f, 0.5f}, {0.5f, -0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}}};
    const array<uint32_t, 36> indices{
        0, 3, 2, 0, 2, 1,   // 前面
        4, 5, 6, 4, 6, 7,   // 后面
        0, 4, 7, 0, 7, 3,   // 左面
        1, 2, 6, 1, 6, 5,   // 右面
        0, 1, 5, 0, 5, 4,   // 底面：前 30 个索引使用材质槽 0
        3, 7, 6, 3, 6, 2};  // 顶面：最后 6 个索引使用材质槽 1
    const array<MeshSection, 2> sections{
        MeshSection{.MaterialSlot = 0, .FirstIndex = 0, .IndexCount = 30},
        MeshSection{.MaterialSlot = 1, .FirstIndex = 30, .IndexCount = 6}};
    if (!gpu.PrepareGeometry(std::as_bytes(std::span{vertices}), indices)) return 3;

    VertexInput vertexInput;
    vertexInput.Layouts.push_back({0, sizeof(vertices[0]), gpu::VertexStepMode::Vertex});
    vertexInput.Layouts.push_back({1, sizeof(InstanceData), gpu::VertexStepMode::Instance});
    vertexInput.Attributes.push_back({0, 0, "POSITION", 0, gpu::VertexFormat::FLOAT32X3});
    for (uint32_t column = 0; column < 4; ++column) {
        vertexInput.Attributes.push_back({1, column * 16, "INST_COL", column, gpu::VertexFormat::FLOAT32X4});
    }
    VertexInputStream stream;
    stream.Buffer = gpu.VertexBuffer.Get();
    stream.Size = sizeof(vertices);
    vertexInput.Streams.push_back(stream);
    VertexInputStream instanceStream;
    instanceStream.Binding = 1;
    instanceStream.Buffer = gpu.InstanceBuffer.Get();
    instanceStream.Size = gpu.InstanceBuffer->GetDesc().Size;
    vertexInput.Streams.push_back(instanceStream);
    if (!gpu.CreatePipelines(vertexInput, gpu.OpaqueMaterial) ||
        !gpu.CreatePipelines(vertexInput, gpu.TwoSidedMaterial) ||
        !gpu.CreatePipelines(vertexInput, gpu.TransparentMaterial)) return 3;
    RADRAY_INFO_LOG("步骤 1：一份顶点/索引缓冲，两个 Section，已准备 Depth/Color/Outline/Transparent 所需 PSO");

    const auto opaqueMaterial = gpu.OpaqueMaterial.GetHandle();
    const auto twoSidedMaterial = gpu.TwoSidedMaterial.GetHandle();
    const auto transparentMaterial = gpu.TransparentMaterial.GetHandle();
    const auto baseColorIndex = gpu.Assets->Get(opaqueMaterial)->FindParameter("BaseColor");
    const auto brightnessIndex = gpu.Assets->Get(opaqueMaterial)->FindParameter("Brightness");
    if (!baseColorIndex || !brightnessIndex) return 4;
    const MaterialParameterIndices parameters{*baseColorIndex, *brightnessIndex};
    array<MaterialInstance, 8> instances{
        MaterialInstance{opaqueMaterial}, MaterialInstance{opaqueMaterial},
        MaterialInstance{opaqueMaterial}, MaterialInstance{opaqueMaterial},
        MaterialInstance{twoSidedMaterial}, MaterialInstance{twoSidedMaterial},
        MaterialInstance{transparentMaterial}, MaterialInstance{transparentMaterial}};
    if (!instances[1].SetParameter(*gpu.Assets, parameters.BaseColor, array<float, 4>{0.12f, 0.58f, 0.88f, 1}) ||
        !instances[2].SetParameter(*gpu.Assets, parameters.BaseColor, array<float, 4>{0.18f, 0.68f, 0.30f, 1}) ||
        !instances[3].SetParameter(*gpu.Assets, parameters.BaseColor, array<float, 4>{0.55f, 0.90f, 0.18f, 1}) ||
        !instances[4].SetParameter(*gpu.Assets, parameters.BaseColor, array<float, 4>{0.54f, 0.24f, 0.75f, 1}) ||
        !instances[5].SetParameter(*gpu.Assets, parameters.BaseColor, array<float, 4>{0.92f, 0.42f, 0.62f, 1}) ||
        !instances[6].SetParameter(*gpu.Assets, parameters.BaseColor, array<float, 4>{0.08f, 0.70f, 1.0f, 0.38f}) ||
        !instances[7].SetParameter(*gpu.Assets, parameters.BaseColor, array<float, 4>{0.25f, 0.90f, 1.0f, 0.48f}) ||
        !instances[2].SetParameter(*gpu.Assets, parameters.Brightness, 0.5f)) return 4;

    // 步骤 2：登记五个 Primitive，给每个 Section 对应的 Batch 设置样例 Pass 参与规则。
    // 为什么：候选物体可以相同，Pass 接受的 Batch 却不同；同一 Primitive 的不同 Section 也可以走不同路径。
    // UE5 对照：Renderer/Public/PrimitiveSceneInfo.h 的 FPrimitiveSceneInfo，Engine/Public/MeshBatch.h 的 FMeshBatch；
    // Engine/Public/Materials/MaterialRenderProxy.h 的 FMaterialRenderProxy 表达材质身份与参数访问。
    // Engine/Private/StaticMeshSceneProxy.cpp 的 GetMeshElement / DrawStaticElements 把 Section 组织为 Batch。
    // 本例简化：BatchPassPolicy 单独保存在样例中；Scene 只拥有 Proxy，用户材质和实例在外部存活。
    Scene scene;
    array<MaterialProxyHandle, 8> materials;
    for (size_t index = 0; index < materials.size(); ++index) {
        MaterialRenderProxy proxy;
        proxy.Update(*gpu.Assets, instances[index]);
        materials[index] = scene.AddMaterial(std::move(proxy));
    }

    struct CubeDescription {
        std::string_view Name;
        Eigen::Vector3f Position;
        float Scale;
        array<PassParticipation, 2> SectionPasses;
        array<uint32_t, 2> MaterialSlots;
    };
    const array<CubeDescription, 5> cubes{{{"A-正常物体", {-1.40f, -0.10f, 0.10f}, 1.25f, {PassParticipation::DepthAndColor, PassParticipation::DepthAndColor}, {0, 1}},
                                           {"B-只写深度的遮挡体", {-0.65f, 0.33f, -0.97f}, 0.42f, {PassParticipation::DepthOnly, PassParticipation::DepthOnly}, {0, 1}},
                                           {"C-只参加颜色", {0.20f, -0.10f, 0.15f}, 1.05f, {PassParticipation::ColorOnly, PassParticipation::ColorOnly}, {2, 3}},
                                           {"D-Section 规则不同且描边", {1.75f, -0.10f, 0.45f}, 1.05f, {PassParticipation::DepthAndColor, PassParticipation::ColorOnly}, {4, 5}},
                                           {"E-透明叠加", {0.72f, -0.10f, -0.95f}, 1.10f, {PassParticipation::DepthAndColor, PassParticipation::DepthAndColor}, {6, 7}}}};
    vector<PrimitiveHandle> candidates;
    vector<BatchPassPolicy> policies;
    for (const auto& cube : cubes) {
        PrimitiveSceneInfo primitive;
        primitive.LocalToWorld = AffineTransform{ComposeTransform(
            cube.Position, Eigen::Quaternionf::Identity(), Eigen::Vector3f::Constant(cube.Scale).eval())};
        primitive.LocalBounds = Aabb{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}};
        const auto handle = scene.AddPrimitive(std::move(primitive));
        for (size_t sectionIndex = 0; sectionIndex < sections.size(); ++sectionIndex) {
            const auto& section = sections[sectionIndex];
            MeshBatch batch;
            batch.Material = materials[cube.MaterialSlots[section.MaterialSlot]];
            batch.VertexInput = &vertexInput;
            batch.Element = MeshBatchElement{
                .IndexBuffer = gpu.IndexBuffer.Get(),
                .FirstIndex = section.FirstIndex,
                .IndexCount = section.IndexCount,
                .VertexOffset = section.VertexOffset};
            const auto batchHandle = scene.AddMeshBatch(handle, std::move(batch));
            if (!batchHandle.IsValid()) return 4;
            policies.push_back({batchHandle, cube.SectionPasses[sectionIndex], cube.Name});
        }
        candidates.push_back(handle);
    }
    RADRAY_INFO_LOG("步骤 2：{} 个 Primitive、{} 个 Batch，共享几何；演示 Batch 参与规则、材质标签筛选、模板描边和透明混合",
                    scene.GetPrimitiveCount(), scene.GetMeshBatchCount());

    // 步骤 3：将相机与 viewport 作为本次 Pass 的输入。
    // 为什么：场景可以被多个相机/Pass 使用，不应把最终 ViewProjection 固定在 MeshBatch 里。
    // UE5 对照：Engine/Public/SceneView.h 的 FSceneView、Renderer/Private/SceneRendering.h 的 FViewInfo；
    // Renderer/Public/MeshPassProcessor.h 的 FMeshPassProcessor 接收 view/pass 上下文。
    // 本例简化：一个固定相机、800×600 离屏附件；Vulkan 用负 viewport 高度对齐 D3D12 的图片方向。
    const auto view = LookAtLH(Eigen::Vector3f{3.6f, 2.8f, -7.0f}, Eigen::Vector3f{0, 0, 0}, Eigen::Vector3f{0, 1, 0});
    const auto projection = PerspectiveLH(std::numbers::pi_v<float> / 4, float(gpu.Width) / float(gpu.Height), 0.1f, 100.0f);
    PassContext pass{projection * view,
                     {0, 0, float(gpu.Width), float(gpu.Height), 0, 1},
                     {0, 0, gpu.Width, gpu.Height}};
    if (backend == gpu::GpuBackend::Vulkan) {
        pass.ViewportRect.Y = float(gpu.Height);
        pass.ViewportRect.Height = -float(gpu.Height);
    }
    RADRAY_INFO_LOG("步骤 3：创建固定视图，候选 Primitive 全部可见");

    auto pipeline = make_unique<MeshDrawingFramePipeline>(gpu, scene, pass, candidates, policies, parameters, slotCount);
    if (!pipeline->Initialize()) return 3;
    auto* drawing = pipeline.get();
    auto scheduler = FrameScheduler::Create(*gpu.Device, std::move(pipeline), slotCount);
    if (!scheduler) return 3;
    RADRAY_INFO_LOG("多槽帧循环：{} 个 Slot，连续渲染 {} 帧；Frame 1 更新绿色材质，结束后保存最后一帧", slotCount, frameCount);
    drawing->SetInput(scene);
    scene.SyncCachedMeshDrawCommands(drawing->GetMeshPassRegistrations());
    scheduler->RunFrame();
    drawing->ClearInput();

    vector<array<std::optional<MeshDrawCommand>, 4>> originalCommands;
    MaterialConstants originalGreen;
    for (const auto& policy : policies) {
        auto& snapshot = originalCommands.emplace_back();
        for (uint32_t passIndex = 0; passIndex < snapshot.size(); ++passIndex) {
            const auto cache = scene.GetPassCache({passIndex});
            const auto command = cache->GetCommand(policy.Batch.GetIndex());
            if (!command) continue;
            snapshot[passIndex] = *command;
            if (scene.GetMeshBatch(policy.Batch)->Material != materials[2] || passIndex != 1) continue;
            const auto payload = cache->GetBindings().GetPayload(command->PayloadIndex);
            if (!payload || !payload->PushConstants || payload->PushConstants->Data.size() != sizeof(originalGreen)) return 4;
            std::memcpy(&originalGreen, payload->PushConstants->Data.data(), sizeof(originalGreen));
        }
    }
    if (originalGreen.Color != array<float, 4>{0.09f, 0.34f, 0.15f, 1.0f}) return 4;
    // 步骤 M3：只更新绿色侧面的 Proxy；Scene 只标脏引用该材质的 Batch。
    // UE5 对照：材质渲染代理更新使相关静态 MeshDrawCommand 失效；视图常量不进入缓存。
    if (!instances[2].SetParameter(*gpu.Assets, parameters.Brightness, 1.0f)) return 4;
    RADRAY_INFO_LOG("材质同步前：实例 Brightness={}，Proxy 仍为 {}",
                    std::get<float>(*instances[2].GetParameter(*gpu.Assets, parameters.Brightness)),
                    std::get<float>(*(*scene.GetMaterial(materials[2])).GetParameter(parameters.Brightness)));
    MaterialRenderProxy editedProxy;
    editedProxy.Update(*gpu.Assets, instances[2]);
    if (!scene.UpdateMaterial(materials[2], std::move(editedProxy))) return 4;
    RADRAY_INFO_LOG("材质同步后：{} 个 Batch 标脏，八个实例共享三份 MaterialAsset 和六个 PSO", scene.GetDirtyBatches().size());
    drawing->SetInput(scene);
    scene.SyncCachedMeshDrawCommands(drawing->GetMeshPassRegistrations());
    scheduler->RunFrame();
    drawing->ClearInput();
    if (scene.HasDirtyBatches()) return 4;
    size_t rebuiltBatches = 0;
    for (size_t index = 0; index < policies.size(); ++index) {
        const auto batch = policies[index].Batch;
        const bool edited = scene.GetMeshBatch(batch)->Material == materials[2];
        bool changed = false;
        for (uint32_t passIndex = 0; passIndex < 4; ++passIndex) {
            const auto cache = scene.GetPassCache({passIndex});
            const auto command = cache->GetCommand(batch.GetIndex());
            const auto& previous = originalCommands[index][passIndex];
            if (static_cast<bool>(command) != previous.has_value()) return 4;
            if (!command) continue;
            if (!edited && (command->VertexBuffersIndex != previous->VertexBuffersIndex || command->PayloadIndex != previous->PayloadIndex)) return 4;
            if (edited && passIndex == 1) {
                const auto payload = cache->GetBindings().GetPayload(command->PayloadIndex);
                if (!payload || !payload->PushConstants || payload->PushConstants->Data.size() != sizeof(MaterialConstants)) return 4;
                MaterialConstants updated;
                std::memcpy(&updated, payload->PushConstants->Data.data(), sizeof(updated));
                for (size_t channel = 0; channel < 3; ++channel)
                    if (updated.Color[channel] != originalGreen.Color[channel] * 2) return 4;
                if (updated.Color[3] != originalGreen.Color[3]) return 4;
                changed = true;
            }
        }
        rebuiltBatches += changed ? 1 : 0;
    }
    if (rebuiltBatches != 1) return 4;
    RADRAY_INFO_LOG("增量缓存验证：仅绿色材质的 {} 个 Batch 重建，其余 {} 个 Batch 的驻留状态索引保持不变", rebuiltBatches, policies.size() - rebuiltBatches);
    RADRAY_INFO_LOG("命令颜色验证：绿色材质 Brightness 从 0.5 更新为 1.0，缓存 PushConstants 的 RGB 已翻倍，alpha 保持不变");

    array<uint32_t, 8> proxyRevisions{};
    for (size_t i = 0; i < instances.size(); ++i) proxyRevisions[i] = gpu.Assets->GetRevision(instances[i].GetMaterial().Untyped());
    bool published = false;
    for (uint32_t frame = 2; frame < frameCount; ++frame) {
        auto& slot = scheduler->BeginFrame();
        std::optional<AssetTransaction> pending;
        if (frame == 2 && compiler) {
            const auto uri = Uri::TryCreate("virtual://shaders/cube.hlsl");
            if (!uri) return 3;
            auto next = gpu.CompileCube(*compiler, *uri, true);
            if (next.Succeeded()) {
                pending.emplace(*gpu.Assets);
                pending->StageReplace(gpu.Shader, std::move(*next.Value));
            } else {
                RADRAY_ERR_LOG("{}", next.Diagnostics);
            }
        }
        AssetCommitResult commit;
        if (pending || gpu.Assets->HasPendingGarbage()) {
            auto* retired = slot.Emplace<AssetGarbageBatch>();
            gpu.Assets->CollectGarbage(*retired);
            if (pending) {
                commit = gpu.Assets->Commit(std::move(*pending), *retired);
                published = commit.Succeeded;
                if (!published) RADRAY_ERR_LOG("{}", commit.Diagnostic);
            }
        }
        if (!SyncMaterialProxies(*gpu.Assets, scene, instances, materials, proxyRevisions)) return 4;
        gpu.SyncPipelines(vertexInput, commit.Events, scene, materials, slot);
        drawing->SetInput(scene);
        scene.SyncCachedMeshDrawCommands(drawing->GetMeshPassRegistrations());
        scheduler->RunFrame();
        drawing->ClearInput();
    }
    scheduler->WaitIdle();
    auto image = drawing->ReadImage((frameCount - 1) % slotCount);
    if (!image || !image->WritePNG({output.string(), false})) return 6;
    RADRAY_INFO_LOG("PNG 已写入：{}", output.string());
    if (hotReload) {
        if (!published) return 3;
        const auto shaderRevision = gpu.Assets->GetRevision(gpu.Shader.Untyped());
        for (const auto& pipelines : gpu.Pipelines) {
            if (!pipelines.Color || pipelines.AppliedShaderRevision != shaderRevision ||
                pipelines.AppliedMaterialRevision != gpu.Assets->GetRevision(pipelines.Material.Untyped())) {
                RADRAY_ERR_LOG("热替换验收失败：最后一帧材质 {} 的 PSO 尚未追平已提交版本", pipelines.Material);
                return 3;
            }
        }
    }
    // Slot 1 still contains the last pre-publication frame until it is reused.
    if (published && frameCount - 2 < slotCount) {
        const auto before = drawing->ReadImage(1);
        if (!before || before->GetSize() != image->GetSize()) return 6;
        size_t swapped = 0;
        for (size_t i = 0; i < image->GetSize(); i += 4) {
            const auto* oldColor = before->Data.get() + i;
            const auto* newColor = image->Data.get() + i;
            if (oldColor[0] != oldColor[2] && oldColor[0] == newColor[2] && oldColor[2] == newColor[0] &&
                oldColor[1] == newColor[1] && oldColor[3] == newColor[3]) ++swapped;
        }
        RADRAY_INFO_LOG("热替换前后帧读回：{} 个像素交换红蓝通道", swapped);
        if (!swapped) return 6;
    }
    RADRAY_INFO_LOG("多槽帧循环完成：{} 帧、{} 个 Slot，所有在途帧已完成并重置录制存储", frameCount, slotCount);
    return 0;
}

int SampleMain(int argc, char** argv) {
#if defined(RADRAY_ENABLE_D3D12)
    auto backend = gpu::GpuBackend::D3D12;
#else
    auto backend = gpu::GpuBackend::Vulkan;
#endif
    const std::filesystem::path root{RADRAY_SAMPLE_ROOT};
    auto shaderDirectory = root / "build/mesh_drawing_pipeline/shaders";
    std::filesystem::path output;
    uint32_t slotCount = 2;
    uint32_t frameCount = 6;
    bool hotReload = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option{argv[i]};
        if (option == "--hot-reload") {
            hotReload = true;
            continue;
        }
        if (option == "--help" || option == "-h") {
            fmt::print(
                "用法：radray_mesh_drawing_sample [--backend d3d12|vulkan] [--shader-dir 目录] [--output 图片.png] [--slots 槽数] [--frames 帧数] [--hot-reload]\n"
                "默认双槽六帧；槽数必须大于 0，帧数至少为 2。先运行 examples/mesh_drawing_pipeline/compile_shaders.py。\n");
            return 0;
        }
        if (option != "--backend" && option != "--shader-dir" && option != "--output" && option != "--slots" && option != "--frames") {
            RADRAY_ERR_LOG("未知参数：{}", option);
            return 2;
        }
        if (++i >= argc || std::string_view{argv[i]}.empty() || std::string_view{argv[i]}.starts_with("--")) {
            RADRAY_ERR_LOG("参数 {} 缺少有效值", option);
            return 2;
        }
        const std::string_view value{argv[i]};
        if (option == "--backend") {
            if (value == "d3d12")
                backend = gpu::GpuBackend::D3D12;
            else if (value == "vulkan")
                backend = gpu::GpuBackend::Vulkan;
            else {
                RADRAY_ERR_LOG("不支持的 backend={}，可选 d3d12 或 vulkan", value);
                return 2;
            }
        } else if (option == "--slots" || option == "--frames") {
            uint32_t count = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), count);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || count == 0 || (option == "--frames" && count < 2)) {
                RADRAY_ERR_LOG("参数 {} 的值无效：{}；槽数必须大于 0，帧数至少为 2", option, value);
                return 2;
            }
            if (option == "--slots")
                slotCount = count;
            else
                frameCount = count;
        } else if (option == "--shader-dir")
            shaderDirectory = argv[i];
        else
            output = argv[i];
    }
    if (output.empty()) {
        output = root / "build/mesh_drawing_pipeline" /
                 (backend == gpu::GpuBackend::Vulkan ? "vulkan.png" : "d3d12.png");
    }
    return RunSample(backend, shaderDirectory, output, slotCount, frameCount, hotReload);
}

}  // namespace radray::examples::mesh_drawing

int main(int argc, char** argv) {
    radray::ScopedProfiler profiler;
    return radray::examples::mesh_drawing::SampleMain(argc, argv);
}
