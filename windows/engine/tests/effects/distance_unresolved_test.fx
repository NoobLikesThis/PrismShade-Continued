// Unresolved depth macro control: RESHADE_DEPTH_MULTIPLIER expands to a
// uniform name, so it cannot fold to a number. While the effect reads
// distance it gets no depth and bufready_depth is false (blue).

uniform float DepthMultiplier = 1.0;

#ifndef RESHADE_DEPTH_MULTIPLIER
#define RESHADE_DEPTH_MULTIPLIER DepthMultiplier
#endif
#ifndef RESHADE_DEPTH_INPUT_IS_REVERSED
#define RESHADE_DEPTH_INPUT_IS_REVERSED 1
#endif
#ifndef RESHADE_DEPTH_INPUT_IS_LOGARITHMIC
#define RESHADE_DEPTH_INPUT_IS_LOGARITHMIC 0
#endif
#ifndef RESHADE_DEPTH_LINEARIZATION_FAR_PLANE
#define RESHADE_DEPTH_LINEARIZATION_FAR_PLANE 1000.0
#endif

uniform bool bufready_depth < source = "bufready_depth"; > = true;

texture UnresolvedDepthTex : DEPTH;
sampler UnresolvedDepthSampler
{
    Texture = UnresolvedDepthTex;
    Filter = POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 UnresolvedPass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    float depth = tex2D(UnresolvedDepthSampler, texcoord).x * RESHADE_DEPTH_MULTIPLIER;

    return float4(depth, 0.0, bufready_depth ? 1.0 : 0.0, 1.0);
}

technique DistanceUnresolvedTest
{
    pass Present
    {
        VertexShader = PostProcessVS;
        PixelShader = UnresolvedPass;
    }
}
