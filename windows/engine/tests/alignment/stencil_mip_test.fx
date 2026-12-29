// Stencil and mipmap path probe, modelled on MXAO's backbuffer setup:
// pass 0 writes colour and depth render targets with two mip levels;
// pass 1 writes stencil=1 where the generated depth mip matches this frame's
// depth; pass 2 writes the final colour only where stencil equals 1.

texture BackBufferTex : COLOR;
texture DepthBufferTex : DEPTH;
texture2D ColorRT { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; MipLevels = 2; };
texture2D DepthRT { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = R16F; MipLevels = 2; };

sampler BackBufferSampler { Texture = BackBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler DepthSampler { Texture = DepthBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler ColorRTSampler { Texture = ColorRT; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler DepthRTSampler { Texture = DepthRT; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

void PS_Setup(float4 position : SV_Position, float2 uv : TEXCOORD0,
              out float4 color : SV_Target0, out float depth : SV_Target1)
{
    color = float4(tex2D(BackBufferSampler, uv).rgb, 1.0);
    depth = tex2D(DepthSampler, uv).x;
}

float4 PS_Stencil(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    // Deliberately leave the left quarter with stencil untouched (0). A stale
    // stencil value left by an earlier technique would make pass 2 paint there.
    if (uv.x < 0.25)
        discard;

    float direct = tex2D(DepthSampler, uv).x;
    float mip = tex2Dlod(DepthRTSampler, float4(uv, 0, 1)).x;
    if (abs(direct - mip) > 0.02)
        discard;
    return float4(1.0, 1.0, 1.0, 1.0);
}

float4 PS_Apply(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(0.25, 0.5, 0.75, 1.0);
}

float4 PS_Stale(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(0.1, 0.1, 0.1, 1.0);
}

// Runs before StencilMip and marks the whole frame with stencil = 1.
technique StaleStencil
{
    pass Mark
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Stale;
        ClearRenderTargets = true;
        StencilEnable = true;
        StencilPass = REPLACE;
        StencilRef = 1;
    }
}

technique StencilMip
{
    pass Setup
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Setup;
        RenderTarget0 = ColorRT;
        RenderTarget1 = DepthRT;
    }
    pass StencilSetup
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Stencil;
        ClearRenderTargets = true;
        StencilEnable = true;
        StencilPass = REPLACE;
        StencilRef = 1;
    }
    pass Apply
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Apply;
        ClearRenderTargets = true;
        StencilEnable = true;
        StencilFunc = EQUAL;
        StencilPass = KEEP;
        StencilRef = 1;
    }
}
