#include <core/platform.hlsli>

VK_BINDING(0, 0) Texture2D<uint> Source : register(t0);
VK_BINDING(1, 0) RWTexture2D<uint> Destination : register(u1);

[shader("compute")]
[numthreads(1, 1, 1)]
void Downsample(uint3 id : SV_DispatchThreadID) {
    uint2 p = id.xy * 2;
    Destination[id.xy] = max(max(Source.Load(int3(p, 0)), Source.Load(int3(p + uint2(1, 0), 0))),
                             max(Source.Load(int3(p + uint2(0, 1), 0)), Source.Load(int3(p + 1, 0))));
}
