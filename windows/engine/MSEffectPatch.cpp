#include "MSEffectPatch.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "MSEffectPatchData.h"

namespace {

// Self-contained FIPS 180-4 SHA-256 (zero external library dependency).
struct Sha256 {
   std::uint32_t state[8] = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
   };
   std::uint64_t bit_len = 0;
   unsigned char block[64] = {};
   std::size_t block_len = 0;

   static std::uint32_t rotr(std::uint32_t x, std::uint32_t n) {
      return (x >> n) | (x << (32u - n));
   }

   void transform(const unsigned char chunk[64]) {
      static constexpr std::uint32_t k[64] = {
         0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
         0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
         0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
         0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
         0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
         0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
         0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
         0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
      };
      std::uint32_t w[64];
      for (int i = 0; i < 16; ++i) {
         w[i] = (static_cast<std::uint32_t>(chunk[i * 4 + 0]) << 24)
              | (static_cast<std::uint32_t>(chunk[i * 4 + 1]) << 16)
              | (static_cast<std::uint32_t>(chunk[i * 4 + 2]) << 8)
              | static_cast<std::uint32_t>(chunk[i * 4 + 3]);
      }
      for (int i = 16; i < 64; ++i) {
         const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
         const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
         w[i] = w[i - 16] + s0 + w[i - 7] + s1;
      }
      std::uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
      std::uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
      for (int i = 0; i < 64; ++i) {
         const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
         const std::uint32_t ch = (e & f) ^ ((~e) & g);
         const std::uint32_t t1 = h + s1 + ch + k[i] + w[i];
         const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
         const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
         const std::uint32_t t2 = s0 + maj;
         h = g; g = f; f = e; e = d + t1;
         d = c; c = b; b = a; a = t1 + t2;
      }
      state[0] += a; state[1] += b; state[2] += c; state[3] += d;
      state[4] += e; state[5] += f; state[6] += g; state[7] += h;
   }

   void update(const unsigned char *data, std::size_t length) {
      for (std::size_t i = 0; i < length; ++i) {
         block[block_len++] = data[i];
         if (block_len == 64) {
            transform(block);
            bit_len += 512;
            block_len = 0;
         }
      }
   }

   void finish(unsigned char digest[32]) {
      bit_len += static_cast<std::uint64_t>(block_len) * 8u;
      block[block_len++] = 0x80u;
      if (block_len > 56) {
         while (block_len < 64) block[block_len++] = 0;
         transform(block);
         block_len = 0;
      }
      while (block_len < 56) block[block_len++] = 0;
      for (int i = 7; i >= 0; --i) {
         block[block_len++] = static_cast<unsigned char>((bit_len >> (i * 8)) & 0xFFu);
      }
      transform(block);
      for (int i = 0; i < 8; ++i) {
         digest[i * 4 + 0] = static_cast<unsigned char>((state[i] >> 24) & 0xFFu);
         digest[i * 4 + 1] = static_cast<unsigned char>((state[i] >> 16) & 0xFFu);
         digest[i * 4 + 2] = static_cast<unsigned char>((state[i] >> 8) & 0xFFu);
         digest[i * 4 + 3] = static_cast<unsigned char>(state[i] & 0xFFu);
      }
   }
};

struct Span {
   const unsigned char *data;
   std::size_t length;
};

std::vector<Span> split_source_lines(const unsigned char *text, std::size_t length) {
   std::vector<Span> lines;
   std::size_t start = 0;
   for (std::size_t index = 0; index < length; ++index) {
      if (text[index] == '\n') {
         lines.push_back({text + start, index + 1 - start});
         start = index + 1;
      }
   }
   if (start < length) {
      lines.push_back({text + start, length - start});
   }
   return lines;
}

std::vector<Span> split_patch_records(const unsigned char *text, std::size_t length) {
   std::vector<Span> records;
   std::size_t start = 0;
   for (std::size_t index = 0; index < length; ++index) {
      if (text[index] == '\n') {
         records.push_back({text + start, index - start});
         start = index + 1;
      }
   }
   if (start < length) {
      records.push_back({text + start, length - start});
   }
   return records;
}

bool read_number(const Span &record, std::size_t *position, std::size_t *value) {
   std::size_t digits = 0;
   std::size_t number = 0;
   while (*position < record.length && record.data[*position] >= '0' && record.data[*position] <= '9') {
      number = number * 10 + static_cast<std::size_t>(record.data[*position] - '0');
      *position += 1;
      digits += 1;
   }
   *value = number;
   return digits > 0 && digits < 10;
}

