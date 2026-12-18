#pragma once
// PrismShade's own in-client UI layer - no ImGui, no PrismShade menu call.
//
// First slice: the frame wash, the sidebar rail with its five tabs (Effects,
// Statistics, Settings, About, DLSS 5) and the Effects page heading + two rows.
// One vertex shader, one pixel shader, a dynamic vertex buffer of coloured quads,
// and a built-in 3x5 font, so nothing is loaded from disk and nothing in the draw
// path is named ImGui. Enabled by `ui=own` in Session.ini or PRISMSHADE_OWN_UI=1.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>

namespace prismshade::ownui {

struct Vertex { float x, y; std::uint32_t color; };

// 3x5 glyphs: five rows, three bits each, MSB left.
struct Glyph { char ch; std::uint8_t rows[5]; };
static const Glyph kFont[] = {
   {' ', {0,0,0,0,0}}, {'A', {2,5,7,5,5}}, {'B', {6,5,6,5,6}}, {'C', {3,4,4,4,3}},
   {'D', {6,5,5,5,6}}, {'E', {7,4,6,4,7}}, {'F', {7,4,6,4,4}}, {'G', {3,4,5,5,3}},
   {'H', {5,5,7,5,5}}, {'I', {7,2,2,2,7}}, {'L', {4,4,4,4,7}}, {'M', {5,7,7,5,5}},
   {'N', {5,7,7,7,5}}, {'O', {2,5,5,5,2}}, {'P', {6,5,6,4,4}}, {'R', {6,5,6,5,5}},
   {'S', {3,4,2,1,6}}, {'T', {7,2,2,2,2}}, {'U', {5,5,5,5,3}}, {'V', {5,5,5,5,2}},
   {'X', {5,5,2,5,5}}, {'0', {7,5,5,5,7}}, {'1', {2,6,2,2,7}}, {'2', {6,1,2,4,7}},
   {'3', {6,1,2,1,6}}, {'4', {5,5,7,1,1}}, {'5', {7,4,6,1,6}}, {'6', {3,4,7,5,7}},
   {'7', {7,1,2,2,2}}, {'8', {7,5,7,5,7}}, {'9', {7,5,7,1,6}},
};

struct Batch {
   static constexpr int kCap = 24000;
   Vertex v[kCap];
   int n = 0;

   static std::uint32_t rgba(int r, int g, int b, int a = 255)
   {
      return static_cast<std::uint32_t>((a << 24) | (b << 16) | (g << 8) | r);
   }
   void quad(float x, float y, float w, float h, std::uint32_t c)
   {
      if (n + 6 > kCap) return;
      v[n++] = {x, y, c}; v[n++] = {x + w, y, c}; v[n++] = {x + w, y + h, c};
      v[n++] = {x, y, c}; v[n++] = {x + w, y + h, c}; v[n++] = {x, y + h, c};
   }
   void rect(float x, float y, float w, float h, std::uint32_t c, int thickness)
   {
      quad(x, y, w, static_cast<float>(thickness), c);
      quad(x, y + h - thickness, w, static_cast<float>(thickness), c);
      quad(x, y, static_cast<float>(thickness), h, c);
      quad(x + w - thickness, y, static_cast<float>(thickness), h, c);
   }
   const Glyph *glyph(char ch)
   {
      if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
      for (const Glyph &g : kFont) if (g.ch == ch) return &g;
      return &kFont[0];
   }
   void text(float x, float y, float scale, const char *s, std::uint32_t c)
   {
      for (; *s; ++s) {
         const Glyph *g = glyph(*s);
         for (int row = 0; row < 5; ++row) {
            for (int col = 0; col < 3; ++col) {
               if (g->rows[row] & (4 >> col)) quad(x + col * scale, y + row * scale, scale, scale, c);
            }
         }
         x += scale * 4.0f;
      }
   }
};

class Surface {
public:
   bool begin(ID3D11Device *device)
   {
      if (!device) return false;
      if (!shader_) {
         static const char *vs = R"(
struct V { float2 pos : POSITION; float4 col : COLOR; };
struct P { float4 pos : SV_Position; float4 col : COLOR; };
P main(V i) { P o; o.pos = float4(i.pos.x * 2.0 - 1.0, 1.0 - i.pos.y * 2.0, 0.0, 1.0); o.col = i.col; return o; }
)";
         static const char *ps = R"(
struct P { float4 pos : SV_Position; float4 col : COLOR; };
float4 main(P i) : SV_Target { return i.col; }
)";
         ID3DBlob *vb = nullptr, *pb = nullptr, *err = nullptr;
         if (FAILED(D3DCompile(vs, strlen(vs), "ps-ownui-vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vb, &err))) {
            if (err) err->Release();
            return false;
         }
         if (FAILED(D3DCompile(ps, strlen(ps), "ps-ownui-ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &pb, &err))) {
            vb->Release(); if (err) err->Release();
            return false;
         }
         ID3D11VertexShader *v = nullptr;
         ID3D11PixelShader *p = nullptr;
         D3D11_INPUT_ELEMENT_DESC layout[2] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
         };
         const bool ok = SUCCEEDED(device->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &v))
            && SUCCEEDED(device->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &p))
            && SUCCEEDED(device->CreateInputLayout(layout, 2, vb->GetBufferPointer(), vb->GetBufferSize(), &layout_));
         if (ok) { shader_ = v; pixel_ = p; }
         vb->Release(); pb->Release();
         if (!ok) return false;
      }
      if (!buffer_) {
         D3D11_BUFFER_DESC bd{};
         bd.ByteWidth = sizeof(Batch::v);
         bd.Usage = D3D11_USAGE_DYNAMIC;
         bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
         bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
         if (FAILED(device->CreateBuffer(&bd, nullptr, &buffer_))) return false;
      }
      return true;
   }

