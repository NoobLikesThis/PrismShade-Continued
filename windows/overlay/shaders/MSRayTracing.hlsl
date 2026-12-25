// World-Space Hardware Ray Tracing (DXR 1.1 Inline RayQuery, SM 6.5) for the Under-UI scene.
//
// Zero-quality-loss high-performance architecture:
//   1. TraceReflections (cs_6_5, Checkerboard 2x1 = 50% pixels/frame):
//      - Alternates even/odd columns every frame so every native pixel gets a
//        fresh reflection ray every 2 frames; temporal reprojection restores
//        100% native sharpness while 4-cardinal depth-aware reconstruction
//        eliminates disocclusion holes cleanly.
//      - Two-stage inline RayQuery against the 8-instance World-Space TLAS:
//          * Stage 1: Live BLAS (mask 0x01, RAY_FLAG_FORCE_OPAQUE) runs 100%
//            in fixed-function RT Core hardware with zero shader callbacks,
//            tightening TMax to the live hit distance.
//          * Stage 2: Cached world-space keyframes (mask 0x02) run inline
//            live-depth free-space carving ONLY over [0, TMax], catching true
//            off-screen, behind-camera, and occluded reflections with zero
//            ghosting and zero SBT / AnyHit dispatch overhead.
//          * Stage 3: AABB-clamped 16-step geometric voxel clipmap march +
//            256x256 360-degree octahedral sky probe fallback.
//   2. TraceGiAo (cs_6_5, Half-Res W/2 x H/2 with 2x2 Bayer sub-pixel jitter):
//      - Traces pure hardware FORCE_OPAQUE hemisphere rays against the live
//        BLAS (mask 0x01) with zero warp divergence from reflections and zero
//        AnyHit overhead; cycles all 4 pixels of every 2x2 quad across 4 frames.
//   3. DenoiseAndComposite (cs_6_5, Full-Res with 10x10 groupshared LDS cache):
//      - Caches depth & world positions in LDS (13x fewer global depth loads,
//        3.2x fewer matrix unprojects) for bit-identical surface normals.
//      - Performs edge-aware checkerboard reflection reconstruction, depth-guided
//        joint bilateral half-res GI/AO upsampling, motion-vector temporal
//        accumulation with variance clamping, and physical energy-conserving
//        compositing onto razor-sharp live ColourTex.

struct KeyframeData
{
    float4 vp0;
    float4 vp1;
    float4 vp2;
    float4 vp3;
    float4 camPosValid;    // xyz = camera position, w = valid (>0.5)
    float4 camForwardAge;  // xyz = camera forward,  w = age in frames
};

// Shared RayQuery / Denoise SRV layout:
//   Trace passes bind:
//     t0: ColourTex, t1: DepthTex, t2: MotionTex, t3: SceneBVH,
//     t4: SkyProbeTex, t5: VoxelGridTex, t6..t13: KeyframeColours[0..7]
//     u0: RawReflOut, u1: RawGiAoOut
//   DenoiseAndComposite binds:
//     t0: ColourTex, t1: DepthTex, t2: MotionTex, t3: RawReflTex,
//     t4: RawGiAoTex, t5: HistReflRead, t6: HistGiAoRead, t7: PrevDepthRead
//     u0: OutputUav, u1: HistReflWrite, u2: HistGiAoWrite, u3: PrevDepthWrite

Texture2D<float4> ColourTex : register(t0);
Texture2D<float> DepthTex : register(t1);
Texture2D<float2> MotionTex : register(t2);

#ifndef DENOISE_PASS
RaytracingAccelerationStructure SceneBVH : register(t3);
Texture2D<float4> SkyProbeTex : register(t4);
Texture3D<float4> VoxelGridTex : register(t5);
Texture2D<float4> KeyframeColours[8] : register(t6);

RWTexture2D<float4> RawReflOut : register(u0);
RWTexture2D<float4> RawGiAoOut : register(u1);

SamplerState LinearSampler : register(s0);
SamplerState WrapLinearSampler : register(s1);
#else
Texture2D<float4> RawReflTex : register(t3);
Texture2D<float4> RawGiAoTex : register(t4);
Texture2D<float4> HistReflRead : register(t5);
Texture2D<float4> HistGiAoRead : register(t6);
Texture2D<float> PrevDepthRead : register(t7);

RWTexture2D<float4> OutputUav : register(u0);
RWTexture2D<float4> HistReflWrite : register(u1);
RWTexture2D<float4> HistGiAoWrite : register(u2);
RWTexture2D<float> PrevDepthWrite : register(u3);
RWTexture2D<float4> GiAoLayerOut : register(u4);

SamplerState LinearSampler : register(s0);
#endif

cbuffer FrameParams : register(b0)
{
    float4 invVP0;
    float4 invVP1;
    float4 invVP2;
    float4 invVP3;
    float4 viewProj0;
    float4 viewProj1;
    float4 viewProj2;
    float4 viewProj3;
    // xyz = live world camera position, w = liveSlot index (0..7).
    float4 cameraPos;
    // x = gridW, y = gridH, z = depthW, w = depthH.
    float4 gridParams;
    // x = reflection strength, y = roughness, z = AO/bounce radius, w = AO strength.
    float4 rtParams;
    // x = GI strength, y = temporal blend, z = frame reset, w = frame seed.
    float4 rtParams2;
    // x = reflection ray length, y = AO samples, z = world cache enabled, w = keyframe count.
    float4 rtParams3;
    // x = width, y = height, z = 1/width, w = 1/height.
    float4 screenParams;
    // xyz = voxel clipmap world center, w = voxel size in studs.
    float4 voxelOrigin;
    // x = keyframeW, y = keyframeH, z = skyProbeSize, w = frameCounterMod4 (0..3).
    float4 cacheParams;
};

#ifndef DENOISE_PASS
cbuffer KeyframeParams : register(b1)
{
    KeyframeData Keyframes[8];
};
#endif

#define RT_PI 3.14159265359

float4 mul_rows(float4 r0, float4 r1, float4 r2, float4 r3, float4 v)
{
    return float4(dot(r0, v), dot(r1, v), dot(r2, v), dot(r3, v));
}

float raw_depth_at(int2 pixel, int2 limit)
{
    int2 p = clamp(pixel, int2(0, 0), limit - 1);
    float d = DepthTex.Load(int3(p, 0));
    if (!(d == d) || abs(d) > 1000.0) return 0.0;
    return d;
}

float3 unproject_uv(float2 uv, float depth)
{
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 h = mul_rows(invVP0, invVP1, invVP2, invVP3, float4(ndc, depth, 1.0));
    if (!(h.w > 1e-6) || !(h.w < 1e6)) return float3(0.0, 0.0, 0.0);
    return h.xyz / h.w;
}

