// Multi-pass colour/depth pairing probe. Every pass reads colour and depth at
// the same pixel; the final backbuffer pass reports any disagreement as a
// channel offset from 0.5. The pass chain mirrors a depth-using effect:
// offscreen targets first, then two passes that read and write the backbuffer.

texture BackBufferTex : COLOR;
texture DepthBufferTex : DEPTH;
texture2D TempA { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; };
texture2D TempB { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; };

sampler BackBufferSampler { Texture = BackBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler DepthSampler { Texture = DepthBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler TempASampler { Texture = TempA; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler TempBSampler { Texture = TempB; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_OffscreenA(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float colour = tex2D(BackBufferSampler, uv).r;
    float depth = tex2D(DepthSampler, uv).x;
    return float4(colour, depth, 0.0, 1.0);
}

float4 PS_OffscreenB(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 a = tex2D(TempASampler, uv);
    float colour = tex2D(BackBufferSampler, uv).r;
    float depth = tex2D(DepthSampler, uv).x;
    return float4(colour, depth, a.g, 1.0);
}

float4 PS_BackbufferCopy(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 b = tex2D(TempBSampler, uv);
    float depth = tex2D(DepthSampler, uv).x;
    return float4(b.r, b.g, depth, 1.0);
}

float4 PS_Verify(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    // COLOR must be the previous pass's backbuffer output; DEPTH must still be
    // this frame's depth; TempB holds the earlier semantic samples.
    float4 previous = tex2D(BackBufferSampler, uv);
    float4 b = tex2D(TempBSampler, uv);
    float depth = tex2D(DepthSampler, uv).x;
    return float4(previous.g - depth + 0.5, previous.r - b.r + 0.5, previous.b - depth + 0.5, 1.0);
}

technique FramePair
{
    pass OffscreenA
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_OffscreenA;
        RenderTarget = TempA;
    }
    pass OffscreenB
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_OffscreenB;
        RenderTarget = TempB;
    }
    pass BackbufferCopy
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_BackbufferCopy;
    }
    pass Verify
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Verify;
    }
}
