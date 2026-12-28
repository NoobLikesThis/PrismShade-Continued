// World-Space Hardware Ray Tracing (DXR 1.1 Inline RayQuery, SM 6.5) + Precompiled Compute Passes.
//
// Zero-quality-loss high-performance architecture:
//   1. Precompiled SM 6.5 compute prepasses (zero runtime D3DCompile):
//      - BuildDepthMesh: fused vertex+index pass with 9x9 LDS depth tile + float3 vertices.
//      - ClearSkyProbe / UpdateSkyProbe / ComputeSkyProbeRing / CompleteSkyProbe:
//        1-group pre-pass precomputes the 48 hemisphere ring taps + indoorFactor once
//        instead of 65,536x48 redundant fetches in CompleteSkyProbe.
//      - CopyKeyframeColour: captures half-res colour for persistent keyframes.
//   2. TraceReflections (cs_6_5, Full-Res with 12x12 LDS depth cache for surface_normal):
//      - Stage 1: Live BLAS (mask 0x01, FORCE_OPAQUE) runs 100% in fixed-function RT Core HW.
//      - Stage 2: Cached world-space keyframes (mask 0x02) run ALU-first candidate culling
//        before live-depth free-space carving, saving bestKfUv in a register.
//      - Stage 3: Pre-completed 256x256 360-degree octahedral sky/environment probe.
//   3. TraceGiAo (cs_6_5, Half-Res W/2 x H/2 with 2x2 Bayer sub-pixel jitter):
//      - Pure hardware FORCE_OPAQUE hemisphere rays against live BLAS (mask 0x01).
//   4. Specialized Denoise permutations (DENOISE_MODE = 0/1/2/3):
//      - Compile-time specialized LDS & register budgets (e.g., mode 1 reflection-only drops
//        sWorld[10][10], GI/AO, and Fresnel entirely for higher occupancy).
//      - Cooperative 7x7 half-res GI/AO + depth LDS cache cuts 3x3 upsample global loads 11.75x.

struct KeyframeData
{
    float4 vp0;
    float4 vp1;
    float4 vp2;
    float4 vp3;
    float4 camPosValid;    // xyz = camera position, w = valid (>0.5)
    float4 camForwardAge;  // xyz = camera forward,  w = age in frames
};

Texture2D<float4> ColourTex : register(t0);
Texture2D<float> DepthTex : register(t1);
Texture2D<float2> MotionTex : register(t2);

#if defined(TRACE_PASS)

RaytracingAccelerationStructure SceneBVH : register(t3);
Texture2D<float4> SkyProbeTex : register(t4);
Texture2D<float4> KeyframeColours[8] : register(t5);

RWTexture2D<float4> RawReflOut : register(u0);
RWTexture2D<float4> RawGiAoOut : register(u1);

SamplerState LinearSampler : register(s0);

#elif defined(COMPUTE_PREPASS)

Texture2D<float4> SkyProbeRaw : register(t3);
StructuredBuffer<float4> SkyRingBuf : register(t8);

RWStructuredBuffer<float3> Vertices : register(u0);
RWStructuredBuffer<uint> Indices : register(u1);
RWTexture2D<float4> SkyProbeUav : register(u2);

SamplerState LinearSampler : register(s0);

#elif defined(COMPUTE_UTILITY)

Texture2D<float4> SkyProbeRaw : register(t3);
StructuredBuffer<float4> SkyRingBuf : register(t8);

RWTexture2D<float4> OutputUav : register(u0);

SamplerState LinearSampler : register(s0);

#elif defined(COMPUTE_SKY_RING)

Texture2D<float4> SkyProbeRaw : register(t3);
RWStructuredBuffer<float4> SkyRingBufUav : register(u0);

SamplerState LinearSampler : register(s0);

#elif defined(DENOISE_PASS)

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
    // x = reflection ray length, y = AO samples (or -layerMask), z = world cache enabled, w = keyframe count.
    float4 rtParams3;
    // x = width, y = height, z = 1/width, w = 1/height.
    float4 screenParams;
    // Reserved (kept for 256-byte CB alignment).
    float4 reservedParams;
    // x = keyframeW, y = keyframeH, z = skyProbeSize, w = frameCounterMod4 (0..3).
    float4 cacheParams;
};

#if defined(TRACE_PASS)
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

float3 oct_decode(float2 uv)
{
    float2 p = uv * 2.0 - 1.0;
    float3 n = float3(p.x, 1.0 - abs(p.x) - abs(p.y), p.y);
    if (n.y < 0.0)
    {
        float2 s = float2(n.x >= 0.0 ? 1.0 : -1.0, n.z >= 0.0 ? 1.0 : -1.0);
        n.xz = (1.0 - abs(n.zx)) * s;
    }
    return normalize(n);
}

// ============================================================================
// SECTION 1: PRECOMPILED COMPUTE PREPASSES
// ============================================================================
#if defined(COMPUTE_PREPASS)

float corner_depth(uint2 vertex, uint gw, uint gh, uint dw, uint dh)
{
    uint2 v = min(vertex, uint2(gw - 1u, gh - 1u));
    float2 uv = (float2(v) + 0.5) / float2((float)gw, (float)gh);
    int2 pix = clamp(int2(uv * float2((float)dw, (float)dh)), int2(0, 0), int2((int)dw - 1, (int)dh - 1));
    return raw_depth_at(pix, int2((int)dw, (int)dh));
}

// Fused BuildVertices + BuildIndices with 9x9 LDS depth tile (4x fewer DepthTex
// fetches, -1 dispatch) and packed float3 vertices (-25% VB VRAM & BLAS read BW).
groupshared float sCornerD[9][9];