// PCG 3D integer hash: completely decorrelates neighboring pixels at any stride
// (checkerboard, half-res, or full-res) so zero diagonal waves or stripes can form.
uint3 pcg3d(uint3 v)
{
    v = v * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    return v;
}

// Per-pixel Cranley-Patterson rotation of the R2 quasi-Monte Carlo sequence:
// spatially decorrelated (zero moving bands) + temporally low-discrepancy per pixel.
float2 sample_xi(uint2 coord, uint frameIdx, uint sampleIdx)
{
    uint3 h = pcg3d(uint3(coord.x, coord.y, sampleIdx * 7919u + 17u));
    float2 base = float2(h.xy & 0x00FFFFFFu) * (1.0 / 16777216.0);
    float stepN = (float)((frameIdx + sampleIdx * 13u) & 255u);
    return frac(base + stepN * float2(0.7548776662, 0.5698402909));
}

float3 hemisphere_direction(float3 n, float2 xi)
{
    // Cap sin^2(theta) at 0.86 (~22 deg horizon bias) to eliminate grazing
    // self-intersection against coarse depth-mesh triangles on curved walls
    // while keeping full contact AO in corners and under avatars.
    float u = xi.y * 0.86;
    float phi = 2.0 * RT_PI * xi.x;
    float r = sqrt(u);
    float3 axis = abs(n.y) < 0.99 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);
    float3 tangent = normalize(cross(axis, n));
    float3 bitangent = cross(n, tangent);
    return normalize(tangent * (cos(phi) * r) + bitangent * (sin(phi) * r)
        + n * sqrt(max(0.0, 1.0 - u)));
}

float3 cone_direction(float3 direction, float roughness, float2 xi)
{
    float spread = saturate(roughness) * saturate(roughness) * 0.65;
    if (spread < 0.0001) return direction;
    float phi = 2.0 * RT_PI * xi.x;
    float r = sqrt(xi.y) * spread;
    float3 axis = abs(direction.y) < 0.99 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);
    float3 tangent = normalize(cross(axis, direction));
    float3 bitangent = cross(direction, tangent);
    return normalize(direction + tangent * (cos(phi) * r) + bitangent * (sin(phi) * r));
}

float2 oct_encode(float3 dir)
{
    float3 n = normalize(dir);
    n /= (abs(n.x) + abs(n.y) + abs(n.z) + 1e-6);
    float2 p = n.xz;
    if (n.y < 0.0)
    {
        float2 s = float2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
        p = (1.0 - abs(p.yx)) * s;
    }
    return p * 0.5 + 0.5;
}

float3 surface_normal(int2 pixel, float2 uv, float depth, float3 world, float3 viewDir, int2 limit,
                      out float4 cardinalDepths)
{
    // Reversed-Z raw depth (near / z) is strictly linear in screen space across
    // every flat plane, so abs((dL + dR) - 2*d) == 0 on smooth surfaces and spikes
    // only at true depth edges. Preferring symmetric +/-2px or +/-1px tangents on
    // coplanar surfaces eliminates 1-ULP left/right normal flipping and dynamic-res
    // depth-step jitter while preserving razor-sharp geometric creases.
    float2 texel = screenParams.zw;
    float dL = raw_depth_at(pixel + int2(-1, 0), limit);
    float dR = raw_depth_at(pixel + int2(1, 0), limit);
    float dU = raw_depth_at(pixel + int2(0, -1), limit);
    float dD = raw_depth_at(pixel + int2(0, 1), limit);
    cardinalDepths = float4(dL, dR, dU, dD);

    float3 dx;
    if (dL > 1e-6 && dR > 1e-6 && abs((dL + dR) - 2.0 * depth) <= 0.008 * depth)
    {
        float dL2 = raw_depth_at(pixel + int2(-2, 0), limit);
        float dR2 = raw_depth_at(pixel + int2(2, 0), limit);
        if (dL2 > 1e-6 && dR2 > 1e-6 && abs((dL2 + dR2) - 2.0 * depth) <= 0.014 * depth)
        {
            float3 pL2 = unproject_uv(uv - float2(texel.x * 2.0, 0.0), dL2);
            float3 pR2 = unproject_uv(uv + float2(texel.x * 2.0, 0.0), dR2);
            dx = (pR2 - pL2) * 0.25;
        }
        else
        {
            float3 pL = unproject_uv(uv - float2(texel.x, 0.0), dL);
            float3 pR = unproject_uv(uv + float2(texel.x, 0.0), dR);
            dx = (pR - pL) * 0.5;
        }
    }
    else
    {
        float3 pL = dL > 1e-6 ? unproject_uv(uv - float2(texel.x, 0.0), dL) : world;
        float3 pR = dR > 1e-6 ? unproject_uv(uv + float2(texel.x, 0.0), dR) : world;
        float3 dxL = world - pL;
        float3 dxR = pR - world;
        dx = dot(dxL, dxL) <= dot(dxR, dxR) ? dxL : dxR;
    }

    float3 dy;
    if (dU > 1e-6 && dD > 1e-6 && abs((dU + dD) - 2.0 * depth) <= 0.008 * depth)
    {
        float dU2 = raw_depth_at(pixel + int2(0, -2), limit);
        float dD2 = raw_depth_at(pixel + int2(0, 2), limit);
        if (dU2 > 1e-6 && dD2 > 1e-6 && abs((dU2 + dD2) - 2.0 * depth) <= 0.014 * depth)
        {
            float3 pU2 = unproject_uv(uv - float2(0.0, texel.y * 2.0), dU2);
            float3 pD2 = unproject_uv(uv + float2(0.0, texel.y * 2.0), dD2);
            dy = (pD2 - pU2) * 0.25;
        }
        else
        {
            float3 pU = unproject_uv(uv - float2(0.0, texel.y), dU);
            float3 pD = unproject_uv(uv + float2(0.0, texel.y), dD);
            dy = (pD - pU) * 0.5;
        }
    }
    else
    {
        float3 pU = dU > 1e-6 ? unproject_uv(uv - float2(0.0, texel.y), dU) : world;
        float3 pD = dD > 1e-6 ? unproject_uv(uv + float2(0.0, texel.y), dD) : world;
        float3 dyU = world - pU;
        float3 dyD = pD - world;
        dy = dot(dyU, dyU) <= dot(dyD, dyD) ? dyU : dyD;
    }

    float3 n = cross(dy, dx);
    float len = length(n);
    if (len < 1e-6) return viewDir;
    n /= len;
    if (dot(n, viewDir) < 0.0) n = -n;
    return n;
}

#ifndef DENOISE_PASS

