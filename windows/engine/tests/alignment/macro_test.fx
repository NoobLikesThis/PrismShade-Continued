// Reports whether the compile-time frame format macros describe the
// B8G8R8A8_UNORM sRGB target ReShade sees: 8-bit, api::format 87, space 1.

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_Macros(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(BUFFER_COLOR_BIT_DEPTH == 8 ? 0.75 : 0.25,
                  BUFFER_COLOR_FORMAT == 87 ? 0.75 : 0.25,
                  BUFFER_COLOR_SPACE == 1 ? 0.75 : 0.25,
                  1.0);
}

technique MacroTest
{
    pass Read
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Macros;
    }
}