   void release()
   {
      if (shader_) { shader_->Release(); shader_ = nullptr; }
      if (pixel_) { pixel_->Release(); pixel_ = nullptr; }
      if (layout_) { layout_->Release(); layout_ = nullptr; }
      if (buffer_) { buffer_->Release(); buffer_ = nullptr; }
   }

   // Paints the frame onto whatever render target is bound by the caller.
   bool paint(ID3D11DeviceContext *context, int width, int height, int tab)
   {
      if (!context || !shader_ || !buffer_ || width <= 0 || height <= 0) return false;
      Batch b;
      const float W = static_cast<float>(width), H = static_cast<float>(height);
      // Wash: 32 vertical bands from the accent-tinted top to near black.
      for (int i = 0; i < 32; ++i) {
         const float t = i / 31.0f;
         const int r = static_cast<int>(92 + (24 - 92) * t);
         const int g = static_cast<int>(58 + (12 - 58) * t);
         const int bl = static_cast<int>(58 + (14 - 58) * t);
         b.quad(0, H * i / 32.0f, W, H / 32.0f + 1.0f, Batch::rgba(r, g, bl));
      }
      const float pad = H * 0.02f;
      const float railW = W * 0.17f;
      const float bandH = H * 0.052f;
      const std::uint32_t ink = Batch::rgba(244, 231, 230);
      const std::uint32_t dim = Batch::rgba(201, 168, 167);
      const std::uint32_t accent = Batch::rgba(240, 163, 163);
      const std::uint32_t panel = Batch::rgba(52, 28, 30);

      // Sidebar rail.
      b.quad(pad, pad, railW, H - pad * 2, Batch::rgba(44, 22, 24));
      b.text(pad + railW * 0.12f, pad + bandH * 0.4f, H * 0.004f, "PRISMSHADE", ink);
      const char *tabs[] = {"EFFECTS", "STATISTICS", "SETTINGS", "ABOUT", "DLSS 5"};
      for (int i = 0; i < 5; ++i) {
         const float y = pad + bandH * (2.0f + i * 1.15f);
         if (i == tab) {
            b.quad(pad + railW * 0.08f, y - 4, railW * 0.84f, bandH * 0.85f, Batch::rgba(240, 163, 163, 60));
            b.quad(pad + railW * 0.08f, y - 4, 3, bandH * 0.85f, accent);
         }
         b.text(pad + railW * 0.22f, y, H * 0.0036f, tabs[i], i == tab ? ink : dim);
      }

      // Main pane: heading + two effect rows (the Effects page).
      const float x = pad * 2 + railW;
      b.text(x, pad + bandH * 0.8f, H * 0.0062f, "EFFECTS", ink);
      b.quad(x, pad + bandH * 1.9f, W - x - pad, 1, Batch::rgba(240, 163, 163, 90));
      const char *rows[] = {"SOFT GRADE", "QUIET VIGNETTE"};
      for (int i = 0; i < 2; ++i) {
         const float y = pad + bandH * (3.2f + i * 1.3f);
         b.quad(x, y - 6, W - x - pad * 1.5f, bandH, panel);
         b.quad(x + pad * 0.6f, y - 2, bandH * 0.55f, bandH * 0.55f, accent);
         b.text(x + pad * 2.2f, y, H * 0.0034f, rows[i], ink);
      }

      D3D11_MAPPED_SUBRESOURCE mapped{};
      if (FAILED(context->Map(buffer_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
      memcpy(mapped.pData, b.v, static_cast<size_t>(b.n) * sizeof(Vertex));
      context->Unmap(buffer_, 0);

      D3D11_VIEWPORT vp{0, 0, W, H, 0, 1};
      context->RSSetViewports(1, &vp);
      const UINT stride = sizeof(Vertex), offset = 0;
      ID3D11Buffer *buf = buffer_;
      context->IASetInputLayout(layout_);
      context->IASetVertexBuffers(0, 1, &buf, &stride, &offset);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      context->VSSetShader(shader_, nullptr, 0);
      context->PSSetShader(pixel_, nullptr, 0);
      // Plain colour: alpha is painted, not blended, so the wash covers the scene.
      context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
      context->Draw(b.n, 0);
      return true;
   }

private:
   ID3D11VertexShader *shader_ = nullptr;
   ID3D11PixelShader *pixel_ = nullptr;
   ID3D11InputLayout *layout_ = nullptr;
   ID3D11Buffer *buffer_ = nullptr;
};

inline bool enabled_by_session(const wchar_t *modulePath)
{
   wchar_t path[MAX_PATH]{};
   wcsncpy_s(path, modulePath, _TRUNCATE);
   if (wchar_t *slash = wcsrchr(path, L'\\')) *slash = 0;
   wcscat_s(path, L"\\Session.ini");
   HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) return false;
   char text[512]{};
   DWORD got = 0;
   const BOOL read = ReadFile(file, text, sizeof(text) - 1, &got, nullptr);
   CloseHandle(file);
   return read && strstr(text, "ui=own") != nullptr;
}

} // namespace prismshade::ownui