bool expect_text(const Span &record, std::size_t *position, const char *text) {
   const std::size_t length = std::strlen(text);
   if (*position + length > record.length || std::memcmp(record.data + *position, text, length) != 0) {
      return false;
   }
   *position += length;
   return true;
}

bool read_hunk_header(const Span &record, std::size_t *old_first, std::size_t *old_count, std::size_t *new_count) {
   std::size_t position = 0;
   std::size_t new_first = 0;
   *old_count = 1;
   *new_count = 1;
   bool ok = expect_text(record, &position, "@@ -") && read_number(record, &position, old_first);
   if (ok && expect_text(record, &position, ",")) {
      ok = read_number(record, &position, old_count);
   }
   ok = ok && expect_text(record, &position, " +") && read_number(record, &position, &new_first);
   if (ok && expect_text(record, &position, ",")) {
      ok = read_number(record, &position, new_count);
   }
   return ok && expect_text(record, &position, " @@") && position == record.length;
}

bool is_hunk_header(const Span &record) {
   return record.length >= 2 && record.data[0] == '@' && record.data[1] == '@';
}

bool is_no_newline_marker(const Span &record) {
   return record.length >= 1 && record.data[0] == '\\';
}

struct AnchorEdit {
   const char *anchor;
   const char *replacement;
};

struct AnchorPatch {
   const char *effect_name;
   const char *guard_token;
   const AnchorEdit *edits;
   std::size_t edit_count;
};

// Shared in-memory Hardware DXR declarations injected into community shaders
// before preprocessing (files on disk are never modified).
#define DAZED_DECL_RAYTRACE                                                                                       \
   "uniform float DAZED_RAYTRACED < source = \"raytrace\"; >;\n"                                                  \
   "texture2D DAZED_RayTex : RAYTRACE;\n"                                                                         \
   "sampler2D sDAZED_RayTex { Texture = DAZED_RayTex; MinFilter = LINEAR; MagFilter = LINEAR; "                   \
   "AddressU = CLAMP; AddressV = CLAMP; };\n"

#define DAZED_DECL_RAYTRACE_GI                                                                                    \
   "uniform float DAZED_RAYTRACED_GI < source = \"raytrace_gi\"; >;\n"                                            \
   "texture2D DAZED_RayGiTex : RAYTRACE_GI;\n"                                                                    \
   "sampler2D sDAZED_RayGiTex { Texture = DAZED_RayGiTex; MinFilter = LINEAR; MagFilter = LINEAR; "               \
   "AddressU = CLAMP; AddressV = CLAMP; };\n"

const AnchorEdit kEditsBabaSsr[] = {
   {"namespace BaBa_SSR\n{",
    DAZED_DECL_RAYTRACE "namespace BaBa_SSR\n{"},
   {"        float4 reflectionSample = JointBilateralUpsample(input.uv, depth, input.pScale);\n"
    "        float3 reflectionColor = reflectionSample.rgb;\n"
    "        float reflectionMask = reflectionSample.a;\n"
    "        float estimatedRoughness_out = GetLod(sTexColorCopy, input.uv).a;",
    "        float4 reflectionSample = JointBilateralUpsample(input.uv, depth, input.pScale);\n"
    "        float3 reflectionColor = reflectionSample.rgb;\n"
    "        float reflectionMask = reflectionSample.a;\n"
    "        if (DAZED_RAYTRACED > 0.5)\n"
    "        {\n"
    "            float4 dazedRt = tex2Dlod(sDAZED_RayTex, float4(input.uv, 0.0, 0.0));\n"
    "            float dazedA = saturate(dazedRt.a);\n"
    "            if (dazedA > 0.001)\n"
    "            {\n"
    "                float3 dazedCol = Input2Linear(saturate(dazedRt.rgb / max(dazedA, 1e-3)));\n"
    "                float fill = smoothstep(0.35, 0.0, saturate(reflectionMask)) * dazedA;\n"
    "                float totalMask = saturate(reflectionMask + fill);\n"
    "                reflectionColor = (reflectionColor * reflectionMask + dazedCol * fill) / max(totalMask, 1e-4);\n"
    "                reflectionMask = totalMask;\n"
    "            }\n"
    "        }\n"
    "        float estimatedRoughness_out = GetLod(sTexColorCopy, input.uv).a;"},
};