[numthreads(8, 8, 1)]
void BuildDepthMesh(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID)
{
    uint gw = (uint)gridParams.x;
    uint gh = (uint)gridParams.y;
    uint dw = (uint)gridParams.z;
    uint dh = (uint)gridParams.w;

    float d = corner_depth(id.xy, gw, gh, dw, dh);
    sCornerD[gtid.y][gtid.x] = d;
    if (gtid.x == 7u)
    {
        sCornerD[gtid.y][8] = corner_depth(uint2(id.x + 1u, id.y), gw, gh, dw, dh);
    }
    if (gtid.y == 7u)
    {
        sCornerD[8][gtid.x] = corner_depth(uint2(id.x, id.y + 1u), gw, gh, dw, dh);
    }
    if (gtid.x == 7u && gtid.y == 7u)
    {
        sCornerD[8][8] = corner_depth(uint2(id.x + 1u, id.y + 1u), gw, gh, dw, dh);
    }

    if (id.x < gw && id.y < gh)
    {
        float3 world = float3(0.0, 0.0, 0.0);
        if (d > 1e-6)
        {
            float2 uv = (float2(id.xy) + 0.5) / float2((float)gw, (float)gh);
            float3 p = unproject_uv(uv, d);
            if (p.x == p.x && p.y == p.y && p.z == p.z && dot(p, p) < 1e12)
            {
                world = p;
            }
        }
        Vertices[id.y * gw + id.x] = world;
    }
    // Sentinel vertex with quiet NaN X marks invalid/sky quads as DXR Inactive Primitives
    // so the hardware BLAS builder discards them completely (zero AABB bloat, faster build & trace).
    if (id.x == 0u && id.y == 0u)
    {
        Vertices[gw * gh] = float3(asfloat(0x7FC00000u), 0.0, 0.0);
    }

    GroupMemoryBarrierWithGroupSync();

    if (id.x >= gw - 1u || id.y >= gh - 1u) return;

    float d00 = sCornerD[gtid.y][gtid.x];
    float d10 = sCornerD[gtid.y][gtid.x + 1u];
    float d01 = sCornerD[gtid.y + 1u][gtid.x];
    float d11 = sCornerD[gtid.y + 1u][gtid.x + 1u];

    uint outIndex = (id.y * (gw - 1u) + id.x) * 6u;
    uint nanVert = gw * gh;
    uint v00 = id.y * gw + id.x;
    uint v10 = v00 + 1u;
    uint v01 = v00 + gw;
    uint v11 = v01 + 1u;

    float w00 = (d00 > 1e-6) ? (1.0 / d00) : 0.0;
    float w10 = (d10 > 1e-6) ? (1.0 / d10) : 0.0;
    float w01 = (d01 > 1e-6) ? (1.0 / d01) : 0.0;
    float w11 = (d11 > 1e-6) ? (1.0 / d11) : 0.0;

    // Choose the continuous diagonal so cube & avatar edges follow true diagonals
    // instead of chewing out 90-degree square staircase notches.
    float diagA = (d00 > 1e-6 && d11 > 1e-6) ? abs(w00 - w11) : 1e30;
    float diagB = (d10 > 1e-6 && d01 > 1e-6) ? abs(w10 - w01) : 1e30;
    bool split0011 = (diagA <= diagB);

    uint t0a = split0011 ? v00 : v00;
    uint t0b = split0011 ? v10 : v10;
    uint t0c = split0011 ? v11 : v01;
    float a0 = w00;
    float b0 = w10;
    float c0 = split0011 ? w11 : w01;
    bool ok0 = (a0 > 0.0 && b0 > 0.0 && c0 > 0.0);
    if (ok0)
    {
        float mn = min(a0, min(b0, c0));
        float mx = max(a0, max(b0, c0));
        ok0 = (mx <= mn * 1.15 + 0.14);
    }

    uint t1a = split0011 ? v00 : v10;
    uint t1b = split0011 ? v11 : v11;
    uint t1c = split0011 ? v01 : v01;
    float a1 = split0011 ? w00 : w10;
    float b1 = w11;
    float c1 = w01;
    bool ok1 = (a1 > 0.0 && b1 > 0.0 && c1 > 0.0);
    if (ok1)
    {
        float mn = min(a1, min(b1, c1));
        float mx = max(a1, max(b1, c1));
        ok1 = (mx <= mn * 1.15 + 0.14);
    }

    if (ok0)
    {
        Indices[outIndex + 0u] = t0a;
        Indices[outIndex + 1u] = t0b;
        Indices[outIndex + 2u] = t0c;
    }
    else
    {
        Indices[outIndex + 0u] = nanVert;
        Indices[outIndex + 1u] = nanVert;
        Indices[outIndex + 2u] = nanVert;
    }

    if (ok1)
    {
        Indices[outIndex + 3u] = t1a;
        Indices[outIndex + 4u] = t1b;
        Indices[outIndex + 5u] = t1c;
    }
    else
    {
        Indices[outIndex + 3u] = nanVert;
        Indices[outIndex + 4u] = nanVert;
        Indices[outIndex + 5u] = nanVert;
    }
}

[numthreads(8, 8, 1)]
void ClearSkyProbe(uint3 id : SV_DispatchThreadID)
{
    uint skySize = (uint)cacheParams.z;
    if (id.x < skySize && id.y < skySize)
    {
        SkyProbeUav[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
    }
}

[numthreads(8, 8, 1)]
void UpdateSkyProbe(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 96u || id.y >= 54u) return;
    float2 jitter = frac(float2(rtParams2.w * 0.754877, rtParams2.w * 0.569840));
    float2 uv = (float2(id.xy) + jitter) / float2(96.0, 54.0);
    int2 dims = int2(screenParams.x, screenParams.y);
    int2 pix = clamp(int2(uv * screenParams.xy), int2(0, 0), dims - 1);
    float d = raw_depth_at(pix, dims);

    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 farH = mul_rows(invVP0, invVP1, invVP2, invVP3, float4(ndc, 0.0, 1.0));
    float3 dir = farH.xyz;
    float len = length(dir);
    if (len < 1e-5) return;
    dir /= len;

    uint skySize = (uint)cacheParams.z;
    float2 octUV = oct_encode(dir);
    int2 center = clamp(int2(octUV * (float)skySize), int2(0, 0), int2((int)skySize - 1, (int)skySize - 1));
    float3 col = ColourTex.Load(int3(pix, 0)).rgb;

    if (d <= 2e-5)
    {
        if (dir.y < 0.02) return;
        [unroll]
        for (int oy = -1; oy <= 1; ++oy)
        {
            [unroll]
            for (int ox = -1; ox <= 1; ++ox)
            {
                int2 tp = clamp(center + int2(ox, oy), int2(0, 0), int2((int)skySize - 1, (int)skySize - 1));
                float4 prev = SkyProbeUav[tp];
                bool isCenter = (ox == 0 && oy == 0);
                if (prev.a < 0.05)
                {
                    float seedA = isCenter ? 1.0 : 0.70;
                    SkyProbeUav[tp] = float4(col * seedA, seedA);
                }
                else
                {
                    float weight = isCenter ? 0.25 : (prev.a < 0.50 ? 0.18 : 0.05);
                    float3 prevCol = prev.rgb / max(prev.a, 0.001);
                    float nextA = saturate(prev.a + weight * (1.0 - prev.a) + (isCenter ? 0.20 : 0.08));
                    float3 nextCol = lerp(prevCol, col, weight);
                    SkyProbeUav[tp] = float4(nextCol * nextA, nextA);
                }
            }
        }
        return;
    }

    if (dir.y <= 0.22) return;
    float3 world = unproject_uv(uv, d);
    float3 toWorld = world - cameraPos.xyz;
    if (!(world.x == world.x) || dot(toWorld, toWorld) < 20.25) return;

    [unroll]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = -1; ox <= 1; ++ox)
        {
            if (abs(ox) + abs(oy) > 1) continue;
            int2 tp = clamp(center + int2(ox, oy), int2(0, 0), int2((int)skySize - 1, (int)skySize - 1));
            float4 prev = SkyProbeUav[tp];
            bool isCenter = (ox == 0 && oy == 0);
            if (prev.a > 0.05)
            {
                float dec = isCenter ? 0.45 : 0.22;
                float rem = prev.a - dec;
                if (rem <= 0.02)
                {
                    float seedA = isCenter ? 0.85 : 0.55;
                    SkyProbeUav[tp] = float4(col * seedA, -seedA);
                }
                else
                {
                    float3 prevCol = prev.rgb / max(prev.a, 0.001);
                    SkyProbeUav[tp] = float4(prevCol * rem, rem);
                }
            }
            else
            {
                float prevAbs = max(0.0, -prev.a);
                float weight = isCenter ? 0.28 : 0.14;
                float nextAbs = saturate(prevAbs + (isCenter ? 0.28 : 0.12));
                float3 nextCol = (prevAbs > 0.05) ? lerp(prev.rgb / prevAbs, col, weight) : col;
                SkyProbeUav[tp] = float4(nextCol * nextAbs, -nextAbs);
            }
        }
    }
}

