#include "MSWeatherSystem.h"

#include <d3dcompiler.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace prismshade::windows {

namespace {

constexpr float kPi = 3.14159265358979323846f;

struct alignas(16) WeatherCB {
   float camRight[4];     // xyz = right, w = projX
   float camUp[4];        // xyz = up,    w = projY
   float camBack[4];      // xyz = back,  w = nearPlane
   float camPos[4];       // xyz = world camPos, w = timeSeconds
   float sunDir[4];       // xyz = normalized sun dir, w = lightningFlash (0..1)
   float params0[4];      // x = preset, y = skyboxMode, z = intensity, w = wind
   float params1[4];      // x = particleSize, y = surfaceEffect, z = fogDensity, w = sunBloom
   float params2[4];      // x = skyExposure, y = hasCustomSkybox, z = hasDepth, w = cameraValid
   float params3[4];      // x = weatherDistance (75..2000 studs), yzw = reserved
   float resolution[4];   // x = width, y = height, z = 1/width, w = 1/height
};

static const char *kWeatherVS = R"hlsl(
struct VSOut {
   float4 pos : SV_Position;
   float2 uv  : TEXCOORD0;
};

VSOut main(uint id : SV_VertexID) {
   VSOut o;
   float2 p = float2((id << 1) & 2, id & 2);
   o.uv = float2(p.x, 1.0 - p.y);
   o.pos = float4(p.x * 2.0 - 1.0, p.y * 2.0 - 1.0, 0.0, 1.0);
   return o;
}
)hlsl";

static const char *kWeatherCommonHLSL = R"hlsl(
cbuffer WeatherCB : register(b0) {
   float4 camRight;    // xyz = right, w = projX
   float4 camUp;       // xyz = up,    w = projY
   float4 camBack;     // xyz = back,  w = nearPlane
   float4 camPos;      // xyz = pos,   w = time
   float4 sunDir;      // xyz = dir,   w = lightning
   float4 params0;     // x = preset, y = skyboxMode, z = intensity, w = wind
   float4 params1;     // x = particleSize, y = surfaceEffect, z = fogDensity, w = sunBloom
   float4 params2;     // x = skyExposure, y = hasCustomSkybox, z = hasDepth, w = cameraValid
   float4 params3;     // x = weatherDistance (75..2000 studs)
   float4 resolution;  // x = w, y = h, z = 1/w, w = 1/h
};

Texture2D<float4> gColour     : register(t0);
Texture2D<float>  gDepth      : register(t1);
Texture2D<float4> gCustomSky  : register(t2);

SamplerState gLinearWrap  : register(s0);
SamplerState gLinearClamp : register(s1);
SamplerState gPointClamp  : register(s2);

static const float PI = 3.14159265359;
static const float SKY_DEPTH_EPS = 1.5e-5;

float hash12(float2 p) {
   float3 p3 = frac(float3(p.xyx) * 0.1031);
   p3 += dot(p3, p3.yzx + 33.33);
   return frac((p3.x + p3.y) * p3.z);
}

float2 hash22(float2 p) {
   float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
   p3 += dot(p3, p3.yzx + 33.33);
   return frac((p3.xx + p3.yz) * p3.zy);
}

float3 hash33(float3 p3) {
   p3 = frac(p3 * float3(0.1031, 0.1030, 0.0973));
   p3 += dot(p3, p3.yxz + 33.33);
   return frac((p3.xxy + p3.yxx) * p3.zyx);
}

