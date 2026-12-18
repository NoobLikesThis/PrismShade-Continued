// Offline starter effects for PrismShade's external color capture.
texture2D PrismShadeBackBuffer : COLOR;
sampler2D PrismShadeScene { Texture = PrismShadeBackBuffer; };

uniform float Saturation <
   ui_type = "slider"; ui_label = "Saturation";
   ui_min = 0.0; ui_max = 2.0; ui_step = 0.01;
> = 1.2;
uniform float Contrast <
   ui_type = "slider"; ui_label = "Contrast";
   ui_min = 0.5; ui_max = 1.5; ui_step = 0.01;
> = 1.05;
uniform float Exposure <
   ui_type = "slider"; ui_label = "Exposure";
   ui_min = -2.0; ui_max = 2.0; ui_step = 0.01;
> = 0.0;
uniform float Sharpness <
   ui_type = "slider"; ui_label = "Sharpness";
   ui_min = 0.0; ui_max = 1.0; ui_step = 0.01;
> = 0.3;
uniform float VignetteStrength <
   ui_type = "slider"; ui_label = "Vignette";
   ui_min = 0.0; ui_max = 1.0; ui_step = 0.01;
> = 0.3;

void PrismShadeVS(uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)
{
   uv = float2((id << 1) & 2, id & 2);
   position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 PrismShadeColorPS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
   float3 color = tex2D(PrismShadeScene, uv).rgb * exp2(Exposure);
   float luminance = dot(color, float3(0.2126, 0.7152, 0.0722));
   color = lerp(luminance.xxx, color, Saturation);
   return float4(saturate((color - 0.5) * Contrast + 0.5), 1);
}

float4 PrismShadeSharpenPS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
   float2 pixel = float2(1.0 / BUFFER_WIDTH, 1.0 / BUFFER_HEIGHT);
   float3 center = tex2D(PrismShadeScene, uv).rgb;
   float3 neighbors = tex2D(PrismShadeScene, uv + float2(pixel.x, 0)).rgb
      + tex2D(PrismShadeScene, uv - float2(pixel.x, 0)).rgb
      + tex2D(PrismShadeScene, uv + float2(0, pixel.y)).rgb
      + tex2D(PrismShadeScene, uv - float2(0, pixel.y)).rgb;
   return float4(saturate(center + Sharpness * (center - neighbors * 0.25)), 1);
}

float4 PrismShadeVignettePS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
   float2 edge = uv * (1 - uv);
   float mask = pow(saturate(edge.x * edge.y * 16), 0.3);
   return float4(tex2D(PrismShadeScene, uv).rgb * lerp(1.0, mask, VignetteStrength), 1);
}

technique PrismShade_Color < ui_label = "Color grading"; ui_tooltip = "Saturation, contrast and exposure. Works without scene depth."; >
{
   pass { VertexShader = PrismShadeVS; PixelShader = PrismShadeColorPS; }
}
technique PrismShade_Sharpen < ui_label = "Sharpen"; ui_tooltip = "A gentle detail boost. Works without scene depth."; >
{
   pass { VertexShader = PrismShadeVS; PixelShader = PrismShadeSharpenPS; }
}
technique PrismShade_Vignette < ui_label = "Vignette"; ui_tooltip = "Darken the edges of the frame. Works without scene depth."; >
{
   pass { VertexShader = PrismShadeVS; PixelShader = PrismShadeVignettePS; }
}
