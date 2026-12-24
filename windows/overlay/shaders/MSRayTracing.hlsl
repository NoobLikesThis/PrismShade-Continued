// Hardware ray tracing (DXR) pass for the Under-UI scene.
//
// Geometry is a screen-space grid mesh reconstructed in world space from the
// client's raw reversed-Z depth through the measured camera inverse view
// projection.  The ray tracer traces that mesh in hardware against the BLAS:
// one reflection ray plus up to a few hemisphere rays per pixel (AO and a
// single diffuse bounce), temporally accumulated with the camera motion
// vectors.  Colour is the Under-UI scene target, so the game's UI is not in the
// traced image.

struct RayPayload
{
    // rgb = radiance at the hit, w = 1 on hit / 0 on miss.
    float4 colour;
    // x = hit distance along the ray.
    float2 distPad;
};

RaytracingAccelerationStructure SceneBVH : register(t4);
Texture2D<float4> ColourTex : register(t0);
Texture2D<float> DepthTex : register(t1);
Texture2D<float2> MotionTex : register(t2);
Texture2D<float4> HistoryTex : register(t3);
RWTexture2D<float4> OutputTex : register(u0);
RWTexture2D<float4> HistoryOutTex : register(u1);
SamplerState LinearSampler : register(s0);

cbuffer FrameParams : register(b0)
{
    // Current inverse view-projection rows (row-major, column-vector math).
    float4 invVP0;
    float4 invVP1;
    float4 invVP2;
    float4 invVP3;
    // Current view-projection rows.
    float4 viewProj0;
    float4 viewProj1;
    float4 viewProj2;
    float4 viewProj3;
    // xyz = world camera position.
    float4 cameraPos;
    // x = gridW, y = gridH, z = depthW, w = depthH.
    float4 gridParams;
    // x = reflection strength, y = roughness, z = AO/bounce radius,
    // w = AO strength.
    float4 rtParams;
    // x = GI strength, y = temporal blend, z = frame reset, w = frame seed.
    float4 rtParams2;
    // x = reflection ray length, y = AO samples, z/w unused.
    float4 rtParams3;
    // x = width, y = height, z = 1/width, w = 1/height.
    float4 screenParams;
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

float2 random2(float2 p, float seed)
{
    float a = frac(sin(dot(p, float2(12.9898, 78.233)) + seed * 4.1414) * 43758.5453);
    float b = frac(sin(dot(p, float2(93.9898, 67.345)) + seed * 2.71828) * 24634.6345);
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
    float spread = saturate(roughness) * 0.55;
    if (spread < 0.0001) return direction;
    float phi = 2.0 * RT_PI * xi.x;
    float r = sqrt(xi.y) * spread;
    float3 axis = abs(direction.y) < 0.99 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);
    float3 tangent = normalize(cross(axis, direction));
    float3 bitangent = cross(direction, tangent);
    return normalize(direction + tangent * (cos(phi) * r) + bitangent * (sin(phi) * r));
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
    if (len < 0.000001) return viewDir;
    n /= len;
    if (dot(n, viewDir) < 0.0) n = -n;
    return n;
}

