// Depth-of-field control: a file named DOF.fx always reads real distance,
// even with PrismShadeRealDepth off and no measured camera. Green is the
// decoded distance in studs (scaled to fit a byte), blue is bufready_depth.

#ifndef RESHADE_DEPTH_INPUT_IS_REVERSED
#define RESHADE_DEPTH_INPUT_IS_REVERSED 1
#endif
#ifndef RESHADE_DEPTH_INPUT_IS_LOGARITHMIC
#define RESHADE_DEPTH_INPUT_IS_LOGARITHMIC 0
#endif
#ifndef RESHADE_DEPTH_MULTIPLIER
#define RESHADE_DEPTH_MULTIPLIER 1
#endif
#ifndef RESHADE_DEPTH_LINEARIZATION_FAR_PLANE
#define RESHADE_DEPTH_LINEARIZATION_FAR_PLANE 1000.0
#endif

uniform bool bufready_depth < source = "bufready_depth"; > = true;

texture DofDepthTex : DEPTH;
sampler DofDepthSampler
{
    Texture = DofDepthTex;
    Filter = POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 DofPass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    float depth = tex2D(DofDepthSampler, texcoord).x * RESHADE_DEPTH_MULTIPLIER;
#if RESHADE_DEPTH_INPUT_IS_LOGARITHMIC
    const float C = 0.01;
    depth = (exp(depth * log(C + 1.0)) - 1.0) / C;
#endif
#if RESHADE_DEPTH_INPUT_IS_REVERSED
    depth = 1.0 - depth;
#endif
    depth /= RESHADE_DEPTH_LINEARIZATION_FAR_PLANE
        - depth * (RESHADE_DEPTH_LINEARIZATION_FAR_PLANE - 1.0);

    return float4(0.0, depth * RESHADE_DEPTH_LINEARIZATION_FAR_PLANE / 16.0,
                  bufready_depth ? 1.0 : 0.0, 1.0);
}

technique DofTest
{
    pass Present
    {
        VertexShader = PostProcessVS;
        PixelShader = DofPass;
    }
}
