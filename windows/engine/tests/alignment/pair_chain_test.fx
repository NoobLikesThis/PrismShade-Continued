// Second technique in the chain: must see the first technique's backbuffer
// write through COLOR and this frame's depth through DEPTH.

texture BackBufferTex : COLOR;
texture DepthBufferTex : DEPTH;
sampler BackBufferSampler { Texture = BackBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler DepthSampler { Texture = DepthBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_Chain(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float3 colour = tex2D(BackBufferSampler, uv).rgb;
    float depth = tex2D(DepthSampler, uv).x;
    return float4(colour.r + 0.25, depth, colour.b, 1.0);
}

technique PairChain
{
    pass Chain
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Chain;
    }
}