[shader("raygeneration")]
void RayGen()
{
    uint2 pixel = DispatchRaysIndex().xy;
    uint2 dims = DispatchRaysDimensions().xy;
    if (pixel.x >= dims.x || pixel.y >= dims.y) return;

    float2 dimsF = float2(dims);
    float2 uv = (float2(pixel) + 0.5) / dimsF;
    float3 base = ColourTex.Load(int3(pixel, 0)).rgb;
    float depth = DepthTex.Load(int3(pixel, 0));
    if (!(depth == depth) || abs(depth) > 1000.0) depth = 0.0;

    float3 current = base;
    float seed = rtParams2.w;
    int2 ipixel = int2(pixel);
    float2 pixelF = float2(pixel);

    if (depth > 1e-6)
    {
        float3 world = unproject_uv(uv, depth);
        float3 viewDir = cameraPos.xyz - world;
        float viewLength = length(viewDir);
        if (viewLength > 1e-5)
        {
            viewDir /= viewLength;
            float3 n = surface_normal(ipixel, uv, depth, world, viewDir);
            float ndv = saturate(dot(n, viewDir));
            float originOffset = max(0.01, viewLength * 0.0015);
            float3 origin = world + n * originOffset;

            // --- reflection ray ---
            float2 reflRandom = random2(pixelF, seed + 1.37);
            float3 reflDir = reflect(-viewDir, n);
            if (dot(reflDir, n) < 0.0) reflDir = n;
            reflDir = cone_direction(reflDir, rtParams.y, reflRandom);

            RayDesc ray;
            ray.Origin = origin;
            ray.Direction = reflDir;
            ray.TMin = 0.001;
            ray.TMax = max(0.1, rtParams3.x);
            RayPayload payload;
            payload.colour = float4(0.0, 0.0, 0.0, 0.0);
            payload.distPad = float2(0.0, 0.0);
            TraceRay(SceneBVH, RAY_FLAG_NONE, 0xFF, 0, 1, 0, ray, payload);

            float3 reflColour = payload.colour.rgb;
            float reflConfidence = 1.0;
            if (payload.colour.w < 0.5)
            {
                // Miss: a cheap sky/environment probe from the top band of the
                // current Under-UI frame (no geometry outside the screen mesh).
                int skyY = clamp((int)(screenParams.y * 0.06), 0, (int)dims.y - 1);
                int skyX = clamp((int)pixel.x, 0, (int)dims.x - 1);
                reflColour = ColourTex.Load(int3(skyX, skyY, 0)).rgb * 0.5;
                reflConfidence = 0.5;
            }
            float fresnel = 0.04 + 0.96 * pow(1.0 - ndv, 5.0);
            float3 reflection = reflColour * (fresnel * rtParams.x * reflConfidence);

            // --- hemisphere rays: AO and single-bounce diffuse ---
            float occlusion = 0.0;
            float3 bounce = float3(0.0, 0.0, 0.0);
            int aoSamples = clamp((int)rtParams3.y, 1, 4);
            float aoRadius = max(0.05, rtParams.z);
            for (int s = 0; s < 4; ++s)
            {
                if (s >= aoSamples) break;
                float2 xi = random2(pixelF, seed + 5.11 + (float)s * 3.17);
                float3 hemi = hemisphere_direction(n, xi);
                RayDesc aoRay;
                aoRay.Origin = origin;
                aoRay.Direction = hemi;
                aoRay.TMin = 0.001;
                aoRay.TMax = aoRadius;
                RayPayload aoPayload;
                aoPayload.colour = float4(0.0, 0.0, 0.0, 0.0);
                aoPayload.distPad = float2(0.0, 0.0);
                TraceRay(SceneBVH, RAY_FLAG_NONE, 0xFF, 0, 1, 0, aoRay, aoPayload);
                if (aoPayload.colour.w > 0.5)
                {
                    occlusion += 1.0;
                    float weight = saturate(1.0 - aoPayload.distPad.x / aoRadius);
                    bounce += aoPayload.colour.rgb * weight;
                }
            }
            float samples = (float)aoSamples;
            occlusion /= samples;
            bounce /= samples;
            float ao = saturate(1.0 - occlusion * rtParams.w);
            current = base * ao + reflection + base * bounce * rtParams2.x;
            current = max(current, float3(0.0, 0.0, 0.0));
        }
    }

    // --- temporal accumulation with motion vectors ---
    float3 result = current;
    if (rtParams2.z < 0.5)
    {
        float2 motion = MotionTex.Load(int3(pixel, 0)).xy;
        if (!(motion.x == motion.x) || !(motion.y == motion.y)) motion = float2(0.0, 0.0);
        float2 previousUV = uv + motion;
        if (previousUV.x >= 0.0 && previousUV.x <= 1.0
            && previousUV.y >= 0.0 && previousUV.y <= 1.0)
        {
            float4 history = HistoryTex.SampleLevel(LinearSampler, previousUV, 0);
            if (history.a > 0.5 && history.r == history.r)
            {
                float difference = length(current - history.rgb);
                float reject = 1.0 / (1.0 + difference * 12.0);
                float attenuation = saturate(1.0 - length(motion) * 0.5);
                float blend = saturate(rtParams2.y) * reject * attenuation;
                result = lerp(current, history.rgb, blend);
            }
        }
    }
    result = max(result, float3(0.0, 0.0, 0.0));
    OutputTex[pixel] = float4(result, 1.0);
    HistoryOutTex[pixel] = float4(result, 1.0);
}

[shader("closesthit")]
void ClosestHit(inout RayPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
    float3 world = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    float4 clip = mul_rows(viewProj0, viewProj1, viewProj2, viewProj3, float4(world, 1.0));
    float3 colour = float3(0.0, 0.0, 0.0);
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
    payload.distPad = float2(RayTCurrent(), 0.0);
}

[shader("miss")]
void Miss(inout RayPayload payload)
{
    payload.colour = float4(0.0, 0.0, 0.0, 0.0);
    payload.distPad = float2(RayTCurrent(), 0.0);
}
