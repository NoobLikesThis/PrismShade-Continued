#include "MSNeuralRendering.h"
#include "MSNeuralRenderingDxil.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

struct ID3D11Resource;

namespace prismshade::windows {

namespace {

using NVSDK_NGX_Result = std::uint32_t;
constexpr int kNgxFeatureDlssNr = 18;
constexpr std::uint32_t kNgxVersionApi = 0x00000015u;
constexpr std::uint32_t kNgxVersionApiLegacy = 0x00000013u;

inline bool ngx_ok(NVSDK_NGX_Result r)
{
   return (r & 0xFFF00000u) != 0xBAD00000u;
}

struct NVSDK_NGX_Handle {
   unsigned int Id = 0;
};

struct NVSDK_NGX_PathListInfo {
   const wchar_t * const *Path = nullptr;
   unsigned int Length = 0;
};

enum NVSDK_NGX_Logging_Level : int {
   NVSDK_NGX_LOGGING_LEVEL_OFF = 0,
   NVSDK_NGX_LOGGING_LEVEL_ON = 1,
   NVSDK_NGX_LOGGING_LEVEL_VERBOSE = 2,
};

using NVSDK_NGX_AppLogCallback = void(__stdcall *)(const char *, NVSDK_NGX_Logging_Level, int);

struct NVSDK_NGX_LoggingInfo {
   NVSDK_NGX_AppLogCallback LoggingCallback = nullptr;
   NVSDK_NGX_Logging_Level MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
   bool DisableOtherLoggingSinks = false;
};

struct NVSDK_NGX_FeatureCommonInfo {
   NVSDK_NGX_PathListInfo PathListInfo{};
   void *InternalData = nullptr;
   NVSDK_NGX_LoggingInfo LoggingInfo{};
};

struct NVSDK_NGX_Parameter {
   virtual void Set(const char *InName, unsigned long long InValue) = 0;
   virtual void Set(const char *InName, float InValue) = 0;
   virtual void Set(const char *InName, double InValue) = 0;
   virtual void Set(const char *InName, unsigned int InValue) = 0;
   virtual void Set(const char *InName, int InValue) = 0;
   virtual void Set(const char *InName, ID3D11Resource *InValue) = 0;
   virtual void Set(const char *InName, ID3D12Resource *InValue) = 0;
   virtual void Set(const char *InName, void *InValue) = 0;
   virtual NVSDK_NGX_Result Get(const char *InName, unsigned long long *OutValue) const = 0;
   virtual NVSDK_NGX_Result Get(const char *InName, float *OutValue) const = 0;
   virtual NVSDK_NGX_Result Get(const char *InName, double *OutValue) const = 0;
   virtual NVSDK_NGX_Result Get(const char *InName, unsigned int *OutValue) const = 0;
   virtual NVSDK_NGX_Result Get(const char *InName, int *OutValue) const = 0;
   virtual NVSDK_NGX_Result Get(const char *InName, ID3D11Resource **OutValue) const = 0;
   virtual NVSDK_NGX_Result Get(const char *InName, ID3D12Resource **OutValue) const = 0;
   virtual NVSDK_NGX_Result Get(const char *InName, void **OutValue) const = 0;
   virtual void Reset() = 0;
};

using PfnNgxProgressCallback = void(__cdecl *)(float, bool &);
using PfnNgxInitExt = NVSDK_NGX_Result(__cdecl *)(unsigned long long, const wchar_t *,
   ID3D12Device *, std::uint32_t, const NVSDK_NGX_FeatureCommonInfo *);
using PfnNgxInitProjectId = NVSDK_NGX_Result(__cdecl *)(const char *, int, const char *,
   const wchar_t *, ID3D12Device *, std::uint32_t, const NVSDK_NGX_FeatureCommonInfo *);
using PfnNgxAllocateParameters = NVSDK_NGX_Result(__cdecl *)(NVSDK_NGX_Parameter **);
using PfnNgxGetCapabilityParameters = NVSDK_NGX_Result(__cdecl *)(NVSDK_NGX_Parameter **);
using PfnNgxDestroyParameters = NVSDK_NGX_Result(__cdecl *)(NVSDK_NGX_Parameter *);
using PfnNgxCreateFeature = NVSDK_NGX_Result(__cdecl *)(ID3D12GraphicsCommandList *, int,
   NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);
using PfnNgxEvaluateFeature = NVSDK_NGX_Result(__cdecl *)(ID3D12GraphicsCommandList *,
   const NVSDK_NGX_Handle *, const NVSDK_NGX_Parameter *, PfnNgxProgressCallback);
using PfnNgxReleaseFeature = NVSDK_NGX_Result(__cdecl *)(NVSDK_NGX_Handle *);
using PfnNgxShutdown1 = NVSDK_NGX_Result(__cdecl *)(ID3D12Device *, unsigned int *);

// Matches MSNeuralRendering.hlsl cbuffer NeuralConstants (208 bytes; upload stride = 256 bytes).
struct NeuralConstants {
   UINT fullWidth;
   UINT fullHeight;
   UINT workWidth;
   UINT workHeight;

   float invFullW;
   float invFullH;
   float invWorkW;
   float invWorkH;

   UINT flags;
   UINT transferMode;
   UINT frameIndex;
   float hdrK;

   float transferStrength;
   float colourStrength;
   float maxRatio;
   float sharpness;

   float intensity;
   float localStructure;
   float localTone;
   float workingScale;

   UINT style;
   float projX;
   float projY;
   float nearPlane;

   UINT srcWidth;
   UINT srcHeight;
   UINT dstWidth;
   UINT dstHeight;

   float invVP0[4];
   float invVP1[4];
   float invVP2[4];
   float invVP3[4];
   float camPosAndValid[4];
   float worldUpAndPad[4];
};

static_assert(sizeof(NeuralConstants) <= 256, "NeuralConstants must fit one 256-byte CB slot");

constexpr UINT kLightStateStructBytes = 80; // 5 x float4

// Each pass binds 9 SRVs (t0..t8) + 6 UAVs (u0..u5) = 15 descriptors.
// Max 12 dispatches per neural pass -> 180 descriptors -> 192 stride per pass.
constexpr UINT kPassDescStride = 15;
constexpr UINT kSrvCount = 9;
constexpr UINT kUavCount = 6;
constexpr UINT kSinglePassDescStride = 192;
constexpr UINT kFrameDescStride = kSinglePassDescStride * 10;

D3D12_RESOURCE_BARRIER make_transition(ID3D12Resource *res,
   D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   D3D12_RESOURCE_BARRIER b{};
   b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   b.Transition.pResource = res;
   b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
   b.Transition.StateBefore = before;
   b.Transition.StateAfter = after;
   return b;
}

void push_transition(D3D12_RESOURCE_BARRIER *barriers, UINT &count, ID3D12Resource *res,
   D3D12_RESOURCE_STATES &state, D3D12_RESOURCE_STATES target)
{
   if (res == nullptr || state == target) return;
   barriers[count++] = make_transition(res, state, target);
   state = target;
}

bool create_tex2d(ID3D12Device *device, UINT width, UINT height, DXGI_FORMAT format,
   D3D12_RESOURCE_FLAGS flags, Microsoft::WRL::ComPtr<ID3D12Resource> &out)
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
      D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out.ReleaseAndGetAddressOf())));
}

bool create_struct_buf(ID3D12Device *device, UINT64 bytes, Microsoft::WRL::ComPtr<ID3D12Resource> &out)
{
   D3D12_HEAP_PROPERTIES heap{};
   heap.Type = D3D12_HEAP_TYPE_DEFAULT;
   heap.CreationNodeMask = 1;
   heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc{};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   desc.Width = bytes;
   desc.Height = 1;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out.ReleaseAndGetAddressOf())));
}

std::filesystem::path find_ngx_core_dll()
{
   HKEY key = nullptr;
   if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore",
          0, KEY_READ, &key) == ERROR_SUCCESS) {
      wchar_t buf[MAX_PATH * 2]{};
      DWORD size = sizeof(buf);
      DWORD type = 0;
      if (RegQueryValueExW(key, L"NGXPath", nullptr, &type, reinterpret_cast<BYTE *>(buf), &size) == ERROR_SUCCESS
          && (type == REG_SZ || type == REG_EXPAND_SZ)) {
         RegCloseKey(key);
         std::filesystem::path p = std::filesystem::path(buf) / L"_nvngx.dll";
         std::error_code ec;
         if (std::filesystem::is_regular_file(p, ec)) return p;
      } else {
         RegCloseKey(key);
      }
   }
   wchar_t sysDir[MAX_PATH]{};
   if (GetSystemDirectoryW(sysDir, MAX_PATH) > 0) {
      std::filesystem::path p = std::filesystem::path(sysDir) / L"_nvngx.dll";
      std::error_code ec;
      if (std::filesystem::is_regular_file(p, ec)) return p;
   }
   return {};
}

std::filesystem::path find_dlssnr_dll(const std::vector<std::filesystem::path> &searchPaths)
{
   std::error_code ec;
   for (const auto &dir : searchPaths) {
      if (dir.empty()) continue;
      const auto cand = dir / L"nvngx_dlssnr.dll";
      if (std::filesystem::is_regular_file(cand, ec)) return cand;
   }
   wchar_t exePath[MAX_PATH]{};
   if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
      const auto cand = std::filesystem::path(exePath).parent_path() / L"nvngx_dlssnr.dll";
      if (std::filesystem::is_regular_file(cand, ec)) return cand;
   }
   wchar_t localApp[MAX_PATH]{};
   const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
   if (len > 0 && len < MAX_PATH) {
      const auto cand = std::filesystem::path(localApp) / L"PrismShade" / L"dlss5" / L"files" / L"nvngx_dlssnr.dll";
      if (std::filesystem::is_regular_file(cand, ec)) return cand;
   }
   return {};
}

float compute_hdr_k(float hdrExpansion)
{
   const float e = std::clamp(hdrExpansion, 0.5f, 2.5f);
   if (e <= 1.0f) return 0.0f;
   return std::clamp((e - 1.0f) * 0.52f, 0.0f, 0.78f);
}

UINT align_even(UINT v, UINT minVal)
{
   v = std::max(v, minVal);
   return (v + 1u) & ~1u;
}

}  // namespace

struct NeuralRenderer::NgxApi {
   HMODULE coreModule = nullptr;
   bool ownsCoreModule = false;
   bool initialized = false;
   ID3D12Device *boundDevice = nullptr;

