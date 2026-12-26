#pragma once

#include "../platform/MSWin32.h"
#include "MSWindowsHost.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace prismshade::windows {

struct WeatherCameraState {
   float right[3] = {1.0f, 0.0f, 0.0f};
   float up[3] = {0.0f, 1.0f, 0.0f};
   float back[3] = {0.0f, 0.0f, 1.0f};
   float position[3] = {0.0f, 0.0f, 0.0f};
   float projX = 1.0f;
   float projY = 1.0f;
   float nearPlane = 0.1f;
   bool valid = false;
};

// Native two-stage D3D11 Weather & Custom Skybox system.
// Stage 1 (apply_pre_fx) runs BEFORE DXR ray tracing and BEFORE user .fx
// shaders so SSR and DXR naturally reflect the custom skybox, sun, snow,
// wet surfaces, and atmospheric fog.
// Stage 2 (apply_post_fx) runs AFTER user .fx shaders (still under Roblox UI)
// so depth-aware 3D snow/rain/sakura particles and volumetric sun bloom stay
// crisp without getting smeared by SSR or covering Roblox UI.
class WeatherSystem {
public:
   WeatherSystem() = default;
   ~WeatherSystem();

   bool initialize(ID3D11Device *device);
   void start_async_compile();
   void invalidate_external_views();
   void reset();

   void set_settings(const OverlayWeatherSettings &settings);
   const OverlayWeatherSettings &settings() const { return settings_; }
   bool active() const;
   bool wants_pre_fx() const;
   bool wants_post_fx() const;

   // Runs Stage 1 (custom skybox + surface snow/wetness + atmospheric fog) in-place on `colourTexture`.
   bool apply_pre_fx(ID3D11Device *device, ID3D11DeviceContext *context,
      ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
      const WeatherCameraState &camera, float timeSeconds, bool syncCompile = false);

   // Runs Stage 2 (depth-aware 3D precipitation + volumetric sun bloom + lightning) in-place on `colourTexture`.
   bool apply_post_fx(ID3D11Device *device, ID3D11DeviceContext *context,
      ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
      const WeatherCameraState &camera, float timeSeconds, bool syncCompile = false);

private:
   bool ensure_shaders(ID3D11Device *device, bool syncCompile);
   bool create_gpu_objects_from_blobs(ID3D11Device *device);
   bool ensure_scratch(ID3D11Device *device, UINT width, UINT height, DXGI_FORMAT format);
   void ensure_custom_skybox(ID3D11Device *device);
   bool load_skybox_image(ID3D11Device *device, const std::string &path);
   bool run_pass(ID3D11Device *device, ID3D11DeviceContext *context,
      ID3D11PixelShader *ps, ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
      const WeatherCameraState &camera, float timeSeconds);
   bool run_particles(ID3D11Device *device, ID3D11DeviceContext *context,
      ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
      const WeatherCameraState &camera, float timeSeconds);

   OverlayWeatherSettings settings_{};
   bool initialized_ = false;
   bool shaderFailed_ = false;

   // Background CPU HLSL compilation so the overlay NEVER freezes when weather kicks in
   std::thread compileThread_;
   std::atomic<bool> compileStarted_{false};
   std::atomic<bool> compileDone_{false};
   std::atomic<bool> compileOk_{false};
   Microsoft::WRL::ComPtr<ID3DBlob> vsBlob_;
   Microsoft::WRL::ComPtr<ID3DBlob> preBlob_;
   Microsoft::WRL::ComPtr<ID3DBlob> postBlob_;
   Microsoft::WRL::ComPtr<ID3DBlob> particleVsBlob_;
   Microsoft::WRL::ComPtr<ID3DBlob> particlePsBlob_;

   Microsoft::WRL::ComPtr<ID3D11VertexShader> quadVS_;
   Microsoft::WRL::ComPtr<ID3D11PixelShader> prePS_;
   Microsoft::WRL::ComPtr<ID3D11PixelShader> postPS_;
   Microsoft::WRL::ComPtr<ID3D11VertexShader> particleVS_;
   Microsoft::WRL::ComPtr<ID3D11PixelShader> particlePS_;
   Microsoft::WRL::ComPtr<ID3D11Buffer> constantBuffer_;
   Microsoft::WRL::ComPtr<ID3D11SamplerState> linearWrapSampler_;
   Microsoft::WRL::ComPtr<ID3D11SamplerState> linearClampSampler_;
   Microsoft::WRL::ComPtr<ID3D11SamplerState> pointClampSampler_;
   Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depthOff_;
   Microsoft::WRL::ComPtr<ID3D11BlendState> blendOpaque_;
   Microsoft::WRL::ComPtr<ID3D11BlendState> blendAlpha_;

   // Scratch copy of colourTexture so we can read colourTexture as SRV and write back cleanly.
   Microsoft::WRL::ComPtr<ID3D11Texture2D> scratchColour_;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> scratchSrv_;
   UINT scratchWidth_ = 0;
   UINT scratchHeight_ = 0;
   DXGI_FORMAT scratchFormat_ = DXGI_FORMAT_UNKNOWN;

   // Cached RTV/SRV for sceneColour and engineDepth so we allocate 0 GPU views per frame!
   ID3D11Texture2D *cachedColourTex_ = nullptr;
   UINT cachedColourWidth_ = 0;
   UINT cachedColourHeight_ = 0;
   DXGI_FORMAT cachedColourFmt_ = DXGI_FORMAT_UNKNOWN;
   Microsoft::WRL::ComPtr<ID3D11RenderTargetView> cachedColourRtv_;
   ID3D11Texture2D *cachedDepthTex_ = nullptr;
   UINT cachedDepthWidth_ = 0;
   UINT cachedDepthHeight_ = 0;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cachedDepthSrv_;

   // Cached custom equirectangular skybox texture.
   std::string loadedSkyboxPath_;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> customSkyboxTex_;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> customSkyboxSrv_;
   bool customSkyboxReady_ = false;
};

} // namespace prismshade::windows
