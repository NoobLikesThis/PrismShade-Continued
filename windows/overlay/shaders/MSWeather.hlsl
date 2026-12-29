// PrismShade Native 3D Weather & Custom Skybox HLSL (SM 5.0)
// Compiled offline with fxc.exe /O3 via tools/gen_weather_dxbc.py into MSWeatherDxbc.h.
// All 5 entry points share WeatherCB (b0):
//   VSMain         (vs_5_0) - fullscreen triangle
//   PrePSMain      (ps_5_0) - custom skybox + surface snow/rain + atmospheric fog
//   PostPSMain     (ps_5_0) - post-SSR snow drift veil + volumetric sun bloom/god-rays
//   ParticleVSMain (vs_5_0) - 3D world-wrapped billboard precipitation
//   ParticlePSMain (ps_5_0) - depth-occluded particle shading

cbuffer WeatherCB : register(b0) {
   float4 camRight;    // xyz = right, w = projX
   float4 camUp;       // xyz = up,    w = projY
   float4 camBack;     // xyz = back,  w = nearPlane
   float4 camPos;      // xyz = pos,   w = time
   float4 sunDir;      // xyz = unit sun dir (pre-normalized on CPU), w = lightning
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

struct VSOut {
   float4 pos : SV_Position;
   float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
   VSOut o;
   float2 p = float2((id << 1) & 2, id & 2);
   o.uv = float2(p.x, 1.0 - p.y);
   o.pos = float4(p.x * 2.0 - 1.0, p.y * 2.0 - 1.0, 0.0, 1.0);
   return o;
}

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

float3 view_offset_from_uv(float2 uv, float invPx, float invPy) {
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
   return camRight.xyz * (ndc.x * invPx) + camUp.xyz * (ndc.y * invPy) - camBack.xyz;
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
   float3 sDir = sunDir.xyz; // pre-normalized on CPU
   if (skyMode == 7 && params2.y > 0.5) {
      float u = atan2(dir.z, dir.x) / (2.0 * PI) + 0.5;
      float v = acos(clamp(dir.y, -1.0, 1.0)) / PI;
      float3 img = gCustomSky.SampleLevel(gLinearWrap, float2(u, v), 0.0).rgb * exposure;
      float sunDot = max(dot(dir, sDir), 0.0);
      img += float3(1.0, 0.94, 0.84) * pow(sunDot, 128.0) * params1.w * 0.65;
      return img;
   }

   float h = saturate(dir.y);
   float sunDot = max(dot(dir, sDir), 0.0);
   float t = time * (0.015 + wind * 0.045);

   float cloudFade = smoothstep(-0.02, 0.14, dir.y) * (1.0 - smoothstep(0.0, 0.01, -dir.y));

   // Guard all cloud noise & lighting evaluation on cloudFade > 0.0001 (below-horizon pixels
   // multiply cloud blend by 0.0 anyway) and skip unused lighting terms per skyMode.
   float clouds = 0.0;
   float cloudLit = 0.54;
   float silverLining = 0.0;
   if (cloudFade > 0.0001) {
      float domeH = max(dir.y, 0.018) + 0.15;
      float2 cloudUv = dir.xz / domeH;
      float2 warp = float2(
         noise2(cloudUv * 0.55 + float2(t * 0.4, -t * 0.2)),
         noise2(cloudUv * 0.55 + float2(-t * 0.3 + 5.2, t * 0.35 + 1.3))
      );
      float2 q = cloudUv * 0.58 + (warp - 0.5) * 0.95;
      float cBase = fbm3(q + float2(t, t * 0.3));
      float cDetail = noise2(q * 3.1 - float2(t * 1.1, -t * 0.4));
      clouds = saturate(cBase * 0.78 + cDetail * 0.28 - 0.04);
      if (skyMode != 5 && skyMode != 6) {
         float2 sunOff = sDir.xz / max(sDir.y + 0.35, 0.25) * 0.16;
         float cSun = noise2((q + sunOff) * 1.6 + float2(t, t * 0.3));
         cloudLit = saturate(0.54 + (cBase - cSun) * 1.6 + pow(sunDot, 2.5) * 0.55);
         if (skyMode != 3) {
            silverLining = pow(sunDot, 10.0) * smoothstep(0.25, 0.65, clouds) * (1.0 - smoothstep(0.65, 0.92, clouds));
         }
      }
   }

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
      // Dreamy winter twilight sky: cool muted slate-periwinkle zenith melting smoothly
      // through misty winter lavender into a soft, unclipped warm cream-peach horizon glow.
      float3 zenith  = float3(0.32, 0.41, 0.57);
      float3 mid     = float3(0.57, 0.60, 0.70);
      float3 horizon = float3(0.86, 0.78, 0.74);
      sky = lerp(horizon, mid, smoothstep(0.00, 0.28, h));
      sky = lerp(sky, zenith, smoothstep(0.22, 0.88, h));
      float veil = smoothstep(0.32, 0.86, clouds) * cloudFade;
      float3 cloudCol = lerp(float3(0.50, 0.56, 0.68), float3(0.88, 0.84, 0.82), saturate(cloudLit * 0.65 + pow(sunDot, 2.0) * 0.20));
      sky = lerp(sky, cloudCol, veil * 0.34);
      sky += float3(0.95, 0.84, 0.76) * (pow(sunDot, 3.0) * 0.08 + pow(sunDot, 14.0) * 0.06);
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
      if (dir.y > 0.02) {
         float2 starGrid = float2(atan2(dir.z, dir.x), asin(clamp(dir.y, -1.0, 1.0))) * 125.0;
         float2 cell = floor(starGrid);
         float2 f = frac(starGrid) - 0.5;
         float rnd = hash12(cell);
         if (rnd > 0.958) {
            float d = length(f);
            float twinkle = 0.60 + 0.40 * sin(time * (2.2 + rnd * 4.5) + rnd * 60.0);
            float star = exp(-d * d * 42.0) * twinkle * smoothstep(0.02, 0.24, dir.y);
            sky += lerp(float3(0.80, 0.90, 1.0), float3(1.0, 0.92, 0.78), frac(rnd * 37.0)) * star * 1.4;
         }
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

// Incremental camera-relative normal reconstruction: avoids 4x full world_pos_from_uv_depth
// and cancels camPos.xyz analytically (faster ALU + zero precision loss at huge world coords).
bool reconstruct_surface_normal(float2 uv, float3 viewOffset0, float3 relPos0, float linearDist,
   float3 rayDir, float invPx, float invPy, out float3 outNormal) {
   outNormal = float3(0.0, 1.0, 0.0);
   float dR = gDepth.SampleLevel(gPointClamp, uv + float2(resolution.z, 0.0), 0.0);
   float dL = gDepth.SampleLevel(gPointClamp, uv - float2(resolution.z, 0.0), 0.0);
   float dD = gDepth.SampleLevel(gPointClamp, uv + float2(0.0, resolution.w), 0.0);
   float dU = gDepth.SampleLevel(gPointClamp, uv - float2(0.0, resolution.w), 0.0);

   float3 stepX = camRight.xyz * (2.0 * resolution.z * invPx);
   float3 stepY = camUp.xyz * (-2.0 * resolution.w * invPy);
   float nearP = camBack.w;

   float3 dX = float3(0, 0, 0);
   float3 dY = float3(0, 0, 0);
   bool okX = false, okY = false;
   if (dR > SKY_DEPTH_EPS && dL > SKY_DEPTH_EPS) {
      float3 pR = (viewOffset0 + stepX) * (nearP / dR) - relPos0;
      float3 pL = relPos0 - (viewOffset0 - stepX) * (nearP / dL);
      dX = (dot(pR, pR) < dot(pL, pL)) ? pR : pL;
      okX = true;
   } else if (dR > SKY_DEPTH_EPS) {
      dX = (viewOffset0 + stepX) * (nearP / dR) - relPos0;
      okX = true;
   } else if (dL > SKY_DEPTH_EPS) {
      dX = relPos0 - (viewOffset0 - stepX) * (nearP / dL);
      okX = true;
   }
   if (dD > SKY_DEPTH_EPS && dU > SKY_DEPTH_EPS) {
      float3 pD = (viewOffset0 + stepY) * (nearP / dD) - relPos0;
      float3 pU = relPos0 - (viewOffset0 - stepY) * (nearP / dU);
      dY = (dot(pD, pD) < dot(pU, pU)) ? pD : pU;
      okY = true;
   } else if (dD > SKY_DEPTH_EPS) {
      dY = (viewOffset0 + stepY) * (nearP / dD) - relPos0;
      okY = true;
   } else if (dU > SKY_DEPTH_EPS) {
      dY = relPos0 - (viewOffset0 - stepY) * (nearP / dU);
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
float3 eval_snow_drift_patch(float3 worldPos, float3 normal, float linearDist, float surfaceEff, float maxReach) {
   float upFacing = smoothstep(0.76, 0.93, normal.y);
   if (upFacing <= 0.001) return float3(0.0, 0.0, 0.5);

   float distMask = smoothstep(0.4, 1.8, linearDist) * (1.0 - smoothstep(maxReach * 0.78, maxReach * 1.15, linearDist));
   // Preserve upFacing in .y for PrePS bareLane even when distMask == 0, while skipping all 9 noise octaves!
   if (distMask <= 0.0001) return float3(0.0, upFacing, 0.5);

   // Fast 4-noise organic wispy snow drift (down from 9 noises -> ~2.3x faster at 1080p!)
   float warp = noise2(worldPos.xz * 0.095 + float2(4.3, 1.7)) - 0.5;
   float2 pMacro = worldPos.xz * 0.155 + float2(warp * 1.35, -warp * 1.15);
   float m0 = noise2(pMacro);
   float m1 = noise2(pMacro * 2.15 + float2(17.1, 31.7));
   float fineWisp = noise2(worldPos.xz * 0.62 - float2(warp * 0.55, warp * 0.40));
   float field = m0 * 0.58 + m1 * 0.28 + fineWisp * 0.14;

   float threshLo = lerp(0.68, 0.32, surfaceEff);
   float threshHi = threshLo + 0.26;
   float patch = smoothstep(threshLo, threshHi, field);
   patch = pow(patch, 0.88);
   float mask = upFacing * patch * distMask;
   return float3(mask, upFacing, fineWisp);
}

float4 PrePSMain(VSOut inp) : SV_Target {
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

   if (!hasDepth) {
      return src;
   }

   float depth = gDepth.SampleLevel(gPointClamp, inp.uv, 0.0);
   float invPx = rcp(max(abs(camRight.w), 0.1));
   float invPy = rcp(max(abs(camUp.w), 0.1));
   float3 viewOffset0 = view_offset_from_uv(inp.uv, invPx, invPy);
   float3 rayDir = normalize(viewOffset0);

   // 1. Skybox replacement on sky pixels (reverse-Z: depth <= SKY_DEPTH_EPS)
   if (depth <= SKY_DEPTH_EPS) {
      if (skyMode != 0) {
         col = eval_skybox(rayDir, skyMode, time, wind, skyExp, lightning);
      } else if (lightning > 0.01) {
         col += float3(0.55, 0.68, 0.85) * lightning * 0.45;
      }
      return float4(col, src.a);
   }

   float linearDist = camBack.w / max(depth, 1e-6);

   // 2. World-space surface weather (only reconstruct normals when surfaceEffect is active)
   if (surfaceEff > 0.01 && (preset == 3 || preset == 4 || preset == 5 || preset == 6)) {
      float3 relPos0 = viewOffset0 * linearDist;
      float3 normal = float3(0.0, 1.0, 0.0);
      if (reconstruct_surface_normal(inp.uv, viewOffset0, relPos0, linearDist, rayDir, invPx, invPy, normal)) {
         float maxReach = clamp(params3.x, 75.0, 2000.0);

         if (preset == 3 || preset == 4) {
            if (normal.y > 0.76) {
               float3 worldPos = camPos.xyz + relPos0;
               float3 driftInfo = eval_snow_drift_patch(worldPos, normal, linearDist, surfaceEff, maxReach);
               float patchMask = driftInfo.x;
               float bareLane = driftInfo.y * (1.0 - patchMask);
               float fineWisp = driftInfo.z;

               col *= lerp(1.0, 0.90, bareLane * surfaceEff * 0.55);

               if (patchMask > 0.0001) {
                  float luma = dot(col, float3(0.299, 0.587, 0.114));
                  float3 normLight = col / max(luma, 0.04);
                  float3 lightTint = lerp(float3(1.0, 1.0, 1.0), clamp(normLight, 0.72, 1.30), 0.36);
                  float3 skyTint = lerp(float3(0.88, 0.90, 0.94), horizon_colour_for_mode(skyMode, preset), 0.22);
                  float snowBrightness = pow(saturate(luma * 1.35 + 0.14), 0.78);
                  float microRelief = 0.94 + 0.10 * (fineWisp - 0.5);
                  float3 matteSnow = lightTint * skyTint * snowBrightness * microRelief;
                  col = lerp(col, saturate(matteSnow), saturate(patchMask * surfaceEff * 0.52));
               }
            }
         } else {
            // Rain / Thunderstorm: early-out vertical surfaces before FBM/ripple/reflection!
            float upFacing = smoothstep(0.64, 0.88, normal.y);
            if (upFacing > 0.001) {
               float3 worldPos = camPos.xyz + relPos0;
               float centerDist = length((inp.uv - float2(0.5, 0.52)) * float2(1.4, 1.0));
               float avatarProtect = 1.0 - (1.0 - smoothstep(0.10, 0.24, centerDist)) * (1.0 - smoothstep(6.0, 14.0, linearDist));
               float distMask = smoothstep(1.5, 4.5, linearDist) * (1.0 - smoothstep(maxReach * 0.78, maxReach * 1.15, linearDist));
               float wetMask = upFacing * surfaceEff * (0.40 + 0.60 * distMask) * avatarProtect;
               if (wetMask > 0.001) {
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
                  float3 hCol = horizon_colour_for_mode(skyMode, preset) * (skyMode != 0 ? skyExp : 1.0);
                  float3 skyRefl = lerp(hCol, hCol * 0.55, saturate(reflDir.y * 1.2));
                  float sunSpec = pow(max(dot(reflDir, sunDir.xyz), 0.0), 48.0);
                  col = lerp(col, skyRefl, saturate(fresnel * wetMask * (0.16 + 0.38 * puddle)));
                  col += sun_colour_for_mode(skyMode, preset) * sunSpec * wetMask * (0.18 + 0.40 * puddle);
               }
            }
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

   // 3. Atmospheric Distance + Height Fog
   if (fogDensity > 0.01) {
      float fogScale = (preset == 7) ? 0.012 : (preset == 4 ? 0.0082 : (preset == 3 ? 0.0052 : 0.0040));
      float distFog = 1.0 - exp(-linearDist * fogDensity * fogScale);
      float heightAtten = lerp(1.0, 0.62, saturate(rayDir.y * 1.4));
      float fogFactor = clamp(distFog * heightAtten, 0.0, 0.92);

      float3 fogCol = horizon_colour_for_mode(skyMode, preset) * (skyMode != 0 ? skyExp : 1.0);
      if (skyMode == 3 || ((skyMode == 0) && (preset == 3 || preset == 4))) {
         float3 upperMist = float3(0.54, 0.59, 0.70) * (skyMode != 0 ? skyExp : 1.0);
         fogCol = lerp(fogCol, upperMist, smoothstep(0.02, 0.30, rayDir.y));
      } else if (skyMode == 7 && params2.y > 0.5) {
         float u = atan2(rayDir.z, rayDir.x) / (2.0 * PI) + 0.5;
         fogCol = gCustomSky.SampleLevel(gLinearWrap, float2(u, 0.48), 0.0).rgb * skyExp;
      }
      float sunDot = max(dot(rayDir, sunDir.xyz), 0.0);
      fogCol += sun_colour_for_mode(skyMode, preset) * pow(sunDot, 4.5) * params1.w * 0.26;
      col = lerp(col, fogCol, fogFactor);
   }

   return float4(col, src.a);
}

float4 PostPSMain(VSOut inp) : SV_Target {
   float4 src = gColour.SampleLevel(gPointClamp, inp.uv, 0.0);
   float3 col = src.rgb;

   const int preset = int(params0.x + 0.5);
   const int skyMode = int(params0.y + 0.5);
   const float surfaceEff = params1.y;
   const float sunBloom = params1.w;
   const bool hasDepth = params2.z > 0.5;

   // 0. Post-SSR Soft Pillowy Snow Drift Veil on Horizontal Surfaces
   if (hasDepth && surfaceEff > 0.01 && (preset == 3 || preset == 4)) {
      float depth = gDepth.SampleLevel(gPointClamp, inp.uv, 0.0);
      if (depth > SKY_DEPTH_EPS) {
         float linearDist = camBack.w / max(depth, 1e-6);
         float maxReach = clamp(params3.x, 75.0, 2000.0);
         if (linearDist > 0.4 && linearDist < maxReach * 1.15) {
            float invPx = rcp(max(abs(camRight.w), 0.1));
            float invPy = rcp(max(abs(camUp.w), 0.1));
            float3 viewOffset0 = view_offset_from_uv(inp.uv, invPx, invPy);
            float3 rayDir = normalize(viewOffset0);
            float3 relPos0 = viewOffset0 * linearDist;
            float3 normal = float3(0.0, 1.0, 0.0);
            if (reconstruct_surface_normal(inp.uv, viewOffset0, relPos0, linearDist, rayDir, invPx, invPy, normal)
                && normal.y > 0.76) {
               float3 worldPos = camPos.xyz + relPos0;
               float3 driftInfo = eval_snow_drift_patch(worldPos, normal, linearDist, surfaceEff, maxReach);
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
      }
   }

   // 1. Volumetric Sun / Sky Bloom & 6-tap Depth-Occluded God-Rays
   if (sunBloom > 0.01) {
      float3 camFwd = normalize(-camBack.xyz);
      float3 sDir = sunDir.xyz;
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

         float aspect = resolution.x * resolution.w;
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

ParticleVSOut ParticleVSMain(uint vid : SV_VertexID) {
   const uint pid = vid / 6u;
   const uint cid = vid % 6u;

   const int preset = int(params0.x + 0.5);
   const uint bucket = pid % 20u;
   // Cull distant buckets in Sunny mote mode BEFORE hashing!
   if (preset == 1 && bucket >= 7u) return cull_vertex();

   static const float2 kQuad[6] = {
      float2(-1.0, -1.0), float2( 1.0, -1.0), float2( 1.0,  1.0),
      float2(-1.0, -1.0), float2( 1.0,  1.0), float2(-1.0,  1.0)
   };
   const float2 corner = kQuad[cid];

   const int skyMode = int(params0.y + 0.5);
   const float intensity = params0.z;
   const float wind = params0.w;
   const float sizeScale = params1.x;
   const float time = camPos.w;
   const float lightning = sunDir.w;
   const float maxReach = clamp(params3.x, 75.0, 2000.0);

   float3 boxSize;
   float bandMinZ = 0.7;
   float bandSizeMul = 1.0;
   float bandBright = 1.0;

   if (bucket < 7u) {
      boxSize = float3(34.0, 22.0, 34.0);
      bandMinZ = 0.75;
      bandSizeMul = 1.00;
      bandBright = 1.00;
   } else if (bucket < 14u) {
      float midSpan = clamp(maxReach * 0.50, 72.0, 155.0);
      boxSize = float3(midSpan, clamp(midSpan * 0.65, 48.0, 100.0), midSpan);
      bandMinZ = 9.0;
      bandSizeMul = 1.85;
      bandBright = 0.92;
   } else {
      float farSpan = clamp(maxReach * 1.45, 130.0, 1000.0);
      boxSize = float3(farSpan, clamp(farSpan * 0.52, 75.0, 420.0), farSpan);
      bandMinZ = 38.0;
      bandSizeMul = 3.60;
      bandBright = 0.78;
   }

   float mode = 0.0;
   float fallSpeed = 3.0;
   float windScale = 0.65;
   float flutterAmp = 0.55;

   if (preset == 4) {
      mode = 0.0;
      fallSpeed = 6.2;
      windScale = 1.35;
      flutterAmp = 0.85;
   } else if (preset == 5 || preset == 6) {
      mode = 1.0;
      float storm = (preset == 6) ? 1.30 : 1.0;
      fallSpeed = 24.0 * storm;
      windScale = 1.10 * storm;
      flutterAmp = 0.02;
   } else if (preset == 8) {
      mode = 2.0;
      fallSpeed = 2.2;
      windScale = 0.95;
      flutterAmp = 1.25;
   } else if (preset == 1) {
      mode = 3.0;
      fallSpeed = 0.35;
      windScale = 0.18;
      flutterAmp = 0.90;
   }

   const float4 rnd0 = hash4u(pid * 2u + 17u);
   const float4 rnd1 = hash4u(pid * 2u + 18u);

   float windX = (0.7 + wind * 7.5) * windScale;
   float windZ = (0.35 + wind * 3.8) * windScale;
   float fallMul = 0.72 + 0.56 * rnd1.x;
   float3 velWorld = float3(windX * (0.82 + 0.36 * rnd1.y), -fallSpeed * fallMul, windZ * (0.82 + 0.36 * rnd1.y));

   float3 invBox = rcp(boxSize);
   float3 anim = velWorld * time;
   float3 animMod = anim - boxSize * floor(anim * invBox);
   float3 camMod = camPos.xyz - boxSize * floor(camPos.xyz * invBox);
   float3 basePos = rnd0.xyz * boxSize + animMod;
   float3 rel = basePos - camMod;
   rel = rel - boxSize * floor(rel * invBox + 0.5);

   // Early behind-camera / out-of-range cull BEFORE sin/cos flutter!
   // Max flutter displacement is <= sqrt(2) * flutterAmp < 1.5 * flutterAmp along camBack.
   float rawViewZ = -dot(rel, camBack.xyz);
   float flutterMargin = flutterAmp * 1.5;
   if (rawViewZ < 0.75 - flutterMargin || rawViewZ > maxReach + flutterMargin) return cull_vertex();

   if (flutterAmp > 0.05) {
      float fPhase = time * (0.85 + rnd1.z * 1.25) + rnd0.w * 62.8318;
      rel.x += sin(fPhase) * flutterAmp * (0.4 + 0.6 * rnd1.w);
      rel.z += cos(fPhase * 0.87 + rnd0.y * 19.0) * flutterAmp * (0.4 + 0.6 * rnd1.z);
   }

   float viewZ = -dot(rel, camBack.xyz);
   if (viewZ < 0.75 || viewZ > maxReach) return cull_vertex();

   float viewX = dot(rel, camRight.xyz);
   float viewY = dot(rel, camUp.xyz);
   float projX = max(abs(camRight.w), 0.15);
   float projY = max(abs(camUp.w), 0.15);
   float invViewZ = rcp(viewZ);
   float2 centerNdc = float2(viewX * invViewZ * projX, viewY * invViewZ * projY);
   if (abs(centerNdc.x) > 1.15 || abs(centerNdc.y) > 1.15) return cull_vertex();

   float3 normBox = abs(rel) * (2.0 * invBox);
   float edgeFade = (1.0 - smoothstep(0.74, 0.99, normBox.x))
                  * (1.0 - smoothstep(0.74, 0.99, normBox.y))
                  * (1.0 - smoothstep(0.74, 0.99, normBox.z));
   if (edgeFade < 0.005) return cull_vertex();

   float innerFade = (bucket < 7u)
      ? smoothstep(0.75, 2.0, viewZ)
      : smoothstep(bandMinZ, bandMinZ * 1.60, viewZ);
   float farFade = 1.0 - smoothstep(maxReach * 0.78, maxReach, viewZ);
   float alpha = edgeFade * innerFade * farFade;
   if (alpha < 0.005) return cull_vertex();

   float safeProjY = clamp(projY, 0.75, 2.80);
   float pxPerStudAtZ = (safeProjY * (resolution.y * 0.5)) * invViewZ;
   float sizeMul = lerp(0.28, 2.05, sizeScale);

   float2 offsetPx = float2(0.0, 0.0);
   float aspectMeta = 1.0;

   if (mode > 0.5 && mode < 1.5) {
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
      float baseWorldRad = (mode > 2.5) ? 0.018 : ((mode > 1.5) ? 0.052 : 0.044);
      float varMul = 0.56 + 0.78 * pow(rnd1.w, 1.75);
      float physPx = baseWorldRad * bandSizeMul * sizeMul * varMul * pxPerStudAtZ;
      float minPx = lerp(0.55, 1.55, sizeScale) * ((bucket < 7u) ? 0.92 : 1.0);
      float maxPx = lerp(2.6, 11.5, sizeScale);
      float radPx = clamp(physPx, minPx, maxPx);
      offsetPx = corner * radPx;
      if (mode > 1.5 && mode < 2.5) {
         offsetPx.y *= 0.68;
      }
   }

   float2 posNdc = centerNdc + offsetPx * float2(2.0 * resolution.z, 2.0 * resolution.w);

   float3 rayDir = normalize(rel);
   float sunBacklit = pow(max(dot(rayDir, sunDir.xyz), 0.0), 4.0);
   float3 pCol = float3(0.96, 0.98, 1.00);
   float baseOpacity = 0.92;

   if (mode < 0.5) {
      bool darkNight = (skyMode == 5 || skyMode == 6);
      float3 skyCol = lerp(float3(0.95, 0.97, 1.00), sun_colour_for_mode(skyMode, preset), 0.10 + 0.22 * sunBacklit);
      pCol = skyCol * (darkNight ? 0.72 : 1.0) * bandBright * (0.82 + 0.18 * rnd1.z);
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

float4 ParticlePSMain(ParticleVSOut inp) : SV_Target {
   const float viewZ = inp.meta.x;
   const float mode = inp.meta.y;

   float shape = 0.0;
   if (mode > 0.5 && mode < 1.5) {
      float across = abs(inp.quadUv.x);
      float along = abs(inp.quadUv.y);
      shape = smoothstep(1.0, 0.15, across) * smoothstep(1.0, 0.20, along);
   } else if (mode > 1.5 && mode < 2.5) {
      float s = sin(inp.meta.z);
      float c = cos(inp.meta.z);
      float2 p = float2(inp.quadUv.x * c - inp.quadUv.y * s, inp.quadUv.x * s + inp.quadUv.y * c);
      p.y *= 1.45;
      float r = length(p);
      shape = smoothstep(1.0, 0.45, r);
   } else {
      float r = length(inp.quadUv);
      if (r >= 1.0) discard;
      shape = smoothstep(1.0, 0.38, r);
   }

   float alpha = inp.color.a * shape;
   if (alpha < 0.004) discard;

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
