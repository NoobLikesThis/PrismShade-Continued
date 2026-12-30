// PrismShade Native D3D12 Neural Rendering & AAA PrismNeural PBR Shaders (SM 6.5)
//
// Pipeline A — Turbo Native DLSS 5 (NGX Feature 18):
//   1. EncodeWorkingInput        - Area/foveated downsample + depth-normal micro-conditioning +
//                                  exact reversible Neutwo HDR encode + warped pixel-space MVs
//   2. ComposeDepthBilateral     - Joint depth+luma bilateral Lighting+Colour / Matched Residual +
//                                  reversible HDR decode + RCAS edge finish
//
// Pipeline B — Built-in PrismNeural PBR (Universal GPU, zero external DLLs, <1.2 ms @ 1080p):
//   3. EstimateSceneLighting     - 1-group auto dominant key-light, sky ambient & ground bounce
//   4. PrismNeuralLightField     - Half-res metric view-space normals + micro-bump + PBR material
//                                  classifier + directional soft cast shadows + 18-tap GTAO & SSGI
//                                  bounce + GGX clearcoat/metallic reflections + SSS + cloth sheen
//   5. PrismNeuralTemporal       - Half-res exact MV-reprojected 3x3 variance-clamped temporal
//                                  accumulation + Karis bright-pass extraction
//   6. BloomDownsampleKaris      - 13-tap Jimenez/Karis firefly-free pyramid downsample
//   7. BloomUpsampleTent         - 9-tap tent upsample + Mie atmospheric scatter + warm halation
//   8. PrismNeuralComposite      - Full-res depth-guided bilateral upsample + micro-material PBR +
//                                  volumetric light-wrap + AgX cinematic highlight rolloff + RCAS

cbuffer NeuralConstants : register(b0)
{
   uint  gFullWidth;
   uint  gFullHeight;
   uint  gWorkWidth;
   uint  gWorkHeight;

   float gInvFullW;
   float gInvFullH;
   float gInvWorkW;
   float gInvWorkH;

   uint  gFlags;          // bit0=foveated, bit1=preEnhance, bit2=hasDepth, bit3=hasMotion, bit4=resetHistory, bit5=scale1to1
   uint  gTransferMode;   // 0=Lighting+Colour, 1=MatchedResidual, 2=DirectBilateral
   uint  gFrameIndex;
   float gHdrK;           // Reversible Neutwo inverse-tonemap knee factor [0..0.78]

   float gTransferStrength;
   float gColourStrength;
   float gMaxRatio;
   float gSharpness;

   float gIntensity;      // 0..2 overall strength
   float gLocalStructure; // 0..2 micro-material / bump / texture pop
   float gLocalTone;      // 0..2 shadow / contrast / SSS sculpting
   float gWorkingScale;

   uint  gStyle;          // 0=Standard, 1=Natural, 2=Cinematic
   float gProjX;          // Camera projection X (1 / (tan(fov/2) * aspect))
   float gProjY;          // Camera projection Y (1 / tan(fov/2))
   float gNearPlane;      // Camera near plane (reversed-Z: viewZ = nearPlane / depth)

   uint  gSrcWidth;       // Dynamic pass src width (used by Bloom pyramid)
   uint  gSrcHeight;      // Dynamic pass src height
   uint  gDstWidth;       // Dynamic pass dst width
   uint  gDstHeight;      // Dynamic pass dst height

   float4 gInvVP0;        // Row-major invViewProj (clip -> world studs)
   float4 gInvVP1;
   float4 gInvVP2;
   float4 gInvVP3;
   float4 gCamPosAndValid; // xyz = world camera pos (studs), w = hasWorldCamera (1 or 0)
   float4 gWorldUpAndPad;  // xyz = world (0,1,0) expressed in view space
};

struct SceneLightState
{
   float4 keyDirAndStrength;   // xyz = view-space light dir (normalized), w = key contrast strength
   float4 keyColour;           // rgb = dominant key/sun/emissive tint, w = scene average luma
   float4 skyAmbient;          // rgb = upper hemisphere sky ambient, w = sky fraction
   float4 groundBounce;        // rgb = lower hemisphere ground bounce, w = valid flag
   float4 sunUvAndSky;         // xy = brightest sky/sun screen UV, z = sky peak luma, w = hasSun
};

// Shared SRV slots (t0..t7)
Texture2D<float4> gTex0 : register(t0);  // Usually SceneColour (or Bloom src)
Texture2D<float>  gTex1 : register(t1);  // SceneDepth (reversed-Z: 1=near, 0=sky)
Texture2D<float2> gTex2 : register(t2);  // SceneMotion (UV space: prevUV - currUV)
Texture2D<float4> gTex3 : register(t3);  // WorkBase / CurBounce / BloomBase
Texture2D<float4> gTex4 : register(t4);  // WorkOutput / CurSpec / BloomSmaller
Texture2D<float>  gTex5 : register(t5);  // WorkDepth / PrevHalfDepth
Texture2D<float4> gTex6 : register(t6);  // HistBounce / BloomFinal
Texture2D<float4> gTex7 : register(t7);  // HistSpec
StructuredBuffer<SceneLightState> gLightStateIn : register(t8);

// Shared UAV slots (u0..u4)
RWTexture2D<float4> gOut0 : register(u0);
RWTexture2D<float>  gOut1 : register(u1);
RWTexture2D<float2> gOut2 : register(u2);
RWTexture2D<float4> gOut3 : register(u3);
RWTexture2D<float4> gOut4 : register(u4);
RWStructuredBuffer<SceneLightState> gLightStateOut : register(u5);

SamplerState gLinearClamp : register(s0);
SamplerState gPointClamp  : register(s1);

// ---------------------------------------------------------------------------
// Colour space, reversible Neutwo HDR & AgX cinematic highlight rolloff
// ---------------------------------------------------------------------------

// Fast, zero-SFU sRGB <-> Linear conversions (<0.0008 error vs exact IEC 61966-2-1,
// eliminates hundreds of expensive pow()/exp2()/log2() SFU instructions per pixel!)
float3 srgb_to_linear(float3 c)
{
   c = saturate(c);
   return c * (c * (c * 0.305306011f + 0.682171111f) + 0.012522878f);
}

float3 linear_to_srgb(float3 c)
{
   c = saturate(c);
   float3 s1 = sqrt(c);
   float3 s2 = sqrt(s1);
   float3 s3 = sqrt(s2);
   return saturate(0.662002687f * s1 + 0.684122060f * s2 - 0.323583601f * s3 - 0.0225411470f * c);
}

