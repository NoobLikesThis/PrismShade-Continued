// Texture-source positive control: samples a file from the texture search
// path with a point sampler, so the expected pixel is the file's only texel.

texture SourceTex < source = "test.ppm"; > { Width = 1; Height = 1; Format = RGBA8; };
sampler SourceSampler
{
    Texture = SourceTex;
    Filter = POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 TexturePass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    return tex2D(SourceSampler, float2(0.5, 0.5));
}

technique TextureTest
{
    pass Present
    {
        VertexShader = PostProcessVS;
        PixelShader = TexturePass;
    }
}