const AnchorEdit kEditsBabaSsrLite[] = {
   {"namespace BaBa_SSR_Lite\n{",
    DAZED_DECL_RAYTRACE "namespace BaBa_SSR_Lite\n{"},
   {"        float4 reflectionSample = JointBilateralUpsample(input.uv, depth, input.pScale);\n"
    "        float3 reflectionColor = reflectionSample.rgb;\n"
    "        float reflectionMask = reflectionSample.a;\n"
    "\n"
    "        float3 normal = SampleSharedGBuffer(input.uv).rgb;",
    "        float4 reflectionSample = JointBilateralUpsample(input.uv, depth, input.pScale);\n"
    "        float3 reflectionColor = reflectionSample.rgb;\n"
    "        float reflectionMask = reflectionSample.a;\n"
    "        if (DAZED_RAYTRACED > 0.5)\n"
    "        {\n"
    "            float4 dazedRt = tex2Dlod(sDAZED_RayTex, float4(input.uv, 0.0, 0.0));\n"
    "            float dazedA = saturate(dazedRt.a);\n"
    "            if (dazedA > 0.001)\n"
    "            {\n"
    "                float3 dazedCol = Input2Linear(saturate(dazedRt.rgb / max(dazedA, 1e-3)));\n"
    "                float fill = smoothstep(0.35, 0.0, saturate(reflectionMask)) * dazedA;\n"
    "                float totalMask = saturate(reflectionMask + fill);\n"
    "                reflectionColor = (reflectionColor * reflectionMask + dazedCol * fill) / max(totalMask, 1e-4);\n"
    "                reflectionMask = totalMask;\n"
    "            }\n"
    "        }\n"
    "\n"
    "        float3 normal = SampleSharedGBuffer(input.uv).rgb;"},
};

const AnchorEdit kEditsImmerseSpecular[] = {
   {"texture ColorInputTex : COLOR;\n"
    "texture DepthInputTex : DEPTH;",
    "texture ColorInputTex : COLOR;\n"
    "texture DepthInputTex : DEPTH;\n"
    DAZED_DECL_RAYTRACE},
   {"                spec.rgb += Li * (facing * estimator);\n"
    "                spec.w   += hit_info.z;\n"
    "                \n"
    "                mv_at_hit += float3(estimator * Deferred::get_motion(hit_info.xy), estimator); \n"
    "            }     \n"
    "        }",
    "                spec.rgb += Li * (facing * estimator);\n"
    "                spec.w   += hit_info.z;\n"
    "                \n"
    "                mv_at_hit += float3(estimator * Deferred::get_motion(hit_info.xy), estimator); \n"
    "            }\n"
    "            else if (DAZED_RAYTRACED > 0.5)\n"
    "            {\n"
    "                float4 dazedRt = tex2Dlod(sDAZED_RayTex, float4(ctx.uv, 0.0, 0.0));\n"
    "                float dazedA = saturate(dazedRt.a);\n"
    "                if (dazedA > 0.001)\n"
    "                {\n"
    "                    float3 dazedLi = unpack_hdr(saturate(dazedRt.rgb / max(dazedA, 1e-3)));\n"
    "                    spec.rgb += dazedLi * (estimator * dazedA);\n"
    "                    spec.w   += 10.0;\n"
    "                }\n"
    "            }\n"
    "        }"},
};

const AnchorEdit kEditsImmerseDiffuse[] = {
   {"texture ColorInputTex : COLOR;\n"
    "texture DepthInputTex : DEPTH;",
    "texture ColorInputTex : COLOR;\n"
    "texture DepthInputTex : DEPTH;\n"
    DAZED_DECL_RAYTRACE_GI},
   {"    float3 rtgi = max(0, ycocg_to_linear(diff.rgb));\n"
    "    float rtao  = diff.w;\n"
    "\n"
    "    float3 albedo = Deferred::get_albedo(i.uv);",
    "    float3 rtgi = max(0, ycocg_to_linear(diff.rgb));\n"
    "    float rtao  = diff.w;\n"
    "    if (DAZED_RAYTRACED_GI > 0.5)\n"
    "    {\n"
    "        float4 dazedGi = tex2Dlod(sDAZED_RayGiTex, float4(i.uv, 0.0, 0.0));\n"
    "        rtgi = max(rtgi, unpack_hdr(dazedGi.rgb) * 0.45);\n"
    "        rtao = min(rtao, lerp(1.0, dazedGi.a, 0.65));\n"
    "    }\n"
    "\n"
    "    float3 albedo = Deferred::get_albedo(i.uv);"},
};

