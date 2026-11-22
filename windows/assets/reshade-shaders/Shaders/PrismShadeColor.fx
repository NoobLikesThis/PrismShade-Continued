// PrismShade's built-in look.
//
// Three techniques, each its own pass, so a preset can enable them one at a time
// and ReShade's technique list shows what is actually running. The shader reads
// the back buffer only: no depth, no camera, nothing the external capture does
// not carry.
#include "ReShade.fxh"

uniform float PS_Saturation <
   ui_type = "slider";
   ui_min = 0.0; ui_max = 2.0; ui_step = 0.01;
   ui_label = "Saturation";
   ui_category = "Colour";
   ui_tooltip = "0 is greyscale, 1 leaves the frame alone.";
> = 1.08;

uniform float PS_Contrast <
   ui_type = "slider";
   ui_min = 0.5; ui_max = 1.5; ui_step = 0.01;
   ui_label = "Contrast";
   ui_category = "Colour";
> = 1.04;

uniform float PS_Exposure <
   ui_type = "slider";
   ui_min = -2.0; ui_max = 2.0; ui_step = 0.01;
   ui_label = "Exposure";
   ui_category = "Colour";
   ui_tooltip = "Stops. The game's own exposure is left untouched.";
> = 0.0;

uniform float PS_Sharpness <
   ui_type = "slider";
   ui_min = 0.0; ui_max = 1.0; ui_step = 0.01;
   ui_label = "Sharpness";
   ui_category = "Sharpen";
> = 0.30;

uniform float PS_Vignette <
   ui_type = "slider";
   ui_min = 0.0; ui_max = 1.0; ui_step = 0.01;
   ui_label = "Vignette";
   ui_category = "Vignette";
> = 0.25;

float3 grade(float3 colour)
{
   colour *= exp2(PS_Exposure);
   const float luma = dot(colour, float3(0.2126, 0.7152, 0.0722));
   colour = lerp(luma.xxx, colour, PS_Saturation);
   return saturate((colour - 0.5) * PS_Contrast + 0.5);
}

float3 PS_ColorPass(float4 position : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
   return grade(tex2D(ReShade::BackBuffer, uv).rgb);
}

float3 PS_SharpenPass(float4 position : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
   const float2 pixel = ReShade::PixelSize;
   const float3 centre = tex2D(ReShade::BackBuffer, uv).rgb;
   const float3 neighbours = tex2D(ReShade::BackBuffer, uv + float2(-pixel.x, 0.0)).rgb
      + tex2D(ReShade::BackBuffer, uv + float2(pixel.x, 0.0)).rgb
      + tex2D(ReShade::BackBuffer, uv + float2(0.0, -pixel.y)).rgb
      + tex2D(ReShade::BackBuffer, uv + float2(0.0, pixel.y)).rgb;
   // Unsharp against the four-tap average, clamped so a hard edge cannot ring
   // past the range the frame already had.
   const float3 sharpened = centre + PS_Sharpness * (centre - neighbours * 0.25);
   return clamp(sharpened, min(centre, neighbours * 0.25), max(centre, neighbours * 0.25));
}

float3 PS_VignettePass(float4 position : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
   const float2 edge = uv * (1.0 - uv);
   const float mask = pow(saturate(edge.x * edge.y * 16.0), 0.3);
   return tex2D(ReShade::BackBuffer, uv).rgb * lerp(1.0, mask, PS_Vignette);
}

technique PrismShade_Color <
   ui_label = "Colour";
   ui_tooltip = "Saturation, contrast and exposure. Works without scene depth.";
>
{
   pass
   {
      VertexShader = PostProcessVS;
      PixelShader = PS_ColorPass;
   }
}

technique PrismShade_Sharpen <
   ui_label = "Sharpen";
   ui_tooltip = "A gentle detail boost. Works without scene depth.";
>
{
   pass
   {
      VertexShader = PostProcessVS;
      PixelShader = PS_SharpenPass;
   }
}

technique PrismShade_Vignette <
   ui_label = "Vignette";
   ui_tooltip = "Darken the edges of the frame.";
>
{
   pass
   {
      VertexShader = PostProcessVS;
      PixelShader = PS_VignettePass;
   }
}
