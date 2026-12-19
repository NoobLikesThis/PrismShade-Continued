// sRGB write path: pass 0 writes linear 0.5 into an RGBA8 target with
// SRGBWriteEnable, so storage holds the sRGB-encoded byte (~0.735). Pass 1
// samples it with a normal (non-sRGB) sampler, so the backbuffer receives the
// encoded value.

texture2D LinearTex { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; };
sampler2D LinearSampler { Texture = LinearTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_WriteSrgb(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(0.5, 0.5, 0.5, 1.0);
}

float4 PS_Copy(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return tex2D(LinearSampler, uv);
}

technique SrgbWrite
{
    pass Write
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_WriteSrgb;
        RenderTarget = LinearTex;
        SRGBWriteEnable = true;
    }
    pass Copy
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Copy;
    }
}