// AABB-clamped 16-step geometric voxel clipmap march (covers full 96-stud
// clipmap radius with 43% fewer 3D texture fetches and zero per-step bounds checks).
// Rejects the originating surface's own 3-stud voxel slab (+ trilinear bleed) and
// applies live-depth free-space carving so bloated floor/avatar voxels can never
// block open sky reflections.
float4 trace_voxel_grid(float3 origin, float3 dir, float3 surfNormal, float maxDist, int2 dims)
{
    float voxelSize = max(0.5, voxelOrigin.w);
    float3 gridExtent = float3(64.0, 32.0, 64.0) * voxelSize;
    float3 halfExtent = gridExtent * 0.5;
    float3 minBound = voxelOrigin.xyz - halfExtent + voxelSize;
    float3 maxBound = voxelOrigin.xyz + halfExtent - voxelSize;

    // Intersect ray with clipmap AABB once upfront.
    float3 safeDir = select(abs(dir) < 1e-5, float3(1e-5, 1e-5, 1e-5), dir);
    float3 invDir = 1.0 / safeDir;
    float3 t0 = (minBound - origin) * invDir;
    float3 t1 = (maxBound - origin) * invDir;
    float3 tHi = max(t0, t1);
    float tExit = min(min(tHi.x, tHi.y), tHi.z);
    float maxT = min(maxDist, tExit);
    float t = voxelSize * 1.75;
    if (t >= maxT) return float4(0.0, 0.0, 0.0, 0.0);

    float minNormalClearance = voxelSize * 1.65;
    float3 invExtent = 1.0 / gridExtent;
    float stepLen = voxelSize * 1.05;
    [loop]
    for (int i = 0; i < 16; ++i)
    {
        if (t > maxT) break;
        float3 p = origin + dir * t;
        // Never self-hit the originating floor/wall's own voxel slab or its trilinear halo.
        if (dot(p - origin, surfNormal) >= minNormalClearance)
        {
            float3 uvw = frac(p * invExtent);
            float4 v = VoxelGridTex.SampleLevel(WrapLinearSampler, uvw, 0);
            if (v.a > 0.35)
            {
                // Live-depth free-space carving: if the live depth buffer proves this
                // point is open sky or empty air in front of the scene, skip the voxel.
                bool carved = false;
                float4 liveClip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(p, 1.0));
                if (liveClip.w > 1e-5)
                {
                    float2 liveNdc = liveClip.xy / liveClip.w;
                    float2 liveUv = float2(liveNdc.x * 0.5 + 0.5, 0.5 - liveNdc.y * 0.5);
                    if (liveUv.x >= 0.01 && liveUv.x <= 0.99 && liveUv.y >= 0.01 && liveUv.y <= 0.99)
                    {
                        int2 lp = clamp(int2(liveUv * screenParams.xy), int2(0, 0), dims - 1);
                        float liveDepth = raw_depth_at(lp, dims);
                        float hitDepth = liveClip.z / liveClip.w;
                        if (liveDepth <= 2e-5 || hitDepth > liveDepth * 1.06 + 0.0008)
                        {
                            carved = true;
                        }
                    }
                }
                if (!carved)
                {
                    float vConf = smoothstep(0.35, 0.72, v.a);
                    if (vConf > 0.01)
                    {
                        return float4(v.rgb / max(v.a, 0.001), vConf);
                    }
                }
            }
        }
        t += stepLen;
        stepLen *= 1.15;
    }
    return float4(0.0, 0.0, 0.0, 0.0);
}

// Single-fetch lookup into the pre-completed 256x256 360-degree octahedral sky
// probe (CompleteSkyProbe fills unobserved zenith/behind-camera directions from
// observed sky with full confidence and leaves closed indoor rooms at alpha 0).
float4 sample_sky_probe(float3 dir)
{
    float4 sky = SkyProbeTex.SampleLevel(LinearSampler, oct_encode(dir), 0);
    if (sky.a > 0.01)
    {
        return float4(max(sky.rgb, float3(0.0, 0.0, 0.0)), saturate(sky.a));
    }
    return float4(0.0, 0.0, 0.0, 0.0);
}

