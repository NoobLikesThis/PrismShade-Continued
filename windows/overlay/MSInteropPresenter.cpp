#include "MSInteropPresenter.h"
#include "MSNeuralRendering.h"
#include "MSRayTracing.h"

#include <d3dcompiler.h>

#include <cstdio>
#include <cstring>

namespace prismshade::windows {

namespace {

const char *kCompositeSource = R"(
Texture2D<float4> scene : register(t0);
Texture2D<float4> ui : register(t1);
Texture2D<float2> motion : register(t2);
Texture2D<float> depthTex : register(t3);
SamplerState linearSampler : register(s0);
cbuffer Flags : register(b0) {
   // x = mode (>0.75 MV debug, >0.25 linear downsample+composite, <-0.5 pure linear downsample, else 1:1 load),
   // y = camera reset, z = valid depth, w = +flow amplify when UI has content, -flow amplify when UI is empty.
   float4 flags;
};
struct VOut {
   float4 pos : SV_Position;
   float2 uv : TEXCOORD0;
};
VOut vs(uint id : SV_VertexID) {
   VOut o;
   float2 uv = float2((id << 1) & 2, id & 2);
   o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
   o.uv = uv;
   return o;
}
float4 ps(VOut input) : SV_Target {
   if (flags.x < -0.5f) {
      // Pure linear downsample (used for 1.5x Supersampling -> native output).
      return float4(scene.SampleLevel(linearSampler, input.uv, 0).rgb, 1.0f);
   }
   int2 pixel = int2(input.pos.xy);
   float3 colour = (flags.x > 0.25f && flags.x < 0.75f)
      ? scene.SampleLevel(linearSampler, input.uv, 0).rgb
      : scene.Load(int3(pixel, 0)).rgb;
   float3 finalColour = colour;
   if (flags.x > 0.75f) {
      // PRISMSHADE_MV_DEBUG visualization:
      // - Stationary (mv == 0): clean dark blue depth tint (no green wash).
      // - Motion: +X = Red, -X = Cyan, +Y = Green, -Y = Yellow (amplified).
      // - Reset: Magenta tint.
      float2 mv = motion.Load(int3(pixel, 0));
      if (!(mv.x == mv.x) || !(mv.y == mv.y) || abs(mv.x) > 16.0f || abs(mv.y) > 16.0f) {
         mv = float2(0.0f, 0.0f);
      }
      float depth = depthTex.Load(int3(pixel, 0));
      if (!(depth == depth) || abs(depth) > 1000.0f) depth = 0.0f;
      float2 scaled = clamp(mv * abs(flags.w), -1.0f, 1.0f);
      float3 flowColor = float3(0.0f, 0.0f, 0.0f);
      flowColor += max(scaled.x, 0.0f) * float3(1.0f, 0.15f, 0.15f);
      flowColor += max(-scaled.x, 0.0f) * float3(0.1f, 0.85f, 1.0f);
      flowColor += max(scaled.y, 0.0f) * float3(0.15f, 1.0f, 0.15f);
      flowColor += max(-scaled.y, 0.0f) * float3(1.0f, 0.9f, 0.1f);
      float depthTint = flags.z > 0.5f ? lerp(0.05f, 0.45f, saturate(depth * 4.0f)) : 0.0f;
      float3 vis = saturate(float3(0.0f, 0.0f, depthTint) + flowColor);
      if (flags.y > 0.5f) vis = float3(1.0f, 0.0f, 1.0f);
      finalColour = lerp(colour * 0.25f, vis, 0.82f);
   }
   // Skip reading the 8.3 MB UI surface completely when no menu/HUD vertices were drawn.
   if (flags.w < 0.0f) {
      return float4(finalColour, 1.0f);
   }
   // The UI target is premultiplied by ImGui's source-alpha blend into a
   // transparent cleared texture, so the standard over operator applies. The
   // menu stays visible in MV debug mode too.
   float4 overlay = ui.Load(int3(pixel, 0));
   return float4(overlay.rgb + finalColour * (1.0f - saturate(overlay.a)), 1.0f);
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

}  // namespace

InteropPresenter::InteropPresenter() = default;

InteropPresenter::~InteropPresenter()
{
   shutdown();
}

bool InteropPresenter::fail(const std::string &message)
{
   error_ = message;
   return false;
}

bool InteropPresenter::wait_cpu(ID3D12Fence *fence, std::uint64_t value)
{
   if (fence == nullptr || value == 0) return true;
   if (fence->GetCompletedValue() >= value) return true;
   if (event_ == nullptr) return false;
   if (FAILED(fence->SetEventOnCompletion(value, event_))) return false;
   return WaitForSingleObjectEx(event_, 5000, FALSE) == WAIT_OBJECT_0;
}

bool InteropPresenter::initialize(ID3D11Device *device, ID3D11DeviceContext *context,
   HWND window, UINT width, UINT height, std::string *error, FrameGenMode mode,
   const std::filesystem::path &pluginDirectory)
{
   if (active_) return true;
   error_.clear();
   fallbackReason_.clear();
   requestedMode_ = mode;
   if (error != nullptr) error->clear();
   auto report = [&]() {
      if (error != nullptr) *error = error_;
      return false;
   };
   if (device == nullptr || context == nullptr || window == nullptr) {
      fail("missing device, context or window");
      return report();
   }
   if (width == 0 || height == 0 || width > 16384 || height > 16384) {
      fail("invalid size");
      return report();
   }
   device_ = device;
   context_ = context;
   window_ = window;
   width_ = width;
   height_ = height;

   if (FAILED(device->QueryInterface(IID_PPV_ARGS(device1_.GetAddressOf())))
       || FAILED(device->QueryInterface(IID_PPV_ARGS(device5_.GetAddressOf())))
       || FAILED(context->QueryInterface(IID_PPV_ARGS(context4_.GetAddressOf())))) {
      fail("D3D11.3/1.4 shared fences unavailable on this device");
      shutdown();
      return report();
   }

   Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
   if (FAILED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf())))) {
      fail("IDXGIDevice unavailable");
      shutdown();
      return report();
   }
   Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
   if (FAILED(dxgiDevice->GetAdapter(adapter.GetAddressOf()))) {
      fail("adapter unavailable");
      shutdown();
      return report();
   }

   auto try_backend = [&](std::unique_ptr<IFrameGenBackend> candidate, std::string *why) -> bool {
      if (!candidate) return false;
      std::string initReason;
      if (!candidate->initialize(adapter.Get(), &initReason)) {
         if (why != nullptr) *why = initReason;
         return false;
      }
      std::string devError;
      if (!candidate->create_device_and_swapchain(adapter.Get(), window_, width_, height_,
             kFormat, kBackBuffers, device12_, queue_, swap_, &devError)) {
         candidate->shutdown();
         swap_.Reset();
         queue_.Reset();
         device12_.Reset();
         if (why != nullptr) *why = devError;
         return false;
      }
      backend_ = std::move(candidate);
      return true;
   };

   if (mode == FrameGenMode::Auto) {
      std::string dlssReason;
      if (!try_backend(create_dlssg_backend(pluginDirectory), &dlssReason)) {
         std::string fsrReason;
         if (!try_backend(create_fsr31_backend(pluginDirectory), &fsrReason)) {
            fallbackReason_ = "dlss: " + dlssReason + "; fsr: " + fsrReason;
            std::string passError;
            if (!try_backend(create_passthrough_backend(), &passError)) {
               fail(passError.empty() ? "D3D12 passthrough backend creation failed" : passError);
               shutdown();
               return report();
            }
         } else {
            fallbackReason_ = "dlss unavailable (" + dlssReason + "); using fsr-3.1";
         }
      }
   } else if (mode == FrameGenMode::DlssG) {
      std::string dlssReason;
      if (!try_backend(create_dlssg_backend(pluginDirectory), &dlssReason)) {
         // Fall back to FSR 3.1 instead of 1x passthrough whenever DLSS-G is
         // unavailable (e.g. Windows HAGS disabled, RTX 20/30, non-NVIDIA GPU,
         // or driver mismatch) so users still get working frame generation.
         std::string fsrReason;
         if (!try_backend(create_fsr31_backend(pluginDirectory), &fsrReason)) {
            fallbackReason_ = "dlss: " + dlssReason + "; fsr: " + fsrReason;
            std::string passError;
            if (!try_backend(create_passthrough_backend(), &passError)) {
               fail(passError.empty() ? "D3D12 passthrough backend creation failed" : passError);
               shutdown();
               return report();
            }
         } else {
            fallbackReason_ = "dlss unavailable (" + dlssReason + "); using fsr-3.1";
         }
      }
   } else if (mode == FrameGenMode::Fsr31) {
      if (!try_backend(create_fsr31_backend(pluginDirectory), &fallbackReason_)) {
         std::string passError;
         if (!try_backend(create_passthrough_backend(), &passError)) {
            fail(passError.empty() ? "D3D12 passthrough backend creation failed" : passError);
            shutdown();
            return report();
         }
      }
   } else {
      std::string passError;
      if (!try_backend(create_passthrough_backend(), &passError)) {
         fail(passError.empty() ? "D3D12 passthrough backend creation failed" : passError);
         shutdown();
         return report();
      }
   }

   const DXGI_FORMAT ringFormats[] = {kFormat, kDepthFormat, kMotionFormat};
   for (const DXGI_FORMAT format : ringFormats) {
      D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport{};
      formatSupport.Format = format;
      if (FAILED(device12_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport,
             sizeof(formatSupport)))
          || (formatSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) == 0
          || (formatSupport.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) == 0) {
         fail("shared ring format is not supported on the D3D12 adapter");
         shutdown();
         return report();
      }
      UINT d3d11Support = 0;
      if (FAILED(device->CheckFormatSupport(format, &d3d11Support))
          || (d3d11Support & D3D11_FORMAT_SUPPORT_RENDER_TARGET) == 0) {
         fail("shared ring format is not renderable on the D3D11 device");
         shutdown();
         return report();
      }
   }

   event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   if (event_ == nullptr) {
      fail("fence event creation failed");
      shutdown();
      return report();
   }
   if (FAILED(device12_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(idleFence_.GetAddressOf())))) {
      fail("D3D12 idle fence creation failed");
      shutdown();
      return report();
   }
   if (!create_pipeline()) {
      shutdown();
      return report();
   }
   if (!create_backbuffer_views()) {
      shutdown();
      return report();
   }
   if (!create_ring()) {
      shutdown();
      return report();
   }
   raytracing_ = std::make_unique<RayTracingRenderer>();
   {
      std::string rtReason;
      if (!raytracing_->initialize(device12_.Get(), &rtReason)) {
         raytracingStatus_ = rtReason.empty() ? "unavailable" : rtReason;
         raytracing_.reset();
      } else {
         raytracingStatus_ = raytracing_->status();
      }
   }
   neural_ = std::make_unique<NeuralRenderer>();
   {
      std::vector<std::filesystem::path> neuralDirs;
      if (!pluginDirectory.empty()) {
         neuralDirs.push_back(pluginDirectory);
         if (pluginDirectory.has_parent_path()) neuralDirs.push_back(pluginDirectory.parent_path());
      }
      std::string neuralStatus;
      if (!neural_->initialize(device12_.Get(), neuralDirs, &neuralStatus)) {
         neuralStatus_ = neuralStatus.empty() ? "unavailable" : neuralStatus;
         neural_.reset();
      } else {
         neuralStatus_ = neural_->status();
      }
   }
   active_ = true;
   return true;
}

const char *InteropPresenter::backend_name() const
{
   return backend_ ? backend_->name() : "d3d12-passthrough";
}

FrameGenTelemetry InteropPresenter::frame_gen_telemetry() const
{
   if (backend_) return backend_->telemetry();
   return FrameGenTelemetry{};
}