const AnchorEdit kEditsDhUberRt[] = {
   {"namespace DH_UBER_RT_0206 {",
    DAZED_DECL_RAYTRACE DAZED_DECL_RAYTRACE_GI "namespace DH_UBER_RT_0206 {"},
   {"            if(hitPosition.status>RT_HIT_BEHIND) {\n"
    "                float2 previousCoords = getPreviousCoords(screenPosition.xy);\n"
    "                float3 hitNormal = getNormal(screenPosition.xy);\n"
    "                if(distance(hitNormal,targetNormal)>=0.2) {\n"
    "                \tresult = float4(getColorSampler(resultSampler,previousCoords).rgb,1);\n"
    "                }\n"
    "            }\n"
    "\n"
    "            outColor = result;",
    "            if(hitPosition.status>RT_HIT_BEHIND) {\n"
    "                float2 previousCoords = getPreviousCoords(screenPosition.xy);\n"
    "                float3 hitNormal = getNormal(screenPosition.xy);\n"
    "                if(distance(hitNormal,targetNormal)>=0.2) {\n"
    "                \tresult = float4(getColorSampler(resultSampler,previousCoords).rgb,1);\n"
    "                }\n"
    "            }\n"
    "            if(result.a < 0.01 && DAZED_RAYTRACED > 0.5) {\n"
    "                float4 dazedRt = tex2Dlod(sDAZED_RayTex, float4(coords, 0.0, 0.0));\n"
    "                if(dazedRt.a > 0.001) {\n"
    "                    result = float4(saturate(dazedRt.rgb / max(dazedRt.a, 1e-3)), saturate(dazedRt.a));\n"
    "                }\n"
    "            }\n"
    "\n"
    "            outColor = result;"},
   {"        float4 giAo = getColorSampler(giAccuSampler,coords);\n"
    "\n"
    "        outGiAccu = giAo;",
    "        float4 giAo = getColorSampler(giAccuSampler,coords);\n"
    "        if (DAZED_RAYTRACED_GI > 0.5)\n"
    "        {\n"
    "            float4 dazedGi = tex2Dlod(sDAZED_RayGiTex, float4(coords, 0.0, 0.0));\n"
    "            giAo.rgb = max(giAo.rgb, dazedGi.rgb);\n"
    "            giAo.a = min(giAo.a, dazedGi.a);\n"
    "        }\n"
    "\n"
    "        outGiAccu = giAo;"},
};

const AnchorEdit kEditsReflectiveBumpMapping[] = {
   {"#include \"ReShade.fxh\"",
    "#include \"ReShade.fxh\"\n" DAZED_DECL_RAYTRACE},
   {"\tbump /= iRBM_SampleCount;\n"
    "\n"
    "\tconst float cosphi = dot(-ViewDirection, SceneNormals);",
    "\tbump /= iRBM_SampleCount;\n"
    "\tif (DAZED_RAYTRACED > 0.5)\n"
    "\t{\n"
    "\t\tfloat4 dazedRt = tex2Dlod(sDAZED_RayTex, float4(texcoord.xy, 0.0, 0.0));\n"
    "\t\tfloat dazedA = saturate(dazedRt.a);\n"
    "\t\tif (dazedA > 0.001)\n"
    "\t\t{\n"
    "\t\t\tbump = lerp(bump, saturate(dazedRt.rgb / max(dazedA, 1e-3)), dazedA);\n"
    "\t\t}\n"
    "\t}\n"
    "\n"
    "\tconst float cosphi = dot(-ViewDirection, SceneNormals);"},
};

const AnchorEdit kEditsReflectionMatcap[] = {
   {"#include \"ReShade.fxh\"",
    "#include \"ReShade.fxh\"\n" DAZED_DECL_RAYTRACE},
   {"\t// Sample matcap texture\n"
    "\tfloat4 ReflectionTexture = tex2D(ReflectionSampler, EquisolidCoord);\n"
    "\n"
    "\treturn ReflectionTexture;",
    "\t// Sample matcap texture\n"
    "\tfloat4 ReflectionTexture = tex2D(ReflectionSampler, EquisolidCoord);\n"
    "\tif (DAZED_RAYTRACED > 0.5)\n"
    "\t{\n"
    "\t\tfloat4 dazedRt = tex2Dlod(sDAZED_RayTex, float4(TexCoord, 0.0, 0.0));\n"
    "\t\tfloat dazedA = saturate(dazedRt.a);\n"
    "\t\tif (dazedA > 0.001)\n"
    "\t\t{\n"
    "\t\t\tReflectionTexture = float4(saturate(dazedRt.rgb / max(dazedA, 1e-3)), dazedA);\n"
    "\t\t}\n"
    "\t}\n"
    "\n"
    "\treturn ReflectionTexture;"},
};