   PfnNgxInitExt initExt = nullptr;
   PfnNgxInitProjectId initProjectId = nullptr;
   PfnNgxAllocateParameters allocParams = nullptr;
   PfnNgxGetCapabilityParameters getCapParams = nullptr;
   PfnNgxDestroyParameters destroyParams = nullptr;
   PfnNgxCreateFeature createFeature = nullptr;
   PfnNgxEvaluateFeature evalFeature = nullptr;
   PfnNgxReleaseFeature releaseFeature = nullptr;
   PfnNgxShutdown1 shutdown1 = nullptr;

   NVSDK_NGX_Parameter *params = nullptr;
   bool ownsParams = false;
   NVSDK_NGX_Handle *handlePass1 = nullptr;
   NVSDK_NGX_Handle *handlePass2 = nullptr;

   void release_features()
   {
      if (releaseFeature != nullptr) {
         if (handlePass2 != nullptr) {
            releaseFeature(handlePass2);
            handlePass2 = nullptr;
         }
         if (handlePass1 != nullptr) {
            releaseFeature(handlePass1);
            handlePass1 = nullptr;
         }
      }
   }

   void shutdown()
   {
      release_features();
      if (params != nullptr && ownsParams && destroyParams != nullptr) {
         destroyParams(params);
      }
      params = nullptr;
      ownsParams = false;
      if (initialized && ownsCoreModule && shutdown1 != nullptr && boundDevice != nullptr) {
         unsigned int refCount = 0;
         shutdown1(boundDevice, &refCount);
      }
      initialized = false;
      boundDevice = nullptr;
      coreModule = nullptr;
      ownsCoreModule = false;
   }

   ~NgxApi() { shutdown(); }
};

NeuralRenderer::NeuralRenderer() = default;

NeuralRenderer::~NeuralRenderer()
{
   shutdown();
}

bool NeuralRenderer::init_compute_pipelines(std::string *error)
{
   D3D12_DESCRIPTOR_RANGE srvRange{};
   srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
   srvRange.NumDescriptors = kSrvCount;
   srvRange.BaseShaderRegister = 0;

   D3D12_DESCRIPTOR_RANGE uavRange{};
   uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
   uavRange.NumDescriptors = kUavCount;
   uavRange.BaseShaderRegister = 0;

   D3D12_ROOT_PARAMETER params[3]{};
   params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
   params[0].DescriptorTable.NumDescriptorRanges = 1;
   params[0].DescriptorTable.pDescriptorRanges = &srvRange;
   params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

   params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
   params[1].DescriptorTable.NumDescriptorRanges = 1;
   params[1].DescriptorTable.pDescriptorRanges = &uavRange;
   params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

   params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
   params[2].Descriptor.ShaderRegister = 0;
   params[2].Descriptor.RegisterSpace = 0;
   params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

   D3D12_STATIC_SAMPLER_DESC samplers[2]{};
   samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
   samplers[0].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   samplers[0].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   samplers[0].ShaderRegister = 0;
   samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

   samplers[1] = samplers[0];
   samplers[1].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
   samplers[1].ShaderRegister = 1;

   D3D12_ROOT_SIGNATURE_DESC rsDesc{};
   rsDesc.NumParameters = 3;
   rsDesc.pParameters = params;
   rsDesc.NumStaticSamplers = 2;
   rsDesc.pStaticSamplers = samplers;

   Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
   if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1,
          sigBlob.GetAddressOf(), errBlob.GetAddressOf()))) {
      if (error != nullptr) *error = "neural root signature serialize failed";
      return false;
   }
   if (FAILED(device_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
          IID_PPV_ARGS(rootSig_.ReleaseAndGetAddressOf())))) {
      if (error != nullptr) *error = "neural CreateRootSignature failed";
      return false;
   }

   auto make_pso = [&](const unsigned char *dxil, std::size_t bytes,
      Microsoft::WRL::ComPtr<ID3D12PipelineState> &pso, const char *name) -> bool {
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
      desc.pRootSignature = rootSig_.Get();
      desc.CS = {dxil, bytes};
      if (FAILED(device_->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.ReleaseAndGetAddressOf())))) {
         if (error != nullptr) *error = std::string("CreateComputePipelineState failed for ") + name;
         return false;
      }
      return true;
   };

   if (!make_pso(kNeuralEncodeDxil, kNeuralEncodeDxilSize, psoEncode_, "EncodeWorkingInput")
       || !make_pso(kNeuralComposeDxil, kNeuralComposeDxilSize, psoCompose_, "ComposeDepthBilateral")
       || !make_pso(kNeuralEstimateLightDxil, kNeuralEstimateLightDxilSize, psoEstimateLight_, "EstimateSceneLighting")
       || !make_pso(kNeuralPyramidDxil, kNeuralPyramidDxilSize, psoBuildPyramid_, "BuildScenePyramid")
       || !make_pso(kPrismNeuralLightFieldDxil, kPrismNeuralLightFieldDxilSize, psoLightField_, "PrismNeuralLightField")
       || !make_pso(kPrismNeuralTemporalDxil, kPrismNeuralTemporalDxilSize, psoTemporal_, "PrismNeuralTemporal")
       || !make_pso(kNeuralBloomDownDxil, kNeuralBloomDownDxilSize, psoBloomDown_, "BloomDownsampleKaris")
       || !make_pso(kNeuralBloomUpDxil, kNeuralBloomUpDxilSize, psoBloomUp_, "BloomUpsampleTent")
       || !make_pso(kPrismNeuralCompositeDxil, kPrismNeuralCompositeDxilSize, psoNeuralComposite_, "PrismNeuralComposite")) {
      return false;
   }

   D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
   heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
   heapDesc.NumDescriptors = kFrameDescStride * kUploadFrames;
   heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
   if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descHeap_.ReleaseAndGetAddressOf())))) {
      if (error != nullptr) *error = "neural CreateDescriptorHeap failed";
      return false;
   }
   descSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

   D3D12_HEAP_PROPERTIES upHeap{};
   upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
   upHeap.CreationNodeMask = 1;
   upHeap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC cbDesc{};
   cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   cbDesc.Width = 256u * kCbSlotsPerFrame;
   cbDesc.Height = 1;
   cbDesc.DepthOrArraySize = 1;
   cbDesc.MipLevels = 1;
   cbDesc.SampleDesc.Count = 1;
   cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

   for (UINT i = 0; i < kUploadFrames; ++i) {
      if (FAILED(device_->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
             D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(cbUpload_[i].ReleaseAndGetAddressOf())))) {
         if (error != nullptr) *error = "neural constant upload buffer failed";
         return false;
      }
      void *ptr = nullptr;
      if (FAILED(cbUpload_[i]->Map(0, nullptr, &ptr)) || ptr == nullptr) {
         if (error != nullptr) *error = "neural constant map failed";
         return false;
      }
      cbMapped_[i] = static_cast<std::uint8_t *>(ptr);
   }
   return true;
}

bool NeuralRenderer::init_ngx_runtime(const std::vector<std::filesystem::path> &searchPaths,
   std::string *detail)
{
   dlssnrDllPath_ = find_dlssnr_dll(searchPaths);
   if (dlssnrDllPath_.empty()) {
      if (detail != nullptr) *detail = "PrismNeural PBR ready (install signed nvngx_dlssnr.dll for DLSS 5)";
      return false;
   }

   auto api = std::make_unique<NgxApi>();

   HMODULE existing = GetModuleHandleW(L"_nvngx.dll");
   if (existing != nullptr) {
      api->coreModule = existing;
      api->ownsCoreModule = false;
   } else {
      const auto corePath = find_ngx_core_dll();
      if (corePath.empty()) {
         if (detail != nullptr) *detail = "PrismNeural PBR ready (NVIDIA NGX driver not present)";
         return false;
      }
      api->coreModule = LoadLibraryW(corePath.c_str());
      if (api->coreModule == nullptr) {
         if (detail != nullptr) *detail = "PrismNeural PBR ready (failed to load _nvngx.dll)";
         return false;
      }
      api->ownsCoreModule = true;
   }

   auto load_proc = [&](auto &fn, const char *name) -> bool {
      fn = reinterpret_cast<std::decay_t<decltype(fn)>>(
         reinterpret_cast<void *>(GetProcAddress(api->coreModule, name)));
      return fn != nullptr;
   };

   if (!load_proc(api->initExt, "NVSDK_NGX_D3D12_Init_Ext")
       || !load_proc(api->allocParams, "NVSDK_NGX_D3D12_AllocateParameters")
       || !load_proc(api->destroyParams, "NVSDK_NGX_D3D12_DestroyParameters")
       || !load_proc(api->createFeature, "NVSDK_NGX_D3D12_CreateFeature")
       || !load_proc(api->evalFeature, "NVSDK_NGX_D3D12_EvaluateFeature")
       || !load_proc(api->releaseFeature, "NVSDK_NGX_D3D12_ReleaseFeature")) {
      if (detail != nullptr) *detail = "PrismNeural PBR ready (_nvngx.dll missing D3D12 exports)";
      return false;
   }
   (void)load_proc(api->initProjectId, "NVSDK_NGX_D3D12_Init_ProjectID");
   (void)load_proc(api->getCapParams, "NVSDK_NGX_D3D12_GetCapabilityParameters");
   (void)load_proc(api->shutdown1, "NVSDK_NGX_D3D12_Shutdown1");

   std::vector<std::wstring> dirStrings;
   dirStrings.push_back(dlssnrDllPath_.parent_path().wstring());
   for (const auto &p : searchPaths) {
      if (p.empty()) continue;
      std::wstring ws = p.wstring();
      if (std::find(dirStrings.begin(), dirStrings.end(), ws) == dirStrings.end()) {
         dirStrings.push_back(std::move(ws));
      }
   }
   std::vector<const wchar_t *> dirPtrs;
   dirPtrs.reserve(dirStrings.size());
   for (const auto &s : dirStrings) dirPtrs.push_back(s.c_str());

   NVSDK_NGX_FeatureCommonInfo commonInfo{};
   commonInfo.PathListInfo.Path = dirPtrs.data();
   commonInfo.PathListInfo.Length = static_cast<unsigned int>(dirPtrs.size());
   commonInfo.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
   commonInfo.LoggingInfo.DisableOtherLoggingSinks = true;

   wchar_t tempDir[MAX_PATH]{};
   std::wstring dataPath = (GetTempPathW(MAX_PATH, tempDir) > 0)
      ? std::wstring(tempDir) : dlssnrDllPath_.parent_path().wstring();

   NVSDK_NGX_Result initRes = 0xBAD00001u;
   if (api->initProjectId != nullptr) {
      initRes = api->initProjectId("d4e8d2a1-7a5b-4a8e-9b2e-6d8c3a9f2c11",
         0, "1.0.0", dataPath.c_str(), device_, kNgxVersionApi, &commonInfo);
      if (!ngx_ok(initRes)) {
         initRes = api->initProjectId("d4e8d2a1-7a5b-4a8e-9b2e-6d8c3a9f2c11",
            0, "1.0.0", dataPath.c_str(), device_, kNgxVersionApiLegacy, &commonInfo);
      }
   }
   if (!ngx_ok(initRes)) {
      initRes = api->initExt(0x23131313ULL, dataPath.c_str(), device_, kNgxVersionApi, &commonInfo);
      if (!ngx_ok(initRes)) {
         initRes = api->initExt(0x23131313ULL, dataPath.c_str(), device_, kNgxVersionApiLegacy, &commonInfo);
      }
   }
   if (!ngx_ok(initRes)) {
      char msg[128]{};
      std::snprintf(msg, sizeof(msg), "PrismNeural PBR ready (NGX init 0x%08x)", initRes);
      if (detail != nullptr) *detail = msg;
      return false;
   }

   api->initialized = true;
   api->boundDevice = device_;

   NVSDK_NGX_Result paramRes = api->allocParams(&api->params);
   if (ngx_ok(paramRes) && api->params != nullptr) {
      api->ownsParams = true;
   } else if (api->getCapParams != nullptr) {
      paramRes = api->getCapParams(&api->params);
      api->ownsParams = false;
   }
   if (!ngx_ok(paramRes) || api->params == nullptr) {
      if (detail != nullptr) *detail = "PrismNeural PBR ready (NGX params unavailable)";
      return false;
   }

   ngx_ = std::move(api);
   if (detail != nullptr) *detail = "DLSS 5 NGX + PrismNeural PBR ready";
   return true;
}