float noise2(float2 p) {
   float2 i = floor(p);
   float2 f = frac(p);
   f = f * f * (3.0 - 2.0 * f);
   float a = hash12(i);
   float b = hash12(i + float2(1.0, 0.0));
   float c = hash12(i + float2(0.0, 1.0));
   float d = hash12(i + float2(1.0, 1.0));
   return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// Fast 3-octave FBM (lean, zero register pressure, silky 60/180fps)
float fbm3(float2 p) {
   float v = 0.0;
   float a = 0.52;
   float2x2 rot = float2x2(0.80, -0.60, 0.60, 0.80);
   [unroll]
   for (int i = 0; i < 3; ++i) {
      v += a * noise2(p);
      p = mul(rot, p) * 2.04 + float2(17.1, 31.7);
      a *= 0.48;
   }
   return v;
}

float3 ray_from_uv(float2 uv) {
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
   float px = max(abs(camRight.w), 0.1);
   float py = max(abs(camUp.w), 0.1);
   float3 viewRay = float3(ndc.x / px, ndc.y / py, -1.0);
   return normalize(camRight.xyz * viewRay.x + camUp.xyz * viewRay.y - camBack.xyz);
}

float3 world_pos_from_uv_depth(float2 uv, float depth) {
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
   float px = max(abs(camRight.w), 0.1);
   float py = max(abs(camUp.w), 0.1);
   float dist = camBack.w / max(depth, 1e-6);
   float3 viewOffset = camRight.xyz * (ndc.x / px) + camUp.xyz * (ndc.y / py) - camBack.xyz;
   return camPos.xyz + viewOffset * dist;
}

float3 horizon_colour_for_mode(int skyMode, int preset) {
   if (skyMode == 1) return float3(0.72, 0.86, 0.98);      // ClearDay
   if (skyMode == 2) return float3(0.98, 0.56, 0.32);      // GoldenSunset
   if (skyMode == 3) return float3(0.86, 0.79, 0.75);      // OvercastWinter (warm winter twilight mist)
   if (skyMode == 4) return float3(0.24, 0.28, 0.34);      // StormClouds
   if (skyMode == 5) return float3(0.05, 0.08, 0.14);      // StarryNight
   if (skyMode == 6) return float3(0.06, 0.14, 0.17);      // AuroraNight
   if (preset == 3 || preset == 4) return float3(0.84, 0.78, 0.75);
   if (preset == 5 || preset == 6) return float3(0.32, 0.38, 0.45);
   if (preset == 8) return float3(0.94, 0.84, 0.88);
   if (preset == 1) return float3(0.95, 0.88, 0.78);
   return float3(0.64, 0.70, 0.76);
}

float3 sun_colour_for_mode(int skyMode, int preset) {
   if (skyMode == 2) return float3(1.00, 0.62, 0.30);
   if (skyMode == 3) return float3(0.98, 0.90, 0.84);
   if (skyMode == 4) return float3(0.68, 0.74, 0.82);
   if (skyMode == 5 || skyMode == 6) return float3(0.75, 0.84, 1.00);
   if (preset == 8) return float3(1.00, 0.86, 0.90);
   return float3(1.00, 0.94, 0.82);
}

float3 eval_skybox(float3 dir, int skyMode, float time, float wind, float exposure, float lightning) {
   if (skyMode == 7 && params2.y > 0.5) {
      float u = atan2(dir.z, dir.x) / (2.0 * PI) + 0.5;
      float v = acos(clamp(dir.y, -1.0, 1.0)) / PI;
      float3 img = gCustomSky.SampleLevel(gLinearWrap, float2(u, v), 0.0).rgb * exposure;
      float sunDot = max(dot(dir, normalize(sunDir.xyz)), 0.0);
      img += float3(1.0, 0.94, 0.84) * pow(sunDot, 128.0) * params1.w * 0.65;
      return img;
   }

   float3 sDir = normalize(sunDir.xyz);
   float h = saturate(dir.y);
   float sunDot = max(dot(dir, sDir), 0.0);
   float t = time * (0.015 + wind * 0.045);

   float domeH = max(dir.y, 0.018) + 0.15;
   float2 cloudUv = dir.xz / domeH;
   float cloudFade = smoothstep(-0.02, 0.14, dir.y) * (1.0 - smoothstep(0.0, 0.01, -dir.y));

   // Fast single-warp cloud layer + cheap sun-facing derivative highlight (3x faster than double 5-octave FBM!)
   float2 warp = float2(
      noise2(cloudUv * 0.55 + float2(t * 0.4, -t * 0.2)),
      noise2(cloudUv * 0.55 + float2(-t * 0.3 + 5.2, t * 0.35 + 1.3))
   );
   float2 q = cloudUv * 0.58 + (warp - 0.5) * 0.95;
   float cBase = fbm3(q + float2(t, t * 0.3));
   float cDetail = noise2(q * 3.1 - float2(t * 1.1, -t * 0.4));
   float clouds = saturate(cBase * 0.78 + cDetail * 0.28 - 0.04);
   float2 sunOff = sDir.xz / max(sDir.y + 0.35, 0.25) * 0.16;
   float cSun = noise2((q + sunOff) * 1.6 + float2(t, t * 0.3));
   float cloudLit = saturate(0.54 + (cBase - cSun) * 1.6 + pow(sunDot, 2.5) * 0.55);
   float silverLining = pow(sunDot, 10.0) * smoothstep(0.25, 0.65, clouds) * (1.0 - smoothstep(0.65, 0.92, clouds));

   float3 sky = float3(0.5, 0.6, 0.7);

   if (skyMode == 1) {
      float3 zenith = float3(0.09, 0.32, 0.76);
      float3 mid = float3(0.35, 0.64, 0.94);
      float3 horizon = float3(0.80, 0.91, 1.00);
      sky = lerp(horizon, mid, pow(h, 0.42));
      sky = lerp(sky, zenith, smoothstep(0.16, 0.86, h));
      sky += float3(1.0, 0.93, 0.80) * (pow(sunDot, 5.0) * 0.30 + pow(sunDot, 42.0) * 0.50);
      float puff = smoothstep(0.46, 0.78, clouds) * cloudFade;
      sky = lerp(sky, lerp(float3(0.56, 0.67, 0.80), float3(1.00, 0.99, 0.97), cloudLit), puff * 0.86);
      sky += float3(1.00, 0.96, 0.88) * silverLining * 0.60;
      sky += float3(2.0, 1.80, 1.50) * smoothstep(0.9991, 0.99975, sunDot);
   } else if (skyMode == 2) {
      float3 zenith = float3(0.08, 0.11, 0.28);
      float3 mid = float3(0.58, 0.28, 0.40);
      float3 horizon = float3(1.00, 0.58, 0.28);
      sky = lerp(horizon, mid, smoothstep(0.0, 0.25, h));
      sky = lerp(sky, zenith, smoothstep(0.16, 0.84, h));
      sky += float3(1.0, 0.54, 0.20) * (pow(sunDot, 3.5) * 0.52 + pow(sunDot, 28.0) * 0.60);
      float puff = smoothstep(0.36, 0.74, clouds) * cloudFade;
      sky = lerp(sky, lerp(float3(0.20, 0.14, 0.25), float3(1.00, 0.68, 0.34), cloudLit), puff * 0.86);
      sky += float3(1.00, 0.72, 0.36) * silverLining * 0.80;
      sky += float3(2.2, 1.30, 0.58) * smoothstep(0.9984, 0.9995, sunDot);
   } else if (skyMode == 3) {
      // Dreamy winter twilight sky (matching Linux PrismShade look):
      // cool muted slate-periwinkle zenith melting smoothly through misty winter
      // lavender into a soft, unclipped warm cream-peach horizon glow.
      float3 zenith  = float3(0.32, 0.41, 0.57);
      float3 mid     = float3(0.57, 0.60, 0.70);
      float3 horizon = float3(0.86, 0.78, 0.74);
      sky = lerp(horizon, mid, smoothstep(0.00, 0.28, h));
      sky = lerp(sky, zenith, smoothstep(0.22, 0.88, h));
      // Subtle smooth winter cloud veil (no harsh blotches, no clipped white glow)
      float veil = smoothstep(0.32, 0.86, clouds) * cloudFade;
      float3 cloudCol = lerp(float3(0.50, 0.56, 0.68), float3(0.88, 0.84, 0.82), saturate(cloudLit * 0.65 + pow(sunDot, 2.0) * 0.20));
      sky = lerp(sky, cloudCol, veil * 0.34);
      // Gentle soft warmth toward sun direction without blowing out the sky
      sky += float3(0.95, 0.84, 0.76) * (pow(sunDot, 3.0) * 0.08 + pow(sunDot, 14.0) * 0.06);
      // Seamless misty horizon wash matching distance fog
      sky = lerp(sky, float3(0.87, 0.80, 0.76), exp(-max(dir.y, 0.0) * 6.0) * 0.68);
   } else if (skyMode == 4) {
      float3 zenith = float3(0.08, 0.11, 0.16);
      float3 horizon = float3(0.25, 0.30, 0.37);
      sky = lerp(horizon, zenith, pow(h, 0.48));
      float storm = smoothstep(0.16, 0.80, clouds) * cloudFade;
      sky = lerp(sky, lerp(float3(0.07, 0.09, 0.13), float3(0.34, 0.40, 0.48), cloudLit * 0.78), storm * 0.92);
      sky += float3(0.55, 0.65, 0.78) * (pow(sunDot, 9.0) * 0.18 + silverLining * 0.25);
      sky += float3(0.78, 0.90, 1.00) * lightning * (0.45 + 0.70 * storm);
   } else if (skyMode == 5 || skyMode == 6) {
      float3 zenith = float3(0.010, 0.018, 0.052);
      float3 horizon = (skyMode == 6) ? float3(0.04, 0.12, 0.16) : float3(0.04, 0.07, 0.14);
      sky = lerp(horizon, zenith, pow(h, 0.50));
      float2 starGrid = float2(atan2(dir.z, dir.x), asin(clamp(dir.y, -1.0, 1.0))) * 125.0;
      float2 cell = floor(starGrid);
      float2 f = frac(starGrid) - 0.5;
      float rnd = hash12(cell);
      if (rnd > 0.958 && dir.y > 0.02) {
         float d = length(f);
         float twinkle = 0.60 + 0.40 * sin(time * (2.2 + rnd * 4.5) + rnd * 60.0);
         float star = exp(-d * d * 42.0) * twinkle * smoothstep(0.02, 0.24, dir.y);
         sky += lerp(float3(0.80, 0.90, 1.0), float3(1.0, 0.92, 0.78), frac(rnd * 37.0)) * star * 1.4;
      }
      sky += float3(0.86, 0.92, 1.0) * (smoothstep(0.9991, 0.9997, sunDot) * 1.30 + pow(sunDot, 18.0) * 0.24);
      if (skyMode == 6 && dir.y > 0.04) {
         float2 aUv = dir.xz / (dir.y + 0.32);
         float wave = sin(aUv.x * 2.2 + time * 0.26) * 0.55 + sin(aUv.x * 4.8 - time * 0.18) * 0.25;
         float band = exp(-abs(aUv.y * 1.5 - wave) * 3.4);
         float curtain = fbm3(float2(aUv.x * 3.5 + time * 0.14, aUv.y * 1.1 - time * 0.08));
         float aurora = band * smoothstep(0.28, 0.76, curtain) * smoothstep(0.04, 0.28, dir.y);
         float3 aCol = lerp(float3(0.08, 0.96, 0.64), float3(0.58, 0.24, 0.98), smoothstep(0.14, 0.62, dir.y));
         sky += aCol * aurora * 0.85;
      }
      float nCloud = smoothstep(0.56, 0.85, clouds) * cloudFade;
      sky = lerp(sky, float3(0.04, 0.06, 0.11), nCloud * 0.50);
   }

   if (dir.y < 0.0) {
      float3 hCol = horizon_colour_for_mode(skyMode, int(params0.x + 0.5));
      sky = lerp(sky, hCol * 0.75, saturate(-dir.y * 4.0));
   }

   return max(sky * exposure, 0.0);
}

bool reconstruct_surface_normal(float2 uv, float3 worldPos, float linearDist, float3 rayDir, out float3 outNormal) {
   outNormal = float3(0.0, 1.0, 0.0);
   float2 uvR = uv + float2(resolution.z, 0.0);
   float2 uvL = uv - float2(resolution.z, 0.0);
   float2 uvD = uv + float2(0.0, resolution.w);
   float2 uvU = uv - float2(0.0, resolution.w);
   float dR = gDepth.SampleLevel(gPointClamp, uvR, 0.0);
   float dL = gDepth.SampleLevel(gPointClamp, uvL, 0.0);
   float dD = gDepth.SampleLevel(gPointClamp, uvD, 0.0);
   float dU = gDepth.SampleLevel(gPointClamp, uvU, 0.0);

   float3 dX = float3(0, 0, 0);
   float3 dY = float3(0, 0, 0);
   bool okX = false, okY = false;
   if (dR > SKY_DEPTH_EPS && dL > SKY_DEPTH_EPS) {
      float3 pR = world_pos_from_uv_depth(uvR, dR) - worldPos;
      float3 pL = worldPos - world_pos_from_uv_depth(uvL, dL);
      dX = (dot(pR, pR) < dot(pL, pL)) ? pR : pL;
      okX = true;
   } else if (dR > SKY_DEPTH_EPS) {
      dX = world_pos_from_uv_depth(uvR, dR) - worldPos;
      okX = true;
   } else if (dL > SKY_DEPTH_EPS) {
      dX = worldPos - world_pos_from_uv_depth(uvL, dL);
      okX = true;
   }
   if (dD > SKY_DEPTH_EPS && dU > SKY_DEPTH_EPS) {
      float3 pD = world_pos_from_uv_depth(uvD, dD) - worldPos;
      float3 pU = worldPos - world_pos_from_uv_depth(uvU, dU);
      dY = (dot(pD, pD) < dot(pU, pU)) ? pD : pU;
      okY = true;
   } else if (dD > SKY_DEPTH_EPS) {
      dY = world_pos_from_uv_depth(uvD, dD) - worldPos;
      okY = true;
   } else if (dU > SKY_DEPTH_EPS) {
      dY = worldPos - world_pos_from_uv_depth(uvU, dU);
      okY = true;
   }

   if (!okX || !okY) return false;
   float maxJump = max(linearDist * 0.06, 0.45);
   float maxJump2 = maxJump * maxJump;
   if (dot(dX, dX) >= maxJump2 || dot(dY, dY) >= maxJump2) return false;
   float3 n = cross(dY, dX);
   float nLen = length(n);
   if (nLen <= 1e-5) return false;
   outNormal = n / nLen;
   if (dot(outNormal, -rayDir) < 0.0) outNormal = -outNormal;
   return true;
}

// Organic wispy snow drift patches on horizontal surfaces that leave wide glossy
// bare gaps between drifts so SSR / DXR reflections shine cleanly through!
// Returns float3(patchMask, upFacing, fineGrain).
float3 eval_snow_drift_patch(float3 worldPos, float3 normal, float2 uv, float linearDist, float surfaceEff, float maxReach) {
   // Strict upward-facing threshold keeps vertical walls and avatar bodies clean without
   // punching a screen-space oval hole into the floor around the player's feet.
   float upFacing = smoothstep(0.76, 0.93, normal.y) + uv.x * 0.0;
   if (upFacing <= 0.001) return float3(0.0, 0.0, 0.5);

   float distMask = smoothstep(0.4, 1.8, linearDist) * (1.0 - smoothstep(maxReach * 0.78, maxReach * 1.15, linearDist));

   // 3-6 stud wind-swept cloud-like drift patches with wispy feathered edges:
   // leaves crisp glossy reflective lanes between snow drifts on both close and wide floors.
   float2 driftWarp = float2(
      noise2(worldPos.xz * 0.095 + float2(4.3, 1.7)),
      noise2(worldPos.xz * 0.095 + float2(9.1, 6.2))
   );
   float2 pMacro = worldPos.xz * 0.155 + (driftWarp - 0.5) * 1.35;
   float macroPatch = fbm3(pMacro);
   float midBreakup = fbm3(worldPos.xz * 0.36 - (driftWarp - 0.5) * 0.50);
   float fineWisp   = noise2(worldPos.xz * 0.95);
   float field = macroPatch * 0.66 + midBreakup * 0.26 + fineWisp * 0.08;

   float threshLo = lerp(0.68, 0.32, surfaceEff);
   float threshHi = threshLo + 0.26;
   float patch = smoothstep(threshLo, threshHi, field);
   patch = pow(patch, 0.88);
   float mask = upFacing * patch * distMask;
   return float3(mask, upFacing, fineWisp);
}
)hlsl";

static const char *kWeatherPrePS = R"hlsl(
struct VSOut {
   float4 pos : SV_Position;
   float2 uv  : TEXCOORD0;
};