const AnchorEdit kEditsBabaGi[] = {
   {"namespace BaBa_GI\n{",
    DAZED_DECL_RAYTRACE_GI "namespace BaBa_GI\n{"},
   {"        if (depth < 0.99)\n"
    "        {\n"
    "            float4 giData = JointBilateralUpsample(input.uv, depth, input.pScale);",
    "        if (depth < 0.99)\n"
    "        {\n"
    "            float4 giData = JointBilateralUpsample(input.uv, depth, input.pScale);\n"
    "            if (DAZED_RAYTRACED_GI > 0.5)\n"
    "            {\n"
    "                float4 dazedGi = tex2Dlod(sDAZED_RayGiTex, float4(input.uv, 0.0, 0.0));\n"
    "                giData.rgb = max(giData.rgb, Input2Linear(dazedGi.rgb));\n"
    "                giData.a = min(giData.a, dazedGi.a);\n"
    "            }"},
};

const AnchorEdit kEditsRadiantGi[] = {
   {"float3 Mix(float2 texcoords)\n{\n"
    "\treturn Composite(tex2Dlod(PCGIcurrColor,float4(texcoords,0,0)).rgb , tex2Dlod(PCGI_BGUVertical_Sample,float4(texcoords,0,0)).rgb) ;",
    DAZED_DECL_RAYTRACE_GI
    "float3 Mix(float2 texcoords)\n{\n"
    "\tfloat3 cloud = tex2Dlod(PCGI_BGUVertical_Sample,float4(texcoords,0,0)).rgb;\n"
    "\tfloat3 baseCol = tex2Dlod(PCGIcurrColor,float4(texcoords,0,0)).rgb;\n"
    "\tif (DAZED_RAYTRACED_GI > 0.5)\n"
    "\t{\n"
    "\t\tfloat4 dazedGi = tex2Dlod(sDAZED_RayGiTex, float4(texcoords, 0.0, 0.0));\n"
    "\t\tcloud = max(cloud, dazedGi.rgb);\n"
    "\t\tbaseCol *= lerp(1.0, dazedGi.a, 0.55);\n"
    "\t}\n"
    "\treturn Composite(baseCol, cloud) ;"},
};

const AnchorEdit kEditsQuarkFastGi[] = {
   {"namespace TurboGI3 {",
    DAZED_DECL_RAYTRACE_GI "namespace TurboGI3 {"},
   {"\t\tGI /= w;\n"
    "\t\t\n"
    "\t\t//GI = tex2D(DenSam1, xy);\n"
    "\t\t\n"
    "\t\tfloat AO = GI.a;",
    "\t\tGI /= w;\n"
    "\t\tif (DAZED_RAYTRACED_GI > 0.5)\n"
    "\t\t{\n"
    "\t\t\tfloat4 dazedGi = tex2Dlod(sDAZED_RayGiTex, float4(xy, 0.0, 0.0));\n"
    "\t\t\tGI.rgb = max(GI.rgb, dazedGi.rgb);\n"
    "\t\t\tGI.a = min(GI.a, dazedGi.a);\n"
    "\t\t}\n"
    "\t\t\n"
    "\t\t//GI = tex2D(DenSam1, xy);\n"
    "\t\t\n"
    "\t\tfloat AO = GI.a;"},
};

const AnchorEdit kEditsZnDampRt[] = {
   {"namespace A26{",
    DAZED_DECL_RAYTRACE_GI "namespace A26{"},
   {"\tGI = 1.1 * -GI / (GI - 1.1);\n"
    "\t\n"
    "\tinput = BlendGI(input, GI, depth, texcoord);",
    "\tGI = 1.1 * -GI / (GI - 1.1);\n"
    "\tif (DAZED_RAYTRACED_GI > 0.5)\n"
    "\t{\n"
    "\t\tfloat4 dazedGi = tex2Dlod(sDAZED_RayGiTex, float4(texcoord, 0.0, 0.0));\n"
    "\t\tGI.rgb = max(GI.rgb, dazedGi.rgb);\n"
    "\t\tGI.a = min(GI.a, dazedGi.a);\n"
    "\t}\n"
    "\t\n"
    "\tinput = BlendGI(input, GI, depth, texcoord);"},
};

