#include "MSRayTracing.h"
#include "MSRayTracingDxil.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace prismshade::windows {

namespace {

// Shader-visible CBV_SRV_UAV descriptor heap layout (52 slots per frame):
//   0..13  DXR SRV table (t0..t13): Colour, Depth, Motion, TLAS, SkyProbeResolved, VoxelGrid, KeyframeColours[0..7]
//   14..15 DXR UAV table (u0..u1):  RawRefl, RawGiAo
//   16..23 Compute SRV table A (t0..t7): Colour, Depth, Motion, RawRefl, RawGiAo, HistReflR, HistGiAoR, PrevDepthR
//   24..28 Compute UAV table A (u0..u4): LiveVertex, LiveIndex, SkyProbeUav, VoxelGridUav, (pad)
//   29..33 Compute UAV table B (u0..u4): OutputUav, HistReflW, HistGiAoW, PrevDepthW, GiAoLayerOut
//   34..38 Compute UAV table C (u0..u4): KeyframeCopyDestUav, (pad x4)
//   39..43 Compute UAV table D (u0..u4): SkyProbeResolvedUav, (pad x4)
//   44..51 Compute SRV table B (t0..t7): Colour, Depth, Motion, SkyProbeRaw, (pad x4)
constexpr UINT kDescriptorsPerFrame = 52;
constexpr UINT kDescriptorCount = kDescriptorsPerFrame * RayTracingRenderer::kUploadFrames;
constexpr UINT kSlotRtSrvBase = 0;
constexpr UINT kSlotRtColour = 0;
constexpr UINT kSlotRtDepth = 1;
constexpr UINT kSlotRtMotion = 2;
constexpr UINT kSlotRtTlas = 3;
constexpr UINT kSlotRtSkyProbe = 4;
constexpr UINT kSlotRtVoxelGrid = 5;
constexpr UINT kSlotRtKeyframeBase = 6;  // 6..13
constexpr UINT kSlotRtUavBase = 14;
constexpr UINT kSlotRtRawReflUav = 14;
constexpr UINT kSlotRtRawGiAoUav = 15;

constexpr UINT kSlotCsSrvBase = 16;
constexpr UINT kSlotCsColour = 16;
constexpr UINT kSlotCsDepth = 17;
constexpr UINT kSlotCsMotion = 18;
constexpr UINT kSlotCsRawRefl = 19;
constexpr UINT kSlotCsRawGiAo = 20;
constexpr UINT kSlotCsHistReflR = 21;
constexpr UINT kSlotCsHistGiAoR = 22;
constexpr UINT kSlotCsPrevDepthR = 23;

constexpr UINT kSlotCsUavGeomBase = 24;
constexpr UINT kSlotCsVertexUav = 24;
constexpr UINT kSlotCsIndexUav = 25;
constexpr UINT kSlotCsSkyProbeUav = 26;
constexpr UINT kSlotCsVoxelGridUav = 27;

constexpr UINT kSlotCsUavDenoiseBase = 29;
constexpr UINT kSlotCsOutputUav = 29;
constexpr UINT kSlotCsHistReflW = 30;
constexpr UINT kSlotCsHistGiAoW = 31;
constexpr UINT kSlotCsPrevDepthW = 32;
constexpr UINT kSlotCsGiOutUav = 33;

constexpr UINT kSlotCsUavCopyBase = 34;
constexpr UINT kSlotCsKeyframeCopyUav = 34;

constexpr UINT kSlotCsUavSkyResolveBase = 39;
constexpr UINT kSlotCsSrvSkyResolveBase = 44;

// 320x180 world-space depth mesh: 2.25x faster BLAS builds and smaller L2 BVH
// footprint while shading still samples full-res ColourTex / half-res keyframes.
constexpr UINT kMaxGridWidth = 320;
constexpr UINT kMaxGridHeight = 180;
constexpr UINT kSkyProbeSize = 256;
constexpr UINT kVoxelX = 64;
constexpr UINT kVoxelY = 32;
constexpr UINT kVoxelZ = 64;
constexpr float kVoxelSize = 3.0f;

// Runtime-compiled compute passes (cs_5_0) sharing computeRoot_:
//   1. BuildVertices / BuildIndices: reconstruct world-space mesh with strict
//      depth-discontinuity culling (eliminates rubber-sheet artifacts).
//   2. CopyKeyframeColour: captures half-res colour for persistent keyframes.
//   3. ClearWorldCache / UpdateSkyProbe / InjectVoxels / ScrollClearVoxels:
//      maintains the persistent 360-degree sky probe and toroidal 3D voxel grid.
//   4. DenoiseAndComposite: 3x3 edge-aware normal/depth bilateral filter +
//      motion-vector temporal accumulation with neighborhood clamping +
//      physical energy-conserving composite onto unblurred live ColourTex.
const char *kComputePassesSource = R"(
Texture2D<float4> ColourTex : register(t0);
Texture2D<float> DepthTex : register(t1);
Texture2D<float2> MotionTex : register(t2);
Texture2D<float4> RawReflTex : register(t3);
Texture2D<float4> RawGiAoTex : register(t4);
Texture2D<float4> HistReflRead : register(t5);
Texture2D<float4> HistGiAoRead : register(t6);
Texture2D<float> PrevDepthRead : register(t7);

RWStructuredBuffer<float4> Vertices : register(u0);
RWStructuredBuffer<uint> Indices : register(u1);
RWTexture2D<float4> SkyProbeUav : register(u2);
RWTexture3D<float4> VoxelGridUav : register(u3);

SamplerState LinearSampler : register(s0);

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
    float4 cameraPos;
    float4 gridParams;
    float4 rtParams;
    float4 rtParams2;
    float4 rtParams3;
    float4 screenParams;
    float4 voxelOrigin;
    float4 cacheParams;
};

cbuffer ScrollParams : register(b1)
{
    int4 scrollDelta;      // xyz = signed voxel cell delta
    int4 newCellOrigin;    // xyz = new integer voxel origin
};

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

float3 unproject(float2 uv, float depth)
{
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 h = mul_rows(invVP0, invVP1, invVP2, invVP3, float4(ndc, depth, 1.0));
    if (!(h.w > 1e-6) || !(h.w < 1e6)) return float3(0.0, 0.0, 0.0);
    return h.xyz / h.w;
}

float corner_depth(uint2 vertex, uint gw, uint gh, uint dw, uint dh)
{
    float2 uv = (float2(vertex) + 0.5) / float2(gw, gh);
    int2 pix = clamp(int2(uv * float2(dw, dh)), int2(0, 0), int2((int)dw - 1, (int)dh - 1));
    return raw_depth_at(pix, int2(dw, dh));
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

[numthreads(8, 8, 1)]
void BuildVertices(uint3 id : SV_DispatchThreadID)
{
    uint gw = (uint)gridParams.x;
    uint gh = (uint)gridParams.y;
    if (id.x >= gw || id.y >= gh) return;
    uint dw = (uint)gridParams.z;
    uint dh = (uint)gridParams.w;
    float depth = corner_depth(id.xy, gw, gh, dw, dh);
    float3 world = float3(0.0, 0.0, 0.0);
    float valid = 0.0;
    if (depth > 1e-6)
    {
        float2 uv = (float2(id.xy) + 0.5) / float2(gw, gh);
        float3 p = unproject(uv, depth);
        if (p.x == p.x && p.y == p.y && p.z == p.z && dot(p, p) < 1e12)
        {
            world = p;
            valid = 1.0;
        }
    }
    Vertices[id.y * gw + id.x] = float4(world, valid);
}

[numthreads(8, 8, 1)]
void BuildIndices(uint3 id : SV_DispatchThreadID)
{
    uint gw = (uint)gridParams.x;
    uint gh = (uint)gridParams.y;
    if (id.x >= gw - 1 || id.y >= gh - 1) return;
    uint dw = (uint)gridParams.z;
    uint dh = (uint)gridParams.w;
    uint v00 = id.y * gw + id.x;
    uint v10 = v00 + 1;
    uint v01 = v00 + gw;
    uint v11 = v01 + 1;
    float d00 = corner_depth(uint2(id.x, id.y), gw, gh, dw, dh);
    float d10 = corner_depth(uint2(id.x + 1, id.y), gw, gh, dw, dh);
    float d01 = corner_depth(uint2(id.x, id.y + 1), gw, gh, dw, dh);
    float d11 = corner_depth(uint2(id.x + 1, id.y + 1), gw, gh, dw, dh);
    uint outIndex = (id.y * (gw - 1) + id.x) * 6;
    bool valid = d00 > 1e-6 && d10 > 1e-6 && d01 > 1e-6 && d11 > 1e-6;
    if (valid)
    {
        float w00 = 1.0 / d00;
        float w10 = 1.0 / d10;
        float w01 = 1.0 / d01;
        float w11 = 1.0 / d11;
        float minView = min(min(w00, w10), min(w01, w11));
        float maxView = max(max(w00, w10), max(w01, w11));
        // Tight discontinuity cutoff eliminates rubber-sheet vertical ribbons
        // connecting foreground avatars/hair/limbs to background walls and floor,
        // while keeping grazing walls and floors crack-free.
        valid = maxView <= minView * 1.12 + 0.12;
    }
    if (valid)
    {
        Indices[outIndex + 0] = v00;
        Indices[outIndex + 1] = v10;
        Indices[outIndex + 2] = v01;
        Indices[outIndex + 3] = v10;
        Indices[outIndex + 4] = v11;
        Indices[outIndex + 5] = v01;
    }
    else
    {
        Indices[outIndex + 0] = 0;
        Indices[outIndex + 1] = 0;
        Indices[outIndex + 2] = 0;
        Indices[outIndex + 3] = 0;
        Indices[outIndex + 4] = 0;
        Indices[outIndex + 5] = 0;
    }
}

[numthreads(8, 8, 1)]
void ClearWorldCache(uint3 id : SV_DispatchThreadID)
{
    uint skySize = (uint)cacheParams.z;
    if (id.x < skySize && id.y < skySize && id.z == 0)
    {
        SkyProbeUav[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
    }
    if (id.x < 64 && id.y < 32)
    {
        for (uint z = 0; z < 64; ++z)
        {
            VoxelGridUav[uint3(id.x, id.y, z)] = float4(0.0, 0.0, 0.0, 0.0);
        }
    }
}

[numthreads(8, 8, 1)]
void UpdateSkyProbe(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 96 || id.y >= 54) return;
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

    // Signed-alpha upper-hemisphere environment probe (R16G16B16A16_FLOAT):
    //   a > 0  -> true open sky (reverse-Z depth <= 2e-5, above horizon)
    //   a < 0  -> solid indoor ceiling / upper wall (depth > 2e-5, dir.y > 0.22, dist > 4.5 studs)
    //   rgb    -> col * abs(a)
    // This lets CompleteSkyProbe distinguish closed indoor rooms from open sky
    // immediately so stale outdoor blue sky never floods indoor floors.
    if (d <= 2e-5)
    {
        // Ignore below-horizon skybox leaks seen through floor cracks or under maps.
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

    // Solid overhead geometry (indoor ceiling / upper walls): overwrite stale
    // sky directions with negative-alpha room ceiling radiance.
    if (dir.y <= 0.22) return;
    float3 world = unproject(uv, d);
    float3 toWorld = world - cameraPos.xyz;
    if (!(world.x == world.x) || dot(toWorld, toWorld) < 20.25) return;  // skip < 4.5 studs (player head/hat)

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
                // Quickly erode stale outdoor sky when solid overhead geometry now occupies this direction.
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

[numthreads(8, 8, 1)]
void InjectVoxels(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 64 || id.y >= 36) return;
    float2 jitter = frac(float2(rtParams2.w * 0.618034 + 0.13, rtParams2.w * 0.381966 + 0.29));
    float2 uv = (float2(id.xy) + jitter) / float2(64.0, 36.0);
    int2 dims = int2(screenParams.x, screenParams.y);
    int2 pix = clamp(int2(uv * screenParams.xy), int2(0, 0), dims - 1);
    float d = raw_depth_at(pix, dims);
    if (d <= 1e-6) return;

    float3 world = unproject(uv, d);
    if (!(world.x == world.x) || dot(world, world) > 1e12) return;

    float voxelSize = max(0.5, voxelOrigin.w);
    float3 gridExtent = float3(64.0, 32.0, 64.0) * voxelSize;
    float3 halfExtent = gridExtent * 0.5;
    if (any(world < voxelOrigin.xyz - halfExtent) || any(world >= voxelOrigin.xyz + halfExtent))
    {
        return;
    }

    int3 cellI = (int3)floor(world / voxelSize);
    uint3 cell = uint3((cellI.x & 63), (cellI.y & 31), (cellI.z & 63));
    float3 col = ColourTex.Load(int3(pix, 0)).rgb;
    float4 prev = VoxelGridUav[cell];
    float3 prevCol = prev.a > 0.001 ? (prev.rgb / prev.a) : col;
    float3 nextCol = lerp(prevCol, col, 0.28);
    float nextA = saturate(prev.a * 0.85 + 0.35);
    VoxelGridUav[cell] = float4(nextCol * nextA, nextA);
}

[numthreads(4, 4, 4)]
void ScrollClearVoxels(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 64 || id.y >= 32 || id.z >= 64) return;
    // Map toroidal cell id to relative offset in [-half, half) around newCellOrigin.
    int3 dims = int3(64, 32, 64);
    int3 rel = ((int3)id - newCellOrigin.xyz) & (dims - 1);
    if (rel.x >= 32) rel.x -= 64;
    if (rel.y >= 16) rel.y -= 32;
    if (rel.z >= 32) rel.z -= 64;

    bool enteredX = (scrollDelta.x > 0 && rel.x >= 32 - scrollDelta.x)
        || (scrollDelta.x < 0 && rel.x < -32 - scrollDelta.x);
    bool enteredY = (scrollDelta.y > 0 && rel.y >= 16 - scrollDelta.y)
        || (scrollDelta.y < 0 && rel.y < -16 - scrollDelta.y);
    bool enteredZ = (scrollDelta.z > 0 && rel.z >= 32 - scrollDelta.z)
        || (scrollDelta.z < 0 && rel.z < -32 - scrollDelta.z);
    if (enteredX || enteredY || enteredZ)
    {
        VoxelGridUav[id] = float4(0.0, 0.0, 0.0, 0.0);
    }
}
)";

