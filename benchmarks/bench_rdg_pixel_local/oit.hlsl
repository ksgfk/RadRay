#include <core/platform.hlsli>
#include <core/pixel_local.hlsli>

struct DrawParams {
    uint layers;
    uint order;
};
VK_PUSH_CONSTANT ConstantBuffer<DrawParams> Params : register(b0);
#if STEP >= 1
VK_BINDING(0, 0) RR_PIXEL_LOCAL(float4, A, 0, t0);
#endif
#if STEP >= 4
VK_BINDING(1, 0) RR_PIXEL_LOCAL(float4, B, 1, t1);
#endif
#if STEP == 5
VK_BINDING(2, 0) RR_PIXEL_LOCAL(float4, Scene, 2, t2);
#endif
struct Varying {
    float4 position : SV_Position;
#if STEP > 0 && STEP < 5
    nointerpolation uint layer : TEXCOORD0;
#endif
};
[shader("vertex")]
Varying VSMain(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    Varying v;
    uint layer = instance;
    if (Params.order == 1) layer = Params.layers - 1 - instance;
    // Odd stride gives a permutation for the 4- and 16-layer fixtures.
    if (Params.order == 2) layer = (5u * instance + 0x9e3779b9u) & (Params.layers - 1);
#if STEP > 0 && STEP < 5
    v.layer = layer;
#endif
    float2 corner = float2((vertex << 1) & 2, vertex & 2);
    v.position = float4(corner * 2 - 1, float(layer + 1) / 32, 1);
    return v;
}
[shader("pixel")]
float4 PSMain(Varying v) : SV_Target {
    uint2 xy = uint2(v.position.xy);
    uint band = xy.x % 8;
    float z = v.position.z;
#if STEP == 0
    return float4(float(xy.x % 8) / 7, float(xy.y % 4) / 3, 0.25, 1);
#elif STEP == 5
    float4 accum = RR_LOAD_PIXEL_LOCAL(A, v.position);
    float t = RR_LOAD_PIXEL_LOCAL(B, v.position).r;
    float4 bg = RR_LOAD_PIXEL_LOCAL(Scene, v.position);
    return float4(bg.rgb * t + (1 - t) * accum.rgb / max(accum.a, 1.0 / 1024), 1);
#else
    if (band == 0 || (band == 1 && v.layer != 0)) discard;
#if STEP == 1
    if (z > RR_LOAD_PIXEL_LOCAL(A, v.position).r) discard;
    return float4(z, 1 - z, 0, 0);
#else
    float2 bounds = RR_LOAD_PIXEL_LOCAL(A, v.position).rg;
    float farZ = 1 - bounds.y;
    if (z < bounds.x || z > farZ) discard;
#if STEP == 2
    if (farZ - bounds.x >= 2.0 / 32 && (z == bounds.x || z == farZ)) discard;
    return float4(z, 1 - z, 0, 0);
#else
#if STEP == 3
    return float4(0.75, 0, 0, 0);
#else
    float t = RR_LOAD_PIXEL_LOCAL(B, v.position).r;
    float weight = band == 2 ? 1.0 / 16384 : 0.25 + (1 - z) * (1 - t);
    float3 color = float3(v.layer % 4, (v.layer + 1) % 4, (v.layer + 2) % 4) / 3;
    return float4(weight * color, weight);
#endif
#endif
#endif
#endif
}
