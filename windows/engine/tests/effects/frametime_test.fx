// Special-uniform control: PrismShade's frametime source is the last frame's
// duration in milliseconds, not seconds. At 60 fps the value is 16.67, so the
// red channel lands near 0.52; a seconds value would read as zero.

uniform float FrameTimeMs < source = "frametime"; >;

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 FrameTimePass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    return float4(FrameTimeMs / 32.0, 0.0, 0.0, 1.0);
}

technique FrameTimeTest
{
    pass Present
    {
        VertexShader = PostProcessVS;
        PixelShader = FrameTimePass;
    }
}