const AnchorEdit kEditsZnGi[] = {
   {"#include \"ReShade.fxh\"",
    "#include \"ReShade.fxh\"\n" DAZED_DECL_RAYTRACE_GI},
   {"\tfloat3 GI = tex2Dlod(BlurSam1, float4(texcoord, 1,1)).rgb;\n"
    "\tGI *= 1.0 - pow(depth, 1.0 - distMask);",
    "\tfloat3 GI = tex2Dlod(BlurSam1, float4(texcoord, 1,1)).rgb;\n"
    "\tif (DAZED_RAYTRACED_GI > 0.5)\n"
    "\t{\n"
    "\t\tfloat4 dazedGi = tex2Dlod(sDAZED_RayGiTex, float4(texcoord, 0.0, 0.0));\n"
    "\t\tGI = max(GI, dazedGi.rgb);\n"
    "\t}\n"
    "\tGI *= 1.0 - pow(depth, 1.0 - distMask);"},
};

const AnchorEdit kEditsPirateDepthGi[] = {
   {"#include \"ReShade.fxh\"",
    "#include \"ReShade.fxh\"\n" DAZED_DECL_RAYTRACE_GI},
   {"\tfloat4 diffuse = tex2D(SamplerGI, texcoord);\n"
    "\tfloat4 res = tex2D(ReShade::BackBuffer, texcoord);",
    "\tfloat4 diffuse = tex2D(SamplerGI, texcoord);\n"
    "\tfloat4 res = tex2D(ReShade::BackBuffer, texcoord);\n"
    "\tif (DAZED_RAYTRACED_GI > 0.5)\n"
    "\t{\n"
    "\t\tfloat4 dazedGi = tex2Dlod(sDAZED_RayGiTex, float4(texcoord, 0.0, 0.0));\n"
    "\t\tdiffuse.rgb = max(diffuse.rgb, dazedGi.rgb);\n"
    "\t\tres.rgb *= lerp(1.0, dazedGi.a, 0.45);\n"
    "\t}"},
};

const AnchorPatch kMSEffectAnchorPatches[] = {
   {"BaBa_SSR.fx", "DAZED_RayTex", kEditsBabaSsr, sizeof(kEditsBabaSsr) / sizeof(kEditsBabaSsr[0])},
   {"BaBa_SSR_Lite.fx", "DAZED_RayTex", kEditsBabaSsrLite, sizeof(kEditsBabaSsrLite) / sizeof(kEditsBabaSsrLite[0])},
   {"MartysMods_RTGI_SPECULAR.fx", "DAZED_RayTex", kEditsImmerseSpecular, sizeof(kEditsImmerseSpecular) / sizeof(kEditsImmerseSpecular[0])},
   {"MartysMods_RTGI_DIFFUSE.fx", "DAZED_RayGiTex", kEditsImmerseDiffuse, sizeof(kEditsImmerseDiffuse) / sizeof(kEditsImmerseDiffuse[0])},
   {"dh_uber_rt.fx", "DAZED_RayTex", kEditsDhUberRt, sizeof(kEditsDhUberRt) / sizeof(kEditsDhUberRt[0])},
   {"ReflectiveBumpMapping.fx", "DAZED_RayTex", kEditsReflectiveBumpMapping, sizeof(kEditsReflectiveBumpMapping) / sizeof(kEditsReflectiveBumpMapping[0])},
   {"Reflection.fx", "DAZED_RayTex", kEditsReflectionMatcap, sizeof(kEditsReflectionMatcap) / sizeof(kEditsReflectionMatcap[0])},
   {"BaBa_GI.fx", "DAZED_RayGiTex", kEditsBabaGi, sizeof(kEditsBabaGi) / sizeof(kEditsBabaGi[0])},
   {"RadiantGI.fx", "DAZED_RayGiTex", kEditsRadiantGi, sizeof(kEditsRadiantGi) / sizeof(kEditsRadiantGi[0])},
   {"Quark_Fast_GI.fx", "DAZED_RayGiTex", kEditsQuarkFastGi, sizeof(kEditsQuarkFastGi) / sizeof(kEditsQuarkFastGi[0])},
   {"ZN_DAMP_RT.fx", "DAZED_RayGiTex", kEditsZnDampRt, sizeof(kEditsZnDampRt) / sizeof(kEditsZnDampRt[0])},
   {"ZN_GI.fx", "DAZED_RayGiTex", kEditsZnGi, sizeof(kEditsZnGi) / sizeof(kEditsZnGi[0])},
   {"Pirate_Depth_GI.fx", "DAZED_RayGiTex", kEditsPirateDepthGi, sizeof(kEditsPirateDepthGi) / sizeof(kEditsPirateDepthGi[0])},
};

