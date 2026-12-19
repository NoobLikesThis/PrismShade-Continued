// Writes a shared scratch texture. ReShade pools effect textures by unique
// name, so a second effect declaring the same texture reads this result.

texture2D SharedTex { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; };

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_WriteShared(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(0.25, 0.5, 0.75, 1.0);
}

technique SharedWriter
{
    pass Write
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_WriteShared;
        RenderTarget = SharedTex;
    }
}
