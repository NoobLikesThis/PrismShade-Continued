// Backbuffer sRGB write: linear 0.5 with SRGBWriteEnable lands in the UNORM
// backbuffer storage as the encoded byte (~0.735).

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_BackbufferSrgb(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(0.5, 0.5, 0.5, 1.0);
}

technique BackbufferSrgbWrite
{
    pass Write
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_BackbufferSrgb;
        SRGBWriteEnable = true;
    }
}
