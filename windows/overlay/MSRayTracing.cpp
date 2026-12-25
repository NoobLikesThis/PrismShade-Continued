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

// Shader-visible CBV_SRV_UAV descriptor heap layout (36 slots):
//   0..13  DXR SRV table (t0..t13): Colour, Depth, Motion, TLAS, SkyProbe, VoxelGrid, KeyframeColours[0..7]
//   14..15 DXR UAV table (u0..u1):  RawRefl, RawGiAo
//   16..23 Compute SRV table (t0..t7): Colour, Depth, Motion, RawRefl, RawGiAo, HistReflR, HistGiAoR, PrevDepthR
//   24..27 Compute UAV table A (u0..u3): LiveVertex, LiveIndex, SkyProbeUav, VoxelGridUav
//   28..31 Compute UAV table B (u0..u3): OutputUav, HistReflW, HistGiAoW, PrevDepthW
//   32..35 Compute UAV table C (u0..u3): KeyframeCopyDestUav, (pad x3)
constexpr UINT kDescriptorCount = 36;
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

constexpr UINT kSlotCsUavDenoiseBase = 28;
constexpr UINT kSlotCsOutputUav = 28;
constexpr UINT kSlotCsHistReflW = 29;
constexpr UINT kSlotCsHistGiAoW = 30;
constexpr UINT kSlotCsPrevDepthW = 31;

constexpr UINT kSlotCsUavCopyBase = 32;
constexpr UINT kSlotCsKeyframeCopyUav = 32;

