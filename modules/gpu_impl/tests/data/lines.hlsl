struct LineVertex {
    float4 Position : SV_Position;
    float Value : TEXCOORD0;
};

[shader("vertex")]
LineVertex LineVS(uint vertex : SV_VertexID) {
    // Pixel positions in the 32x32 test viewport, followed by clip W and the varying.
    const float4 vertices[] = {
        float4(3.25, 5.375, 1, 0),
        float4(25.75, 12.375, 2, 1),
        float4(9.125, 27.25, 4, 0.25),
        float4(14.25, 15.125, 1, 0.875)
    };
    float4 v = vertices[vertex];
    LineVertex result;
    result.Position = float4((v.xy / 16 - 1) * float2(1, -1) * v.z, v.z * 0.5, v.z);
    result.Value = v.w;
    return result;
}

[shader("pixel")]
float4 LinePS(LineVertex input) : SV_Target0 {
    return float4(input.Value, 0, 0, 1);
}
