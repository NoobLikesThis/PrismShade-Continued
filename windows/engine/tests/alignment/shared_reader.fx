// Reads the scratch texture declared by shared_writer.fx. ReShade shares
// texture objects across effects by unique name; the read must resolve to the
// writer's resource.

texture2D SharedTex { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; };
sampler2D SharedSampler { Texture = SharedTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_ReadShared(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(tex2D(SharedSampler, uv).rgb, 1.0);
}

technique SharedReader
{
    pass Read
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_ReadShared;
    }
}