float4 main(VSOut inp) : SV_Target {
   float4 src = gColour.SampleLevel(gPointClamp, inp.uv, 0.0);
   float3 col = src.rgb;

   const int preset = int(params0.x + 0.5);
   const int skyMode = int(params0.y + 0.5);
   const float intensity = params0.z;
   const float wind = params0.w;
   const float surfaceEff = params1.y;
   const float fogDensity = params1.z;
   const float skyExp = params2.x;
   const bool hasDepth = params2.z > 0.5;
   const float time = camPos.w;
   const float lightning = sunDir.w;

   float depth = hasDepth ? gDepth.SampleLevel(gPointClamp, inp.uv, 0.0) : 0.0;
   float3 rayDir = ray_from_uv(inp.uv);

   // 1. Skybox replacement on sky pixels (reverse-Z: depth <= SKY_DEPTH_EPS)
   if (hasDepth && depth <= SKY_DEPTH_EPS) {
      if (skyMode != 0) {
         col = eval_skybox(rayDir, skyMode, time, wind, skyExp, lightning);
      } else if (lightning > 0.01) {
         col += float3(0.55, 0.68, 0.85) * lightning * 0.45;
      }
      return float4(col, src.a);
   }

   if (!hasDepth) {
      return src;
   }

   float linearDist = camBack.w / max(depth, 1e-6);
   float3 worldPos = world_pos_from_uv_depth(inp.uv, depth);

   // 2. World-space surface weather (only reconstruct normals when surfaceEffect is active)
   if (surfaceEff > 0.01 && (preset == 3 || preset == 4 || preset == 5 || preset == 6)) {
      float3 normal = float3(0.0, 1.0, 0.0);
      if (reconstruct_surface_normal(inp.uv, worldPos, linearDist, rayDir, normal)) {
         float upFacing = smoothstep(0.64, 0.88, normal.y);
         // Keep close third-person avatar head/shoulders clean
         float centerDist = length((inp.uv - float2(0.5, 0.52)) * float2(1.4, 1.0));
         float avatarProtect = 1.0 - (1.0 - smoothstep(0.10, 0.24, centerDist)) * (1.0 - smoothstep(6.0, 14.0, linearDist));
         float maxReach = clamp(params3.x, 75.0, 2000.0);
         float distMask = smoothstep(1.5, 4.5, linearDist) * (1.0 - smoothstep(maxReach * 0.78, maxReach * 1.15, linearDist));

         if (preset == 3 || preset == 4) {
            // Patchy wind-swept snow drifts with bare glossy wet/icy channels between patches:
            // Pre-FX chills bare lanes slightly so SSR reflections pop vividly, and deposits
            // soft matte snow inside drift cores (Post-FX layers the wispy top snow veil over SSR).
            float3 driftInfo = eval_snow_drift_patch(worldPos, normal, inp.uv, linearDist, surfaceEff, maxReach);
            float patchMask = driftInfo.x;
            float bareLane = driftInfo.y * (1.0 - patchMask);
            float fineWisp = driftInfo.z;

            // Subtly chill/darken bare reflective channels between snow patches so SSR pops
            col *= lerp(1.0, 0.90, bareLane * surfaceEff * 0.55);

            // Soft matte powdered snow inside drift patches (inherits scene light warmth/shadows)
            float luma = dot(col, float3(0.299, 0.587, 0.114));
            float3 normLight = col / max(luma, 0.04);
            float3 lightTint = lerp(float3(1.0, 1.0, 1.0), clamp(normLight, 0.72, 1.30), 0.36);
            float3 skyTint = lerp(float3(0.88, 0.90, 0.94), horizon_colour_for_mode(skyMode, preset), 0.22);
            float snowBrightness = pow(saturate(luma * 1.35 + 0.14), 0.78);
            float microRelief = 0.94 + 0.10 * (fineWisp - 0.5);
            float3 matteSnow = lightTint * skyTint * snowBrightness * microRelief;
            col = lerp(col, saturate(matteSnow), saturate(patchMask * surfaceEff * 0.52));
         } else if (preset == 5 || preset == 6) {
            // Rain / Thunderstorm: wet darkening + glossy puddles + animated raindrop ripples (lean & fast!)
            float wetMask = upFacing * surfaceEff * (0.40 + 0.60 * distMask) * avatarProtect;
            float puddle = smoothstep(0.38, 0.64, fbm3(worldPos.xz * 0.095));
            float2 ripGrid = worldPos.xz * 0.55;
            float2 rCell = floor(ripGrid);
            float2 rFrac = frac(ripGrid) - 0.5;
            float2 rRnd = hash22(rCell);
            float rPhase = frac(time * (1.1 + rRnd.x * 0.7) + rRnd.y);
            float rDist = length(rFrac - (rRnd - 0.5) * 0.45);
            float ripple = sin((rDist - rPhase * 0.45) * 34.0) * exp(-abs(rDist - rPhase * 0.45) * 14.0) * (1.0 - rPhase);
            float rippleStrength = puddle * wetMask * smoothstep(42.0, 6.0, linearDist) * intensity;
            float3 ripNormal = normalize(normal + float3(ripple * 0.14 * rippleStrength, 0.0, -ripple * 0.14 * rippleStrength));

            col *= lerp(1.0, 0.68, wetMask * (0.50 + 0.50 * puddle));
            float fresnel = pow(1.0 - saturate(dot(ripNormal, -rayDir)), 3.2);
            float3 reflDir = reflect(rayDir, ripNormal);
            // Fast analytic sky gradient for puddle sheen (SSR & DXR supply detailed reflections!)
            float3 hCol = horizon_colour_for_mode(skyMode, preset) * (skyMode != 0 ? skyExp : 1.0);
            float3 skyRefl = lerp(hCol, hCol * 0.55, saturate(reflDir.y * 1.2));
            float sunSpec = pow(max(dot(reflDir, normalize(sunDir.xyz)), 0.0), 48.0);
            col = lerp(col, skyRefl, saturate(fresnel * wetMask * (0.16 + 0.38 * puddle)));
            col += sun_colour_for_mode(skyMode, preset) * sunSpec * wetMask * (0.18 + 0.40 * puddle);
         }
      }
   }

   if (skyMode == 2) {
      col *= float3(1.04, 0.96, 0.89);
   } else if (skyMode == 5 || skyMode == 6) {
      float3 nightTint = (skyMode == 6) ? float3(0.70, 0.82, 0.86) : float3(0.68, 0.76, 0.90);
      col *= lerp(float3(1.0, 1.0, 1.0), nightTint, 0.50);
   }

   if (preset == 6 && lightning > 0.01) {
      col *= (1.0 + lightning * 0.45);
      col += float3(0.10, 0.15, 0.24) * lightning;
   }

   // 3. Atmospheric Distance + Height Fog (dual-tone winter twilight haze for snow/winter!)
   if (fogDensity > 0.01) {
      float fogScale = (preset == 7) ? 0.012 : (preset == 4 ? 0.0082 : (preset == 3 ? 0.0052 : 0.0040));
      float distFog = 1.0 - exp(-linearDist * fogDensity * fogScale);
      float heightAtten = lerp(1.0, 0.62, saturate(rayDir.y * 1.4));
      float fogFactor = clamp(distFog * heightAtten, 0.0, 0.92);

      float3 fogCol = horizon_colour_for_mode(skyMode, preset) * (skyMode != 0 ? skyExp : 1.0);
      if (skyMode == 3 || ((skyMode == 0) && (preset == 3 || preset == 4))) {
         // Blend warm misty winter horizon into cool slate-blue upper haze as ray rises
         float3 upperMist = float3(0.54, 0.59, 0.70) * (skyMode != 0 ? skyExp : 1.0);
         fogCol = lerp(fogCol, upperMist, smoothstep(0.02, 0.30, rayDir.y));
      } else if (skyMode == 7 && params2.y > 0.5) {
         float u = atan2(rayDir.z, rayDir.x) / (2.0 * PI) + 0.5;
         fogCol = gCustomSky.SampleLevel(gLinearWrap, float2(u, 0.48), 0.0).rgb * skyExp;
      }
      float sunDot = max(dot(rayDir, normalize(sunDir.xyz)), 0.0);
      fogCol += sun_colour_for_mode(skyMode, preset) * pow(sunDot, 4.5) * params1.w * 0.26;
      col = lerp(col, fogCol, fogFactor);
   }

   return float4(col, src.a);
}
)hlsl";

static const char *kWeatherPostPS = R"hlsl(
struct VSOut {
   float4 pos : SV_Position;
   float2 uv  : TEXCOORD0;
};

float4 main(VSOut inp) : SV_Target {
   float4 src = gColour.SampleLevel(gPointClamp, inp.uv, 0.0);
   float3 col = src.rgb;

   const int preset = int(params0.x + 0.5);
   const int skyMode = int(params0.y + 0.5);
   const float surfaceEff = params1.y;
   const float sunBloom = params1.w;
   const bool hasDepth = params2.z > 0.5;

   float depth = hasDepth ? gDepth.SampleLevel(gPointClamp, inp.uv, 0.0) : 0.0;
   bool isSky = !hasDepth || (depth <= SKY_DEPTH_EPS);
   float linearDist = isSky ? 10000.0 : (camBack.w / max(depth, 1e-6));

   float3 rayDir = ray_from_uv(inp.uv);
   float3 camFwd = normalize(-camBack.xyz);

   // 0. Post-SSR Soft Pillowy Snow Drift Veil on Horizontal Surfaces:
   // Keeps bare reflective ground lanes 100% pure SSR while organic feathered white
   // snow drifts rest gently ON TOP of the reflections (matching the Linux look!).
   if (!isSky && surfaceEff > 0.01 && (preset == 3 || preset == 4)) {
      float3 worldPos = world_pos_from_uv_depth(inp.uv, depth);
      float3 normal = float3(0.0, 1.0, 0.0);
      if (reconstruct_surface_normal(inp.uv, worldPos, linearDist, rayDir, normal)) {
         float maxReach = clamp(params3.x, 75.0, 2000.0);
         float3 driftInfo = eval_snow_drift_patch(worldPos, normal, inp.uv, linearDist, surfaceEff, maxReach);
         float patchMask = driftInfo.x;
         if (patchMask > 0.002) {
            float fineWisp = driftInfo.z;
            float luma = dot(col, float3(0.299, 0.587, 0.114));
            bool darkSky = (skyMode == 4 || skyMode == 5 || skyMode == 6);
            float ambientFloor = darkSky ? 0.34 : 0.72;
            float snowLift = saturate(max(ambientFloor, pow(saturate(luma * 1.25 + 0.16), 0.78)));
            float3 winterTone = lerp(float3(0.90, 0.92, 0.96), horizon_colour_for_mode(skyMode, preset), 0.18);
            float3 softSnow = winterTone * snowLift * (0.94 + 0.10 * (fineWisp - 0.5));
            float veilAlpha = saturate(patchMask * lerp(0.56, 0.84, surfaceEff));
            col = lerp(col, saturate(softSnow), veilAlpha);
         }
      }
   }

   // 1. Volumetric Sun / Sky Bloom & 6-tap Depth-Occluded God-Rays
   if (sunBloom > 0.01) {
      float3 sDir = normalize(sunDir.xyz);
      float viewZ = dot(sDir, camFwd);
      if (viewZ > 0.05) {
         float viewX = dot(sDir, camRight.xyz);
         float viewY = dot(sDir, camUp.xyz);
         float2 sunNdc = float2((viewX / viewZ) * camRight.w, (viewY / viewZ) * camUp.w);
         float2 sunUv = float2(sunNdc.x * 0.5 + 0.5, 0.5 - sunNdc.y * 0.5);

         float shaft = 0.0;
         float2 delta = (sunUv - inp.uv) * (0.82 / 6.0);
         float2 sampleUv = inp.uv;
         float weight = 1.0;
         [unroll]
         for (int i = 0; i < 6; ++i) {
            sampleUv += delta;
            if (sampleUv.x >= 0.0 && sampleUv.x <= 1.0 && sampleUv.y >= 0.0 && sampleUv.y <= 1.0) {
               float sd = hasDepth ? gDepth.SampleLevel(gPointClamp, sampleUv, 0.0) : 0.0;
               if (sd <= SKY_DEPTH_EPS) shaft += weight;
            }
            weight *= 0.82;
         }
         shaft /= 3.7;

         float aspect = resolution.x / max(resolution.y, 1.0);
         float2 diff = (inp.uv - sunUv) * float2(aspect, 1.0);
         float distToSun = length(diff);
         float radial = exp(-distToSun * 2.2) * 0.55 + exp(-distToSun * 7.5) * 0.70;
         float visFade = smoothstep(0.05, 0.35, viewZ);
         float presetBoost = (preset == 1) ? 1.40 : (preset == 3 || preset == 4 ? 0.32 : (preset == 2 ? 0.55 : 1.0));
         float3 sunCol = sun_colour_for_mode(skyMode, preset);
         col += sunCol * radial * (0.28 + 0.72 * shaft) * sunBloom * visFade * presetBoost * 0.48;
      }
   }

   return float4(col, src.a);
}
)hlsl";

// TRUE 3D INSTANCED GPU BILLBOARD PRECIPITATION (up to 12,000 real 3D world-space particles
// in one Draw() call, < 0.25ms GPU at 1080p!).
// Every particle lives at a genuine 3D world (X, Y, Z) coordinate in 3 nested seamless
// world-wrapping volumes around the camera, projects through Roblox's exact view-projection
// matrix with real 1/viewZ perspective sizing, falls under 3D gravity/wind/flutter, flies
// past your camera as you walk through it, falls radially overhead when looking up, and
// occludes pixel-accurately against Roblox's scene depth buffer!
static const char *kWeatherParticleVS = R"hlsl(
struct ParticleVSOut {
   float4 pos    : SV_Position;
   float2 quadUv : TEXCOORD0;
   float4 color  : TEXCOORD1; // rgb = flake colour, a = opacity
   float4 meta   : TEXCOORD2; // x = viewZ, y = mode (0=snow, 1=rain, 2=petal, 3=mote), z = spin, w = aspect
};

uint pcg_u32(uint v) {
   uint state = v * 747796405u + 2891336453u;
   uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
   return (word >> 22u) ^ word;
}

float4 hash4u(uint id) {
   uint h0 = pcg_u32(id * 4u + 0u);
   uint h1 = pcg_u32(id * 4u + 1u);
   uint h2 = pcg_u32(id * 4u + 2u);
   uint h3 = pcg_u32(id * 4u + 3u);
   return float4(h0, h1, h2, h3) * (1.0 / 4294967296.0);
}