// Separate lightweight shaders using u0 = RWTexture2D<float4>:
//   1. CopyKeyframeColour: captures half-res colour for persistent keyframes.
//   2. CompleteSkyProbe: fills unobserved upper-sky / behind-camera directions in
//      the 256x256 360-degree octahedral sky probe seamlessly from observed sky
//      (with zero top-of-frustum cutoff and zero fake sky in closed indoor rooms).
const char *kCopyKeyframeSource = R"(
Texture2D<float4> ColourTex : register(t0);
Texture2D<float4> SkyProbeRaw : register(t3);
RWTexture2D<float4> OutputUav : register(u0);
SamplerState LinearSampler : register(s0);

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
    float4 cameraPos;
    float4 gridParams;
    float4 rtParams;
    float4 rtParams2;
    float4 rtParams3;
    float4 screenParams;
    float4 voxelOrigin;
    float4 cacheParams;
};

float4 mul_rows(float4 r0, float4 r1, float4 r2, float4 r3, float4 v)
{
    return float4(dot(r0, v), dot(r1, v), dot(r2, v), dot(r3, v));
}

float2 oct_encode_sky(float3 dir)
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

float3 oct_decode_sky(float2 uv)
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

float4 sample_arc(float2 az, float2 azPerp, float elev, float spread)
{
    float e = clamp(elev, -0.05, 0.995);
    float r = sqrt(max(0.0, 1.0 - e * e));
    float2 aL = normalize(az - azPerp * spread);
    float2 aR = normalize(az + azPerp * spread);
    float4 sC = SkyProbeRaw.SampleLevel(LinearSampler, oct_encode_sky(float3(az.x * r, e, az.y * r)), 0);
    float4 sL = SkyProbeRaw.SampleLevel(LinearSampler, oct_encode_sky(float3(aL.x * r, e, aL.y * r)), 0);
    float4 sR = SkyProbeRaw.SampleLevel(LinearSampler, oct_encode_sky(float3(aR.x * r, e, aR.y * r)), 0);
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
    float3 dir = oct_decode_sky(uv);
    // TraceReflections only samples SkyProbeTex for upward/horizon rays (dir.y > -0.05).
    if (dir.y < -0.12)
    {
        OutputUav[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float2 horiz = dir.xz;
    float azLen = length(horiz);
    float2 az = (azLen > 1e-4) ? (horiz / azLen) : float2(0.0, -1.0);
    float2 azPerp = float2(-az.y, az.x);
    float targetE = max(dir.y, 0.02);
    float poleBlend = smoothstep(0.70, 0.96, dir.y);

    // Inspect the 12-azimuth x 4-elevation hemisphere ring to separate open outdoor
    // sky (positive alpha) from solid indoor ceilings/upper walls (negative alpha).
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
    float skyGlobalW = 0.0;
    float skyFwdW = 0.0;
    float3 ceilRingColSum = float3(0.0, 0.0, 0.0);
    float ceilRingWSum = 0.0;
    float ceilGlobalW = 0.0;
    float ceilFwdW = 0.0;
    float desiredE = min(targetE, 0.50);

    // Derive horizontal forward azimuth of the live camera so walking from a 360-deg
    // outdoor vista into an indoor room detects the overhead ceiling immediately
    // without requiring the player to spin around inside the room first.
    float4 camFwdH = mul_rows(invVP0, invVP1, invVP2, invVP3, float4(0.0, 0.0, 0.0, 1.0));
    float2 camFwdAz = camFwdH.xz;
    float camFwdAzLen = length(camFwdAz);
    bool haveFwdAz = (camFwdAzLen > 1e-4);
    if (haveFwdAz) camFwdAz /= camFwdAzLen;

    [loop]
    for (int ei = 0; ei < 4; ++ei)
    {
        float e = kRingElev[ei];
        float r = sqrt(max(0.0, 1.0 - e * e));
        float elevW = exp(-abs(e - desiredE) * 3.2);
        [unroll]
        for (int ai = 0; ai < 12; ++ai)
        {
            float2 ra = kRingAz[ai];
            float4 s = SkyProbeRaw.SampleLevel(LinearSampler, oct_encode_sky(float3(ra.x * r, e, ra.y * r)), 0);
            float azMatch = saturate(dot(ra, az) * 0.5 + 0.5);
            float azW = lerp(0.18 + 0.82 * (azMatch * azMatch), 1.0, poleBlend);
            bool inFwdCone = haveFwdAz && (dot(ra, camFwdAz) > 0.25);
            if (s.a > 0.04)
            {
                float w = s.a * elevW * azW;
                skyRingColSum += (s.rgb / max(s.a, 1e-4)) * w;
                skyRingESum += e * w;
                skyRingWSum += w;
                if (e >= 0.18)
                {
                    skyGlobalW += s.a;
                    if (inFwdCone) skyFwdW += s.a;
                }
            }
            else if (s.a < -0.04)
            {
                float absA = -s.a;
                float w = absA * elevW * azW;
                ceilRingColSum += (s.rgb / max(absA, 1e-4)) * w;
                ceilRingWSum += w;
                if (e >= 0.18)
                {
                    ceilGlobalW += absA;
                    if (inFwdCone) ceilFwdW += absA;
                }
            }
        }
    }

    // Determine whether the camera is currently inside a roofed indoor room.
    // Whenever solid overhead geometry dominates either the full upper dome or
    // the forward upper cone, suppress stale positive outdoor sky (even zenith)
    // and reflect the actual room ceiling ambience instead.
    float ceilRatioGlobal = ceilGlobalW / max(ceilGlobalW + skyGlobalW, 1e-4);
    float ceilRatioFwd = (ceilFwdW > 0.45) ? (ceilFwdW / max(ceilFwdW + skyFwdW, 1e-4)) : 0.0;
    float ceilRatio = max(ceilRatioGlobal, ceilRatioFwd);
    float indoorFactor = (ceilGlobalW > 0.25) ? smoothstep(0.45, 0.78, ceilRatio) : 0.0;

    float4 direct = SkyProbeRaw.Load(int3(id.xy, 0));
    if (abs(direct.a) < 0.20)
    {
        float4 filtered = SkyProbeRaw.SampleLevel(LinearSampler, uv, 0);
        if (abs(filtered.a) > abs(direct.a)) direct = filtered;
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
        // Soft indoor ceiling reflection (never bright outdoor sky; leaves real
        // Stage 1/2 geometry sharp while keeping look-down floors clean and natural).
        OutputUav[id.xy] = float4(max(ceilCol, float3(0.0, 0.0, 0.0)), 0.55);
        return;
    }

    // Outdoors (or open sky dominant): preserve crisp direct sky and seamless
    // above-frustum sky extrapolation.
    if (direct.a >= 0.85)
    {
        OutputUav[id.xy] = float4(direct.rgb / direct.a, 1.0);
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
        extrapCol *= lerp(float3(1.0, 1.0, 1.0), float3(0.76, 0.78, 0.88), above * 0.60);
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
)";

D3D12_RESOURCE_BARRIER transition_barrier(ID3D12Resource *resource,
   D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   D3D12_RESOURCE_BARRIER barrier{};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
   barrier.Transition.pResource = resource;
   barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
   barrier.Transition.StateBefore = before;
   barrier.Transition.StateAfter = after;
   return barrier;
}

D3D12_RESOURCE_BARRIER uav_barrier(ID3D12Resource *resource)
{
   D3D12_RESOURCE_BARRIER barrier{};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
   barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
   barrier.UAV.pResource = resource;
   return barrier;
}

void push_transition(D3D12_RESOURCE_BARRIER *barriers, UINT &count, ID3D12Resource *resource,
   D3D12_RESOURCE_STATES &state, D3D12_RESOURCE_STATES after)
{
   if (state == after || resource == nullptr) return;
   barriers[count++] = transition_barrier(resource, state, after);
   state = after;
}

void emit_transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
   D3D12_RESOURCE_STATES &state, D3D12_RESOURCE_STATES after)
{
   if (state == after || resource == nullptr) return;
   D3D12_RESOURCE_BARRIER barrier = transition_barrier(resource, state, after);
   list->ResourceBarrier(1, &barrier);
   state = after;
}

bool create_buffer(ID3D12Device *device, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
   D3D12_RESOURCE_STATES state, D3D12_HEAP_TYPE heapType,
   Microsoft::WRL::ComPtr<ID3D12Resource> &resource)
{
   D3D12_HEAP_PROPERTIES heap{};
   heap.Type = heapType;
   heap.CreationNodeMask = 1;
   heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc{};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   desc.Width = bytes;
   desc.Height = 1;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.Format = DXGI_FORMAT_UNKNOWN;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   desc.Flags = flags;
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      state, nullptr, IID_PPV_ARGS(resource.ReleaseAndGetAddressOf())));
}

