// Spatial pairing probe: the raw pass writes a coordinate-encoded colour and a
// depth that is a function of the same coordinates. Any flip, half-texel shift,
// stale frame or different UV mapping between COLOR and DEPTH shows as a
// channel offset from 0.5 at the sampled pixel.

texture BackBufferTex : COLOR;
texture DepthBufferTex : DEPTH;
sampler BackBufferSampler { Texture = BackBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler DepthSampler { Texture = DepthBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_Spatial(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float3 colour = tex2D(BackBufferSampler, uv).rgb;
    float depth = tex2D(DepthSampler, uv).x;
    float expected = (depth - 0.25 - 0.125 * colour.g) / 0.5;
    return float4(colour.r - expected + 0.5, colour.g - uv.y + 0.5, colour.r - uv.x + 0.5, 1.0);
}

technique SpatialPair
{
    pass Check
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Spatial;
    }
}
