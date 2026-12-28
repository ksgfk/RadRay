#pragma once

#include <radray/basic_math.h>
#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/gpu/types.h>
#include <radray/runtime/vertex_input.h>
#include <radray/runtime/scene_handle.h>

namespace radray {

// 几何资产的子网格区间；Scene 不保存它。
struct MeshSection {
    uint32_t MaterialSlot{0};
    uint32_t FirstIndex{0};
    uint32_t IndexCount{0};
    int32_t VertexOffset{0};
};

struct MeshBatchElement {
    // 借用索引缓冲；为 nullptr 时表示无索引绘制（IndexBufferOffset 与 VertexOffset 须为 0，IndexCount/FirstIndex 表示 VertexCount/FirstVertex）；有索引时偏移单位为字节，步长只能为 2 或 4。
    Nullable<gpu::Buffer*> IndexBuffer{nullptr};
    uint32_t IndexBufferOffset{0};
    uint32_t IndexStride{4};
    // FirstIndex 相对 IndexBufferOffset，以索引个数为单位。
    uint32_t FirstIndex{0};
    uint32_t IndexCount{0};
    int32_t VertexOffset{0};
    uint32_t FirstInstance{0};
    uint32_t InstanceCount{1};
};

// 单个可绘制网格批次（1 Batch = 1 Command = 1 Draw）。
struct MeshBatch {
    // 句柄仅在所属 Scene 的材质容器中解析。
    MaterialProxyHandle Material{};
    // 借用顶点输入；被任何 Batch 引用期间都必须保持地址稳定。
    Nullable<const radray::VertexInput*> VertexInput{nullptr};
    MeshBatchElement Element{};
    gpu::PrimitiveTopology Topology{gpu::PrimitiveTopology::TriangleList};
};

struct PrimitiveSceneInfo {
    AffineTransform LocalToWorld{};
    Aabb LocalBounds{};
    // 句柄仅在所属 Scene 的网格容器中解析。
    vector<MeshBatchHandle> Meshes;
};

}  // namespace radray