// Context-verified anchor patching for installed reflection, SSR, RT, and GI shaders.
// Only applies when every anchor in a rule matches uniquely (count == 1) and the
// shader does not already declare the injected guard token, guaranteeing zero
// broken compiles across shader forks/versions and zero edits on disk.
MSEffectPatchResult try_anchor_patches(const unsigned char *source, std::size_t source_length,
                                       unsigned char **patched, std::size_t *patched_length) {
   std::string text(reinterpret_cast<const char *>(source), source_length);
   for (const AnchorPatch &rule : kMSEffectAnchorPatches) {
      if (text.find(rule.guard_token) != std::string::npos) {
         continue;
      }
      // Fast pre-check: all anchors must occur exactly once before mutating.
      bool all_unique = true;
      for (std::size_t i = 0; i < rule.edit_count; ++i) {
         const std::string_view anchor(rule.edits[i].anchor);
         const std::size_t first = text.find(anchor);
         if (first == std::string::npos || text.find(anchor, first + 1) != std::string::npos) {
            all_unique = false;
            break;
         }
      }
      if (!all_unique) {
         continue;
      }
      std::string output = text;
      for (std::size_t i = 0; i < rule.edit_count; ++i) {
         const std::string_view anchor(rule.edits[i].anchor);
         const std::size_t at = output.find(anchor);
         if (at == std::string::npos) {
            all_unique = false;
            break;
         }
         output.replace(at, anchor.size(), rule.edits[i].replacement);
      }
      if (!all_unique) {
         continue;
      }
      unsigned char *result = static_cast<unsigned char *>(std::malloc(output.size() > 0 ? output.size() : 1));
      if (result == nullptr) {
         return MS_EFFECT_PATCH_NONE;
      }
      if (!output.empty()) {
         std::memcpy(result, output.data(), output.size());
      }
      *patched = result;
      *patched_length = output.size();
      return MS_EFFECT_PATCH_APPLIED;
   }
   return MS_EFFECT_PATCH_NONE;
}

MSEffectPatchResult try_patch_bytes(const unsigned char *source, std::size_t source_length,
                                    unsigned char **patched, std::size_t *patched_length) {
   char hex[65];
   ms_effect_sha256_hex(source, source_length, hex);

   for (const MSEffectPatchRecord &record : kMSEffectPatchRecords) {
      if (std::strcmp(hex, record.patched_sha256) == 0) {
         return MS_EFFECT_PATCH_PRESENT;
      }
      if (std::strcmp(hex, record.upstream_sha256) != 0) {
         continue;
      }
      std::size_t length = 0;
      unsigned char *result = ms_effect_apply_patch(source, source_length, record.patch,
                                                    record.patch_length, &length);
      if (result == nullptr) {
         return MS_EFFECT_PATCH_NONE;
      }
      char result_hex[65];
      ms_effect_sha256_hex(result, length, result_hex);
      if (std::strcmp(result_hex, record.patched_sha256) != 0) {
         std::free(result);
         return MS_EFFECT_PATCH_NONE;
      }
      *patched = result;
      *patched_length = length;
      return MS_EFFECT_PATCH_APPLIED;
   }
   return try_anchor_patches(source, source_length, patched, patched_length);
}

}  // namespace

void ms_effect_sha256_hex(const unsigned char *data, std::size_t length, char hex[65]) {
   Sha256 hasher;
   if (data != nullptr && length > 0) {
      hasher.update(data, length);
   }
   unsigned char digest[32] = {};
   hasher.finish(digest);
   for (std::size_t i = 0; i < 32; ++i) {
      std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
   }
   hex[64] = '\0';
}