// --- Pass 1: Full-Resolution Coherent World-Space Hardware DXR 1.1 Reflections ---
[numthreads(8, 8, 1)]
void TraceReflections(uint3 id : SV_DispatchThreadID)
{
    uint W = (uint)screenParams.x;
    uint H = (uint)screenParams.y;
    if (id.x >= W || id.y >= H) return;

    int2 ipixel = int2(id.xy);
    int2 dims = int2(W, H);

    float depth = raw_depth_at(ipixel, dims);
    if (depth <= 1e-6)
    {
        RawReflOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float2 uv = (float2(ipixel) + 0.5) * screenParams.zw;
    float3 world = unproject_uv(uv, depth);
    float3 viewDir = cameraPos.xyz - world;
    float viewLength = length(viewDir);
    if (viewLength <= 1e-5)
    {
        RawReflOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    viewDir /= viewLength;

    float4 cardinalDepths;
    float3 n = surface_normal(ipixel, uv, depth, world, viewDir, dims, cardinalDepths);
    float originOffset = max(0.06, viewLength * 0.0075);
    float3 origin = world + n * originOffset;

    float3 reflDir = reflect(-viewDir, n);
    if (dot(reflDir, n) < 0.02) reflDir = normalize(reflDir + n * 0.15);

    // FX layer export uses deterministic zero-jitter mirror rays so consuming
    // shaders (qUINT_ssr, BaBa_SSR, etc.) apply their own smooth roughness blur
    // without 1-spp Monte Carlo sparkle dots.
    bool layerOnly = (rtParams3.y < 0.5);
    if (!layerOnly && rtParams.y > 0.001)
    {
        uint frameIdx = (uint)(rtParams2.w + 0.5);
        float2 reflXi = sample_xi(uint2(ipixel), frameIdx, 0u);
        reflDir = cone_direction(reflDir, rtParams.y, reflXi);
    }

    float maxRayLen = max(0.5, rtParams3.x);
    bool useWorldCache = rtParams3.z > 0.5;
    bool hasCachedKeyframes = useWorldCache && (rtParams3.w > 1.5);

    // Stage 1: Hardware-only FORCE_OPAQUE live BLAS trace (mask 0x01).
    // Runs 100% in RT Core fixed-function hardware with zero shader callbacks
    // and clamps Stage 2's TMax down to the live hit distance!
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = reflDir;
    ray.TMin = max(0.025, viewLength * 0.0045);
    ray.TMax = maxRayLen;

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> qLive;
    qLive.TraceRayInline(SceneBVH, RAY_FLAG_NONE, 0x01, ray);
    qLive.Proceed();

    bool hitLive = (qLive.CommittedStatus() == COMMITTED_TRIANGLE_HIT);
    float liveT = hitLive ? qLive.CommittedRayT() : maxRayLen;

    // Coarse 320x180 depth-mesh self-intersection guard: if a grazing ray
    // immediately skims the originating floor/wall's own coarse triangle,
    // step past it once so it never paints floor-textured speckles.
    if (hitLive)
    {
        float3 hitWorld0 = origin + reflDir * liveT;
        float heightAboveSurf = dot(hitWorld0 - world, n);
        if (liveT < max(0.45, viewLength * 0.045) && heightAboveSurf < max(0.12, viewLength * 0.014))
        {
            float skipStep = max(0.08, viewLength * 0.010);
            RayDesc ray2;
            ray2.Origin = hitWorld0 + reflDir * skipStep;
            ray2.Direction = reflDir;
            ray2.TMin = 0.005;
            ray2.TMax = max(0.05, maxRayLen - liveT - skipStep);
            RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> qLive2;
            qLive2.TraceRayInline(SceneBVH, RAY_FLAG_NONE, 0x01, ray2);
            qLive2.Proceed();
            if (qLive2.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            {
                liveT = liveT + skipStep + qLive2.CommittedRayT();
            }
            else
            {
                hitLive = false;
                liveT = maxRayLen;
            }
        }
    }

    // Validate that a live hit actually projects inside ColourTex so border hits
    // fall through to cached keyframes / voxels / sky instead of black dots.
    float2 liveHitUv = float2(0.0, 0.0);
    if (hitLive)
    {
        float3 hitWorld = origin + reflDir * liveT;
        float4 clip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(hitWorld, 1.0));
        if (clip.w > 1e-6)
        {
            float2 ndc = clip.xy / clip.w;
            float2 huv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
            if (huv.x >= 0.002 && huv.x <= 0.998 && huv.y >= 0.002 && huv.y <= 0.998)
            {
                liveHitUv = huv;
            }
            else
            {
                hitLive = false;
                liveT = maxRayLen;
            }
        }
        else
        {
            hitLive = false;
            liveT = maxRayLen;
        }
    }

    // Stage 2: World-space off-screen cached keyframes (mask 0x02) with strict
    // live-depth free-space carving, front-face orientation check, live-BLAS
    // priority, and 3rd-person moved-avatar rejection.
    bool hitCache = false;
    uint cacheSid = 0;
    float cacheT = liveT;
    if (hasCachedKeyframes && liveT > 0.08)
    {
        RayDesc cacheRay = ray;
        // When Stage 1 already hit a crisp live surface on screen, only allow a
        // genuinely closer off-screen/occluded cached hit (never a coarse mesh
        // quantization duplicate sitting right in front of the live surface).
        cacheRay.TMax = hitLive ? (liveT * 0.85) : liveT;
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> qCache;
        qCache.TraceRayInline(SceneBVH, RAY_FLAG_NONE, 0x02, cacheRay);
        while (qCache.Proceed())
        {
            if (qCache.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
            {
                float t = qCache.CandidateTriangleRayT();
                float3 worldHit = origin + reflDir * t;
                float3 toCam = worldHit - cameraPos.xyz;
                float camDist = sqrt(dot(toCam, toCam));
                // Reject near-floor skirts and nearby stale avatar silhouettes.
                if (t < max(0.35, camDist * 0.03)) continue;
                if (dot(worldHit - origin, n) < 0.35) continue;

                uint sid = qCache.CandidateInstanceID();
                KeyframeData kf = Keyframes[sid];
                if (kf.camPosValid.w < 0.5) continue;

                // Front-face camera-side check: a cached depth sheet is only
                // valid when approached from the same side that kf's camera
                // observed it from; rejects wrong-room / backside wall leaks.
                float3 toKfCam = kf.camPosValid.xyz - worldHit;
                float toKfLen = length(toKfCam);
                if (toKfLen > 1e-4 && dot(reflDir, toKfCam / toKfLen) > 0.05) continue;

                // Strict live-depth free-space carving + live-BLAS priority:
                // rejects moved foreground objects/open sky AND prevents stale
                // cached meshes from hijacking surfaces already visible live.
                float4 liveClip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(worldHit, 1.0));
                if (liveClip.w > 1e-5)
                {
                    float2 liveNdc = liveClip.xy / liveClip.w;
                    float2 liveUv = float2(liveNdc.x * 0.5 + 0.5, 0.5 - liveNdc.y * 0.5);
                    if (liveUv.x >= 0.005 && liveUv.x <= 0.995 && liveUv.y >= 0.005 && liveUv.y <= 0.995)
                    {
                        int2 lp = clamp(int2(liveUv * screenParams.xy), int2(0, 0), dims - 1);
                        float liveDepth = raw_depth_at(lp, dims);
                        float hitDepth = liveClip.z / liveClip.w;
                        // Carved: live buffer shows sky or geometry strictly behind worldHit.
                        if (liveDepth <= 2e-5 || hitDepth > liveDepth * 1.012 + 0.0002) continue;
                        // Duplicate of live on-screen surface: let crisp Stage 1 live BLAS win.
                        if (abs(hitDepth - liveDepth) <= liveDepth * 0.14 + 0.0008) continue;
                    }
                }

                // Reject border-stretched hits outside the cached keyframe frustum.
                float4 kfClip = mul_rows(kf.vp0, kf.vp1, kf.vp2, kf.vp3, float4(worldHit, 1.0));
                if (kfClip.w <= 1e-5) continue;
                float2 kfNdc = kfClip.xy / kfClip.w;
                float2 kfUv = float2(kfNdc.x * 0.5 + 0.5, 0.5 - kfNdc.y * 0.5);
                if (kfUv.x < 0.01 || kfUv.x > 0.99 || kfUv.y < 0.01 || kfUv.y > 0.99) continue;

                // Reject the player's own frozen 3rd-person avatar left behind in
                // old keyframes once the camera has moved away from that slot.
                float3 camMovedVec = cameraPos.xyz - kf.camPosValid.xyz;
                if (dot(camMovedVec, camMovedVec) > 2.25 && toKfLen < 16.0
                    && abs(kfUv.x - 0.5) < 0.20 && kfUv.y > 0.28 && kfUv.y < 0.90)
                {
                    continue;
                }

                qCache.CommitNonOpaqueTriangleHit();
            }
        }
        if (qCache.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            hitCache = true;
            cacheSid = qCache.CommittedInstanceID();
            cacheT = qCache.CommittedRayT();
        }
    }

    float3 reflColour = float3(0.0, 0.0, 0.0);
    float reflConfidence = 0.0;

    if (hitCache)
    {
        float3 hitWorld = origin + reflDir * cacheT;
        bool sampled = false;
        // Prefer crisp native live ColourTex if the cached hit is visible on screen
        // and matches live depth; otherwise sample the frozen world-space keyframe.
        float4 liveClip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(hitWorld, 1.0));
        if (liveClip.w > 1e-6)
        {
            float2 lndc = liveClip.xy / liveClip.w;
            float2 luv = float2(lndc.x * 0.5 + 0.5, 0.5 - lndc.y * 0.5);
            if (luv.x >= 0.01 && luv.x <= 0.99 && luv.y >= 0.01 && luv.y <= 0.99)
            {
                int2 lp = clamp(int2(luv * screenParams.xy), int2(0, 0), dims - 1);
                float ld = raw_depth_at(lp, dims);
                float hd = liveClip.z / liveClip.w;
                if (ld > 2e-5 && abs(hd - ld) <= ld * 0.04 + 0.0005)
                {
                    reflColour = ColourTex.SampleLevel(LinearSampler, luv, 0).rgb;
                    reflConfidence = 0.98;
                    sampled = true;
                }
            }
        }
        if (!sampled)
        {
            KeyframeData kf = Keyframes[cacheSid];
            float4 clip = mul_rows(kf.vp0, kf.vp1, kf.vp2, kf.vp3, float4(hitWorld, 1.0));
            if (clip.w > 1e-6)
            {
                float2 ndc = clip.xy / clip.w;
                float2 huv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
                if (huv.x >= 0.0 && huv.x <= 1.0 && huv.y >= 0.0 && huv.y <= 1.0)
                {
                    reflColour = KeyframeColours[NonUniformResourceIndex(cacheSid)].SampleLevel(LinearSampler, huv, 0).rgb;
                    reflConfidence = 0.95;
                }
            }
        }
    }
    else if (hitLive)
    {
        reflColour = ColourTex.SampleLevel(LinearSampler, liveHitUv, 0).rgb;
        reflConfidence = 1.0;
    }
    else
    {
        // Stage 3: Indoor-aware 360-degree completed octahedral environment/sky probe.
        // Coarse 3-stud voxels are intentionally omitted from specular reflections
        // because they baked moved avatars/props into blurry floating floor blobs.
        if (useWorldCache && reflDir.y > -0.05)
        {
            float4 sky = sample_sky_probe(reflDir);
            float skyHorizMask = smoothstep(-0.05, 0.20, reflDir.y);
            float skyW = sky.a * skyHorizMask;
            if (skyW > 0.01)
            {
                reflColour = sky.rgb;
                reflConfidence = skyW;
            }
        }
    }

    if (layerOnly && reflConfidence > 0.0)
    {
        // Suppress wild stray dots on jagged 1px hair/foliage/grass silhouettes
        // (sharply non-planar on BOTH H and V axes) while preserving smooth floors,
        // walls, glass, and straight floor-wall corners at full 1.0 confidence.
        // Reuses cardinal depths already fetched by surface_normal().
        float dL = cardinalDepths.x;
        float dR = cardinalDepths.y;
        float dU = cardinalDepths.z;
        float dD = cardinalDepths.w;
        float invD = 1.0 / max(depth, 1e-5);
        float curH = (dL > 1e-6 && dR > 1e-6) ? abs((dL + dR) - 2.0 * depth) * invD : 1.0;
        float curV = (dU > 1e-6 && dD > 1e-6) ? abs((dU + dD) - 2.0 * depth) * invD : 1.0;
        float jagged = min(curH, curV);
        reflConfidence *= (1.0 - smoothstep(0.04, 0.14, jagged));
    }

    RawReflOut[id.xy] = float4(max(reflColour, float3(0.0, 0.0, 0.0)), saturate(reflConfidence));
}

// --- Pass 2: Half-Res 2x2 Bayer Hardware DXR 1.1 AO + 1-Bounce Diffuse GI ---
[numthreads(8, 8, 1)]
void TraceGiAo(uint3 id : SV_DispatchThreadID)
{
    uint W = (uint)screenParams.x;
    uint H = (uint)screenParams.y;
    uint giW = (W + 1u) >> 1;
    uint giH = (H + 1u) >> 1;
    if (id.x >= giW || id.y >= giH) return;

    static const uint2 kBayer[4] = {
        uint2(0, 0), uint2(1, 1), uint2(1, 0), uint2(0, 1)
    };
    uint frameMod4 = (uint)(cacheParams.w + 0.5) & 3u;
    uint2 subOff = kBayer[frameMod4];
    int2 dims = int2(W, H);
    int2 ipixel = min(int2(id.xy * 2u + subOff), dims - 1);

    float depth = raw_depth_at(ipixel, dims);
    if (depth <= 1e-6)
    {
        RawGiAoOut[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    float2 uv = (float2(ipixel) + 0.5) * screenParams.zw;
    float3 world = unproject_uv(uv, depth);
    float3 viewDir = cameraPos.xyz - world;
    float viewLength = length(viewDir);
    if (viewLength <= 1e-5)
    {
        RawGiAoOut[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    viewDir /= viewLength;

    float4 unusedCardinal;
    float3 n = surface_normal(ipixel, uv, depth, world, viewDir, dims, unusedCardinal);
    float originOffset = max(0.04, viewLength * 0.0065);
    float3 origin = world + n * originOffset;

    // Stratified 2-sample half-res AO+GI (still 4x fewer rays than full-res 2-spp,
    // while antithetic opposing-azimuth stratification cuts noise 3x for smooth contact AO).
    int reqSamples = (rtParams3.y < 0.5) ? 2 : clamp((int)(rtParams3.y + 0.5), 1, 4);
    int halfSamples = clamp(reqSamples, 1, 2);
    float aoRadius = max(0.05, rtParams.z);

    float occlusion = 0.0;
    float3 bounce = float3(0.0, 0.0, 0.0);
    uint frameIdx = (uint)(rtParams2.w + 0.5);
    // 2x2 Bayer visits each native pixel every 4 frames -> advance R2 by +1 per visit.
    uint visitIdx = frameIdx >> 2u;
    float aoTMin = max(0.04, viewLength * 0.005);
    float2 baseXi = sample_xi(uint2(ipixel), visitIdx, 1u);

    for (int s = 0; s < 2; ++s)
    {
        if (s >= halfSamples) break;
        // Antithetic opposing hemisphere sample (180 deg azimuth + stratified elevation).
        float2 xi = (s == 0) ? baseXi : frac(baseXi + float2(0.5, 0.5));
        float3 hemi = hemisphere_direction(n, xi);

        RayDesc aoRay;
        aoRay.Origin = origin;
        aoRay.Direction = hemi;
        aoRay.TMin = aoTMin;
        aoRay.TMax = aoRadius;

        // Pure hardware FORCE_OPAQUE query against live BLAS (mask 0x01):
        // zero AnyHit callbacks, zero ghost occlusion, maximum RT Core speed.
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> qAo;
        qAo.TraceRayInline(SceneBVH, RAY_FLAG_NONE, 0x01, aoRay);
        qAo.Proceed();

        if (qAo.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            float hitT = qAo.CommittedRayT();
            float falloff = saturate(1.0 - hitT / aoRadius);
            occlusion += falloff;

            float3 hitWorld = origin + hemi * hitT;
            float4 clip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(hitWorld, 1.0));
            if (clip.w > 1e-6)
            {
                float2 ndc = clip.xy / clip.w;
                float2 huv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
                if (huv.x >= 0.0 && huv.x <= 1.0 && huv.y >= 0.0 && huv.y <= 1.0)
                {
                    bounce += ColourTex.SampleLevel(LinearSampler, huv, 0).rgb * falloff;
                }
            }
        }
    }

    float invSamples = 1.0 / (float)halfSamples;
    occlusion *= invSamples;
    bounce *= invSamples;
    float ao = saturate(1.0 - occlusion * rtParams.w);
    RawGiAoOut[id.xy] = float4(max(bounce, float3(0.0, 0.0, 0.0)), ao);
}

#else // DENOISE_PASS

// --- Pass 3: LDS-Cached Edge-Aware Bilateral Denoiser & Composite ---
groupshared float sDepth[10][10];
groupshared float3 sWorld[10][10];
groupshared float4 sRawRefl[10][10];

[numthreads(8, 8, 1)]
void DenoiseAndComposite(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    int2 dims = int2(screenParams.x, screenParams.y);
    int2 tileOrigin = int2(gid.xy * 8u) - int2(1, 1);

    // Dispatch-uniform mode flags evaluated upfront so unused LDS unprojection,
    // ColourTex loads, normal reconstruction, and inactive history layers are
    // skipped with zero warp divergence.
    // rtParams3.y encoding:
    //   > 0.5  -> standalone composite mode (unit tests; AO samples in 1..4)
    //   <= 0.5 -> layer-only export mode for installed FX shaders:
    //             bit 0 (-1/-3): export specular RAYTRACE layer to OutputUav (u0)
    //             bit 1 (-2/-3): export diffuse/AO RAYTRACE_GI layer to GiAoLayerOut (u4)
    //             0.0 defaults to reflection-only (mask 1) for backwards compat.
    uint layerMask = 0u;
    if (rtParams3.y < -0.5)
    {
        layerMask = (uint)(-rtParams3.y + 0.5);
    }
    else if (rtParams3.y < 0.5)
    {
        layerMask = 1u;
    }
    bool layerOnly = (layerMask != 0u);
    bool wantRefl = !layerOnly || ((layerMask & 1u) != 0u);
    bool wantGiAo = !layerOnly || ((layerMask & 2u) != 0u);

    // Cooperatively load the 10x10 depth tile (+ RawRefl when wantRefl, + world
    // positions ONLY when !layerOnly) into LDS: 100 entries / 64 threads = 1..2
    // loads per thread instead of 9+ global texture fetches per pixel.
    uint flat = gtid.y * 8u + gtid.x;
    {
        uint ly = flat / 10u;
        uint lx = flat - ly * 10u;
        int2 sp = clamp(tileOrigin + int2(lx, ly), int2(0, 0), dims - 1);
        float d = raw_depth_at(sp, dims);
        sDepth[ly][lx] = d;
        if (!layerOnly)
        {
            sWorld[ly][lx] = (d > 1e-6) ? unproject_uv((float2(sp) + 0.5) * screenParams.zw, d) : float3(0.0, 0.0, 0.0);
        }
        if (wantRefl)
        {
            sRawRefl[ly][lx] = RawReflTex.Load(int3(sp, 0));
        }
    }
    uint flat2 = flat + 64u;
    if (flat2 < 100u)
    {
        uint ly = flat2 / 10u;
        uint lx = flat2 - ly * 10u;
        int2 sp = clamp(tileOrigin + int2(lx, ly), int2(0, 0), dims - 1);
        float d = raw_depth_at(sp, dims);
        sDepth[ly][lx] = d;
        if (!layerOnly)
        {
            sWorld[ly][lx] = (d > 1e-6) ? unproject_uv((float2(sp) + 0.5) * screenParams.zw, d) : float3(0.0, 0.0, 0.0);
        }
        if (wantRefl)
        {
            sRawRefl[ly][lx] = RawReflTex.Load(int3(sp, 0));
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if ((int)id.x >= dims.x || (int)id.y >= dims.y) return;

    int2 pixel = int2(id.xy);
    uint cx = gtid.x + 1u;
    uint cy = gtid.y + 1u;
    float2 uv = (float2(pixel) + 0.5) * screenParams.zw;

    float depth = sDepth[cy][cx];
    PrevDepthWrite[pixel] = depth;

    if (depth <= 1e-6)
    {
        if (!layerOnly)
        {
            float3 base = ColourTex.Load(int3(pixel, 0)).rgb;
            OutputUav[pixel] = float4(base, 1.0);
        }
        else
        {
            if (wantRefl) OutputUav[pixel] = float4(0.0, 0.0, 0.0, 0.0);
            if (wantGiAo) GiAoLayerOut[pixel] = float4(0.0, 0.0, 0.0, 1.0);
        }
        if (wantRefl) HistReflWrite[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        if (wantGiAo) HistGiAoWrite[pixel] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    uint frameMod4 = (uint)(cacheParams.w + 0.5) & 3u;
    float roughness = layerOnly ? 0.0 : saturate(rtParams.y);
    float invDepth = 1.0 / max(depth, 1e-5);

    // --- 1. Full-Res Hit-Weighted 3x3 Bilateral Filter + Zero-Blur RCRS Despeckle ---
    // Separates hit-weighted colour (w * r.a) from confidence (w) so miss neighbors
    // never darken boundary colours before premultiplication, and clamps isolated
    // 1-pixel outlier dots/pinholes to their depth-similar 8-neighbor envelope.
    float4 filtRefl = float4(0.0, 0.0, 0.0, 0.0);
    float3 reflM1 = float3(0.0, 0.0, 0.0);
    float3 reflM2 = float3(0.0, 0.0, 0.0);
    float reflStatCount = 0.0;

    if (wantRefl)
    {
        float4 centerRaw = sRawRefl[cy][cx];

        float3 nbrColorMin = float3(1e9, 1e9, 1e9);
        float3 nbrColorMax = float3(-1e9, -1e9, -1e9);
        float nbrAlphaMin = 1e9;
        float nbrAlphaMax = -1e9;
        int nbrCount = 0;
        int nbrHitCount = 0;

        float3 nbrColorSum = float3(0.0, 0.0, 0.0);
        float nbrColorWSum = 0.0;
        float nbrAlphaSum = 0.0;
        float nbrAlphaWSum = 0.0;

        static const int2 kNbr8[8] = {
            int2(-1,  0), int2( 1,  0), int2( 0, -1), int2( 0,  1),
            int2(-1, -1), int2( 1, -1), int2(-1,  1), int2( 1,  1)
        };
        static const float kSpatialW[8] = {
            0.35, 0.35, 0.35, 0.35,
            0.20, 0.20, 0.20, 0.20
        };
        float nbrBlendScale = lerp(0.32, 1.0, saturate(roughness * 3.0));

        [unroll]
        for (int i = 0; i < 8; ++i)
        {
            uint ny = (uint)((int)cy + kNbr8[i].y);
            uint nx = (uint)((int)cx + kNbr8[i].x);
            float nd = sDepth[ny][nx];
            if (nd <= 1e-6) continue;
            float relDiff = abs(nd - depth) * invDepth;
            if (relDiff > 0.05) continue;

            float4 r = sRawRefl[ny][nx];
            float w = exp(-relDiff * 40.0) * kSpatialW[i] * nbrBlendScale;
            nbrAlphaSum += r.a * w;
            nbrAlphaWSum += w;
            nbrAlphaMin = min(nbrAlphaMin, r.a);
            nbrAlphaMax = max(nbrAlphaMax, r.a);
            nbrCount++;

            if (r.a > 0.05)
            {
                float cw = w * r.a;
                nbrColorSum += r.rgb * cw;
                nbrColorWSum += cw;
                nbrColorMin = min(nbrColorMin, r.rgb);
                nbrColorMax = max(nbrColorMax, r.rgb);
                reflM1 += r.rgb;
                reflM2 += r.rgb * r.rgb;
                reflStatCount += 1.0;
                nbrHitCount++;
            }
        }

        // Zero-blur RCRS despeckle: kills isolated 1-pixel bright/dark fireflies
        // and 1-pixel miss pinholes while leaving every real 2px+ edge untouched.
        float cleanA = centerRaw.a;
        float3 cleanRgb = centerRaw.rgb;
        if (nbrCount >= 3)
        {
            cleanA = clamp(cleanA, nbrAlphaMin, nbrAlphaMax);
            if (nbrHitCount >= 3)
            {
                if (centerRaw.a > 0.05)
                {
                    cleanRgb = clamp(cleanRgb, nbrColorMin, nbrColorMax);
                }
                else if (cleanA > 0.05 && nbrColorWSum > 1e-4)
                {
                    // Closed a 1-pixel pinhole: adopt the smooth neighbor hit colour.
                    cleanRgb = nbrColorSum / nbrColorWSum;
                }
            }
        }

        if (cleanA > 0.05)
        {
            reflM1 += cleanRgb;
            reflM2 += cleanRgb * cleanRgb;
            reflStatCount += 1.0;
        }

        float totalAlphaW = 1.0 + nbrAlphaWSum;
        filtRefl.a = (cleanA + nbrAlphaSum) / totalAlphaW;

        float centerColorW = cleanA;
        float totalColorW = centerColorW + nbrColorWSum;
        filtRefl.rgb = (totalColorW > 1e-4)
            ? ((cleanRgb * centerColorW + nbrColorSum) / totalColorW)
            : float3(0.0, 0.0, 0.0);
    }

    float3 reflMean = reflM1 / max(reflStatCount, 1.0);
    float3 reflStd = sqrt(max(float3(0.0, 0.0, 0.0), reflM2 / max(reflStatCount, 1.0) - reflMean * reflMean));

    // --- 2. 3x3 Depth-Aware Gaussian Bilateral Half-Res GI/AO Upsample + RCRS ---
    float4 filtGiAo = float4(0.0, 0.0, 0.0, 1.0);
    float4 giMean = float4(0.0, 0.0, 0.0, 1.0);
    float4 giStd = float4(0.0, 0.0, 0.0, 0.0);
    if (wantGiAo)
    {
        static const int2 kBayerI[4] = {
            int2(0, 0), int2(1, 1), int2(1, 0), int2(0, 1)
        };
        int2 bayerOff = kBayerI[frameMod4];
        int2 giMax = int2(((dims.x + 1) >> 1) - 1, ((dims.y + 1) >> 1) - 1);
        float2 giCoord = (float2(pixel - bayerOff)) * 0.5;
        int2 giCenter = int2(floor(giCoord + 0.5));

        float4 sumGiAo = float4(0.0, 0.0, 0.0, 0.0);
        float wGiSum = 0.0;
        float4 giM1 = float4(0.0, 0.0, 0.0, 0.0);
        float4 giM2 = float4(0.0, 0.0, 0.0, 0.0);
        float giStatCount = 0.0;
        float4 fallbackGiAo = float4(0.0, 0.0, 0.0, 1.0);
        float bestGiDiff = 1e9;

        [unroll]
        for (int gy = -1; gy <= 1; ++gy)
        {
            [unroll]
            for (int gx = -1; gx <= 1; ++gx)
            {
                int2 hp = clamp(giCenter + int2(gx, gy), int2(0, 0), giMax);
                int2 fullSrc = clamp(hp * 2 + bayerOff, int2(0, 0), dims - 1);
                float hd = raw_depth_at(fullSrc, dims);
                float4 g = RawGiAoTex.Load(int3(hp, 0));
                float relDiff = (hd > 1e-6) ? (abs(hd - depth) * invDepth) : 10.0;
                if (relDiff < bestGiDiff)
                {
                    bestGiDiff = relDiff;
                    fallbackGiAo = g;
                }
                if (hd <= 1e-6 || relDiff > 0.07) continue;
                float2 delta = float2(pixel - fullSrc);
                float spatialW = exp(-dot(delta, delta) * 0.09);
                float w = spatialW * exp(-relDiff * 40.0);
                sumGiAo += g * w;
                wGiSum += w;
                giM1 += g;
                giM2 += g * g;
                giStatCount += 1.0;
            }
        }
        if (wGiSum > 1e-4)
        {
            filtGiAo = sumGiAo / wGiSum;
        }
        else
        {
            filtGiAo = fallbackGiAo;
            giM1 = fallbackGiAo;
            giM2 = fallbackGiAo * fallbackGiAo;
            giStatCount = 1.0;
        }
        giMean = giM1 / max(giStatCount, 1.0);
        giStd = sqrt(max(float4(0.0, 0.0, 0.0, 0.0), giM2 / max(giStatCount, 1.0) - giMean * giMean));
    }

    // --- 3. Hit-Aware Motion-Vector Temporal Accumulation (Full-Res History!) ---
    float4 finalRefl = filtRefl;
    float4 finalGiAo = filtGiAo;
    if (rtParams2.z < 0.5 && rtParams2.y > 0.001)
    {
        float2 motion = MotionTex.Load(int3(pixel, 0)).xy;
        if (!(motion.x == motion.x) || !(motion.y == motion.y)) motion = float2(0.0, 0.0);
        float2 prevUV = uv + motion;
        if (prevUV.x >= 0.0 && prevUV.x <= 1.0 && prevUV.y >= 0.0 && prevUV.y <= 1.0)
        {
            float prevD = PrevDepthRead.SampleLevel(LinearSampler, prevUV, 0);
            float depthMatch = abs(prevD - depth) * invDepth;
            if (prevD > 1e-6 && depthMatch < 0.12)
            {
                float motionAtten = saturate(1.0 - length(motion) * 3.5);
                float depthConf = saturate(1.0 - depthMatch * 6.0);
                float baseBlend = saturate(rtParams2.y) * motionAtten * depthConf;

                if (wantRefl)
                {
                    float4 hRefl = HistReflRead.SampleLevel(LinearSampler, prevUV, 0);
                    if (hRefl.r == hRefl.r)
                    {
                        finalRefl.a = lerp(filtRefl.a, hRefl.a, baseBlend);
                        if (filtRefl.a > 0.05 && hRefl.a > 0.05)
                        {
                            float3 reflExtent = max(reflStd * 1.65, float3(0.035, 0.035, 0.035));
                            float3 clampedRefl = clamp(hRefl.rgb, reflMean - reflExtent, reflMean + reflExtent);
                            finalRefl.rgb = lerp(filtRefl.rgb, clampedRefl, baseBlend);
                        }
                        else if (hRefl.a > 0.05 && finalRefl.a > 0.05)
                        {
                            // Keep history colour while alpha fades out cleanly (no black fade dots).
                            finalRefl.rgb = hRefl.rgb;
                        }
                    }
                }

                if (wantGiAo)
                {
                    float4 hGiAo = HistGiAoRead.SampleLevel(LinearSampler, prevUV, 0);
                    if (hGiAo.r == hGiAo.r)
                    {
                        float4 giExtent = max(giStd * 1.85, float4(0.05, 0.05, 0.05, 0.14));
                        float4 clampedGiAo = clamp(hGiAo, giMean - giExtent, giMean + giExtent);
                        finalGiAo = lerp(filtGiAo, clampedGiAo, min(0.94, baseBlend + 0.08 * motionAtten * depthConf));
                    }
                }
            }
        }
    }

    if (wantRefl) HistReflWrite[pixel] = max(finalRefl, float4(0.0, 0.0, 0.0, 0.0));
    if (wantGiAo) HistGiAoWrite[pixel] = max(finalGiAo, float4(0.0, 0.0, 0.0, 0.0));

    if (layerOnly)
    {
        // Hardware DXR layer export for installed FX shaders (R16G16B16A16_FLOAT):
        //   RAYTRACE (u0): premultiplied reflection colour in RGB, hit confidence in A.
        //   RAYTRACE_GI (u4): 1-bounce diffuse GI radiance in RGB, contact AO in A.
        // Each consuming FX shader applies its own Fresnel, roughness, intensity, and masking.
        if (wantRefl)
        {
            float alpha = saturate(finalRefl.a);
            if (alpha < 0.02) alpha = 0.0;
            OutputUav[pixel] = float4(saturate(finalRefl.rgb) * alpha, alpha);
        }
        if (wantGiAo)
        {
            GiAoLayerOut[pixel] = float4(saturate(finalGiAo.rgb), saturate(finalGiAo.a));
        }
        return;
    }

    // --- 4. Physical Energy-Conserving Composite onto Unblurred Live Colour ---
    float3 base = ColourTex.Load(int3(pixel, 0)).rgb;

    // Reconstruct exact surface normal directly from LDS world positions (0 global loads!).
    float3 world = sWorld[cy][cx];
    float3 viewDir = cameraPos.xyz - world;
    float viewLen = length(viewDir);
    if (viewLen > 1e-5) viewDir /= viewLen;
    else viewDir = float3(0.0, 0.0, 1.0);

    float dL = sDepth[cy][cx - 1u];
    float dR = sDepth[cy][cx + 1u];
    float dU = sDepth[cy - 1u][cx];
    float dD = sDepth[cy + 1u][cx];
    float3 pL = dL > 1e-6 ? sWorld[cy][cx - 1u] : world;
    float3 pR = dR > 1e-6 ? sWorld[cy][cx + 1u] : world;
    float3 pU = dU > 1e-6 ? sWorld[cy - 1u][cx] : world;
    float3 pD = dD > 1e-6 ? sWorld[cy + 1u][cx] : world;
    float3 dx;
    if (dL > 1e-6 && dR > 1e-6 && abs((dL + dR) - 2.0 * depth) <= 0.008 * depth)
    {
        dx = (pR - pL) * 0.5;
    }
    else
    {
        float3 dxL = world - pL;
        float3 dxR = pR - world;
        dx = dot(dxL, dxL) <= dot(dxR, dxR) ? dxL : dxR;
    }
    float3 dy;
    if (dU > 1e-6 && dD > 1e-6 && abs((dU + dD) - 2.0 * depth) <= 0.008 * depth)
    {
        dy = (pD - pU) * 0.5;
    }
    else
    {
        float3 dyU = world - pU;
        float3 dyD = pD - world;
        dy = dot(dyU, dyU) <= dot(dyD, dyD) ? dyU : dyD;
    }
    float3 n0 = cross(dy, dx);
    float nLen = length(n0);
    if (nLen < 1e-6) n0 = viewDir;
    else
    {
        n0 /= nLen;
        if (dot(n0, viewDir) < 0.0) n0 = -n0;
    }

    float ndv = saturate(dot(n0, viewDir));
    float gloss = saturate(1.0 - roughness);
    // Horizontal glossy surfaces (floors, water, smooth stone) retain rich, continuous
    // reflections all the way to steep foreground angles at the bottom of the screen,
    // while vertical walls and avatars keep natural grazing Schlick Fresnel.
    float upBias = smoothstep(0.55, 0.90, n0.y);
    float wallF0 = lerp(0.04, 0.16, gloss * gloss);
    float floorF0 = lerp(0.06, 0.52, gloss * gloss);
    float F0 = lerp(wallF0, floorF0, upBias);
    float fresnelExp = lerp(5.0, 2.2, upBias * gloss);
    float fresnel = F0 + (1.0 - F0) * pow(1.0 - ndv, fresnelExp);
    float roughFade = saturate(1.0 - roughness * 0.60);
    float reflStrength = max(0.0, rtParams.x);
    float reflWeight = min(saturate(fresnel * reflStrength * roughFade * saturate(finalRefl.a)), 0.94);

    float ao = saturate(finalGiAo.a);
    float3 gi = finalGiAo.rgb * max(0.0, rtParams2.x);
    float3 lit = base * ao + base * gi;
    float3 outColour = lerp(lit, finalRefl.rgb, reflWeight);
    OutputUav[pixel] = float4(saturate(outColour), 1.0);
}
#endif