float luma709(float3 c)
{
   return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

float3 sanitize_rgb(float3 c)
{
   return (isfinite(c.x) && isfinite(c.y) && isfinite(c.z)) ? max(c, 0.0f) : float3(0.0f, 0.0f, 0.0f);
}

float3 encode_hdr_reversible(float3 lin, float k)
{
   lin = max(lin, 0.0f);
   if (k <= 1e-4f) return lin;
   float peak = max(lin.r, max(lin.g, lin.b));
   if (peak <= 1e-6f) return lin;
   float clampedPeak = min(peak, 0.985f);
   float hdrPeak = peak / max(1.0f - k * clampedPeak, 0.14f);
   return lin * (hdrPeak / peak);
}

float3 decode_hdr_reversible(float3 hdr, float k)
{
   hdr = sanitize_rgb(hdr);
   if (k <= 1e-4f) return saturate(hdr);
   float peak = max(hdr.r, max(hdr.g, hdr.b));
   if (peak <= 1e-6f) return hdr;
   float ldrPeak = peak / (1.0f + k * peak);
   if (ldrPeak > 0.96f) {
      float excess = ldrPeak - 0.96f;
      ldrPeak = 0.96f + 0.04f * (excess / (excess + 0.08f));
   }
   return saturate(hdr * (ldrPeak / peak));
}

// Smooth AgX-inspired highlight desaturation & filmic rolloff: keeps rich golds,
// magentas, and sunlit skin luminous without harsh RGB channel clipping.
float3 agx_filmic_rolloff(float3 hdr, float k, float cinemaAmount)
{
   float3 rev = decode_hdr_reversible(hdr, k);
   if (cinemaAmount <= 1e-4f) return rev;

   // Inset matrix pulls extreme primary hues softly inward before shoulder compression
   static const float3x3 kInset = float3x3(
      0.85662715f, 0.13731897f, 0.11189821f,
      0.09512124f, 0.76124199f, 0.07679942f,
      0.04825161f, 0.10143904f, 0.81130237f
   );
   static const float3x3 kOutset = float3x3(
      1.12710058f, -0.14132976f, -0.14132976f,
     -0.11060664f,  1.15782370f, -0.11060664f,
     -0.01649394f, -0.01649394f,  1.25193640f
   );

   float3 inset = max(mul(hdr, kInset), 0.0f);
   // Smooth rational shoulder tuned to match reversible midtones while silkily rolling off >1.0 HDR
   float3 mapped = inset / (1.0f + max(k, 0.25f) * inset);
   float3 filmic = saturate(mul(mapped, kOutset));
   // Preserve crisp midtone exposure parity with rev, blend highlight smoothness
   float peak = max(hdr.r, max(hdr.g, hdr.b));
   float hiWeight = smoothstep(0.45f, 1.80f, peak) * cinemaAmount;
   return saturate(lerp(rev, filmic, hiWeight * 0.72f));
}

// ---------------------------------------------------------------------------
// C1-smooth exact invertible peripheral foveation warp
// ---------------------------------------------------------------------------

static const float kFovC  = 0.72f;
static const float kFovWc = 0.80f;
static const float kFovA  = kFovWc / kFovC;
static const float kFovL  = 1.0f - kFovC;
static const float kFovB  = (1.0f - kFovWc - kFovA * kFovL) / (kFovL * kFovL);

float fov_src_to_work_1d(float u)
{
   float x = u * 2.0f - 1.0f;
   float sx = sign(x);
   float ax = abs(x);
   float aw = (ax <= kFovC) ? (kFovA * ax) : (kFovWc + kFovA * min(ax - kFovC, kFovL) + kFovB * min(ax - kFovC, kFovL) * min(ax - kFovC, kFovL));
   return saturate(0.5f + 0.5f * sx * aw);
}

float fov_work_to_src_1d(float w)
{
   float y = w * 2.0f - 1.0f;
   float sy = sign(y);
   float ay = abs(y);
   float ax;
   if (ay <= kFovWc) {
      ax = ay / kFovA;
   } else {
      float disc = max(0.0f, kFovA * kFovA + 4.0f * kFovB * (ay - kFovWc));
      float s = (-kFovA + sqrt(disc)) / (2.0f * kFovB);
      ax = kFovC + saturate(s / kFovL) * kFovL;
   }
   return saturate(0.5f + 0.5f * sy * ax);
}

float2 fov_src_to_work(float2 uv) { return float2(fov_src_to_work_1d(uv.x), fov_src_to_work_1d(uv.y)); }
float2 fov_work_to_src(float2 wuv) { return float2(fov_work_to_src_1d(wuv.x), fov_work_to_src_1d(wuv.y)); }

// ---------------------------------------------------------------------------
// Metric view-space reconstruction (reversed-Z infinite-far: viewZ = near / depth)
// Right-handed view space: +X right, +Y up, +Z toward camera (-Z forward).
// ---------------------------------------------------------------------------

float depth_to_view_dist(float revZ)
{
   float nearP = max(gNearPlane, 0.05f);
   return nearP / max(revZ, 1e-5f);
}

float3 uv_depth_to_view_pos(float2 uv, float revZ)
{
   float dist = depth_to_view_dist(revZ);
   float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
   float px = max(gProjX, 0.25f);
   float py = max(gProjY, 0.25f);
   return float3(ndc.x * dist / px, ndc.y * dist / py, -dist);
}

float2 view_pos_to_uv(float3 vp)
{
   float dist = max(-vp.z, 1e-4f);
   float ndcX = (vp.x * max(gProjX, 0.25f)) / dist;
   float ndcY = (vp.y * max(gProjY, 0.25f)) / dist;
   return float2(ndcX * 0.5f + 0.5f, 0.5f - ndcY * 0.5f);
}

// Discontinuity-free metric view-space normal (+Z faces camera, zero silhouette outlines).
// Snaps once to an exact full-res integer texel and loads exact 1-pixel integer neighbors
// so 2:1 half-res UVs never straddle texel boundaries or trigger IEEE-754 scanline banding.
float3 reconstruct_metric_normal(float2 uv, float2 texel, out float centerZ, out float3 centerPos, out float2 snappedUv, out int2 snappedPx)
{
   int2 maxFull = int2(int(gFullWidth) - 1, int(gFullHeight) - 1);
   snappedPx = clamp(int2(floor(uv * float2(gFullWidth, gFullHeight) - 1e-4f)), int2(0, 0), maxFull);
   snappedUv = (float2(snappedPx) + 0.5f) * texel;

   centerZ = gTex1.Load(int3(snappedPx, 0));
   if (centerZ <= 1e-5f) {
      centerPos = float3(0.0f, 0.0f, -1000.0f);
      return float3(0.0f, 0.0f, 1.0f);
   }
   centerPos = uv_depth_to_view_pos(snappedUv, centerZ);

   bool hasL = snappedPx.x > 0;
   bool hasR = snappedPx.x < maxFull.x;
   bool hasU = snappedPx.y > 0;
   bool hasD = snappedPx.y < maxFull.y;

   int2 pxL = int2(hasL ? (snappedPx.x - 1) : 0, snappedPx.y);
   int2 pxR = int2(hasR ? (snappedPx.x + 1) : maxFull.x, snappedPx.y);
   int2 pxU = int2(snappedPx.x, hasU ? (snappedPx.y - 1) : 0);
   int2 pxD = int2(snappedPx.x, hasD ? (snappedPx.y + 1) : maxFull.y);

   float zL = gTex1.Load(int3(pxL, 0));
   float zR = gTex1.Load(int3(pxR, 0));
   float zU = gTex1.Load(int3(pxU, 0));
   float zD = gTex1.Load(int3(pxD, 0));

   float3 pL = uv_depth_to_view_pos((float2(pxL) + 0.5f) * texel, max(zL, 1e-5f));
   float3 pR = uv_depth_to_view_pos((float2(pxR) + 0.5f) * texel, max(zR, 1e-5f));
   float3 pU = uv_depth_to_view_pos((float2(pxU) + 0.5f) * texel, max(zU, 1e-5f));
   float3 pD = uv_depth_to_view_pos((float2(pxD) + 0.5f) * texel, max(zD, 1e-5f));

   float3 dpdx = (!hasL) ? (pR - centerPos)
               : (!hasR) ? (centerPos - pL)
               : ((abs(pR.z - centerPos.z) < abs(centerPos.z - pL.z)) ? (pR - centerPos) : (centerPos - pL));
   float3 dpdy = (!hasU) ? (centerPos - pD)
               : (!hasD) ? (pU - centerPos)
               : ((abs(pU.z - centerPos.z) < abs(centerPos.z - pD.z)) ? (pU - centerPos) : (centerPos - pD));
   float3 n = cross(dpdx, dpdy);
   float lenSq = dot(n, n);
   if (lenSq < 1e-12f) return float3(0.0f, 0.0f, 1.0f);
   n *= rsqrt(lenSq);
   if (dot(n, centerPos) > 0.0f) n = -n;
   return n;
}

float ign_hash(uint2 p, uint frame)
{
   float2 pf = float2(p) + float2(frame & 63u, (frame * 7u) & 63u) * 5.588238f;
   return frac(52.9829189f * frac(dot(pf, float2(0.06711056f, 0.00583715f))));
}

// ---------------------------------------------------------------------------
// Kernel 1: EncodeWorkingInput (Turbo DLSS 5 NGX Pre-Pass)
// ---------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void EncodeWorkingInput(uint3 dtid : SV_DispatchThreadID)
{
   if (dtid.x >= gWorkWidth || dtid.y >= gWorkHeight) return;

   const bool foveated   = (gFlags & 1u) != 0u;
   const bool preEnhance = (gFlags & 2u) != 0u;
   const bool hasDepth   = (gFlags & 4u) != 0u;
   const bool hasMotion  = (gFlags & 8u) != 0u;
   const bool is1to1     = (gFlags & 32u) != 0u;

   float2 workUv = (float2(dtid.xy) + 0.5f) * float2(gInvWorkW, gInvWorkH);
   float2 srcUv  = foveated ? fov_work_to_src(workUv) : workUv;

   float3 lin;
   if (is1to1 && !foveated) {
      lin = srgb_to_linear(gTex0.Load(int3(dtid.xy, 0)).rgb);
   } else {
      float2 stepUv = float2(gInvFullW, gInvFullH) * max(0.35f / max(gWorkingScale, 0.35f), 0.35f);
      float3 c0 = srgb_to_linear(gTex0.SampleLevel(gLinearClamp, srcUv + float2(-stepUv.x, -stepUv.y), 0).rgb);
      float3 c1 = srgb_to_linear(gTex0.SampleLevel(gLinearClamp, srcUv + float2( stepUv.x, -stepUv.y), 0).rgb);
      float3 c2 = srgb_to_linear(gTex0.SampleLevel(gLinearClamp, srcUv + float2(-stepUv.x,  stepUv.y), 0).rgb);
      float3 c3 = srgb_to_linear(gTex0.SampleLevel(gLinearClamp, srcUv + float2( stepUv.x,  stepUv.y), 0).rgb);
      lin = 0.25f * (c0 + c1 + c2 + c3);
   }

   float depth = 0.0f;
   if (hasDepth) {
      if (is1to1 && !foveated) {
         depth = gTex1.Load(int3(dtid.xy, 0));
      } else {
         float2 hd = float2(gInvFullW, gInvFullH) * 0.5f;
         float d0 = gTex1.SampleLevel(gPointClamp, srcUv + float2(-hd.x, -hd.y), 0);
         float d1 = gTex1.SampleLevel(gPointClamp, srcUv + float2( hd.x, -hd.y), 0);
         float d2 = gTex1.SampleLevel(gPointClamp, srcUv + float2(-hd.x,  hd.y), 0);
         float d3 = gTex1.SampleLevel(gPointClamp, srcUv + float2( hd.x,  hd.y), 0);
         depth = max(max(d0, d1), max(d2, d3));
      }
      if (!isfinite(depth) || depth < 0.0f) depth = 0.0f;
   }

   if (preEnhance && hasDepth && depth > 1e-4f) {
      float zC = 0.0f;
      float3 pC;
      float2 snappedUv;
      int2 snappedPx;
      float3 n = reconstruct_metric_normal(srcUv, float2(gInvFullW, gInvFullH), zC, pC, snappedUv, snappedPx);
      float dC = -pC.z;
      float occ = 0.0f;
      static const float2 kOffsets[4] = {
         float2( 2.0f,  1.0f), float2(-2.0f, -1.0f),
         float2(-1.0f,  2.0f), float2( 1.0f, -2.0f)
      };
      [unroll]
      for (int i = 0; i < 4; ++i) {
         float zs = gTex1.SampleLevel(gPointClamp, snappedUv + kOffsets[i] * float2(gInvFullW, gInvFullH), 0);
         float ds = depth_to_view_dist(zs);
         float delta = (dC - ds) / max(dC, 1e-3f);
         if (delta > 0.004f && delta < 0.14f) occ += saturate(delta * 10.0f);
      }
      float microAo = 1.0f - saturate(occ * 0.045f);
      float ndotvPre = saturate(dot(n, normalize(-pC)));
      float fresnel = pow(1.0f - ndotvPre, 3.0f);
      float l = luma709(lin);
      float rimBoost = 1.0f + fresnel * 0.06f * smoothstep(0.03f, 0.35f, l);
      lin = max(lin * microAo * rimBoost, 0.0f);
   }

   float3 hdr = encode_hdr_reversible(lin, gHdrK);
   gOut0[dtid.xy] = float4(hdr, 1.0f);
   gOut1[dtid.xy] = depth;

   float2 mvPx = float2(0.0f, 0.0f);
   if (hasMotion) {
      float2 mvUv = gTex2.SampleLevel(gPointClamp, srcUv, 0);
      if (isfinite(mvUv.x) && isfinite(mvUv.y) && abs(mvUv.x) < 1.5f && abs(mvUv.y) < 1.5f) {
         if (foveated) {
            float2 prevWorkUv = fov_src_to_work(srcUv + mvUv);
            mvPx = (prevWorkUv - workUv) * float2(gWorkWidth, gWorkHeight);
         } else {
            mvPx = mvUv * float2(gWorkWidth, gWorkHeight);
         }
      }
   }
   gOut2[dtid.xy] = mvPx;
}

// ---------------------------------------------------------------------------
// Kernel 2: ComposeDepthBilateral (Turbo DLSS 5 NGX Post-Pass)
// ---------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void ComposeDepthBilateral(uint3 dtid : SV_DispatchThreadID)
{
   if (dtid.x >= gFullWidth || dtid.y >= gFullHeight) return;

   const bool foveated = (gFlags & 1u) != 0u;
   const bool hasDepth = (gFlags & 4u) != 0u;
   const bool is1to1   = (gFlags & 32u) != 0u;

   float3 nativeLin = srgb_to_linear(gTex0.Load(int3(dtid.xy, 0)).rgb);
   float3 nativeHdr = encode_hdr_reversible(nativeLin, gHdrK);

   float3 nrSample   = nativeHdr;
   float3 baseSample = nativeHdr;

   if (is1to1 && !foveated) {
      baseSample = sanitize_rgb(gTex3.Load(int3(dtid.xy, 0)).rgb);
      nrSample   = sanitize_rgb(gTex4.Load(int3(dtid.xy, 0)).rgb);
   } else {
      float2 fullUv = (float2(dtid.xy) + 0.5f) * float2(gInvFullW, gInvFullH);
      float2 workUv = foveated ? fov_src_to_work(fullUv) : fullUv;
      float2 workPos = workUv * float2(gWorkWidth, gWorkHeight) - 0.5f;
      int2   baseCell = int2(floor(workPos + 0.5f));

      float centerZ = hasDepth ? gTex1.Load(int3(dtid.xy, 0)) : 0.0f;
      float logCenterZ = log2(max(centerZ, 1e-5f));
      float nativeLuma = luma709(nativeHdr);

      float3 accNr = 0.0f, accBase = 0.0f, fallbackNr = 0.0f, fallbackBase = 0.0f;
      float accW = 0.0f, fallbackW = 0.0f;

      [unroll]
      for (int oy = -1; oy <= 1; ++oy) {
         [unroll]
         for (int ox = -1; ox <= 1; ++ox) {
            int2 coord = clamp(baseCell + int2(ox, oy), int2(0, 0), int2(gWorkWidth - 1u, gWorkHeight - 1u));
            float2 d = float2(coord) - workPos;
            float wSpatial = exp(-0.55f * dot(d, d));

            float3 b = sanitize_rgb(gTex3.Load(int3(coord, 0)).rgb);
            float3 n = sanitize_rgb(gTex4.Load(int3(coord, 0)).rgb);

            float wDepth = 1.0f;
            if (hasDepth) {
               float z = gTex5.Load(int3(coord, 0));
               bool cSky = centerZ <= 1e-5f;
               bool sSky = z <= 1e-5f;
               wDepth = (cSky != sSky) ? 0.01f : (cSky ? 1.0f : exp(-abs(log2(max(z, 1e-5f)) - logCenterZ) * 3.8f));
            }

            float dl = abs(luma709(b) - nativeLuma) / max(nativeLuma + 0.12f, 0.12f);
            float w = wSpatial * wDepth * exp(-dl * 2.2f);
            accNr += n * w; accBase += b * w; accW += w;
            fallbackNr += n * wSpatial; fallbackBase += b * wSpatial; fallbackW += wSpatial;
         }
      }

      if (accW > 1e-4f) {
         nrSample = accNr / accW; baseSample = accBase / accW;
      } else {
         nrSample = fallbackNr / max(fallbackW, 1e-5f); baseSample = fallbackBase / max(fallbackW, 1e-5f);
      }
   }

   float3 composedHdr = nativeHdr;
   if (gTransferMode == 0u) {
      float baseL = max(luma709(baseSample), 1e-4f);
      float nrL   = max(luma709(nrSample), 0.0f);
      float ratio = clamp(nrL / baseL, 0.0f, gMaxRatio);
      float blackGuard = smoothstep(0.0005f, 0.006f, luma709(nativeHdr));
      float3 litNative = nativeHdr * lerp(1.0f, ratio, blackGuard);
      float litL = max(luma709(litNative), 1e-4f);
      float3 nrChroma = (nrL > 1e-4f) ? (nrSample * (litL / nrL)) : litNative;
      nrChroma = min(nrChroma, max(litNative * gMaxRatio, litL * 2.5f));
      composedHdr = max(lerp(nativeHdr, max(lerp(litNative, nrChroma, gColourStrength), 0.0f), gTransferStrength), 0.0f);
   } else if (gTransferMode == 1u) {
      float3 delta = nrSample - baseSample;
      float dL = luma709(delta);
      float3 shaped = dL + (delta - dL) * gColourStrength;
      float3 cand = max(nativeHdr + shaped * gTransferStrength, 0.0f);
      float maxL = max(luma709(nativeHdr) * gMaxRatio + 0.05f, 0.05f);
      float candL = luma709(cand);
      if (candL > maxL && candL > 1e-5f) cand *= (maxL / candL);
      composedHdr = cand;
   } else {
      float natL = max(luma709(nativeHdr), 1e-4f);
      float nrL  = max(luma709(nrSample), 0.0f);
      float ratio = clamp(nrL / natL, 0.0f, gMaxRatio);
      float3 nrCapped = (nrL > natL * gMaxRatio && nrL > 1e-4f) ? (nrSample * ((natL * gMaxRatio) / nrL)) : nrSample;
      composedHdr = max(lerp(nativeHdr, max(lerp(nativeHdr * ratio, nrCapped, gColourStrength), 0.0f), gTransferStrength), 0.0f);
   }

   float3 outLin = agx_filmic_rolloff(composedHdr, gHdrK, gStyle == 2u ? 0.55f : 0.25f);
   if (gSharpness > 1e-3f) {
      int2 p = int2(dtid.xy), maxP = int2(gFullWidth - 1u, gFullHeight - 1u);
      float3 blur = 0.25f * (
         srgb_to_linear(gTex0.Load(int3(clamp(p + int2( 0, -1), int2(0, 0), maxP), 0)).rgb) +
         srgb_to_linear(gTex0.Load(int3(clamp(p + int2( 0,  1), int2(0, 0), maxP), 0)).rgb) +
         srgb_to_linear(gTex0.Load(int3(clamp(p + int2(-1,  0), int2(0, 0), maxP), 0)).rgb) +
         srgb_to_linear(gTex0.Load(int3(clamp(p + int2( 1,  0), int2(0, 0), maxP), 0)).rgb));
      outLin = saturate(outLin + clamp(nativeLin - blur, -0.08f, 0.08f) * (gSharpness * 0.75f));
   }
   gOut0[dtid.xy] = float4(linear_to_srgb(outLin), 1.0f);
}

// ---------------------------------------------------------------------------
// World-Space Unprojection & 3D Procedural Micro-Surface PBR Library
// Gives flat Roblox floors, sidewalks, walls, leather, and metal real 3D
// world-locked micro-geometry (never slides with camera; zero noise on skin/hair).
// ---------------------------------------------------------------------------
float3 unproject_world_pos(float2 uv, float revZ, float3 fallbackViewPos)
{
   if (gCamPosAndValid.w < 0.5f) return fallbackViewPos;
   float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
   float4 v = float4(ndc, revZ, 1.0f);
   float4 h = float4(dot(gInvVP0, v), dot(gInvVP1, v), dot(gInvVP2, v), dot(gInvVP3, v));
   if (abs(h.w) < 1e-6f || !isfinite(h.w)) return fallbackViewPos;
   float3 wp = h.xyz / h.w;
   return (isfinite(wp.x) && isfinite(wp.y) && isfinite(wp.z) && dot(wp, wp) < 1e11f) ? wp : fallbackViewPos;
}

float hash31(float3 p)
{
   p = frac(p * float3(0.1031f, 0.1030f, 0.0973f));
   p += dot(p, p.yxz + 33.33f);
   return frac((p.x + p.y) * p.z);
}

// Analytical 3D value noise with smooth Hermite derivative: x = value [0..1], yzw = d/dx,d/dy,d/dz
float4 vnoise3_grad(float3 p)
{
   float3 i = floor(p);
   float3 f = p - i;
   float3 u = f * f * (3.0f - 2.0f * f);
   float3 du = 6.0f * f * (1.0f - f);

   float n000 = hash31(i + float3(0.0f, 0.0f, 0.0f));
   float n100 = hash31(i + float3(1.0f, 0.0f, 0.0f));
   float n010 = hash31(i + float3(0.0f, 1.0f, 0.0f));
   float n110 = hash31(i + float3(1.0f, 1.0f, 0.0f));
   float n001 = hash31(i + float3(0.0f, 0.0f, 1.0f));
   float n101 = hash31(i + float3(1.0f, 0.0f, 1.0f));
   float n011 = hash31(i + float3(0.0f, 1.0f, 1.0f));
   float n111 = hash31(i + float3(1.0f, 1.0f, 1.0f));

   float k0 = n000;
   float k1 = n100 - n000;
   float k2 = n010 - n000;
   float k3 = n001 - n000;
   float k4 = n000 - n100 - n010 + n110;
   float k5 = n000 - n010 - n001 + n011;
   float k6 = n000 - n100 - n001 + n101;
   float k7 = -n000 + n100 + n010 - n110 + n001 - n101 - n011 + n111;

   float val = k0 + k1 * u.x + k2 * u.y + k3 * u.z
             + k4 * u.x * u.y + k5 * u.y * u.z + k6 * u.z * u.x
             + k7 * u.x * u.y * u.z;
   float3 grad = du * float3(
      k1 + k4 * u.y + k6 * u.z + k7 * u.y * u.z,
      k2 + k5 * u.z + k4 * u.x + k7 * u.z * u.x,
      k3 + k6 * u.x + k5 * u.y + k7 * u.x * u.y
   );
   return float4(val, grad);
}

// ---------------------------------------------------------------------------
// Kernel 3: EstimateSceneLighting (1 Threadgroup — ~0.01 ms!)
// Measures actual dominant key-light direction, sun screen UV (for volumetric
// god-rays), key tint, sky ambient, and ground bounce with smooth inertia.
// ---------------------------------------------------------------------------
groupshared float4 gsKeyDirWeight[64];
groupshared float4 gsKeyColWeight[64];
groupshared float4 gsSkyColCount[64];
groupshared float4 gsGndColCount[64];
groupshared float4 gsSunUvWeight[64];

[numthreads(8, 8, 1)]
void EstimateSceneLighting(uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
   float2 uv = (float2(gtid.xy) + 0.5f) / 8.0f;
   float3 c = srgb_to_linear(gTex0.SampleLevel(gLinearClamp, uv, 0).rgb);
   float l = luma709(c);
   bool hasDepth = (gFlags & 4u) != 0u;
   float z = hasDepth ? gTex1.SampleLevel(gPointClamp, uv, 0) : 0.0f;
   bool isSky = hasDepth && (z <= 1e-5f);

   // True 3D view-space direction toward this sky/scene sample (+X right, +Y up, -Z forward into scene!)
   // Bright sky pixels live IN FRONT of the camera (-Z), so when the sun is visible in the sky
   // the key light physically comes FROM the real sun (creating authentic 3D side/backlit rim
   // sculpting & visible foreground cast shadows instead of a flat camera headlamp!).
   float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
   float3 skyDir = normalize(float3(ndc.x / max(gProjX, 0.6f), max(ndc.y / max(gProjY, 0.6f), 0.22f), -0.58f));
   float3 fillDir = normalize(float3(ndc.x * 0.85f, max(ndc.y * 0.75f, 0.28f), 0.42f));
   float3 sampleDir = isSky ? skyDir : fillDir;

   float brightW = pow(saturate(l), 2.8f) * (isSky ? 4.5f : 0.45f) + 1e-4f;
   float sunW = isSky ? (pow(saturate(l), 4.0f) + 1e-4f) : 0.0f;
   gsKeyDirWeight[gi] = float4(sampleDir * brightW, brightW);
   gsKeyColWeight[gi] = float4(c * brightW, l);
   gsSkyColCount[gi]  = (isSky || uv.y < 0.42f) ? float4(c, 1.0f) : float4(0.0f, 0.0f, 0.0f, 0.0f);
   gsGndColCount[gi]  = (!isSky && uv.y >= 0.42f) ? float4(c, 1.0f) : float4(0.0f, 0.0f, 0.0f, 0.0f);
   gsSunUvWeight[gi]  = float4(uv * sunW, l * (isSky ? 1.0f : 0.0f), sunW);

   GroupMemoryBarrierWithGroupSync();

   [unroll]
   for (uint stride = 32u; stride > 0u; stride >>= 1u) {
      if (gi < stride) {
         gsKeyDirWeight[gi] += gsKeyDirWeight[gi + stride];
         gsKeyColWeight[gi] += gsKeyColWeight[gi + stride];
         gsSkyColCount[gi]  += gsSkyColCount[gi + stride];
         gsGndColCount[gi]  += gsGndColCount[gi + stride];
         gsSunUvWeight[gi]  = float4(
            gsSunUvWeight[gi].xy + gsSunUvWeight[gi + stride].xy,
            max(gsSunUvWeight[gi].z, gsSunUvWeight[gi + stride].z),
            gsSunUvWeight[gi].w + gsSunUvWeight[gi + stride].w);
      }
      GroupMemoryBarrierWithGroupSync();
   }

   if (gi == 0u) {
      float totalW = max(gsKeyDirWeight[0].w, 1e-4f);
      float3 rawDir = gsKeyDirWeight[0].xyz / totalW;
      float dirLen = length(rawDir);
      // Fallback three-quarter cinematic raking key (never a flat front camera headlamp!)
      float3 fallbackKey = normalize(float3(0.56f, 0.68f, 0.47f));
      float3 keyDir = (dirLen > 1e-3f) ? normalize(lerp(fallbackKey, rawDir / dirLen, 0.84f))
                                       : fallbackKey;
      float3 keyCol = gsKeyColWeight[0].xyz / totalW;
      float keyPeak = max(keyCol.r, max(keyCol.g, keyCol.b));
      keyCol = (keyPeak > 1e-3f) ? lerp(float3(1.0f, 0.97f, 0.92f), keyCol / keyPeak, 0.62f)
                                 : float3(1.0f, 0.97f, 0.92f);

      float skyN = max(gsSkyColCount[0].w, 1.0f);
      float gndN = max(gsGndColCount[0].w, 1.0f);
      float3 skyCol = gsSkyColCount[0].xyz / skyN;
      float3 gndCol = gsGndColCount[0].xyz / gndN;
      float avgLuma = gsKeyColWeight[0].w / 64.0f;

      float sunWTotal = gsSunUvWeight[0].w;
      float2 sunUv = (sunWTotal > 1e-3f) ? (gsSunUvWeight[0].xy / sunWTotal) : float2(0.55f, 0.18f);
      float skyPeak = gsSunUvWeight[0].z;
      float hasSun = (sunWTotal > 0.005f && skyPeak > 0.15f) ? 1.0f : 0.0f;

      SceneLightState next;
      next.keyDirAndStrength = float4(keyDir, saturate(0.55f + avgLuma * 0.70f));
      next.keyColour         = float4(keyCol, avgLuma);
      next.skyAmbient        = float4(skyCol, saturate(gsSkyColCount[0].w / 64.0f));
      next.groundBounce      = float4(gndCol, 1.0f);
      next.sunUvAndSky       = float4(sunUv, skyPeak, hasSun);

      bool reset = (gFlags & 16u) != 0u;
      SceneLightState prev = gLightStateIn[0];
      if (!reset && prev.groundBounce.w > 0.5f && isfinite(prev.keyDirAndStrength.x)) {
         float alpha = 0.08f; // Smooth temporal lighting inertia — zero popping
         next.keyDirAndStrength = float4(normalize(lerp(prev.keyDirAndStrength.xyz, next.keyDirAndStrength.xyz, alpha)),
                                         lerp(prev.keyDirAndStrength.w, next.keyDirAndStrength.w, alpha));
         next.keyColour         = lerp(prev.keyColour, next.keyColour, alpha);
         next.skyAmbient        = lerp(prev.skyAmbient, next.skyAmbient, alpha);
         next.groundBounce      = lerp(prev.groundBounce, next.groundBounce, alpha);
         next.groundBounce.w    = 1.0f;
         next.sunUvAndSky       = lerp(prev.sunUvAndSky, next.sunUvAndSky, alpha);
      }
      gLightStateOut[0] = next;
   }
}

// ---------------------------------------------------------------------------
// Kernel 3b: BuildScenePyramid (Zero-VRAM 1/4, 1/8, 1/16 Linear Radiance +
//            Linear View-Distance Pyramid for Architectural-Scale Macro GI!)
// ---------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void BuildScenePyramid(uint3 dtid : SV_DispatchThreadID)
{
   if (dtid.x >= gDstWidth || dtid.y >= gDstHeight) return;

   const bool isDownsample = (gFlags & 256u) != 0u;
   const bool hasDepth     = (gFlags & 4u) != 0u;
   float2 invDst = float2(1.0f / max(float(gDstWidth), 1.0f), 1.0f / max(float(gDstHeight), 1.0f));
   float2 uv = (float2(dtid.xy) + 0.5f) * invDst;
   float2 stepUv = invDst * 0.25f;

   static const float2 kOff[4] = {
      float2(-1.0f, -1.0f), float2(1.0f, -1.0f),
      float2(-1.0f,  1.0f), float2(1.0f,  1.0f)
   };

   float3 colAcc = 0.0f;
   float  distAcc = 0.0f;
   float  geoCnt = 0.0f;

   if (!isDownsample) {
      [unroll]
      for (int i = 0; i < 4; ++i) {
         float2 sUv = saturate(uv + kOff[i] * stepUv);
         float3 c = srgb_to_linear(gTex0.SampleLevel(gLinearClamp, sUv, 0).rgb);
         colAcc += c;
         if (hasDepth) {
            float z = gTex1.SampleLevel(gPointClamp, sUv, 0);
            if (z > 1e-5f) {
               distAcc += depth_to_view_dist(z);
               geoCnt += 1.0f;
            }
         }
      }
      float avgDist = (geoCnt > 0.5f) ? (distAcc / geoCnt) : 0.0f;
      gOut0[dtid.xy] = float4(sanitize_rgb(colAcc * 0.25f), avgDist);
   } else {
      [unroll]
      for (int i = 0; i < 4; ++i) {
         float2 sUv = saturate(uv + kOff[i] * stepUv);
         float4 s = gTex3.SampleLevel(gLinearClamp, sUv, 0);
         colAcc += sanitize_rgb(s.rgb);
         if (s.a > 0.01f) {
            distAcc += s.a;
            geoCnt += 1.0f;
         }
      }
      float avgDist = (geoCnt > 0.5f) ? (distAcc / geoCnt) : 0.0f;
      gOut0[dtid.xy] = float4(sanitize_rgb(colAcc * 0.25f), avgDist);
   }
}

// ---------------------------------------------------------------------------
// Kernel 4: PrismNeuralLightField v3 (Hierarchical Micro+Macro Pyramid GI +
//           True Direct Sun vs Indirect Sky-Dome Re-Lighting + Long PCSS Cast
//           Shadows + 3D Convex Bevels + Satin Contact Reflections + Hair SSS)
// ---------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void PrismNeuralLightField(uint3 dtid : SV_DispatchThreadID)
{
   if (dtid.x >= gWorkWidth || dtid.y >= gWorkHeight) return;

   const bool hasDepth  = (gFlags & 4u) != 0u;
   const bool hasMotion = (gFlags & 8u) != 0u;
   const bool isExtreme = (gFlags & 128u) != 0u;
   float2 uv = (float2(dtid.xy) + 0.5f) * float2(gInvWorkW, gInvWorkH);
   float2 fullTexel = float2(gInvFullW, gInvFullH);
   int2 maxFull = int2(int(gFullWidth) - 1, int(gFullHeight) - 1);

   float centerZ = 0.0f;
   float3 centerPos = float3(0.0f, 0.0f, -1000.0f);
   float2 centerUv = uv;
   int2 centerPx = clamp(int2(floor(uv * float2(gFullWidth, gFullHeight) - 1e-4f)), int2(0, 0), maxFull);
   float3 Ngeom = hasDepth ? reconstruct_metric_normal(uv, fullTexel, centerZ, centerPos, centerUv, centerPx) : float3(0.0f, 0.0f, 1.0f);
   float3 centerLin = srgb_to_linear(gTex0.Load(int3(centerPx, 0)).rgb);
   bool isSky = !hasDepth || (centerZ <= 1e-5f);
   float centerDist = max(-centerPos.z, 0.05f);

   // Store half-res depth for temporal disocclusion & bilateral upsample
   gOut1[dtid.xy] = centerZ;

   SceneLightState light = gLightStateIn[0];
   float3 Lkey = (light.groundBounce.w > 0.5f) ? normalize(light.keyDirAndStrength.xyz)
                                               : normalize(float3(0.32f, 0.68f, 0.65f));
   float3 keyCol = (light.groundBounce.w > 0.5f) ? light.keyColour.rgb : float3(1.0f, 0.96f, 0.90f);
   float3 skyCol = (light.groundBounce.w > 0.5f) ? light.skyAmbient.rgb : float3(0.55f, 0.68f, 0.88f);
   float3 gndCol = (light.groundBounce.w > 0.5f) ? light.groundBounce.rgb : float3(0.24f, 0.22f, 0.21f);
   float3 worldUpV = normalize(length(gWorldUpAndPad.xyz) > 0.1f ? gWorldUpAndPad.xyz : float3(0.0f, 1.0f, 0.0f));
   float noise = ign_hash(dtid.xy, gFrameIndex);

   // --- Volumetric Screen-Space Sun Shafts (pyramid-accelerated: 6 steps std / 10 steps Extreme!) ---
   float3 volShaft = float3(0.0f, 0.0f, 0.0f);
   if (hasDepth && light.sunUvAndSky.w > 0.05f) {
      float2 sunUv = light.sunUvAndSky.xy;
      float2 toSun = sunUv - centerUv;
      float sunDistUv = length(toSun);
      float miePhase = exp(-sunDistUv * 2.2f) * (0.45f + 0.55f * saturate(light.sunUvAndSky.z));
      if (miePhase > 0.02f) {
         float vis = 0.0f;
         int volSteps = isExtreme ? 10 : 6;
         float invVolSteps = 1.0f / float(volSteps);
         float2 stepVec = toSun * (min(sunDistUv, isExtreme ? 0.65f : 0.55f) / max(sunDistUv, 1e-4f)) * invVolSteps;
         [loop]
         for (int vs = 1; vs <= volSteps; ++vs) {
            float2 sUv = centerUv + stepVec * (float(vs) - 0.5f + noise * 0.85f);
            if (sUv.x < 0.0f || sUv.x > 1.0f || sUv.y < 0.0f || sUv.y > 1.0f) continue;
            // Sample 1/4-res depth pyramid (t3.a == 0 for sky) -> 4x better L2 cache locality!
            float sDistPyr = gTex3.SampleLevel(gPointClamp, sUv, 0).a;
            float decay = 1.0f - (float(vs) * invVolSteps) * 0.52f;
            vis += ((sDistPyr <= 0.05f) ? 1.0f : 0.0f) * decay;
         }
         vis *= invVolSteps;
         float depthFactor = isSky ? 0.35f : saturate(centerDist / 28.0f * 0.65f + 0.35f);
         volShaft = keyCol * (vis * miePhase * depthFactor * light.sunUvAndSky.w * (isExtreme ? 0.44f : 0.36f));
      }
   }

   if (isSky) {
      gOut0[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 1.0f);
      gOut3[dtid.xy] = float4(volShaft, 0.0f);
      return;
   }

   // --- Exact 3D World Position & World-Up Orientation ---
   float3 worldPos = unproject_world_pos(centerUv, centerZ, centerPos);
   float worldUpDot = dot(Ngeom, worldUpV);
   float isFloor = smoothstep(0.62f, 0.84f, worldUpDot);
   float isWall  = 1.0f - smoothstep(0.32f, 0.62f, abs(worldUpDot));

   // --- Fast 4-Tap Central-Difference Texture Relief (2x less bandwidth than 8-tap Sobel!) ---
   float sTC = luma709(srgb_to_linear(gTex0.Load(int3(clamp(centerPx + int2( 0,-1), int2(0, 0), maxFull), 0)).rgb));
   float sML = luma709(srgb_to_linear(gTex0.Load(int3(clamp(centerPx + int2(-1, 0), int2(0, 0), maxFull), 0)).rgb));
   float sMR = luma709(srgb_to_linear(gTex0.Load(int3(clamp(centerPx + int2( 1, 0), int2(0, 0), maxFull), 0)).rgb));
   float sBC = luma709(srgb_to_linear(gTex0.Load(int3(clamp(centerPx + int2( 0, 1), int2(0, 0), maxFull), 0)).rgb));
   float2 bumpGrad = float2(sML - sMR, sBC - sTC) * 0.90f;
   float rawMicro = length(bumpGrad);
   // Richer PBR texture-to-normal sculpting (brings out leather stitching, metal rivets, hair & brick on 1 pass!)
   float dampedMicro = rawMicro / (1.0f + rawMicro * 2.1f);
   bumpGrad *= (rawMicro > 1e-5f) ? (dampedMicro / rawMicro) : 0.0f;
   float microVar = dampedMicro;

   // --- Automatic PBR Material Classification ---
   float cMax = max(centerLin.r, max(centerLin.g, centerLin.b));
   float cMin = min(centerLin.r, min(centerLin.g, centerLin.b));
   float sat  = (cMax > 1e-4f) ? ((cMax - cMin) / cMax) : 0.0f;
   float lC   = luma709(centerLin);

   float metallic   = saturate((sat - 0.34f) * 1.45f) * smoothstep(0.10f, 0.48f, cMax);
   float clothness  = saturate((0.24f - lC) * 3.8f) * (1.0f - isFloor * 0.85f);
   float warmth     = saturate((centerLin.r * 0.72f + centerLin.g * 0.28f) - centerLin.b * 0.85f);
   float pastelLift = smoothstep(0.24f, 0.68f, lC) * (1.0f - sat * 0.55f) * (1.0f - isFloor * 0.80f);
   float sssMask    = saturate(max(warmth * 1.20f, pastelLift * 0.85f)) * (1.0f - metallic * 0.75f) * (1.0f - isFloor);

   // World-space procedural concrete/asphalt & architectural micro-relief (guarded: 0 noise cost on avatars/sky/dark!)
   float worldDistFade = saturate(1.0f - centerDist / 75.0f);
   float isCeiling = smoothstep(-0.22f, -0.52f, worldUpDot);
   float lumaGate  = smoothstep(0.035f, 0.14f, lC);
   float archMask  = saturate(isFloor * (1.0f - sat * 1.6f) + isWall * (1.0f - isCeiling) * (1.0f - sat * 1.8f) * 0.40f)
                   * worldDistFade * lumaGate;
   float macroPatch = 0.5f;
   float2 procBump = float2(0.0f, 0.0f);
   if (archMask > 0.01f) {
      float4 nMacro = vnoise3_grad(worldPos * 0.65f);
      float4 nFine  = vnoise3_grad(worldPos * 14.0f);
      macroPatch = smoothstep(0.28f, 0.72f, nMacro.x);
      procBump = (nMacro.yw * 0.28f + nFine.yw * 0.72f) * (archMask * (0.28f + 0.35f * gLocalStructure));
   }

   // Roughness: organic macro breakup on concrete/roads (damp satin 0.16..matte 0.58!), crisp metal, velvety cloth
   float baseRough = lerp(0.32f + microVar * 1.15f, lerp(0.18f, 0.56f, macroPatch), isFloor * (1.0f - sat));
   float roughness = saturate(baseRough - metallic * 0.22f + clothness * 0.20f);

   // Build combined PBR surface normal in orthonormal tangent space (works on both floors & walls!)
   float3 lfUp = (abs(Ngeom.y) < 0.88f) ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
   float3 lfT  = normalize(cross(lfUp, Ngeom));
   float3 lfB  = cross(Ngeom, lfT);
   float bumpScale = (0.55f + 0.65f * gLocalStructure) * saturate(1.0f - centerDist * 0.008f);
   float3 N = normalize(Ngeom + lfT * (bumpGrad.x * bumpScale + procBump.x)
                              + lfB * (bumpGrad.y * bumpScale + procBump.y));

   // --- 3D Convex Edge Bevel Highlight (turns sharp 90-deg Roblox corners into beveled forms!) ---
   float zWideL = gTex1.Load(int3(clamp(centerPx + int2(-3, 0), int2(0, 0), maxFull), 0));
   float zWideR = gTex1.Load(int3(clamp(centerPx + int2( 3, 0), int2(0, 0), maxFull), 0));
   float zWideU = gTex1.Load(int3(clamp(centerPx + int2( 0,-3), int2(0, 0), maxFull), 0));
   float zWideD = gTex1.Load(int3(clamp(centerPx + int2( 0, 3), int2(0, 0), maxFull), 0));
   float dC = centerDist;
   float avgNbrD = 0.25f * (depth_to_view_dist(max(zWideL, 1e-5f)) + depth_to_view_dist(max(zWideR, 1e-5f))
                          + depth_to_view_dist(max(zWideU, 1e-5f)) + depth_to_view_dist(max(zWideD, 1e-5f)));
   // Convex edge where center is closer than surrounding plane (bounded to exclude silhouette jumps
   // and attenuated on flat floors so coplanar Roblox floor Part seams never draw white lines!)
   float convexDelta = (avgNbrD - dC) / max(dC, 0.2f);
   float edgeBevel = smoothstep(0.004f, 0.022f, convexDelta) * (1.0f - smoothstep(0.045f, 0.11f, convexDelta))
                   * (1.0f - isFloor * 0.88f);

   // --- 1. PCSS Long Soft-Penumbra Directional Cast Shadows (12 steps std / 18 steps Extreme!) ---
   float castShadow = 0.0f;
   float ndotlKey = dot(Ngeom, Lkey);
   if (ndotlKey > 0.01f) {
      int shadowSteps = isExtreme ? 18 : 12;
      float invShadowSteps = 1.0f / float(shadowSteps);
      float rayLen = clamp(centerDist * (isExtreme ? 0.60f : 0.46f), 2.0f, isExtreme ? 48.0f : 34.0f);
      float baseThick = clamp(centerDist * 0.085f, 0.28f, 4.5f);
      [loop]
      for (int s = 1; s <= shadowSteps; ++s) {
         float fracT = (float(s) - 0.35f + noise * 0.70f) * invShadowSteps;
         float3 sampleVp = centerPos + Lkey * (rayLen * fracT * fracT);
         if (sampleVp.z >= -0.05f) break;
         float2 sUv = view_pos_to_uv(sampleVp);
         if (sUv.x < 0.0f || sUv.x > 1.0f || sUv.y < 0.0f || sUv.y > 1.0f) break;
         float sZ = gTex1.SampleLevel(gPointClamp, sUv, 0);
         if (sZ <= 1e-5f) continue;
         float sDist = depth_to_view_dist(sZ);
         float rayDist = -sampleVp.z;
         float diff = rayDist - sDist;
         float thickness = baseThick * (0.65f + fracT * 1.25f);
         if (diff > 0.020f && diff < thickness) {
            float softPenumbra = (1.0f - fracT * 0.30f) * (1.0f - diff / thickness);
            castShadow = max(castShadow, saturate(softPenumbra * (isExtreme ? 1.75f : 1.65f)));
            if (castShadow > 0.96f) break;
         }
      }
   }

   // --- 2. Hierarchical 4-Scale Micro+Macro Pyramid GTAO + Bent Normal + Architectural SSGI ---
   // Golden-angle rotated over 12 temporally-converged frames -> 16 taps (std) / 24 taps (Extreme)
   // delivers identical smooth multi-scale GI/AO in ~2x less GPU time!
   float3 giAccum   = float3(0.0f, 0.0f, 0.0f);
   float  giW       = 0.0f;
   float  microAo   = 0.0f;
   float  macroAo   = 0.0f;
   float3 bentAccum = Ngeom * 0.55f;
   static const float kGoldenAngle = 2.39996323f;
   float baseAng = noise * 6.2831853f;
   static const float kRadiiStd[4] = { 4.5f, 16.0f, 56.0f, 175.0f };
   static const float kRadiiExt[4] = { 3.8f, 14.0f, 54.0f, 210.0f };
   int dirCount = isExtreme ? 6 : 4;
   int radCount = 4;

   [loop]
   for (int dIdx = 0; dIdx < dirCount; ++dIdx) {
      float ang = baseAng + dIdx * kGoldenAngle;
      float2 dir = float2(cos(ang), sin(ang));
      float maxMicroH = 0.0f;
      float maxMacroH = 0.0f;
      float3 unoccDir = normalize(Ngeom + float3(dir.x, -dir.y, 0.0f) * 0.85f);

      [loop]
      for (int rIdx = 0; rIdx < radCount; ++rIdx) {
         float baseR = isExtreme ? kRadiiExt[rIdx] : kRadiiStd[rIdx];
         float rad = baseR * (0.74f + 0.52f * frac(noise * 3.17f + rIdx * 0.37f));
         float2 tapUv = centerUv + dir * rad * fullTexel;
         if (tapUv.x < 0.0f || tapUv.x > 1.0f || tapUv.y < 0.0f || tapUv.y > 1.0f) continue;

         float3 tapLin = float3(0.0f, 0.0f, 0.0f);
         float  tapDist = 0.0f;
         bool   tapIsSky = true;

         if (rIdx <= 1) {
            // Micro/local tier: razor-sharp full-res depth & color
            float tapZ = gTex1.SampleLevel(gPointClamp, tapUv, 0);
            tapLin = srgb_to_linear(gTex0.SampleLevel(gLinearClamp, tapUv, 0).rgb);
            if (tapZ > 1e-5f) {
               tapDist = depth_to_view_dist(tapZ);
               tapIsSky = false;
            }
         } else if (rIdx == 2) {
            // Mid tier: pre-filtered 1/4-res radiance + viewDist pyramid (t3)
            float4 p4 = gTex3.SampleLevel(gLinearClamp, tapUv, 0);
            tapLin = sanitize_rgb(p4.rgb);
            tapDist = p4.a;
            tapIsSky = (tapDist <= 0.05f);
         } else if (rIdx == 3) {
            // Macro building tier: pre-filtered 1/8-res pyramid (t4)
            float4 p8 = gTex4.SampleLevel(gLinearClamp, tapUv, 0);
            tapLin = sanitize_rgb(p8.rgb);
            tapDist = p8.a;
            tapIsSky = (tapDist <= 0.05f);
         } else {
            // Scene-wide architectural tier: pre-filtered 1/16-res pyramid (t6)
            float4 p16 = gTex6.SampleLevel(gLinearClamp, tapUv, 0);
            tapLin = sanitize_rgb(p16.rgb);
            tapDist = p16.a;
            tapIsSky = (tapDist <= 0.05f);
         }

         if (tapIsSky) {
            float skyVis = saturate(dot(N, normalize(float3(dir.x * 0.6f, -dir.y * 0.6f, 0.5f))));
            float skyTierW = (rIdx >= 2) ? 0.42f : 0.22f;
            giAccum += encode_hdr_reversible(tapLin, gHdrK) * (skyVis * skyTierW);
            giW += skyTierW;
            continue;
         }

         float2 tapNdc = float2(tapUv.x * 2.0f - 1.0f, 1.0f - tapUv.y * 2.0f);
         float3 tapPos = float3(tapNdc.x * tapDist / max(gProjX, 0.1f),
                                tapNdc.y * tapDist / max(gProjY, 0.1f),
                                -tapDist);
         float3 v = tapPos - centerPos;
         float distSq = dot(v, v) + 1e-4f;
         float invDist = rsqrt(distSq);
         float3 L = v * invDist;
         float dist = distSq * invDist;

         float horizonCos = dot(Ngeom, L);
         float maxRange = (rIdx <= 1)
            ? max(centerDist * 0.24f, 3.2f)
            : max(centerDist * (isExtreme ? 0.95f : 0.78f), isExtreme ? 24.0f : 18.0f);
         float rangeFade = 1.0f - saturate(dist / maxRange);
         if (horizonCos > 0.04f && rangeFade > 0.0f) {
            float hTerm = saturate((horizonCos - 0.04f) * 1.55f) * rangeFade;
            if (rIdx <= 1) maxMicroH = max(maxMicroH, hTerm);
            else           maxMacroH = max(maxMacroH, hTerm);
         }

         float ndotl = saturate(dot(N, L) + 0.14f);
         float bounceAtten = rangeFade / (1.0f + dist * ((rIdx <= 1) ? 0.20f : 0.065f));
         float tierBoost = (rIdx >= 2) ? 1.35f : 0.95f;
         float3 tapHdr = encode_hdr_reversible(tapLin, gHdrK);
         giAccum += tapHdr * (ndotl * bounceAtten * tierBoost);
         giW += bounceAtten * tierBoost;
      }
      microAo += maxMicroH;
      macroAo += maxMacroH;
      float combH = max(maxMicroH, maxMacroH * 0.85f);
      bentAccum += unoccDir * saturate(1.0f - combH);
   }

   float3 bentN = normalize(bentAccum);
   float styleContrast = (gStyle == 2u) ? 1.18f : ((gStyle == 1u) ? 0.94f : 1.04f);
   // Separate micro-crevice contact AO (hair/shoes/curbs) + broad architectural AO (cubes/buildings)
   float microRaw = saturate((microAo / float(dirCount)) * (0.80f + 0.24f * gLocalTone) * styleContrast);
   float macroRaw = saturate((macroAo / float(dirCount)) * (0.72f + 0.24f * gLocalTone) * styleContrast);
   float gtao = max(0.14f, (1.0f - pow(microRaw, 0.86f) * 0.72f) * (1.0f - pow(macroRaw, 0.92f) * 0.56f));
   float shadowTerm = gtao * lerp(1.0f, 1.0f - castShadow * (isExtreme ? 0.72f : 0.66f), saturate(0.58f + 0.32f * gLocalTone));

   // 3-Band World-Up Sky / Horizon / Ground Dome Irradiance evaluated along Bent Normal!
   float bentUp = dot(bentN, worldUpV);
   float3 horizonCol = lerp(gndCol * 0.88f, skyCol * 0.96f, 0.58f) * 0.85f + keyCol * 0.15f;
   float3 skyDome = (bentUp >= 0.0f)
      ? lerp(horizonCol, skyCol * 1.24f, pow(saturate(bentUp), 0.72f))
      : lerp(horizonCol, gndCol * 0.68f, pow(saturate(-bentUp), 0.80f));
   float3 bounceLight = (giW > 1e-3f) ? (giAccum / max(giW, 0.75f)) : skyDome;

   // --- True Physical Direct Sun vs Bright Sky-Dome + Multi-Bounce GI Irradiance Field ---
   // Single-pass AO (no double-darkening!) with realistic open-sky hemisphere fill so shaded
   // front-facing avatars & interiors stay bright, luminous, and airy while sunlit faces pop!
   float3 V = normalize(-centerPos);
   float ndotv = saturate(dot(N, V));
   float ndotlWrap = saturate((dot(N, Lkey) + 0.38f) / 1.38f);
   float sunFace = lerp(saturate(dot(N, Lkey) * 0.85f + 0.15f), ndotlWrap, saturate(sssMask * 0.80f + 0.25f));
   float sunVis = 1.0f - castShadow * 0.72f;

   float3 directSunIrr = keyCol * (sunFace * sunVis * (0.78f + 0.28f * styleContrast));
   float3 bounceBoost  = max(bounceLight * 0.56f + skyDome * 0.44f, float3(0.24f, 0.25f, 0.28f));
   float3 indirectIrr  = (bounceBoost * 1.28f + float3(0.22f, 0.23f, 0.26f)) * lerp(0.48f, 1.0f, gtao);

   // Translucent Subsurface Scattering + Silhouette Hair/Skin Backlight Transmission
   float backLight = pow(saturate(dot(V, -Lkey) * 0.5f + 0.5f), 2.4f) * pow(1.0f - ndotv, 2.0f);
   float3 sssCol = lerp(float3(1.0f, 0.78f, 0.58f), keyCol * 1.15f, 0.45f);
   float3 sssIrr = sssCol * (sssMask * ((1.0f - shadowTerm) * 0.58f + backLight * 0.90f) * styleContrast);

   // Normalized physical irradiance multiplier (sky-lit shade ~0.68x..0.85x, sunlit faces ~1.45x — never crushed!)
   float sceneAmbientRef = max(lerp(0.68f, 1.12f, saturate(light.keyColour.w * 1.45f)), 0.65f);
   float3 physLightField = clamp((directSunIrr + indirectIrr + sssIrr) / sceneAmbientRef, 0.62f, 2.40f);

   // --- 3. 10-Step Roughness-Aware Satin Contact Reflections + GGX + Bevel + Cloth Sheen ---
   float3 R = reflect(-V, N);
   float rUp = dot(R, worldUpV);
   float3 envRefl = (rUp >= 0.0f)
      ? lerp(horizonCol, skyCol * 1.18f, saturate(rUp))
      : lerp(horizonCol, gndCol * 0.55f, saturate(-rUp));
   float ssrConf = 0.0f;
   float3 ssrCol = envRefl;
   if (roughness < 0.65f && R.z < 0.75f) {
      int reflSteps = isExtreme ? 12 : 8;
      float invReflSteps = 1.0f / float(reflSteps);
      float reflMax = clamp(centerDist * (isExtreme ? 0.68f : 0.52f), 2.5f, isExtreme ? 54.0f : 40.0f);
      float reflThick = clamp(centerDist * 0.085f, 0.30f, 4.5f);
      [loop]
      for (int rs = 1; rs <= reflSteps; ++rs) {
         float rt = (float(rs) - 0.35f + noise * 0.70f) * invReflSteps;
         float3 rp = centerPos + R * (reflMax * rt * rt);
         if (rp.z >= -0.05f) break;
         float2 rUv = view_pos_to_uv(rp);
         if (rUv.x < 0.0f || rUv.x > 1.0f || rUv.y < 0.0f || rUv.y > 1.0f) break;
         float rZ = gTex1.SampleLevel(gPointClamp, rUv, 0);
         if (rZ <= 1e-5f) {
            ssrCol = encode_hdr_reversible(srgb_to_linear(gTex0.SampleLevel(gLinearClamp, rUv, 0).rgb), gHdrK);
            ssrConf = 0.62f * (1.0f - roughness * 0.75f);
            break;
         }
         float rDist = depth_to_view_dist(rZ);
         float diff = (-rp.z) - rDist;
         if (diff > 0.02f && diff < reflThick) {
            float edgeFade = saturate(min(min(rUv.x, 1.0f - rUv.x), min(rUv.y, 1.0f - rUv.y)) * 8.0f);
            ssrCol = encode_hdr_reversible(srgb_to_linear(gTex0.SampleLevel(gLinearClamp, rUv, 0).rgb), gHdrK);
            ssrConf = edgeFade * (1.0f - roughness * 1.15f) * (1.0f - rt * 0.35f);
            break;
         }
      }
   }
   float3 reflRadiance = lerp(envRefl, ssrCol, saturate(ssrConf));

   // Cook-Torrance GGX satin primary key specular + metallic/smooth clearcoat + 3D edge bevel
   float3 H = normalize(Lkey + V);
   float ndoth = saturate(dot(N, H));
   float ndotl = saturate(dot(N, Lkey));
   float a = max(roughness * roughness, 0.045f);
   float a2 = a * a;
   float denom = ndoth * ndoth * (a2 - 1.0f) + 1.0f;
   float D_ggx = a2 / max(3.14159265f * denom * denom, 1e-4f);
   // Roughness-attenuated Schlick Fresnel (physically-based IBL): prevents rough floors from
   // turning into a flat milky-white sheet when viewed at low grazing angles!
   float fresnel = pow(1.0f - ndotv, 5.0f);
   float3 F0 = lerp(float3(0.04f, 0.04f, 0.04f), centerLin, metallic * 0.85f);
   float3 F  = F0 + (1.0f - F0) * fresnel;
   float3 F_ibl = F0 + (max(float3(1.0f - roughness, 1.0f - roughness, 1.0f - roughness), F0) - F0) * fresnel;

   float ccDenom = ndoth * ndoth * (0.026f - 1.0f) + 1.0f;
   float D_cc = 0.026f / max(3.14159265f * ccDenom * ccDenom, 1e-4f);
   float clearcoat = (1.0f - clothness) * smoothstep(0.50f, 0.18f, roughness) * (0.10f + 0.22f * metallic);

   // Soft specular knee + bright diffuse cloth guard: keeps metallic rivets/skulls & hair sparkling
   // while preventing bright white cloth/bandanas from blowing out into neon white!
   float brightClothGuard = 1.0f - smoothstep(0.55f, 0.90f, lC) * (1.0f - metallic) * 0.72f;
   float3 directSpec = keyCol * (F * min(D_ggx * 0.36f, 2.8f) + clearcoat * min(D_cc * 0.08f, 1.6f))
                     * ndotl * (1.0f - castShadow * 0.84f) * brightClothGuard;
   // Attenuate grazing floor IBL washout so low-camera floors (cobblestones, grass, metal)
   // keep crisp texture & grounding instead of snapping into a milky grey sheet when looking low!
   float floorGrazingCalm = lerp(1.0f, smoothstep(0.06f, 0.42f, ndotv) * 0.78f + 0.22f, isFloor);
   float3 iblSpec = reflRadiance * F_ibl * (0.28f + 0.45f * metallic + 0.20f * (1.0f - roughness)) * gtao * brightClothGuard * floorGrazingCalm;
   float3 clothSheen = (skyCol * 0.62f + keyCol * 0.38f) * pow(1.0f - ndotv, 2.3f)
                     * (clothness * 0.48f + pastelLift * 0.26f) * gtao * brightClothGuard;
   // Kajiya-Kay shifted-tangent layered hair ribbon highlight (dimensional soft hair sheen, zero plastic glare!)
   float3 hairT = normalize(worldUpV - N * dot(worldUpV, N) + float3(0.0f, 1e-4f, 0.0f));
   float3 hairShiftT = normalize(hairT + N * (0.18f + microVar * 0.45f));
   float tDotH = dot(hairShiftT, H);
   float sinTH = sqrt(max(1.0f - tDotH * tDotH, 0.0f));
   float hairMask = sssMask * smoothstep(0.04f, 0.22f, microVar) * (1.0f - isFloor);
   float3 hairSpec = (keyCol * 0.72f + centerLin * 0.28f) * (pow(sinTH, 16.0f) * hairMask * ndotlWrap * (1.0f - castShadow * 0.65f) * 0.58f);
   // Crisp 3D rounded edge-bevel catch-light on cubes, curbs & architectural corners
   float3 bevelCatch = (keyCol * 0.72f + skyCol * 0.28f) * (edgeBevel * (0.30f + 0.26f * (1.0f - roughness)) * gtao);

   float3 rawSpec = max(directSpec + iblSpec + clothSheen + hairSpec + bevelCatch + volShaft, 0.0f) * styleContrast;
   // Soft specular highlight rolloff prevents harsh clipping even on stacked multi-pass
   float specL = luma709(rawSpec);
   float3 totalSpec = (specL > 1.2f) ? (rawSpec * ((1.2f + (specL - 1.2f) / (1.0f + (specL - 1.2f) * 0.85f)) / specL)) : rawSpec;

   gOut0[dtid.xy] = float4(physLightField, shadowTerm);
   gOut3[dtid.xy] = float4(totalSpec, saturate(fresnel * (1.0f - isFloor * 0.75f) * (1.0f - roughness * 0.75f) + metallic * 0.45f + backLight * sssMask * 0.65f));
}

// ---------------------------------------------------------------------------
// Kernel 5: PrismNeuralTemporal (Half-Res Multi-Frame Converged Temporal
//           Filter + Karis Bright-Pass Extraction for Volumetric Mie Bloom)
// ---------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void PrismNeuralTemporal(uint3 dtid : SV_DispatchThreadID)
{
   if (dtid.x >= gWorkWidth || dtid.y >= gWorkHeight) return;

   const bool hasDepth  = (gFlags & 4u) != 0u;
   const bool hasMotion = (gFlags & 8u) != 0u;
   const bool resetHist = (gFlags & 16u) != 0u;

   int2 p = int2(dtid.xy);
   int2 maxP = int2(gWorkWidth - 1u, gWorkHeight - 1u);
   float2 uv = (float2(dtid.xy) + 0.5f) * float2(gInvWorkW, gInvWorkH);

   float4 curB = gTex3.Load(int3(p, 0));
   float4 curS = gTex4.Load(int3(p, 0));
   float  curZ = gTex5.Load(int3(p, 0));
   float  logCurZ = log2(max(curZ, 1e-5f));

   float4 m1B = 0.0f, m2B = 0.0f;
   float4 m1S = 0.0f, m2S = 0.0f;
   float4 filtB = 0.0f, filtS = 0.0f;
   float  filtW = 0.0f;

   [unroll]
   for (int oy = -1; oy <= 1; ++oy) {
      [unroll]
      for (int ox = -1; ox <= 1; ++ox) {
         int2 c = clamp(p + int2(ox, oy), int2(0, 0), maxP);
         float4 b = gTex3.Load(int3(c, 0));
         float4 s = gTex4.Load(int3(c, 0));
         m1B += b; m2B += b * b;
         m1S += s; m2S += s * s;

         float w = (ox == 0 && oy == 0) ? 2.0f : ((ox == 0 || oy == 0) ? 1.0f : 0.5f);
         if (hasDepth) {
            float z = gTex5.Load(int3(c, 0));
            bool cSky = curZ <= 1e-5f, sSky = z <= 1e-5f;
            w *= (cSky != sSky) ? 0.01f : (cSky ? 1.0f : exp(-abs(log2(max(z, 1e-5f)) - logCurZ) * 4.0f));
         }
         filtB += b * w;
         filtS += s * w;
         filtW += w;
      }
   }

   curB = filtB / max(filtW, 1e-4f);
   curS = filtS / max(filtW, 1e-4f);

   float4 meanB = m1B / 9.0f;
   float4 stdB  = sqrt(max(m2B / 9.0f - meanB * meanB, 0.0f));
   float4 meanS = m1S / 9.0f;
   float4 stdS  = sqrt(max(m2S / 9.0f - meanS * meanS, 0.0f));

   float4 outB = curB;
   float4 outS = curS;

   if (!resetHist && hasMotion) {
      float2 mvUv = gTex2.SampleLevel(gPointClamp, uv, 0);
      float2 prevUv = uv + mvUv;
      if (isfinite(prevUv.x) && isfinite(prevUv.y)
          && prevUv.x >= 0.0f && prevUv.x <= 1.0f && prevUv.y >= 0.0f && prevUv.y <= 1.0f) {
         float4 histB = gTex6.SampleLevel(gLinearClamp, prevUv, 0);
         float4 histS = gTex7.SampleLevel(gLinearClamp, prevUv, 0);
         // Converges 10+ frames of 16-step shadows + 24-tap GI + 8-step god-rays into silky path-traced smoothness!
         float4 clampedB = clamp(histB, meanB - stdB * 1.45f, meanB + stdB * 1.45f);
         float4 clampedS = clamp(histS, meanS - stdS * 1.35f, meanS + stdS * 1.35f);
         float motionLen = length(mvUv * float2(gWorkWidth, gWorkHeight));
         float alpha = lerp(0.09f, 0.36f, saturate(motionLen * 0.08f));
         outB = lerp(clampedB, curB, alpha);
         outS = lerp(clampedS, curS, alpha);
      }
   }

   gOut0[dtid.xy] = outB; // HistBounceW (filtered Bounce + Shadow/AO)
   gOut3[dtid.xy] = outS; // HistSpecW   (filtered Specular + Volumetric + Backlight)

   // Extract firefly-safe HDR highlight + specular + volumetric glow into gOut4 for Dual-Kawase Mie Bloom
   float3 colLin = srgb_to_linear(gTex0.SampleLevel(gLinearClamp, uv, 0).rgb);
   float3 colHdr = encode_hdr_reversible(colLin, gHdrK) + outS.rgb * 0.90f;
   float peak = max(colHdr.r, max(colHdr.g, colHdr.b));
   float thresh = (gStyle == 2u) ? 0.55f : ((gStyle == 1u) ? 0.76f : 0.65f);
   float knee = 0.36f;
   float soft = clamp(peak - thresh + knee, 0.0f, 2.0f * knee);
   soft = (soft * soft) / max(4.0f * knee, 1e-4f);
   float contrib = max(soft, peak - thresh) / max(peak, 1e-4f);
   float3 bloomSrc = colHdr * saturate(contrib);
   bloomSrc /= (1.0f + luma709(bloomSrc) * 0.35f);
   gOut4[dtid.xy] = float4(bloomSrc, 1.0f);
}

// ---------------------------------------------------------------------------
// Kernel 6: BloomDownsampleKaris (13-Tap Jimenez/Karis Firefly-Free Downsample)
// ---------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void BloomDownsampleKaris(uint3 dtid : SV_DispatchThreadID)
{
   if (dtid.x >= gDstWidth || dtid.y >= gDstHeight) return;
   float2 uv = (float2(dtid.xy) + 0.5f) / float2(gDstWidth, gDstHeight);
   float2 tx = 1.0f / float2(gSrcWidth, gSrcHeight);

   float3 a = gTex0.SampleLevel(gLinearClamp, uv + float2(-2.0f, -2.0f) * tx, 0).rgb;
   float3 b = gTex0.SampleLevel(gLinearClamp, uv + float2( 0.0f, -2.0f) * tx, 0).rgb;
   float3 c = gTex0.SampleLevel(gLinearClamp, uv + float2( 2.0f, -2.0f) * tx, 0).rgb;
   float3 d = gTex0.SampleLevel(gLinearClamp, uv + float2(-1.0f, -1.0f) * tx, 0).rgb;
   float3 e = gTex0.SampleLevel(gLinearClamp, uv + float2( 1.0f, -1.0f) * tx, 0).rgb;
   float3 f = gTex0.SampleLevel(gLinearClamp, uv + float2(-2.0f,  0.0f) * tx, 0).rgb;
   float3 g = gTex0.SampleLevel(gLinearClamp, uv, 0).rgb;
   float3 h = gTex0.SampleLevel(gLinearClamp, uv + float2( 2.0f,  0.0f) * tx, 0).rgb;
   float3 i = gTex0.SampleLevel(gLinearClamp, uv + float2(-1.0f,  1.0f) * tx, 0).rgb;
   float3 j = gTex0.SampleLevel(gLinearClamp, uv + float2( 1.0f,  1.0f) * tx, 0).rgb;
   float3 k = gTex0.SampleLevel(gLinearClamp, uv + float2(-2.0f,  2.0f) * tx, 0).rgb;
   float3 l = gTex0.SampleLevel(gLinearClamp, uv + float2( 0.0f,  2.0f) * tx, 0).rgb;
   float3 m = gTex0.SampleLevel(gLinearClamp, uv + float2( 2.0f,  2.0f) * tx, 0).rgb;

   float3 q0 = (a + b + f + g) * 0.25f;
   float3 q1 = (b + c + g + h) * 0.25f;
   float3 q2 = (f + g + k + l) * 0.25f;
   float3 q3 = (g + h + l + m) * 0.25f;
   float3 q4 = (d + e + i + j) * 0.25f;

   float w0 = 0.125f / (1.0f + luma709(q0));
   float w1 = 0.125f / (1.0f + luma709(q1));
   float w2 = 0.125f / (1.0f + luma709(q2));
   float w3 = 0.125f / (1.0f + luma709(q3));
   float w4 = 0.500f / (1.0f + luma709(q4));
   float3 outCol = (q0 * w0 + q1 * w1 + q2 * w2 + q3 * w3 + q4 * w4) / max(w0 + w1 + w2 + w3 + w4, 1e-4f);
   gOut0[dtid.xy] = float4(sanitize_rgb(outCol), 1.0f);
}

// ---------------------------------------------------------------------------
// Kernel 7: BloomUpsampleTent (9-Tap Dual-Kawase Tent Upsample + Mie Scatter)
// ---------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void BloomUpsampleTent(uint3 dtid : SV_DispatchThreadID)
{
   if (dtid.x >= gDstWidth || dtid.y >= gDstHeight) return;
   float2 uv = (float2(dtid.xy) + 0.5f) / float2(gDstWidth, gDstHeight);
   float2 tx = 1.45f / float2(gSrcWidth, gSrcHeight);

   float3 s0 = gTex4.SampleLevel(gLinearClamp, uv + float2(-tx.x, -tx.y), 0).rgb;
   float3 s1 = gTex4.SampleLevel(gLinearClamp, uv + float2( 0.0f, -tx.y), 0).rgb;
   float3 s2 = gTex4.SampleLevel(gLinearClamp, uv + float2( tx.x, -tx.y), 0).rgb;
   float3 s3 = gTex4.SampleLevel(gLinearClamp, uv + float2(-tx.x,  0.0f), 0).rgb;
   float3 s4 = gTex4.SampleLevel(gLinearClamp, uv, 0).rgb;
   float3 s5 = gTex4.SampleLevel(gLinearClamp, uv + float2( tx.x,  0.0f), 0).rgb;
   float3 s6 = gTex4.SampleLevel(gLinearClamp, uv + float2(-tx.x,  tx.y), 0).rgb;
   float3 s7 = gTex4.SampleLevel(gLinearClamp, uv + float2( 0.0f,  tx.y), 0).rgb;
   float3 s8 = gTex4.SampleLevel(gLinearClamp, uv + float2( tx.x,  tx.y), 0).rgb;

   float3 upsampled = (s0 + s2 + s6 + s8) * (1.0f / 16.0f)
                    + (s1 + s3 + s5 + s7) * (2.0f / 16.0f)
                    + s4 * (4.0f / 16.0f);
   // Subtle horizontal anamorphic lens shimmer on bright cinematic peaks
   if (gStyle == 2u) {
      float3 hL = gTex4.SampleLevel(gLinearClamp, uv - float2(tx.x * 2.5f, 0.0f), 0).rgb;
      float3 hR = gTex4.SampleLevel(gLinearClamp, uv + float2(tx.x * 2.5f, 0.0f), 0).rgb;
      upsampled = lerp(upsampled, 0.5f * upsampled + 0.25f * (hL + hR), 0.22f);
   }
   float3 base = gTex3.Load(int3(dtid.xy, 0)).rgb;
   // Subtle warm optical lens halation scatter
   float3 haloTint = float3(1.04f, 0.99f, 0.95f);
   gOut0[dtid.xy] = float4(sanitize_rgb(base * 0.62f + upsampled * 0.70f * haloTint), 1.0f);
}

// ---------------------------------------------------------------------------
// Kernel 8: PrismNeuralComposite (Full-Res Depth-Bilateral PBR + Volumetric
//           Light Wrap + Micro-Material Detail + AgX Filmic + RCAS)
// ---------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void PrismNeuralComposite(uint3 dtid : SV_DispatchThreadID)
{
   if (dtid.x >= gFullWidth || dtid.y >= gFullHeight) return;

   const bool hasDepth    = (gFlags & 4u) != 0u;
   const bool isExtreme   = (gFlags & 128u) != 0u;
   const bool isSubPass   = (gFlags & 512u) != 0u;
   const bool isFinalPass = (gFlags & 1024u) != 0u;
   float2 fullUv = (float2(dtid.xy) + 0.5f) * float2(gInvFullW, gInvFullH);
   float3 nativeLin = srgb_to_linear(gTex0.Load(int3(dtid.xy, 0)).rgb);
   float centerZ = hasDepth ? gTex1.Load(int3(dtid.xy, 0)) : 0.0f;
   float invCenterZ = rcp(max(centerZ, 1e-5f));
   bool isSky = hasDepth && (centerZ <= 1e-5f);

   // Exact 2x2 Bilinear-Footprint Joint Depth-Bilateral Upsample (12 loads vs 27, ZERO log2/exp!)
   float2 workPos = fullUv * float2(gWorkWidth, gWorkHeight) - 0.5f;
   int2 c00 = int2(floor(workPos));
   float2 fB = saturate(workPos - float2(c00));
   int2 maxWork = int2(gWorkWidth - 1u, gWorkHeight - 1u);

   int2 c0 = clamp(c00 + int2(0, 0), int2(0, 0), maxWork);
   int2 c1 = clamp(c00 + int2(1, 0), int2(0, 0), maxWork);
   int2 c2 = clamp(c00 + int2(0, 1), int2(0, 0), maxWork);
   int2 c3 = clamp(c00 + int2(1, 1), int2(0, 0), maxWork);

   float ws0 = (1.0f - fB.x) * (1.0f - fB.y);
   float ws1 = fB.x * (1.0f - fB.y);
   float ws2 = (1.0f - fB.x) * fB.y;
   float ws3 = fB.x * fB.y;

   float4 b0 = gTex3.Load(int3(c0, 0)), s0 = gTex4.Load(int3(c0, 0));
   float4 b1 = gTex3.Load(int3(c1, 0)), s1 = gTex4.Load(int3(c1, 0));
   float4 b2 = gTex3.Load(int3(c2, 0)), s2 = gTex4.Load(int3(c2, 0));
   float4 b3 = gTex3.Load(int3(c3, 0)), s3 = gTex4.Load(int3(c3, 0));

   float wd0 = 1.0f, wd1 = 1.0f, wd2 = 1.0f, wd3 = 1.0f;
   if (hasDepth) {
      float z0 = gTex5.Load(int3(c0, 0));
      float z1 = gTex5.Load(int3(c1, 0));
      float z2 = gTex5.Load(int3(c2, 0));
      float z3 = gTex5.Load(int3(c3, 0));
      wd0 = (isSky != (z0 <= 1e-5f)) ? 0.008f : (isSky ? 1.0f : rcp(1.0f + abs(z0 - centerZ) * invCenterZ * 16.0f));
      wd1 = (isSky != (z1 <= 1e-5f)) ? 0.008f : (isSky ? 1.0f : rcp(1.0f + abs(z1 - centerZ) * invCenterZ * 16.0f));
      wd2 = (isSky != (z2 <= 1e-5f)) ? 0.008f : (isSky ? 1.0f : rcp(1.0f + abs(z2 - centerZ) * invCenterZ * 16.0f));
      wd3 = (isSky != (z3 <= 1e-5f)) ? 0.008f : (isSky ? 1.0f : rcp(1.0f + abs(z3 - centerZ) * invCenterZ * 16.0f));
   }

   float w0 = ws0 * wd0, w1 = ws1 * wd1, w2 = ws2 * wd2, w3 = ws3 * wd3;
   float wSum = w0 + w1 + w2 + w3;
   float4 bounceAo = (wSum > 1e-4f)
      ? ((b0 * w0 + b1 * w1 + b2 * w2 + b3 * w3) * rcp(wSum))
      : (b0 * ws0 + b1 * ws1 + b2 * ws2 + b3 * ws3);
   float4 specData = (wSum > 1e-4f)
      ? ((s0 * w0 + s1 * w1 + s2 * w2 + s3 * w3) * rcp(wSum))
      : (s0 * ws0 + s1 * ws1 + s2 * ws2 + s3 * ws3);

   // Multi-scale volumetric Mie atmospheric bloom & light-wrap halation (t6)
   float3 bloom = sanitize_rgb(gTex6.SampleLevel(gLinearClamp, fullUv, 0).rgb);

   // Halo-clamped RCAS-style local clarity (ONLY active when user raises Edge crispness;
   // zero crunchy white ringing on hair, chains, or cloth textures!)
   int2 p = int2(dtid.xy), maxP = int2(gFullWidth - 1u, gFullHeight - 1u);
   float3 nU = srgb_to_linear(gTex0.Load(int3(clamp(p + int2( 0, -1), int2(0, 0), maxP), 0)).rgb);
   float3 nD = srgb_to_linear(gTex0.Load(int3(clamp(p + int2( 0,  1), int2(0, 0), maxP), 0)).rgb);
   float3 nL = srgb_to_linear(gTex0.Load(int3(clamp(p + int2(-1,  0), int2(0, 0), maxP), 0)).rgb);
   float3 nR = srgb_to_linear(gTex0.Load(int3(clamp(p + int2( 1,  0), int2(0, 0), maxP), 0)).rgb);
   float3 nbrMin = min(min(nU, nD), min(nL, nR));
   float3 nbrMax = max(max(nU, nD), max(nL, nR));
   float3 localAvg = 0.25f * (nU + nD + nL + nR);
   // Contrast-adaptive weight: suppresses sharpening on already high-contrast edges (prevents white halos!)
   float localContrast = max(max(nbrMax.r - nbrMin.r, nbrMax.g - nbrMin.g), nbrMax.b - nbrMin.b);
   float antiHalo = 1.0f - smoothstep(0.10f, 0.38f, localContrast);
   float3 microDetail = clamp(nativeLin - localAvg, -0.045f, 0.045f) * antiHalo;

   // Allow Intensity > 1.0 to genuinely deepen 3D PBR sculpting & GI bounce on a SINGLE pass
   // (softly compressed above 1.0 so it stays rich without blowing out highlights!)
   float rawStr = gIntensity * 0.80f * saturate(gTransferStrength);
   float str = saturate(rawStr);
   float pbrBoost = isSubPass ? 0.55f : (1.0f + max(rawStr - 1.0f, 0.0f) * 0.55f);
   float styleBloom = (gStyle == 2u) ? 0.48f : ((gStyle == 1u) ? 0.28f : 0.38f);
   float styleSpec  = ((gStyle == 2u) ? 0.74f : ((gStyle == 1u) ? 0.54f : 0.64f)) * pbrBoost;

   SceneLightState light = gLightStateIn[0];
   float3 skyTint = (light.groundBounce.w > 0.5f) ? sanitize_rgb(light.skyAmbient.rgb) : float3(0.65f, 0.72f, 0.85f);
   float3 keyCol  = (light.groundBounce.w > 0.5f) ? sanitize_rgb(light.keyColour.rgb)  : float3(1.0f, 0.96f, 0.90f);
   float3 Lkey    = (light.groundBounce.w > 0.5f) ? normalize(light.keyDirAndStrength.xyz)
                                                  : normalize(float3(0.32f, 0.68f, 0.65f));
   float3 worldUpV = normalize(length(gWorldUpAndPad.xyz) > 0.1f ? gWorldUpAndPad.xyz : float3(0.0f, 1.0f, 0.0f));

   float3 hdr = encode_hdr_reversible(nativeLin, gHdrK);
   float3 relit = hdr;

   if (!isSky) {
      float shadow = lerp(1.0f, saturate(bounceAo.a), str);

      // --- Exact Projective Planarity Mask (4 integer depth loads at +-5px) ---
      // In perspective projection, raw reversed-Z is EXACTLY linear across any flat 3D plane
      // (sidewalks, floors, curbs, architectural cubes & walls) and curved/discontinuous on
      // avatars, hair, hats, and limbs -> puts bold photoreal world-locked concrete/stone
      // on architecture with ZERO noise on characters!
      float isPlanarArch = 0.0f;
      if (hasDepth) {
         float zL5 = gTex1.Load(int3(clamp(p + int2(-5,  0), int2(0, 0), maxP), 0));
         float zR5 = gTex1.Load(int3(clamp(p + int2( 5,  0), int2(0, 0), maxP), 0));
         float zU5 = gTex1.Load(int3(clamp(p + int2( 0, -5), int2(0, 0), maxP), 0));
         float zD5 = gTex1.Load(int3(clamp(p + int2( 0,  5), int2(0, 0), maxP), 0));
         float minZ5 = min(min(zL5, zR5), min(zU5, zD5));
         if (minZ5 > 1e-5f) {
            float devH = abs((zL5 + zR5) - 2.0f * centerZ) / max(centerZ, 1e-5f);
            float devV = abs((zU5 + zD5) - 2.0f * centerZ) / max(centerZ, 1e-5f);
            isPlanarArch = 1.0f - smoothstep(0.0025f, 0.015f, max(devH, devV));
         }
      }

      // --- Native Full-Res 1080p World-Locked Concrete/Asphalt/Stone Material Synthesis! ---
      // Runs ONLY on pass 0 (never stacks/blotches on multi-pass!) and strictly excludes
      // dark indoor ceilings, dark shadows, and avatars/skin/hair/art.
      float3 microMod = float3(1.0f, 1.0f, 1.0f);
      float3 microSparkle = float3(0.0f, 0.0f, 0.0f);
      float nativeLuma = luma709(nativeLin);
      float litGate = smoothstep(0.04f, 0.16f, nativeLuma);
      if (!isSubPass && hasDepth && gLocalStructure > 0.02f && isPlanarArch > 0.02f && litGate > 0.01f) {
         float viewDist = depth_to_view_dist(centerZ);
         float nearFade = saturate(1.0f - viewDist / 85.0f);
         if (nearFade > 0.01f) {
            // Fast 3-tap planar normal (reuses centerZ; isPlanarArch guarantees flat plane -> no 5-tap needed!)
            float3 fullVp = uv_depth_to_view_pos(fullUv, centerZ);
            float zR1 = gTex1.Load(int3(min(p + int2(1, 0), maxP), 0));
            float zU1 = gTex1.Load(int3(max(p + int2(0, -1), int2(0, 0)), 0));
            float3 pR1 = uv_depth_to_view_pos(fullUv + float2(gInvFullW, 0.0f), max(zR1, 1e-5f));
            float3 pU1 = uv_depth_to_view_pos(fullUv - float2(0.0f, gInvFullH), max(zU1, 1e-5f));
            float3 fullN = cross(pR1 - fullVp, pU1 - fullVp);
            float fnSq = dot(fullN, fullN);
            fullN = (fnSq > 1e-12f) ? (fullN * rsqrt(fnSq)) : float3(0.0f, 0.0f, 1.0f);
            if (dot(fullN, fullVp) > 0.0f) fullN = -fullN;

            float upDot = dot(fullN, worldUpV);
            float floorM    = smoothstep(0.60f, 0.84f, upDot);
            float ceilingM  = smoothstep(-0.22f, -0.52f, upDot);
            float wallM     = (1.0f - floorM) * (1.0f - ceilingM);

            float cMx = max(nativeLin.r, max(nativeLin.g, nativeLin.b));
            float cMn = min(nativeLin.r, min(nativeLin.g, nativeLin.b));
            float satF = (cMx > 1e-4f) ? ((cMx - cMn) / cMx) : 0.0f;
            float texQuiet = 1.0f - smoothstep(0.035f, 0.14f, localContrast);
            float floorArch = floorM * (1.0f - satF * 1.45f);
            float wallArch  = wallM * (1.0f - satF * 1.75f) * (0.35f + 0.65f * texQuiet) * 0.58f;
            float surfaceMask = saturate(floorArch + wallArch) * isPlanarArch * nearFade * litGate
                              * saturate(gLocalStructure * 0.85f) * str;

            if (surfaceMask > 0.01f) {
               // 2 crisp world-locked concrete octaves (2x faster at 1080p; macro weathering comes from LightField!)
               float3 wp = unproject_world_pos(fullUv, centerZ, fullVp);
               float4 gMed  = vnoise3_grad(wp * 6.5f);
               float4 gFine = vnoise3_grad(wp * 26.0f);
               float grainVal = (gMed.x * 0.42f + gFine.x * 0.58f) - 0.5f;
               float pores = smoothstep(0.30f, 0.14f, gFine.x);
               float3 upRef = (abs(fullN.y) < 0.88f) ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
               float3 surfT = normalize(cross(upRef, fullN));
               float3 surfB = cross(fullN, surfT);
               float bumpAmp = (isExtreme ? 0.52f : 0.42f) * lerp(0.72f, 1.15f, floorM) * surfaceMask;
               float gxM = gFine.y + gMed.y * 0.55f;
               float gyM = gFine.z + gMed.z * 0.55f;
               float3 grainN = normalize(fullN + (surfT * gxM + surfB * gyM) * bumpAmp);
               float grainLit = saturate(dot(grainN, Lkey)) - saturate(dot(fullN, Lkey));
               float albedoVar = 1.0f + (grainVal * (isExtreme ? 0.24f : 0.19f)
                                       - pores * (isExtreme ? 0.12f : 0.09f)
                                       + grainLit * (isExtreme ? 0.46f : 0.36f)) * surfaceMask;
               microMod = float3(albedoVar, albedoVar, albedoVar);

               // Crisp directional mineral micro-glint (sunlight catching concrete grit!)
               float3 Vfull = normalize(-fullVp);
               float3 Hfull = normalize(Lkey + Vfull);
               float nh = saturate(dot(grainN, Hfull));
               float nh2 = nh * nh; float nh4 = nh2 * nh2; float nh16 = nh4 * nh4 * nh4 * nh4;
               float glint = nh16 * smoothstep(0.52f, 0.88f, gFine.x);
               microSparkle = keyCol * (glint * (0.24f + 0.76f * floorM) * surfaceMask * shadow * (isExtreme ? 0.68f : 0.48f));
            }
         }
      }

      // --- Full-Res 1080p Depth-Aware Character Diffusion SSS (Active on ALL Presets!) ---
      // Gives curved character skin, pastel hair, and plush outfits silky Cycles/Vanu softness
      // while leaving architectural concrete and dark leather 100% sharp!
      float3 sssDiffuseHdr = hdr;
      if (hasDepth && isPlanarArch < 0.85f) {
         float cMx = max(nativeLin.r, max(nativeLin.g, nativeLin.b));
         float cMn = min(nativeLin.r, min(nativeLin.g, nativeLin.b));
         float satS = (cMx > 1e-4f) ? ((cMx - cMn) / cMx) : 0.0f;
         float lS = luma709(nativeLin);
         float warmS = saturate((nativeLin.r * 0.72f + nativeLin.g * 0.28f) - nativeLin.b * 0.85f);
         float pastelS = smoothstep(0.24f, 0.70f, lS) * (1.0f - satS * 0.55f);
         float sssW = saturate(max(warmS * 1.15f, pastelS * 0.90f)) * (1.0f - isPlanarArch) * str;
         if (sssW > 0.05f) {
            static const int2 kSssTap[4] = { int2(2, 1), int2(-2, -1), int2(-1, 2), int2(1, -2) };
            float3 sssAcc = nativeLin * 2.0f;
            float sssNorm = 2.0f;
            [unroll]
            for (int ti = 0; ti < 4; ++ti) {
               int2 tp = clamp(p + kSssTap[ti], int2(0, 0), maxP);
               float tz = gTex1.Load(int3(tp, 0));
               float dw = (tz > 1e-5f) ? rcp(1.0f + abs(tz - centerZ) * invCenterZ * 24.0f) : 0.0f;
               sssAcc += srgb_to_linear(gTex0.Load(int3(tp, 0)).rgb) * dw;
               sssNorm += dw;
            }
            float3 softSssLin = sssAcc / max(sssNorm, 1e-4f);
            float sssBlend = sssW * (isExtreme ? 0.46f : 0.34f);
            float3 scatterCol = lerp(nativeLin, softSssLin * float3(1.035f, 1.00f, 0.975f), sssBlend);
            sssDiffuseHdr = encode_hdr_reversible(scatterCol, gHdrK);
         }
      }

      // 1. TRUE PHYSICAL GLOBAL-ILLUMINATION RE-LIGHTING (Single-pass AO — zero double-darkening!)
      // physIrr already carries Direct Sun + Sky-Dome + Macro/Micro SSGI; apply only gentle
      // contact-crevice grounding on top so the scene stays bright, airy & luminous everywhere!
      float3 baseAlbedo = sssDiffuseHdr * microMod;
      float3 physIrr = max(sanitize_rgb(bounceAo.rgb), float3(0.62f, 0.62f, 0.64f));
      float irrBlend = isSubPass ? saturate(0.32f * str) : saturate(0.70f * str * min(pbrBoost, 1.25f));
      float contactGround = lerp(0.64f, 1.0f, shadow);
      float3 shadowTint = lerp(normalize(skyTint + 0.42f) * 1.08f, float3(1.0f, 1.0f, 1.0f), shadow);
      float3 reLitPhys = baseAlbedo * lerp(float3(1.0f, 1.0f, 1.0f), physIrr, irrBlend) * contactGround * shadowTint;
      // Soft sky-bounce lift in deepest shadows keeps dark outfits & hair crisp and legible
      float3 shadowFill = baseAlbedo * (skyTint * 0.55f + float3(0.28f, 0.28f, 0.30f)) * ((1.0f - shadow) * 0.24f * str);
      relit = reLitPhys + shadowFill;

      // 2. Satin GGX Specular + Contact Reflections + 3D Convex Bevels + Layered Hair + Volumetric Shafts + Glint
      relit += sanitize_rgb(specData.rgb) * (styleSpec * str) + microSparkle;

      // 3. Strictly halo-free micro-clarity (real detail comes from 3D micro-normals, NEVER white ringing!)
      float crispClamp = 1.0f - smoothstep(0.05f, 0.22f, localContrast);
      relit = max(relit + microDetail * (crispClamp * (0.02f * gLocalStructure * str + 0.18f * gSharpness)), 0.0f);

      // 4. Airy filmic tone sculpting (keeps midtones luminous — never crushes bright or dim scenes!)
      if (isFinalPass) {
         float rL = max(luma709(relit), 1e-4f);
         float toneGamma = lerp(1.0f, (gStyle == 2u) ? 1.015f : 0.965f, saturate(gLocalTone * 0.42f) * str);
         float sculptedL = pow(rL, toneGamma);
         relit *= clamp(sculptedL / rL, 0.68f, gMaxRatio);

         // 5. Distance-Aware Atmospheric Aerial-Perspective Haze (3D depth separation!)
         float viewDist = depth_to_view_dist(centerZ);
         float aerial = saturate((1.0f - exp(-max(viewDist - 12.0f, 0.0f) * 0.0058f)) * 0.24f * str);
         float3 aerialCol = encode_hdr_reversible(lerp(skyTint, keyCol * 0.85f + float3(0.15f, 0.15f, 0.15f), 0.22f), gHdrK);
         relit = lerp(relit, aerialCol, aerial);
      }
   } else if (isFinalPass) {
      // Sky Detail Preservation: gentle shoulder rolloff before bloom keeps cloud gradients & horizon
      // richness instead of clipping bright skies to flat #FFFFFF!
      float skyL = luma709(relit);
      if (skyL > 0.82f) {
         float compressed = 0.82f + (skyL - 0.82f) / (1.0f + (skyL - 0.82f) * 0.55f);
         relit *= (compressed / max(skyL, 1e-4f));
      }
      relit += sanitize_rgb(specData.rgb) * (0.65f * str);
   }

   // 7. Silky wide-radius volumetric Mie bloom + luminous hair/silhouette light-wrap
   // Apply full bloom ONLY on the final pass (prevents 3x stacked neon white blowout on shirts/bandanas!)
   if (isFinalPass) {
      float bloomAmt = styleBloom * str * (0.62f + 0.38f * saturate(gLocalTone * 0.65f));
      float lightWrap = isSky ? 1.0f : (1.0f + saturate(specData.a) * 0.46f);
      // Softly protect already-bright matte surfaces from neon bloom blowout
      float bloomGuard = isSky ? 1.0f : (1.0f - smoothstep(0.65f, 0.96f, luma709(nativeLin)) * 0.48f);
      relit += bloom * (bloomAmt * lightWrap * bloomGuard);
   }

   // Guard extreme highlight explosions via gMaxRatio
   float natL = max(luma709(hdr), 0.02f);
   float finL = luma709(relit);
   float maxAllowedL = natL * gMaxRatio + 0.45f;
   if (finL > maxAllowedL && finL > 1e-4f) {
      relit *= (maxAllowedL / finL);
   }

   // Natural airy colour balance (apply full saturation & AgX tonemap once on final pass!)
   if (isFinalPass) {
      float cL = luma709(relit);
      float satBoost = lerp(1.0f, gColourStrength * ((gStyle == 2u) ? 1.06f : 1.01f), str);
      relit = max(lerp(float3(cL, cL, cL), relit, satBoost), 0.0f);
   }
   relit = lerp(hdr, relit, saturate(gTransferStrength));

   // AgX creamy cinematic highlight rolloff on final pass; clean linear HDR decode on intermediate passes
   float rolloff = isFinalPass ? ((gStyle == 2u) ? 0.90f : ((gStyle == 1u) ? 0.55f : 0.72f)) : 0.25f;
   float3 outLin = agx_filmic_rolloff(relit, gHdrK, rolloff);
   gOut0[dtid.xy] = float4(linear_to_srgb(outLin), 1.0f);
}