bool NeuralRenderer::initialize(ID3D12Device *device,
   const std::vector<std::filesystem::path> &searchPaths, std::string *statusOut)
{
   shutdown();
   if (device == nullptr) {
      status_ = "no D3D12 device";
      if (statusOut != nullptr) *statusOut = status_;
      return false;
   }
   device_ = device;
   searchPaths_ = searchPaths;

   std::string compErr;
   if (!init_compute_pipelines(&compErr)) {
      status_ = compErr;
      if (statusOut != nullptr) *statusOut = status_;
      shutdown();
      return false;
   }
   computeReady_ = true;

   std::string ngxDetail;
   ngxReady_ = init_ngx_runtime(searchPaths_, &ngxDetail);
   status_ = ngxDetail;
   activeBackend_ = ngxReady_ ? "dlss5-ngx" : "prism-neural-pbr";
   if (statusOut != nullptr) *statusOut = status_;
   return true;
}

void NeuralRenderer::release_ngx_features()
{
   if (ngx_) ngx_->release_features();
   ngxFeatWidth_ = 0;
   ngxFeatHeight_ = 0;
   ngxFeatPreset_ = 0xFFFFFFFFu;
   ngxFeatStyle_ = 0xFFFFFFFFu;
   ngxFeatPasses_ = 0;
   ngxFeatAutoMask_ = 0xFFFFFFFFu;
   ngxNeedReset_ = true;
}

void NeuralRenderer::release_size_resources()
{
   release_ngx_features();
   workColor_.Reset();
   workOutputA_.Reset();
   workOutputB_.Reset();
   workDepth_.Reset();
   workMotion_.Reset();
   workColorState_ = D3D12_RESOURCE_STATE_COMMON;
   workOutputAState_ = D3D12_RESOURCE_STATE_COMMON;
   workOutputBState_ = D3D12_RESOURCE_STATE_COMMON;
   workDepthState_ = D3D12_RESOURCE_STATE_COMMON;
   workMotionState_ = D3D12_RESOURCE_STATE_COMMON;
   fullWidth_ = 0;
   fullHeight_ = 0;
   workWidth_ = 0;
   workHeight_ = 0;

   relightBounce_.Reset();
   relightSpec_.Reset();
   relightHalfDepth_.Reset();
   bloomExtract_.Reset();
   for (int i = 0; i < 2; ++i) {
      lightStateBuf_[i].Reset();
      lightStateBufState_[i] = D3D12_RESOURCE_STATE_COMMON;
      relightHistBounce_[i].Reset();
      relightHistSpec_[i].Reset();
      relightHistBounceState_[i] = D3D12_RESOURCE_STATE_COMMON;
      relightHistSpecState_[i] = D3D12_RESOURCE_STATE_COMMON;
      bloomUp_[i].Reset();
      bloomUpState_[i] = D3D12_RESOURCE_STATE_COMMON;
   }
   for (int i = 0; i < 3; ++i) {
      bloomDown_[i].Reset();
      bloomDownState_[i] = D3D12_RESOURCE_STATE_COMMON;
      bloomW_[i] = 0;
      bloomH_[i] = 0;
   }
   relightBounceState_ = D3D12_RESOURCE_STATE_COMMON;
   relightSpecState_ = D3D12_RESOURCE_STATE_COMMON;
   relightHalfDepthState_ = D3D12_RESOURCE_STATE_COMMON;
   bloomExtractState_ = D3D12_RESOURCE_STATE_COMMON;
   relightW_ = 0;
   relightH_ = 0;
   relightHistValid_ = false;
   relightPingPong_.Reset();
   relightPingPongW_ = 0;
   relightPingPongH_ = 0;
   relightPingPongFmt_ = DXGI_FORMAT_UNKNOWN;
   relightPingPongState_ = D3D12_RESOURCE_STATE_COMMON;
}

void NeuralRenderer::shutdown()
{
   release_size_resources();
   if (ngx_) {
      ngx_->shutdown();
      ngx_.reset();
   }
   for (UINT i = 0; i < kUploadFrames; ++i) {
      if (cbUpload_[i] && cbMapped_[i] != nullptr) {
         cbUpload_[i]->Unmap(0, nullptr);
         cbMapped_[i] = nullptr;
      }
      cbUpload_[i].Reset();
   }
   descHeap_.Reset();
   psoEncode_.Reset();
   psoCompose_.Reset();
   psoEstimateLight_.Reset();
   psoBuildPyramid_.Reset();
   psoLightField_.Reset();
   psoTemporal_.Reset();
   psoBloomDown_.Reset();
   psoBloomUp_.Reset();
   psoNeuralComposite_.Reset();
   rootSig_.Reset();
   computeReady_ = false;
   ngxReady_ = false;
   ngxCreateFailedPermanent_ = false;
   lastUsedDlss5_ = false;
   device_ = nullptr;
}

bool NeuralRenderer::ensure_work_resources(UINT fullW, UINT fullH, UINT workW, UINT workH, bool needSecondPass)
{
   if (device_ == nullptr || fullW == 0 || fullH == 0 || workW == 0 || workH == 0) return false;
   fullWidth_ = fullW;
   fullHeight_ = fullH;
   if (workWidth_ != workW || workHeight_ != workH || !workColor_ || !workOutputA_
       || !workDepth_ || !workMotion_) {
      release_ngx_features();
      workColor_.Reset();
      workOutputA_.Reset();
      workOutputB_.Reset();
      workDepth_.Reset();
      workMotion_.Reset();
      workColorState_ = D3D12_RESOURCE_STATE_COMMON;
      workOutputAState_ = D3D12_RESOURCE_STATE_COMMON;
      workOutputBState_ = D3D12_RESOURCE_STATE_COMMON;
      workDepthState_ = D3D12_RESOURCE_STATE_COMMON;
      workMotionState_ = D3D12_RESOURCE_STATE_COMMON;

      const D3D12_RESOURCE_FLAGS uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      if (!create_tex2d(device_, workW, workH, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, workColor_)
          || !create_tex2d(device_, workW, workH, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, workOutputA_)
          || !create_tex2d(device_, workW, workH, DXGI_FORMAT_R32_FLOAT, uav, workDepth_)
          || !create_tex2d(device_, workW, workH, DXGI_FORMAT_R16G16_FLOAT, uav, workMotion_)) {
         return false;
      }
      workWidth_ = workW;
      workHeight_ = workH;
   }
   if (needSecondPass && !workOutputB_) {
      if (!create_tex2d(device_, workW, workH, DXGI_FORMAT_R16G16B16A16_FLOAT,
             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, workOutputB_)) {
         return false;
      }
      workOutputBState_ = D3D12_RESOURCE_STATE_COMMON;
   }
   return true;
}

bool NeuralRenderer::ensure_relight_resources(UINT fullW, UINT fullH, UINT halfW, UINT halfH)
{
   if (device_ == nullptr || fullW == 0 || fullH == 0 || halfW == 0 || halfH == 0) return false;
   fullWidth_ = fullW;
   fullHeight_ = fullH;
   if (relightW_ == halfW && relightH_ == halfH && relightBounce_ && relightSpec_ && bloomDown_[2]) {
      return true;
   }

   relightBounce_.Reset();
   relightSpec_.Reset();
   relightHalfDepth_.Reset();
   bloomExtract_.Reset();
   for (int i = 0; i < 2; ++i) {
      lightStateBuf_[i].Reset();
      lightStateBufState_[i] = D3D12_RESOURCE_STATE_COMMON;
      relightHistBounce_[i].Reset();
      relightHistSpec_[i].Reset();
      relightHistBounceState_[i] = D3D12_RESOURCE_STATE_COMMON;
      relightHistSpecState_[i] = D3D12_RESOURCE_STATE_COMMON;
      bloomUp_[i].Reset();
      bloomUpState_[i] = D3D12_RESOURCE_STATE_COMMON;
   }
   for (int i = 0; i < 3; ++i) {
      bloomDown_[i].Reset();
      bloomDownState_[i] = D3D12_RESOURCE_STATE_COMMON;
   }
   relightBounceState_ = D3D12_RESOURCE_STATE_COMMON;
   relightSpecState_ = D3D12_RESOURCE_STATE_COMMON;
   relightHalfDepthState_ = D3D12_RESOURCE_STATE_COMMON;
   bloomExtractState_ = D3D12_RESOURCE_STATE_COMMON;

   bloomW_[0] = std::max(halfW / 2u, 16u);
   bloomH_[0] = std::max(halfH / 2u, 16u);
   bloomW_[1] = std::max(bloomW_[0] / 2u, 8u);
   bloomH_[1] = std::max(bloomH_[0] / 2u, 8u);
   bloomW_[2] = std::max(bloomW_[1] / 2u, 4u);
   bloomH_[2] = std::max(bloomH_[1] / 2u, 4u);

   const D3D12_RESOURCE_FLAGS uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
   const DXGI_FORMAT hdrFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
   if (!create_struct_buf(device_, kLightStateStructBytes, lightStateBuf_[0])
       || !create_struct_buf(device_, kLightStateStructBytes, lightStateBuf_[1])
       || !create_tex2d(device_, halfW, halfH, hdrFmt, uav, relightBounce_)
       || !create_tex2d(device_, halfW, halfH, hdrFmt, uav, relightSpec_)
       || !create_tex2d(device_, halfW, halfH, DXGI_FORMAT_R32_FLOAT, uav, relightHalfDepth_)
       || !create_tex2d(device_, halfW, halfH, hdrFmt, uav, relightHistBounce_[0])
       || !create_tex2d(device_, halfW, halfH, hdrFmt, uav, relightHistBounce_[1])
       || !create_tex2d(device_, halfW, halfH, hdrFmt, uav, relightHistSpec_[0])
       || !create_tex2d(device_, halfW, halfH, hdrFmt, uav, relightHistSpec_[1])
       || !create_tex2d(device_, halfW, halfH, hdrFmt, uav, bloomExtract_)
       || !create_tex2d(device_, bloomW_[0], bloomH_[0], hdrFmt, uav, bloomDown_[0])
       || !create_tex2d(device_, bloomW_[1], bloomH_[1], hdrFmt, uav, bloomDown_[1])
       || !create_tex2d(device_, bloomW_[2], bloomH_[2], hdrFmt, uav, bloomDown_[2])
       || !create_tex2d(device_, bloomW_[1], bloomH_[1], hdrFmt, uav, bloomUp_[0])
       || !create_tex2d(device_, bloomW_[0], bloomH_[0], hdrFmt, uav, bloomUp_[1])) {
      return false;
   }
   relightW_ = halfW;
   relightH_ = halfH;
   relightHistValid_ = false;
   return true;
}