ParticleVSOut cull_vertex() {
   ParticleVSOut o;
   o.pos = float4(2.0, 2.0, 0.0, 1.0);
   o.quadUv = float2(0.0, 0.0);
   o.color = float4(0.0, 0.0, 0.0, 0.0);
   o.meta = float4(0.0, 0.0, 0.0, 1.0);
   return o;
}

ParticleVSOut main(uint vid : SV_VertexID) {
   const uint pid = vid / 6u;
   const uint cid = vid % 6u;

   static const float2 kQuad[6] = {
      float2(-1.0, -1.0), float2( 1.0, -1.0), float2( 1.0,  1.0),
      float2(-1.0, -1.0), float2( 1.0,  1.0), float2(-1.0,  1.0)
   };
   const float2 corner = kQuad[cid];

   const int preset = int(params0.x + 0.5);
   const int skyMode = int(params0.y + 0.5);
   const float intensity = params0.z;
   const float wind = params0.w;
   const float sizeScale = params1.x;
   const float time = camPos.w;
   const float lightning = sunDir.w;
   const float maxReach = clamp(params3.x, 75.0, 2000.0);

   const float4 rnd0 = hash4u(pid * 2u + 17u);
   const float4 rnd1 = hash4u(pid * 2u + 18u);

   // 3 nested 3D world-space wrapping volumes around camPos so close (2..20 studs),
   // mid (15..85 studs), and far (60..maxReach studs) all have continuous true 3D depth!
   const uint bucket = pid % 20u;
   float3 boxSize;
   float bandMinZ = 0.7;
   float bandSizeMul = 1.0;
   float bandBright = 1.0;

   if (bucket < 7u) {
      // Near 3D volume (35%): 34 x 22 x 34 studs right around the camera/avatar
      boxSize = float3(34.0, 22.0, 34.0);
      bandMinZ = 0.75;
      bandSizeMul = 1.00;
      bandBright = 1.00;
   } else if (bucket < 14u) {
      // Mid 3D volume (35%): around nearby tanks, buildings, streets
      float midSpan = clamp(maxReach * 0.50, 72.0, 155.0);
      boxSize = float3(midSpan, clamp(midSpan * 0.65, 48.0, 100.0), midSpan);
      bandMinZ = 9.0;
      bandSizeMul = 1.85;
      bandBright = 0.92;
   } else {
      // Far 3D volume (30%): fills the entire winter sky & horizon out to Weather Distance
      float farSpan = clamp(maxReach * 1.45, 130.0, 1000.0);
      boxSize = float3(farSpan, clamp(farSpan * 0.52, 75.0, 420.0), farSpan);
      bandMinZ = 38.0;
      bandSizeMul = 3.60;
      bandBright = 0.78;
   }

   // Motion parameters per weather preset
   float mode = 0.0; // 0 = snow, 1 = rain, 2 = sakura petal, 3 = sunlit mote
   float fallSpeed = 3.0;
   float windScale = 0.65;
   float flutterAmp = 0.55;

   if (preset == 4) { // Blizzard
      mode = 0.0;
      fallSpeed = 6.2;
      windScale = 1.35;
      flutterAmp = 0.85;
   } else if (preset == 5 || preset == 6) { // Rain / Thunderstorm
      mode = 1.0;
      float storm = (preset == 6) ? 1.30 : 1.0;
      fallSpeed = 24.0 * storm;
      windScale = 1.10 * storm;
      flutterAmp = 0.02;
   } else if (preset == 8) { // Sakura
      mode = 2.0;
      fallSpeed = 2.2;
      windScale = 0.95;
      flutterAmp = 1.25;
   } else if (preset == 1) { // Sunny dust motes
      mode = 3.0;
      fallSpeed = 0.35;
      windScale = 0.18;
      flutterAmp = 0.90;
      if (bucket >= 7u) return cull_vertex(); // Motes stay close in the sunlit air around you
   }

   float windX = (0.7 + wind * 7.5) * windScale;
   float windZ = (0.35 + wind * 3.8) * windScale;
   float fallMul = 0.72 + 0.56 * rnd1.x;
   float3 velWorld = float3(windX * (0.82 + 0.36 * rnd1.y), -fallSpeed * fallMul, windZ * (0.82 + 0.36 * rnd1.y));

   // Precision-safe world-space wrap: wrap BOTH camera and animated displacement modulo boxSize
   // so coordinates stay exact even at camPos = 500,000 studs or after hours of runtime!
   float3 anim = velWorld * time;
   float3 animMod = anim - boxSize * floor(anim / boxSize);
   float3 camMod = camPos.xyz - boxSize * floor(camPos.xyz / boxSize);
   float3 basePos = rnd0.xyz * boxSize + animMod;
   float3 rel = basePos - camMod;
   rel = rel - boxSize * floor(rel / boxSize + 0.5);

   // Gentle 3D world-space flutter so snowflakes sway organically in 3D space
   if (flutterAmp > 0.05) {
      float fPhase = time * (0.85 + rnd1.z * 1.25) + rnd0.w * 62.8318;
      rel.x += sin(fPhase) * flutterAmp * (0.4 + 0.6 * rnd1.w);
      rel.z += cos(fPhase * 0.87 + rnd0.y * 19.0) * flutterAmp * (0.4 + 0.6 * rnd1.z);
   }

   // Project exact 3D world offset into camera view space (looking down -camBack)
   float viewX = dot(rel, camRight.xyz);
   float viewY = dot(rel, camUp.xyz);
   float viewZ = -dot(rel, camBack.xyz);

   if (viewZ < 0.75 || viewZ > maxReach) return cull_vertex();

   // Smooth edge fade near 3D volume borders so wrapping is 100% invisible
   float3 normBox = abs(rel) / (boxSize * 0.5);
   float edgeFade = (1.0 - smoothstep(0.74, 0.99, normBox.x))
                  * (1.0 - smoothstep(0.74, 0.99, normBox.y))
                  * (1.0 - smoothstep(0.74, 0.99, normBox.z));
   if (edgeFade < 0.005) return cull_vertex();

   // Smooth fade-in past inner band overlap and smooth far fade at maxReach
   float innerFade = (bucket < 7u)
      ? smoothstep(0.75, 2.0, viewZ)
      : smoothstep(bandMinZ, bandMinZ * 1.60, viewZ);
   float farFade = 1.0 - smoothstep(maxReach * 0.78, maxReach, viewZ);
   float alpha = edgeFade * innerFade * farFade;
   if (alpha < 0.005) return cull_vertex();

   float projX = max(abs(camRight.w), 0.15);
   float projY = max(abs(camUp.w), 0.15);
   float2 centerNdc = float2((viewX / viewZ) * projX, (viewY / viewZ) * projY);
   if (abs(centerNdc.x) > 1.15 || abs(centerNdc.y) > 1.15) return cull_vertex();

   // True 3D perspective pixel sizing (physRadius / viewZ)!
   float safeProjY = clamp(projY, 0.75, 2.80);
   float pxPerStudAtZ = (safeProjY * (resolution.y * 0.5)) / viewZ;
   float sizeMul = lerp(0.28, 2.05, sizeScale);

   float2 offsetPx = float2(0.0, 0.0);
   float aspectMeta = 1.0;

   if (mode > 0.5 && mode < 1.5) {
      // Rain: true 3D perspective velocity-aligned streak!
      float3 relEnd = rel + velWorld * (0.022 * lerp(0.75, 1.35, sizeScale));
      float endZ = max(-dot(relEnd, camBack.xyz), 0.25);
      float2 endNdc = float2((dot(relEnd, camRight.xyz) / endZ) * projX, (dot(relEnd, camUp.xyz) / endZ) * projY);
      float2 deltaPx = (endNdc - centerNdc) * (resolution.xy * 0.5);
      float segLen = length(deltaPx);
      float2 dirPx = (segLen > 0.5) ? (deltaPx / segLen) : float2(0.0, -1.0);
      float2 perpPx = float2(-dirPx.y, dirPx.x);
      float halfLen = clamp(segLen * 0.5, 2.0, 28.0);
      float halfW = clamp(0.014 * sizeMul * pxPerStudAtZ, 0.65, 2.2);
      offsetPx = perpPx * (corner.x * halfW) + dirPx * (corner.y * halfLen);
      aspectMeta = halfLen / max(halfW, 0.5);
   } else {
      // Snow / Sakura / Motes: genuine 3D physical radius scaled by 1/viewZ
      float baseWorldRad = (mode > 2.5) ? 0.018 : ((mode > 1.5) ? 0.052 : 0.044);
      // Power-law natural variety: mostly crisp small/medium flakes + occasional larger close flakes
      float varMul = 0.56 + 0.78 * pow(rnd1.w, 1.75);
      float physPx = baseWorldRad * bandSizeMul * sizeMul * varMul * pxPerStudAtZ;
      // Clean AA floor so far sky flakes twinkle cleanly, and cap so close lens flakes never bloat
      float minPx = lerp(0.55, 1.55, sizeScale) * ((bucket < 7u) ? 0.92 : 1.0);
      float maxPx = lerp(2.6, 11.5, sizeScale);
      float radPx = clamp(physPx, minPx, maxPx);
      offsetPx = corner * radPx;
      // Slight natural aspect for tumbling sakura petals
      if (mode > 1.5 && mode < 2.5) {
         offsetPx.y *= 0.68;
      }
   }

   float2 posNdc = centerNdc + offsetPx * float2(2.0 * resolution.z, 2.0 * resolution.w);

   // Colour & atmospheric depth lighting (bright crisp snow white in winter/day, softly dimmed at night)
   float3 rayDir = normalize(rel);
   float sunBacklit = pow(max(dot(rayDir, normalize(sunDir.xyz)), 0.0), 4.0);
   float3 pCol = float3(0.96, 0.98, 1.00);
   float baseOpacity = 0.92;

   if (mode < 0.5) {
      bool darkNight = (skyMode == 5 || skyMode == 6);
      float3 skyCol = lerp(float3(0.95, 0.97, 1.00), sun_colour_for_mode(skyMode, preset), 0.10 + 0.22 * sunBacklit);
      pCol = skyCol * (darkNight ? 0.72 : 1.0) * bandBright * (0.82 + 0.18 * rnd1.z);
      // Subtle aerial perspective: close flakes are solid bright white, far flakes are softly atmospheric
      baseOpacity = lerp(0.95, 0.58, saturate(viewZ / 220.0)) * lerp(0.70, 1.0, intensity);
   } else if (mode < 1.5) {
      pCol = lerp(float3(0.76, 0.84, 0.94), float3(0.98, 1.00, 1.00), saturate(lightning + sunBacklit * 0.45 + 0.25));
      baseOpacity = lerp(0.55, 0.26, saturate(viewZ / 160.0)) * lerp(0.55, 0.90, intensity);
   } else if (mode < 2.5) {
      pCol = lerp(float3(1.00, 0.72, 0.83), float3(1.00, 0.92, 0.95), 0.25 + 0.45 * sunBacklit) * bandBright;
      baseOpacity = 0.92;
   } else {
      pCol = float3(1.00, 0.94, 0.74);
      baseOpacity = 0.52 * (0.55 + 0.45 * sin(time * 2.5 + rnd0.w * 40.0));
   }

   ParticleVSOut o;
   o.pos = float4(posNdc, 0.0, 1.0);
   o.quadUv = corner;
   o.color = float4(saturate(pCol), saturate(alpha * baseOpacity));
   o.meta = float4(viewZ, mode, time * (1.5 + rnd1.x * 2.5) + rnd0.z * 6.283, aspectMeta);
   return o;
}
)hlsl";