void InteropPresenter::shutdown()
{
   if (context_ != nullptr && context4_ != nullptr) {
      (void)drain();
      context_->Flush();
   }
   currentSlot_ = -1;
   nextSlot_ = 0;
   release_ring();
   release_pipeline();
   release_swapchain();
   // Disable FG features and release swapchain/queue while the backend DLL is
   // still loaded (Fsr31Backend holds its own queue ref until its swapchain
   // context is destroyed; DlssGBackend needs proxy queue/swapchain released
   // before slShutdown + FreeLibrary).
   if (backend_) backend_->before_resize();
   swap_.Reset();
   queue_.Reset();
   if (backend_) {
      backend_->shutdown();
      backend_.reset();
   }
   idleFence_.Reset();
   idleValue_ = 0;
   backbufferFence_.fill(0);
   if (event_ != nullptr) {
      CloseHandle(event_);
      event_ = nullptr;
   }
   if (raytracing_) {
      raytracing_->shutdown();
      raytracing_.reset();
   }
   raytracingStatus_ = "unavailable";
   if (neural_) {
      neural_->shutdown();
      neural_.reset();
   }
   neuralStatus_ = "unavailable";
   device12_.Reset();
   context4_.Reset();
   device5_.Reset();
   device1_.Reset();
   device_.Reset();
   context_.Reset();
   window_ = nullptr;
   active_ = false;
}

bool InteropPresenter::create_pipeline()
{
   Microsoft::WRL::ComPtr<ID3DBlob> vertexBlob;
   Microsoft::WRL::ComPtr<ID3DBlob> pixelBlob;
   Microsoft::WRL::ComPtr<ID3DBlob> errors;
   if (FAILED(D3DCompile(kCompositeSource, std::strlen(kCompositeSource), "PrismShade interop presenter",
          nullptr, nullptr, "vs", "vs_5_0",
          D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
          vertexBlob.GetAddressOf(), errors.GetAddressOf()))
       || FAILED(D3DCompile(kCompositeSource, std::strlen(kCompositeSource), "PrismShade interop presenter",
          nullptr, nullptr, "ps", "ps_5_0",
          D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
          pixelBlob.GetAddressOf(), errors.ReleaseAndGetAddressOf()))) {
      return fail("D3D11 shader compilation for the D3D12 composite failed");
   }

   D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
   srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
   // 0..kSlots-1: slot.colour; kSlots..2*kSlots-1: dlaaOutput_; 2*kSlots..3*kSlots-1: ssOutput_.
   srvHeapDesc.NumDescriptors = static_cast<UINT>(kSlots * 12);
   srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
   srvHeapDesc.NodeMask = 0;
   if (FAILED(device12_->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(srvHeap_.GetAddressOf())))) {
      return fail("D3D12 SRV descriptor heap creation failed");
   }
   srvSize_ = device12_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

   D3D12_DESCRIPTOR_RANGE range{};
   range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
   range.NumDescriptors = 4;  // t0 scene, t1 UI, t2 motion vectors, t3 depth
   range.BaseShaderRegister = 0;
   range.RegisterSpace = 0;
   range.OffsetInDescriptorsFromTableStart = 0;
   D3D12_ROOT_PARAMETER parameters[2]{};
   parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
   parameters[0].DescriptorTable.NumDescriptorRanges = 1;
   parameters[0].DescriptorTable.pDescriptorRanges = &range;
   parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
   parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
   parameters[1].Constants.ShaderRegister = 0;
   parameters[1].Constants.RegisterSpace = 0;
   parameters[1].Constants.Num32BitValues = 4;
   parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
   D3D12_STATIC_SAMPLER_DESC linearSampler{};
   linearSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
   linearSampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   linearSampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   linearSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   linearSampler.MipLODBias = 0.0f;
   linearSampler.MaxAnisotropy = 1;
   linearSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
   linearSampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
   linearSampler.MinLOD = 0.0f;
   linearSampler.MaxLOD = D3D12_FLOAT32_MAX;
   linearSampler.ShaderRegister = 0;
   linearSampler.RegisterSpace = 0;
   linearSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

   D3D12_ROOT_SIGNATURE_DESC signatureDesc{};
   signatureDesc.NumParameters = 2;
   signatureDesc.pParameters = parameters;
   signatureDesc.NumStaticSamplers = 1;
   signatureDesc.pStaticSamplers = &linearSampler;
   signatureDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
   Microsoft::WRL::ComPtr<ID3DBlob> signature;
   Microsoft::WRL::ComPtr<ID3DBlob> signatureErrors;
   if (FAILED(D3D12SerializeRootSignature(&signatureDesc, D3D_ROOT_SIGNATURE_VERSION_1,
          signature.GetAddressOf(), signatureErrors.GetAddressOf()))
       || FAILED(device12_->CreateRootSignature(0, signature->GetBufferPointer(),
          signature->GetBufferSize(), IID_PPV_ARGS(root_.GetAddressOf())))) {
      return fail("D3D12 root signature creation failed");
   }

   D3D12_GRAPHICS_PIPELINE_STATE_DESC pipelineDesc{};
   pipelineDesc.pRootSignature = root_.Get();
   pipelineDesc.VS = {vertexBlob->GetBufferPointer(), vertexBlob->GetBufferSize()};
   pipelineDesc.PS = {pixelBlob->GetBufferPointer(), pixelBlob->GetBufferSize()};
   pipelineDesc.BlendState.AlphaToCoverageEnable = FALSE;
   pipelineDesc.BlendState.IndependentBlendEnable = FALSE;
   D3D12_RENDER_TARGET_BLEND_DESC &blend = pipelineDesc.BlendState.RenderTarget[0];
   blend.BlendEnable = FALSE;
   blend.LogicOpEnable = FALSE;
   blend.SrcBlend = D3D12_BLEND_ONE;
   blend.DestBlend = D3D12_BLEND_ZERO;
   blend.BlendOp = D3D12_BLEND_OP_ADD;
   blend.SrcBlendAlpha = D3D12_BLEND_ONE;
   blend.DestBlendAlpha = D3D12_BLEND_ZERO;
   blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
   blend.LogicOp = D3D12_LOGIC_OP_NOOP;
   blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
   pipelineDesc.SampleMask = UINT_MAX;
   pipelineDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
   pipelineDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
   pipelineDesc.RasterizerState.FrontCounterClockwise = FALSE;
   pipelineDesc.RasterizerState.DepthBias = 0;
   pipelineDesc.RasterizerState.DepthBiasClamp = 0.0f;
   pipelineDesc.RasterizerState.SlopeScaledDepthBias = 0.0f;
   pipelineDesc.RasterizerState.DepthClipEnable = TRUE;
   pipelineDesc.RasterizerState.MultisampleEnable = FALSE;
   pipelineDesc.RasterizerState.AntialiasedLineEnable = FALSE;
   pipelineDesc.RasterizerState.ForcedSampleCount = 0;
   pipelineDesc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
   pipelineDesc.DepthStencilState.DepthEnable = FALSE;
   pipelineDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
   pipelineDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
   pipelineDesc.DepthStencilState.StencilEnable = FALSE;
   pipelineDesc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
   pipelineDesc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
   pipelineDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
   pipelineDesc.NumRenderTargets = 1;
   pipelineDesc.RTVFormats[0] = kFormat;
   pipelineDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
   pipelineDesc.SampleDesc.Count = 1;
   pipelineDesc.SampleDesc.Quality = 0;
   pipelineDesc.NodeMask = 0;
   pipelineDesc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
   if (FAILED(device12_->CreateGraphicsPipelineState(&pipelineDesc,
          IID_PPV_ARGS(pipeline_.GetAddressOf())))) {
      return fail("D3D12 composite pipeline creation failed");
   }
   return true;
}

void InteropPresenter::release_pipeline()
{
   pipeline_.Reset();
   root_.Reset();
   srvHeap_.Reset();
   srvSize_ = 0;
}

bool InteropPresenter::create_backbuffer_views()
{
   D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
   rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
   rtvHeapDesc.NumDescriptors = kBackBuffers;
   rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
   rtvHeapDesc.NodeMask = 0;
   if (FAILED(device12_->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(rtvHeap_.GetAddressOf())))) {
      return fail("D3D12 RTV descriptor heap creation failed");
   }
   rtvSize_ = device12_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
   D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
   for (UINT index = 0; index < kBackBuffers; ++index) {
      if (FAILED(swap_->GetBuffer(index, IID_PPV_ARGS(backbuffers_[index].GetAddressOf())))) {
         return fail("swapchain backbuffer unavailable");
      }
      device12_->CreateRenderTargetView(backbuffers_[index].Get(), nullptr, rtv);
      rtv.ptr += rtvSize_;
   }
   return true;
}

void InteropPresenter::release_swapchain()
{
   for (auto &backbuffer : backbuffers_) backbuffer.Reset();
   rtvHeap_.Reset();
   rtvSize_ = 0;
}

bool InteropPresenter::create_ring()
{
   D3D12_HEAP_PROPERTIES heapProps{};
   heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
   heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
   heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
   heapProps.CreationNodeMask = 1;
   heapProps.VisibleNodeMask = 1;

   // dlaaOutput_ is allocated lazily on demand in ensure_dlaa_output() so sessions
   // with DLAA/upscaling off save 8.3 MB (1080p) to 33.2 MB (4K) of VRAM.
   dlaaOutput_.Reset();

   for (std::size_t index = 0; index < kSlots; ++index) {
      Slot &slot = slots_[index];
      auto create_target = [&](Microsoft::WRL::ComPtr<ID3D12Resource> &resource,
                               Microsoft::WRL::ComPtr<ID3D11Texture2D> &texture,
                               Microsoft::WRL::ComPtr<ID3D11RenderTargetView> &view,
                               DXGI_FORMAT format, UINT descriptorIndex) -> bool {
         D3D12_RESOURCE_DESC resourceDesc{};
         resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
         resourceDesc.Alignment = 0;
         resourceDesc.Width = width_;
         resourceDesc.Height = height_;
         resourceDesc.DepthOrArraySize = 1;
         resourceDesc.MipLevels = 1;
         resourceDesc.Format = format;
         resourceDesc.SampleDesc.Count = 1;
         resourceDesc.SampleDesc.Quality = 0;
         resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
         resourceDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
            | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
         if (FAILED(device12_->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_SHARED,
                &resourceDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(resource.ReleaseAndGetAddressOf())))) {
            return false;
         }
         HANDLE handle = nullptr;
         if (FAILED(device12_->CreateSharedHandle(resource.Get(), nullptr, GENERIC_ALL,
                nullptr, &handle))) return false;
         const HRESULT opened = device1_->OpenSharedResource1(handle, IID_PPV_ARGS(
            texture.ReleaseAndGetAddressOf()));
         // The NT handle has served its purpose once both devices name the
         // resource; keeping it open leaks a kernel handle per ring rebuild.
         (void)CloseHandle(handle);
         if (FAILED(opened)) return false;
         if (FAILED(device_->CreateRenderTargetView(texture.Get(), nullptr,
                view.ReleaseAndGetAddressOf()))) return false;
         D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
         srv.Format = format;
         srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
         srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
         srv.Texture2D.MostDetailedMip = 0;
         srv.Texture2D.MipLevels = 1;
         srv.Texture2D.PlaneSlice = 0;
         srv.Texture2D.ResourceMinLODClamp = 0.0f;
         D3D12_CPU_DESCRIPTOR_HANDLE srvHandle = srvHeap_->GetCPUDescriptorHandleForHeapStart();
         srvHandle.ptr += static_cast<SIZE_T>(descriptorIndex) * srvSize_;
         device12_->CreateShaderResourceView(resource.Get(), &srv, srvHandle);
         return true;
      };
      const UINT base = static_cast<UINT>(index * 4);
      if (!create_target(slot.colour, slot.colour11, slot.colourRtv, kFormat, base)
          || !create_target(slot.ui, slot.ui11, slot.uiRtv, kFormat, base + 1)
          || !create_target(slot.mv, slot.mv11, slot.mvRtv, kMotionFormat, base + 2)
          || !create_target(slot.depth, slot.depth11, slot.depthRtv, kDepthFormat, base + 3)) {
         return fail("shared ring texture creation failed");
      }

      // Mirror SRV table for the DLAA path: t0 = dlaaOutput_, t1..t3 = slot.ui/mv/depth.
      auto write_srv = [&](ID3D12Resource *res, DXGI_FORMAT fmt, UINT descriptorIndex) {
         if (res == nullptr) return;
         D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
         srv.Format = fmt;
         srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
         srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
         srv.Texture2D.MostDetailedMip = 0;
         srv.Texture2D.MipLevels = 1;
         srv.Texture2D.PlaneSlice = 0;
         srv.Texture2D.ResourceMinLODClamp = 0.0f;
         D3D12_CPU_DESCRIPTOR_HANDLE srvHandle = srvHeap_->GetCPUDescriptorHandleForHeapStart();
         srvHandle.ptr += static_cast<SIZE_T>(descriptorIndex) * srvSize_;
         device12_->CreateShaderResourceView(res, &srv, srvHandle);
      };
      const UINT dlaaBase = static_cast<UINT>((kSlots + index) * 4);
      write_srv(dlaaOutput_ ? dlaaOutput_.Get() : slot.colour.Get(), kFormat, dlaaBase);
      write_srv(slot.ui.Get(), kFormat, dlaaBase + 1);
      write_srv(slot.mv.Get(), kMotionFormat, dlaaBase + 2);
      write_srv(slot.depth.Get(), kDepthFormat, dlaaBase + 3);

      auto create_shared_fence = [&](Microsoft::WRL::ComPtr<ID3D12Fence> &fence12,
                                     Microsoft::WRL::ComPtr<ID3D11Fence> &fence11) -> bool {
         if (FAILED(device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED,
                IID_PPV_ARGS(fence12.ReleaseAndGetAddressOf())))) return false;
         HANDLE handle = nullptr;
         if (FAILED(device12_->CreateSharedHandle(fence12.Get(), nullptr, GENERIC_ALL,
                nullptr, &handle))) return false;
         const HRESULT opened = device5_->OpenSharedFence(handle, IID_PPV_ARGS(
            fence11.ReleaseAndGetAddressOf()));
         (void)CloseHandle(handle);
         return SUCCEEDED(opened);
      };
      if (!create_shared_fence(slot.d11Done, slot.d11Done11)
          || !create_shared_fence(slot.d12Done, slot.d12Done11)) {
         return fail("shared fence creation failed");
      }
      if (FAILED(device12_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
             IID_PPV_ARGS(slot.allocator.ReleaseAndGetAddressOf())))
          || FAILED(device12_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
             slot.allocator.Get(), nullptr, IID_PPV_ARGS(slot.list.ReleaseAndGetAddressOf())))
          || FAILED(device12_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
             IID_PPV_ARGS(slot.postAllocator.ReleaseAndGetAddressOf())))
          || FAILED(device12_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
             slot.postAllocator.Get(), nullptr, IID_PPV_ARGS(slot.postList.ReleaseAndGetAddressOf())))) {
         return fail("D3D12 command allocator creation failed");
      }
      const HRESULT closed = slot.list->Close();
      const HRESULT postClosed = slot.postList->Close();
      if (FAILED(closed) || FAILED(postClosed)) return fail("D3D12 command list close failed");
      slot.counter = 0;
      slot.submitted = 0;
      slot.d12DoneValue = 0;
   }
   nextSlot_ = 0;
   currentSlot_ = -1;
   return true;
}

