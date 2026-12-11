#include <core/platform.hlsli>
#include <core/pixel_local.hlsli>

VK_BINDING(0, 0) RR_PIXEL_LOCAL(float4, InputColor, 0, t0);

[shader("vertex")]
float4 VSMain(uint vertex : SV_VertexID) : SV_Position {
    float2 p = float2((vertex << 1) & 2, vertex & 2);
    return float4(p * 2 - 1, 0, 1);
}

[shader("pixel")]
float4 PSMain(float4 position : SV_Position) : SV_Target {
    return RR_LOAD_PIXEL_LOCAL(InputColor, position);
}