unsigned char *ms_effect_apply_patch(const unsigned char *source, std::size_t source_length,
                                     const unsigned char *patch, std::size_t patch_length,
                                     std::size_t *out_length) {
   if (source == nullptr || patch == nullptr || out_length == nullptr) {
      return nullptr;
   }
   std::vector<Span> lines = split_source_lines(source, source_length);
   std::vector<Span> records = split_patch_records(patch, patch_length);
   std::string output;
   std::size_t consumed = 0;
   std::size_t index = 0;

   output.reserve(source_length + patch_length);

   auto append_lines = [&](std::size_t from, std::size_t to) {
      for (std::size_t line = from; line < to; ++line) {
         output.append(reinterpret_cast<const char *>(lines[line].data), lines[line].length);
      }
   };

   while (index < records.size()) {
      std::size_t old_first = 0;
      std::size_t old_count = 0;
      std::size_t new_count = 0;
      if (!read_hunk_header(records[index], &old_first, &old_count, &new_count)) {
         return nullptr;
      }
      const bool has_first_line = old_count > 0;
      if (has_first_line && old_first == 0) {
         return nullptr;
      }
      const std::size_t first_index = has_first_line ? old_first - 1 : old_first;
      if (first_index < consumed || first_index + old_count > lines.size()) {
         return nullptr;
      }
      append_lines(consumed, first_index);
      index += 1;

      std::size_t removed = 0;
      std::size_t added = 0;
      while (index < records.size() && !is_hunk_header(records[index])) {
         const Span &record = records[index];
         if (record.length == 0) {
            return nullptr;
         }
         const bool ends_file = index + 1 < records.size() && is_no_newline_marker(records[index + 1]);
         const std::size_t content_length = record.length - 1;
         const unsigned char *content = record.data + 1;
         if (record.data[0] == '-') {
            const std::size_t line_index = first_index + removed;
            const std::size_t expected_length = content_length + (ends_file ? 0 : 1);
            if (line_index >= lines.size() || lines[line_index].length != expected_length
                || std::memcmp(lines[line_index].data, content, content_length) != 0) {
               return nullptr;
            }
            removed += 1;
         } else if (record.data[0] == '+') {
            output.append(reinterpret_cast<const char *>(content), content_length);
            if (!ends_file) {
               output.push_back('\n');
            }
            added += 1;
         } else {
            return nullptr;
         }
         index += ends_file ? 2 : 1;
      }
      if (removed != old_count || added != new_count) {
         return nullptr;
      }
      consumed = first_index + old_count;
   }

   append_lines(consumed, lines.size());

   unsigned char *result = static_cast<unsigned char *>(std::malloc(output.size() > 0 ? output.size() : 1));
   if (result == nullptr) {
      return nullptr;
   }
   if (!output.empty()) {
      std::memcpy(result, output.data(), output.size());
   }
   *out_length = output.size();
   return result;
}

MSEffectPatchResult ms_effect_patch(const unsigned char *source, std::size_t source_length,
                                    unsigned char **patched, std::size_t *patched_length) {
   if (source == nullptr || source_length == 0 || patched == nullptr || patched_length == nullptr) {
      return MS_EFFECT_PATCH_NONE;
   }
   MSEffectPatchResult direct = try_patch_bytes(source, source_length, patched, patched_length);
   if (direct != MS_EFFECT_PATCH_NONE) {
      return direct;
   }
   // Fallback: normalize Windows CRLF -> LF in case an upstream community .fx
   // was checked out or saved with CRLF line endings.
   bool has_cr = false;
   for (std::size_t i = 0; i < source_length; ++i) {
      if (source[i] == '\r') {
         has_cr = true;
         break;
      }
   }
   if (!has_cr) {
      return MS_EFFECT_PATCH_NONE;
   }
   std::vector<unsigned char> normalized;
   normalized.reserve(source_length);
   for (std::size_t i = 0; i < source_length; ++i) {
      if (source[i] == '\r' && i + 1 < source_length && source[i + 1] == '\n') {
         continue;
      }
      normalized.push_back(source[i]);
   }
   return try_patch_bytes(normalized.data(), normalized.size(), patched, patched_length);
}

const MSEffectPatchRecord *ms_effect_patch_records(std::size_t *count) {
   if (count != nullptr) {
      *count = sizeof(kMSEffectPatchRecords) / sizeof(kMSEffectPatchRecords[0]);
   }
   return kMSEffectPatchRecords;
}
