// Back-buffer chain control: when enabled after RuntimeTest, this technique
// must sample the colour RuntimeTest wrote to the back buffer, not the
// frame-start copy of the presented texture.

texture BackBufferTex : COLOR;
sampler BackBufferSampler
{
    Texture = BackBufferTex;
    Filter = POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 ChainPass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    return float4(tex2D(BackBufferSampler, texcoord).rgb * 0.5, 1.0);
}

technique ChainTest
{
    pass Present
    {
        VertexShader = PostProcessVS;
        PixelShader = ChainPass;
    }
}