bool create_texture2d(ID3D12Device *device, UINT width, UINT height, DXGI_FORMAT format,
   D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
   Microsoft::WRL::ComPtr<ID3D12Resource> &resource)
{
   D3D12_HEAP_PROPERTIES heap{};
   heap.Type = D3D12_HEAP_TYPE_DEFAULT;
   heap.CreationNodeMask = 1;
   heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc{};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc.Width = width;
   desc.Height = height;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
   desc.Flags = flags;
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      state, nullptr, IID_PPV_ARGS(resource.ReleaseAndGetAddressOf())));
}

bool create_texture3d(ID3D12Device *device, UINT width, UINT height, UINT depth, DXGI_FORMAT format,
   D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
   Microsoft::WRL::ComPtr<ID3D12Resource> &resource)
{
   D3D12_HEAP_PROPERTIES heap{};
   heap.Type = D3D12_HEAP_TYPE_DEFAULT;
   heap.CreationNodeMask = 1;
   heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc{};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
   desc.Width = width;
   desc.Height = height;
   desc.DepthOrArraySize = static_cast<UINT16>(depth);
   desc.MipLevels = 1;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
   desc.Flags = flags;
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      state, nullptr, IID_PPV_ARGS(resource.ReleaseAndGetAddressOf())));
}

bool compile_compute(const char *source, const char *entry, Microsoft::WRL::ComPtr<ID3DBlob> &blob,
   std::string *errorOut = nullptr)
{
   Microsoft::WRL::ComPtr<ID3DBlob> errors;
   const HRESULT hr = D3DCompile(source, std::strlen(source), "PrismShade world-space RT compute",
      nullptr, nullptr, entry, "cs_5_0",
      D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
      blob.ReleaseAndGetAddressOf(), errors.GetAddressOf());
   if (FAILED(hr)) {
      if (errorOut != nullptr && errors != nullptr) {
         *errorOut = std::string(static_cast<const char *>(errors->GetBufferPointer()),
            errors->GetBufferSize());
      }
      blob.Reset();
      return false;
   }
   return true;
}

void extract_forward_from_inv_vp(const float invVP[16], const float camPos[3], float outForward[3])
{
   // Unproject screen center (ndc = (0, 0, 0)) -> world far ray direction.
   const float rx = invVP[0 * 4 + 3];
   const float ry = invVP[1 * 4 + 3];
   const float rz = invVP[2 * 4 + 3];
   const float rw = invVP[3 * 4 + 3];
   float fx = 0.0f, fy = 0.0f, fz = -1.0f;
   if (std::fabs(rw) > 1e-6f) {
      fx = rx / rw - camPos[0];
      fy = ry / rw - camPos[1];
      fz = rz / rw - camPos[2];
   } else {
      fx = rx;
      fy = ry;
      fz = rz;
   }
   // If invVP * (0,0,0,1) gives the near point instead, try (0,0,0.5,1) - camPos.
   const float len2 = fx * fx + fy * fy + fz * fz;
   if (len2 < 1e-6f) {
      const float hx = invVP[0 * 4 + 2] * 0.5f + invVP[0 * 4 + 3];
      const float hy = invVP[1 * 4 + 2] * 0.5f + invVP[1 * 4 + 3];
      const float hz = invVP[2 * 4 + 2] * 0.5f + invVP[2 * 4 + 3];
      const float hw = invVP[3 * 4 + 2] * 0.5f + invVP[3 * 4 + 3];
      if (std::fabs(hw) > 1e-6f) {
         fx = hx / hw - camPos[0];
         fy = hy / hw - camPos[1];
         fz = hz / hw - camPos[2];
      }
   }
   const float len = std::sqrt(fx * fx + fy * fy + fz * fz);
   if (len > 1e-5f) {
      outForward[0] = fx / len;
      outForward[1] = fy / len;
      outForward[2] = fz / len;
   } else {
      outForward[0] = 0.0f;
      outForward[1] = 0.0f;
      outForward[2] = -1.0f;
   }
}

struct TraceConstants {
   float invViewProj[16];
   float viewProj[16];
   float cameraPos[4];
   float grid[4];
   float rtParams[4];
   float rtParams2[4];
   float rtParams3[4];
   float screen[4];
   float voxelOrigin[4];
   float cacheParams[4];
};
static_assert(sizeof(TraceConstants) == 256, "TraceConstants size mismatch");

struct KeyframeGpuData {
   float viewProj[16];
   float camPosValid[4];
   float camForwardAge[4];
};
struct KeyframeConstants {
   KeyframeGpuData slots[RayTracingRenderer::kKeyframeSlots];
};
static_assert(sizeof(KeyframeConstants) == 768, "KeyframeConstants size mismatch");

struct ScrollConstants {
   int scrollDelta[4];
   int newCellOrigin[4];
};

}  // namespace

RayTracingRenderer::RayTracingRenderer() = default;

RayTracingRenderer::~RayTracingRenderer()
{
   shutdown();
}

UINT RayTracingRenderer::active_keyframe_count() const
{
   UINT count = 0;
   for (const auto &kf : keyframes_) {
      if (kf.valid) ++count;
   }
   return count;
}

void RayTracingRenderer::invalidate_world_cache()
{
   for (auto &kf : keyframes_) {
      kf.valid = false;
      kf.capturedFrame = 0;
   }
   liveSlot_ = 0;
   lastCaptureFrame_ = 0;
   worldCachesNeedClear_ = true;
   skyProbeResolvedValid_ = false;
   voxelOriginValid_ = false;
   firstFrame_ = true;
}

void RayTracingRenderer::release_pipeline()
{
   traceGiAoPso_.Reset();
   traceReflPso_.Reset();
   denoiseCompositePso_.Reset();
   scrollClearVoxelsPso_.Reset();
   injectVoxelsPso_.Reset();
   completeSkyProbePso_.Reset();
   updateSkyProbePso_.Reset();
   clearWorldCachePso_.Reset();
   copyKeyframePso_.Reset();
   buildIndicesPso_.Reset();
   buildVerticesPso_.Reset();
   rtRoot_.Reset();
   computeRoot_.Reset();
}

void RayTracingRenderer::release_size_resources()
{
   for (auto &kf : keyframes_) {
      kf.vertexBuffer.Reset();
      kf.indexBuffer.Reset();
      kf.blasResult.Reset();
      kf.colourTex.Reset();
      kf.geometryState = D3D12_RESOURCE_STATE_COMMON;
      kf.colourState = D3D12_RESOURCE_STATE_COMMON;
      kf.valid = false;
      kf.capturedFrame = 0;
   }
   blasScratch_.Reset();
   for (UINT f = 0; f < kUploadFrames; ++f) {
      if (instanceBuffer_[f] && instanceBufferMapped_[f] != nullptr) {
         instanceBuffer_[f]->Unmap(0, nullptr);
         instanceBufferMapped_[f] = nullptr;
      }
      instanceBuffer_[f].Reset();
   }
   tlasResult_.Reset();
   tlasScratch_.Reset();
   rawRefl_.Reset();
   rawGiAo_.Reset();
   for (int i = 0; i < 2; ++i) {
      historyRefl_[i].Reset();
      historyGiAo_[i].Reset();
      prevDepth_[i].Reset();
      historyReflState_[i] = D3D12_RESOURCE_STATE_COMMON;
      historyGiAoState_[i] = D3D12_RESOURCE_STATE_COMMON;
      prevDepthState_[i] = D3D12_RESOURCE_STATE_COMMON;
   }
   rawReflState_ = D3D12_RESOURCE_STATE_COMMON;
   rawGiAoState_ = D3D12_RESOURCE_STATE_COMMON;
   liveSlot_ = 0;
   lastCaptureFrame_ = 0;
   width_ = 0;
   height_ = 0;
   reflWidth_ = 0;
   reflHeight_ = 0;
   giWidth_ = 0;
   giHeight_ = 0;
   keyframeWidth_ = 0;
   keyframeHeight_ = 0;
   gridWidth_ = 0;
   gridHeight_ = 0;
   indexCount_ = 0;
   vertexCount_ = 0;
   historyIndex_ = 0;
   firstFrame_ = true;
   sized_ = false;
   reflSized_ = false;
   giSized_ = false;
}

