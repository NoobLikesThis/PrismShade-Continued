#include "MSImage.h"

#include <cstdint>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_ONLY_TGA
#define STBI_ONLY_PNM
#define STBI_WINDOWS_UTF8
#include "stb_image.h"

namespace {

// D3D11's largest allowed 2D texture side and a memory budget for the decoded
// RGBA8 copy (256 MiB). stb_image alone allows a 16384x16384 image to allocate
// a gigabyte before the device rejects it.
constexpr int kMaxImageDimension = 16384;
constexpr std::int64_t kMaxImagePixels = 64ll * 1024ll * 1024ll;

}  // namespace

bool ms_load_image_rgba8(const std::filesystem::path &path, int &width, int &height,
                         std::vector<uint8_t> &pixels, std::string *errors) {
   width = 0;
   height = 0;
   pixels.clear();

   // stb_image opens UTF-8 paths on Windows only when STBI_WINDOWS_UTF8 is
   // defined; path.string() silently breaks textures under non-ASCII folders.
   const std::string utf8_path = path.u8string();
   int info_width = 0;
   int info_height = 0;
   int info_channels = 0;

   if (!stbi_info(utf8_path.c_str(), &info_width, &info_height, &info_channels)) {
      if (errors != nullptr) {
         const char *reason = stbi_failure_reason();

         *errors = "could not load '" + utf8_path + "': " + (reason == nullptr ? "unknown error" : reason);
      }

      return false;
   }

   if (info_width <= 0 || info_height <= 0 || info_width > kMaxImageDimension
       || info_height > kMaxImageDimension
       || static_cast<std::int64_t>(info_width) * static_cast<std::int64_t>(info_height) > kMaxImagePixels) {
      if (errors != nullptr) {
         *errors = "image '" + utf8_path + "' is too large (" + std::to_string(info_width) + "x"
            + std::to_string(info_height) + ")";
      }

      return false;
   }

   int channels = 0;
   unsigned char *loaded = stbi_load(utf8_path.c_str(), &width, &height, &channels, 4);

   if (loaded == nullptr) {
      if (errors != nullptr) {
         const char *reason = stbi_failure_reason();

         *errors = "could not load '" + utf8_path + "': " + (reason == nullptr ? "unknown error" : reason);
      }

      width = 0;
      height = 0;

      return false;
   }

   if (width <= 0 || height <= 0 || width > kMaxImageDimension || height > kMaxImageDimension
       || static_cast<std::int64_t>(width) * static_cast<std::int64_t>(height) > kMaxImagePixels) {
      stbi_image_free(loaded);
      width = 0;
      height = 0;

      if (errors != nullptr) {
         *errors = "image '" + utf8_path + "' exceeds the texture size limit";
      }

      return false;
   }

   pixels.assign(loaded, loaded + static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
   stbi_image_free(loaded);

   return true;
}