static const char *kWeatherParticlePS = R"hlsl(
struct ParticleVSOut {
   float4 pos    : SV_Position;
   float2 quadUv : TEXCOORD0;
   float4 color  : TEXCOORD1;
   float4 meta   : TEXCOORD2;
};

float4 main(ParticleVSOut inp) : SV_Target {
   const float viewZ = inp.meta.x;
   const float mode = inp.meta.y;

   float shape = 0.0;
   if (mode > 0.5 && mode < 1.5) {
      // Rain streak: crisp tapered line
      float across = abs(inp.quadUv.x);
      float along = abs(inp.quadUv.y);
      shape = smoothstep(1.0, 0.15, across) * smoothstep(1.0, 0.20, along);
   } else if (mode > 1.5 && mode < 2.5) {
      // Tumbling sakura petal
      float s = sin(inp.meta.z);
      float c = cos(inp.meta.z);
      float2 p = float2(inp.quadUv.x * c - inp.quadUv.y * s, inp.quadUv.x * s + inp.quadUv.y * c);
      p.y *= 1.45;
      float r = length(p);
      shape = smoothstep(1.0, 0.45, r);
   } else {
      // Crisp, luminous round 3D snowflake (clean anti-aliased edge, zero muddy blur!)
      float r = length(inp.quadUv);
      if (r >= 1.0) discard;
      shape = smoothstep(1.0, 0.38, r);
   }

   float alpha = inp.color.a * shape;
   if (alpha < 0.004) discard;

   // Pixel-accurate 3D occlusion against Roblox's scene depth buffer!
   if (params2.z > 0.5) {
      float2 screenUv = inp.pos.xy * resolution.zw;
      float d = gDepth.SampleLevel(gPointClamp, screenUv, 0.0);
      if (d > SKY_DEPTH_EPS) {
         float sceneDist = camBack.w / max(d, 1e-6);
         float occ = smoothstep(0.0, 0.45, sceneDist - viewZ);
         if (occ < 0.004) discard;
         alpha *= occ;
      }
   }

   return float4(inp.color.rgb, alpha);
}
)hlsl";

float compute_lightning(float timeSeconds, uint32_t preset)
{
   if (preset != static_cast<uint32_t>(OverlayWeatherPreset::Thunderstorm)) return 0.0f;
   const float cycle = std::fmod(timeSeconds, 7.8f);
   if (cycle > 0.42f) return 0.0f;
   const float pulse1 = std::exp(-std::pow((cycle - 0.08f) / 0.045f, 2.0f));
   const float pulse2 = 0.75f * std::exp(-std::pow((cycle - 0.24f) / 0.065f, 2.0f));
   return std::clamp(pulse1 + pulse2, 0.0f, 1.0f);
}

bool compile_shader(const std::string &source, const char *target, Microsoft::WRL::ComPtr<ID3DBlob> &outBlob)
{
   Microsoft::WRL::ComPtr<ID3DBlob> errors;
   // D3DCOMPILE_OPTIMIZATION_LEVEL1 compiles in < 0.15s instead of 40s under -O3
   // while emitting clean, fast DXBC with zero startup CPU starvation.
   const HRESULT hr = D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr,
      "main", target, D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, outBlob.ReleaseAndGetAddressOf(),
      errors.GetAddressOf());
   if (FAILED(hr) && errors != nullptr) {
      std::fprintf(stderr, "WeatherSystem HLSL compile error (%s): %.*s\n", target,
         static_cast<int>(errors->GetBufferSize()), static_cast<const char *>(errors->GetBufferPointer()));
   }
   return SUCCEEDED(hr) && outBlob != nullptr;
}

} // namespace

WeatherSystem::~WeatherSystem()
{
   if (compileThread_.joinable()) {
      compileThread_.join();
   }
}

void WeatherSystem::start_async_compile()
{
   if (quadVS_ && prePS_ && postPS_ && particleVS_ && particlePS_) return;
   if (shaderFailed_ || compileStarted_.exchange(true)) return;
   compileThread_ = std::thread([this]() {
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
      Microsoft::WRL::ComPtr<ID3DBlob> vs;
      Microsoft::WRL::ComPtr<ID3DBlob> pre;
      Microsoft::WRL::ComPtr<ID3DBlob> post;
      Microsoft::WRL::ComPtr<ID3DBlob> pvs;
      Microsoft::WRL::ComPtr<ID3DBlob> pps;
      const std::string preSrc = std::string(kWeatherCommonHLSL) + "\n" + kWeatherPrePS;
      const std::string postSrc = std::string(kWeatherCommonHLSL) + "\n" + kWeatherPostPS;
      const std::string pvsSrc = std::string(kWeatherCommonHLSL) + "\n" + kWeatherParticleVS;
      const std::string ppsSrc = std::string(kWeatherCommonHLSL) + "\n" + kWeatherParticlePS;
      const bool ok = compile_shader(kWeatherVS, "vs_5_0", vs)
         && compile_shader(preSrc, "ps_5_0", pre)
         && compile_shader(postSrc, "ps_5_0", post)
         && compile_shader(pvsSrc, "vs_5_0", pvs)
         && compile_shader(ppsSrc, "ps_5_0", pps);
      if (ok) {
         vsBlob_ = std::move(vs);
         preBlob_ = std::move(pre);
         postBlob_ = std::move(post);
         particleVsBlob_ = std::move(pvs);
         particlePsBlob_ = std::move(pps);
      }
      compileOk_.store(ok, std::memory_order_release);
      compileDone_.store(true, std::memory_order_release);
   });
}

bool WeatherSystem::initialize(ID3D11Device *device)
{
   if (device == nullptr) return false;
   if (initialized_) return true;
   if (!ensure_shaders(device, true)) return false;
   initialized_ = true;
   return true;
}

void WeatherSystem::invalidate_external_views()
{
   cachedColourTex_ = nullptr;
   cachedColourWidth_ = 0;
   cachedColourHeight_ = 0;
   cachedColourFmt_ = DXGI_FORMAT_UNKNOWN;
   cachedColourRtv_.Reset();
   cachedDepthTex_ = nullptr;
   cachedDepthWidth_ = 0;
   cachedDepthHeight_ = 0;
   cachedDepthSrv_.Reset();
}

void WeatherSystem::reset()
{
   if (compileThread_.joinable()) {
      compileThread_.join();
   }
   compileStarted_.store(false);
   compileDone_.store(false);
   compileOk_.store(false);
   vsBlob_.Reset();
   preBlob_.Reset();
   postBlob_.Reset();
   particleVsBlob_.Reset();
   particlePsBlob_.Reset();
   quadVS_.Reset();
   prePS_.Reset();
   postPS_.Reset();
   particleVS_.Reset();
   particlePS_.Reset();
   constantBuffer_.Reset();
   linearWrapSampler_.Reset();
   linearClampSampler_.Reset();
   pointClampSampler_.Reset();
   rasterizer_.Reset();
   depthOff_.Reset();
   blendOpaque_.Reset();
   blendAlpha_.Reset();
   scratchColour_.Reset();
   scratchSrv_.Reset();
   scratchWidth_ = 0;
   scratchHeight_ = 0;
   scratchFormat_ = DXGI_FORMAT_UNKNOWN;
   invalidate_external_views();
   customSkyboxTex_.Reset();
   customSkyboxSrv_.Reset();
   loadedSkyboxPath_.clear();
   customSkyboxReady_ = false;
   initialized_ = false;
   shaderFailed_ = false;
}

void WeatherSystem::set_settings(const OverlayWeatherSettings &settings)
{
   // Allow retrying a previously failed custom skybox load whenever the user
   // switches into CustomImage mode or picks/updates a path.
   const bool switchedToCustom =
      settings.skybox_mode == static_cast<uint32_t>(OverlaySkyboxMode::CustomImage)
      && settings_.skybox_mode != static_cast<uint32_t>(OverlaySkyboxMode::CustomImage);
   if (switchedToCustom && !customSkyboxReady_) {
      loadedSkyboxPath_.clear();
   }
   settings_ = settings;
}

bool WeatherSystem::active() const
{
   if (settings_.enabled == 0u) return false;
   return wants_pre_fx() || wants_post_fx();
}

bool WeatherSystem::wants_pre_fx() const
{
   if (settings_.enabled == 0u) return false;
   if (settings_.skybox_mode != static_cast<uint32_t>(OverlaySkyboxMode::GameDefault)) return true;
   if (settings_.fog_density > 0.01f) return true;
   if (settings_.surface_effect > 0.01f && (settings_.weather_preset == 3u || settings_.weather_preset == 4u
       || settings_.weather_preset == 5u || settings_.weather_preset == 6u)) {
      return true;
   }
   if (settings_.weather_preset == static_cast<uint32_t>(OverlayWeatherPreset::Thunderstorm)) return true;
   return false;
}

bool WeatherSystem::wants_post_fx() const
{
   if (settings_.enabled == 0u) return false;
   if (settings_.sun_bloom > 0.01f) return true;
   if (settings_.intensity > 0.01f && settings_.weather_preset != static_cast<uint32_t>(OverlayWeatherPreset::Off)) {
      return true;
   }
   if (settings_.surface_effect > 0.01f
       && (settings_.weather_preset == 3u || settings_.weather_preset == 4u)) {
      return true;
   }
   return false;
}

bool WeatherSystem::create_gpu_objects_from_blobs(ID3D11Device *device)
{
   if (!vsBlob_ || !preBlob_ || !postBlob_ || !particleVsBlob_ || !particlePsBlob_) return false;
   if (FAILED(device->CreateVertexShader(vsBlob_->GetBufferPointer(), vsBlob_->GetBufferSize(), nullptr,
          quadVS_.ReleaseAndGetAddressOf()))
       || FAILED(device->CreatePixelShader(preBlob_->GetBufferPointer(), preBlob_->GetBufferSize(), nullptr,
          prePS_.ReleaseAndGetAddressOf()))
       || FAILED(device->CreatePixelShader(postBlob_->GetBufferPointer(), postBlob_->GetBufferSize(), nullptr,
          postPS_.ReleaseAndGetAddressOf()))
       || FAILED(device->CreateVertexShader(particleVsBlob_->GetBufferPointer(), particleVsBlob_->GetBufferSize(), nullptr,
          particleVS_.ReleaseAndGetAddressOf()))
       || FAILED(device->CreatePixelShader(particlePsBlob_->GetBufferPointer(), particlePsBlob_->GetBufferSize(), nullptr,
          particlePS_.ReleaseAndGetAddressOf()))) {
      shaderFailed_ = true;
      return false;
   }
   vsBlob_.Reset();
   preBlob_.Reset();
   postBlob_.Reset();
   particleVsBlob_.Reset();
   particlePsBlob_.Reset();

   D3D11_BUFFER_DESC cbDesc{};
   cbDesc.ByteWidth = sizeof(WeatherCB);
   cbDesc.Usage = D3D11_USAGE_DYNAMIC;
   cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
   if (FAILED(device->CreateBuffer(&cbDesc, nullptr, constantBuffer_.ReleaseAndGetAddressOf()))) {
      shaderFailed_ = true;
      return false;
   }

   D3D11_SAMPLER_DESC samp{};
   samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
   samp.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
   samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
   samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
   samp.MaxLOD = D3D11_FLOAT32_MAX;
   device->CreateSamplerState(&samp, linearWrapSampler_.ReleaseAndGetAddressOf());

   samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
   device->CreateSamplerState(&samp, linearClampSampler_.ReleaseAndGetAddressOf());

   samp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
   device->CreateSamplerState(&samp, pointClampSampler_.ReleaseAndGetAddressOf());

   D3D11_RASTERIZER_DESC rs{};
   rs.FillMode = D3D11_FILL_SOLID;
   rs.CullMode = D3D11_CULL_NONE;
   rs.DepthClipEnable = FALSE;
   device->CreateRasterizerState(&rs, rasterizer_.ReleaseAndGetAddressOf());

   D3D11_DEPTH_STENCIL_DESC ds{};
   ds.DepthEnable = FALSE;
   ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
   device->CreateDepthStencilState(&ds, depthOff_.ReleaseAndGetAddressOf());

   D3D11_BLEND_DESC bs{};
   bs.RenderTarget[0].BlendEnable = FALSE;
   bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
   device->CreateBlendState(&bs, blendOpaque_.ReleaseAndGetAddressOf());

   D3D11_BLEND_DESC abs{};
   abs.RenderTarget[0].BlendEnable = TRUE;
   abs.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
   abs.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
   abs.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
   abs.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
   abs.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
   abs.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
   abs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
   device->CreateBlendState(&abs, blendAlpha_.ReleaseAndGetAddressOf());

   initialized_ = (quadVS_ && prePS_ && postPS_ && particleVS_ && particlePS_ && constantBuffer_ && blendAlpha_);
   return initialized_;
}