bool NeuralRenderer::ensure_ngx_features(ID3D12GraphicsCommandList *list, UINT workW, UINT workH,
   const OverlayNeuralSettings &settings)
{
   if (!ngxReady_ || !ngx_ || ngx_->params == nullptr || ngxCreateFailedPermanent_) return false;

   const std::uint32_t preset = std::min(settings.model_preset, 3u);
   const std::uint32_t style = (settings.style == 3u) ? 1u : std::min(settings.style, 2u);
   const std::uint32_t passes = (settings.passes >= 2u) ? 2u : 1u;
   const std::uint32_t autoMask = settings.auto_mask != 0u ? 1u : 0u;
   const float intensity = std::clamp(settings.intensity, 0.0f, 2.0f);
   const float structure = std::clamp(settings.local_structure, 0.0f, 2.0f);
   const float tone = std::clamp(settings.local_tone, 0.0f, 2.0f);
   const float skin = std::clamp(settings.skin_structure, -1.0f, 2.0f);

   const bool matches = ngx_->handlePass1 != nullptr
      && (passes < 2u || ngx_->handlePass2 != nullptr)
      && ngxFeatWidth_ == workW
      && ngxFeatHeight_ == workH
      && ngxFeatPreset_ == preset
      && ngxFeatStyle_ == style
      && ngxFeatPasses_ == passes
      && ngxFeatAutoMask_ == autoMask;

   if (matches) return true;

   release_ngx_features();

   auto build_one = [&](NVSDK_NGX_Handle *&outHandle, bool isPass2) -> NVSDK_NGX_Result {
      NVSDK_NGX_Parameter *p = ngx_->params;
      p->Set("CreationNodeMask", 1u);
      p->Set("VisibilityNodeMask", 1u);
      p->Set("DLSSNR.Enabled", 1);
      p->Set("DLSSNR.Width", static_cast<unsigned int>(workW));
      p->Set("DLSSNR.Height", static_cast<unsigned int>(workH));
      p->Set("DLSSNR.Hint.Render.Preset", static_cast<unsigned int>(preset));
      p->Set("DLSSNR.Style", static_cast<int>(style));
      p->Set("DLSSNR.Intensity", intensity);
      p->Set("DLSSNR.LocalStructureStrength", structure);
      p->Set("DLSSNR.LocalToneStrength", isPass2 ? 0.0f : tone);
      p->Set("DLSSNR.SkinStructureStrength", skin < 0.0f ? structure : skin);
      p->Set("DLSSNR.UseAutoMask", static_cast<int>(autoMask));
      return ngx_->createFeature(list, kNgxFeatureDlssNr, p, &outHandle);
   };

   const NVSDK_NGX_Result r1 = build_one(ngx_->handlePass1, false);
   if (!ngx_ok(r1) || ngx_->handlePass1 == nullptr) {
      char msg[160]{};
      if (r1 == 0xBAD0000Bu) {
         std::snprintf(msg, sizeof(msg),
            "NGX rejected unsigned/incompatible nvngx_dlssnr.dll (0x%08x); using PrismNeural PBR", r1);
      } else {
         std::snprintf(msg, sizeof(msg), "DLSS 5 CreateFeature(18) returned 0x%08x; using PrismNeural PBR", r1);
      }
      status_ = msg;
      ngx_->handlePass1 = nullptr;
      if (r1 == 0xBAD00001u || r1 == 0xBAD00002u || r1 == 0xBAD0000Bu) {
         ngxCreateFailedPermanent_ = true;
      }
      return false;
   }

   if (passes >= 2u) {
      const NVSDK_NGX_Result r2 = build_one(ngx_->handlePass2, true);
      if (!ngx_ok(r2) || ngx_->handlePass2 == nullptr) {
         ngx_->handlePass2 = nullptr;
      }
   }

   ngxFeatWidth_ = workW;
   ngxFeatHeight_ = workH;
   ngxFeatPreset_ = preset;
   ngxFeatStyle_ = style;
   ngxFeatPasses_ = (ngx_->handlePass2 != nullptr) ? 2u : 1u;
   ngxFeatAutoMask_ = autoMask;
   ngxNeedReset_ = true;
   status_ = "DLSS 5 Neural Rendering active";
   return true;
}

