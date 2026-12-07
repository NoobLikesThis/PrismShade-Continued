// Runtime positive control: a uniform, a render-target pass, then a pass to
// the presented texture. The engine must copy the presented colour into the
// BackBuffer semantic, apply the preset's Scale, and keep the two passes in
// order.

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

uniform float Scale = 1.0;
uniform float2 Tint = float2(1.0, 1.0);

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 GradePass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    return float4(tex2D(BackBufferSampler, texcoord).rgb * Scale * float3(Tint, 1.0), 1.0);
}

float4 PresentPass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    return tex2D(IntermediateSampler, texcoord);
}

technique RuntimeTest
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