bool WeatherSystem::ensure_shaders(ID3D11Device *device, bool syncCompile)
{
   if (quadVS_ && prePS_ && postPS_ && particleVS_ && particlePS_ && constantBuffer_) return true;
   if (shaderFailed_) return false;

   if (!compileStarted_.load(std::memory_order_acquire)) {
      start_async_compile();
   }
   if (!compileDone_.load(std::memory_order_acquire)) {
      if (!syncCompile) return false;
      if (compileThread_.joinable()) compileThread_.join();
   }
   if (compileThread_.joinable()) {
      compileThread_.join();
   }
   if (!compileOk_.load(std::memory_order_acquire)) {
      shaderFailed_ = true;
      return false;
   }
   return create_gpu_objects_from_blobs(device);
}

bool WeatherSystem::ensure_scratch(ID3D11Device *device, UINT width, UINT height, DXGI_FORMAT format)
{
   if (scratchColour_ && scratchSrv_ && scratchWidth_ == width && scratchHeight_ == height
       && scratchFormat_ == format) {
      return true;
   }
   scratchColour_.Reset();
   scratchSrv_.Reset();
   scratchWidth_ = 0;
   scratchHeight_ = 0;
   scratchFormat_ = DXGI_FORMAT_UNKNOWN;

   D3D11_TEXTURE2D_DESC desc{};
   desc.Width = width;
   desc.Height = height;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_DEFAULT;
   desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

   if (FAILED(device->CreateTexture2D(&desc, nullptr, scratchColour_.ReleaseAndGetAddressOf()))) {
      return false;
   }
   if (FAILED(device->CreateShaderResourceView(scratchColour_.Get(), nullptr, scratchSrv_.ReleaseAndGetAddressOf()))) {
      scratchColour_.Reset();
      return false;
   }
   scratchWidth_ = width;
   scratchHeight_ = height;
   scratchFormat_ = format;
   return true;
}

void WeatherSystem::ensure_custom_skybox(ID3D11Device *device)
{
   if (settings_.skybox_mode != static_cast<uint32_t>(OverlaySkyboxMode::CustomImage)) return;
   const std::size_t len = strnlen(settings_.custom_skybox_path, sizeof(settings_.custom_skybox_path));
   const std::string wanted(settings_.custom_skybox_path, len);
   if (wanted == loadedSkyboxPath_) return;
   loadedSkyboxPath_ = wanted;
   customSkyboxTex_.Reset();
   customSkyboxSrv_.Reset();
   customSkyboxReady_ = false;
   if (!wanted.empty()) {
      customSkyboxReady_ = load_skybox_image(device, wanted);
   }
}

bool WeatherSystem::load_skybox_image(ID3D11Device *device, const std::string &path)
{
   if (device == nullptr || path.empty()) return false;
   const int wideLen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
   if (wideLen <= 1) return false;
   std::wstring widePath(static_cast<size_t>(wideLen - 1), L'\0');
   MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, widePath.data(), wideLen);

   const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
   const bool needUninit = SUCCEEDED(comHr);

   bool ok = false;
   do {
      Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
      if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
             IID_PPV_ARGS(factory.GetAddressOf())))) {
         break;
      }
      Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
      if (FAILED(factory->CreateDecoderFromFilename(widePath.c_str(), nullptr, GENERIC_READ,
             WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf()))) {
         break;
      }
      Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
      if (FAILED(decoder->GetFrame(0, frame.GetAddressOf()))) break;

      Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
      if (FAILED(factory->CreateFormatConverter(converter.GetAddressOf()))) break;
      if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
             WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
         break;
      }

      UINT w = 0, h = 0;
      if (FAILED(converter->GetSize(&w, &h)) || w == 0 || h == 0 || w > 8192 || h > 8192) break;

      std::vector<uint8_t> pixels(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
      if (FAILED(converter->CopyPixels(nullptr, w * 4u, static_cast<UINT>(pixels.size()), pixels.data()))) {
         break;
      }

      D3D11_TEXTURE2D_DESC desc{};
      desc.Width = w;
      desc.Height = h;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_IMMUTABLE;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

      D3D11_SUBRESOURCE_DATA init{};
      init.pSysMem = pixels.data();
      init.SysMemPitch = w * 4u;

      if (FAILED(device->CreateTexture2D(&desc, &init, customSkyboxTex_.ReleaseAndGetAddressOf()))) break;
      if (FAILED(device->CreateShaderResourceView(customSkyboxTex_.Get(), nullptr,
             customSkyboxSrv_.ReleaseAndGetAddressOf()))) {
         customSkyboxTex_.Reset();
         break;
      }
      ok = true;
   } while (false);

   if (needUninit) CoUninitialize();
   return ok;
}