void RayTracingRenderer::shutdown()
{
   release_size_resources();
   dummyUavTex_.Reset();
   dummySrvTex_.Reset();
   skyProbeResolved_.Reset();
   skyProbe_.Reset();
   voxelGrid_.Reset();
   skyProbeResolvedState_ = D3D12_RESOURCE_STATE_COMMON;
   skyProbeState_ = D3D12_RESOURCE_STATE_COMMON;
   voxelGridState_ = D3D12_RESOURCE_STATE_COMMON;
   worldCachesReady_ = false;
   worldCachesNeedClear_ = true;
   skyProbeResolvedValid_ = false;
   voxelOriginValid_ = false;
   for (UINT f = 0; f < kUploadFrames; ++f) {
      if (scrollConstants_[f] && scrollConstantsMapped_[f] != nullptr) {
         scrollConstants_[f]->Unmap(0, nullptr);
         scrollConstantsMapped_[f] = nullptr;
      }
      if (keyframeConstants_[f] && keyframeConstantsMapped_[f] != nullptr) {
         keyframeConstants_[f]->Unmap(0, nullptr);
         keyframeConstantsMapped_[f] = nullptr;
      }
      if (constants_[f] && constantsMapped_[f] != nullptr) {
         constants_[f]->Unmap(0, nullptr);
         constantsMapped_[f] = nullptr;
      }
      scrollConstants_[f].Reset();
      keyframeConstants_[f].Reset();
      constants_[f].Reset();
   }
   heap_.Reset();
   descriptorSize_ = 0;
   release_pipeline();
   device_.Reset();
   available_ = false;
   status_ = "unavailable";
}

bool RayTracingRenderer::initialize(ID3D12Device *device, std::string *reason)
{
   auto fail = [&](const std::string &why) {
      if (reason != nullptr) *reason = why;
      status_ = why;
      return false;
   };
   if (device == nullptr) return fail("no D3D12 device");
   if (FAILED(device->QueryInterface(IID_PPV_ARGS(device_.GetAddressOf())))) {
      return fail("ID3D12Device5 unavailable");
   }
   D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
   if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5)))
       || options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
      return fail("DXR raytracing tier 1.1 (RT Core inline RayQuery) unsupported on this adapter");
   }

   // --- 1. DXR Global Root Signature (t0..t13, u0..u1, b0, b1, s0 clamp, s1 wrap) ---
   {
      D3D12_DESCRIPTOR_RANGE srvRange{};
      srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      srvRange.NumDescriptors = 14;
      srvRange.BaseShaderRegister = 0;
      srvRange.RegisterSpace = 0;
      D3D12_DESCRIPTOR_RANGE uavRange{};
      uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      uavRange.NumDescriptors = 2;
      uavRange.BaseShaderRegister = 0;
      uavRange.RegisterSpace = 0;
      D3D12_ROOT_PARAMETER parameters[4]{};
      parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[0].DescriptorTable.NumDescriptorRanges = 1;
      parameters[0].DescriptorTable.pDescriptorRanges = &srvRange;
      parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[1].DescriptorTable.NumDescriptorRanges = 1;
      parameters[1].DescriptorTable.pDescriptorRanges = &uavRange;
      parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameters[2].Descriptor.ShaderRegister = 0;
      parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameters[3].Descriptor.ShaderRegister = 1;
      parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

      D3D12_STATIC_SAMPLER_DESC samplers[2]{};
      samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
      samplers[0].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      samplers[0].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      samplers[0].MaxAnisotropy = 1;
      samplers[0].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      samplers[0].MaxLOD = D3D12_FLOAT32_MAX;
      samplers[0].ShaderRegister = 0;
      samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

      samplers[1] = samplers[0];
      samplers[1].AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
      samplers[1].AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
      samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
      samplers[1].ShaderRegister = 1;

      D3D12_ROOT_SIGNATURE_DESC desc{};
      desc.NumParameters = 4;
      desc.pParameters = parameters;
      desc.NumStaticSamplers = 2;
      desc.pStaticSamplers = samplers;
      Microsoft::WRL::ComPtr<ID3DBlob> blob, errors;
      if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
             blob.GetAddressOf(), errors.GetAddressOf()))
          || FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(),
             blob->GetBufferSize(), IID_PPV_ARGS(rtRoot_.GetAddressOf())))) {
         return fail("ray tracing global root signature creation failed");
      }
   }

   // --- 2. Shared Compute Root Signature (t0..t7, u0..u4, b0, b1, s0 clamp) ---
   {
      D3D12_DESCRIPTOR_RANGE srvRange{};
      srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      srvRange.NumDescriptors = 8;
      srvRange.BaseShaderRegister = 0;
      D3D12_DESCRIPTOR_RANGE uavRange{};
      uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      uavRange.NumDescriptors = 5;
      uavRange.BaseShaderRegister = 0;
      D3D12_ROOT_PARAMETER parameters[4]{};
      parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[0].DescriptorTable.NumDescriptorRanges = 1;
      parameters[0].DescriptorTable.pDescriptorRanges = &srvRange;
      parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[1].DescriptorTable.NumDescriptorRanges = 1;
      parameters[1].DescriptorTable.pDescriptorRanges = &uavRange;
      parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameters[2].Descriptor.ShaderRegister = 0;
      parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameters[3].Descriptor.ShaderRegister = 1;
      parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

      D3D12_STATIC_SAMPLER_DESC sampler{};
      sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
      sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.MaxAnisotropy = 1;
      sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      sampler.MaxLOD = D3D12_FLOAT32_MAX;
      sampler.ShaderRegister = 0;
      sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

      D3D12_ROOT_SIGNATURE_DESC desc{};
      desc.NumParameters = 4;
      desc.pParameters = parameters;
      desc.NumStaticSamplers = 1;
      desc.pStaticSamplers = &sampler;
      Microsoft::WRL::ComPtr<ID3DBlob> blob, errors;
      if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
             blob.GetAddressOf(), errors.GetAddressOf()))
          || FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(),
             blob->GetBufferSize(), IID_PPV_ARGS(computeRoot_.GetAddressOf())))) {
         return fail("ray tracing compute root signature creation failed");
      }
   }

   // --- 3. Compile & create compute PSOs ---
   auto make_cs = [&](const char *source, const char *entry,
                      Microsoft::WRL::ComPtr<ID3D12PipelineState> &pso) -> bool {
      Microsoft::WRL::ComPtr<ID3DBlob> blob;
      std::string err;
      if (!compile_compute(source, entry, blob, &err)) {
         status_ = std::string("compute compile failed (") + entry + "): " + err;
         return false;
      }
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
      desc.pRootSignature = computeRoot_.Get();
      desc.CS = {blob->GetBufferPointer(), blob->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.ReleaseAndGetAddressOf())))) {
         status_ = std::string("compute PSO creation failed (") + entry + ")";
         return false;
      }
      return true;
   };
   if (!make_cs(kComputePassesSource, "BuildVertices", buildVerticesPso_)
       || !make_cs(kComputePassesSource, "BuildIndices", buildIndicesPso_)
       || !make_cs(kComputePassesSource, "ClearWorldCache", clearWorldCachePso_)
       || !make_cs(kComputePassesSource, "UpdateSkyProbe", updateSkyProbePso_)
       || !make_cs(kComputePassesSource, "InjectVoxels", injectVoxelsPso_)
       || !make_cs(kComputePassesSource, "ScrollClearVoxels", scrollClearVoxelsPso_)
       || !make_cs(kCopyKeyframeSource, "CopyKeyframeColour", copyKeyframePso_)
       || !make_cs(kCopyKeyframeSource, "CompleteSkyProbe", completeSkyProbePso_)) {
      if (reason != nullptr) *reason = status_;
      return false;
   }

   // --- 4. DXR 1.1 Inline RayQuery & LDS Denoise Compute PSOs (SM 6.5 DXIL) ---
   auto make_dxil_cs = [&](ID3D12RootSignature *rootSig, const unsigned char *dxil, std::size_t bytes,
                           const char *label, Microsoft::WRL::ComPtr<ID3D12PipelineState> &pso) -> bool {
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
      desc.pRootSignature = rootSig;
      desc.CS = {dxil, bytes};
      if (FAILED(device_->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.ReleaseAndGetAddressOf())))) {
         status_ = std::string("DXR 1.1 compute PSO creation failed (") + label + ")";
         return false;
      }
      return true;
   };
   if (!make_dxil_cs(rtRoot_.Get(), kTraceReflectionsDxil, kTraceReflectionsDxilSize,
          "TraceReflections", traceReflPso_)
       || !make_dxil_cs(rtRoot_.Get(), kTraceGiAoDxil, kTraceGiAoDxilSize,
          "TraceGiAo", traceGiAoPso_)
       || !make_dxil_cs(computeRoot_.Get(), kDenoiseCompositeDxil, kDenoiseCompositeDxilSize,
          "DenoiseAndComposite", denoiseCompositePso_)) {
      if (reason != nullptr) *reason = status_;
      return false;
   }

   // --- 5. Double-buffered descriptor heap & constant buffers ---
   {
      D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
      heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
      heapDesc.NumDescriptors = kDescriptorCount;
      heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
      if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap_.GetAddressOf())))) {
         return fail("ray tracing descriptor heap creation failed");
      }
      descriptorSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
   }
   for (UINT f = 0; f < kUploadFrames; ++f) {
      if (!create_buffer(device_.Get(), 256, D3D12_RESOURCE_FLAG_NONE,
             D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, constants_[f])
          || !create_buffer(device_.Get(), 1024, D3D12_RESOURCE_FLAG_NONE,
             D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, keyframeConstants_[f])
          || !create_buffer(device_.Get(), 256, D3D12_RESOURCE_FLAG_NONE,
             D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, scrollConstants_[f])
          || FAILED(constants_[f]->Map(0, nullptr, &constantsMapped_[f]))
          || FAILED(keyframeConstants_[f]->Map(0, nullptr, &keyframeConstantsMapped_[f]))
          || FAILED(scrollConstants_[f]->Map(0, nullptr, &scrollConstantsMapped_[f]))) {
         return fail("ray tracing constant buffer creation failed");
      }
      std::memset(keyframeConstantsMapped_[f], 0, 1024);
      std::memset(scrollConstantsMapped_[f], 0, 256);
   }
   if (!ensure_world_caches(reason)) {
      return false;
   }

   available_ = true;
   status_ = "dxr-1.1-world";
   return true;
}

