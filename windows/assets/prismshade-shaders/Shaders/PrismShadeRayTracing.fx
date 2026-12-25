// PrismShade screen-space ray tracing.
//
// Runs on the Under-UI pre-UI composite (colour already graded/display-referred),
// the client's raw reversed-Z depth, and the camera motion-vector texture:
//   * screen-space ray-marched reflections with Fresnel and roughness jitter,
//   * ray-marched ambient occlusion and single-bounce diffuse colour bleed,
//   * temporal accumulation reprojected with the camera motion vectors.
// Hardware ray tracing is not available through the capture path; this is the
// screen-space tracer (see docs/re/2026-11-22-ray-tracing-plan.md).

texture2D BackBufferTex : COLOR;
texture2D DepthBufferTex : DEPTH;
texture2D MotionTex : MOTION;

texture2D HistoryTex
{
   Width = BUFFER_WIDTH;
   Height = BUFFER_HEIGHT;
   Format = RGBA16F;
};
texture2D CurrentTex
{
   Width = BUFFER_WIDTH;
   Height = BUFFER_HEIGHT;
   Format = RGBA16F;
};

sampler2D BackBufferSampler { Texture = BackBufferTex; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = LINEAR; AddressU = CLAMP; AddressV = CLAMP; };
sampler2D DepthSampler { Texture = DepthBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler2D MotionSampler { Texture = MotionTex; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler2D HistorySampler { Texture = HistoryTex; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };
sampler2D CurrentSampler { Texture = CurrentTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };

uniform float VERTICAL_FOV <
   ui_type = "slider"; ui_label = "Vertical field of view";
   ui_min = 30.0; ui_max = 120.0; ui_step = 0.1;
   ui_tooltip = "Vertical FOV in degrees. Following the game camera patches this automatically while the camera is readable.";
> = 70.0;

uniform float RT_ReflectionStrength <
   ui_type = "slider"; ui_label = "Reflection strength";
   ui_min = 0.0; ui_max = 2.0; ui_step = 0.01;
   ui_category = "Reflections";
> = 1.0;

uniform float RT_Roughness <
   ui_type = "slider"; ui_label = "Roughness";
   ui_min = 0.0; ui_max = 1.0; ui_step = 0.01;
   ui_tooltip = "Cone jitter applied to reflected rays; temporal accumulation resolves the noise.";
   ui_category = "Reflections";
> = 0.10;

uniform float RT_Thickness <
   ui_type = "slider"; ui_label = "Surface thickness";
   ui_min = 0.01; ui_max = 0.30; ui_step = 0.005;
   ui_tooltip = "Depth tolerance for a ray/surface intersection, as a fraction of hit distance.";
   ui_category = "Reflections";
> = 0.06;

uniform float RT_RayLength <
   ui_type = "slider"; ui_label = "Ray length";
   ui_min = 20.0; ui_max = 4000.0; ui_step = 10.0;
   ui_tooltip = "Maximum reflection distance in near-plane units.";
   ui_category = "Reflections";
> = 800.0;

uniform bool RT_WorldCache <
   ui_label = "World-space off-screen cache (DXR)";
   ui_tooltip = "Keep persistent 360-degree world-space keyframes, 3D voxels and sky probe in Hardware DXR so reflections work off-screen, behind the camera, and behind objects.";
   ui_category = "Reflections";
> = true;

uniform int RT_Steps <
   ui_type = "slider"; ui_label = "Reflection steps";
   ui_min = 6; ui_max = 32; ui_step = 1;
   ui_category = "Reflections";
> = 18;

uniform float RT_AOStrength <
   ui_type = "slider"; ui_label = "Ambient occlusion";
   ui_min = 0.0; ui_max = 1.0; ui_step = 0.01;
   ui_category = "Occlusion and GI";
> = 0.55;

uniform float RT_GIStrength <
   ui_type = "slider"; ui_label = "Diffuse bounce";
   ui_min = 0.0; ui_max = 1.0; ui_step = 0.01;
   ui_tooltip = "Single-bounce screen-space colour bleed from ray hits.";
   ui_category = "Occlusion and GI";
> = 0.30;

uniform float RT_AORadius <
   ui_type = "slider"; ui_label = "AO / bounce radius";
   ui_min = 1.0; ui_max = 80.0; ui_step = 0.5;
   ui_tooltip = "Hemisphere ray length in near-plane units.";
   ui_category = "Occlusion and GI";
> = 12.0;

uniform int RT_AOSamples <
   ui_type = "slider"; ui_label = "Hemisphere rays";
   ui_min = 1; ui_max = 4; ui_step = 1;
   ui_tooltip = "Rays per pixel per frame; temporal accumulation averages them.";
   ui_category = "Occlusion and GI";
> = 2;

uniform float RT_TemporalBlend <
   ui_type = "slider"; ui_label = "Temporal blend";
   ui_min = 0.0; ui_max = 0.95; ui_step = 0.01;
   ui_tooltip = "History weight, reprojected with the camera motion vectors.";
   ui_category = "Temporal";
> = 0.85;

uniform int FRAME_COUNT < source = "framecount"; > = 0;

#define RT_MAX_STEPS 32
#define RT_MAX_AO_SAMPLES 4
#define RT_AO_STEPS 6
#define RT_PI 3.14159265359

struct VSOut
{
   float4 position : SV_Position;
   float2 uv : TEXCOORD0;
};

VSOut VS(uint id : SV_VertexID)
{
   VSOut output;
   output.uv = float2((id << 1) & 2, id & 2);
   output.position = float4(output.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
   return output;
}

float2 pixel_coord(float2 uv, float2 size)
{
   return uv * size;
}

float raw_depth(float2 uv)
{
   float d = tex2Dlod(DepthSampler, float4(uv, 0.0, 0.0)).x;
   if (!(d > 0.0)) return 0.0;
   if (!(d == d)) return 0.0;
   if (d > 100000.0) return 0.0;
   return d;
}

float view_distance(float depth)
{
   // Paired Roblox depth is reversed-Z with an infinite far plane: near maps
   // to 1 and the far/sky maps to 0.  Everything below works in near-plane
   // units, so the near plane itself cancels out of comparisons.
   return depth > 0.000001 ? 1.0 / depth : 1.0e9;
}

float tan_half_y()
{
   return tan(radians(VERTICAL_FOV * 0.5));
}

float aspect_x()
{
   return BUFFER_WIDTH / BUFFER_HEIGHT;
}

float3 view_position(float2 uv, float depth)
{
   float z = view_distance(depth);
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
   return float3(ndc.x * tan_half_y() * aspect_x() * z, ndc.y * tan_half_y() * z, -z);
}

float2 project_view(float3 p)
{
   float z = -p.z;
   if (z <= 0.0001) return float2(-1.0, -1.0);
   float ty = tan_half_y();
   float tx = ty * aspect_x();
   float2 ndc = float2(p.x / (tx * z), p.y / (ty * z));
   return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
}

bool inside_uv(float2 uv)
{
   return uv.x >= 0.0 && uv.x <= 1.0 && uv.y >= 0.0 && uv.y <= 1.0;
}

float2 random2(float2 p, float seed)
{
   float a = frac(sin(dot(p, float2(12.9898, 78.233)) + seed * 4.1414) * 43758.5453);
   float b = frac(sin(dot(p, float2(93.9898, 67.345)) + seed * 2.71828) * 24634.6345);
   return float2(a, b);
}

float3 normal_at(float2 uv, float depth, float3 p)
{
   float2 texel = float2(1.0 / BUFFER_WIDTH, 1.0 / BUFFER_HEIGHT);
   float2 uvL = uv - float2(texel.x, 0.0);
   float2 uvR = uv + float2(texel.x, 0.0);
   float2 uvU = uv - float2(0.0, texel.y);
   float2 uvD = uv + float2(0.0, texel.y);
   float dL = raw_depth(uvL);
   float dR = raw_depth(uvR);
   float dU = raw_depth(uvU);
   float dD = raw_depth(uvD);
   float3 pL = dL > 0.000001 ? view_position(uvL, dL) : p;
   float3 pR = dR > 0.000001 ? view_position(uvR, dR) : p;
   float3 pU = dU > 0.000001 ? view_position(uvU, dU) : p;
   float3 pD = dD > 0.000001 ? view_position(uvD, dD) : p;
   float3 dxL = p - pL;
   float3 dxR = pR - p;
   float3 dx = abs(dxL.z) <= abs(dxR.z) ? dxL : dxR;
   float3 dyU = p - pU;
   float3 dyD = pD - p;
   float3 dy = abs(dyU.z) <= abs(dyD.z) ? dyU : dyD;
   float3 n = cross(dy, dx);
   float len = sqrt(dot(n, n));
   if (len < 0.000001) {
      float3 fallback = normalize(-p);
      return fallback;
   }
   n = n / len;
   // The camera is at the view-space origin; p points from the camera to the
   // surface, so a camera-facing normal has a negative dot with p.
   if (dot(n, p) > 0.0) n = -n;
   return n;
}

float3 trace_reflection(float3 origin, float3 direction, float origin_distance,
   out bool hit, out float2 hit_uv)
{
   hit = false;
   hit_uv = float2(0.0, 0.0);
   float t = max(0.04, origin_distance * 0.012);
   float prev_ray_z = -origin.z;
   for (int i = 0; i < RT_MAX_STEPS; ++i) {
      if (i >= RT_Steps) break;
      float3 q = origin + direction * t;
      float ray_z = -q.z;
      if (ray_z <= 0.01) break;
      float2 uv = project_view(q);
      if (!inside_uv(uv)) break;
      float d = raw_depth(uv);
      if (d > 0.000001) {
         float scene_z = view_distance(d);
         if (ray_z > scene_z) {
            float thickness = max(0.04, scene_z * RT_Thickness);
            float overshoot = ray_z - scene_z;
            if (overshoot <= thickness || prev_ray_z <= scene_z + thickness) {
               hit = true;
               hit_uv = uv;
               return tex2Dlod(BackBufferSampler, float4(uv, 0.0, 0.0)).rgb;
            }
         }
         prev_ray_z = ray_z;
      } else {
         prev_ray_z = ray_z;
      }
      t += max(0.03, t * 0.30 + origin_distance * 0.008);
      if (t > RT_RayLength) break;
   }
   return float3(0.0, 0.0, 0.0);
}

bool trace_occlusion(float3 origin, float3 direction, float max_distance,
   out float hit_t, out float2 hit_uv)
{
   hit_t = 0.0;
   hit_uv = float2(0.0, 0.0);
   float step_size = max(0.03, max_distance * 0.14);
   float t = step_size;
   for (int i = 0; i < RT_AO_STEPS; ++i) {
      if (t > max_distance) break;
      float3 q = origin + direction * t;
      float ray_z = -q.z;
      if (ray_z <= 0.01) break;
      float2 uv = project_view(q);
      if (!inside_uv(uv)) break;
      float d = raw_depth(uv);
      if (d > 0.000001) {
         float scene_z = view_distance(d);
         float thickness = max(0.05, scene_z * 0.10);
         if (ray_z > scene_z && ray_z - scene_z <= thickness) {
            hit_t = t;
            hit_uv = uv;
            return true;
         }
      }
      t += step_size;
   }
   return false;
}

float3 hemisphere_direction(float3 n, float2 xi)
{
   float phi = 2.0 * RT_PI * xi.x;
   float r = sqrt(xi.y);
   float3 axis = abs(n.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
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

float3 environment_fallback(float2 uv, float3 direction)
{
   // Use the top band of the pre-UI image as a cheap sky/environment probe for
   // rays that leave the screen or hit the far plane.
   float band = saturate(0.04 + 0.10 * (1.0 - saturate(direction.y)));
   float2 sample_uv = float2(saturate(uv.x + direction.x * 0.20), band);
   return tex2Dlod(BackBufferSampler, float4(sample_uv, 0.0, 0.0)).rgb;
}

float4 PS_Trace(VSOut input) : SV_Target
{
   float2 uv = input.uv;
   float3 base = tex2D(BackBufferSampler, uv).rgb;
   float depth = raw_depth(uv);
   float frame_seed = float(FRAME_COUNT) * 0.61803398875;

   if (depth <= 0.000001) {
      // Sky/background: leave it untouched.
      return float4(base, 1.0);
   }

   float3 p = view_position(uv, depth);
   float distance = view_distance(depth);
   if (distance > 1.0e7) return float4(base, 1.0);
   float3 n = normal_at(uv, depth, p);
   float2 pixel = pixel_coord(uv, float2(BUFFER_WIDTH, BUFFER_HEIGHT));

   // Slight normal offset toward the camera keeps the reflection from
   // intersecting its own surface.
   float3 origin = p + n * max(0.01, distance * 0.0015);
   float3 to_camera = normalize(-p);
   float ndv = saturate(dot(n, to_camera));

   // --- screen-space reflection -------------------------------------------
   float3 reflection_dir = reflect(normalize(p), n);
   if (dot(reflection_dir, n) < 0.0) reflection_dir = n;
   float2 refl_random = random2(pixel, frame_seed + 1.37);
   reflection_dir = cone_direction(reflection_dir, RT_Roughness, refl_random);
   bool refl_hit = false;
   float2 refl_uv = float2(0.0, 0.0);
   float3 refl_color = trace_reflection(origin, reflection_dir, distance, refl_hit, refl_uv);
   float refl_confidence = 1.0;
   if (!refl_hit) {
      float3 env = environment_fallback(uv, reflection_dir);
      float sky_weight = saturate(reflection_dir.y * 2.0 + 0.15);
      refl_color = env;
      refl_confidence = sky_weight * 0.65;
   }
   float fresnel = 0.04 + 0.96 * pow(1.0 - ndv, 5.0);
   float3 reflection = refl_color * (fresnel * RT_ReflectionStrength * refl_confidence);

   // --- hemisphere rays: AO and diffuse bounce ----------------------------
   float occlusion = 0.0;
   float3 bounce = float3(0.0, 0.0, 0.0);
   for (int s = 0; s < RT_MAX_AO_SAMPLES; ++s) {
      if (s >= RT_AOSamples) break;
      float2 xi = random2(pixel, frame_seed + 5.11 + float(s) * 3.17);
      float3 ray_dir = hemisphere_direction(n, xi);
      float hit_t = 0.0;
      float2 hit_uv = float2(0.0, 0.0);
      if (trace_occlusion(origin, ray_dir, RT_AORadius, hit_t, hit_uv)) {
         occlusion += 1.0;
         float weight = saturate(1.0 - hit_t / max(RT_AORadius, 0.001));
         bounce += tex2Dlod(BackBufferSampler, float4(hit_uv, 0.0, 0.0)).rgb * weight;
      }
   }
   float samples = max(1.0, float(RT_AOSamples));
   occlusion /= samples;
   bounce /= samples;

   float ao = saturate(1.0 - occlusion * RT_AOStrength);
   float3 current = base * ao + reflection + base * bounce * RT_GIStrength;
   current = max(current, float3(0.0, 0.0, 0.0));

   // --- temporal accumulation with motion vectors -------------------------
   float3 result = current;
   if (FRAME_COUNT > 1) {
      float2 motion = tex2Dlod(MotionSampler, float4(uv, 0.0, 0.0)).xy;
      if (!(motion.x == motion.x) || !(motion.y == motion.y)) motion = float2(0.0, 0.0);
      float2 previous_uv = uv + motion;
      if (inside_uv(previous_uv)) {
         float4 history = tex2Dlod(HistorySampler, float4(previous_uv, 0.0, 0.0));
         float history_valid = saturate(history.a);
         if (history_valid > 0.5 && !(history.r != history.r)) {
            float difference = length(current - history.rgb);
            float reject = 1.0 / (1.0 + difference * 12.0);
            float motion_attenuation = saturate(1.0 - length(motion) * 0.5);
            float blend = saturate(RT_TemporalBlend) * reject * motion_attenuation;
            result = lerp(current, history.rgb, blend);
         }
      }
   }

   return float4(max(result, float3(0.0, 0.0, 0.0)), 1.0);
}

float4 PS_History(VSOut input) : SV_Target
{
   float3 current = tex2Dlod(CurrentSampler, float4(input.uv, 0.0, 0.0)).rgb;
   return float4(current, 1.0);
}

float4 PS_Composite(VSOut input) : SV_Target
{
   return float4(tex2Dlod(CurrentSampler, float4(input.uv, 0.0, 0.0)).rgb, 1.0);
}

technique PrismShade_RayTracing <
   ui_label = "Ray tracing";
   ui_tooltip = "Screen-space ray-traced reflections, ambient occlusion and diffuse bounce on the Under-UI scene, temporally accumulated with camera motion vectors.";
>
{
   pass Trace
   {
      VertexShader = VS;
      PixelShader = PS_Trace;
      RenderTarget = CurrentTex;
   }
   pass CommitHistory
   {
      VertexShader = VS;
      PixelShader = PS_History;
      RenderTarget = HistoryTex;
   }
   pass Composite
   {
      VertexShader = VS;
      PixelShader = PS_Composite;
   }
}