// ============================================================================
// SECTION 2: 1-GROUP SKY RING PREPASS (48 FETCHES INSTEAD OF 65,536 x 48)
// ============================================================================
#elif defined(COMPUTE_SKY_RING)

groupshared float sSkyG[48];
groupshared float sSkyF[48];
groupshared float sCeilG[48];
groupshared float sCeilF[48];
groupshared float sAnySky[48];
groupshared float sAnyCeil[48];

[numthreads(48, 1, 1)]
void ComputeSkyProbeRing(uint3 gtid : SV_GroupThreadID)
{
    static const float2 kRingAz[12] = {
        float2( 1.000000,  0.000000), float2( 0.866025,  0.500000), float2( 0.500000,  0.866025),
        float2( 0.000000,  1.000000), float2(-0.500000,  0.866025), float2(-0.866025,  0.500000),
        float2(-1.000000,  0.000000), float2(-0.866025, -0.500000), float2(-0.500000, -0.866025),
        float2( 0.000000, -1.000000), float2( 0.500000, -0.866025), float2( 0.866025, -0.500000)
    };
    static const float kRingElev[4] = { 0.48, 0.32, 0.20, 0.08 };

    uint idx = gtid.x;
    uint ei = idx / 12u;
    uint ai = idx - ei * 12u;
    float e = kRingElev[ei];
    float r = sqrt(max(0.0, 1.0 - e * e));
    float2 ra = kRingAz[ai];
    float4 s = SkyProbeRaw.SampleLevel(LinearSampler, oct_encode(float3(ra.x * r, e, ra.y * r)), 0);

    float4 camFwdH = mul_rows(invVP0, invVP1, invVP2, invVP3, float4(0.0, 0.0, 0.0, 1.0));
    float2 camFwdAz = camFwdH.xz;
    float camFwdAzLen = length(camFwdAz);
    bool haveFwdAz = (camFwdAzLen > 1e-4);
    if (haveFwdAz) camFwdAz /= camFwdAzLen;
    bool inFwdCone = haveFwdAz && (dot(ra, camFwdAz) > 0.25);

    float4 packed = float4(0.0, 0.0, 0.0, 0.0);
    float sg = 0.0, sf = 0.0, cg = 0.0, cf = 0.0;
    float anyS = 0.0, anyC = 0.0;
    if (s.a > 0.04)
    {
        packed = float4(s.rgb / max(s.a, 1e-4), s.a);
        anyS = 1.0;
        if (e >= 0.18)
        {
            sg = s.a;
            if (inFwdCone) sf = s.a;
        }
    }
    else if (s.a < -0.04)
    {
        float absA = -s.a;
        packed = float4(s.rgb / max(absA, 1e-4), s.a);
        anyC = 1.0;
        if (e >= 0.18)
        {
            cg = absA;
            if (inFwdCone) cf = absA;
        }
    }

    SkyRingBufUav[idx] = packed;
    sSkyG[idx] = sg;
    sSkyF[idx] = sf;
    sCeilG[idx] = cg;
    sCeilF[idx] = cf;
    sAnySky[idx] = anyS;
    sAnyCeil[idx] = anyC;
    GroupMemoryBarrierWithGroupSync();

    if (idx == 0u)
    {
        float skyGlobalW = 0.0;
        float skyFwdW = 0.0;
        float ceilGlobalW = 0.0;
        float ceilFwdW = 0.0;
        float totalAnySky = 0.0;
        float totalAnyCeil = 0.0;
        [unroll]
        for (uint i = 0u; i < 48u; ++i)
        {
            skyGlobalW += sSkyG[i];
            skyFwdW += sSkyF[i];
            ceilGlobalW += sCeilG[i];
            ceilFwdW += sCeilF[i];
            totalAnySky += sAnySky[i];
            totalAnyCeil += sAnyCeil[i];
        }
        float ceilRatioGlobal = ceilGlobalW / max(ceilGlobalW + skyGlobalW, 1e-4);
        float ceilRatioFwd = (ceilFwdW > 0.45) ? (ceilFwdW / max(ceilFwdW + skyFwdW, 1e-4)) : 0.0;
        float ceilRatio = max(ceilRatioGlobal, ceilRatioFwd);
        // Require stronger ceiling dominance so looking down past trees/arches outdoors
        // never falsely triggers indoor mode and blanks out the sky reflection probe.
        float indoorFactor = (ceilGlobalW > 0.35) ? smoothstep(0.55, 0.85, ceilRatio) : 0.0;
        SkyRingBufUav[48] = float4(indoorFactor, totalAnySky, totalAnyCeil, 0.0);
    }
}

// ============================================================================
// SECTION 3: KEYFRAME COPY + COMPLETE SKY PROBE
// ============================================================================
#elif defined(COMPUTE_UTILITY)

float4 sample_arc(float2 az, float2 azPerp, float elev, float spread)
{
    float e = clamp(elev, -0.05, 0.995);
    float r = sqrt(max(0.0, 1.0 - e * e));
    float2 aL = normalize(az - azPerp * spread);
    float2 aR = normalize(az + azPerp * spread);
    float4 sC = SkyProbeRaw.SampleLevel(LinearSampler, oct_encode(float3(az.x * r, e, az.y * r)), 0);
    float4 sL = SkyProbeRaw.SampleLevel(LinearSampler, oct_encode(float3(aL.x * r, e, aL.y * r)), 0);
    float4 sR = SkyProbeRaw.SampleLevel(LinearSampler, oct_encode(float3(aR.x * r, e, aR.y * r)), 0);
    float3 col = float3(0.0, 0.0, 0.0);
    float w = 0.0;
    if (sC.a > 0.04) { col += (sC.rgb / max(sC.a, 1e-4)) * (sC.a * 0.50); w += sC.a * 0.50; }
    if (sL.a > 0.04) { col += (sL.rgb / max(sL.a, 1e-4)) * (sL.a * 0.25); w += sL.a * 0.25; }
    if (sR.a > 0.04) { col += (sR.rgb / max(sR.a, 1e-4)) * (sR.a * 0.25); w += sR.a * 0.25; }
    return (w > 1e-4) ? float4(col / w, w) : float4(0.0, 0.0, 0.0, 0.0);
}

[numthreads(8, 8, 1)]
void CopyKeyframeColour(uint3 id : SV_DispatchThreadID)
{
    uint kw = (uint)cacheParams.x;
    uint kh = (uint)cacheParams.y;
    if (id.x >= kw || id.y >= kh) return;
    float2 uv = (float2(id.xy) + 0.5) / float2((float)kw, (float)kh);
    OutputUav[id.xy] = float4(ColourTex.SampleLevel(LinearSampler, uv, 0).rgb, 1.0);
}