bool RayTracingRenderer::ensure_world_caches(std::string *reason)
{
   if (worldCachesReady_) return true;
   if (!create_texture2d(device_.Get(), kSkyProbeSize, kSkyProbeSize, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, skyProbe_)
       || !create_texture2d(device_.Get(), kSkyProbeSize, kSkyProbeSize, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, skyProbeResolved_)
       || !create_texture3d(device_.Get(), kVoxelX, kVoxelY, kVoxelZ, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, voxelGrid_)
       || !create_texture2d(device_.Get(), 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, dummySrvTex_)
       || !create_texture2d(device_.Get(), 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dummyUavTex_)) {
      if (reason != nullptr) *reason = "world-space sky/voxel cache creation failed";
      return false;
   }
   skyProbeState_ = D3D12_RESOURCE_STATE_COMMON;
   skyProbeResolvedState_ = D3D12_RESOURCE_STATE_COMMON;
   voxelGridState_ = D3D12_RESOURCE_STATE_COMMON;
   worldCachesReady_ = true;
   worldCachesNeedClear_ = true;
   skyProbeResolvedValid_ = false;
   return true;
}

bool RayTracingRenderer::ensure_refl_resources(std::string *reason)
{
   if (reflSized_) return true;
   if (!create_texture2d(device_.Get(), reflWidth_, reflHeight_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, rawRefl_)
       || !create_texture2d(device_.Get(), width_, height_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyRefl_[0])
       || !create_texture2d(device_.Get(), width_, height_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyRefl_[1])) {
      rawRefl_.Reset();
      historyRefl_[0].Reset();
      historyRefl_[1].Reset();
      if (reason != nullptr) *reason = "ray tracing reflection texture creation failed";
      return false;
   }
   rawReflState_ = D3D12_RESOURCE_STATE_COMMON;
   historyReflState_[0] = D3D12_RESOURCE_STATE_COMMON;
   historyReflState_[1] = D3D12_RESOURCE_STATE_COMMON;
   reflSized_ = true;
   // Newly allocated history buffers contain uninitialized VRAM: force a
   // temporal reset on the next denoise pass so garbage is never blended in.
   firstFrame_ = true;
   return true;
}

bool RayTracingRenderer::ensure_gi_resources(std::string *reason)
{
   if (giSized_) return true;
   if (!create_texture2d(device_.Get(), giWidth_, giHeight_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, rawGiAo_)
       || !create_texture2d(device_.Get(), width_, height_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyGiAo_[0])
       || !create_texture2d(device_.Get(), width_, height_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyGiAo_[1])) {
      rawGiAo_.Reset();
      historyGiAo_[0].Reset();
      historyGiAo_[1].Reset();
      if (reason != nullptr) *reason = "ray tracing GI/AO texture creation failed";
      return false;
   }
   rawGiAoState_ = D3D12_RESOURCE_STATE_COMMON;
   historyGiAoState_[0] = D3D12_RESOURCE_STATE_COMMON;
   historyGiAoState_[1] = D3D12_RESOURCE_STATE_COMMON;
   giSized_ = true;
   firstFrame_ = true;
   return true;
}

bool RayTracingRenderer::ensure_size(UINT width, UINT height, std::string *reason)
{
   if (width == 0 || height == 0) {
      if (reason != nullptr) *reason = "invalid ray tracing size";
      return false;
   }
   if (sized_ && width == width_ && height == height_) return true;
   release_size_resources();
   width_ = width;
   height_ = height;
   reflWidth_ = width;
   reflHeight_ = height;
   giWidth_ = std::max(1u, (width + 1u) / 2u);
   giHeight_ = std::max(1u, (height + 1u) / 2u);
   keyframeWidth_ = std::max(64u, (width + 1u) / 2u);
   keyframeHeight_ = std::max(64u, (height + 1u) / 2u);
   UINT scale = 1;
   scale = std::max(scale, (width + kMaxGridWidth - 1) / kMaxGridWidth);
   scale = std::max(scale, (height + kMaxGridHeight - 1) / kMaxGridHeight);
   gridWidth_ = std::max(2u, width / scale);
   gridHeight_ = std::max(2u, height / scale);
   vertexCount_ = gridWidth_ * gridHeight_;
   indexCount_ = 2 * (gridWidth_ - 1) * (gridHeight_ - 1) * 3;

   // Reflection and GI/AO raw/history buffers are allocated lazily on demand
   // (saves ~37.3 MB VRAM at 1080p in reflection-only qUINT_ssr mode).
   if (!create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R32_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, prevDepth_[0])
       || !create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R32_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, prevDepth_[1])) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing depth history texture creation failed";
      return false;
   }

   const UINT64 vertexBytes = static_cast<UINT64>(vertexCount_) * sizeof(float) * 4;
   const UINT64 indexBytes = static_cast<UINT64>(indexCount_) * sizeof(std::uint32_t);

   // Query BLAS prebuild sizes for BOTH PREFER_FAST_BUILD (live frames) and
   // PREFER_FAST_TRACE (frozen world-space keyframes) and allocate the max.
   D3D12_RAYTRACING_GEOMETRY_DESC probeGeom{};
   probeGeom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
   probeGeom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
   probeGeom.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
   probeGeom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
   probeGeom.Triangles.IndexCount = indexCount_;
   probeGeom.Triangles.VertexCount = vertexCount_;
   probeGeom.Triangles.VertexBuffer.StrideInBytes = sizeof(float) * 4;
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs{};
   blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
   blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   blasInputs.NumDescs = 1;
   blasInputs.pGeometryDescs = &probeGeom;
   blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasTraceInfo{};
   device_->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasTraceInfo);
   blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasFastInfo{};
   device_->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasFastInfo);
   const UINT64 blasResultBytes = std::max(blasTraceInfo.ResultDataMaxSizeInBytes, blasFastInfo.ResultDataMaxSizeInBytes);
   const UINT64 blasScratchBytes = std::max(blasTraceInfo.ScratchDataSizeInBytes, blasFastInfo.ScratchDataSizeInBytes);
   if (blasResultBytes == 0 || blasScratchBytes == 0) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing BLAS prebuild info unavailable";
      return false;
   }

   if (!create_buffer(device_.Get(), blasScratchBytes,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
          D3D12_HEAP_TYPE_DEFAULT, blasScratch_)) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing BLAS scratch creation failed";
      return false;
   }

   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      auto &kf = keyframes_[i];
      if (!create_buffer(device_.Get(), vertexBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_COMMON, D3D12_HEAP_TYPE_DEFAULT, kf.vertexBuffer)
          || !create_buffer(device_.Get(), indexBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_COMMON, D3D12_HEAP_TYPE_DEFAULT, kf.indexBuffer)
          || !create_buffer(device_.Get(), blasResultBytes,
             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
             D3D12_HEAP_TYPE_DEFAULT, kf.blasResult)
          || !create_texture2d(device_.Get(), keyframeWidth_, keyframeHeight_, DXGI_FORMAT_R8G8B8A8_UNORM,
             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, kf.colourTex)) {
         release_size_resources();
         if (reason != nullptr) *reason = "keyframe slot resource creation failed";
         return false;
      }
      kf.geometryState = D3D12_RESOURCE_STATE_COMMON;
      kf.colourState = D3D12_RESOURCE_STATE_COMMON;
      kf.valid = false;
   }

   for (UINT f = 0; f < kUploadFrames; ++f) {
      if (!create_buffer(device_.Get(), sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * kKeyframeSlots,
             D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
             D3D12_HEAP_TYPE_UPLOAD, instanceBuffer_[f])
          || FAILED(instanceBuffer_[f]->Map(0, nullptr, &instanceBufferMapped_[f]))) {
         release_size_resources();
         if (reason != nullptr) *reason = "ray tracing instance buffer creation failed";
         return false;
      }
   }

   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
   tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
   tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
   tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   tlasInputs.NumDescs = kKeyframeSlots;
   tlasInputs.InstanceDescs = instanceBuffer_[0]->GetGPUVirtualAddress();
   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasInfo{};
   device_->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasInfo);
   if (tlasInfo.ResultDataMaxSizeInBytes == 0 || tlasInfo.ScratchDataSizeInBytes == 0) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing TLAS prebuild info unavailable";
      return false;
   }
   if (!create_buffer(device_.Get(), tlasInfo.ScratchDataSizeInBytes,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
          D3D12_HEAP_TYPE_DEFAULT, tlasScratch_)
       || !create_buffer(device_.Get(), tlasInfo.ResultDataMaxSizeInBytes,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
          D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
          D3D12_HEAP_TYPE_DEFAULT, tlasResult_)) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing TLAS buffer creation failed";
      return false;
   }

   worldCachesNeedClear_ = true;
   sized_ = true;
   return true;
}

bool RayTracingRenderer::should_keep_as_keyframe(const float camPos[3], const float camForward[3]) const
{
   // Always capture the initial view immediately so turning away on the very
   // next frame already has a world-space keyframe behind the camera!
   UINT cachedCount = 0;
   float maxDot = -2.0f;
   float minDistSq = 1e30f;
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      if (i == liveSlot_ || !keyframes_[i].valid) continue;
      ++cachedCount;
      const auto &kf = keyframes_[i];
      const float dx = camPos[0] - kf.cameraPos[0];
      const float dy = camPos[1] - kf.cameraPos[1];
      const float dz = camPos[2] - kf.cameraPos[2];
      const float dSq = dx * dx + dy * dy + dz * dz;
      const float dot = camForward[0] * kf.cameraForward[0]
         + camForward[1] * kf.cameraForward[1]
         + camForward[2] * kf.cameraForward[2];
      if (dSq < 12.25f && dot > maxDot) {
         maxDot = dot;
      }
      if (dSq < minDistSq) {
         minDistSq = dSq;
      }
   }
   if (cachedCount == 0) return true;
   // Cooldown prevents spamming captures every frame while panning fast.
   if (frameCounter_ > lastCaptureFrame_ && (frameCounter_ - lastCaptureFrame_) < 3) {
      return false;
   }
   // Capture when rotated >= ~16 deg from every nearby keyframe, OR moved >= 3.5 studs.
   constexpr float kCos16Deg = 0.96126f;
   return (minDistSq >= 12.25f) || (maxDot < kCos16Deg);
}

