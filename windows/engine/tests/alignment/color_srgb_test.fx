// Backbuffer sRGB sample: the COLOR semantic is bound through an sRGB view
// when the sampler asks for SRGB=true. Raw backbuffer content is 0.5.

texture BackBufferTex : COLOR;
sampler2D BackBufferSrgb { Texture = BackBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; SRGBTexture = true; };

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_ColorSrgb(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float3 colour = tex2D(BackBufferSrgb, uv).rgb;
    return float4(colour, 1.0);
}

technique ColorSrgbSample
{
    pass Read
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_ColorSrgb;
    }
}