[numthreads(8, 8, 1)]
void CompleteSkyProbe(uint3 id : SV_DispatchThreadID)
{
    uint skySize = (uint)cacheParams.z;
    if (id.x >= skySize || id.y >= skySize) return;

    float2 uv = (float2(id.xy) + 0.5) / (float)skySize;
    float3 dir = oct_decode(uv);
    if (dir.y < -0.12)
    {
        OutputUav[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float4 ringMeta = SkyRingBuf[48];
    float indoorFactor = ringMeta.x;
    bool anySky = (ringMeta.y > 0.5);
    bool anyCeil = (ringMeta.z > 0.5);

    float4 direct = SkyProbeRaw.Load(int3(id.xy, 0));
    if (abs(direct.a) < 0.20)
    {
        float4 filtered = SkyProbeRaw.SampleLevel(LinearSampler, uv, 0);
        if (abs(filtered.a) > abs(direct.a)) direct = filtered;
    }

    // Fast path: crisp directly-observed outdoor sky needs zero ring accumulation.
    if (indoorFactor <= 0.5 && direct.a >= 0.85)
    {
        OutputUav[id.xy] = float4(direct.rgb / direct.a, 1.0);
        return;
    }

    float2 horiz = dir.xz;
    float azLen = length(horiz);
    float2 az = (azLen > 1e-4) ? (horiz / azLen) : float2(0.0, -1.0);
    float2 azPerp = float2(-az.y, az.x);
    float targetE = max(dir.y, 0.02);
    float poleBlend = smoothstep(0.78, 0.98, dir.y);
    float desiredE = min(targetE, 0.50);

    static const float2 kRingAz[12] = {
        float2( 1.000000,  0.000000), float2( 0.866025,  0.500000), float2( 0.500000,  0.866025),
        float2( 0.000000,  1.000000), float2(-0.500000,  0.866025), float2(-0.866025,  0.500000),
        float2(-1.000000,  0.000000), float2(-0.866025, -0.500000), float2(-0.500000, -0.866025),
        float2( 0.000000, -1.000000), float2( 0.500000, -0.866025), float2( 0.866025, -0.500000)
    };
    static const float kRingElev[4] = { 0.48, 0.32, 0.20, 0.08 };

    float3 skyRingColSum = float3(0.0, 0.0, 0.0);
    float skyRingESum = 0.0;
    float skyRingWSum = 0.0;
    float3 ceilRingColSum = float3(0.0, 0.0, 0.0);
    float ceilRingWSum = 0.0;

    if (anySky || anyCeil)
    {
        float azW[12];
        [unroll]
        for (int ai = 0; ai < 12; ++ai)
        {
            float azMatch = saturate(dot(kRingAz[ai], az) * 0.5 + 0.5);
            azW[ai] = lerp(0.18 + 0.82 * (azMatch * azMatch), 1.0, poleBlend);
        }

        [unroll]
        for (int ei = 0; ei < 4; ++ei)
        {
            float e = kRingElev[ei];
            float elevW = exp(-abs(e - desiredE) * 3.2);
            int baseIdx = ei * 12;
            [unroll]
            for (int ai = 0; ai < 12; ++ai)
            {
                float4 s = SkyRingBuf[baseIdx + ai];
                if (s.a > 0.04)
                {
                    float w = s.a * elevW * azW[ai];
                    skyRingColSum += s.rgb * w;
                    skyRingESum += e * w;
                    skyRingWSum += w;
                }
                else if (s.a < -0.04)
                {
                    float w = (-s.a) * elevW * azW[ai];
                    ceilRingColSum += s.rgb * w;
                    ceilRingWSum += w;
                }
            }
        }
    }

    if (indoorFactor > 0.5)
    {
        if (ceilRingWSum <= 1e-4 && direct.a >= -0.04)
        {
            OutputUav[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
            return;
        }
        float3 ceilCol = (ceilRingWSum > 1e-4) ? (ceilRingColSum / ceilRingWSum) : float3(0.0, 0.0, 0.0);
        if (direct.a < -0.04)
        {
            float absA = -direct.a;
            float3 directCeil = direct.rgb / max(absA, 1e-4);
            ceilCol = (ceilRingWSum > 1e-4) ? lerp(ceilCol, directCeil, smoothstep(0.05, 0.85, absA) * 0.65) : directCeil;
        }
        OutputUav[id.xy] = float4(max(ceilCol, float3(0.0, 0.0, 0.0)), 0.55);
        return;
    }

    bool foundAz = false;
    float3 azCol = float3(0.0, 0.0, 0.0);
    float azE = targetE;
    if (azLen > 0.04)
    {
        static const float kDownSteps[10] = {
            0.025, 0.055, 0.095, 0.145, 0.21, 0.29, 0.38, 0.50, 0.65, 0.82
        };
        [loop]
        for (int s = 0; s < 10; ++s)
        {
            float e = targetE - kDownSteps[s];
            if (e < 0.015) break;
            float spread = lerp(0.08, 0.24, saturate((targetE - e) * 2.2));
            float4 tap = sample_arc(az, azPerp, e, spread);
            if (tap.a > 0.10)
            {
                azCol = tap.rgb;
                azE = e;
                float e2 = max(0.015, e - 0.045);
                float4 tap2 = sample_arc(az, azPerp, e2, spread + 0.05);
                if (tap2.a > 0.10)
                {
                    azCol = lerp(azCol, tap2.rgb, 0.22);
                }
                foundAz = true;
                break;
            }
        }
        if (!foundAz && targetE < 0.55)
        {
            static const float kUpSteps[5] = { 0.05, 0.12, 0.22, 0.34, 0.48 };
            [loop]
            for (int u = 0; u < 5; ++u)
            {
                float e = targetE + kUpSteps[u];
                if (e > 0.85) break;
                float4 tap = sample_arc(az, azPerp, e, 0.14);
                if (tap.a > 0.10)
                {
                    azCol = tap.rgb;
                    azE = e;
                    foundAz = true;
                    break;
                }
            }
        }
    }

    bool foundRing = skyRingWSum > 1e-4;
    float3 ringCol = foundRing ? (skyRingColSum / skyRingWSum) : float3(0.0, 0.0, 0.0);
    float ringE = foundRing ? (skyRingESum / skyRingWSum) : 0.25;

    if (!foundAz && !foundRing)
    {
        if (ceilRingWSum > 1e-4)
        {
            float3 ceilCol = ceilRingColSum / ceilRingWSum;
            OutputUav[id.xy] = float4(max(ceilCol, float3(0.0, 0.0, 0.0)), 0.55);
            return;
        }
        OutputUav[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float3 extrapCol;
    float refE;
    if (foundAz && foundRing)
    {
        extrapCol = lerp(azCol, ringCol, poleBlend);
        refE = lerp(azE, ringE, poleBlend);
    }
    else if (foundAz)
    {
        extrapCol = azCol;
        refE = azE;
    }
    else
    {
        extrapCol = ringCol;
        refE = ringE;
    }

    if (dir.y > refE)
    {
        float above = saturate((dir.y - refE) / max(1.0 - refE, 0.25));
        extrapCol *= lerp(float3(1.0, 1.0, 1.0), float3(0.88, 0.90, 0.96), above * 0.35);
    }
    else if (dir.y < 0.0)
    {
        extrapCol *= lerp(1.0, 0.42, saturate(-dir.y * 2.5));
    }

    float directBlend = (direct.a > 0.05) ? smoothstep(0.05, 0.85, direct.a) : 0.0;
    float3 directCol = (direct.a > 0.05) ? (direct.rgb / direct.a) : extrapCol;
    float3 finalCol = lerp(extrapCol, directCol, directBlend);
    if (indoorFactor > 0.01 && ceilRingWSum > 1e-4)
    {
        finalCol = lerp(finalCol, ceilRingColSum / ceilRingWSum, indoorFactor);
    }
    OutputUav[id.xy] = float4(max(finalCol, float3(0.0, 0.0, 0.0)), lerp(1.0, 0.55, indoorFactor));
}

// ============================================================================
// SECTION 4: DXR 1.1 INLINE RAYQUERY PASSES (TraceReflections + TraceGiAo)
// ============================================================================
#elif defined(TRACE_PASS)

// PCG 3D integer hash: completely decorrelates neighboring pixels at any stride.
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

float2 sample_xi(uint2 coord, uint frameIdx, uint sampleIdx)
{
    uint3 h = pcg3d(uint3(coord.x, coord.y, sampleIdx * 7919u + 17u));
    float2 base = float2(h.xy & 0x00FFFFFFu) * (1.0 / 16777216.0);
    float stepN = (float)((frameIdx + sampleIdx * 13u) & 255u);
    return frac(base + stepN * float2(0.7548776662, 0.5698402909));
}

float3 hemisphere_direction(float3 n, float2 xi)
{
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

float3 normal_from_depths(float2 uv, float depth, float3 world, float3 viewDir,
                          float dL, float dR, float dU, float dD,
                          float dL2, float dR2, float dU2, float dD2)
{
    float2 texel = screenParams.zw;
    float3 dx;
    if (dL > 1e-6 && dR > 1e-6 && abs((dL + dR) - 2.0 * depth) <= 0.008 * depth)
    {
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

float4 sample_sky_probe(float3 dir)
{
    float4 sky = SkyProbeTex.SampleLevel(LinearSampler, oct_encode(dir), 0);
    if (sky.a > 0.01)
    {
        return float4(max(sky.rgb, float3(0.0, 0.0, 0.0)), saturate(sky.a));
    }
    return float4(0.0, 0.0, 0.0, 0.0);
}

[numthreads(8, 8, 1)]
void TraceReflections(uint3 id : SV_DispatchThreadID)
{
    uint W = (uint)screenParams.x;
    uint H = (uint)screenParams.y;
    int2 dims = int2(W, H);
    if (id.x >= W || id.y >= H) return;
    int2 ipixel = int2(id.xy);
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

    float dL = raw_depth_at(ipixel + int2(-1, 0), dims);
    float dR = raw_depth_at(ipixel + int2(1, 0), dims);
    float dU = raw_depth_at(ipixel + int2(0, -1), dims);
    float dD = raw_depth_at(ipixel + int2(0, 1), dims);
    float dL2 = (dL > 1e-6 && dR > 1e-6 && abs((dL + dR) - 2.0 * depth) <= 0.008 * depth)
        ? raw_depth_at(ipixel + int2(-2, 0), dims) : 0.0;
    float dR2 = (dL2 > 1e-6) ? raw_depth_at(ipixel + int2(2, 0), dims) : 0.0;
    float dU2 = (dU > 1e-6 && dD > 1e-6 && abs((dU + dD) - 2.0 * depth) <= 0.008 * depth)
        ? raw_depth_at(ipixel + int2(0, -2), dims) : 0.0;
    float dD2 = (dU2 > 1e-6) ? raw_depth_at(ipixel + int2(0, 2), dims) : 0.0;

    float3 n = normal_from_depths(uv, depth, world, viewDir, dL, dR, dU, dD, dL2, dR2, dU2, dD2);
    float originOffset = max(0.06, viewLength * 0.0075);
    float3 origin = world + n * originOffset;

    float3 reflDir = reflect(-viewDir, n);
    if (dot(reflDir, n) < 0.02) reflDir = normalize(reflDir + n * 0.15);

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

    // Stage 0: Full-res (1x1 pixel) exact screen-space trace FIRST!
    // Gives razor-smooth silhouettes for all on-screen cubes, walls, and avatars
    // (zero BLAS staircase blocks or cut-offs), reserving hardware DXR strictly
    // for off-screen, behind-occluder, and sky-probe reflections.
    bool hitSsr = false;
    float ssrT = maxRayLen;
    float2 ssrHitUv = float2(0.0, 0.0);
    {
        float ssrMaxDist = min(maxRayLen, max(viewLength * 3.5, 45.0));
        float prevT = max(0.04, viewLength * 0.006);
        bool exitedScreen = false;
        [loop]
        for (int st = 1; st <= 24; ++st)
        {
            float fracT = (float)st / 24.0;
            float curT = prevT + (ssrMaxDist - prevT) * (fracT * fracT);
            float3 sampleW = origin + reflDir * curT;
            float4 sClip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(sampleW, 1.0));
            if (sClip.w <= 1e-5) { exitedScreen = true; break; }
            float2 sNdc = sClip.xy / sClip.w;
            float2 sUv = float2(sNdc.x * 0.5 + 0.5, 0.5 - sNdc.y * 0.5);
            if (sUv.x < 0.002 || sUv.x > 0.998 || sUv.y < 0.002 || sUv.y > 0.998)
            {
                exitedScreen = true;
                break;
            }
            int2 sp = clamp(int2(sUv * screenParams.xy), int2(0, 0), dims - 1);
            float sceneD = raw_depth_at(sp, dims);
            float rayD = sClip.z / sClip.w;
            // Reversed-Z: rayD < sceneD means the ray crossed behind an on-screen surface.
            if (sceneD > 1e-6 && rayD < sceneD)
            {
                float hitThickness = sceneD * 0.22 + 0.003;
                if ((sceneD - rayD) <= hitThickness)
                {
                    // 4 binary-search iterations pinpoint the exact 1x1 pixel silhouette.
                    float tLo = prevT;
                    float tHi = curT;
                    [unroll]
                    for (int bi = 0; bi < 4; ++bi)
                    {
                        float midT = 0.5 * (tLo + tHi);
                        float3 midW = origin + reflDir * midT;
                        float4 mClip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(midW, 1.0));
                        if (mClip.w > 1e-5)
                        {
                            float2 mNdc = mClip.xy / mClip.w;
                            float2 mUv = float2(mNdc.x * 0.5 + 0.5, 0.5 - mNdc.y * 0.5);
                            if (mUv.x >= 0.002 && mUv.x <= 0.998 && mUv.y >= 0.002 && mUv.y <= 0.998)
                            {
                                int2 mp = clamp(int2(mUv * screenParams.xy), int2(0, 0), dims - 1);
                                float mSceneD = raw_depth_at(mp, dims);
                                float mRayD = mClip.z / mClip.w;
                                if (mSceneD > 1e-6 && mRayD < mSceneD) tHi = midT;
                                else tLo = midT;
                            }
                            else { tLo = midT; }
                        }
                    }
                    float3 finW = origin + reflDir * tHi;
                    float4 fClip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(finW, 1.0));
                    if (fClip.w > 1e-5)
                    {
                        float2 fNdc = fClip.xy / fClip.w;
                        float2 fUv = float2(fNdc.x * 0.5 + 0.5, 0.5 - fNdc.y * 0.5);
                        if (fUv.x >= 0.002 && fUv.x <= 0.998 && fUv.y >= 0.002 && fUv.y <= 0.998)
                        {
                            int2 fp = clamp(int2(fUv * screenParams.xy), int2(0, 0), dims - 1);
                            float fSceneD = raw_depth_at(fp, dims);
                            float fRayD = fClip.z / fClip.w;
                            if (fSceneD > 1e-6 && abs(fSceneD - fRayD) <= fSceneD * 0.20 + 0.0025)
                            {
                                hitSsr = true;
                                ssrT = tHi;
                                ssrHitUv = fUv;
                            }
                        }
                    }
                    break;
                }
            }
            prevT = curT;
        }
        (void)exitedScreen;
    }

    // Stage 1: Hardware-only FORCE_OPAQUE live BLAS trace (mask 0x01) — skipped when Stage 0 hit!
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = reflDir;
    ray.TMin = max(0.025, viewLength * 0.0045);
    ray.TMax = hitSsr ? ssrT : maxRayLen;

    bool hitLive = hitSsr;
    float liveT = hitSsr ? ssrT : maxRayLen;
    float2 liveHitUv = ssrHitUv;

    if (!hitSsr)
    {
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> qLive;
        qLive.TraceRayInline(SceneBVH, RAY_FLAG_NONE, 0x01, ray);
        qLive.Proceed();

        hitLive = (qLive.CommittedStatus() == COMMITTED_TRIANGLE_HIT);
        liveT = hitLive ? qLive.CommittedRayT() : maxRayLen;

        // Coarse depth-mesh self-intersection guard.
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
                    int2 hp = clamp(int2(huv * screenParams.xy), int2(0, 0), dims - 1);
                    float hitSceneD = raw_depth_at(hp, dims);
                    if (hitSceneD > 1e-6)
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
            else
            {
                hitLive = false;
                liveT = maxRayLen;
            }
        }
    }

    // Stage 2: World-space off-screen cached keyframes (mask 0x02).
    // ALU-first candidate rejection executes BEFORE global DepthTex.Load carving,
    // and bestKfUv is cached in a register so post-trace shading needs zero re-projection.
    bool hitCache = false;
    uint cacheSid = 0;
    float2 bestKfUv = float2(0.0, 0.0);
    if (hasCachedKeyframes && liveT > 0.08)
    {
        float ndr = dot(reflDir, n);
        float bestCacheT = 1e30;
        RayDesc cacheRay = ray;
        cacheRay.TMax = hitLive ? (liveT * 0.85) : liveT;
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> qCache;
        qCache.TraceRayInline(SceneBVH, RAY_FLAG_NONE, 0x02, cacheRay);
        while (qCache.Proceed())
        {
            if (qCache.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
            {
                float t = qCache.CandidateTriangleRayT();
                if (t * ndr < 0.35) continue;

                float3 worldHit = origin + reflDir * t;
                float3 toCam = worldHit - cameraPos.xyz;
                float camDist = sqrt(dot(toCam, toCam));
                if (t < max(0.35, camDist * 0.03)) continue;

                uint sid = qCache.CandidateInstanceID();
                KeyframeData kf = Keyframes[sid];
                if (kf.camPosValid.w < 0.5) continue;

                // Pure-ALU front-face check.
                float3 toKfCam = kf.camPosValid.xyz - worldHit;
                float toKfLenSq = dot(toKfCam, toKfCam);
                float toKfLen = sqrt(toKfLenSq);
                if (toKfLen > 1e-4 && dot(reflDir, toKfCam) > 0.05 * toKfLen) continue;

                // Live-depth free-space carving + live-BLAS priority runs BEFORE kfClip
                // because >98% of keyframe triangles are inside kf's own frustum whereas
                // most Stage 2 candidates are rejected here as live duplicates or carved sky.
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
                        if (liveDepth <= 2e-5 || hitDepth > liveDepth * 1.012 + 0.0002) continue;
                        if (abs(hitDepth - liveDepth) <= liveDepth * 0.14 + 0.0008) continue;
                    }
                }

                // Cached keyframe frustum check + 3rd-person moved-avatar rejection.
                float4 kfClip = mul_rows(kf.vp0, kf.vp1, kf.vp2, kf.vp3, float4(worldHit, 1.0));
                if (kfClip.w <= 1e-5) continue;
                float2 kfNdc = kfClip.xy / kfClip.w;
                float2 kfUv = float2(kfNdc.x * 0.5 + 0.5, 0.5 - kfNdc.y * 0.5);
                if (kfUv.x < 0.01 || kfUv.x > 0.99 || kfUv.y < 0.01 || kfUv.y > 0.99) continue;

                float3 camMovedVec = cameraPos.xyz - kf.camPosValid.xyz;
                if (dot(camMovedVec, camMovedVec) > 2.25 && toKfLen < 16.0
                    && abs(kfUv.x - 0.5) < 0.20 && kfUv.y > 0.28 && kfUv.y < 0.90)
                {
                    continue;
                }

                qCache.CommitNonOpaqueTriangleHit();
                if (t <= bestCacheT)
                {
                    bestCacheT = t;
                    bestKfUv = kfUv;
                }
            }
        }
        if (qCache.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            hitCache = true;
            cacheSid = qCache.CommittedInstanceID();
        }
    }

    float3 reflColour = float3(0.0, 0.0, 0.0);
    float reflConfidence = 0.0;

    if (hitCache)
    {
        // Note: any hit matching live depth within 4% + 0.0005 was already rejected
        // by the stricter 14% + 0.0008 live-BLAS priority check above, so we shade
        // directly from the winning cached keyframe using its already-computed bestKfUv.
        reflColour = KeyframeColours[NonUniformResourceIndex(cacheSid)].SampleLevel(LinearSampler, bestKfUv, 0).rgb;
        reflConfidence = 0.95;
    }
    else if (hitLive)
    {
        reflColour = ColourTex.SampleLevel(LinearSampler, liveHitUv, 0).rgb;
        reflConfidence = 1.0;
    }
    else
    {
        // Stage 3: Indoor-aware 360-degree completed octahedral environment/sky probe.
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
        // Foreground-only silhouette fade: in reversed-Z, a foreground avatar edge is
        // CLOSER (larger depth) than the floor/sky neighbor behind it. Only attenuate
        // foreground silhouette pixels so the avatar never gets a 1px reflection outline,
        // while floor pixels behind the avatar keep 100% reflection (zero holes!).
        float minNbrD = min(min(dL, dR), min(dU, dD));
        float fgEdge = (depth - minNbrD) / max(depth, 1e-5);
        reflConfidence *= (1.0 - smoothstep(0.10, 0.28, fgEdge));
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

    float dL = raw_depth_at(ipixel + int2(-1, 0), dims);
    float dR = raw_depth_at(ipixel + int2(1, 0), dims);
    float dU = raw_depth_at(ipixel + int2(0, -1), dims);
    float dD = raw_depth_at(ipixel + int2(0, 1), dims);
    float dL2 = (dL > 1e-6 && dR > 1e-6 && abs((dL + dR) - 2.0 * depth) <= 0.008 * depth)
        ? raw_depth_at(ipixel + int2(-2, 0), dims) : 0.0;
    float dR2 = (dL2 > 1e-6) ? raw_depth_at(ipixel + int2(2, 0), dims) : 0.0;
    float dU2 = (dU > 1e-6 && dD > 1e-6 && abs((dU + dD) - 2.0 * depth) <= 0.008 * depth)
        ? raw_depth_at(ipixel + int2(0, -2), dims) : 0.0;
    float dD2 = (dU2 > 1e-6) ? raw_depth_at(ipixel + int2(0, 2), dims) : 0.0;

    float3 n = normal_from_depths(uv, depth, world, viewDir, dL, dR, dU, dD, dL2, dR2, dU2, dD2);
    float originOffset = max(0.04, viewLength * 0.0065);
    float3 origin = world + n * originOffset;

    int reqSamples = (rtParams3.y < 0.5) ? 2 : clamp((int)(rtParams3.y + 0.5), 1, 4);
    int halfSamples = clamp(reqSamples, 1, 2);
    float aoRadius = max(0.05, rtParams.z);

    float occlusion = 0.0;
    float3 bounce = float3(0.0, 0.0, 0.0);
    uint frameIdx = (uint)(rtParams2.w + 0.5);
    uint visitIdx = frameIdx >> 2u;
    float aoTMin = max(0.04, viewLength * 0.005);
    float2 baseXi = sample_xi(uint2(ipixel), visitIdx, 1u);

    for (int s = 0; s < 2; ++s)
    {
        if (s >= halfSamples) break;
        float2 xi = (s == 0) ? baseXi : frac(baseXi + float2(0.5, 0.5));
        float3 hemi = hemisphere_direction(n, xi);

        RayDesc aoRay;
        aoRay.Origin = origin;
        aoRay.Direction = hemi;
        aoRay.TMin = aoTMin;
        aoRay.TMax = aoRadius;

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

// ============================================================================
// SECTION 5: SPECIALIZED LDS-CACHED DENOISE & COMPOSITE PERMUTATIONS
//   DENOISE_MODE 0 = Standalone composite (Refl + GI/AO + Fresnel composite)
//   DENOISE_MODE 1 = Reflection layer export (RAYTRACE / qUINT_ssr only)
//   DENOISE_MODE 2 = GI/AO layer export (RAYTRACE_GI only)
//   DENOISE_MODE 3 = Both reflection + GI/AO layer exports
// ============================================================================
#elif defined(DENOISE_PASS)

#ifndef DENOISE_MODE
#define DENOISE_MODE 0
#endif

#define DENOISE_LAYER_ONLY (DENOISE_MODE != 0)
#define DENOISE_WANT_REFL  (DENOISE_MODE == 0 || DENOISE_MODE == 1 || DENOISE_MODE == 3)
#define DENOISE_WANT_GIAO  (DENOISE_MODE == 0 || DENOISE_MODE == 2 || DENOISE_MODE == 3)

#if DENOISE_WANT_REFL
groupshared float sDepth[10][10];
groupshared float4 sRawRefl[10][10];
#endif
#if !DENOISE_LAYER_ONLY
groupshared float3 sWorld[10][10];
#endif
#if DENOISE_WANT_GIAO
// 7x7 cooperative half-res GI/AO + depth tile (980 B LDS): reduces 3x3 bilateral
// upsample global fetches from 1,152/tile down to 98/tile (11.75x fewer!).
groupshared float4 sRawGiAo[7][7];
groupshared float sGiDepth[7][7];
#endif

[numthreads(8, 8, 1)]
void DenoiseAndComposite(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    int2 dims = int2(screenParams.x, screenParams.y);
    uint flat = gtid.y * 8u + gtid.x;
    uint frameMod4 = (uint)(cacheParams.w + 0.5) & 3u;

#if DENOISE_WANT_REFL
    int2 tileOrigin = int2(gid.xy * 8u) - int2(1, 1);
    {
        uint ly = flat / 10u;
        uint lx = flat - ly * 10u;
        int2 sp = clamp(tileOrigin + int2((int)lx, (int)ly), int2(0, 0), dims - 1);
        float d = raw_depth_at(sp, dims);
        sDepth[ly][lx] = d;
#if !DENOISE_LAYER_ONLY
        sWorld[ly][lx] = (d > 1e-6) ? unproject_uv((float2(sp) + 0.5) * screenParams.zw, d) : float3(0.0, 0.0, 0.0);
#endif
        sRawRefl[ly][lx] = RawReflTex.Load(int3(sp, 0));
    }
    uint flat2 = flat + 64u;
    if (flat2 < 100u)
    {
        uint ly = flat2 / 10u;
        uint lx = flat2 - ly * 10u;
        int2 sp = clamp(tileOrigin + int2((int)lx, (int)ly), int2(0, 0), dims - 1);
        float d = raw_depth_at(sp, dims);
        sDepth[ly][lx] = d;
#if !DENOISE_LAYER_ONLY
        sWorld[ly][lx] = (d > 1e-6) ? unproject_uv((float2(sp) + 0.5) * screenParams.zw, d) : float3(0.0, 0.0, 0.0);
#endif
        sRawRefl[ly][lx] = RawReflTex.Load(int3(sp, 0));
    }
#endif

#if DENOISE_WANT_GIAO
    static const int2 kBayerI[4] = {
        int2(0, 0), int2(1, 1), int2(1, 0), int2(0, 1)
    };
    int2 bayerOff = kBayerI[frameMod4];
    int2 giMax = int2(((dims.x + 1) >> 1) - 1, ((dims.y + 1) >> 1) - 1);
    int2 giTileOrigin = int2(gid.xy * 4u) - int2(1, 1);
    if (flat < 49u)
    {
        uint gy = flat / 7u;
        uint gx = flat - gy * 7u;
        int2 hp = clamp(giTileOrigin + int2((int)gx, (int)gy), int2(0, 0), giMax);
        int2 fullSrc = clamp(hp * 2 + bayerOff, int2(0, 0), dims - 1);
        sGiDepth[gy][gx] = raw_depth_at(fullSrc, dims);
        sRawGiAo[gy][gx] = RawGiAoTex.Load(int3(hp, 0));
    }
#endif

    GroupMemoryBarrierWithGroupSync();

    if ((int)id.x >= dims.x || (int)id.y >= dims.y) return;

    int2 pixel = int2(id.xy);
    float2 uv = (float2(pixel) + 0.5) * screenParams.zw;

#if DENOISE_WANT_REFL
    uint cx = gtid.x + 1u;
    uint cy = gtid.y + 1u;
    float depth = sDepth[cy][cx];
#else
    float depth = raw_depth_at(pixel, dims);
#endif
    PrevDepthWrite[pixel] = depth;

    if (depth <= 1e-6)
    {
#if !DENOISE_LAYER_ONLY
        float3 base = ColourTex.Load(int3(pixel, 0)).rgb;
        OutputUav[pixel] = float4(base, 1.0);
#else
#if DENOISE_WANT_REFL
        OutputUav[pixel] = float4(0.0, 0.0, 0.0, 0.0);
#endif
#if DENOISE_WANT_GIAO
        GiAoLayerOut[pixel] = float4(0.0, 0.0, 0.0, 1.0);
#endif
#endif
#if DENOISE_WANT_REFL
        HistReflWrite[pixel] = float4(0.0, 0.0, 0.0, 0.0);
#endif
#if DENOISE_WANT_GIAO
        HistGiAoWrite[pixel] = float4(0.0, 0.0, 0.0, 1.0);
#endif
        return;
    }

    float invDepth = 1.0 / max(depth, 1e-5);

#if DENOISE_WANT_REFL
    float roughness = DENOISE_LAYER_ONLY ? 0.0 : saturate(rtParams.y);
    float4 filtRefl = float4(0.0, 0.0, 0.0, 0.0);
    float3 reflM1 = float3(0.0, 0.0, 0.0);
    float3 reflM2 = float3(0.0, 0.0, 0.0);
    float reflStatCount = 0.0;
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
        float nbrBlendScale = lerp(0.55, 1.0, saturate(roughness * 3.0));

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
                    cleanRgb = nbrColorSum / nbrColorWSum;
                }
            }
        }
        // Inpaint isolated reflection holes on smooth same-depth surfaces from valid
        // neighbors so floors around avatar silhouettes never show dark gaps.
        if (cleanA < 0.05 && nbrHitCount >= 1 && nbrColorWSum > 1e-4)
        {
            cleanRgb = nbrColorSum / nbrColorWSum;
            cleanA = saturate(nbrAlphaSum / max(nbrAlphaWSum, 1e-4));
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
#endif

#if DENOISE_WANT_GIAO
    float4 filtGiAo = float4(0.0, 0.0, 0.0, 1.0);
    float4 giMean = float4(0.0, 0.0, 0.0, 1.0);
    float4 giStd = float4(0.0, 0.0, 0.0, 0.0);
    {
        float2 giCoord = float2(pixel - bayerOff) * 0.5;
        int2 giCenter = int2(floor(giCoord + 0.5));
        int2 giLocalCenter = giCenter - giTileOrigin;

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
                int2 lpos = giLocalCenter + int2(gx, gy);
                float hd = sGiDepth[lpos.y][lpos.x];
                float4 g = sRawGiAo[lpos.y][lpos.x];
                float relDiff = (hd > 1e-6) ? (abs(hd - depth) * invDepth) : 10.0;
                if (relDiff < bestGiDiff)
                {
                    bestGiDiff = relDiff;
                    fallbackGiAo = g;
                }
                if (hd <= 1e-6 || relDiff > 0.07) continue;
                int2 hp = clamp(giCenter + int2(gx, gy), int2(0, 0), giMax);
                int2 fullSrc = clamp(hp * 2 + bayerOff, int2(0, 0), dims - 1);
                float2 delta = float2(pixel - fullSrc);
                // Combined single exp() instead of exp(a)*exp(b).
                float w = exp(-dot(delta, delta) * 0.09 - relDiff * 40.0);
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
#endif

    // --- 3. Hit-Aware Motion-Vector Temporal Accumulation ---
#if DENOISE_WANT_REFL
    float4 finalRefl = filtRefl;
#endif
#if DENOISE_WANT_GIAO
    float4 finalGiAo = filtGiAo;
#endif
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

#if DENOISE_WANT_REFL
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
                            finalRefl.rgb = hRefl.rgb;
                        }
                    }
                }
#endif

#if DENOISE_WANT_GIAO
                {
                    float4 hGiAo = HistGiAoRead.SampleLevel(LinearSampler, prevUV, 0);
                    if (hGiAo.r == hGiAo.r)
                    {
                        float4 giExtent = max(giStd * 1.85, float4(0.05, 0.05, 0.05, 0.14));
                        float4 clampedGiAo = clamp(hGiAo, giMean - giExtent, giMean + giExtent);
                        finalGiAo = lerp(filtGiAo, clampedGiAo, min(0.94, baseBlend + 0.08 * motionAtten * depthConf));
                    }
                }
#endif
            }
        }
    }