UINT RayTracingRenderer::pick_next_live_slot(const float camPos[3], const float camForward[3]) const
{
   // Prefer any currently unused slot first.
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      if (i != liveSlot_ && !keyframes_[i].valid) return i;
   }
   // Otherwise evict the cached slot that contributes the least unique angular
   // or spatial coverage (preferring very distant or oldest duplicate angles).
   UINT victim = (liveSlot_ + 1) % kKeyframeSlots;
   float worstScore = -1e30f;
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      if (i == liveSlot_) continue;
      const auto &kf = keyframes_[i];
      const float dx = camPos[0] - kf.cameraPos[0];
      const float dy = camPos[1] - kf.cameraPos[1];
      const float dz = camPos[2] - kf.cameraPos[2];
      const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
      const float dot = camForward[0] * kf.cameraForward[0]
         + camForward[1] * kf.cameraForward[1]
         + camForward[2] * kf.cameraForward[2];
      const float age = static_cast<float>(frameCounter_ > kf.capturedFrame
         ? (frameCounter_ - kf.capturedFrame) : 0);
      // Higher score = better eviction candidate:
      //   - Farther away than useful (> 60 studs) gets evicted first.
      //   - Similar viewing direction to our new live frame (redundant!) gets evicted
      //     before opposite/side angles, preserving 360-degree coverage!
      const float score = dist * 0.5f + std::max(0.0f, dot) * 20.0f + std::min(age * 0.05f, 25.0f);
      if (score > worstScore) {
         worstScore = score;
         victim = i;
      }
   }
   return victim;
}

