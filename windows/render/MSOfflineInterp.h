#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>

namespace prismshade::windows {

// GPU pyramidal optical-flow + bidirectional occlusion-aware frame interpolator
// for offline video rendering (2x / 3x / 4x). Runs directly on D3D11 compute
// shaders with zero external dependencies or temporary files.
class OfflineInterpolator {
public:
   static constexpr std::size_t kLevels = 4;

   bool initialize(ID3D11Device *device, ID3D11DeviceContext *context,
      std::uint32_t width, std::uint32_t height, std::string &problem);
   void shutdown();

   // Uploads the latest rendered BGRA frame and shifts the previous frame back.
   // Returns true once at least two frames have been uploaded (ready to interpolate).
   bool push_frame(const std::uint8_t *bgraPixels);

   // Computes bidirectional pyramidal optical flow between the previous and current
   // frames. Call once per real-frame pair before calling interpolate() for each
   // intermediate t in (0, 1).
   void compute_flow();

   // Generates an intermediate BGRA frame at blend factor t in (0, 1) (e.g. 0.5
   // for 2x; 1/3 and 2/3 for 3x; 1/4, 2/4, 3/4 for 4x) and reads it back into
   // outBgraPixels (must be width * height * 4 bytes).
   bool interpolate(float t, std::uint8_t *outBgraPixels);

   bool ready() const { return initialized_ && frameCount_ >= 2; }

private:
   struct Level {
      std::uint32_t width = 0;
      std::uint32_t height = 0;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> luma[2];
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> lumaSrv[2];
      Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> lumaUav[2];
      Microsoft::WRL::ComPtr<ID3D11Texture2D> flow01[2];
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> flow01Srv[2];
      Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> flow01Uav[2];
      Microsoft::WRL::ComPtr<ID3D11Texture2D> flow10[2];
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> flow10Srv[2];
      Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> flow10Uav[2];
   };

   void build_pyramid(std::uint32_t slot);
   void solve_direction(std::uint32_t srcSlot, std::uint32_t dstSlot, bool forward);
   void update_constants(std::uint32_t width, std::uint32_t height, float param0, float param1);

   ID3D11Device *device_ = nullptr;
   ID3D11DeviceContext *context_ = nullptr;
   std::uint32_t width_ = 0;
   std::uint32_t height_ = 0;
   std::uint32_t currentSlot_ = 0;
   std::uint64_t frameCount_ = 0;
   bool initialized_ = false;

   Microsoft::WRL::ComPtr<ID3D11Texture2D> colorTex_[2];
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> colorSrv_[2];
   Microsoft::WRL::ComPtr<ID3D11Texture2D> outputTex_;
   Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outputUav_;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingTex_;
   Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
   Microsoft::WRL::ComPtr<ID3D11SamplerState> linearSampler_;

   Microsoft::WRL::ComPtr<ID3D11ComputeShader> csLuma_;
   Microsoft::WRL::ComPtr<ID3D11ComputeShader> csDownsample_;
   Microsoft::WRL::ComPtr<ID3D11ComputeShader> csFlowRefine_;
   Microsoft::WRL::ComPtr<ID3D11ComputeShader> csFlowSmooth_;
   Microsoft::WRL::ComPtr<ID3D11ComputeShader> csWarp_;

   std::array<Level, kLevels> levels_{};
};

} // namespace prismshade::windows
