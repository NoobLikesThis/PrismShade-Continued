// Depth positive control: the engine must bind the supplied depth texture as
// the DEPTH semantic, so the output equals the cleared depth value.

texture DepthBufferTex : DEPTH;
sampler DepthSampler
{
    Texture = DepthBufferTex;
    Filter = POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord = float2((id << 1) & 2, id & 2);
    position = float4(texcoord * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 DepthPass(float4 position : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target
{
    float depth = tex2D(DepthSampler, float2(0.5, 0.5)).x;

    return float4(depth, depth, depth, 1.0);
}

technique DepthTest
{
    pass Present
    {
        VertexShader = PostProcessVS;
        PixelShader = DepthPass;
    }
}
