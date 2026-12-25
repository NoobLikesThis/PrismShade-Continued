// World-Space Hardware Ray Tracing (DXR 1.1) pass for the Under-UI scene.
//
// Solves the screen-space SSR cutoff/occlusion problem by combining:
//   1. An 8-instance persistent World-Space Keyframe BLAS/TLAS:
//      - Slot `liveSlot`: live current frame world-space mesh (FORCE_OPAQUE).
//      - Up to 7 persistent world-space keyframe BLASes captured from recent
//        camera angles/positions (FORCE_NON_OPAQUE), with their own captured
//        colour buffers and view-projection matrices.
//      - AnyHit performs live-depth free-space carving on cached keyframes so
//        moved/disappeared objects never leave ghost reflections while keeping
//        off-screen, behind-camera, and occluded geometry at full sharpness.
//   2. A persistent 64x32x64 toroidal 3D World-Space Radiance Voxel Clipmap
//      centered on the camera (fallback when a ray misses all 8 BLASes).
//   3. A persistent 256x256 360-degree World-Space Octahedral Sky Probe
//      (true directional sky/sun reflection with zero screen-top smearing).
//
// Outputs demodulated RawRefl (rgb = reflection radiance, a = confidence) and
// RawGiAo (rgb = diffuse GI bounce, a = AO) for the edge-aware spatial-temporal
// denoiser + physical composite pass (keeping base game textures 100% sharp).

struct RayPayload
{
    // rgb = radiance at hit, w = 1 on hit / 0 on miss.
    float4 colour;
    // x = hit distance along ray, y = hit confidence (1.0 live, 0.95 cached).
    float2 distConf;
};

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
RaytracingAccelerationStructure SceneBVH : register(t3);
Texture2D<float4> SkyProbeTex : register(t4);
Texture3D<float4> VoxelGridTex : register(t5);
Texture2D<float4> KeyframeColours[8] : register(t6);

RWTexture2D<float4> RawReflOut : register(u0);
RWTexture2D<float4> RawGiAoOut : register(u1);

SamplerState LinearSampler : register(s0);
SamplerState WrapLinearSampler : register(s1);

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
    // x = keyframeW, y = keyframeH, z = skyProbeSize, w = unused.
    float4 cacheParams;
};

cbuffer KeyframeParams : register(b1)
{
    KeyframeData Keyframes[8];
};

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

