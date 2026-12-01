// Positive control for the Direct3D 11 effect compiler: a real ReShade FX file
// with an include, uniforms, a back buffer sampler, a render-target texture and
// a two-pass technique.

#include "sample_common.fxh"

uniform float Intensity = 1.0;
uniform float3 Tint = float3(1.0, 1.0, 1.0);
uniform bool UseTint = true;

texture BackBufferTex : COLOR;
sampler BackBufferSampler
{
    Texture = BackBufferTex;
};

texture IntermediateTex
{
    Width = BUFFER_WIDTH;
    Height = BUFFER_HEIGHT;
    Format = RGBA8;
};
sampler IntermediateSampler
{
    Texture = IntermediateTex;
};

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 GradePass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    float3 color = tex2D(BackBufferSampler, texcoord).rgb * Intensity;

    if (UseTint)
    {
        color = sample_tint(color) * Tint;
    }

    return float4(color, 1.0);
}

float4 PresentPass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    return tex2D(IntermediateSampler, texcoord);
}

technique Sample
{
    pass Grade
    {
        VertexShader = PostProcessVS;
        PixelShader = GradePass;
        RenderTarget = IntermediateTex;
    }

    pass Present
    {
        VertexShader = PostProcessVS;
        PixelShader = PresentPass;
    }
}