#if DENOISE_WANT_REFL
    HistReflWrite[pixel] = max(finalRefl, float4(0.0, 0.0, 0.0, 0.0));
#endif
#if DENOISE_WANT_GIAO
    HistGiAoWrite[pixel] = max(finalGiAo, float4(0.0, 0.0, 0.0, 0.0));
#endif

#if DENOISE_LAYER_ONLY
#if DENOISE_WANT_REFL
    {
        // Full 8-neighbor foreground-only silhouette fade (zero extra texture loads via LDS):
        // in reversed-Z, a foreground edge pixel (avatar or cube) is CLOSER (larger depth)
        // than any neighbor behind it. Fading only the foreground side eliminates the 1px
        // bright outline on both cardinal and diagonal edges (even against close cubes)
        // while keeping 100% reflection on background floor pixels (zero holes).
        float dL  = sDepth[cy][cx - 1u];
        float dR  = sDepth[cy][cx + 1u];
        float dU  = sDepth[cy - 1u][cx];
        float dD  = sDepth[cy + 1u][cx];
        float dUL = sDepth[cy - 1u][cx - 1u];
        float dUR = sDepth[cy - 1u][cx + 1u];
        float dDL = sDepth[cy + 1u][cx - 1u];
        float dDR = sDepth[cy + 1u][cx + 1u];
        float minNbrD = min(min(min(dL, dR), min(dU, dD)), min(min(dUL, dUR), min(dDL, dDR)));
        float fgEdge = (depth - minNbrD) * invDepth;
        float silFade = 1.0 - smoothstep(0.025, 0.08, fgEdge);
        float alpha = saturate(finalRefl.a) * silFade;
        if (alpha < 0.02) alpha = 0.0;
        OutputUav[pixel] = float4(saturate(finalRefl.rgb) * alpha, alpha);
    }
#endif
#if DENOISE_WANT_GIAO
    GiAoLayerOut[pixel] = float4(saturate(finalGiAo.rgb), saturate(finalGiAo.a));
#endif
#else
    // --- 4. Physical Energy-Conserving Composite onto Unblurred Live Colour ---
    float3 base = ColourTex.Load(int3(pixel, 0)).rgb;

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
#endif
}

#endif
