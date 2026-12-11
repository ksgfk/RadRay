#include <core/platform.hlsli>
#include <core/pixel_local.hlsli>

#if STEP == 4
VK_BINDING(3, 0) RR_PIXEL_LOCAL(float, DepthValue, 0, t3);
VK_BINDING(7, 0) RR_PIXEL_LOCAL(uint, StencilValue, 2, t7);
#elif STEP > 0
#if SAMPLES == 4
VK_BINDING(0, 0) RR_PIXEL_LOCAL_MS_ARRAY(float4, Source, 4, 0, t0);
#if STEP == 1
VK_BINDING(1, 0) Texture2DMSArray<float, 4> Depth : register(t1);
#endif
#define READ(tex, pos, sampleId) RR_LOAD_PIXEL_LOCAL_MS_ARRAY(tex, pos, sampleId)
#else
VK_BINDING(0, 0) RR_PIXEL_LOCAL_ARRAY(float4, Source, 0, t0);
#if STEP == 1
VK_BINDING(1, 0) Texture2DArray<float> Depth : register(t1);
#endif
#define READ(tex, pos, sampleId) RR_LOAD_PIXEL_LOCAL_ARRAY(tex, pos)
#endif
#endif

[shader("vertex")]
float4 VSMain(uint vertex : SV_VertexID) : SV_Position {
    return float4(float2((vertex << 1) & 2, vertex & 2) * 2 - 1, 0.375, 1);
}
struct Result {
    float4 color : SV_Target0;
#if STEP == 0
    float depth : SV_Depth;
#endif
};
struct Fragment {
    float4 position : SV_Position;
#if STEP != 2 && SAMPLES == 4
    uint sampleId : SV_SampleIndex;
#endif
};
[shader("pixel")]
Result PSMain(Fragment input) {
    float4 position = input.position;
    uint sampleId = 0;
#if STEP != 2 && SAMPLES == 4
    sampleId = input.sampleId;
#endif
    Result r;
#if STEP == 0
    r.color = float4((sampleId + 1) * 0.125, 0, 0, 1);
    r.depth = position.x < 2 ? 0.5 + sampleId * 0.0625 : 0.125;
#elif STEP == 1
    r.color = float4(READ(Source, position, sampleId).r, READ(Depth, position, sampleId), 1, 1);
#elif STEP == 3
    r.color = READ(Source, position, sampleId);
#elif STEP == 4
    r.color = float4(RR_LOAD_PIXEL_LOCAL(DepthValue, position), RR_LOAD_PIXEL_LOCAL(StencilValue, position) / 255.0, 0, 1);
#else
    uint2 pos = uint2(position.xy);
#if SAMPLES == 4
    r.color = Source.Load(int3(pos.x / SAMPLES, pos.y, 0), pos.x % SAMPLES);
#else
    r.color = Source.Load(int4(pos, 0, 0));
#endif
#endif
    return r;
}