void InteropPresenter::release_ring()
{
   if (raytracing_) raytracing_->release_size_resources();
   if (neural_) neural_->release_size_resources();
   release_standalone_dlaa_slot();
   ssOutput_.Reset();
   ssWidth_ = 0;
   ssHeight_ = 0;
   dlaaRtvHeap_.Reset();
   dlaaOutput_.Reset();
   for (Slot &slot : slots_) {
      slot.postList.Reset();
      slot.postAllocator.Reset();
      slot.list.Reset();
      slot.allocator.Reset();
      slot.d11Done11.Reset();
      slot.d11Done.Reset();
      slot.d12Done11.Reset();
      slot.d12Done.Reset();
      slot.colourRtv.Reset();
      slot.uiRtv.Reset();
      slot.mvRtv.Reset();
      slot.depthRtv.Reset();
      slot.colour11.Reset();
      slot.ui11.Reset();
      slot.mv11.Reset();
      slot.depth11.Reset();
      slot.colour.Reset();
      slot.ui.Reset();
      slot.mv.Reset();
      slot.depth.Reset();
      slot.counter = 0;
      slot.submitted = 0;
      slot.d12DoneValue = 0;
   }
   nextSlot_ = 0;
   currentSlot_ = -1;
}

bool InteropPresenter::drain()
{
   if (context_ != nullptr && context4_ != nullptr) {
      context_->Flush();
   }
   for (Slot &slot : slots_) {
      if (slot.counter == 0) continue;
      if (!wait_cpu(slot.d11Done.Get(), slot.counter)) return false;
      if (!wait_cpu(slot.d12Done.Get(), slot.d12DoneValue)) return false;
   }
   if (standalone_.counter != 0) {
      if (standalone_.d11Done && !wait_cpu(standalone_.d11Done.Get(), standalone_.counter)) return false;
      if (standalone_.d12Done && !wait_cpu(standalone_.d12Done.Get(), standalone_.d12DoneValue)) return false;
   }
   if (idleFence_ != nullptr && idleValue_ != 0) {
      if (!wait_cpu(idleFence_.Get(), idleValue_)) return false;
   }
   return true;
}

bool InteropPresenter::resize(UINT width, UINT height)
{
   if (!active_) return false;
   if (width == 0 || height == 0 || width > 16384 || height > 16384) return false;
   if (width == width_ && height == height_ && swap_) return true;
   if (!drain()) {
      fail("drain failed before resize");
      return false;
   }
   if (backend_) backend_->before_resize();
   currentSlot_ = -1;
   nextSlot_ = 0;
   backbufferFence_.fill(0);
   release_ring();
   release_swapchain();
   const HRESULT resized = swap_->ResizeBuffers(kBackBuffers, width, height, kFormat, 0);
   if (FAILED(resized)) {
      char text[96]{};
      std::snprintf(text, sizeof(text), "swapchain ResizeBuffers failed HRESULT=0x%08lx",
         static_cast<unsigned long>(resized));
      // A failed ResizeBuffers leaves the swapchain's previous buffers in
      // place.  Rebuild the ring and views at the old size and stay active so
      // the caller can keep presenting and retry on the next pass; only a
      // failed rollback ends the session.
      const bool restored = create_backbuffer_views() && create_ring()
         && (!backend_ || backend_->after_resize(width_, height_));
      if (!restored) {
         fail(text);
         shutdown();
         return false;
      }
      fail(text);
      return false;
   }
   width_ = width;
   height_ = height;
   error_.clear();

   if (!create_backbuffer_views()) {
      shutdown();
      return false;
   }
   if (!create_ring()) {
      shutdown();
      return false;
   }
   if (backend_ && !backend_->after_resize(width_, height_)) {
      fail("frame-generation backend resize failed");
      shutdown();
      return false;
   }
   return true;
}

bool InteropPresenter::begin_frame(SlotView &view)
{
   if (!active_ || currentSlot_ >= 0) return false;
   Slot &slot = slots_[nextSlot_];
   // Wait on the last value D3D12 actually signalled, not the D3D11/d11Done
   // counter: a present that failed before its d12Done signal must not leave
   // the next use waiting on a value that can never be reached.
   if (slot.d12DoneValue != 0 && slot.d12Done11) {
      // Queue the wait on the D3D11 context so the GPU blocks only if D3D12 is
      // still reading this slot; the overlay thread is never stalled on it.
      if (FAILED(context4_->Wait(slot.d12Done11.Get(), slot.d12DoneValue))) {
         fail("D3D11 shared fence wait failed");
         return false;
      }
   }
   currentSlot_ = static_cast<int>(nextSlot_);
   nextSlot_ = (nextSlot_ + 1) % kSlots;
   view.colour = slot.colour11.Get();
   view.colourRtv = slot.colourRtv.Get();
   view.ui = slot.ui11.Get();
   view.uiRtv = slot.uiRtv.Get();
   view.mv = slot.mv11.Get();
   view.mvRtv = slot.mvRtv.Get();
   view.depth = slot.depth11.Get();
   view.depthRtv = slot.depthRtv.Get();
   return true;
}

HRESULT InteropPresenter::present(bool waitForRefresh, bool reset, bool hasDepth)
{
   PresentParams params{};
   params.waitForRefresh = waitForRefresh;
   params.reset = reset;
   params.hasDepth = hasDepth;
   return present(params);
}

HRESULT InteropPresenter::present(const PresentParams &params)
{
   if (!active_ || currentSlot_ < 0) return E_FAIL;
   const std::size_t index = static_cast<std::size_t>(currentSlot_);
   currentSlot_ = -1;
   Slot &slot = slots_[index];
   const std::uint64_t value = slot.counter + 1;
   const HRESULT signalled = context4_->Signal(slot.d11Done11.Get(), value);
   if (FAILED(signalled)) {
      fail("D3D11 shared fence signal failed");
      return signalled;
   }
   slot.counter = value;
   context_->Flush();
   return present_slot(slot, index, params);
}

