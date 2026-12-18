// PrismShade depth feed.
//
// This effect exists for one reason: the engine only resolves and binds the
// client's depth buffer for effects that declare a texture with the DEPTH
// semantic. The pass itself is a copy of the back buffer, so with this
// technique enabled the screen looks exactly the same.

texture DepthFeedTex : DEPTH;
sampler DepthFeedSampler
{
   Texture = DepthFeedTex;
};

texture BackBufferTex : COLOR;
sampler BackBufferSampler
{
   Texture = BackBufferTex;
};

void PrismDepthFeedVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
   uv = float2((id << 1) & 2, id & 2);
   position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PS_DepthFeed(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
   const float depth = tex2D(DepthFeedSampler, uv).x;
   float3 color = tex2D(BackBufferSampler, uv).rgb;

   // Keeps the DEPTH texture alive through the compiler: a depth value is never
   // below zero, so the branch is dead at runtime and never touches the image.
   if (depth < 0.0)
      color = 0.0;

   return float4(color, 1.0);
}

technique PrismDepthFeed < ui_tooltip = "Keeps the client's depth buffer resolved so PrismShade can read it. Does not change the image."; >
{
   pass
   {
      VertexShader = PrismDepthFeedVS;
      PixelShader = PS_DepthFeed;
   }
}
