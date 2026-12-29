#pragma once

#include "../platform/MSWin32.h"

#include <d3d11.h>
#include <cstdint>

namespace prismshade::windows {

bool color_publisher_start();
void color_publisher_stop();
void export_color(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *source, std::uint64_t frameIndex, std::uint64_t capturedMilliseconds);

}