constexpr UINT kShaderTableRecordSize = 64;
constexpr UINT kMaxGridWidth = 480;
constexpr UINT kMaxGridHeight = 270;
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
        // Tight discontinuity cutoff prevents stretched rubber-sheet triangles
        // between avatars/pillars and background walls.
        valid = maxView <= minView * 1.18 + 0.80;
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
    if (id.x >= 64 || id.y >= 36) return;
    float2 jitter = frac(float2(rtParams2.w * 0.754877, rtParams2.w * 0.569840));
    float2 uv = (float2(id.xy) + jitter) / float2(64.0, 36.0);
    int2 dims = int2(screenParams.x, screenParams.y);
    int2 pix = clamp(int2(uv * screenParams.xy), int2(0, 0), dims - 1);
    float d = raw_depth_at(pix, dims);
    if (d > 1e-6) return;

    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 farH = mul_rows(invVP0, invVP1, invVP2, invVP3, float4(ndc, 0.0, 1.0));
    float3 dir = farH.xyz;
    float len = length(dir);
    if (len < 1e-5) return;
    dir /= len;

    float3 col = ColourTex.Load(int3(pix, 0)).rgb;
    uint skySize = (uint)cacheParams.z;
    float2 octUV = oct_encode(dir);
    int2 center = clamp(int2(octUV * (float)skySize), int2(0, 0), int2((int)skySize - 1, (int)skySize - 1));
    [unroll]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = -1; ox <= 1; ++ox)
        {
            int2 tp = clamp(center + int2(ox, oy), int2(0, 0), int2((int)skySize - 1, (int)skySize - 1));
            float4 prev = SkyProbeUav[tp];
            float weight = (ox == 0 && oy == 0) ? 0.30 : (prev.a < 0.25 ? 0.20 : 0.04);
            float3 prevCol = prev.a > 0.001 ? (prev.rgb / prev.a) : col;
            float nextA = saturate(prev.a + weight * (1.0 - prev.a) + 0.15);
            float3 nextCol = lerp(prevCol, col, weight);
            SkyProbeUav[tp] = float4(nextCol * nextA, nextA);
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

// Separate source for CopyKeyframeColour & DenoiseAndComposite so u0..u3 can
// hold RWTexture2D<float4> / RWTexture2D<float> cleanly without UAV register
// type conflicts with RWStructuredBuffer.
const char *kDenoiseAndCopySource = R"(
Texture2D<float4> ColourTex : register(t0);
Texture2D<float> DepthTex : register(t1);
Texture2D<float2> MotionTex : register(t2);
Texture2D<float4> RawReflTex : register(t3);
Texture2D<float4> RawGiAoTex : register(t4);
Texture2D<float4> HistReflRead : register(t5);
Texture2D<float4> HistGiAoRead : register(t6);
Texture2D<float> PrevDepthRead : register(t7);

RWTexture2D<float4> OutputUav : register(u0);
RWTexture2D<float4> HistReflWrite : register(u1);
RWTexture2D<float4> HistGiAoWrite : register(u2);
RWTexture2D<float> PrevDepthWrite : register(u3);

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

float3 fast_normal(int2 pixel, float2 uv, float depth, float3 world, float3 viewDir, int2 limit)
{
    float2 texel = screenParams.zw;
    float dL = raw_depth_at(pixel + int2(-1, 0), limit);
    float dR = raw_depth_at(pixel + int2(1, 0), limit);
    float dU = raw_depth_at(pixel + int2(0, -1), limit);
    float dD = raw_depth_at(pixel + int2(0, 1), limit);
    float3 pL = dL > 1e-6 ? unproject(uv - float2(texel.x, 0.0), dL) : world;
    float3 pR = dR > 1e-6 ? unproject(uv + float2(texel.x, 0.0), dR) : world;
    float3 pU = dU > 1e-6 ? unproject(uv - float2(0.0, texel.y), dU) : world;
    float3 pD = dD > 1e-6 ? unproject(uv + float2(0.0, texel.y), dD) : world;
    float3 dxL = world - pL;
    float3 dxR = pR - world;
    float3 dx = dot(dxL, dxL) <= dot(dxR, dxR) ? dxL : dxR;
    float3 dyU = world - pU;
    float3 dyD = pD - world;
    float3 dy = dot(dyU, dyU) <= dot(dyD, dyD) ? dyU : dyD;
    float3 n = cross(dy, dx);
    float len = length(n);
    if (len < 1e-6) return viewDir;
    n /= len;
    if (dot(n, viewDir) < 0.0) n = -n;
    return n;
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
void DenoiseAndComposite(uint3 id : SV_DispatchThreadID)
{
    int2 dims = int2(screenParams.x, screenParams.y);
    if ((int)id.x >= dims.x || (int)id.y >= dims.y) return;
    int2 pixel = int2(id.xy);
    float2 uv = (float2(pixel) + 0.5) * screenParams.zw;

    float3 base = ColourTex.Load(int3(pixel, 0)).rgb;
    float depth = raw_depth_at(pixel, dims);
    PrevDepthWrite[pixel] = depth;

    if (depth <= 1e-6)
    {
        OutputUav[pixel] = float4(base, 1.0);
        HistReflWrite[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        HistGiAoWrite[pixel] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    float3 world = unproject(uv, depth);
    float3 viewDir = cameraPos.xyz - world;
    float viewLen = length(viewDir);
    if (viewLen > 1e-5) viewDir /= viewLen;
    else viewDir = float3(0.0, 0.0, 1.0);
    float3 n0 = fast_normal(pixel, uv, depth, world, viewDir, dims);

    // 1. 3x3 edge-aware bilateral spatial filter on demodulated RT buffers +
    //    local min/max bounds for temporal variance clamping (zero base blur!).
    float4 centerRefl = RawReflTex.Load(int3(pixel, 0));
    float4 centerGiAo = RawGiAoTex.Load(int3(pixel, 0));
    float4 sumRefl = centerRefl;
    float4 sumGiAo = centerGiAo;
    float wSum = 1.0;

    float3 minRefl = centerRefl.rgb;
    float3 maxRefl = centerRefl.rgb;
    float4 minGiAo = centerGiAo;
    float4 maxGiAo = centerGiAo;

    float roughness = saturate(rtParams.y);
    float spatialScale = lerp(0.35, 1.0, saturate(roughness * 2.5));

    [unroll]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = -1; ox <= 1; ++ox)
        {
            if (ox == 0 && oy == 0) continue;
            int2 np = clamp(pixel + int2(ox, oy), int2(0, 0), dims - 1);
            float nd = raw_depth_at(np, dims);
            if (nd <= 1e-6) continue;
            float relDepthDiff = abs(nd - depth) / max(depth, 1e-5);
            if (relDepthDiff > 0.06) continue;

            float4 r = RawReflTex.Load(int3(np, 0));
            float4 g = RawGiAoTex.Load(int3(np, 0));
            minRefl = min(minRefl, r.rgb);
            maxRefl = max(maxRefl, r.rgb);
            minGiAo = min(minGiAo, g);
            maxGiAo = max(maxGiAo, g);

            float w = exp(-relDepthDiff * 35.0) * ((ox == 0 || oy == 0) ? 0.65 : 0.40) * spatialScale;
            sumRefl += r * w;
            sumGiAo += g * w;
            wSum += w;
        }
    }

    float4 filtRefl = sumRefl / wSum;
    float4 filtGiAo = sumGiAo / wSum;

    // 2. Motion-vector temporal accumulation on RT buffers only (with
    //    disocclusion test + neighborhood clamping so moving avatars don't ghost).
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
            float depthMatch = abs(prevD - depth) / max(depth, 1e-5);
            if (prevD > 1e-6 && depthMatch < 0.12)
            {
                float4 hRefl = HistReflRead.SampleLevel(LinearSampler, prevUV, 0);
                float4 hGiAo = HistGiAoRead.SampleLevel(LinearSampler, prevUV, 0);
                if (hRefl.r == hRefl.r && hGiAo.r == hGiAo.r)
                {
                    float3 padR = max((maxRefl - minRefl) * 0.25, float3(0.03, 0.03, 0.03));
                    float4 padG = max((maxGiAo - minGiAo) * 0.25, float4(0.03, 0.03, 0.03, 0.05));
                    float3 clampedRefl = clamp(hRefl.rgb, minRefl - padR, maxRefl + padR);
                    float4 clampedGiAo = clamp(hGiAo, minGiAo - padG, maxGiAo + padG);
                    float motionAtten = saturate(1.0 - length(motion) * 3.5);
                    float blend = saturate(rtParams2.y) * motionAtten * saturate(1.0 - depthMatch * 6.0);
                    finalRefl.rgb = lerp(filtRefl.rgb, clampedRefl, blend);
                    finalRefl.a = lerp(filtRefl.a, hRefl.a, blend);
                    finalGiAo = lerp(filtGiAo, clampedGiAo, blend);
                }
            }
        }
    }

    HistReflWrite[pixel] = max(finalRefl, float4(0.0, 0.0, 0.0, 0.0));
    HistGiAoWrite[pixel] = max(finalGiAo, float4(0.0, 0.0, 0.0, 0.0));

    // 3. Physical energy-conserving composite onto razor-sharp live base colour.
    float ndv = saturate(dot(n0, viewDir));
    float F0 = lerp(0.04, 0.20, saturate(1.0 - roughness));
    float fresnel = F0 + (1.0 - F0) * pow(1.0 - ndv, 5.0);
    float roughFade = saturate(1.0 - roughness * 0.65);
    float reflStrength = max(0.0, rtParams.x);
    float reflWeight = saturate(fresnel * reflStrength * roughFade * saturate(finalRefl.a));
    // Allow strong mirror reflections when reflectionStrength > 1 without clipping to white.
    reflWeight = min(reflWeight, 0.94);

    float ao = saturate(finalGiAo.a);
    float3 gi = finalGiAo.rgb * max(0.0, rtParams2.x);
    float3 lit = base * ao + base * gi;
    float3 outColour = lerp(lit, finalRefl.rgb, reflWeight);
    OutputUav[pixel] = float4(saturate(outColour), 1.0);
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
      nullptr, nullptr, entry, "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0,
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
   voxelOriginValid_ = false;
   firstFrame_ = true;
}