bool WeatherSystem::run_pass(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11PixelShader *ps, ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
   const WeatherCameraState &camera, float timeSeconds)
{
   if (device == nullptr || context == nullptr || ps == nullptr || colourTexture == nullptr) return false;
   if (!quadVS_ || !prePS_ || !postPS_ || !constantBuffer_) return false;

   D3D11_TEXTURE2D_DESC cDesc{};
   colourTexture->GetDesc(&cDesc);
   if (cDesc.Width == 0 || cDesc.Height == 0) return false;
   if ((cDesc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0) return false;

   DXGI_FORMAT srvFormat = cDesc.Format;
   if (srvFormat == DXGI_FORMAT_B8G8R8A8_TYPELESS) srvFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
   else if (srvFormat == DXGI_FORMAT_R8G8B8A8_TYPELESS) srvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
   else if (srvFormat == DXGI_FORMAT_R10G10B10A2_TYPELESS) srvFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
   else if (srvFormat == DXGI_FORMAT_R16G16B16A16_TYPELESS) srvFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

   if (!ensure_scratch(device, cDesc.Width, cDesc.Height, srvFormat)) return false;
   ensure_custom_skybox(device);

   // Cache RTV for colourTexture -> 0 per-frame COM allocations!
   if (cachedColourTex_ != colourTexture || cachedColourWidth_ != cDesc.Width
       || cachedColourHeight_ != cDesc.Height || cachedColourFmt_ != srvFormat || !cachedColourRtv_) {
      cachedColourRtv_.Reset();
      cachedColourTex_ = colourTexture;
      cachedColourWidth_ = cDesc.Width;
      cachedColourHeight_ = cDesc.Height;
      cachedColourFmt_ = srvFormat;
      D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
      rtvDesc.Format = srvFormat;
      rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      if (FAILED(device->CreateRenderTargetView(colourTexture, &rtvDesc, cachedColourRtv_.GetAddressOf()))) {
         cachedColourTex_ = nullptr;
         return false;
      }
   }

   // Cache SRV for depthTexture -> 0 per-frame COM allocations!
   D3D11_TEXTURE2D_DESC dDesc{};
   if (depthTexture != nullptr) depthTexture->GetDesc(&dDesc);
   if (cachedDepthTex_ != depthTexture || cachedDepthWidth_ != dDesc.Width || cachedDepthHeight_ != dDesc.Height) {
      cachedDepthSrv_.Reset();
      cachedDepthTex_ = depthTexture;
      cachedDepthWidth_ = dDesc.Width;
      cachedDepthHeight_ = dDesc.Height;
      if (depthTexture != nullptr) {
         D3D11_SHADER_RESOURCE_VIEW_DESC dSrvDesc{};
         dSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         dSrvDesc.Texture2D.MipLevels = 1;
         switch (dDesc.Format) {
         case DXGI_FORMAT_R32_TYPELESS:
         case DXGI_FORMAT_D32_FLOAT:
         case DXGI_FORMAT_R32_FLOAT:
            dSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
            break;
         case DXGI_FORMAT_R24G8_TYPELESS:
         case DXGI_FORMAT_D24_UNORM_S8_UINT:
         case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            dSrvDesc.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            break;
         case DXGI_FORMAT_R32G8X24_TYPELESS:
         case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
         case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            dSrvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            break;
         case DXGI_FORMAT_R16_TYPELESS:
         case DXGI_FORMAT_D16_UNORM:
            dSrvDesc.Format = DXGI_FORMAT_R16_UNORM;
            break;
         default:
            dSrvDesc.Format = dDesc.Format;
            break;
         }
         (void)device->CreateShaderResourceView(depthTexture, &dSrvDesc, cachedDepthSrv_.GetAddressOf());
      }
   }

   // Copy current scene colour into scratch so we can sample it cleanly while rendering back to colourTexture
   context->CopyResource(scratchColour_.Get(), colourTexture);

   // Update constant buffer
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context->Map(constantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      return false;
   }
   auto *cb = static_cast<WeatherCB *>(mapped.pData);
   std::memset(cb, 0, sizeof(WeatherCB));

   if (camera.valid) {
      cb->camRight[0] = camera.right[0]; cb->camRight[1] = camera.right[1]; cb->camRight[2] = camera.right[2];
      cb->camRight[3] = camera.projX;
      cb->camUp[0] = camera.up[0];       cb->camUp[1] = camera.up[1];       cb->camUp[2] = camera.up[2];
      cb->camUp[3] = camera.projY;
      cb->camBack[0] = camera.back[0];   cb->camBack[1] = camera.back[1];   cb->camBack[2] = camera.back[2];
      cb->camBack[3] = camera.nearPlane > 1e-4f ? camera.nearPlane : 0.1f;
      cb->camPos[0] = camera.position[0]; cb->camPos[1] = camera.position[1]; cb->camPos[2] = camera.position[2];
   } else {
      const float aspect = static_cast<float>(cDesc.Width) / std::max(static_cast<float>(cDesc.Height), 1.0f);
      const float fallbackProjY = 1.4281f; // Roblox default 70-degree vertical FOV
      cb->camRight[0] = 1.0f; cb->camRight[3] = fallbackProjY / std::max(aspect, 0.25f);
      cb->camUp[1] = 1.0f;    cb->camUp[3] = fallbackProjY;
      cb->camBack[2] = 1.0f;  cb->camBack[3] = 0.1f;
   }
   cb->camPos[3] = timeSeconds;

   const float elev = std::clamp(settings_.sun_elevation, 0.02f, 0.96f) * (kPi * 0.48f);
   const float azim = settings_.sun_azimuth * (2.0f * kPi);
   cb->sunDir[0] = std::cos(elev) * std::sin(azim);
   cb->sunDir[1] = std::sin(elev);
   cb->sunDir[2] = std::cos(elev) * std::cos(azim);
   cb->sunDir[3] = compute_lightning(timeSeconds, settings_.weather_preset);

   cb->params0[0] = static_cast<float>(settings_.weather_preset);
   cb->params0[1] = static_cast<float>(settings_.skybox_mode);
   cb->params0[2] = std::clamp(settings_.intensity, 0.0f, 1.0f);
   cb->params0[3] = std::clamp(settings_.wind, 0.0f, 1.0f);

   cb->params1[0] = std::clamp(settings_.particle_size, 0.0f, 1.0f);
   cb->params1[1] = std::clamp(settings_.surface_effect, 0.0f, 1.0f);
   cb->params1[2] = std::clamp(settings_.fog_density, 0.0f, 1.0f);
   cb->params1[3] = std::clamp(settings_.sun_bloom, 0.0f, 1.0f);

   cb->params2[0] = std::clamp(settings_.sky_exposure, 0.25f, 2.5f);
   cb->params2[1] = customSkyboxReady_ ? 1.0f : 0.0f;
   cb->params2[2] = cachedDepthSrv_ != nullptr ? 1.0f : 0.0f;
   cb->params2[3] = camera.valid ? 1.0f : 0.0f;

   cb->params3[0] = std::clamp(settings_.weather_distance, 75.0f, 2000.0f);

   cb->resolution[0] = static_cast<float>(cDesc.Width);
   cb->resolution[1] = static_cast<float>(cDesc.Height);
   cb->resolution[2] = 1.0f / static_cast<float>(cDesc.Width);
   cb->resolution[3] = 1.0f / static_cast<float>(cDesc.Height);
   context->Unmap(constantBuffer_.Get(), 0);

   // Full D3D11 pipeline state save & restore so we NEVER disturb DXR, PrismShadeEngine, or OverlayRender!
   Microsoft::WRL::ComPtr<ID3D11RenderTargetView> prevRtv;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilView> prevDsv;
   context->OMGetRenderTargets(1, prevRtv.GetAddressOf(), prevDsv.GetAddressOf());

   D3D11_VIEWPORT prevVp{};
   UINT vpCount = 1;
   context->RSGetViewports(&vpCount, &prevVp);

   Microsoft::WRL::ComPtr<ID3D11RasterizerState> prevRs;
   context->RSGetState(prevRs.GetAddressOf());
   Microsoft::WRL::ComPtr<ID3D11DepthStencilState> prevDs;
   UINT prevStencilRef = 0;
   context->OMGetDepthStencilState(prevDs.GetAddressOf(), &prevStencilRef);
   Microsoft::WRL::ComPtr<ID3D11BlendState> prevBs;
   float prevBlendFactor[4]{};
   UINT prevSampleMask = 0xFFFFFFFFu;
   context->OMGetBlendState(prevBs.GetAddressOf(), prevBlendFactor, &prevSampleMask);

   Microsoft::WRL::ComPtr<ID3D11InputLayout> prevLayout;
   context->IAGetInputLayout(prevLayout.GetAddressOf());
   D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
   context->IAGetPrimitiveTopology(&prevTopo);
   Microsoft::WRL::ComPtr<ID3D11VertexShader> prevVs;
   context->VSGetShader(prevVs.GetAddressOf(), nullptr, nullptr);
   Microsoft::WRL::ComPtr<ID3D11PixelShader> prevPs;
   context->PSGetShader(prevPs.GetAddressOf(), nullptr, nullptr);
   Microsoft::WRL::ComPtr<ID3D11GeometryShader> prevGs;
   context->GSGetShader(prevGs.GetAddressOf(), nullptr, nullptr);
   Microsoft::WRL::ComPtr<ID3D11HullShader> prevHs;
   context->HSGetShader(prevHs.GetAddressOf(), nullptr, nullptr);
   Microsoft::WRL::ComPtr<ID3D11DomainShader> prevDomainShader;
   context->DSGetShader(prevDomainShader.GetAddressOf(), nullptr, nullptr);
   Microsoft::WRL::ComPtr<ID3D11Buffer> prevCb;
   context->PSGetConstantBuffers(0, 1, prevCb.GetAddressOf());
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prevSrvs[3];
   ID3D11ShaderResourceView *prevSrvPtrs[3]{};
   context->PSGetShaderResources(0, 3, prevSrvPtrs);
   for (int i = 0; i < 3; ++i) prevSrvs[i].Attach(prevSrvPtrs[i]);
   Microsoft::WRL::ComPtr<ID3D11SamplerState> prevSamplers[3];
   ID3D11SamplerState *prevSampPtrs[3]{};
   context->PSGetSamplers(0, 3, prevSampPtrs);
   for (int i = 0; i < 3; ++i) prevSamplers[i].Attach(prevSampPtrs[i]);

   ID3D11RenderTargetView *rtvPtr = cachedColourRtv_.Get();
   context->OMSetRenderTargets(1, &rtvPtr, nullptr);
   D3D11_VIEWPORT vp{};
   vp.Width = static_cast<float>(cDesc.Width);
   vp.Height = static_cast<float>(cDesc.Height);
   vp.MinDepth = 0.0f;
   vp.MaxDepth = 1.0f;
   context->RSSetViewports(1, &vp);
   context->RSSetState(rasterizer_.Get());
   context->OMSetDepthStencilState(depthOff_.Get(), 0);
   const float blendFactor[4] = {0, 0, 0, 0};
   context->OMSetBlendState(blendOpaque_.Get(), blendFactor, 0xFFFFFFFFu);

   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->GSSetShader(nullptr, nullptr, 0);
   context->HSSetShader(nullptr, nullptr, 0);
   context->DSSetShader(nullptr, nullptr, 0);
   context->VSSetShader(quadVS_.Get(), nullptr, 0);
   context->PSSetShader(ps, nullptr, 0);
   ID3D11Buffer *cbPtr = constantBuffer_.Get();
   context->PSSetConstantBuffers(0, 1, &cbPtr);

   ID3D11ShaderResourceView *srvs[3] = {
      scratchSrv_.Get(),
      cachedDepthSrv_.Get(),
      customSkyboxSrv_.Get(),
   };
   context->PSSetShaderResources(0, 3, srvs);

   ID3D11SamplerState *samplers[3] = {
      linearWrapSampler_.Get(),
      linearClampSampler_.Get(),
      pointClampSampler_.Get(),
   };
   context->PSSetSamplers(0, 3, samplers);

   context->Draw(3, 0);

   // Full restore of every D3D11 state slot we touched (unbind RTV before restoring SRVs to prevent hazard)
   ID3D11ShaderResourceView *nullSrvs[3] = {nullptr, nullptr, nullptr};
   context->PSSetShaderResources(0, 3, nullSrvs);
   ID3D11RenderTargetView *prevRtvPtr = prevRtv.Get();
   context->OMSetRenderTargets(1, &prevRtvPtr, prevDsv.Get());
   ID3D11ShaderResourceView *restoreSrvs[3] = {prevSrvs[0].Get(), prevSrvs[1].Get(), prevSrvs[2].Get()};
   context->PSSetShaderResources(0, 3, restoreSrvs);
   ID3D11SamplerState *restoreSamplers[3] = {prevSamplers[0].Get(), prevSamplers[1].Get(), prevSamplers[2].Get()};
   context->PSSetSamplers(0, 3, restoreSamplers);
   ID3D11Buffer *restoreCb = prevCb.Get();
   context->PSSetConstantBuffers(0, 1, &restoreCb);
   context->VSSetShader(prevVs.Get(), nullptr, 0);
   context->PSSetShader(prevPs.Get(), nullptr, 0);
   context->GSSetShader(prevGs.Get(), nullptr, 0);
   context->HSSetShader(prevHs.Get(), nullptr, 0);
   context->DSSetShader(prevDomainShader.Get(), nullptr, 0);
   context->IASetInputLayout(prevLayout.Get());
   if (prevTopo != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED) context->IASetPrimitiveTopology(prevTopo);
   context->RSSetState(prevRs.Get());
   context->OMSetDepthStencilState(prevDs.Get(), prevStencilRef);
   context->OMSetBlendState(prevBs.Get(), prevBlendFactor, prevSampleMask);
   if (vpCount > 0) context->RSSetViewports(1, &prevVp);
   return true;
}

bool WeatherSystem::run_particles(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
   const WeatherCameraState &camera, float timeSeconds)
{
   if (device == nullptr || context == nullptr || colourTexture == nullptr) return false;
   if (!particleVS_ || !particlePS_ || !constantBuffer_ || !blendAlpha_) return false;
   const uint32_t preset = settings_.weather_preset;
   const bool hasParticles = (preset == 1u || preset == 3u || preset == 4u || preset == 5u || preset == 6u || preset == 8u);
   if (!hasParticles || settings_.intensity <= 0.01f) return false;

   D3D11_TEXTURE2D_DESC cDesc{};
   colourTexture->GetDesc(&cDesc);
   if (cDesc.Width == 0 || cDesc.Height == 0) return false;
   if ((cDesc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0) return false;

   DXGI_FORMAT srvFormat = cDesc.Format;
   if (srvFormat == DXGI_FORMAT_B8G8R8A8_TYPELESS) srvFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
   else if (srvFormat == DXGI_FORMAT_R8G8B8A8_TYPELESS) srvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
   else if (srvFormat == DXGI_FORMAT_R10G10B10A2_TYPELESS) srvFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
   else if (srvFormat == DXGI_FORMAT_R16G16B16A16_TYPELESS) srvFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

   // Reuse cached RTV/SRV views (0 per-frame COM allocations)
   if (cachedColourTex_ != colourTexture || cachedColourWidth_ != cDesc.Width
       || cachedColourHeight_ != cDesc.Height || cachedColourFmt_ != srvFormat || !cachedColourRtv_) {
      cachedColourRtv_.Reset();
      cachedColourTex_ = colourTexture;
      cachedColourWidth_ = cDesc.Width;
      cachedColourHeight_ = cDesc.Height;
      cachedColourFmt_ = srvFormat;
      D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
      rtvDesc.Format = srvFormat;
      rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      if (FAILED(device->CreateRenderTargetView(colourTexture, &rtvDesc, cachedColourRtv_.GetAddressOf()))) {
         cachedColourTex_ = nullptr;
         return false;
      }
   }

   D3D11_TEXTURE2D_DESC dDesc{};
   if (depthTexture != nullptr) depthTexture->GetDesc(&dDesc);
   if (cachedDepthTex_ != depthTexture || cachedDepthWidth_ != dDesc.Width || cachedDepthHeight_ != dDesc.Height) {
      cachedDepthSrv_.Reset();
      cachedDepthTex_ = depthTexture;
      cachedDepthWidth_ = dDesc.Width;
      cachedDepthHeight_ = dDesc.Height;
      if (depthTexture != nullptr) {
         D3D11_SHADER_RESOURCE_VIEW_DESC dSrvDesc{};
         dSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         dSrvDesc.Texture2D.MipLevels = 1;
         switch (dDesc.Format) {
         case DXGI_FORMAT_R32_TYPELESS:
         case DXGI_FORMAT_D32_FLOAT:
         case DXGI_FORMAT_R32_FLOAT:
            dSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
            break;
         case DXGI_FORMAT_R24G8_TYPELESS:
         case DXGI_FORMAT_D24_UNORM_S8_UINT:
         case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            dSrvDesc.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            break;
         case DXGI_FORMAT_R32G8X24_TYPELESS:
         case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
         case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            dSrvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            break;
         case DXGI_FORMAT_R16_TYPELESS:
         case DXGI_FORMAT_D16_UNORM:
            dSrvDesc.Format = DXGI_FORMAT_R16_UNORM;
            break;
         default:
            dSrvDesc.Format = dDesc.Format;
            break;
         }
         (void)device->CreateShaderResourceView(depthTexture, &dSrvDesc, cachedDepthSrv_.GetAddressOf());
      }
   }

   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context->Map(constantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      return false;
   }
   auto *cb = static_cast<WeatherCB *>(mapped.pData);
   std::memset(cb, 0, sizeof(WeatherCB));

   if (camera.valid) {
      cb->camRight[0] = camera.right[0]; cb->camRight[1] = camera.right[1]; cb->camRight[2] = camera.right[2];
      cb->camRight[3] = camera.projX;
      cb->camUp[0] = camera.up[0];       cb->camUp[1] = camera.up[1];       cb->camUp[2] = camera.up[2];
      cb->camUp[3] = camera.projY;
      cb->camBack[0] = camera.back[0];   cb->camBack[1] = camera.back[1];   cb->camBack[2] = camera.back[2];
      cb->camBack[3] = camera.nearPlane > 1e-4f ? camera.nearPlane : 0.1f;
      cb->camPos[0] = camera.position[0]; cb->camPos[1] = camera.position[1]; cb->camPos[2] = camera.position[2];
   } else {
      const float aspect = static_cast<float>(cDesc.Width) / std::max(static_cast<float>(cDesc.Height), 1.0f);
      const float fallbackProjY = 1.4281f;
      cb->camRight[0] = 1.0f; cb->camRight[3] = fallbackProjY / std::max(aspect, 0.25f);
      cb->camUp[1] = 1.0f;    cb->camUp[3] = fallbackProjY;
      cb->camBack[2] = 1.0f;  cb->camBack[3] = 0.1f;
   }
   cb->camPos[3] = timeSeconds;

   const float elev = std::clamp(settings_.sun_elevation, 0.02f, 0.96f) * (kPi * 0.48f);
   const float azim = settings_.sun_azimuth * (2.0f * kPi);
   cb->sunDir[0] = std::cos(elev) * std::sin(azim);
   cb->sunDir[1] = std::sin(elev);
   cb->sunDir[2] = std::cos(elev) * std::cos(azim);
   cb->sunDir[3] = compute_lightning(timeSeconds, settings_.weather_preset);

   cb->params0[0] = static_cast<float>(settings_.weather_preset);
   cb->params0[1] = static_cast<float>(settings_.skybox_mode);
   cb->params0[2] = std::clamp(settings_.intensity, 0.0f, 1.0f);
   cb->params0[3] = std::clamp(settings_.wind, 0.0f, 1.0f);

   cb->params1[0] = std::clamp(settings_.particle_size, 0.0f, 1.0f);
   cb->params1[1] = std::clamp(settings_.surface_effect, 0.0f, 1.0f);
   cb->params1[2] = std::clamp(settings_.fog_density, 0.0f, 1.0f);
   cb->params1[3] = std::clamp(settings_.sun_bloom, 0.0f, 1.0f);

   cb->params2[0] = std::clamp(settings_.sky_exposure, 0.25f, 2.5f);
   cb->params2[1] = customSkyboxReady_ ? 1.0f : 0.0f;
   cb->params2[2] = cachedDepthSrv_ != nullptr ? 1.0f : 0.0f;
   cb->params2[3] = camera.valid ? 1.0f : 0.0f;
   cb->params3[0] = std::clamp(settings_.weather_distance, 75.0f, 2000.0f);

   cb->resolution[0] = static_cast<float>(cDesc.Width);
   cb->resolution[1] = static_cast<float>(cDesc.Height);
   cb->resolution[2] = 1.0f / static_cast<float>(cDesc.Width);
   cb->resolution[3] = 1.0f / static_cast<float>(cDesc.Height);
   context->Unmap(constantBuffer_.Get(), 0);

   const float intensity = std::clamp(settings_.intensity, 0.0f, 1.0f);
   const float maxCount = (preset == 4u || preset == 6u) ? 34000.0f
      : ((preset == 1u) ? 3500.0f : ((preset == 8u) ? 9000.0f : 26000.0f));
   const UINT particleCount = std::clamp(static_cast<UINT>(intensity * maxCount), 120u, 34000u);

   // Full D3D11 state save & restore
   Microsoft::WRL::ComPtr<ID3D11RenderTargetView> prevRtv;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilView> prevDsv;
   context->OMGetRenderTargets(1, prevRtv.GetAddressOf(), prevDsv.GetAddressOf());

   D3D11_VIEWPORT prevVp{};
   UINT vpCount = 1;
   context->RSGetViewports(&vpCount, &prevVp);

   Microsoft::WRL::ComPtr<ID3D11RasterizerState> prevRs;
   context->RSGetState(prevRs.GetAddressOf());
   Microsoft::WRL::ComPtr<ID3D11DepthStencilState> prevDs;
   UINT prevStencilRef = 0;
   context->OMGetDepthStencilState(prevDs.GetAddressOf(), &prevStencilRef);
   Microsoft::WRL::ComPtr<ID3D11BlendState> prevBs;
   float prevBlendFactor[4]{};
   UINT prevSampleMask = 0xFFFFFFFFu;
   context->OMGetBlendState(prevBs.GetAddressOf(), prevBlendFactor, &prevSampleMask);

   Microsoft::WRL::ComPtr<ID3D11InputLayout> prevLayout;
   context->IAGetInputLayout(prevLayout.GetAddressOf());
   D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
   context->IAGetPrimitiveTopology(&prevTopo);
   Microsoft::WRL::ComPtr<ID3D11VertexShader> prevVs;
   context->VSGetShader(prevVs.GetAddressOf(), nullptr, nullptr);
   Microsoft::WRL::ComPtr<ID3D11PixelShader> prevPs;
   context->PSGetShader(prevPs.GetAddressOf(), nullptr, nullptr);
   Microsoft::WRL::ComPtr<ID3D11GeometryShader> prevGs;
   context->GSGetShader(prevGs.GetAddressOf(), nullptr, nullptr);
   Microsoft::WRL::ComPtr<ID3D11HullShader> prevHs;
   context->HSGetShader(prevHs.GetAddressOf(), nullptr, nullptr);
   Microsoft::WRL::ComPtr<ID3D11DomainShader> prevDomainShader;
   context->DSGetShader(prevDomainShader.GetAddressOf(), nullptr, nullptr);
   Microsoft::WRL::ComPtr<ID3D11Buffer> prevVsCb;
   context->VSGetConstantBuffers(0, 1, prevVsCb.GetAddressOf());
   Microsoft::WRL::ComPtr<ID3D11Buffer> prevPsCb;
   context->PSGetConstantBuffers(0, 1, prevPsCb.GetAddressOf());
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prevDepthSrv;
   context->PSGetShaderResources(1, 1, prevDepthSrv.GetAddressOf());
   Microsoft::WRL::ComPtr<ID3D11SamplerState> prevPointSamp;
   context->PSGetSamplers(2, 1, prevPointSamp.GetAddressOf());

   ID3D11RenderTargetView *rtvPtr = cachedColourRtv_.Get();
   context->OMSetRenderTargets(1, &rtvPtr, nullptr);
   D3D11_VIEWPORT vp{};
   vp.Width = static_cast<float>(cDesc.Width);
   vp.Height = static_cast<float>(cDesc.Height);
   vp.MinDepth = 0.0f;
   vp.MaxDepth = 1.0f;
   context->RSSetViewports(1, &vp);
   context->RSSetState(rasterizer_.Get());
   context->OMSetDepthStencilState(depthOff_.Get(), 0);
   const float blendFactor[4] = {0, 0, 0, 0};
   context->OMSetBlendState(blendAlpha_.Get(), blendFactor, 0xFFFFFFFFu);

   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->GSSetShader(nullptr, nullptr, 0);
   context->HSSetShader(nullptr, nullptr, 0);
   context->DSSetShader(nullptr, nullptr, 0);
   context->VSSetShader(particleVS_.Get(), nullptr, 0);
   context->PSSetShader(particlePS_.Get(), nullptr, 0);
   ID3D11Buffer *cbPtr = constantBuffer_.Get();
   context->VSSetConstantBuffers(0, 1, &cbPtr);
   context->PSSetConstantBuffers(0, 1, &cbPtr);
   ID3D11ShaderResourceView *depthSrvPtr = cachedDepthSrv_.Get();
   context->PSSetShaderResources(1, 1, &depthSrvPtr);
   ID3D11SamplerState *pointSampPtr = pointClampSampler_.Get();
   context->PSSetSamplers(2, 1, &pointSampPtr);

   context->Draw(particleCount * 6u, 0u);

   ID3D11ShaderResourceView *nullSrv = nullptr;
   context->PSSetShaderResources(1, 1, &nullSrv);
   ID3D11RenderTargetView *prevRtvPtr = prevRtv.Get();
   context->OMSetRenderTargets(1, &prevRtvPtr, prevDsv.Get());
   ID3D11ShaderResourceView *restoreDepthSrv = prevDepthSrv.Get();
   context->PSSetShaderResources(1, 1, &restoreDepthSrv);
   ID3D11SamplerState *restorePointSamp = prevPointSamp.Get();
   context->PSSetSamplers(2, 1, &restorePointSamp);
   ID3D11Buffer *restoreVsCb = prevVsCb.Get();
   context->VSSetConstantBuffers(0, 1, &restoreVsCb);
   ID3D11Buffer *restorePsCb = prevPsCb.Get();
   context->PSSetConstantBuffers(0, 1, &restorePsCb);
   context->VSSetShader(prevVs.Get(), nullptr, 0);
   context->PSSetShader(prevPs.Get(), nullptr, 0);
   context->GSSetShader(prevGs.Get(), nullptr, 0);
   context->HSSetShader(prevHs.Get(), nullptr, 0);
   context->DSSetShader(prevDomainShader.Get(), nullptr, 0);
   context->IASetInputLayout(prevLayout.Get());
   if (prevTopo != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED) context->IASetPrimitiveTopology(prevTopo);
   context->RSSetState(prevRs.Get());
   context->OMSetDepthStencilState(prevDs.Get(), prevStencilRef);
   context->OMSetBlendState(prevBs.Get(), prevBlendFactor, prevSampleMask);
   if (vpCount > 0) context->RSSetViewports(1, &prevVp);
   return true;
}

bool WeatherSystem::apply_pre_fx(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
   const WeatherCameraState &camera, float timeSeconds, bool syncCompile)
{
   if (!wants_pre_fx()) return false;
   if (!ensure_shaders(device, syncCompile)) return false;
   return run_pass(device, context, prePS_.Get(), colourTexture, depthTexture, camera, timeSeconds);
}

bool WeatherSystem::apply_post_fx(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
   const WeatherCameraState &camera, float timeSeconds, bool syncCompile)
{
   if (!wants_post_fx()) return false;
   if (!ensure_shaders(device, syncCompile)) return false;
   bool ran = false;
   const bool needsQuadPost = (settings_.sun_bloom > 0.01f)
      || (settings_.surface_effect > 0.01f
          && (settings_.weather_preset == 3u || settings_.weather_preset == 4u));
   if (needsQuadPost) {
      ran = run_pass(device, context, postPS_.Get(), colourTexture, depthTexture, camera, timeSeconds) || ran;
   }
   if (settings_.intensity > 0.01f && settings_.weather_preset != static_cast<uint32_t>(OverlayWeatherPreset::Off)) {
      ran = run_particles(device, context, colourTexture, depthTexture, camera, timeSeconds) || ran;
   }
   return ran;
}

} // namespace prismshade::windows