bool NeuralRenderer::render_dlss5_ngx(ID3D12GraphicsCommandList *list, ID3D12Resource *colour,
   DXGI_FORMAT colourFormat, ID3D12Resource *depth, ID3D12Resource *motion, ID3D12Resource *output,
   const NeuralFrameParams &params, UINT workW, UINT workH, bool foveated, float effScale)
{
   const bool wantTwoPasses = params.settings.passes >= 2u;
   if (!ensure_work_resources(params.width, params.height, workW, workH, wantTwoPasses)) {
      return false;
   }
   if (!ensure_ngx_features(list, workW, workH, params.settings)) {
      return false;
   }

   const bool runPass2 = wantTwoPasses && ngx_->handlePass2 != nullptr && workOutputB_ != nullptr;
   const bool is1to1 = (workW == params.width && workH == params.height && !foveated);
   const UINT slot = frameSlot_;
   frameSlot_ = (frameSlot_ + 1u) % kUploadFrames;

   const float aspect = static_cast<float>(params.width) / std::max(1.0f, static_cast<float>(params.height));
   const float defaultProjY = 1.428148f; // 1 / tan(35 deg) -> 70 deg vertical FOV
   const float projY = params.projY > 0.1f ? params.projY : defaultProjY;
   const float projX = params.projX > 0.1f ? params.projX : (projY / aspect);

   NeuralConstants cb{};
   cb.fullWidth = params.width;
   cb.fullHeight = params.height;
   cb.workWidth = workW;
   cb.workHeight = workH;
   cb.invFullW = 1.0f / static_cast<float>(params.width);
   cb.invFullH = 1.0f / static_cast<float>(params.height);
   cb.invWorkW = 1.0f / static_cast<float>(workW);
   cb.invWorkH = 1.0f / static_cast<float>(workH);
   cb.flags = (foveated ? 1u : 0u)
      | (params.settings.pre_enhance ? 2u : 0u)
      | (params.hasDepth && depth != nullptr ? 4u : 0u)
      | (params.hasMotion && motion != nullptr ? 8u : 0u)
      | (params.reset ? 16u : 0u)
      | (is1to1 ? 32u : 0u);
   cb.transferMode = std::min(params.settings.transfer_mode, 2u);
   cb.frameIndex = params.frameIndex;
   cb.hdrK = compute_hdr_k(params.settings.hdr_expansion);
   cb.transferStrength = std::clamp(params.settings.transfer_strength, 0.0f, 1.5f);
   cb.colourStrength = std::clamp(params.settings.colour_strength, 0.0f, 1.5f);
   cb.maxRatio = std::clamp(params.settings.max_ratio, 1.0f, 4.0f);
   cb.sharpness = std::clamp(params.settings.sharpness, 0.0f, 1.0f);
   cb.intensity = std::clamp(params.settings.intensity, 0.0f, 2.0f);
   cb.localStructure = std::clamp(params.settings.local_structure, 0.0f, 2.0f);
   cb.localTone = std::clamp(params.settings.local_tone, 0.0f, 2.0f);
   cb.workingScale = effScale;
   cb.style = (params.settings.style == 3u) ? 1u : std::min(params.settings.style, 2u);
   cb.projX = projX;
   cb.projY = projY;
   cb.nearPlane = params.nearPlane > 0.001f ? params.nearPlane : 0.1f;
   std::memcpy(cbMapped_[slot], &cb, sizeof(cb));

   const UINT baseIdx = slot * kFrameDescStride;
   auto cpu_at = [&](UINT offset) {
      D3D12_CPU_DESCRIPTOR_HANDLE h = descHeap_->GetCPUDescriptorHandleForHeapStart();
      h.ptr += static_cast<SIZE_T>(baseIdx + offset) * descSize_;
      return h;
   };
   auto gpu_at = [&](UINT offset) {
      D3D12_GPU_DESCRIPTOR_HANDLE h = descHeap_->GetGPUDescriptorHandleForHeapStart();
      h.ptr += static_cast<UINT64>(baseIdx + offset) * descSize_;
      return h;
   };
   auto bind_srv = [&](UINT offset, ID3D12Resource *res, DXGI_FORMAT fmt) {
      D3D12_SHADER_RESOURCE_VIEW_DESC d{};
      d.Format = fmt;
      d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      d.Texture2D.MipLevels = 1;
      device_->CreateShaderResourceView(res, &d, cpu_at(offset));
   };
   auto bind_uav = [&](UINT offset, ID3D12Resource *res, DXGI_FORMAT fmt) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
      d.Format = fmt;
      d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      device_->CreateUnorderedAccessView(res, nullptr, &d, cpu_at(offset));
   };

   // Pass 0: EncodeWorkingInput
   const UINT p0 = 0;
   bind_srv(p0 + 0, colour, colourFormat);
   bind_srv(p0 + 1, depth != nullptr ? depth : workDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
   bind_srv(p0 + 2, motion != nullptr ? motion : workMotion_.Get(), DXGI_FORMAT_R16G16_FLOAT);
   bind_srv(p0 + 3, workColor_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_srv(p0 + 4, workOutputA_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_srv(p0 + 5, workDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
   bind_srv(p0 + 6, workColor_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_srv(p0 + 7, workColor_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_srv(p0 + 8, workColor_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   bind_uav(p0 + 9,  workColor_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_uav(p0 + 10, workDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
   bind_uav(p0 + 11, workMotion_.Get(), DXGI_FORMAT_R16G16_FLOAT);
   bind_uav(p0 + 12, workOutputA_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_uav(p0 + 13, workOutputA_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_uav(p0 + 14, workOutputA_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   {
      D3D12_RESOURCE_BARRIER b[5]{};
      UINT nb = 0;
      push_transition(b, nb, workColor_.Get(), workColorState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      push_transition(b, nb, workDepth_.Get(), workDepthState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      push_transition(b, nb, workMotion_.Get(), workMotionState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      push_transition(b, nb, workOutputA_.Get(), workOutputAState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      if (runPass2) push_transition(b, nb, workOutputB_.Get(), workOutputBState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      if (nb > 0) list->ResourceBarrier(nb, b);
   }

   ID3D12DescriptorHeap *heaps[] = {descHeap_.Get()};
   list->SetDescriptorHeaps(1, heaps);
   list->SetComputeRootSignature(rootSig_.Get());
   list->SetPipelineState(psoEncode_.Get());
   list->SetComputeRootDescriptorTable(0, gpu_at(p0));
   list->SetComputeRootDescriptorTable(1, gpu_at(p0 + kSrvCount));
   list->SetComputeRootConstantBufferView(2, cbUpload_[slot]->GetGPUVirtualAddress());
   list->Dispatch((workW + 7u) / 8u, (workH + 7u) / 8u, 1u);

   {
      D3D12_RESOURCE_BARRIER uavB[3]{};
      uavB[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; uavB[0].UAV.pResource = workColor_.Get();
      uavB[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; uavB[1].UAV.pResource = workDepth_.Get();
      uavB[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; uavB[2].UAV.pResource = workMotion_.Get();
      list->ResourceBarrier(3, uavB);
   }

   const int resetFlag = (params.reset || ngxNeedReset_) ? 1 : 0;
   auto eval_ngx = [&](NVSDK_NGX_Handle *handle, ID3D12Resource *inCol, ID3D12Resource *outCol, bool isPass2) -> NVSDK_NGX_Result {
      NVSDK_NGX_Parameter *p = ngx_->params;
      p->Set("DLSSNR.Enabled", 1);
      p->Set("DLSSNR.Color", inCol);
      p->Set("DLSSNR.Output", outCol);
      p->Set("DLSSNR.Depth", workDepth_.Get());
      p->Set("DLSSNR.MVec", workMotion_.Get());
      p->Set("DLSSNR.DepthInverted", 1);
      p->Set("DLSSNR.MVecScaleX", 1.0f);
      p->Set("DLSSNR.MVecScaleY", 1.0f);
      p->Set("DLSSNR.Reset", resetFlag);
      p->Set("DLSSNR.Width", static_cast<unsigned int>(workW));
      p->Set("DLSSNR.Height", static_cast<unsigned int>(workH));
      p->Set("DLSSNR.ColorSubrectBaseX", 0u);
      p->Set("DLSSNR.ColorSubrectBaseY", 0u);
      p->Set("DLSSNR.ColorSubrectWidth", static_cast<unsigned int>(workW));
      p->Set("DLSSNR.ColorSubrectHeight", static_cast<unsigned int>(workH));
      p->Set("DLSSNR.OutputSubrectBaseX", 0u);
      p->Set("DLSSNR.OutputSubrectBaseY", 0u);
      p->Set("DLSSNR.OutputSubrectWidth", static_cast<unsigned int>(workW));
      p->Set("DLSSNR.OutputSubrectHeight", static_cast<unsigned int>(workH));
      p->Set("DLSSNR.DepthSubrectBaseX", 0u);
      p->Set("DLSSNR.DepthSubrectBaseY", 0u);
      p->Set("DLSSNR.DepthSubrectWidth", static_cast<unsigned int>(workW));
      p->Set("DLSSNR.DepthSubrectHeight", static_cast<unsigned int>(workH));
      p->Set("DLSSNR.MVecSubrectBaseX", 0u);
      p->Set("DLSSNR.MVecSubrectBaseY", 0u);
      p->Set("DLSSNR.MVecSubrectWidth", static_cast<unsigned int>(workW));
      p->Set("DLSSNR.MVecSubrectHeight", static_cast<unsigned int>(workH));
      p->Set("DLSSNR.Intensity", cb.intensity);
      p->Set("DLSSNR.LocalStructureStrength", cb.localStructure);
      p->Set("DLSSNR.LocalToneStrength", isPass2 ? 0.0f : cb.localTone);
      const float skin = std::clamp(params.settings.skin_structure, -1.0f, 2.0f);
      p->Set("DLSSNR.SkinStructureStrength", skin < 0.0f ? cb.localStructure : skin);
      p->Set("DLSSNR.UseAutoMask", params.settings.auto_mask != 0u ? 1 : 0);
      return ngx_->evalFeature(list, handle, p, nullptr);
   };

   const NVSDK_NGX_Result e1 = eval_ngx(ngx_->handlePass1, workColor_.Get(), workOutputA_.Get(), false);
   if (!ngx_ok(e1)) {
      char msg[128]{};
      std::snprintf(msg, sizeof(msg), "DLSS 5 EvaluateFeature failed (0x%08x)", e1);
      status_ = msg;
      return false;
   }

   ID3D12Resource *finalWorkOut = workOutputA_.Get();
   D3D12_RESOURCE_STATES *finalWorkOutState = &workOutputAState_;
   const std::uint32_t totalNgxPasses = std::clamp(params.settings.passes, 1u, kMaxNeuralPasses);
   if (runPass2 && totalNgxPasses >= 2u) {
      ID3D12Resource *srcBuf = workOutputA_.Get();
      ID3D12Resource *dstBuf = workOutputB_.Get();
      D3D12_RESOURCE_STATES *dstState = &workOutputBState_;
      for (std::uint32_t pIdx = 1u; pIdx < totalNgxPasses; ++pIdx) {
         D3D12_RESOURCE_BARRIER uavMid{};
         uavMid.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
         uavMid.UAV.pResource = srcBuf;
         list->ResourceBarrier(1, &uavMid);
         if (!ngx_ok(eval_ngx(ngx_->handlePass2, srcBuf, dstBuf, true))) {
            break;
         }
         finalWorkOut = dstBuf;
         finalWorkOutState = dstState;
         std::swap(srcBuf, dstBuf);
         dstState = (dstBuf == workOutputB_.Get()) ? &workOutputBState_ : &workOutputAState_;
      }
   }
   ngxNeedReset_ = false;

   // Pass 1: ComposeDepthBilateral
   {
      D3D12_RESOURCE_BARRIER b[3]{};
      UINT nb = 0;
      push_transition(b, nb, workColor_.Get(), workColorState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, finalWorkOut, *finalWorkOutState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, workDepth_.Get(), workDepthState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      if (nb > 0) list->ResourceBarrier(nb, b);
   }

   const UINT p1 = kPassDescStride;
   bind_srv(p1 + 0, colour, colourFormat);
   bind_srv(p1 + 1, depth != nullptr ? depth : workDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
   bind_srv(p1 + 2, motion != nullptr ? motion : workMotion_.Get(), DXGI_FORMAT_R16G16_FLOAT);
   bind_srv(p1 + 3, workColor_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_srv(p1 + 4, finalWorkOut, DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_srv(p1 + 5, workDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
   bind_srv(p1 + 6, workColor_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_srv(p1 + 7, workColor_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_srv(p1 + 8, workColor_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   bind_uav(p1 + 9,  output, colourFormat);
   bind_uav(p1 + 10, workDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
   bind_uav(p1 + 11, workMotion_.Get(), DXGI_FORMAT_R16G16_FLOAT);
   bind_uav(p1 + 12, workOutputA_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_uav(p1 + 13, workOutputA_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   bind_uav(p1 + 14, workOutputA_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   list->SetDescriptorHeaps(1, heaps);
   list->SetComputeRootSignature(rootSig_.Get());
   list->SetPipelineState(psoCompose_.Get());
   list->SetComputeRootDescriptorTable(0, gpu_at(p1));
   list->SetComputeRootDescriptorTable(1, gpu_at(p1 + kSrvCount));
   list->SetComputeRootConstantBufferView(2, cbUpload_[slot]->GetGPUVirtualAddress());
   list->Dispatch((params.width + 7u) / 8u, (params.height + 7u) / 8u, 1u);

   activeBackend_ = "dlss5-ngx";
   lastUsedDlss5_ = true;
   return true;
}

bool NeuralRenderer::render_prism_neural_pbr(ID3D12GraphicsCommandList *list, ID3D12Resource *colour,
   DXGI_FORMAT colourFormat, ID3D12Resource *depth, ID3D12Resource *motion, ID3D12Resource *output,
   const NeuralFrameParams &params, UINT halfW, UINT halfH,
   UINT passIndex, UINT totalPasses, UINT slot)
{
   if (!ensure_relight_resources(params.width, params.height, halfW, halfH)) {
      return false;
   }

   const bool isSubPass = (passIndex > 0u);
   const bool isFinalPass = (passIndex + 1u >= totalPasses);

   // Pass 0 owns the persistent frame-to-frame temporal history and auto-light state.
   // Stacked passes (>0) write their spatial-bilateral scratch to the alternate slot
   // without flipping relightHistIndex_ or re-running EstimateSceneLighting, so multi-pass
   // never corrupts temporal history and never flickers!
   const UINT readHist = relightHistIndex_;
   const UINT writeHist = 1u - relightHistIndex_;
   if (!isSubPass) {
      relightHistIndex_ = writeHist;
   }
   const UINT readLight = isSubPass ? (1u - lightStateIdx_) : lightStateIdx_;
   const UINT writeLight = isSubPass ? lightStateIdx_ : (1u - lightStateIdx_);
   if (!isSubPass) {
      lightStateIdx_ = writeLight;
   }

   const float aspect = static_cast<float>(params.width) / std::max(1.0f, static_cast<float>(params.height));
   const float defaultProjY = 1.428148f;
   const float projY = params.projY > 0.1f ? params.projY : defaultProjY;
   const float projX = params.projX > 0.1f ? params.projX : (projY / aspect);

   NeuralConstants baseCb{};
   baseCb.fullWidth = params.width;
   baseCb.fullHeight = params.height;
   baseCb.workWidth = halfW;
   baseCb.workHeight = halfH;
   baseCb.invFullW = 1.0f / static_cast<float>(params.width);
   baseCb.invFullH = 1.0f / static_cast<float>(params.height);
   baseCb.invWorkW = 1.0f / static_cast<float>(halfW);
   baseCb.invWorkH = 1.0f / static_cast<float>(halfH);
   const bool isExtreme = (params.settings.quality_preset == 5u);
   const bool resetHistory = params.reset || !relightHistValid_ || isSubPass;
   baseCb.flags = (params.hasDepth && depth != nullptr ? 4u : 0u)
      | (params.hasMotion && motion != nullptr ? 8u : 0u)
      | (resetHistory ? 16u : 0u)
      | (params.hasWorldCamera ? 64u : 0u)
      | (isExtreme ? 128u : 0u)
      | (isSubPass ? 512u : 0u)
      | (isFinalPass ? 1024u : 0u);
   baseCb.transferMode = std::min(params.settings.transfer_mode, 2u);
   // Pass 0 uses frame-jittered blue noise converged by temporal accumulation;
   // stacked sub-passes use deterministic per-pass stratified noise -> ZERO flicker!
   baseCb.frameIndex = isSubPass ? (passIndex * 13u + 7u) : params.frameIndex;
   baseCb.hdrK = compute_hdr_k(params.settings.hdr_expansion);
   baseCb.transferStrength = std::clamp(params.settings.transfer_strength, 0.0f, 1.5f);
   baseCb.colourStrength = std::clamp(params.settings.colour_strength, 0.0f, 1.5f);
   baseCb.maxRatio = std::clamp(params.settings.max_ratio, 1.0f, 4.0f);
   baseCb.sharpness = std::clamp(params.settings.sharpness, 0.0f, 1.0f);
   baseCb.intensity = std::clamp(params.settings.intensity, 0.0f, 2.0f);
   baseCb.localStructure = std::clamp(params.settings.local_structure, 0.0f, 2.5f);
   baseCb.localTone = std::clamp(params.settings.local_tone, 0.0f, 2.5f);
   baseCb.workingScale = 0.5f;
   baseCb.style = (params.settings.style == 3u) ? 1u : std::min(params.settings.style, 2u);
   baseCb.projX = projX;
   baseCb.projY = projY;
   baseCb.nearPlane = params.nearPlane > 0.001f ? params.nearPlane : 0.1f;
   if (params.hasWorldCamera) {
      std::memcpy(baseCb.invVP0, params.invViewProj + 0,  sizeof(baseCb.invVP0));
      std::memcpy(baseCb.invVP1, params.invViewProj + 4,  sizeof(baseCb.invVP1));
      std::memcpy(baseCb.invVP2, params.invViewProj + 8,  sizeof(baseCb.invVP2));
      std::memcpy(baseCb.invVP3, params.invViewProj + 12, sizeof(baseCb.invVP3));
      baseCb.camPosAndValid[0] = params.cameraPos[0];
      baseCb.camPosAndValid[1] = params.cameraPos[1];
      baseCb.camPosAndValid[2] = params.cameraPos[2];
      baseCb.camPosAndValid[3] = 1.0f;
      const float ul = std::sqrt(params.worldUpView[0] * params.worldUpView[0]
         + params.worldUpView[1] * params.worldUpView[1]
         + params.worldUpView[2] * params.worldUpView[2]);
      if (ul > 1e-4f) {
         baseCb.worldUpAndPad[0] = params.worldUpView[0] / ul;
         baseCb.worldUpAndPad[1] = params.worldUpView[1] / ul;
         baseCb.worldUpAndPad[2] = params.worldUpView[2] / ul;
      } else {
         baseCb.worldUpAndPad[0] = 0.0f; baseCb.worldUpAndPad[1] = 1.0f; baseCb.worldUpAndPad[2] = 0.0f;
      }
   } else {
      baseCb.camPosAndValid[3] = 0.0f;
      baseCb.worldUpAndPad[0] = 0.0f; baseCb.worldUpAndPad[1] = 1.0f; baseCb.worldUpAndPad[2] = 0.0f;
   }

   const UINT cbBase = passIndex * 16u;
   auto write_cb = [&](UINT cbIdx, UINT srcW, UINT srcH, UINT dstW, UINT dstH, UINT extraFlags = 0u) -> D3D12_GPU_VIRTUAL_ADDRESS {
      NeuralConstants c = baseCb;
      c.flags |= extraFlags;
      c.srcWidth = srcW;
      c.srcHeight = srcH;
      c.dstWidth = dstW;
      c.dstHeight = dstH;
      const UINT absIdx = cbBase + cbIdx;
      std::memcpy(cbMapped_[slot] + static_cast<std::size_t>(absIdx) * 256u, &c, sizeof(c));
      return cbUpload_[slot]->GetGPUVirtualAddress() + static_cast<UINT64>(absIdx) * 256u;
   };

   const UINT baseIdx = slot * kFrameDescStride + passIndex * kSinglePassDescStride;
   auto cpu_at = [&](UINT offset) {
      D3D12_CPU_DESCRIPTOR_HANDLE h = descHeap_->GetCPUDescriptorHandleForHeapStart();
      h.ptr += static_cast<SIZE_T>(baseIdx + offset) * descSize_;
      return h;
   };
   auto gpu_at = [&](UINT offset) {
      D3D12_GPU_DESCRIPTOR_HANDLE h = descHeap_->GetGPUDescriptorHandleForHeapStart();
      h.ptr += static_cast<UINT64>(baseIdx + offset) * descSize_;
      return h;
   };
   auto bind_tex_srv = [&](UINT offset, ID3D12Resource *res, DXGI_FORMAT fmt) {
      D3D12_SHADER_RESOURCE_VIEW_DESC d{};
      d.Format = fmt;
      d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      d.Texture2D.MipLevels = 1;
      device_->CreateShaderResourceView(res, &d, cpu_at(offset));
   };
   auto bind_buf_srv = [&](UINT offset, ID3D12Resource *res) {
      D3D12_SHADER_RESOURCE_VIEW_DESC d{};
      d.Format = DXGI_FORMAT_UNKNOWN;
      d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
      d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      d.Buffer.NumElements = 1;
      d.Buffer.StructureByteStride = kLightStateStructBytes;
      device_->CreateShaderResourceView(res, &d, cpu_at(offset));
   };
   auto bind_tex_uav = [&](UINT offset, ID3D12Resource *res, DXGI_FORMAT fmt) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
      d.Format = fmt;
      d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      device_->CreateUnorderedAccessView(res, nullptr, &d, cpu_at(offset));
   };
   auto bind_buf_uav = [&](UINT offset, ID3D12Resource *res) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
      d.Format = DXGI_FORMAT_UNKNOWN;
      d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      d.Buffer.NumElements = 1;
      d.Buffer.StructureByteStride = kLightStateStructBytes;
      device_->CreateUnorderedAccessView(res, nullptr, &d, cpu_at(offset));
   };

   const DXGI_FORMAT hdrFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
   ID3D12Resource *safeDepth = depth != nullptr ? depth : relightHalfDepth_.Get();
   ID3D12Resource *safeMotion = motion != nullptr ? motion : relightSpec_.Get();
   const DXGI_FORMAT safeMotionFmt = motion != nullptr ? DXGI_FORMAT_R16G16_FLOAT : hdrFmt;

   ID3D12DescriptorHeap *heaps[] = {descHeap_.Get()};
   list->SetDescriptorHeaps(1, heaps);
   list->SetComputeRootSignature(rootSig_.Get());

   // =========================================================================
   // PASS 0: EstimateSceneLighting (runs ONCE on pass 0 -> smooth, flicker-free!)
   // =========================================================================
   if (!isSubPass) {
      {
         D3D12_RESOURCE_BARRIER b[2]{};
         UINT nb = 0;
         push_transition(b, nb, lightStateBuf_[readLight].Get(), lightStateBufState_[readLight],
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         push_transition(b, nb, lightStateBuf_[writeLight].Get(), lightStateBufState_[writeLight],
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         if (nb > 0) list->ResourceBarrier(nb, b);
      }
      {
         const UINT o = 0 * kPassDescStride;
         bind_tex_srv(o + 0, colour, colourFormat);
         bind_tex_srv(o + 1, safeDepth, DXGI_FORMAT_R32_FLOAT);
         bind_tex_srv(o + 2, safeMotion, safeMotionFmt);
         bind_tex_srv(o + 3, relightHistBounce_[readHist].Get(), hdrFmt);
         bind_tex_srv(o + 4, relightHistSpec_[readHist].Get(), hdrFmt);
         bind_tex_srv(o + 5, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
         bind_tex_srv(o + 6, relightHistBounce_[readHist].Get(), hdrFmt);
         bind_tex_srv(o + 7, relightHistSpec_[readHist].Get(), hdrFmt);
         bind_buf_srv(o + 8, lightStateBuf_[readLight].Get());

         bind_tex_uav(o + 9,  relightBounce_.Get(), hdrFmt);
         bind_tex_uav(o + 10, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
         bind_tex_uav(o + 11, relightBounce_.Get(), hdrFmt);
         bind_tex_uav(o + 12, relightSpec_.Get(), hdrFmt);
         bind_tex_uav(o + 13, bloomExtract_.Get(), hdrFmt);
         bind_buf_uav(o + 14, lightStateBuf_[writeLight].Get());

         list->SetPipelineState(psoEstimateLight_.Get());
         list->SetComputeRootDescriptorTable(0, gpu_at(o));
         list->SetComputeRootDescriptorTable(1, gpu_at(o + kSrvCount));
         list->SetComputeRootConstantBufferView(2, write_cb(0, params.width, params.height, 8, 8));
         list->Dispatch(1, 1, 1);
      }
   }

   // =========================================================================
   // PASSES 0b..0d: BuildScenePyramid (Zero-VRAM reuse of bloomDown_[0..2] for
   //                1/4, 1/8, 1/16 pre-filtered Radiance + Linear View-Dist!)
   // =========================================================================
   {
      auto run_pyr = [&](UINT passSlot, ID3D12Resource *srcTex, DXGI_FORMAT srcFmt,
         D3D12_RESOURCE_STATES *srcStatePtr, UINT srcW, UINT srcH,
         ID3D12Resource *dstTex, D3D12_RESOURCE_STATES &dstState, UINT dstW, UINT dstH,
         bool isDownsample) {
         D3D12_RESOURCE_BARRIER b[2]{};
         UINT nb = 0;
         if (srcStatePtr != nullptr) {
            push_transition(b, nb, srcTex, *srcStatePtr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         }
         push_transition(b, nb, dstTex, dstState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         if (nb > 0) list->ResourceBarrier(nb, b);

         const UINT o = passSlot * kPassDescStride;
         bind_tex_srv(o + 0, colour, colourFormat);
         bind_tex_srv(o + 1, safeDepth, DXGI_FORMAT_R32_FLOAT);
         bind_tex_srv(o + 2, safeMotion, safeMotionFmt);
         bind_tex_srv(o + 3, srcTex, srcFmt);
         bind_tex_srv(o + 4, srcTex, srcFmt);
         bind_tex_srv(o + 5, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
         bind_tex_srv(o + 6, srcTex, srcFmt);
         bind_tex_srv(o + 7, srcTex, srcFmt);
         bind_buf_srv(o + 8, lightStateBuf_[writeLight].Get());

         bind_tex_uav(o + 9,  dstTex, hdrFmt);
         bind_tex_uav(o + 10, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
         bind_tex_uav(o + 11, dstTex, hdrFmt);
         bind_tex_uav(o + 12, dstTex, hdrFmt);
         bind_tex_uav(o + 13, dstTex, hdrFmt);
         bind_buf_uav(o + 14, lightStateBuf_[readLight].Get());

         list->SetPipelineState(psoBuildPyramid_.Get());
         list->SetComputeRootDescriptorTable(0, gpu_at(o));
         list->SetComputeRootDescriptorTable(1, gpu_at(o + kSrvCount));
         list->SetComputeRootConstantBufferView(2,
            write_cb(passSlot, srcW, srcH, dstW, dstH, isDownsample ? 256u : 0u));
         list->Dispatch((dstW + 7u) / 8u, (dstH + 7u) / 8u, 1u);
      };

      run_pyr(9,  colour, colourFormat, nullptr, params.width, params.height,
              bloomDown_[0].Get(), bloomDownState_[0], bloomW_[0], bloomH_[0], false);
      run_pyr(10, bloomDown_[0].Get(), hdrFmt, &bloomDownState_[0], bloomW_[0], bloomH_[0],
              bloomDown_[1].Get(), bloomDownState_[1], bloomW_[1], bloomH_[1], true);
      run_pyr(11, bloomDown_[1].Get(), hdrFmt, &bloomDownState_[1], bloomW_[1], bloomH_[1],
              bloomDown_[2].Get(), bloomDownState_[2], bloomW_[2], bloomH_[2], true);
   }

   // =========================================================================
   // PASS 1: PrismNeuralLightField (Hierarchical Macro+Micro GI + True Relight)
   // =========================================================================
   {
      D3D12_RESOURCE_BARRIER b[7]{};
      UINT nb = 0;
      push_transition(b, nb, lightStateBuf_[writeLight].Get(), lightStateBufState_[writeLight],
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, bloomDown_[0].Get(), bloomDownState_[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, bloomDown_[1].Get(), bloomDownState_[1], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, bloomDown_[2].Get(), bloomDownState_[2], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, relightBounce_.Get(), relightBounceState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      push_transition(b, nb, relightSpec_.Get(), relightSpecState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      push_transition(b, nb, relightHalfDepth_.Get(), relightHalfDepthState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      if (nb > 0) list->ResourceBarrier(nb, b);
   }
   {
      const UINT o = 1 * kPassDescStride;
      bind_tex_srv(o + 0, colour, colourFormat);
      bind_tex_srv(o + 1, safeDepth, DXGI_FORMAT_R32_FLOAT);
      bind_tex_srv(o + 2, safeMotion, safeMotionFmt);
      bind_tex_srv(o + 3, bloomDown_[0].Get(), hdrFmt);
      bind_tex_srv(o + 4, bloomDown_[1].Get(), hdrFmt);
      bind_tex_srv(o + 5, safeDepth, DXGI_FORMAT_R32_FLOAT);
      bind_tex_srv(o + 6, bloomDown_[2].Get(), hdrFmt);
      bind_tex_srv(o + 7, relightHistSpec_[readHist].Get(), hdrFmt);
      bind_buf_srv(o + 8, lightStateBuf_[writeLight].Get());

      bind_tex_uav(o + 9,  relightBounce_.Get(), hdrFmt);
      bind_tex_uav(o + 10, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
      bind_tex_uav(o + 11, relightBounce_.Get(), hdrFmt);
      bind_tex_uav(o + 12, relightSpec_.Get(), hdrFmt);
      bind_tex_uav(o + 13, bloomExtract_.Get(), hdrFmt);
      bind_buf_uav(o + 14, lightStateBuf_[readLight].Get());

      list->SetPipelineState(psoLightField_.Get());
      list->SetComputeRootDescriptorTable(0, gpu_at(o));
      list->SetComputeRootDescriptorTable(1, gpu_at(o + kSrvCount));
      list->SetComputeRootConstantBufferView(2, write_cb(1, params.width, params.height, halfW, halfH));
      list->Dispatch((halfW + 7u) / 8u, (halfH + 7u) / 8u, 1u);
   }

   // =========================================================================
   // PASS 2: PrismNeuralTemporal (Half-Res Variance-Clamped Denoise + Bright Pass)
   // =========================================================================
   {
      D3D12_RESOURCE_BARRIER b[8]{};
      UINT nb = 0;
      push_transition(b, nb, relightBounce_.Get(), relightBounceState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, relightSpec_.Get(), relightSpecState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, relightHalfDepth_.Get(), relightHalfDepthState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, relightHistBounce_[readHist].Get(), relightHistBounceState_[readHist],
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, relightHistSpec_[readHist].Get(), relightHistSpecState_[readHist],
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, relightHistBounce_[writeHist].Get(), relightHistBounceState_[writeHist],
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      push_transition(b, nb, relightHistSpec_[writeHist].Get(), relightHistSpecState_[writeHist],
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      push_transition(b, nb, bloomExtract_.Get(), bloomExtractState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      if (nb > 0) list->ResourceBarrier(nb, b);
   }
   {
      const UINT o = 2 * kPassDescStride;
      bind_tex_srv(o + 0, colour, colourFormat);
      bind_tex_srv(o + 1, safeDepth, DXGI_FORMAT_R32_FLOAT);
      bind_tex_srv(o + 2, safeMotion, safeMotionFmt);
      bind_tex_srv(o + 3, relightBounce_.Get(), hdrFmt);
      bind_tex_srv(o + 4, relightSpec_.Get(), hdrFmt);
      bind_tex_srv(o + 5, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
      bind_tex_srv(o + 6, relightHistBounce_[readHist].Get(), hdrFmt);
      bind_tex_srv(o + 7, relightHistSpec_[readHist].Get(), hdrFmt);
      bind_buf_srv(o + 8, lightStateBuf_[writeLight].Get());

      bind_tex_uav(o + 9,  relightHistBounce_[writeHist].Get(), hdrFmt);
      bind_tex_uav(o + 10, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
      bind_tex_uav(o + 11, relightHistBounce_[writeHist].Get(), hdrFmt);
      bind_tex_uav(o + 12, relightHistSpec_[writeHist].Get(), hdrFmt);
      bind_tex_uav(o + 13, bloomExtract_.Get(), hdrFmt);
      bind_buf_uav(o + 14, lightStateBuf_[readLight].Get());

      list->SetPipelineState(psoTemporal_.Get());
      list->SetComputeRootDescriptorTable(0, gpu_at(o));
      list->SetComputeRootDescriptorTable(1, gpu_at(o + kSrvCount));
      list->SetComputeRootConstantBufferView(2, write_cb(2, halfW, halfH, halfW, halfH));
      list->Dispatch((halfW + 7u) / 8u, (halfH + 7u) / 8u, 1u);
   }

   // =========================================================================
   // PASSES 3..7: Bloom Pyramid (runs ONCE on the final pass — zero stacked blowout!)
   // =========================================================================
   if (isFinalPass) {
      auto run_bloom_down = [&](UINT passSlot, ID3D12Resource *src, D3D12_RESOURCE_STATES &srcState,
         UINT srcW, UINT srcH, ID3D12Resource *dst, D3D12_RESOURCE_STATES &dstState, UINT dstW, UINT dstH) {
         D3D12_RESOURCE_BARRIER b[2]{};
         UINT nb = 0;
         push_transition(b, nb, src, srcState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         push_transition(b, nb, dst, dstState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         if (nb > 0) list->ResourceBarrier(nb, b);

         const UINT o = passSlot * kPassDescStride;
         bind_tex_srv(o + 0, src, hdrFmt);
         bind_tex_srv(o + 1, safeDepth, DXGI_FORMAT_R32_FLOAT);
         bind_tex_srv(o + 2, safeMotion, safeMotionFmt);
         bind_tex_srv(o + 3, src, hdrFmt);
         bind_tex_srv(o + 4, src, hdrFmt);
         bind_tex_srv(o + 5, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
         bind_tex_srv(o + 6, src, hdrFmt);
         bind_tex_srv(o + 7, src, hdrFmt);
         bind_buf_srv(o + 8, lightStateBuf_[writeLight].Get());

         bind_tex_uav(o + 9,  dst, hdrFmt);
         bind_tex_uav(o + 10, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
         bind_tex_uav(o + 11, dst, hdrFmt);
         bind_tex_uav(o + 12, dst, hdrFmt);
         bind_tex_uav(o + 13, dst, hdrFmt);
         bind_buf_uav(o + 14, lightStateBuf_[readLight].Get());

         list->SetPipelineState(psoBloomDown_.Get());
         list->SetComputeRootDescriptorTable(0, gpu_at(o));
         list->SetComputeRootDescriptorTable(1, gpu_at(o + kSrvCount));
         list->SetComputeRootConstantBufferView(2, write_cb(passSlot, srcW, srcH, dstW, dstH));
         list->Dispatch((dstW + 7u) / 8u, (dstH + 7u) / 8u, 1u);
      };

      run_bloom_down(3, bloomExtract_.Get(), bloomExtractState_, halfW, halfH,
         bloomDown_[0].Get(), bloomDownState_[0], bloomW_[0], bloomH_[0]);
      run_bloom_down(4, bloomDown_[0].Get(), bloomDownState_[0], bloomW_[0], bloomH_[0],
         bloomDown_[1].Get(), bloomDownState_[1], bloomW_[1], bloomH_[1]);
      run_bloom_down(5, bloomDown_[1].Get(), bloomDownState_[1], bloomW_[1], bloomH_[1],
         bloomDown_[2].Get(), bloomDownState_[2], bloomW_[2], bloomH_[2]);

      auto run_bloom_up = [&](UINT passSlot, ID3D12Resource *baseMip, D3D12_RESOURCE_STATES &baseState,
         ID3D12Resource *smallMip, D3D12_RESOURCE_STATES &smallState, UINT srcW, UINT srcH,
         ID3D12Resource *dst, D3D12_RESOURCE_STATES &dstState, UINT dstW, UINT dstH) {
         D3D12_RESOURCE_BARRIER b[3]{};
         UINT nb = 0;
         push_transition(b, nb, baseMip, baseState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         push_transition(b, nb, smallMip, smallState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         push_transition(b, nb, dst, dstState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         if (nb > 0) list->ResourceBarrier(nb, b);

         const UINT o = passSlot * kPassDescStride;
         bind_tex_srv(o + 0, baseMip, hdrFmt);
         bind_tex_srv(o + 1, safeDepth, DXGI_FORMAT_R32_FLOAT);
         bind_tex_srv(o + 2, safeMotion, safeMotionFmt);
         bind_tex_srv(o + 3, baseMip, hdrFmt);
         bind_tex_srv(o + 4, smallMip, hdrFmt);
         bind_tex_srv(o + 5, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
         bind_tex_srv(o + 6, smallMip, hdrFmt);
         bind_tex_srv(o + 7, smallMip, hdrFmt);
         bind_buf_srv(o + 8, lightStateBuf_[writeLight].Get());

         bind_tex_uav(o + 9,  dst, hdrFmt);
         bind_tex_uav(o + 10, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
         bind_tex_uav(o + 11, dst, hdrFmt);
         bind_tex_uav(o + 12, dst, hdrFmt);
         bind_tex_uav(o + 13, dst, hdrFmt);
         bind_buf_uav(o + 14, lightStateBuf_[readLight].Get());

         list->SetPipelineState(psoBloomUp_.Get());
         list->SetComputeRootDescriptorTable(0, gpu_at(o));
         list->SetComputeRootDescriptorTable(1, gpu_at(o + kSrvCount));
         list->SetComputeRootConstantBufferView(2, write_cb(passSlot, srcW, srcH, dstW, dstH));
         list->Dispatch((dstW + 7u) / 8u, (dstH + 7u) / 8u, 1u);
      };

      run_bloom_up(6, bloomDown_[1].Get(), bloomDownState_[1], bloomDown_[2].Get(), bloomDownState_[2],
         bloomW_[2], bloomH_[2], bloomUp_[0].Get(), bloomUpState_[0], bloomW_[1], bloomH_[1]);
      run_bloom_up(7, bloomDown_[0].Get(), bloomDownState_[0], bloomUp_[0].Get(), bloomUpState_[0],
         bloomW_[1], bloomH_[1], bloomUp_[1].Get(), bloomUpState_[1], bloomW_[0], bloomH_[0]);
   }

   // =========================================================================
   // PASS 8: PrismNeuralComposite (Full-Res Depth-Bilateral PBR + AgX + RCAS)
   // =========================================================================
   {
      D3D12_RESOURCE_BARRIER b[3]{};
      UINT nb = 0;
      push_transition(b, nb, relightHistBounce_[writeHist].Get(), relightHistBounceState_[writeHist],
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, relightHistSpec_[writeHist].Get(), relightHistSpecState_[writeHist],
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      push_transition(b, nb, bloomUp_[1].Get(), bloomUpState_[1],
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      if (nb > 0) list->ResourceBarrier(nb, b);
   }
   {
      const UINT o = 8 * kPassDescStride;
      bind_tex_srv(o + 0, colour, colourFormat);
      bind_tex_srv(o + 1, safeDepth, DXGI_FORMAT_R32_FLOAT);
      bind_tex_srv(o + 2, safeMotion, safeMotionFmt);
      bind_tex_srv(o + 3, relightHistBounce_[writeHist].Get(), hdrFmt);
      bind_tex_srv(o + 4, relightHistSpec_[writeHist].Get(), hdrFmt);
      bind_tex_srv(o + 5, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
      bind_tex_srv(o + 6, bloomUp_[1].Get(), hdrFmt);
      bind_tex_srv(o + 7, relightHistSpec_[writeHist].Get(), hdrFmt);
      bind_buf_srv(o + 8, lightStateBuf_[writeLight].Get());

      bind_tex_uav(o + 9,  output, colourFormat);
      bind_tex_uav(o + 10, relightHalfDepth_.Get(), DXGI_FORMAT_R32_FLOAT);
      bind_tex_uav(o + 11, relightBounce_.Get(), hdrFmt);
      bind_tex_uav(o + 12, relightSpec_.Get(), hdrFmt);
      bind_tex_uav(o + 13, bloomExtract_.Get(), hdrFmt);
      bind_buf_uav(o + 14, lightStateBuf_[readLight].Get());

      list->SetPipelineState(psoNeuralComposite_.Get());
      list->SetComputeRootDescriptorTable(0, gpu_at(o));
      list->SetComputeRootDescriptorTable(1, gpu_at(o + kSrvCount));
      list->SetComputeRootConstantBufferView(2, write_cb(8, halfW, halfH, params.width, params.height));
      list->Dispatch((params.width + 7u) / 8u, (params.height + 7u) / 8u, 1u);
   }

   relightHistValid_ = true;
   activeBackend_ = "prism-neural-pbr";
   lastUsedDlss5_ = false;
   return true;
}

bool NeuralRenderer::render(ID3D12GraphicsCommandList *list, ID3D12Resource *colour,
   DXGI_FORMAT colourFormat, ID3D12Resource *depth, ID3D12Resource *motion,
   ID3D12Resource *output, const NeuralFrameParams &params)
{
   if (!computeReady_ || list == nullptr || colour == nullptr || output == nullptr
       || params.width < 64u || params.height < 64u) {
      return false;
   }

   const std::uint32_t backend = params.settings.backend_mode;
   const bool tryDlss5 = (backend == 0u || backend == 1u) && ngxReady_ && !ngxCreateFailedPermanent_;

   if (tryDlss5) {
      float effScale = 0.65f;
      bool foveated = false;
      resolve_neural_profile(params.settings, effScale, foveated);
      const float dimScale = foveated ? std::max(0.35f, effScale * 0.88f) : effScale;
      const UINT workW = align_even(static_cast<UINT>(std::lround(params.width * dimScale)), 256u);
      const UINT workH = align_even(static_cast<UINT>(std::lround(params.height * dimScale)), 144u);
      if (render_dlss5_ngx(list, colour, colourFormat, depth, motion, output, params,
             std::min(workW, params.width), std::min(workH, params.height), foveated, effScale)) {
         return true;
      }
      if (backend == 1u) {
         lastUsedDlss5_ = false;
         return false;
      }
   }

   // Built-in AAA PrismNeural PBR (always available on every D3D12 GPU!)
   // Leaner lighting-field scales keep GPU time ultra-low on mid/low GPUs while native 1080p
   // textures, concrete micro-aggregate, SSS & bilateral edges stay 100% full resolution.
   float lightScale = 0.46f;
   switch (params.settings.quality_preset) {
      case 0u: lightScale = 0.38f; break; // Turbo (max FPS on iGPU / low-end GPU)
      case 1u: lightScale = 0.46f; break; // Balanced
      case 2u: lightScale = 0.52f; break; // Quality
      case 3u: lightScale = 0.58f; break; // Ultra
      case 5u: lightScale = 0.72f; break; // Extreme (high-res cinema overhaul)
      default: lightScale = std::clamp(params.settings.working_scale * 0.58f, 0.35f, 0.72f); break;
   }
   const UINT halfW = align_even(static_cast<UINT>(std::lround(params.width * lightScale)), 160u);
   const UINT halfH = align_even(static_cast<UINT>(std::lround(params.height * lightScale)), 90u);
   const UINT totalPasses = std::clamp(params.settings.passes, 1u, kMaxNeuralPasses);
   const UINT slot = frameSlot_;
   frameSlot_ = (frameSlot_ + 1u) % kUploadFrames;

   if (totalPasses == 1u) {
      return render_prism_neural_pbr(list, colour, colourFormat, depth, motion, output, params,
         halfW, halfH, 0u, 1u, slot);
   }

   // Stacked multi-pass mode (2..10 passes): lazily allocate one full-res ping-pong buffer
   // and alternate output <-> relightPingPong_ so the final pass always lands directly on `output`
   // in UNORDERED_ACCESS state with zero extra copies.
   if (!relightPingPong_ || relightPingPongW_ != params.width || relightPingPongH_ != params.height
       || relightPingPongFmt_ != colourFormat) {
      relightPingPong_.Reset();
      relightPingPongState_ = D3D12_RESOURCE_STATE_COMMON;
      if (!create_tex2d(device_, params.width, params.height, colourFormat,
             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, relightPingPong_)) {
         return render_prism_neural_pbr(list, colour, colourFormat, depth, motion, output, params,
            halfW, halfH, 0u, 1u, slot);
      }
      relightPingPongW_ = params.width;
      relightPingPongH_ = params.height;
      relightPingPongFmt_ = colourFormat;
   }

   D3D12_RESOURCE_STATES outputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
   ID3D12Resource *prevDst = nullptr;
   for (UINT p = 0u; p < totalPasses; ++p) {
      const bool writeToOutput = (((totalPasses - 1u - p) & 1u) == 0u);
      ID3D12Resource *curSrc = (p == 0u) ? colour : prevDst;
      ID3D12Resource *curDst = writeToOutput ? output : relightPingPong_.Get();

      D3D12_RESOURCE_BARRIER b[2]{};
      UINT nb = 0;
      if (p > 0u) {
         if (curSrc == output) {
            push_transition(b, nb, output, outputState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         } else {
            push_transition(b, nb, relightPingPong_.Get(), relightPingPongState_,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         }
      }
      if (writeToOutput) {
         push_transition(b, nb, output, outputState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      } else {
         push_transition(b, nb, relightPingPong_.Get(), relightPingPongState_,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      if (nb > 0u) list->ResourceBarrier(nb, b);

      if (!render_prism_neural_pbr(list, curSrc, colourFormat, depth, motion, curDst, params,
             halfW, halfH, p, totalPasses, slot)) {
         // Ensure `output` returns in UNORDERED_ACCESS on early error.
         D3D12_RESOURCE_BARRIER fix[1]{};
         UINT nfix = 0;
         push_transition(fix, nfix, output, outputState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         if (nfix > 0u) list->ResourceBarrier(nfix, fix);
         return false;
      }
      prevDst = curDst;
   }
   return true;
}

}  // namespace prismshade::windows
