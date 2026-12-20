// Real distances probe: red is the raw DEPTH sample, green the distance in
// studs decoded with the standard RESHADE_DEPTH_* chain (scaled to fit a byte),
// blue whether bufready_depth reports a usable depth texture.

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

texture DepthBufferTex : DEPTH;
sampler DepthSampler
{
    Texture = DepthBufferTex;
    Filter = POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float LinearDepth(float2 texcoord)
{
    float depth = tex2D(DepthSampler, texcoord).x * RESHADE_DEPTH_MULTIPLIER;
#if RESHADE_DEPTH_INPUT_IS_LOGARITHMIC
    const float C = 0.01;
    depth = (exp(depth * log(C + 1.0)) - 1.0) / C;
#endif
#if RESHADE_DEPTH_INPUT_IS_REVERSED
    depth = 1.0 - depth;
#endif
    depth /= RESHADE_DEPTH_LINEARIZATION_FAR_PLANE
        - depth * (RESHADE_DEPTH_LINEARIZATION_FAR_PLANE - 1.0);
    return depth;
}

float4 DistancePass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    float raw = tex2D(DepthSampler, texcoord).x;
    float studs = LinearDepth(texcoord) * RESHADE_DEPTH_LINEARIZATION_FAR_PLANE;

    return float4(raw, studs / 16.0, bufready_depth ? 1.0 : 0.0, 1.0);
}

technique DistanceTest
{
    pass Present
    {
        VertexShader = PostProcessVS;
        PixelShader = DistancePass;
    }
}