void RayTracingRenderer::release_pipeline()
{
   rtState_.Reset();
   denoiseCompositePso_.Reset();
   scrollClearVoxelsPso_.Reset();
   injectVoxelsPso_.Reset();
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
   instanceBuffer_.Reset();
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
   keyframeWidth_ = 0;
   keyframeHeight_ = 0;
   gridWidth_ = 0;
   gridHeight_ = 0;
   indexCount_ = 0;
   vertexCount_ = 0;
   historyIndex_ = 0;
   firstFrame_ = true;
   sized_ = false;
}

void RayTracingRenderer::shutdown()
{
   release_size_resources();
   skyProbe_.Reset();
   voxelGrid_.Reset();
   skyProbeState_ = D3D12_RESOURCE_STATE_COMMON;
   voxelGridState_ = D3D12_RESOURCE_STATE_COMMON;
   worldCachesReady_ = false;
   worldCachesNeedClear_ = true;
   voxelOriginValid_ = false;
   scrollConstants_.Reset();
   keyframeConstants_.Reset();
   constants_.Reset();
   sbt_.Reset();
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
       || options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_0) {
      return fail("DXR raytracing tier 1.0 unsupported on this D3D12 adapter");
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

   // --- 2. Shared Compute Root Signature (t0..t7, u0..u3, b0, b1, s0 clamp) ---
   {
      D3D12_DESCRIPTOR_RANGE srvRange{};
      srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      srvRange.NumDescriptors = 8;
      srvRange.BaseShaderRegister = 0;
      D3D12_DESCRIPTOR_RANGE uavRange{};
      uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      uavRange.NumDescriptors = 4;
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
       || !make_cs(kDenoiseAndCopySource, "CopyKeyframeColour", copyKeyframePso_)
       || !make_cs(kDenoiseAndCopySource, "DenoiseAndComposite", denoiseCompositePso_)) {
      if (reason != nullptr) *reason = status_;
      return false;
   }

   // --- 4. DXR State Object (RayGen + AnyHit + ClosestHit + Miss) ---
   {
      D3D12_EXPORT_DESC exports[4]{};
      exports[0].Name = L"RayGen";
      exports[1].Name = L"AnyHit";
      exports[2].Name = L"ClosestHit";
      exports[3].Name = L"Miss";
      D3D12_DXIL_LIBRARY_DESC library{};
      library.DXILLibrary = {kRayTracingDxil, kRayTracingDxilSize};
      library.NumExports = 4;
      library.pExports = exports;
      D3D12_HIT_GROUP_DESC hitGroup{};
      hitGroup.HitGroupExport = L"HitGroup";
      hitGroup.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
      hitGroup.AnyHitShaderImport = L"AnyHit";
      hitGroup.ClosestHitShaderImport = L"ClosestHit";
      D3D12_RAYTRACING_SHADER_CONFIG shaderConfig{};
      shaderConfig.MaxPayloadSizeInBytes = 32;
      shaderConfig.MaxAttributeSizeInBytes = 8;
      D3D12_GLOBAL_ROOT_SIGNATURE globalRoot{};
      globalRoot.pGlobalRootSignature = rtRoot_.Get();
      D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig{};
      pipelineConfig.MaxTraceRecursionDepth = 1;
      D3D12_STATE_SUBOBJECT subobjects[5]{};
      subobjects[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
      subobjects[0].pDesc = &library;
      subobjects[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
      subobjects[1].pDesc = &hitGroup;
      subobjects[2].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;
      subobjects[2].pDesc = &shaderConfig;
      subobjects[3].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;
      subobjects[3].pDesc = &globalRoot;
      subobjects[4].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;
      subobjects[4].pDesc = &pipelineConfig;
      D3D12_STATE_OBJECT_DESC desc{};
      desc.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
      desc.NumSubobjects = 5;
      desc.pSubobjects = subobjects;
      if (FAILED(device_->CreateStateObject(&desc, IID_PPV_ARGS(rtState_.GetAddressOf())))) {
         return fail("DXR world-space pipeline state creation failed");
      }
   }

   // --- 5. Descriptor heap, SBT, and constant buffers ---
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
   {
      if (!create_buffer(device_.Get(), kShaderTableRecordSize * 3, D3D12_RESOURCE_FLAG_NONE,
             D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, sbt_)) {
         return fail("ray tracing shader binding table creation failed");
      }
      Microsoft::WRL::ComPtr<ID3D12StateObjectProperties> properties;
      if (FAILED(rtState_.As(&properties))) {
         return fail("ray tracing state object properties unavailable");
      }
      const void *rayGenId = properties->GetShaderIdentifier(L"RayGen");
      const void *missId = properties->GetShaderIdentifier(L"Miss");
      const void *hitId = properties->GetShaderIdentifier(L"HitGroup");
      if (rayGenId == nullptr || missId == nullptr || hitId == nullptr) {
         return fail("ray tracing shader identifiers unavailable");
      }
      void *mapped = nullptr;
      if (FAILED(sbt_->Map(0, nullptr, &mapped))) {
         return fail("ray tracing shader binding table map failed");
      }
      std::memset(mapped, 0, kShaderTableRecordSize * 3);
      std::memcpy(mapped, rayGenId, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
      std::memcpy(static_cast<unsigned char *>(mapped) + kShaderTableRecordSize,
         missId, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
      std::memcpy(static_cast<unsigned char *>(mapped) + kShaderTableRecordSize * 2,
         hitId, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
      sbt_->Unmap(0, nullptr);
      sbtRayGen_ = sbt_->GetGPUVirtualAddress();
      sbtMiss_ = sbtRayGen_ + kShaderTableRecordSize;
      sbtHitGroup_ = sbtRayGen_ + kShaderTableRecordSize * 2;
   }
   if (!create_buffer(device_.Get(), 256, D3D12_RESOURCE_FLAG_NONE,
          D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, constants_)
       || !create_buffer(device_.Get(), 1024, D3D12_RESOURCE_FLAG_NONE,
          D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, keyframeConstants_)
       || !create_buffer(device_.Get(), 256, D3D12_RESOURCE_FLAG_NONE,
          D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, scrollConstants_)) {
      return fail("ray tracing constant buffer creation failed");
   }
   if (!ensure_world_caches(reason)) {
      return false;
   }

   available_ = true;
   status_ = options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1
      ? "dxr-1.1-world" : "dxr-1.0-world";
   return true;
}

bool RayTracingRenderer::ensure_world_caches(std::string *reason)
{
   if (worldCachesReady_) return true;
   if (!create_texture2d(device_.Get(), kSkyProbeSize, kSkyProbeSize, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, skyProbe_)
       || !create_texture3d(device_.Get(), kVoxelX, kVoxelY, kVoxelZ, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, voxelGrid_)) {
      if (reason != nullptr) *reason = "world-space sky/voxel cache creation failed";
      return false;
   }
   skyProbeState_ = D3D12_RESOURCE_STATE_COMMON;
   voxelGridState_ = D3D12_RESOURCE_STATE_COMMON;
   worldCachesReady_ = true;
   worldCachesNeedClear_ = true;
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
   keyframeWidth_ = std::max(64u, (width + 1u) / 2u);
   keyframeHeight_ = std::max(64u, (height + 1u) / 2u);
   UINT scale = 1;
   scale = std::max(scale, (width + kMaxGridWidth - 1) / kMaxGridWidth);
   scale = std::max(scale, (height + kMaxGridHeight - 1) / kMaxGridHeight);
   gridWidth_ = std::max(2u, width / scale);
   gridHeight_ = std::max(2u, height / scale);
   vertexCount_ = gridWidth_ * gridHeight_;
   indexCount_ = 2 * (gridWidth_ - 1) * (gridHeight_ - 1) * 3;

   if (!create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, rawRefl_)
       || !create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, rawGiAo_)
       || !create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyRefl_[0])
       || !create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyRefl_[1])
       || !create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyGiAo_[0])
       || !create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyGiAo_[1])
       || !create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R32_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, prevDepth_[0])
       || !create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R32_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, prevDepth_[1])) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing intermediate/history texture creation failed";
      return false;
   }

   const UINT64 vertexBytes = static_cast<UINT64>(vertexCount_) * sizeof(float) * 4;
   const UINT64 indexBytes = static_cast<UINT64>(indexCount_) * sizeof(std::uint32_t);

   // Query BLAS prebuild sizes once (all 8 keyframe slots share the exact same mesh dimensions).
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
   blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
   blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   blasInputs.NumDescs = 1;
   blasInputs.pGeometryDescs = &probeGeom;
   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasInfo{};
   device_->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasInfo);
   if (blasInfo.ResultDataMaxSizeInBytes == 0 || blasInfo.ScratchDataSizeInBytes == 0) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing BLAS prebuild info unavailable";
      return false;
   }

   if (!create_buffer(device_.Get(), blasInfo.ScratchDataSizeInBytes,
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
          || !create_buffer(device_.Get(), blasInfo.ResultDataMaxSizeInBytes,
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

   if (!create_buffer(device_.Get(), sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * kKeyframeSlots,
          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
          D3D12_HEAP_TYPE_UPLOAD, instanceBuffer_)) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing instance buffer creation failed";
      return false;
   }

   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
   tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
   tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
   tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   tlasInputs.NumDescs = kKeyframeSlots;
   tlasInputs.InstanceDescs = instanceBuffer_->GetGPUVirtualAddress();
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
   ID3D12Resource *output, const RayTracingFrameParams &params)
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
      available_ = false;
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

   // Evict any cached keyframes that are > 280 studs away (entered a new map area).
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      if (i == liveSlot_ || !keyframes_[i].valid) continue;
      const float dx = camPos[0] - keyframes_[i].cameraPos[0];
      const float dy = camPos[1] - keyframes_[i].cameraPos[1];
      const float dz = camPos[2] - keyframes_[i].cameraPos[2];
      if (dx * dx + dy * dy + dz * dz > 280.0f * 280.0f) {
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
   const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = heap_->GetCPUDescriptorHandleForHeapStart();
   const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = heap_->GetGPUDescriptorHandleForHeapStart();
   auto cpuAt = [&](UINT slot) {
      D3D12_CPU_DESCRIPTOR_HANDLE handle = cpuStart;
      handle.ptr += static_cast<SIZE_T>(slot) * descriptorSize_;
      return handle;
   };
   auto gpuAt = [&](UINT slot) {
      D3D12_GPU_DESCRIPTOR_HANDLE handle = gpuStart;
      handle.ptr += static_cast<UINT64>(slot) * descriptorSize_;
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
   write_tex2d_srv(kSlotRtSkyProbe, skyProbe_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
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
   // DXR UAVs (14..15)
   write_tex2d_uav(kSlotRtRawReflUav, rawRefl_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotRtRawGiAoUav, rawGiAo_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   // Compute SRVs (16..23)
   write_tex2d_srv(kSlotCsColour, colour, colourFormat);
   write_tex2d_srv(kSlotCsDepth, depth, DXGI_FORMAT_R32_FLOAT);
   write_tex2d_srv(kSlotCsMotion, motion, DXGI_FORMAT_R16G16_FLOAT);
   write_tex2d_srv(kSlotCsRawRefl, rawRefl_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsRawGiAo, rawGiAo_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsHistReflR, historyRefl_[readIndex].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsHistGiAoR, historyGiAo_[readIndex].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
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
   }

   // Compute Denoise/Composite UAVs (28..31)
   write_tex2d_uav(kSlotCsOutputUav, output, DXGI_FORMAT_R8G8B8A8_UNORM);
   write_tex2d_uav(kSlotCsHistReflW, historyRefl_[writeIndex].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsHistGiAoW, historyGiAo_[writeIndex].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsPrevDepthW, prevDepth_[writeIndex].Get(), DXGI_FORMAT_R32_FLOAT);

   // Compute Keyframe Copy UAV (32..35; fill 33..35 with valid dummy UAVs for Debug Layer)
   write_tex2d_uav(kSlotCsKeyframeCopyUav, liveKf.colourTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 1, historyRefl_[writeIndex].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 2, historyGiAo_[writeIndex].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 3, prevDepth_[writeIndex].Get(), DXGI_FORMAT_R32_FLOAT);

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
         inst.InstanceMask = 0xFF;
         // Live slot is FORCE_OPAQUE (skips AnyHit in hardware!); cached
         // keyframes are FORCE_NON_OPAQUE (run AnyHit for live-depth carving!).
         inst.Flags = (i == liveSlot_)
            ? (D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE | D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE)
            : (D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE | D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE);
         inst.AccelerationStructure = keyframes_[i].blasResult->GetGPUVirtualAddress();
      }

      void *mapped = nullptr;
      if (FAILED(instanceBuffer_->Map(0, nullptr, &mapped))) return false;
      std::memcpy(mapped, instances, sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * activeInstances);
      instanceBuffer_->Unmap(0, nullptr);

      if (FAILED(keyframeConstants_->Map(0, nullptr, &mapped))) return false;
      std::memset(mapped, 0, 1024);
      std::memcpy(mapped, &kfConst, sizeof(kfConst));
      keyframeConstants_->Unmap(0, nullptr);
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
      tc.rtParams2[3] = static_cast<float>(params.frameIndex % 100000u) * 0.61803398875f;
      tc.rtParams3[0] = params.rayLength;
      tc.rtParams3[1] = static_cast<float>(std::clamp(params.aoSamples, 1, 4));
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
      tc.cacheParams[3] = 0.0f;
      void *mapped = nullptr;
      if (FAILED(constants_->Map(0, nullptr, &mapped))) return false;
      std::memcpy(mapped, &tc, sizeof(tc));
      constants_->Unmap(0, nullptr);
   }
   if (needVoxelScrollClear) {
      ScrollConstants sc{};
      sc.scrollDelta[0] = scrollDelta[0];
      sc.scrollDelta[1] = scrollDelta[1];
      sc.scrollDelta[2] = scrollDelta[2];
      sc.newCellOrigin[0] = voxelCellOrigin_[0];
      sc.newCellOrigin[1] = voxelCellOrigin_[1];
      sc.newCellOrigin[2] = voxelCellOrigin_[2];
      void *mapped = nullptr;
      if (SUCCEEDED(scrollConstants_->Map(0, nullptr, &mapped))) {
         std::memset(mapped, 0, 256);
         std::memcpy(mapped, &sc, sizeof(sc));
         scrollConstants_->Unmap(0, nullptr);
      }
   }

   // --- Bind descriptor heap & transition compute resources ---
   ID3D12DescriptorHeap *heaps[] = {heap_.Get()};
   list->SetDescriptorHeaps(1, heaps);

   if (liveKf.geometryState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
      D3D12_RESOURCE_BARRIER toUav[2] = {
         transition_barrier(liveKf.vertexBuffer.Get(), liveKf.geometryState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
         transition_barrier(liveKf.indexBuffer.Get(), liveKf.geometryState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
      list->ResourceBarrier(2, toUav);
      liveKf.geometryState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
   }
   emit_transition(list, skyProbe_.Get(), skyProbeState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
   emit_transition(list, voxelGrid_.Get(), voxelGridState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
   // Ensure all keyframe colour textures are in ALL_SHADER_RESOURCE before DXR
   // (liveKf.colourTex transitions to UAV briefly below if captured).
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      if (i == liveSlot_ && captureKeyframe) continue;
      emit_transition(list, keyframes_[i].colourTex.Get(), keyframes_[i].colourState,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
   }
   // Ensure read history/prevDepth are in ALL_SHADER_RESOURCE for DenoiseAndComposite.
   emit_transition(list, historyRefl_[readIndex].Get(), historyReflState_[readIndex],
      D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
   emit_transition(list, historyGiAo_[readIndex].Get(), historyGiAoState_[readIndex],
      D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
   emit_transition(list, prevDepth_[readIndex].Get(), prevDepthState_[readIndex],
      D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
   emit_transition(list, historyRefl_[writeIndex].Get(), historyReflState_[writeIndex],
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
   emit_transition(list, historyGiAo_[writeIndex].Get(), historyGiAoState_[writeIndex],
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
   emit_transition(list, prevDepth_[writeIndex].Get(), prevDepthState_[writeIndex],
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
   // Keep rawRefl_ / rawGiAo_ in UAV for DXR output.
   emit_transition(list, rawRefl_.Get(), rawReflState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
   emit_transition(list, rawGiAo_.Get(), rawGiAoState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

   // --- 1. Compute Prepass: mesh build + sky/voxel world cache update ---
   list->SetComputeRootSignature(computeRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvBase));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavGeomBase));
   list->SetComputeRootConstantBufferView(2, constants_->GetGPUVirtualAddress());
   list->SetComputeRootConstantBufferView(3, scrollConstants_->GetGPUVirtualAddress());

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
   } else if (needVoxelScrollClear) {
      list->SetPipelineState(scrollClearVoxelsPso_.Get());
      list->Dispatch(kVoxelX / 4, kVoxelY / 4, kVoxelZ / 4);
      D3D12_RESOURCE_BARRIER vb = uav_barrier(voxelGrid_.Get());
      list->ResourceBarrier(1, &vb);
   }

   if (params.worldCacheEnabled) {
      list->SetPipelineState(updateSkyProbePso_.Get());
      list->Dispatch(64 / 8, (36 + 7) / 8, 1);
      list->SetPipelineState(injectVoxelsPso_.Get());
      list->Dispatch(64 / 8, (36 + 7) / 8, 1);
   }

   // Snapshot live colour into liveKf.colourTex if we are keeping this frame as a keyframe.
   if (captureKeyframe) {
      emit_transition(list, liveKf.colourTex.Get(), liveKf.colourState,
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavCopyBase));
      list->SetPipelineState(copyKeyframePso_.Get());
      list->Dispatch((keyframeWidth_ + 7) / 8, (keyframeHeight_ + 7) / 8, 1);
      D3D12_RESOURCE_BARRIER cb = uav_barrier(liveKf.colourTex.Get());
      list->ResourceBarrier(1, &cb);
      emit_transition(list, liveKf.colourTex.Get(), liveKf.colourState,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
   } else {
      emit_transition(list, liveKf.colourTex.Get(), liveKf.colourState,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
   }

   // Transition live geometry buffers -> SRV for BLAS build; sky/voxels -> SRV for DXR.
   D3D12_RESOURCE_BARRIER geomUavBarriers[2] = {
      uav_barrier(liveKf.vertexBuffer.Get()), uav_barrier(liveKf.indexBuffer.Get())};
   list->ResourceBarrier(2, geomUavBarriers);
   D3D12_RESOURCE_BARRIER toGeomInput[2] = {
      transition_barrier(liveKf.vertexBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
      transition_barrier(liveKf.indexBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
   list->ResourceBarrier(2, toGeomInput);
   liveKf.geometryState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

   emit_transition(list, skyProbe_.Get(), skyProbeState_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
   emit_transition(list, voxelGrid_.Get(), voxelGridState_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);

   // --- 2. Build live BLAS + 1..8-instance World-Space TLAS ---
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
   blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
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
   tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
   tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   tlasInputs.NumDescs = activeInstances;
   tlasInputs.InstanceDescs = instanceBuffer_->GetGPUVirtualAddress();
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasBuild{};
   tlasBuild.Inputs = tlasInputs;
   tlasBuild.ScratchAccelerationStructureData = tlasScratch_->GetGPUVirtualAddress();
   tlasBuild.DestAccelerationStructureData = tlasResult_->GetGPUVirtualAddress();
   list4->BuildRaytracingAccelerationStructure(&tlasBuild, 0, nullptr);
   D3D12_RESOURCE_BARRIER tlasBarrier = uav_barrier(tlasResult_.Get());
   list4->ResourceBarrier(1, &tlasBarrier);

   // --- 3. Hardware DXR World-Space Trace ---
   list->SetComputeRootSignature(rtRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotRtSrvBase));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotRtUavBase));
   list->SetComputeRootConstantBufferView(2, constants_->GetGPUVirtualAddress());
   list->SetComputeRootConstantBufferView(3, keyframeConstants_->GetGPUVirtualAddress());
   list4->SetPipelineState1(rtState_.Get());
   D3D12_DISPATCH_RAYS_DESC rays{};
   rays.RayGenerationShaderRecord.StartAddress = sbtRayGen_;
   rays.RayGenerationShaderRecord.SizeInBytes = kShaderTableRecordSize;
   rays.MissShaderTable.StartAddress = sbtMiss_;
   rays.MissShaderTable.SizeInBytes = kShaderTableRecordSize;
   rays.MissShaderTable.StrideInBytes = kShaderTableRecordSize;
   rays.HitGroupTable.StartAddress = sbtHitGroup_;
   rays.HitGroupTable.SizeInBytes = kShaderTableRecordSize;
   rays.HitGroupTable.StrideInBytes = kShaderTableRecordSize;
   rays.Width = width_;
   rays.Height = height_;
   rays.Depth = 1;
   list4->DispatchRays(&rays);

   // --- 4. Edge-Aware Spatial-Temporal Denoise & Physical Composite ---
   D3D12_RESOURCE_BARRIER rawDone[2] = {
      uav_barrier(rawRefl_.Get()), uav_barrier(rawGiAo_.Get())};
   list->ResourceBarrier(2, rawDone);
   emit_transition(list, rawRefl_.Get(), rawReflState_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
   emit_transition(list, rawGiAo_.Get(), rawGiAoState_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);

   list->SetComputeRootSignature(computeRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvBase));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavDenoiseBase));
   list->SetComputeRootConstantBufferView(2, constants_->GetGPUVirtualAddress());
   list->SetComputeRootConstantBufferView(3, keyframeConstants_->GetGPUVirtualAddress());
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
