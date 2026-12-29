// sRGB sample path: pass 0 stores linear 0.5 through a normal render target,
// pass 1 samples it with SRGB=true, so the backbuffer receives the linearized
// value (~0.214).

texture2D LinearTex { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; };
sampler2D LinearSamplerSrgb { Texture = LinearTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; SRGBTexture = true; };

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_WriteLinear(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(0.5, 0.5, 0.5, 1.0);
}

float4 PS_ReadSrgb(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(tex2D(LinearSamplerSrgb, uv).rgb, 1.0);
}

technique SrgbSample
{
    pass Write
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_WriteLinear;
        RenderTarget = LinearTex;
    }
    pass Read
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_ReadSrgb;
    }
}
