#include "MSInteropPresenter.h"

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
cbuffer Flags : register(b0) {
   // x = MV debug mode, y = camera reset, z = valid paired depth, w = flow amplify.
   float4 flags;
};
float4 vs(uint id : SV_VertexID) : SV_Position {
   float2 uv = float2((id << 1) & 2, id & 2);
   return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps(float4 position : SV_Position) : SV_Target {
   int2 pixel = int2(position.xy);
   float3 colour = scene.Load(int3(pixel, 0)).rgb;
   float4 overlay = ui.Load(int3(pixel, 0));
   float3 finalColour = colour;
   if (flags.x > 0.5f) {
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
      float2 scaled = clamp(mv * flags.w, -1.0f, 1.0f);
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
   // The UI target is premultiplied by ImGui's source-alpha blend into a
   // transparent cleared texture, so the standard over operator applies. The
   // menu stays visible in MV debug mode too.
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
      if (!try_backend(create_dlssg_backend(pluginDirectory), &fallbackReason_)) {
         std::string passError;
         if (!try_backend(create_passthrough_backend(), &passError)) {
            fail(passError.empty() ? "D3D12 passthrough backend creation failed" : passError);
            shutdown();
            return report();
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
          nullptr, nullptr, "vs", "vs_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0,
          vertexBlob.GetAddressOf(), errors.GetAddressOf()))
       || FAILED(D3DCompile(kCompositeSource, std::strlen(kCompositeSource), "PrismShade interop presenter",
          nullptr, nullptr, "ps", "ps_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0,
          pixelBlob.GetAddressOf(), errors.ReleaseAndGetAddressOf()))) {
      return fail("D3D11 shader compilation for the D3D12 composite failed");
   }

   D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
   srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
   srvHeapDesc.NumDescriptors = static_cast<UINT>(kSlots * 4);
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
   D3D12_ROOT_SIGNATURE_DESC signatureDesc{};
   signatureDesc.NumParameters = 2;
   signatureDesc.pParameters = parameters;
   signatureDesc.NumStaticSamplers = 0;
   signatureDesc.pStaticSamplers = nullptr;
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
   }
   nextSlot_ = 0;
   currentSlot_ = -1;
   return true;
}

void InteropPresenter::release_ring()
{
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
      if (!wait_cpu(slot.d12Done.Get(), slot.counter)) return false;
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
      fail(text);
      shutdown();
      return false;
   }
   width_ = width;
   height_ = height;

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
   if (slot.counter != 0) {
      // Queue the wait on the D3D11 context so the GPU blocks only if D3D12 is
      // still reading this slot; the overlay thread is never stalled on it.
      if (FAILED(context4_->Wait(slot.d12Done11.Get(), slot.counter))) {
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
   if (FAILED(resetAllocator)) return resetAllocator;
   const HRESULT resetList = slot.list->Reset(slot.allocator.Get(), pipeline_.Get());
   if (FAILED(resetList)) return resetList;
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
   fgInput.width = width_;
   fgInput.height = height_;
   fgInput.newColour = params.newColour;
   fgInput.hasDepth = params.hasDepth;
   fgInput.mvDebug = mvDebug_;
   fgInput.menuOpen = params.menuOpen;
   fgInput.frameGenEnabled = params.frameGenEnabled;
   fgInput.numFramesToGenerate = params.numFramesToGenerate;
   fgInput.mvFrame = params.mvFrame;
   fgInput.currentCamera = params.currentCamera;
   fgInput.previousCamera = params.previousCamera;
   fgInput.hasPreviousCamera = params.hasPreviousCamera;
   if (backend_) {
      keepResourcesInPsrAcrossPresent = backend_->prepare_present(fgInput, forceNoVsync);
   }

   D3D12_RESOURCE_BARRIER before[5] = {
      transition_barrier(slot.colour.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
      transition_barrier(slot.ui.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
      transition_barrier(slot.mv.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
      transition_barrier(slot.depth.Get(), D3D12_RESOURCE_STATE_COMMON,
         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
      transition_barrier(backbuffers_[backbufferIndex].Get(), D3D12_RESOURCE_STATE_PRESENT,
         D3D12_RESOURCE_STATE_RENDER_TARGET),
   };
   list->ResourceBarrier(5, before);

   ID3D12DescriptorHeap *heaps[] = {srvHeap_.Get()};
   list->SetDescriptorHeaps(1, heaps);
   list->SetGraphicsRootSignature(root_.Get());
   D3D12_GPU_DESCRIPTOR_HANDLE table = srvHeap_->GetGPUDescriptorHandleForHeapStart();
   table.ptr += static_cast<UINT64>(slotIndex * 4) * srvSize_;
   list->SetGraphicsRootDescriptorTable(0, table);
   const float flags[4] = {mvDebug_ ? 1.0f : 0.0f, params.reset ? 1.0f : 0.0f,
      params.hasDepth ? 1.0f : 0.0f, 10.0f};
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

   if (backend_) {
      backend_->record_pre_present(list, fgInput);
   }

   if (keepResourcesInPsrAcrossPresent) {
      D3D12_RESOURCE_BARRIER bbPresent = transition_barrier(
         backbuffers_[backbufferIndex].Get(),
         D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
      list->ResourceBarrier(1, &bbPresent);
   } else {
      D3D12_RESOURCE_BARRIER after[5] = {
         transition_barrier(backbuffers_[backbufferIndex].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PRESENT),
         transition_barrier(slot.colour.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
         transition_barrier(slot.ui.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
         transition_barrier(slot.mv.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
         transition_barrier(slot.depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
      };
      list->ResourceBarrier(5, after);
   }
   const HRESULT closed = list->Close();
   if (FAILED(closed)) return closed;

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
         D3D12_RESOURCE_BARRIER postAfter[4] = {
            transition_barrier(slot.colour.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_COMMON),
            transition_barrier(slot.ui.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_COMMON),
            transition_barrier(slot.mv.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_COMMON),
            transition_barrier(slot.depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_COMMON),
         };
         slot.postList->ResourceBarrier(4, postAfter);
         if (SUCCEEDED(slot.postList->Close())) {
            ID3D12CommandList *postLists[] = {slot.postList.Get()};
            queue_->ExecuteCommandLists(1, postLists);
         }
      }
   }

   const HRESULT fenceSignal = queue_->Signal(slot.d12Done.Get(), slot.counter);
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

}  // namespace prismshade::windows