HRESULT InteropPresenter::present_slot(Slot &slot, std::size_t slotIndex, const PresentParams &params)
{
   if (!wait_cpu(idleFence_.Get(), slot.submitted)) {
      fail("D3D12 previous frame did not complete");
      return E_FAIL;
   }
   const UINT backbufferIndex = swap_->GetCurrentBackBufferIndex();
   if (backbufferIndex >= kBackBuffers) {
      fail("swapchain returned an out-of-range backbuffer index");
      return E_FAIL;
   }
   // Never start writing a backbuffer the GPU is still presenting/rendering,
   // even if ring-slot and backbuffer indices ever drift apart.
   if (!wait_cpu(idleFence_.Get(), backbufferFence_[backbufferIndex])) {
      fail("D3D12 backbuffer previous use did not complete");
      return E_FAIL;
   }
   const HRESULT resetAllocator = slot.allocator->Reset();
   if (FAILED(resetAllocator)) {
      fail("D3D12 command allocator reset failed");
      return resetAllocator;
   }
   const HRESULT resetList = slot.list->Reset(slot.allocator.Get(), pipeline_.Get());
   if (FAILED(resetList)) {
      fail("D3D12 command list reset failed");
      return resetList;
   }
   ID3D12GraphicsCommandList *list = slot.list.Get();

   // Prepare the frame-generation backend before recording end-of-list barriers
   // so we know whether tagged shared resources must remain in PSR across Present().
   bool forceNoVsync = false;
   bool keepResourcesInPsrAcrossPresent = false;
   FrameGenFrameInput fgInput{};
   fgInput.colour = slot.colour.Get();
   fgInput.ui = slot.ui.Get();
   fgInput.motionVectors = slot.mv.Get();
   fgInput.depth = slot.depth.Get();
   UpscaleMode effectiveUpscale = params.upscaleMode != UpscaleMode::Off
      ? params.upscaleMode
      : (params.dlaaEnabled ? UpscaleMode::NativeAA : UpscaleMode::Off);
   UINT upRenderW = width_;
   UINT upRenderH = height_;
   UINT upOutW = width_;
   UINT upOutH = height_;
   // On the post-UI present path, slot.colour/depth/mv are always populated at
   // full width_ x height_ (not downsampled into a top-left sub-rect). Passing
   // a sub-native renderExtent to DLSS/FSR here would crop and zoom the top-left
   // corner to full screen, so clamp sub-native modes to NativeAA post-UI
   // (Under-UI standalone DLSS/FSR keeps true sub-native render extents).
   if (effectiveUpscale == UpscaleMode::Quality || effectiveUpscale == UpscaleMode::Balanced
       || effectiveUpscale == UpscaleMode::Performance || effectiveUpscale == UpscaleMode::UltraPerformance) {
      effectiveUpscale = UpscaleMode::NativeAA;
   }
   compute_upscale_dimensions(effectiveUpscale, width_, height_, upRenderW, upRenderH, upOutW, upOutH);
   if (params.renderWidth > 0 && params.renderHeight > 0) {
      upRenderW = params.renderWidth;
      upRenderH = params.renderHeight;
   }

   fgInput.width = width_;
   fgInput.height = height_;
   fgInput.renderWidth = upRenderW;
   fgInput.renderHeight = upRenderH;
   fgInput.outputWidth = upOutW;
   fgInput.outputHeight = upOutH;
   fgInput.newColour = params.newColour;
   fgInput.hasDepth = params.hasDepth;
   fgInput.mvDebug = mvDebug_;
   fgInput.menuOpen = params.menuOpen;
   fgInput.frameGenEnabled = params.frameGenEnabled;
   fgInput.dlaaEnabled = effectiveUpscale != UpscaleMode::Off;
   fgInput.upscaleMode = effectiveUpscale;
   fgInput.numFramesToGenerate = params.numFramesToGenerate;
   fgInput.mvFrame = params.mvFrame;
   fgInput.currentCamera = params.currentCamera;
   fgInput.previousCamera = params.previousCamera;
   fgInput.hasPreviousCamera = params.hasPreviousCamera;
   if (backend_) {
      keepResourcesInPsrAcrossPresent = backend_->prepare_present(fgInput, forceNoVsync);
   }

   // Local resource state tracking eliminates redundant COMMON->PSR->ALL_SR->PSR->COMMON
   // double transitions and skips barriers for unused resources (UI/MV/Depth).
   D3D12_RESOURCE_STATES stColour = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES stUi = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES stMv = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES stDepth = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES stBackbuf = D3D12_RESOURCE_STATE_PRESENT;
   auto push_tr = [](D3D12_RESOURCE_BARRIER *arr, UINT &n, ID3D12Resource *res,
                     D3D12_RESOURCE_STATES &cur, D3D12_RESOURCE_STATES next) {
      if (cur == next || res == nullptr) return;
      arr[n++] = transition_barrier(res, cur, next);
      cur = next;
   };

   bool dlaaRan = false;
   bool ssRan = false;
   ID3D12Resource *targetOut = nullptr;
   D3D12_RESOURCE_STATES stTargetOut = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
   if (backend_ && effectiveUpscale != UpscaleMode::Off && backend_->dlaa_supported()) {
      const bool useSs = (effectiveUpscale == UpscaleMode::Supersample) && ensure_ss_output(upOutW, upOutH);
      targetOut = useSs ? ssOutput_.Get() : (ensure_dlaa_output() ? dlaaOutput_.Get() : nullptr);
      if (targetOut != nullptr) {
         D3D12_RESOURCE_BARRIER toDlaa[4]{};
         UINT nb = 0;
         push_tr(toDlaa, nb, slot.colour.Get(), stColour, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         push_tr(toDlaa, nb, slot.mv.Get(), stMv, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         push_tr(toDlaa, nb, slot.depth.Get(), stDepth, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         push_tr(toDlaa, nb, targetOut, stTargetOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         if (nb > 0) list->ResourceBarrier(nb, toDlaa);
         dlaaRan = backend_->evaluate_dlaa(list, fgInput, targetOut);
         ssRan = dlaaRan && useSs;
      }
   }
   // Over-UI Native Neural Rendering (when user explicitly uses Over-UI mode):
   // runs directly in this D3D12 command list into dlaaOutput_ before composite/FG.
   if (!dlaaRan && params.hasNeuralSettings && params.neuralSettings.enabled != 0u
       && neural_ && neural_->available() && ensure_dlaa_output()) {
      targetOut = dlaaOutput_.Get();
      D3D12_RESOURCE_BARRIER toNeural[4]{};
      UINT nb = 0;
      push_tr(toNeural, nb, slot.colour.Get(), stColour, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      push_tr(toNeural, nb, slot.mv.Get(), stMv, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      push_tr(toNeural, nb, slot.depth.Get(), stDepth, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      push_tr(toNeural, nb, targetOut, stTargetOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      if (nb > 0) list->ResourceBarrier(nb, toNeural);
      NeuralFrameParams np{};
      np.width = width_;
      np.height = height_;
      np.hasDepth = params.hasDepth;
      np.hasMotion = params.mvFrame != nullptr && params.mvFrame->previous_valid;
      np.reset = params.reset || (params.mvFrame == nullptr || !params.mvFrame->previous_valid);
      np.frameIndex = static_cast<UINT>(slot.counter & 0xFFFFFFFFu);
      np.projX = params.cameraProjX;
      np.projY = params.cameraProjY;
      np.nearPlane = params.cameraNearPlane;
      if (params.currentCamera != nullptr && params.currentCamera->valid) {
         np.hasWorldCamera = true;
         std::memcpy(np.invViewProj, params.currentCamera->inv_view_proj, sizeof(np.invViewProj));
         std::memcpy(np.cameraPos, params.currentCamera->position, sizeof(np.cameraPos));
         np.worldUpView[0] = params.currentCamera->right[1];
         np.worldUpView[1] = params.currentCamera->up[1];
         np.worldUpView[2] = params.currentCamera->back[1];
      }
      np.settings = params.neuralSettings;
      dlaaRan = neural_->render(list, slot.colour.Get(), kFormat,
         params.hasDepth ? slot.depth.Get() : nullptr,
         np.hasMotion ? slot.mv.Get() : nullptr, targetOut, np);
      neuralStatus_ = neural_->status();
   }

   const bool needFsrPrepare = backend_ && backend_->is_frame_gen() && !keepResourcesInPsrAcrossPresent
      && fgInput.frameGenEnabled && fgInput.hasDepth && !mvDebug_ && !params.menuOpen;
   const bool needMvDepthPsr = keepResourcesInPsrAcrossPresent || needFsrPrepare || mvDebug_;
   const bool dmaPresent = !mvDebug_ && !ssRan && !params.uiHasContent;

   if (dmaPresent) {
      // Closed-menu 1:1 fast path: direct DMA CopyResource to backbuffer skips
      // fullscreen rasterization, PSO/RTV binding, and UI texture transitions!
      ID3D12Resource *srcTex = dlaaRan ? targetOut : slot.colour.Get();
      D3D12_RESOURCE_STATES &stSrc = dlaaRan ? stTargetOut : stColour;
      D3D12_RESOURCE_BARRIER prepCopy[4]{};
      UINT nb = 0;
      push_tr(prepCopy, nb, srcTex, stSrc, D3D12_RESOURCE_STATE_COPY_SOURCE);
      push_tr(prepCopy, nb, backbuffers_[backbufferIndex].Get(), stBackbuf, D3D12_RESOURCE_STATE_COPY_DEST);
      if (needMvDepthPsr) {
         push_tr(prepCopy, nb, slot.mv.Get(), stMv, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
         push_tr(prepCopy, nb, slot.depth.Get(), stDepth, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      }
      if (nb > 0) list->ResourceBarrier(nb, prepCopy);
      list->CopyResource(backbuffers_[backbufferIndex].Get(), srcTex);
   } else {
      D3D12_RESOURCE_BARRIER prepDraw[6]{};
      UINT nb = 0;
      if (dlaaRan) {
         push_tr(prepDraw, nb, targetOut, stTargetOut, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      } else {
         push_tr(prepDraw, nb, slot.colour.Get(), stColour, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      }
      if (params.uiHasContent) {
         push_tr(prepDraw, nb, slot.ui.Get(), stUi, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      }
      if (needMvDepthPsr) {
         push_tr(prepDraw, nb, slot.mv.Get(), stMv, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
         push_tr(prepDraw, nb, slot.depth.Get(), stDepth, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      }
      push_tr(prepDraw, nb, backbuffers_[backbufferIndex].Get(), stBackbuf, D3D12_RESOURCE_STATE_RENDER_TARGET);
      if (nb > 0) list->ResourceBarrier(nb, prepDraw);

      if (targetOut != nullptr) {
         // Streamline/FFX mutates command list state; rebind our PSO.
         list->SetPipelineState(pipeline_.Get());
      }
      ID3D12DescriptorHeap *heaps[] = {srvHeap_.Get()};
      list->SetDescriptorHeaps(1, heaps);
      list->SetGraphicsRootSignature(root_.Get());
      D3D12_GPU_DESCRIPTOR_HANDLE table = srvHeap_->GetGPUDescriptorHandleForHeapStart();
      const std::size_t tableSlot = ssRan ? (2 * kSlots + slotIndex)
         : dlaaRan ? (kSlots + slotIndex) : slotIndex;
      table.ptr += static_cast<UINT64>(tableSlot * 4) * srvSize_;
      list->SetGraphicsRootDescriptorTable(0, table);
      const float modeFlag = mvDebug_ ? 1.0f : (ssRan ? 0.5f : 0.0f);
      const float flags[4] = {modeFlag, params.reset ? 1.0f : 0.0f,
         params.hasDepth ? 1.0f : 0.0f, params.uiHasContent ? 10.0f : -10.0f};
      list->SetGraphicsRoot32BitConstants(1, 4, flags, 0);

      D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
      rtv.ptr += static_cast<SIZE_T>(backbufferIndex) * rtvSize_;
      list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

      D3D12_VIEWPORT viewport{};
      viewport.TopLeftX = 0.0f;
      viewport.TopLeftY = 0.0f;
      viewport.Width = static_cast<float>(width_);
      viewport.Height = static_cast<float>(height_);
      viewport.MinDepth = 0.0f;
      viewport.MaxDepth = 1.0f;
      D3D12_RECT scissor{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      list->DrawInstanced(3, 1, 0, 0);
   }

   if (backend_) {
      backend_->record_pre_present(list, fgInput);
   }

   {
      D3D12_RESOURCE_BARRIER after[6]{};
      UINT nb = 0;
      push_tr(after, nb, backbuffers_[backbufferIndex].Get(), stBackbuf, D3D12_RESOURCE_STATE_PRESENT);
      if (targetOut != nullptr) {
         push_tr(after, nb, targetOut, stTargetOut, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      }
      push_tr(after, nb, slot.colour.Get(), stColour, D3D12_RESOURCE_STATE_COMMON);
      push_tr(after, nb, slot.ui.Get(), stUi, D3D12_RESOURCE_STATE_COMMON);
      if (!keepResourcesInPsrAcrossPresent) {
         push_tr(after, nb, slot.mv.Get(), stMv, D3D12_RESOURCE_STATE_COMMON);
         push_tr(after, nb, slot.depth.Get(), stDepth, D3D12_RESOURCE_STATE_COMMON);
      }
      if (nb > 0) list->ResourceBarrier(nb, after);
   }
   const HRESULT closed = list->Close();
   if (FAILED(closed)) {
      fail("D3D12 command list close failed");
      return closed;
   }

   queue_->Wait(slot.d11Done.Get(), slot.counter);
   ID3D12CommandList *lists[] = {list};
   queue_->ExecuteCommandLists(1, lists);
   const UINT syncInterval = (!forceNoVsync && params.waitForRefresh) ? 1u : 0u;
   const HRESULT presented = swap_->Present(syncInterval, 0);
   if (backend_) backend_->after_present(presented);

   if (keepResourcesInPsrAcrossPresent) {
      // Wait on Streamline's inputsProcessingCompletionFence (if provided) so
      // DLSS-G's async OFA/compute queue finishes reading tagged depth/MV
      // resources before we transition them back to COMMON and release the
      // ring slot to D3D11.
      ID3D12Fence *inputsFence = nullptr;
      std::uint64_t inputsValue = 0;
      if (backend_ && backend_->inputs_completion_fence(inputsFence, inputsValue)) {
         (void)queue_->Wait(inputsFence, inputsValue);
      }
      if (SUCCEEDED(slot.postAllocator->Reset())
          && SUCCEEDED(slot.postList->Reset(slot.postAllocator.Get(), nullptr))) {
         D3D12_RESOURCE_BARRIER postAfter[2]{};
         UINT nb = 0;
         push_tr(postAfter, nb, slot.mv.Get(), stMv, D3D12_RESOURCE_STATE_COMMON);
         push_tr(postAfter, nb, slot.depth.Get(), stDepth, D3D12_RESOURCE_STATE_COMMON);
         if (nb > 0) {
            slot.postList->ResourceBarrier(nb, postAfter);
            if (SUCCEEDED(slot.postList->Close())) {
               ID3D12CommandList *postLists[] = {slot.postList.Get()};
               queue_->ExecuteCommandLists(1, postLists);
            }
         }
      }
   }

   const HRESULT fenceSignal = queue_->Signal(slot.d12Done.Get(), slot.counter);
   if (SUCCEEDED(fenceSignal)) slot.d12DoneValue = slot.counter;
   const std::uint64_t idle = ++idleValue_;
   const HRESULT idleSignal = queue_->Signal(idleFence_.Get(), idle);
   slot.submitted = idle;
   backbufferFence_[backbufferIndex] = idle;
   if (FAILED(fenceSignal) || FAILED(idleSignal)) {
      fail("D3D12 fence signal failed");
      return FAILED(fenceSignal) ? fenceSignal : idleSignal;
   }
   return presented;
}

bool InteropPresenter::ensure_dlaa_output()
{
   if (dlaaOutput_ != nullptr) return true;
   if (!device12_ || !srvHeap_ || width_ == 0 || height_ == 0) return false;
   D3D12_HEAP_PROPERTIES heapProps{};
   heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
   heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
   heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
   heapProps.CreationNodeMask = 1;
   heapProps.VisibleNodeMask = 1;

   D3D12_RESOURCE_DESC dlaaDesc{};
   dlaaDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   dlaaDesc.Width = width_;
   dlaaDesc.Height = height_;
   dlaaDesc.DepthOrArraySize = 1;
   dlaaDesc.MipLevels = 1;
   dlaaDesc.Format = kFormat;
   dlaaDesc.SampleDesc.Count = 1;
   dlaaDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
   dlaaDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
   if (FAILED(device12_->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE,
          &dlaaDesc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
          IID_PPV_ARGS(dlaaOutput_.ReleaseAndGetAddressOf())))) {
      dlaaOutput_.Reset();
      return false;
   }
   D3D12_DESCRIPTOR_HEAP_DESC dRtvDesc{};
   dRtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
   dRtvDesc.NumDescriptors = 1;
   dRtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
   if (SUCCEEDED(device12_->CreateDescriptorHeap(&dRtvDesc, IID_PPV_ARGS(dlaaRtvHeap_.ReleaseAndGetAddressOf())))) {
      device12_->CreateRenderTargetView(dlaaOutput_.Get(), nullptr,
         dlaaRtvHeap_->GetCPUDescriptorHandleForHeapStart());
   }
   D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
   srv.Format = kFormat;
   srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
   srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
   srv.Texture2D.MostDetailedMip = 0;
   srv.Texture2D.MipLevels = 1;
   for (std::size_t index = 0; index < kSlots; ++index) {
      const UINT dlaaBase = static_cast<UINT>((kSlots + index) * 4);
      D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap_->GetCPUDescriptorHandleForHeapStart();
      h.ptr += static_cast<SIZE_T>(dlaaBase) * srvSize_;
      device12_->CreateShaderResourceView(dlaaOutput_.Get(), &srv, h);
   }
   return true;
}

bool InteropPresenter::ensure_standalone_dlaa_slot(bool needOut, bool needRtLayer,
   bool needRtGiLayer, bool needScaledInputs)
{
   if (!active_ || !device12_ || !device1_ || !device5_ || !device_ || width_ == 0 || height_ == 0) {
      return false;
   }

   D3D12_HEAP_PROPERTIES heapProps{};
   heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
   heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
   heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
   heapProps.CreationNodeMask = 1;
   heapProps.VisibleNodeMask = 1;

   auto make_shared_tex = [&](Microsoft::WRL::ComPtr<ID3D12Resource> &res12,
                              Microsoft::WRL::ComPtr<ID3D11Texture2D> &tex11,
                              DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags) -> bool {
      D3D12_RESOURCE_DESC desc{};
      desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      desc.Width = width_;
      desc.Height = height_;
      desc.DepthOrArraySize = 1;
      desc.MipLevels = 1;
      desc.Format = fmt;
      desc.SampleDesc.Count = 1;
      desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
      desc.Flags = flags | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
      if (FAILED(device12_->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_SHARED,
             &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
             IID_PPV_ARGS(res12.ReleaseAndGetAddressOf())))) {
         return false;
      }
      HANDLE handle = nullptr;
      if (FAILED(device12_->CreateSharedHandle(res12.Get(), nullptr, GENERIC_ALL, nullptr, &handle))) {
         return false;
      }
      const HRESULT opened = device1_->OpenSharedResource1(handle, IID_PPV_ARGS(tex11.ReleaseAndGetAddressOf()));
      (void)CloseHandle(handle);
      return SUCCEEDED(opened);
   };

   if (!standalone_.ready) {
      release_standalone_dlaa_slot();

      if (!make_shared_tex(standalone_.colour, standalone_.colour11, kFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
          || !make_shared_tex(standalone_.mv, standalone_.mv11, kMotionFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
          || !make_shared_tex(standalone_.depth, standalone_.depth11, kDepthFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
         release_standalone_dlaa_slot();
         return false;
      }
      if (FAILED(device_->CreateRenderTargetView(standalone_.colour11.Get(), nullptr, standalone_.colourRtv.ReleaseAndGetAddressOf()))
          || FAILED(device_->CreateRenderTargetView(standalone_.mv11.Get(), nullptr, standalone_.mvRtv.ReleaseAndGetAddressOf()))
          || FAILED(device_->CreateRenderTargetView(standalone_.depth11.Get(), nullptr, standalone_.depthRtv.ReleaseAndGetAddressOf()))) {
         release_standalone_dlaa_slot();
         return false;
      }

      auto make_fence = [&](Microsoft::WRL::ComPtr<ID3D12Fence> &f12, Microsoft::WRL::ComPtr<ID3D11Fence> &f11) -> bool {
         if (FAILED(device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(f12.ReleaseAndGetAddressOf())))) {
            return false;
         }
         HANDLE handle = nullptr;
         if (FAILED(device12_->CreateSharedHandle(f12.Get(), nullptr, GENERIC_ALL, nullptr, &handle))) return false;
         const HRESULT opened = device5_->OpenSharedFence(handle, IID_PPV_ARGS(f11.ReleaseAndGetAddressOf()));
         (void)CloseHandle(handle);
         return SUCCEEDED(opened);
      };
      if (!make_fence(standalone_.d11Done, standalone_.d11Done11)
          || !make_fence(standalone_.d12Done, standalone_.d12Done11)) {
         release_standalone_dlaa_slot();
         return false;
      }
      for (auto &alloc : standalone_.allocators) {
         if (FAILED(device12_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(alloc.ReleaseAndGetAddressOf())))) {
            release_standalone_dlaa_slot();
            return false;
         }
      }
      if (FAILED(device12_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
             standalone_.allocators[0].Get(), nullptr, IID_PPV_ARGS(standalone_.list.ReleaseAndGetAddressOf())))
          || FAILED(standalone_.list->Close())) {
         release_standalone_dlaa_slot();
         return false;
      }
      standalone_.counter = 0;
      standalone_.submitted.fill(0);
      standalone_.d12DoneValue = 0;
      standalone_.inFlight = false;
      standalone_.ready = true;
   }

   // Lazily allocate only the output targets needed by the active feature
   // (saves 33.2 MB VRAM for DLAA-only, and 24.9 MB for DXR reflection-only).
   if (needOut && !standalone_.out) {
      if (!make_shared_tex(standalone_.out, standalone_.out11, kFormat,
             D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
          || FAILED(device_->CreateShaderResourceView(standalone_.out11.Get(), nullptr, standalone_.outSrv.ReleaseAndGetAddressOf()))) {
         standalone_.outSrv.Reset();
         standalone_.out11.Reset();
         standalone_.out.Reset();
         return false;
      }
      D3D12_DESCRIPTOR_HEAP_DESC sRtvDesc{};
      sRtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
      sRtvDesc.NumDescriptors = 1;
      sRtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
      if (FAILED(device12_->CreateDescriptorHeap(&sRtvDesc, IID_PPV_ARGS(standaloneRtvHeap_.ReleaseAndGetAddressOf())))) {
         standalone_.outSrv.Reset();
         standalone_.out11.Reset();
         standalone_.out.Reset();
         return false;
      }
      device12_->CreateRenderTargetView(standalone_.out.Get(), nullptr,
         standaloneRtvHeap_->GetCPUDescriptorHandleForHeapStart());
   }
   if (needRtLayer && !standalone_.rtLayer) {
      if (!make_shared_tex(standalone_.rtLayer, standalone_.rtLayer11, DXGI_FORMAT_R16G16B16A16_FLOAT,
             D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
         standalone_.rtLayer11.Reset();
         standalone_.rtLayer.Reset();
         return false;
      }
   }
   if (needRtGiLayer && !standalone_.rtGiLayer) {
      if (!make_shared_tex(standalone_.rtGiLayer, standalone_.rtGiLayer11, DXGI_FORMAT_R16G16B16A16_FLOAT,
             D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
         standalone_.rtGiLayer11.Reset();
         standalone_.rtGiLayer.Reset();
         return false;
      }
   }
   if (needScaledInputs && (!standalone_.scaledMv || !standalone_.scaledDepth)) {
      if (!make_shared_tex(standalone_.scaledMv, standalone_.scaledMv11, kMotionFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
          || !make_shared_tex(standalone_.scaledDepth, standalone_.scaledDepth11, kDepthFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
          || FAILED(device_->CreateRenderTargetView(standalone_.scaledMv11.Get(), nullptr, standalone_.scaledMvRtv.ReleaseAndGetAddressOf()))
          || FAILED(device_->CreateRenderTargetView(standalone_.scaledDepth11.Get(), nullptr, standalone_.scaledDepthRtv.ReleaseAndGetAddressOf()))) {
         standalone_.scaledMvRtv.Reset();
         standalone_.scaledDepthRtv.Reset();
         standalone_.scaledMv11.Reset();
         standalone_.scaledDepth11.Reset();
         standalone_.scaledMv.Reset();
         standalone_.scaledDepth.Reset();
         return false;
      }
   }
   return true;
}

bool InteropPresenter::ensure_ss_output(UINT width, UINT height)
{
   if (width == 0 || height == 0 || !device12_ || !srvHeap_) return false;
   if (ssOutput_ && ssWidth_ == width && ssHeight_ == height) return true;
   if (ssOutput_) {
      // Drain in-flight GPU work before releasing ssOutput_ and overwriting
      // its live SRV descriptors in the shader-visible descriptor heap.
      drain();
   }
   ssOutput_.Reset();
   ssWidth_ = 0;
   ssHeight_ = 0;

   D3D12_HEAP_PROPERTIES heapProps{};
   heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
   heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
   heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
   heapProps.CreationNodeMask = 1;
   heapProps.VisibleNodeMask = 1;

   D3D12_RESOURCE_DESC desc{};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc.Width = width;
   desc.Height = height;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.Format = kFormat;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
   desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
   if (FAILED(device12_->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE,
          &desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
          IID_PPV_ARGS(ssOutput_.ReleaseAndGetAddressOf())))) {
      return false;
   }
   ssWidth_ = width;
   ssHeight_ = height;

   auto write_srv = [&](ID3D12Resource *res, DXGI_FORMAT fmt, UINT descriptorIndex) {
      if (res == nullptr) return;
      D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
      srv.Format = fmt;
      srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      srv.Texture2D.MostDetailedMip = 0;
      srv.Texture2D.MipLevels = 1;
      D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap_->GetCPUDescriptorHandleForHeapStart();
      h.ptr += static_cast<SIZE_T>(descriptorIndex) * srvSize_;
      device12_->CreateShaderResourceView(res, &srv, h);
   };
   for (std::size_t index = 0; index < kSlots; ++index) {
      const UINT ssBase = static_cast<UINT>((2 * kSlots + index) * 4);
      write_srv(ssOutput_.Get(), kFormat, ssBase);
      write_srv(slots_[index].ui.Get(), kFormat, ssBase + 1);
      write_srv(slots_[index].mv.Get(), kMotionFormat, ssBase + 2);
      write_srv(slots_[index].depth.Get(), kDepthFormat, ssBase + 3);
   }
   return true;
}

void InteropPresenter::release_standalone_dlaa_slot()
{
   standaloneRtvHeap_.Reset();
   standalone_.list.Reset();
   for (auto &alloc : standalone_.allocators) alloc.Reset();
   standalone_.d11Done11.Reset();
   standalone_.d11Done.Reset();
   standalone_.d12Done11.Reset();
   standalone_.d12Done.Reset();
   standalone_.outSrv.Reset();
   standalone_.colourRtv.Reset();
   standalone_.mvRtv.Reset();
   standalone_.depthRtv.Reset();
   standalone_.scaledMvRtv.Reset();
   standalone_.scaledDepthRtv.Reset();
   standalone_.colour11.Reset();
   standalone_.mv11.Reset();
   standalone_.depth11.Reset();
   standalone_.scaledMv11.Reset();
   standalone_.scaledDepth11.Reset();
   standalone_.out11.Reset();
   standalone_.rtLayer11.Reset();
   standalone_.rtGiLayer11.Reset();
   standalone_.colour.Reset();
   standalone_.mv.Reset();
   standalone_.depth.Reset();
   standalone_.scaledMv.Reset();
   standalone_.scaledDepth.Reset();
   standalone_.out.Reset();
   standalone_.rtLayer.Reset();
   standalone_.rtGiLayer.Reset();
   standalone_.counter = 0;
   standalone_.submitted.fill(0);
   standalone_.d12DoneValue = 0;
   standalone_.inFlight = false;
   standalone_.ready = false;
}

bool InteropPresenter::begin_standalone_dlaa(StandaloneDlaaView &view)
{
   if (!active_ || !backend_ || !backend_->dlaa_supported() || standalone_.inFlight) return false;
   if (!ensure_standalone_dlaa_slot(/*needOut=*/true, /*needRtLayer=*/false, /*needRtGiLayer=*/false)) return false;
   if (standalone_.d12DoneValue != 0 && standalone_.d12Done11) {
      if (FAILED(context4_->Wait(standalone_.d12Done11.Get(), standalone_.d12DoneValue))) {
         return false;
      }
   }
   standalone_.inFlight = true;
   view.colour = standalone_.colour11.Get();
   view.colourRtv = standalone_.colourRtv.Get();
   view.mv = standalone_.mv11.Get();
   view.mvRtv = standalone_.mvRtv.Get();
   view.depth = standalone_.depth11.Get();
   view.depthRtv = standalone_.depthRtv.Get();
   view.scaledMvRtv = standalone_.scaledMvRtv.Get();
   view.scaledDepthRtv = standalone_.scaledDepthRtv.Get();
   view.out = standalone_.out11.Get();
   view.outSrv = standalone_.outSrv.Get();
   view.rtLayer = standalone_.rtLayer11.Get();
   view.rtGiLayer = standalone_.rtGiLayer11.Get();
   return true;
}

bool InteropPresenter::finish_standalone_dlaa(const PresentParams &params)
{
   const bool wasInFlight = standalone_.inFlight;
   standalone_.inFlight = false;
   if (!active_ || !standalone_.ready || !wasInFlight || !standalone_.out) return false;

   const std::uint64_t value = standalone_.counter + 1;
   if (FAILED(context4_->Signal(standalone_.d11Done11.Get(), value))) return false;
   standalone_.counter = value;
   context_->Flush();

   const std::size_t allocIdx = static_cast<std::size_t>(value % StandaloneDlaaSlot::kAllocators);
   if (standalone_.submitted[allocIdx] != 0
       && !wait_cpu(idleFence_.Get(), standalone_.submitted[allocIdx])) {
      return false;
   }
   ID3D12CommandAllocator *alloc = standalone_.allocators[allocIdx].Get();
   if (FAILED(alloc->Reset())
       || FAILED(standalone_.list->Reset(alloc, nullptr))) {
      return false;
   }

   const UpscaleMode effectiveUpscale = params.upscaleMode != UpscaleMode::Off
      ? params.upscaleMode
      : (params.dlaaEnabled ? UpscaleMode::NativeAA : UpscaleMode::Off);
   UINT upRenderW = width_;
   UINT upRenderH = height_;
   UINT upOutW = width_;
   UINT upOutH = height_;
   compute_upscale_dimensions(effectiveUpscale, width_, height_, upRenderW, upRenderH, upOutW, upOutH);
   if (params.renderWidth > 0 && params.renderHeight > 0) {
      upRenderW = params.renderWidth;
      upRenderH = params.renderHeight;
   }
   const bool useSs = (effectiveUpscale == UpscaleMode::Supersample) && ensure_ss_output(upOutW, upOutH);
   // Direct UAV write straight into standalone_.out for all non-Supersample modes:
   // eliminates the 16.6 MB/frame CopyResource hop, 8.3 MB dlaaOutput_ VRAM, and 2 barrier batches!
   ID3D12Resource *targetOut = useSs ? ssOutput_.Get() : standalone_.out.Get();
   const D3D12_RESOURCE_STATES targetInitial = useSs
      ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
      : D3D12_RESOURCE_STATE_COMMON;

   ID3D12GraphicsCommandList *list = standalone_.list.Get();
   D3D12_RESOURCE_BARRIER toDlaa[4] = {
      transition_barrier(standalone_.colour.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),
      transition_barrier(standalone_.mv.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),
      transition_barrier(standalone_.depth.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),
      transition_barrier(targetOut, targetInitial,
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
   };
   list->ResourceBarrier(4, toDlaa);

   FrameGenFrameInput fgInput{};
   fgInput.colour = standalone_.colour.Get();
   fgInput.motionVectors = standalone_.mv.Get();
   fgInput.depth = standalone_.depth.Get();
   fgInput.width = width_;
   fgInput.height = height_;
   fgInput.renderWidth = upRenderW;
   fgInput.renderHeight = upRenderH;
   fgInput.outputWidth = upOutW;
   fgInput.outputHeight = upOutH;
   fgInput.newColour = true;
   fgInput.hasDepth = params.hasDepth;
   fgInput.mvDebug = false;
   fgInput.menuOpen = false;
   fgInput.frameGenEnabled = false;
   fgInput.dlaaEnabled = effectiveUpscale != UpscaleMode::Off;
   fgInput.upscaleMode = effectiveUpscale;
   fgInput.mvFrame = params.mvFrame;
   fgInput.currentCamera = params.currentCamera;
   fgInput.previousCamera = params.previousCamera;
   fgInput.hasPreviousCamera = params.hasPreviousCamera;

   const bool ran = backend_ && backend_->evaluate_dlaa_standalone(list, fgInput, targetOut);

   if (ran && useSs && standaloneRtvHeap_ && pipeline_ && root_ && srvHeap_) {
      D3D12_RESOURCE_BARRIER toDownsample[2] = {
         transition_barrier(targetOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
         transition_barrier(standalone_.out.Get(), D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_RENDER_TARGET),
      };
      list->ResourceBarrier(2, toDownsample);
      list->SetPipelineState(pipeline_.Get());
      ID3D12DescriptorHeap *heaps[] = {srvHeap_.Get()};
      list->SetDescriptorHeaps(1, heaps);
      list->SetGraphicsRootSignature(root_.Get());
      D3D12_GPU_DESCRIPTOR_HANDLE table = srvHeap_->GetGPUDescriptorHandleForHeapStart();
      table.ptr += static_cast<UINT64>((2 * kSlots) * 4) * srvSize_;
      list->SetGraphicsRootDescriptorTable(0, table);
      const float dsFlags[4] = {-1.0f, 0.0f, 0.0f, 0.0f};
      list->SetGraphicsRoot32BitConstants(1, 4, dsFlags, 0);
      D3D12_CPU_DESCRIPTOR_HANDLE outRtv = standaloneRtvHeap_->GetCPUDescriptorHandleForHeapStart();
      list->OMSetRenderTargets(1, &outRtv, FALSE, nullptr);
      D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
      D3D12_RECT sc{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
      list->RSSetViewports(1, &vp);
      list->RSSetScissorRects(1, &sc);
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      list->DrawInstanced(3, 1, 0, 0);
      D3D12_RESOURCE_BARRIER fromDownsample[4] = {
         transition_barrier(standalone_.out.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COMMON),
         transition_barrier(standalone_.colour.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
         transition_barrier(standalone_.mv.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
         transition_barrier(standalone_.depth.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
      };
      list->ResourceBarrier(4, fromDownsample);
   } else {
      D3D12_RESOURCE_BARRIER fromDlaa[4] = {
         transition_barrier(targetOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, targetInitial),
         transition_barrier(standalone_.colour.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
         transition_barrier(standalone_.mv.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
         transition_barrier(standalone_.depth.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
      };
      list->ResourceBarrier(4, fromDlaa);
   }
   if (FAILED(list->Close())) return false;

   queue_->Wait(standalone_.d11Done.Get(), value);
   ID3D12CommandList *lists[] = {list};
   queue_->ExecuteCommandLists(1, lists);
   const HRESULT doneSignal = queue_->Signal(standalone_.d12Done.Get(), value);
   if (FAILED(doneSignal)) return false;
   standalone_.d12DoneValue = value;
   const std::uint64_t idle = ++idleValue_;
   if (FAILED(queue_->Signal(idleFence_.Get(), idle))) return false;
   standalone_.submitted[allocIdx] = idle;

   if (FAILED(context4_->Wait(standalone_.d12Done11.Get(), value))) return false;
   return ran;
}

bool InteropPresenter::raytracing_supported() const
{
   return active_ && raytracing_ && raytracing_->available();
}

const char *InteropPresenter::raytracing_status() const
{
   return raytracingStatus_.c_str();
}

UINT InteropPresenter::raytracing_keyframes() const
{
   return (active_ && raytracing_ && raytracing_->available()) ? raytracing_->active_keyframe_count() : 0u;
}

bool InteropPresenter::begin_standalone_raytracing(StandaloneDlaaView &view,
   bool needOut, bool needRtLayer, bool needRtGiLayer, bool needScaledInputs)
{
   if (!active_ || !raytracing_supported() || standalone_.inFlight) return false;
   if (!ensure_standalone_dlaa_slot(needOut, needRtLayer, needRtGiLayer, needScaledInputs)) return false;
   if (standalone_.d12DoneValue != 0 && standalone_.d12Done11) {
      if (FAILED(context4_->Wait(standalone_.d12Done11.Get(), standalone_.d12DoneValue))) {
         return false;
      }
   }
   standalone_.inFlight = true;
   view.colour = standalone_.colour11.Get();
   view.colourRtv = standalone_.colourRtv.Get();
   view.mv = standalone_.mv11.Get();
   view.mvRtv = standalone_.mvRtv.Get();
   view.depth = standalone_.depth11.Get();
   view.depthRtv = standalone_.depthRtv.Get();
   view.scaledMvRtv = standalone_.scaledMvRtv.Get();
   view.scaledDepthRtv = standalone_.scaledDepthRtv.Get();
   view.out = standalone_.out11.Get();
   view.outSrv = standalone_.outSrv.Get();
   view.rtLayer = standalone_.rtLayer11.Get();
   view.rtGiLayer = standalone_.rtGiLayer11.Get();
   return true;
}

bool InteropPresenter::finish_standalone_raytracing(const PresentParams &params)
{
   const bool wasInFlight = standalone_.inFlight;
   standalone_.inFlight = false;
   if (!active_ || !standalone_.ready || !wasInFlight || !raytracing_ || !raytracing_->available()
       || params.mvFrame == nullptr || params.currentCamera == nullptr
       || !params.currentCamera->valid || !params.hasDepth) {
      if (context_ != nullptr) context_->Flush();
      return false;
   }
   const std::uint32_t layerMask = params.rtLayerMask != 0u
      ? params.rtLayerMask : (params.rtLayerOnly ? 1u : 0u);
   const bool layerOnly = layerMask != 0u;
   const bool wantRefl = !layerOnly || ((layerMask & 1u) != 0u);
   const bool wantGi = (layerMask & 2u) != 0u;
   if (!ensure_standalone_dlaa_slot(!layerOnly, layerOnly && wantRefl, wantGi)) {
      if (context_ != nullptr) context_->Flush();
      return false;
   }
   const UINT64 value = standalone_.counter + 1;
   if (FAILED(context4_->Signal(standalone_.d11Done11.Get(), value))) return false;
   standalone_.counter = value;
   context_->Flush();
   const std::size_t allocIdx = static_cast<std::size_t>(value % StandaloneDlaaSlot::kAllocators);
   if (standalone_.submitted[allocIdx] != 0
       && !wait_cpu(idleFence_.Get(), standalone_.submitted[allocIdx])) {
      return false;
   }
   ID3D12CommandAllocator *alloc = standalone_.allocators[allocIdx].Get();
   if (FAILED(alloc->Reset())
       || FAILED(standalone_.list->Reset(alloc, nullptr))) {
      return false;
   }
   ID3D12GraphicsCommandList *list = standalone_.list.Get();
   // When GI-only (layerMask == 2), output UAV is rtGiLayer directly (no rtLayer needed).
   ID3D12Resource *rtDest = layerOnly
      ? (wantRefl ? standalone_.rtLayer.Get() : standalone_.rtGiLayer.Get())
      : standalone_.out.Get();
   ID3D12Resource *rtGiDest = (wantGi && rtDest != standalone_.rtGiLayer.Get())
      ? standalone_.rtGiLayer.Get() : nullptr;
   const bool separateGi = rtGiDest != nullptr;
   D3D12_RESOURCE_BARRIER toInputs[5] = {
      transition_barrier(standalone_.colour.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),
      transition_barrier(standalone_.mv.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),
      transition_barrier(standalone_.depth.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),
      transition_barrier(rtDest, D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
      separateGi ? transition_barrier(rtGiDest, D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS) : D3D12_RESOURCE_BARRIER{},
   };
   list->ResourceBarrier(separateGi ? 5u : 4u, toInputs);

   float camForward[3] = {
      -params.currentCamera->back[0],
      -params.currentCamera->back[1],
      -params.currentCamera->back[2]};
   RayTracingFrameParams rt{};
   rt.width = width_;
   rt.height = height_;
   rt.camera.invViewProj = params.currentCamera->inv_view_proj;
   rt.camera.viewProj = params.currentCamera->view_proj;
   rt.camera.cameraPosition = params.currentCamera->position;
   rt.camera.cameraForward = camForward;
   rt.reset = params.reset || !params.mvFrame->previous_valid;
   rt.frameIndex = static_cast<UINT>(standalone_.counter & 0xFFFFFFFFu);
   rt.raytraceLayerMask = layerMask;
   rt.raytraceLayerOnly = layerOnly;
   if (params.hasRayTracingSettings) {
      rt.reflectionStrength = params.rtReflectionStrength;
      rt.roughness = params.rtRoughness;
      rt.aoRadius = params.rtAoRadius;
      rt.aoStrength = params.rtAoStrength;
      rt.giStrength = params.rtGiStrength;
      rt.temporalBlend = params.rtTemporalBlend;
      rt.rayLength = params.rtRayLength;
      rt.aoSamples = params.rtAoSamples;
      rt.worldCacheEnabled = params.rtWorldCacheEnabled;
   }
   const bool ran = raytracing_->render(list, standalone_.colour.Get(), kFormat,
      standalone_.depth.Get(), standalone_.mv.Get(), rtDest, rt,
      wantGi ? standalone_.rtGiLayer.Get() : nullptr);

   D3D12_RESOURCE_BARRIER revert[5] = {
      transition_barrier(rtDest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_COMMON),
      transition_barrier(standalone_.colour.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON),
      transition_barrier(standalone_.mv.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON),
      transition_barrier(standalone_.depth.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON),
      separateGi ? transition_barrier(rtGiDest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_COMMON) : D3D12_RESOURCE_BARRIER{},
   };
   list->ResourceBarrier(separateGi ? 5u : 4u, revert);
   if (FAILED(list->Close())) return false;

   queue_->Wait(standalone_.d11Done.Get(), value);
   ID3D12CommandList *lists[] = {list};
   queue_->ExecuteCommandLists(1, lists);
   const HRESULT doneSignal = queue_->Signal(standalone_.d12Done.Get(), value);
   if (FAILED(doneSignal)) return false;
   standalone_.d12DoneValue = value;
   const std::uint64_t idle = ++idleValue_;
   if (FAILED(queue_->Signal(idleFence_.Get(), idle))) return false;
   standalone_.submitted[allocIdx] = idle;
   if (FAILED(context4_->Wait(standalone_.d12Done11.Get(), value))) return false;
   return ran;
}

bool InteropPresenter::finish_standalone_dlaa_and_raytracing(const PresentParams &params,
   bool *dlaaRanOut, bool *rtRanOut)
{
   if (dlaaRanOut != nullptr) *dlaaRanOut = false;
   if (rtRanOut != nullptr) *rtRanOut = false;
   const bool wasInFlight = standalone_.inFlight;
   standalone_.inFlight = false;
   if (!active_ || !standalone_.ready || !wasInFlight
       || !raytracing_ || !raytracing_->available()
       || params.mvFrame == nullptr || params.currentCamera == nullptr
       || !params.currentCamera->valid || !params.hasDepth) {
      if (context_ != nullptr) context_->Flush();
      return false;
   }
   const std::uint32_t layerMask = params.rtLayerMask != 0u
      ? params.rtLayerMask : (params.rtLayerOnly ? 1u : 0u);
   const bool layerOnly = layerMask != 0u;
   const bool wantRefl = !layerOnly || ((layerMask & 1u) != 0u);
   const bool wantGi = (layerMask & 2u) != 0u;

   const UpscaleMode effectiveUpscale = params.upscaleMode != UpscaleMode::Off
      ? params.upscaleMode
      : (params.dlaaEnabled ? UpscaleMode::NativeAA : UpscaleMode::Off);
   UINT upRenderW = width_;
   UINT upRenderH = height_;
   UINT upOutW = width_;
   UINT upOutH = height_;
   compute_upscale_dimensions(effectiveUpscale, width_, height_, upRenderW, upRenderH, upOutW, upOutH);
   if (params.renderWidth > 0 && params.renderHeight > 0) {
      upRenderW = params.renderWidth;
      upRenderH = params.renderHeight;
   }
   const bool scaledDown = (upRenderW != width_ || upRenderH != height_);
   const bool useSs = (effectiveUpscale == UpscaleMode::Supersample) && ensure_ss_output(upOutW, upOutH);

   if (!ensure_standalone_dlaa_slot(/*needOut=*/true, layerOnly && wantRefl, wantGi, scaledDown)) {
      if (context_ != nullptr) context_->Flush();
      return false;
   }
   // In layer-only mode (qUINT_ssr etc.), non-SS upscaling writes DIRECTLY into
   // standalone_.out (zero dlaaOutput_ VRAM and zero 16.6 MB/frame CopyResource!).
   // In composite mode (layerMask == 0), DXR writes standalone_.out so upscaling
   // targets dlaaOutput_ (or ssOutput_ -> downsample -> dlaaOutput_).
   const bool directOutUav = layerOnly && !useSs;
   if (!directOutUav && !useSs && !ensure_dlaa_output()) {
      if (context_ != nullptr) context_->Flush();
      return false;
   }
   if (useSs && !layerOnly && !ensure_dlaa_output()) {
      if (context_ != nullptr) context_->Flush();
      return false;
   }

   const UINT64 value = standalone_.counter + 1;
   if (FAILED(context4_->Signal(standalone_.d11Done11.Get(), value))) return false;
   standalone_.counter = value;
   context_->Flush();

   const std::size_t allocIdx = static_cast<std::size_t>(value % StandaloneDlaaSlot::kAllocators);
   if (standalone_.submitted[allocIdx] != 0
       && !wait_cpu(idleFence_.Get(), standalone_.submitted[allocIdx])) {
      return false;
   }
   ID3D12CommandAllocator *alloc = standalone_.allocators[allocIdx].Get();
   if (FAILED(alloc->Reset())
       || FAILED(standalone_.list->Reset(alloc, nullptr))) {
      return false;
   }

   ID3D12GraphicsCommandList *list = standalone_.list.Get();
   ID3D12Resource *upTarget = useSs ? ssOutput_.Get()
      : (directOutUav ? standalone_.out.Get() : dlaaOutput_.Get());
   const D3D12_RESOURCE_STATES upTargetInitial = directOutUav
      ? D3D12_RESOURCE_STATE_COMMON
      : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

   const bool useScaledMvDepth = scaledDown && standalone_.scaledMv && standalone_.scaledDepth;
   {
      D3D12_RESOURCE_BARRIER toInputs[6]{};
      UINT nb = 0;
      toInputs[nb++] = transition_barrier(standalone_.colour.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      toInputs[nb++] = transition_barrier(standalone_.mv.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      toInputs[nb++] = transition_barrier(standalone_.depth.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      if (useScaledMvDepth) {
         toInputs[nb++] = transition_barrier(standalone_.scaledMv.Get(), D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         toInputs[nb++] = transition_barrier(standalone_.scaledDepth.Get(), D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      }
      toInputs[nb++] = transition_barrier(upTarget, upTargetInitial,
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      list->ResourceBarrier(nb, toInputs);
   }

   // 1. Evaluate DLSS / FSR 3.1 (any mode: NativeAA, Quality, Balanced, Perf, UltraPerf, 1.5x SS).
   FrameGenFrameInput fgInput{};
   fgInput.colour = standalone_.colour.Get();
   fgInput.motionVectors = useScaledMvDepth ? standalone_.scaledMv.Get() : standalone_.mv.Get();
   fgInput.depth = useScaledMvDepth ? standalone_.scaledDepth.Get() : standalone_.depth.Get();
   fgInput.width = width_;
   fgInput.height = height_;
   fgInput.renderWidth = upRenderW;
   fgInput.renderHeight = upRenderH;
   fgInput.outputWidth = upOutW;
   fgInput.outputHeight = upOutH;
   fgInput.newColour = true;
   fgInput.hasDepth = params.hasDepth;
   fgInput.mvDebug = false;
   fgInput.menuOpen = false;
   fgInput.frameGenEnabled = false;
   fgInput.dlaaEnabled = effectiveUpscale != UpscaleMode::Off;
   fgInput.upscaleMode = effectiveUpscale;
   fgInput.mvFrame = params.mvFrame;
   fgInput.currentCamera = params.currentCamera;
   fgInput.previousCamera = params.previousCamera;
   fgInput.hasPreviousCamera = params.hasPreviousCamera;

   const bool dlaaRan = backend_ && backend_->evaluate_dlaa_standalone(list, fgInput, upTarget);

   // Determine the full-resolution upscaled colour texture that DXR will sample.
   ID3D12Resource *upscaledFullRes = nullptr;
   bool upscaledIsStandaloneOut = false;
   if (dlaaRan && useSs && pipeline_ && root_ && srvHeap_) {
      // Downsample 1.5x Supersample ssOutput_ -> standalone_.out (if layerOnly) or dlaaOutput_ (if composite).
      ID3D12Resource *dsDest = layerOnly ? standalone_.out.Get() : dlaaOutput_.Get();
      ID3D12DescriptorHeap *dsHeap = layerOnly ? standaloneRtvHeap_.Get() : dlaaRtvHeap_.Get();
      const D3D12_RESOURCE_STATES dsInitial = layerOnly
         ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
      if (dsDest != nullptr && dsHeap != nullptr) {
         D3D12_RESOURCE_BARRIER toDs[2] = {
            transition_barrier(ssOutput_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            transition_barrier(dsDest, dsInitial, D3D12_RESOURCE_STATE_RENDER_TARGET),
         };
         list->ResourceBarrier(2, toDs);
         list->SetPipelineState(pipeline_.Get());
         ID3D12DescriptorHeap *heaps[] = {srvHeap_.Get()};
         list->SetDescriptorHeaps(1, heaps);
         list->SetGraphicsRootSignature(root_.Get());
         D3D12_GPU_DESCRIPTOR_HANDLE table = srvHeap_->GetGPUDescriptorHandleForHeapStart();
         table.ptr += static_cast<UINT64>((2 * kSlots) * 4) * srvSize_;
         list->SetGraphicsRootDescriptorTable(0, table);
         const float dsFlags[4] = {-1.0f, 0.0f, 0.0f, 0.0f};
         list->SetGraphicsRoot32BitConstants(1, 4, dsFlags, 0);
         D3D12_CPU_DESCRIPTOR_HANDLE rtv = dsHeap->GetCPUDescriptorHandleForHeapStart();
         list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
         D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
         D3D12_RECT sc{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
         list->RSSetViewports(1, &vp);
         list->RSSetScissorRects(1, &sc);
         list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
         list->DrawInstanced(3, 1, 0, 0);
         upscaledFullRes = dsDest;
         upscaledIsStandaloneOut = layerOnly;
      } else {
         D3D12_RESOURCE_BARRIER revertSs = transition_barrier(ssOutput_.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
         list->ResourceBarrier(1, &revertSs);
      }
   } else if (useSs) {
      D3D12_RESOURCE_BARRIER revertSs = transition_barrier(ssOutput_.Get(),
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      list->ResourceBarrier(1, &revertSs);
   } else if (dlaaRan) {
      upscaledFullRes = upTarget;
      upscaledIsStandaloneOut = directOutUav;
   }

   // 2. Immediately run Hardware DXR reading upscaledFullRes (or standalone_.colour fallback).
   ID3D12Resource *rtDest = layerOnly
      ? (wantRefl ? standalone_.rtLayer.Get() : standalone_.rtGiLayer.Get())
      : standalone_.out.Get();
   ID3D12Resource *rtGiDest = (wantGi && rtDest != standalone_.rtGiLayer.Get())
      ? standalone_.rtGiLayer.Get() : nullptr;
   const bool separateGi = rtGiDest != nullptr;
   {
      D3D12_RESOURCE_BARRIER toRt[4]{};
      UINT nb = 0;
      if (upscaledFullRes != nullptr) {
         const D3D12_RESOURCE_STATES prevSt = (useSs && dlaaRan)
            ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
         toRt[nb++] = transition_barrier(upscaledFullRes, prevSt, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      } else if (!useSs) {
         toRt[nb++] = transition_barrier(upTarget, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, upTargetInitial);
      }
      toRt[nb++] = transition_barrier(rtDest, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      if (separateGi) {
         toRt[nb++] = transition_barrier(rtGiDest, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      if (nb > 0) list->ResourceBarrier(nb, toRt);
   }

   float camForward[3] = {
      -params.currentCamera->back[0],
      -params.currentCamera->back[1],
      -params.currentCamera->back[2]};
   RayTracingFrameParams rt{};
   rt.width = width_;
   rt.height = height_;
   rt.camera.invViewProj = params.currentCamera->inv_view_proj;
   rt.camera.viewProj = params.currentCamera->view_proj;
   rt.camera.cameraPosition = params.currentCamera->position;
   rt.camera.cameraForward = camForward;
   rt.reset = params.reset || !params.mvFrame->previous_valid;
   rt.frameIndex = static_cast<UINT>(standalone_.counter & 0xFFFFFFFFu);
   rt.raytraceLayerMask = layerMask;
   rt.raytraceLayerOnly = layerOnly;
   if (params.hasRayTracingSettings) {
      rt.reflectionStrength = params.rtReflectionStrength;
      rt.roughness = params.rtRoughness;
      rt.aoRadius = params.rtAoRadius;
      rt.aoStrength = params.rtAoStrength;
      rt.giStrength = params.rtGiStrength;
      rt.temporalBlend = params.rtTemporalBlend;
      rt.rayLength = params.rtRayLength;
      rt.aoSamples = params.rtAoSamples;
      rt.worldCacheEnabled = params.rtWorldCacheEnabled;
   }
   ID3D12Resource *rtColourIn = (upscaledFullRes != nullptr) ? upscaledFullRes : standalone_.colour.Get();
   const bool rtRan = raytracing_->render(list, rtColourIn, kFormat,
      standalone_.depth.Get(), standalone_.mv.Get(), rtDest, rt,
      wantGi ? standalone_.rtGiLayer.Get() : nullptr);

   // 3. Finalize & restore all resource states to their resting states.
   if (!layerOnly && !rtRan && upscaledFullRes != nullptr && !upscaledIsStandaloneOut) {
      // RT failed unexpectedly in composite mode, preserve upscaled colour into standalone_.out.
      D3D12_RESOURCE_BARRIER fallbackCopy[2] = {
         transition_barrier(upscaledFullRes, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COPY_SOURCE),
         transition_barrier(standalone_.out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_DEST),
      };
      list->ResourceBarrier(2, fallbackCopy);
      list->CopyResource(standalone_.out.Get(), upscaledFullRes);
      D3D12_RESOURCE_BARRIER finishFallback[7]{};
      UINT nb = 0;
      finishFallback[nb++] = transition_barrier(standalone_.out.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
         D3D12_RESOURCE_STATE_COMMON);
      finishFallback[nb++] = transition_barrier(upscaledFullRes, D3D12_RESOURCE_STATE_COPY_SOURCE,
         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      finishFallback[nb++] = transition_barrier(standalone_.colour.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON);
      finishFallback[nb++] = transition_barrier(standalone_.mv.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON);
      finishFallback[nb++] = transition_barrier(standalone_.depth.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON);
      if (useScaledMvDepth) {
         finishFallback[nb++] = transition_barrier(standalone_.scaledMv.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);
         finishFallback[nb++] = transition_barrier(standalone_.scaledDepth.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);
      }
      list->ResourceBarrier(nb, finishFallback);
   } else {
      D3D12_RESOURCE_BARRIER finish[8]{};
      UINT nb = 0;
      finish[nb++] = transition_barrier(rtDest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_COMMON);
      if (separateGi) {
         finish[nb++] = transition_barrier(rtGiDest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COMMON);
      }
      if (upscaledFullRes != nullptr) {
         finish[nb++] = transition_barrier(upscaledFullRes, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            upscaledIsStandaloneOut ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      }
      finish[nb++] = transition_barrier(standalone_.colour.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON);
      finish[nb++] = transition_barrier(standalone_.mv.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON);
      finish[nb++] = transition_barrier(standalone_.depth.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON);
      if (useScaledMvDepth) {
         finish[nb++] = transition_barrier(standalone_.scaledMv.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);
         finish[nb++] = transition_barrier(standalone_.scaledDepth.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);
      }
      list->ResourceBarrier(nb, finish);
   }
   if (FAILED(list->Close())) return false;

   queue_->Wait(standalone_.d11Done.Get(), value);
   ID3D12CommandList *lists[] = {list};
   queue_->ExecuteCommandLists(1, lists);
   const HRESULT doneSignal = queue_->Signal(standalone_.d12Done.Get(), value);
   if (FAILED(doneSignal)) return false;
   standalone_.d12DoneValue = value;
   const std::uint64_t idle = ++idleValue_;
   if (FAILED(queue_->Signal(idleFence_.Get(), idle))) return false;
   standalone_.submitted[allocIdx] = idle;
   if (FAILED(context4_->Wait(standalone_.d12Done11.Get(), value))) return false;

   if (dlaaRanOut != nullptr) *dlaaRanOut = dlaaRan;
   if (rtRanOut != nullptr) *rtRanOut = rtRan;
   return dlaaRan || rtRan;
}

bool InteropPresenter::neural_supported() const
{
   return active_ && neural_ && neural_->available();
}

bool InteropPresenter::neural_dlss5_available() const
{
   return active_ && neural_ && neural_->dlss5_ngx_available();
}

bool InteropPresenter::neural_dlss5_active() const
{
   return active_ && neural_ && neural_->dlss5_active_last_frame();
}

const char *InteropPresenter::neural_status() const
{
   return neural_ ? neural_->status() : neuralStatus_.c_str();
}

const char *InteropPresenter::neural_backend() const
{
   return neural_ ? neural_->active_backend_name() : "off";
}

UINT InteropPresenter::neural_working_width() const
{
   return neural_ ? neural_->working_width() : 0u;
}

UINT InteropPresenter::neural_working_height() const
{
   return neural_ ? neural_->working_height() : 0u;
}

bool InteropPresenter::begin_standalone_neural(StandaloneDlaaView &view)
{
   if (!active_ || !neural_supported() || standalone_.inFlight) return false;
   if (!ensure_standalone_dlaa_slot(/*needOut=*/true, false, false, false)) return false;
   if (standalone_.d12DoneValue != 0 && standalone_.d12Done11) {
      if (FAILED(context4_->Wait(standalone_.d12Done11.Get(), standalone_.d12DoneValue))) {
         return false;
      }
   }
   standalone_.inFlight = true;
   view.colour = standalone_.colour11.Get();
   view.colourRtv = standalone_.colourRtv.Get();
   view.mv = standalone_.mv11.Get();
   view.mvRtv = standalone_.mvRtv.Get();
   view.depth = standalone_.depth11.Get();
   view.depthRtv = standalone_.depthRtv.Get();
   view.out = standalone_.out11.Get();
   view.outSrv = standalone_.outSrv.Get();
   return true;
}

bool InteropPresenter::finish_standalone_neural(const PresentParams &params,
   const OverlayNeuralSettings &settings)
{
   const bool wasInFlight = standalone_.inFlight;
   standalone_.inFlight = false;
   if (!active_ || !standalone_.ready || !wasInFlight || !neural_ || !neural_->available()) {
      if (context_ != nullptr) context_->Flush();
      return false;
   }
   const UINT64 value = standalone_.counter + 1;
   if (FAILED(context4_->Signal(standalone_.d11Done11.Get(), value))) return false;
   standalone_.counter = value;
   context_->Flush();
   const std::size_t allocIdx = static_cast<std::size_t>(value % StandaloneDlaaSlot::kAllocators);
   if (standalone_.submitted[allocIdx] != 0
       && !wait_cpu(idleFence_.Get(), standalone_.submitted[allocIdx])) {
      return false;
   }
   ID3D12CommandAllocator *alloc = standalone_.allocators[allocIdx].Get();
   if (FAILED(alloc->Reset())
       || FAILED(standalone_.list->Reset(alloc, nullptr))) {
      return false;
   }
   ID3D12GraphicsCommandList *list = standalone_.list.Get();
   D3D12_RESOURCE_BARRIER toInputs[4] = {
      transition_barrier(standalone_.colour.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),
      transition_barrier(standalone_.mv.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),
      transition_barrier(standalone_.depth.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),
      transition_barrier(standalone_.out.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
   };
   list->ResourceBarrier(4, toInputs);

   NeuralFrameParams np{};
   np.width = width_;
   np.height = height_;
   np.hasDepth = params.hasDepth;
   np.hasMotion = params.mvFrame != nullptr && params.mvFrame->previous_valid;
   np.reset = params.reset || (params.mvFrame == nullptr || !params.mvFrame->previous_valid);
   np.frameIndex = static_cast<UINT>(standalone_.counter & 0xFFFFFFFFu);
   np.projX = params.cameraProjX;
   np.projY = params.cameraProjY;
   np.nearPlane = params.cameraNearPlane;
   if (params.currentCamera != nullptr && params.currentCamera->valid) {
      np.hasWorldCamera = true;
      std::memcpy(np.invViewProj, params.currentCamera->inv_view_proj, sizeof(np.invViewProj));
      std::memcpy(np.cameraPos, params.currentCamera->position, sizeof(np.cameraPos));
      np.worldUpView[0] = params.currentCamera->right[1];
      np.worldUpView[1] = params.currentCamera->up[1];
      np.worldUpView[2] = params.currentCamera->back[1];
   }
   np.settings = settings;

   const bool ran = neural_->render(list, standalone_.colour.Get(), kFormat,
      params.hasDepth ? standalone_.depth.Get() : nullptr,
      np.hasMotion ? standalone_.mv.Get() : nullptr,
      standalone_.out.Get(), np);
   neuralStatus_ = neural_->status();

   D3D12_RESOURCE_BARRIER revert[4] = {
      transition_barrier(standalone_.out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_COMMON),
      transition_barrier(standalone_.colour.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON),
      transition_barrier(standalone_.mv.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON),
      transition_barrier(standalone_.depth.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON),
   };
   list->ResourceBarrier(4, revert);
   if (FAILED(list->Close())) return false;

   queue_->Wait(standalone_.d11Done.Get(), value);
   ID3D12CommandList *lists[] = {list};
   queue_->ExecuteCommandLists(1, lists);
   const HRESULT doneSignal = queue_->Signal(standalone_.d12Done.Get(), value);
   if (FAILED(doneSignal)) return false;
   standalone_.d12DoneValue = value;
   const std::uint64_t idle = ++idleValue_;
   if (FAILED(queue_->Signal(idleFence_.Get(), idle))) return false;
   standalone_.submitted[allocIdx] = idle;
   if (FAILED(context4_->Wait(standalone_.d12Done11.Get(), value))) return false;
   return ran;
}

}  // namespace prismshade::windows
