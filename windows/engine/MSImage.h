#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Decodes a PNG, JPEG, BMP, TGA or PPM into tightly packed RGBA8 rows. Only
// decoding is compiled in. A missing or malformed file returns false and leaves
// `pixels` empty.
bool ms_load_image_rgba8(const std::filesystem::path &path, int &width, int &height,
                         std::vector<uint8_t> &pixels, std::string *errors = nullptr);
