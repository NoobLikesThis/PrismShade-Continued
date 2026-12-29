// Sampler-slot control: the first sampler is declared but unused, so the
// sampler state the pass actually uses binds at s1 while its texture binds at
// t0. The pattern is red on the left and green on the right; sampling at
// u = 1.25 with WRAP reads the left half, while a missing sampler state falls
// back to clamp (green) or zero (black).

texture UnusedTex
{
    Width = 1;
    Height = 1;
    Format = RGBA8;
};
sampler UnusedSampler
{
    Texture = UnusedTex;
    Filter = POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};

texture PatternTex
{
    Width = BUFFER_WIDTH;
    Height = BUFFER_HEIGHT;
    Format = RGBA8;
};
sampler PatternSampler
{
    Texture = PatternTex;
    Filter = LINEAR;
    AddressU = WRAP;
    AddressV = WRAP;
};

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PaintPass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    if (texcoord.x < 0.5)
        return float4(1.0, 0.0, 0.0, 1.0);

    return float4(0.0, 1.0, 0.0, 1.0);
}

float4 SamplePass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    return float4(tex2D(PatternSampler, float2(1.25, 0.5)).rgb, 1.0);
}

technique SamplerTest
{
    pass Paint
    {
        VertexShader = PostProcessVS;
        PixelShader = PaintPass;
        RenderTarget = PatternTex;
    }

    pass Sample
    {
        VertexShader = PostProcessVS;
        PixelShader = SamplePass;
    }
}
