#include "MSImage.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_ONLY_TGA
#define STBI_ONLY_PNM
#include "stb_image.h"

bool ms_load_image_rgba8(const std::filesystem::path &path, int &width, int &height,
                         std::vector<uint8_t> &pixels, std::string *errors) {
   width = 0;
   height = 0;
   pixels.clear();

   int channels = 0;
   unsigned char *loaded = stbi_load(path.string().c_str(), &width, &height, &channels, 4);

   if (loaded == nullptr) {
      if (errors != nullptr) {
         const char *reason = stbi_failure_reason();

         *errors = "could not load '" + path.string() + "': " + (reason == nullptr ? "unknown error" : reason);
      }

      width = 0;
      height = 0;

      return false;
   }

   pixels.assign(loaded, loaded + static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
   stbi_image_free(loaded);

   return true;
}