bool RayTracingRenderer::render(ID3D12GraphicsCommandList *list, ID3D12Resource *colour,
   DXGI_FORMAT colourFormat, ID3D12Resource *depth, ID3D12Resource *motion,
   ID3D12Resource *output, const RayTracingFrameParams &params, ID3D12Resource *giOutput)
{
   if (!available_ || list == nullptr || colour == nullptr || depth == nullptr || motion == nullptr
       || output == nullptr || params.camera.invViewProj == nullptr || params.camera.viewProj == nullptr
       || params.camera.cameraPosition == nullptr) {
      return false;
   }
   if (params.width == 0 || params.height == 0) return false;
   std::string sizeError;
   if (!ensure_size(params.width, params.height, &sizeError)) {
      status_ = sizeError;
      return false;
   }
   const std::uint32_t effectiveLayerMask = params.raytraceLayerMask != 0u
      ? params.raytraceLayerMask
      : (params.raytraceLayerOnly ? 1u : 0u);
   const bool wantRefl = (effectiveLayerMask == 0u) || ((effectiveLayerMask & 1u) != 0u);
   const bool wantGiAo = (effectiveLayerMask == 0u) || ((effectiveLayerMask & 2u) != 0u);
   if (wantRefl && !ensure_refl_resources(&sizeError)) {
      status_ = sizeError;
      return false;
   }
   if (wantGiAo && !ensure_gi_resources(&sizeError)) {
      status_ = sizeError;
      return false;
   }
   Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> list4;
   if (FAILED(list->QueryInterface(IID_PPV_ARGS(list4.GetAddressOf())))) return false;

   ++frameCounter_;
   const bool effectiveReset = params.reset || firstFrame_;
   if (effectiveReset) {
      invalidate_world_cache();
   }

   float camPos[3] = {
      params.camera.cameraPosition[0],
      params.camera.cameraPosition[1],
      params.camera.cameraPosition[2]};
   float camForward[3]{0.0f, 0.0f, -1.0f};
   if (params.camera.cameraForward != nullptr) {
      const float flen = std::sqrt(
         params.camera.cameraForward[0] * params.camera.cameraForward[0]
         + params.camera.cameraForward[1] * params.camera.cameraForward[1]
         + params.camera.cameraForward[2] * params.camera.cameraForward[2]);
      if (flen > 1e-5f) {
         camForward[0] = params.camera.cameraForward[0] / flen;
         camForward[1] = params.camera.cameraForward[1] / flen;
         camForward[2] = params.camera.cameraForward[2] / flen;
      }
   } else {
      extract_forward_from_inv_vp(params.camera.invViewProj, camPos, camForward);
   }

   // Evict cached keyframes that are > 90 studs away (entered a different room/wing)
   // or stale (> 900 frames old after moving > 8 studs) so old rooms and moved
   // objects cannot leave permanent ghost reflections.
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      if (i == liveSlot_ || !keyframes_[i].valid) continue;
      const float dx = camPos[0] - keyframes_[i].cameraPos[0];
      const float dy = camPos[1] - keyframes_[i].cameraPos[1];
      const float dz = camPos[2] - keyframes_[i].cameraPos[2];
      const float distSq = dx * dx + dy * dy + dz * dz;
      const std::uint64_t age = frameCounter_ > keyframes_[i].capturedFrame
         ? (frameCounter_ - keyframes_[i].capturedFrame) : 0u;
      if (distSq > 90.0f * 90.0f || (age > 900u && distSq > 64.0f)) {
         keyframes_[i].valid = false;
      }
   }

   // Update toroidal 3D voxel clipmap origin.
   const int targetCellOrigin[3] = {
      static_cast<int>(std::floor(camPos[0] / kVoxelSize)),
      static_cast<int>(std::floor(camPos[1] / kVoxelSize)),
      static_cast<int>(std::floor(camPos[2] / kVoxelSize))};
   int scrollDelta[3] = {0, 0, 0};
   bool needVoxelScrollClear = false;
   if (!voxelOriginValid_ || worldCachesNeedClear_) {
      voxelCellOrigin_[0] = targetCellOrigin[0];
      voxelCellOrigin_[1] = targetCellOrigin[1];
      voxelCellOrigin_[2] = targetCellOrigin[2];
      voxelOriginValid_ = true;
   } else {
      scrollDelta[0] = targetCellOrigin[0] - voxelCellOrigin_[0];
      scrollDelta[1] = targetCellOrigin[1] - voxelCellOrigin_[1];
      scrollDelta[2] = targetCellOrigin[2] - voxelCellOrigin_[2];
      if (std::abs(scrollDelta[0]) >= static_cast<int>(kVoxelX) / 2
          || std::abs(scrollDelta[1]) >= static_cast<int>(kVoxelY) / 2
          || std::abs(scrollDelta[2]) >= static_cast<int>(kVoxelZ) / 2) {
         worldCachesNeedClear_ = true;
      } else if (scrollDelta[0] != 0 || scrollDelta[1] != 0 || scrollDelta[2] != 0) {
         needVoxelScrollClear = true;
      }
      voxelCellOrigin_[0] = targetCellOrigin[0];
      voxelCellOrigin_[1] = targetCellOrigin[1];
      voxelCellOrigin_[2] = targetCellOrigin[2];
   }

   // Decide whether to snapshot this frame as a persistent world-space keyframe.
   const bool captureKeyframe = params.worldCacheEnabled && should_keep_as_keyframe(camPos, camForward);

   // Update liveSlot metadata (always valid for this frame's trace).
   KeyframeSlot &liveKf = keyframes_[liveSlot_];
   std::memcpy(liveKf.viewProj, params.camera.viewProj, sizeof(liveKf.viewProj));
   std::memcpy(liveKf.cameraPos, camPos, sizeof(camPos));
   std::memcpy(liveKf.cameraForward, camForward, sizeof(camForward));
   liveKf.capturedFrame = frameCounter_;
   liveKf.valid = true;

   const int readIndex = static_cast<int>(historyIndex_);
   const int writeIndex = 1 - readIndex;
   const UINT ringIdx = static_cast<UINT>(frameCounter_ % kUploadFrames);
   const UINT heapBase = ringIdx * kDescriptorsPerFrame;
   const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = heap_->GetCPUDescriptorHandleForHeapStart();
   const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = heap_->GetGPUDescriptorHandleForHeapStart();
   auto cpuAt = [&](UINT slot) {
      D3D12_CPU_DESCRIPTOR_HANDLE handle = cpuStart;
      handle.ptr += static_cast<SIZE_T>(heapBase + slot) * descriptorSize_;
      return handle;
   };
   auto gpuAt = [&](UINT slot) {
      D3D12_GPU_DESCRIPTOR_HANDLE handle = gpuStart;
      handle.ptr += static_cast<UINT64>(heapBase + slot) * descriptorSize_;
      return handle;
   };
   auto write_tex2d_srv = [&](UINT slot, ID3D12Resource *resource, DXGI_FORMAT format) {
      D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
      desc.Format = format;
      desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      desc.Texture2D.MipLevels = 1;
      device_->CreateShaderResourceView(resource, &desc, cpuAt(slot));
   };
   auto write_tex2d_uav = [&](UINT slot, ID3D12Resource *resource, DXGI_FORMAT format) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
      desc.Format = format;
      desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      device_->CreateUnorderedAccessView(resource, nullptr, &desc, cpuAt(slot));
   };

   // --- Populate descriptor tables ---
   // DXR SRVs (0..13)
   write_tex2d_srv(kSlotRtColour, colour, colourFormat);
   write_tex2d_srv(kSlotRtDepth, depth, DXGI_FORMAT_R32_FLOAT);
   write_tex2d_srv(kSlotRtMotion, motion, DXGI_FORMAT_R16G16_FLOAT);
   {
      D3D12_SHADER_RESOURCE_VIEW_DESC tlasSrv{};
      tlasSrv.Format = DXGI_FORMAT_UNKNOWN;
      tlasSrv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
      tlasSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      tlasSrv.RaytracingAccelerationStructure.Location = tlasResult_->GetGPUVirtualAddress();
      device_->CreateShaderResourceView(nullptr, &tlasSrv, cpuAt(kSlotRtTlas));
   }
   write_tex2d_srv(kSlotRtSkyProbe, skyProbeResolved_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   {
      D3D12_SHADER_RESOURCE_VIEW_DESC voxSrv{};
      voxSrv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      voxSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
      voxSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      voxSrv.Texture3D.MipLevels = 1;
      device_->CreateShaderResourceView(voxelGrid_.Get(), &voxSrv, cpuAt(kSlotRtVoxelGrid));
   }
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      write_tex2d_srv(kSlotRtKeyframeBase + i, keyframes_[i].colourTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
   }
   // Active layer resources (inactive layers bind tiny 1x1 dummy textures so D3D12
   // descriptors stay valid with zero wasted VRAM and zero state hazards).
   ID3D12Resource *rawReflRes = wantRefl ? rawRefl_.Get() : nullptr;
   ID3D12Resource *rawGiAoRes = wantGiAo ? rawGiAo_.Get() : nullptr;
   ID3D12Resource *histReflReadRes = wantRefl ? historyRefl_[readIndex].Get() : dummySrvTex_.Get();
   ID3D12Resource *histGiAoReadRes = wantGiAo ? historyGiAo_[readIndex].Get() : dummySrvTex_.Get();
   ID3D12Resource *histReflWriteRes = wantRefl ? historyRefl_[writeIndex].Get() : dummyUavTex_.Get();
   ID3D12Resource *histGiAoWriteRes = wantGiAo ? historyGiAo_[writeIndex].Get() : dummyUavTex_.Get();

   // DXR UAVs (14..15)
   write_tex2d_uav(kSlotRtRawReflUav, rawReflRes ? rawReflRes : dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotRtRawGiAoUav, rawGiAoRes ? rawGiAoRes : dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   // Compute SRVs (16..23)
   write_tex2d_srv(kSlotCsColour, colour, colourFormat);
   write_tex2d_srv(kSlotCsDepth, depth, DXGI_FORMAT_R32_FLOAT);
   write_tex2d_srv(kSlotCsMotion, motion, DXGI_FORMAT_R16G16_FLOAT);
   write_tex2d_srv(kSlotCsRawRefl, rawReflRes ? rawReflRes : dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsRawGiAo, rawGiAoRes ? rawGiAoRes : dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsHistReflR, histReflReadRes, DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsHistGiAoR, histGiAoReadRes, DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsPrevDepthR, prevDepth_[readIndex].Get(), DXGI_FORMAT_R32_FLOAT);

   // Compute Geometry/Cache UAVs (24..27)
   {
      D3D12_UNORDERED_ACCESS_VIEW_DESC vertexUav{};
      vertexUav.Format = DXGI_FORMAT_UNKNOWN;
      vertexUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      vertexUav.Buffer.NumElements = vertexCount_;
      vertexUav.Buffer.StructureByteStride = sizeof(float) * 4;
      device_->CreateUnorderedAccessView(liveKf.vertexBuffer.Get(), nullptr, &vertexUav,
         cpuAt(kSlotCsVertexUav));
      D3D12_UNORDERED_ACCESS_VIEW_DESC indexUav{};
      indexUav.Format = DXGI_FORMAT_UNKNOWN;
      indexUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      indexUav.Buffer.NumElements = indexCount_;
      indexUav.Buffer.StructureByteStride = sizeof(std::uint32_t);
      device_->CreateUnorderedAccessView(liveKf.indexBuffer.Get(), nullptr, &indexUav,
         cpuAt(kSlotCsIndexUav));
      write_tex2d_uav(kSlotCsSkyProbeUav, skyProbe_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
      D3D12_UNORDERED_ACCESS_VIEW_DESC voxUav{};
      voxUav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      voxUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
      voxUav.Texture3D.MipSlice = 0;
      voxUav.Texture3D.FirstWSlice = 0;
      voxUav.Texture3D.WSize = kVoxelZ;
      device_->CreateUnorderedAccessView(voxelGrid_.Get(), nullptr, &voxUav, cpuAt(kSlotCsVoxelGridUav));
      write_tex2d_uav(kSlotCsUavGeomBase + 4, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   }

   // Compute Denoise/Composite UAVs (29..33)
   ID3D12Resource *giDest = (giOutput != nullptr) ? giOutput : output;
   const DXGI_FORMAT outFormat = output->GetDesc().Format;
   const DXGI_FORMAT giFormat = giDest->GetDesc().Format;
   write_tex2d_uav(kSlotCsOutputUav, output, outFormat);
   write_tex2d_uav(kSlotCsHistReflW, histReflWriteRes, DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsHistGiAoW, histGiAoWriteRes, DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsPrevDepthW, prevDepth_[writeIndex].Get(), DXGI_FORMAT_R32_FLOAT);
   write_tex2d_uav(kSlotCsGiOutUav, giDest, giFormat);

   // Compute Keyframe Copy UAV (34..38; fill 35..38 with valid dummy UAVs for Debug Layer)
   write_tex2d_uav(kSlotCsKeyframeCopyUav, liveKf.colourTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 1, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 2, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 3, prevDepth_[writeIndex].Get(), DXGI_FORMAT_R32_FLOAT);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 4, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   // Compute Sky Probe Resolve UAV (39..43) & SRV (44..51) tables
   write_tex2d_uav(kSlotCsUavSkyResolveBase + 0, skyProbeResolved_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyResolveBase + 1, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyResolveBase + 2, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyResolveBase + 3, prevDepth_[writeIndex].Get(), DXGI_FORMAT_R32_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyResolveBase + 4, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 0, colour, colourFormat);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 1, depth, DXGI_FORMAT_R32_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 2, motion, DXGI_FORMAT_R16G16_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 3, skyProbe_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 4, dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 5, dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 6, dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 7, prevDepth_[readIndex].Get(), DXGI_FORMAT_R32_FLOAT);

   // --- Upload constant buffers ---
   UINT activeInstances = 0;
   {
      D3D12_RAYTRACING_INSTANCE_DESC instances[kKeyframeSlots]{};
      const float identity[12] = {1.0f, 0.0f, 0.0f, 0.0f,
                                  0.0f, 1.0f, 0.0f, 0.0f,
                                  0.0f, 0.0f, 1.0f, 0.0f};
      KeyframeConstants kfConst{};
      for (UINT i = 0; i < kKeyframeSlots; ++i) {
         const bool include = (i == liveSlot_) || (params.worldCacheEnabled && keyframes_[i].valid);
         std::memcpy(kfConst.slots[i].viewProj, keyframes_[i].viewProj, sizeof(kfConst.slots[i].viewProj));
         kfConst.slots[i].camPosValid[0] = keyframes_[i].cameraPos[0];
         kfConst.slots[i].camPosValid[1] = keyframes_[i].cameraPos[1];
         kfConst.slots[i].camPosValid[2] = keyframes_[i].cameraPos[2];
         kfConst.slots[i].camPosValid[3] = include ? 1.0f : 0.0f;
         kfConst.slots[i].camForwardAge[0] = keyframes_[i].cameraForward[0];
         kfConst.slots[i].camForwardAge[1] = keyframes_[i].cameraForward[1];
         kfConst.slots[i].camForwardAge[2] = keyframes_[i].cameraForward[2];
         kfConst.slots[i].camForwardAge[3] = static_cast<float>(frameCounter_ > keyframes_[i].capturedFrame
            ? (frameCounter_ - keyframes_[i].capturedFrame) : 0);
         if (!include) continue;

         D3D12_RAYTRACING_INSTANCE_DESC &inst = instances[activeInstances++];
         std::memcpy(inst.Transform, identity, sizeof(identity));
         inst.InstanceID = i;
         inst.InstanceContributionToHitGroupIndex = 0;
         // Separate masks enable pure hardware FORCE_OPAQUE queries against the
         // live BLAS (0x01) while cached world-space keyframes (0x02) run inline
         // free-space carving clamped to liveT.
         inst.InstanceMask = (i == liveSlot_) ? 0x01u : 0x02u;
         inst.Flags = (i == liveSlot_)
            ? (D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE | D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE)
            : (D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE | D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE);
         inst.AccelerationStructure = keyframes_[i].blasResult->GetGPUVirtualAddress();
      }

      if (instanceBufferMapped_[ringIdx] == nullptr || keyframeConstantsMapped_[ringIdx] == nullptr) {
         return false;
      }
      std::memcpy(instanceBufferMapped_[ringIdx], instances,
         sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * activeInstances);
      std::memcpy(keyframeConstantsMapped_[ringIdx], &kfConst, sizeof(kfConst));
   }
   {
      TraceConstants tc{};
      std::memcpy(tc.invViewProj, params.camera.invViewProj, sizeof(tc.invViewProj));
      std::memcpy(tc.viewProj, params.camera.viewProj, sizeof(tc.viewProj));
      tc.cameraPos[0] = camPos[0];
      tc.cameraPos[1] = camPos[1];
      tc.cameraPos[2] = camPos[2];
      tc.cameraPos[3] = static_cast<float>(liveSlot_);
      tc.grid[0] = static_cast<float>(gridWidth_);
      tc.grid[1] = static_cast<float>(gridHeight_);
      tc.grid[2] = static_cast<float>(width_);
      tc.grid[3] = static_cast<float>(height_);
      tc.rtParams[0] = params.reflectionStrength;
      tc.rtParams[1] = params.roughness;
      tc.rtParams[2] = params.aoRadius;
      tc.rtParams[3] = params.aoStrength;
      tc.rtParams2[0] = params.giStrength;
      tc.rtParams2[1] = params.temporalBlend;
      tc.rtParams2[2] = effectiveReset ? 1.0f : 0.0f;
      tc.rtParams2[3] = static_cast<float>(frameCounter_ & 0xFFFFu);
      tc.rtParams3[0] = params.rayLength;
      // Negative values encode the FX layer-export bitmask (-1=RAYTRACE,
      // -2=RAYTRACE_GI, -3=both); positive values select standalone composite AO samples.
      tc.rtParams3[1] = effectiveLayerMask != 0u
         ? -static_cast<float>(effectiveLayerMask)
         : static_cast<float>(std::clamp(params.aoSamples, 1, 4));
      tc.rtParams3[2] = params.worldCacheEnabled ? 1.0f : 0.0f;
      tc.rtParams3[3] = static_cast<float>(activeInstances);
      tc.screen[0] = static_cast<float>(width_);
      tc.screen[1] = static_cast<float>(height_);
      tc.screen[2] = 1.0f / static_cast<float>(width_);
      tc.screen[3] = 1.0f / static_cast<float>(height_);
      tc.voxelOrigin[0] = static_cast<float>(voxelCellOrigin_[0]) * kVoxelSize;
      tc.voxelOrigin[1] = static_cast<float>(voxelCellOrigin_[1]) * kVoxelSize;
      tc.voxelOrigin[2] = static_cast<float>(voxelCellOrigin_[2]) * kVoxelSize;
      tc.voxelOrigin[3] = kVoxelSize;
      tc.cacheParams[0] = static_cast<float>(keyframeWidth_);
      tc.cacheParams[1] = static_cast<float>(keyframeHeight_);
      tc.cacheParams[2] = static_cast<float>(kSkyProbeSize);
      tc.cacheParams[3] = static_cast<float>(frameCounter_ & 3u);
      if (constantsMapped_[ringIdx] == nullptr) return false;
      std::memcpy(constantsMapped_[ringIdx], &tc, sizeof(tc));
   }
   if (needVoxelScrollClear && scrollConstantsMapped_[ringIdx] != nullptr) {
      ScrollConstants sc{};
      sc.scrollDelta[0] = scrollDelta[0];
      sc.scrollDelta[1] = scrollDelta[1];
      sc.scrollDelta[2] = scrollDelta[2];
      sc.newCellOrigin[0] = voxelCellOrigin_[0];
      sc.newCellOrigin[1] = voxelCellOrigin_[1];
      sc.newCellOrigin[2] = voxelCellOrigin_[2];
      std::memcpy(scrollConstantsMapped_[ringIdx], &sc, sizeof(sc));
   }

   // --- Bind descriptor heap & batch compute resource transitions ---
   ID3D12DescriptorHeap *heaps[] = {heap_.Get()};
   list->SetDescriptorHeaps(1, heaps);

   const bool needSkyResolve = params.worldCacheEnabled
      && (!skyProbeResolvedValid_ || worldCachesNeedClear_ || captureKeyframe
          || frameCounter_ <= 4u || (frameCounter_ & 3u) == 0u);
   {
      D3D12_RESOURCE_BARRIER preBarriers[24]{};
      UINT nb = 0;
      if (liveKf.geometryState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
         preBarriers[nb++] = transition_barrier(liveKf.vertexBuffer.Get(), liveKf.geometryState,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         preBarriers[nb++] = transition_barrier(liveKf.indexBuffer.Get(), liveKf.geometryState,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         liveKf.geometryState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      }
      if (worldCachesNeedClear_ || params.worldCacheEnabled) {
         push_transition(preBarriers, nb, skyProbe_.Get(), skyProbeState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         push_transition(preBarriers, nb, voxelGrid_.Get(), voxelGridState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      if (needSkyResolve) {
         push_transition(preBarriers, nb, skyProbeResolved_.Get(), skyProbeResolvedState_,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      } else {
         push_transition(preBarriers, nb, skyProbeResolved_.Get(), skyProbeResolvedState_,
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      }
      for (UINT i = 0; i < kKeyframeSlots; ++i) {
         if (i == liveSlot_ && captureKeyframe) {
            push_transition(preBarriers, nb, keyframes_[i].colourTex.Get(), keyframes_[i].colourState,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         } else {
            push_transition(preBarriers, nb, keyframes_[i].colourTex.Get(), keyframes_[i].colourState,
               D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         }
      }
      if (wantRefl) {
         push_transition(preBarriers, nb, historyRefl_[readIndex].Get(), historyReflState_[readIndex],
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         push_transition(preBarriers, nb, historyRefl_[writeIndex].Get(), historyReflState_[writeIndex],
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         push_transition(preBarriers, nb, rawRefl_.Get(), rawReflState_,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      if (wantGiAo) {
         push_transition(preBarriers, nb, historyGiAo_[readIndex].Get(), historyGiAoState_[readIndex],
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         push_transition(preBarriers, nb, historyGiAo_[writeIndex].Get(), historyGiAoState_[writeIndex],
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         push_transition(preBarriers, nb, rawGiAo_.Get(), rawGiAoState_,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      push_transition(preBarriers, nb, prevDepth_[readIndex].Get(), prevDepthState_[readIndex],
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      push_transition(preBarriers, nb, prevDepth_[writeIndex].Get(), prevDepthState_[writeIndex],
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      if (nb > 0) list->ResourceBarrier(nb, preBarriers);
   }

   // --- 1. Compute Prepass: mesh build + sky/voxel world cache update ---
   list->SetComputeRootSignature(computeRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvBase));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavGeomBase));
   list->SetComputeRootConstantBufferView(2, constants_[ringIdx]->GetGPUVirtualAddress());
   list->SetComputeRootConstantBufferView(3, scrollConstants_[ringIdx]->GetGPUVirtualAddress());

   list->SetPipelineState(buildVerticesPso_.Get());
   list->Dispatch((gridWidth_ + 7) / 8, (gridHeight_ + 7) / 8, 1);
   list->SetPipelineState(buildIndicesPso_.Get());
   list->Dispatch((gridWidth_ - 1 + 7) / 8, (gridHeight_ - 1 + 7) / 8, 1);

   if (worldCachesNeedClear_) {
      list->SetPipelineState(clearWorldCachePso_.Get());
      list->Dispatch((kSkyProbeSize + 7) / 8, (kSkyProbeSize + 7) / 8, 1);
      D3D12_RESOURCE_BARRIER clearBarriers[2] = {
         uav_barrier(skyProbe_.Get()), uav_barrier(voxelGrid_.Get())};
      list->ResourceBarrier(2, clearBarriers);
      worldCachesNeedClear_ = false;
   }

   if (params.worldCacheEnabled) {
      list->SetPipelineState(updateSkyProbePso_.Get());
      list->Dispatch((96 + 7) / 8, (54 + 7) / 8, 1);

      if (needSkyResolve) {
         D3D12_RESOURCE_BARRIER skyRawDone = uav_barrier(skyProbe_.Get());
         list->ResourceBarrier(1, &skyRawDone);
         emit_transition(list, skyProbe_.Get(), skyProbeState_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvSkyResolveBase));
         list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavSkyResolveBase));
         list->SetPipelineState(completeSkyProbePso_.Get());
         list->Dispatch((kSkyProbeSize + 7) / 8, (kSkyProbeSize + 7) / 8, 1);
         list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvBase));
         skyProbeResolvedValid_ = true;
      }
   }

   // Snapshot live colour into liveKf.colourTex if we are keeping this frame as a keyframe.
   if (captureKeyframe) {
      list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavCopyBase));
      list->SetPipelineState(copyKeyframePso_.Get());
      list->Dispatch((keyframeWidth_ + 7) / 8, (keyframeHeight_ + 7) / 8, 1);
   }

   // Batched transition: live geometry buffers -> SRV for BLAS build; keyframe/sky/voxels -> SRV for DXR.
   {
      D3D12_RESOURCE_BARRIER midBarriers[8]{};
      UINT nb = 0;
      midBarriers[nb++] = transition_barrier(liveKf.vertexBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      midBarriers[nb++] = transition_barrier(liveKf.indexBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      liveKf.geometryState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      push_transition(midBarriers, nb, liveKf.colourTex.Get(), liveKf.colourState,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      push_transition(midBarriers, nb, skyProbe_.Get(), skyProbeState_,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      push_transition(midBarriers, nb, skyProbeResolved_.Get(), skyProbeResolvedState_,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      push_transition(midBarriers, nb, voxelGrid_.Get(), voxelGridState_,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      list->ResourceBarrier(nb, midBarriers);
   }

   // --- 2. Build live BLAS (FAST_BUILD on transient frames, FAST_TRACE when freezing a keyframe) + TLAS ---
   D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
   geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
   geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
   geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
   geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
   geometry.Triangles.IndexCount = indexCount_;
   geometry.Triangles.VertexCount = vertexCount_;
   geometry.Triangles.IndexBuffer = liveKf.indexBuffer->GetGPUVirtualAddress();
   geometry.Triangles.VertexBuffer.StartAddress = liveKf.vertexBuffer->GetGPUVirtualAddress();
   geometry.Triangles.VertexBuffer.StrideInBytes = sizeof(float) * 4;
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs{};
   blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
   blasInputs.Flags = captureKeyframe
      ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE
      : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
   blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   blasInputs.NumDescs = 1;
   blasInputs.pGeometryDescs = &geometry;
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasBuild{};
   blasBuild.Inputs = blasInputs;
   blasBuild.ScratchAccelerationStructureData = blasScratch_->GetGPUVirtualAddress();
   blasBuild.DestAccelerationStructureData = liveKf.blasResult->GetGPUVirtualAddress();
   list4->BuildRaytracingAccelerationStructure(&blasBuild, 0, nullptr);
   D3D12_RESOURCE_BARRIER blasBarrier = uav_barrier(liveKf.blasResult.Get());
   list4->ResourceBarrier(1, &blasBarrier);

   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
   tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
   tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
   tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   tlasInputs.NumDescs = activeInstances;
   tlasInputs.InstanceDescs = instanceBuffer_[ringIdx]->GetGPUVirtualAddress();
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasBuild{};
   tlasBuild.Inputs = tlasInputs;
   tlasBuild.ScratchAccelerationStructureData = tlasScratch_->GetGPUVirtualAddress();
   tlasBuild.DestAccelerationStructureData = tlasResult_->GetGPUVirtualAddress();
   list4->BuildRaytracingAccelerationStructure(&tlasBuild, 0, nullptr);
   D3D12_RESOURCE_BARRIER tlasBarrier = uav_barrier(tlasResult_.Get());
   list4->ResourceBarrier(1, &tlasBarrier);

   // --- 3. Hardware DXR 1.1 Inline RayQuery Passes (RT Cores, zero SBT overhead) ---
   // TraceReflections writes u0 (rawRefl_) and TraceGiAo writes u1 (rawGiAo_),
   // so both dispatches overlap on the GPU with zero barrier between them!
   list->SetComputeRootSignature(rtRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotRtSrvBase));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotRtUavBase));
   list->SetComputeRootConstantBufferView(2, constants_[ringIdx]->GetGPUVirtualAddress());
   list->SetComputeRootConstantBufferView(3, keyframeConstants_[ringIdx]->GetGPUVirtualAddress());
   if (wantRefl) {
      list->SetPipelineState(traceReflPso_.Get());
      list->Dispatch((reflWidth_ + 7) / 8, (reflHeight_ + 7) / 8, 1);
   }
   if (wantGiAo) {
      list->SetPipelineState(traceGiAoPso_.Get());
      list->Dispatch((giWidth_ + 7) / 8, (giHeight_ + 7) / 8, 1);
   }

   // --- 4. LDS-Cached Edge-Aware Bilateral Denoise & Physical Composite ---
   {
      D3D12_RESOURCE_BARRIER rawToSrv[2]{};
      UINT nb = 0;
      if (wantRefl) {
         push_transition(rawToSrv, nb, rawRefl_.Get(), rawReflState_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      }
      if (wantGiAo) {
         push_transition(rawToSrv, nb, rawGiAo_.Get(), rawGiAoState_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      }
      if (nb > 0) list->ResourceBarrier(nb, rawToSrv);
   }

   list->SetComputeRootSignature(computeRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvBase));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavDenoiseBase));
   list->SetComputeRootConstantBufferView(2, constants_[ringIdx]->GetGPUVirtualAddress());
   list->SetComputeRootConstantBufferView(3, scrollConstants_[ringIdx]->GetGPUVirtualAddress());
   list->SetPipelineState(denoiseCompositePso_.Get());
   list->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);

   // If we snapshotted liveSlot_ as a persistent keyframe, rotate liveSlot_ to
   // the next victim slot for the following frame so this BLAS + colour stay frozen!
   if (captureKeyframe) {
      lastCaptureFrame_ = frameCounter_;
      liveSlot_ = pick_next_live_slot(camPos, camForward);
   }

   historyIndex_ = static_cast<UINT>(writeIndex);
   firstFrame_ = false;
   return true;
}

}  // namespace prismshade::windows