// Interleaved gradient noise + R2 low-discrepancy sequence: converges cleanly
// under temporal accumulation without salt-and-pepper sparkle.
float ign(float2 pixel, float seed)
{
    float2 p = pixel + float2(seed * 5.588238, seed * 7.123456);
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float2 sample_xi(float2 pixel, float seed, float sampleIdx)
{
    float a = ign(pixel, seed + sampleIdx * 1.6180339);
    float b = frac(a * 1.6180339 + ign(pixel.yx + float2(17.0, 31.0), seed + sampleIdx * 2.3247179));
    return float2(a, b);
}

float3 hemisphere_direction(float3 n, float2 xi)
{
    float phi = 2.0 * RT_PI * xi.x;
    float r = sqrt(xi.y);
    float3 axis = abs(n.y) < 0.99 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);
    float3 tangent = normalize(cross(axis, n));
    float3 bitangent = cross(n, tangent);
    return normalize(tangent * (cos(phi) * r) + bitangent * (sin(phi) * r)
        + n * sqrt(max(0.0, 1.0 - xi.y)));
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

float3 surface_normal(int2 pixel, float2 uv, float depth, float3 world, float3 viewDir)
{
    int2 limit = int2(screenParams.x, screenParams.y);
    float2 texel = float2(screenParams.z, screenParams.w);
    float2 uvL = uv - float2(texel.x, 0.0);
    float2 uvR = uv + float2(texel.x, 0.0);
    float2 uvU = uv - float2(0.0, texel.y);
    float2 uvD = uv + float2(0.0, texel.y);
    float dL = raw_depth_at(pixel + int2(-1, 0), limit);
    float dR = raw_depth_at(pixel + int2(1, 0), limit);
    float dU = raw_depth_at(pixel + int2(0, -1), limit);
    float dD = raw_depth_at(pixel + int2(0, 1), limit);
    float3 pL = dL > 1e-6 ? unproject_uv(uvL, dL) : world;
    float3 pR = dR > 1e-6 ? unproject_uv(uvR, dR) : world;
    float3 pU = dU > 1e-6 ? unproject_uv(uvU, dU) : world;
    float3 pD = dD > 1e-6 ? unproject_uv(uvD, dD) : world;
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

float4 trace_voxel_grid(float3 origin, float3 dir, float maxDist)
{
    float voxelSize = max(0.5, voxelOrigin.w);
    float3 gridExtent = float3(64.0, 32.0, 64.0) * voxelSize;
    float3 halfExtent = gridExtent * 0.5;
    float3 minBound = voxelOrigin.xyz - halfExtent + voxelSize;
    float3 maxBound = voxelOrigin.xyz + halfExtent - voxelSize;

    float t = voxelSize * 1.4;
    float stepLen = voxelSize * 0.85;
    float maxT = min(maxDist, halfExtent.x * 1.3);
    [loop]
    for (int i = 0; i < 28; ++i)
    {
        if (t > maxT) break;
        float3 p = origin + dir * t;
        if (any(p < minBound) || any(p > maxBound)) break;
        float3 uvw = frac(p / gridExtent);
        float4 v = VoxelGridTex.SampleLevel(WrapLinearSampler, uvw, 0);
        if (v.a > 0.28)
        {
            return float4(v.rgb / max(v.a, 0.001), saturate(v.a));
        }
        t += stepLen;
        stepLen *= 1.07;
    }
    return float4(0.0, 0.0, 0.0, 0.0);
}

float4 sample_sky_probe(float3 dir)
{
    float2 octUV = oct_encode(dir);
    float4 direct = SkyProbeTex.SampleLevel(LinearSampler, octUV, 0);
    if (direct.a > 0.08)
    {
        return float4(direct.rgb / max(direct.a, 0.001), saturate(direct.a * 2.0));
    }
    // Smooth elevation-ring fallback for sky directions not yet looked at directly.
    float3 accum = float3(0.0, 0.0, 0.0);
    float wSum = 0.0;
    float elev = clamp(dir.y, 0.05, 0.92);
    float r = sqrt(max(0.0, 1.0 - elev * elev));
    static const float2 kDirs[6] = {
        float2(1.0, 0.0), float2(-1.0, 0.0), float2(0.0, 1.0),
        float2(0.0, -1.0), float2(0.707, 0.707), float2(-0.707, -0.707)
    };
    [unroll]
    for (int i = 0; i < 6; ++i)
    {
        float3 probeDir = float3(kDirs[i].x * r, elev, kDirs[i].y * r);
        float4 s = SkyProbeTex.SampleLevel(LinearSampler, oct_encode(probeDir), 0);
        if (s.a > 0.04)
        {
            accum += (s.rgb / max(s.a, 0.001)) * s.a;
            wSum += s.a;
        }
    }
    if (wSum > 0.01)
    {
        return float4(accum / wSum, 0.65);
    }
    // Ultimate first-frame sky fallback before any sky pixel has been seen.
    float3 zenith = float3(0.18, 0.28, 0.45);
    float3 horizon = float3(0.42, 0.50, 0.60);
    float t = saturate(dir.y * 0.5 + 0.5);
    return float4(lerp(horizon, zenith, t), 0.35);
}

[shader("raygeneration")]
void RayGen()
{
    uint2 pixel = DispatchRaysIndex().xy;
    uint2 dims = DispatchRaysDimensions().xy;
    if (pixel.x >= dims.x || pixel.y >= dims.y) return;

    float2 dimsF = float2(dims);
    float2 uv = (float2(pixel) + 0.5) / dimsF;
    float depth = DepthTex.Load(int3(pixel, 0));
    if (!(depth == depth) || abs(depth) > 1000.0) depth = 0.0;

    if (depth <= 1e-6)
    {
        RawReflOut[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        RawGiAoOut[pixel] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    float3 world = unproject_uv(uv, depth);
    float3 viewDir = cameraPos.xyz - world;
    float viewLength = length(viewDir);
    if (viewLength <= 1e-5)
    {
        RawReflOut[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        RawGiAoOut[pixel] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    viewDir /= viewLength;

    int2 ipixel = int2(pixel);
    float2 pixelF = float2(pixel);
    float seed = rtParams2.w;
    float3 n = surface_normal(ipixel, uv, depth, world, viewDir);
    float originOffset = max(0.02, viewLength * 0.0022);
    float3 origin = world + n * originOffset;
    bool useWorldCache = rtParams3.z > 0.5;

    // --- 1. Hardware DXR World-Space Reflection Ray ---
    float2 reflXi = sample_xi(pixelF, seed, 0.0);
    float3 reflDir = reflect(-viewDir, n);
    if (dot(reflDir, n) < 0.02) reflDir = normalize(reflDir + n * 0.15);
    reflDir = cone_direction(reflDir, rtParams.y, reflXi);

    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = reflDir;
    ray.TMin = 0.005;
    ray.TMax = max(0.5, rtParams3.x);

    RayPayload payload;
    payload.colour = float4(0.0, 0.0, 0.0, 0.0);
    payload.distConf = float2(0.0, 0.0);
    TraceRay(SceneBVH, RAY_FLAG_NONE, 0xFF, 0, 1, 0, ray, payload);

    float3 reflColour = payload.colour.rgb;
    float reflConfidence = payload.distConf.y;

    if (payload.colour.w < 0.5)
    {
        bool hitVoxel = false;
        if (useWorldCache)
        {
            float4 vox = trace_voxel_grid(origin, reflDir, ray.TMax);
            if (vox.a > 0.25)
            {
                reflColour = vox.rgb;
                reflConfidence = 0.78 * vox.a;
                hitVoxel = true;
            }
        }
        if (!hitVoxel)
        {
            if (useWorldCache)
            {
                float4 sky = sample_sky_probe(reflDir);
                reflColour = sky.rgb;
                reflConfidence = sky.a;
            }
            else
            {
                // Screen-space-only mode (for A/B comparison when World Cache is off).
                int skyY = clamp((int)(screenParams.y * 0.06), 0, (int)dims.y - 1);
                int skyX = clamp((int)pixel.x, 0, (int)dims.x - 1);
                reflColour = ColourTex.Load(int3(skyX, skyY, 0)).rgb * 0.5;
                reflConfidence = 0.4;
            }
        }
    }

    // --- 2. World-Space Hemisphere Rays (AO + Single-Bounce Diffuse GI) ---
    float occlusion = 0.0;
    float3 bounce = float3(0.0, 0.0, 0.0);
    int aoSamples = clamp((int)rtParams3.y, 1, 4);
    float aoRadius = max(0.05, rtParams.z);
    for (int s = 0; s < 4; ++s)
    {
        if (s >= aoSamples) break;
        float2 xi = sample_xi(pixelF, seed, (float)(s + 1));
        float3 hemi = hemisphere_direction(n, xi);
        RayDesc aoRay;
        aoRay.Origin = origin;
        aoRay.Direction = hemi;
        aoRay.TMin = 0.005;
        aoRay.TMax = aoRadius;
        RayPayload aoPayload;
        aoPayload.colour = float4(0.0, 0.0, 0.0, 0.0);
        aoPayload.distConf = float2(0.0, 0.0);
        TraceRay(SceneBVH, RAY_FLAG_NONE, 0xFF, 0, 1, 0, aoRay, aoPayload);
        if (aoPayload.colour.w > 0.5)
        {
            float falloff = saturate(1.0 - aoPayload.distConf.x / aoRadius);
            occlusion += falloff;
            bounce += aoPayload.colour.rgb * falloff;
        }
    }
    float invSamples = 1.0 / (float)aoSamples;
    occlusion *= invSamples;
    bounce *= invSamples;
    float ao = saturate(1.0 - occlusion * rtParams.w);

    RawReflOut[pixel] = float4(max(reflColour, float3(0.0, 0.0, 0.0)), saturate(reflConfidence));
    RawGiAoOut[pixel] = float4(max(bounce, float3(0.0, 0.0, 0.0)), ao);
}

[shader("anyhit")]
void AnyHit(inout RayPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
    uint sid = InstanceID();
    uint liveSlot = (uint)(cameraPos.w + 0.5);
    if (sid == liveSlot) return;

    // Prevent coplanar Z-fighting near the ray origin against older slightly
    // shifted keyframes.
    float t = RayTCurrent();
    float3 worldHit = WorldRayOrigin() + WorldRayDirection() * t;
    float camDist = length(worldHit - cameraPos.xyz);
    if (t < max(0.06, camDist * 0.012))
    {
        IgnoreHit();
        return;
    }

    // Ensure the hit projects strictly inside the cached keyframe's valid image
    // (rejects border stretching).
    KeyframeData kf = Keyframes[sid];
    if (kf.camPosValid.w < 0.5)
    {
        IgnoreHit();
        return;
    }
    float4 kfClip = mul_rows(kf.vp0, kf.vp1, kf.vp2, kf.vp3, float4(worldHit, 1.0));
    if (kfClip.w <= 1e-5)
    {
        IgnoreHit();
        return;
    }
    float2 kfNdc = kfClip.xy / kfClip.w;
    float2 kfUv = float2(kfNdc.x * 0.5 + 0.5, 0.5 - kfNdc.y * 0.5);
    if (kfUv.x < 0.01 || kfUv.x > 0.99 || kfUv.y < 0.01 || kfUv.y > 0.99)
    {
        IgnoreHit();
        return;
    }

    // Live-depth free-space carving:
    //   - Off-screen or behind the live camera -> ACCEPT (true off-screen RT!).
    //   - Behind a foreground occluder (hitDepth <= liveDepth) -> ACCEPT!
    //   - In empty air strictly in front of the live depth buffer -> IGNORE
    //     (instantly removes moved avatars/vehicles with zero ghosting).
    float4 liveClip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(worldHit, 1.0));
    if (liveClip.w > 1e-5)
    {
        float2 liveNdc = liveClip.xy / liveClip.w;
        float2 liveUv = float2(liveNdc.x * 0.5 + 0.5, 0.5 - liveNdc.y * 0.5);
        if (liveUv.x >= 0.005 && liveUv.x <= 0.995 && liveUv.y >= 0.005 && liveUv.y <= 0.995)
        {
            int2 dims = int2(screenParams.x, screenParams.y);
            int2 lp = clamp(int2(liveUv * screenParams.xy), int2(0, 0), dims - 1);
            float liveDepth = raw_depth_at(lp, dims);
            float hitDepth = liveClip.z / liveClip.w;
            if (hitDepth > liveDepth * 1.04 + 0.0006)
            {
                IgnoreHit();
                return;
            }
        }
    }
}

[shader("closesthit")]
void ClosestHit(inout RayPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
    uint sid = InstanceID();
    uint liveSlot = (uint)(cameraPos.w + 0.5);
    float3 world = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    float3 colour = float3(0.0, 0.0, 0.0);

    if (sid == liveSlot)
    {
        float4 clip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(world, 1.0));
        if (clip.w > 1e-6)
        {
            float2 ndc = clip.xy / clip.w;
            float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
            if (uv.x >= 0.0 && uv.x <= 1.0 && uv.y >= 0.0 && uv.y <= 1.0)
            {
                colour = ColourTex.SampleLevel(LinearSampler, uv, 0).rgb;
            }
        }
        payload.colour = float4(colour, 1.0);
        payload.distConf = float2(RayTCurrent(), 1.0);
    }
    else
    {
        KeyframeData kf = Keyframes[sid];
        float4 clip = mul_rows(kf.vp0, kf.vp1, kf.vp2, kf.vp3, float4(world, 1.0));
        if (clip.w > 1e-6)
        {
            float2 ndc = clip.xy / clip.w;
            float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
            if (uv.x >= 0.0 && uv.x <= 1.0 && uv.y >= 0.0 && uv.y <= 1.0)
            {
                colour = KeyframeColours[NonUniformResourceIndex(sid)].SampleLevel(LinearSampler, uv, 0).rgb;
            }
        }
        payload.colour = float4(colour, 1.0);
        payload.distConf = float2(RayTCurrent(), 0.95);
    }
}

[shader("miss")]
void Miss(inout RayPayload payload)
{
    payload.colour = float4(0.0, 0.0, 0.0, 0.0);
    payload.distConf = float2(RayTCurrent(), 0.0);
}
