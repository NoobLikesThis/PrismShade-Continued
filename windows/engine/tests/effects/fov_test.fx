// Measured FOV probe: red is VERTICAL_FOV over 180, green a second uniform
// that must never be treated as a field of view.

uniform float VERTICAL_FOV < ui_min = 60.0; ui_max = 80.0; > = 70.0;
uniform float OtherAngle = 70.0;

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 FovPass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    return float4(VERTICAL_FOV / 180.0, OtherAngle / 180.0, 0.0, 1.0);
}

technique FovTest
{
    pass Present
    {
        VertexShader = PostProcessVS;
        PixelShader = FovPass;
    }
}
