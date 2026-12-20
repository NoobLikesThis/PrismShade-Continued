#include "MSRecording.h"

#include <cstring>

namespace prismshade::windows::recording {
namespace {

constexpr std::uint8_t kMagic[8] = {'P', 'S', 'C', 'A', 'P', 'T', '0', '1'};
constexpr std::uint32_t kVersion = 1;
constexpr std::uint32_t kSizeLimit = 64u * 1024u * 1024u;

bool put(std::FILE *file, const void *bytes, std::size_t size)
{
   return size == 0 || std::fwrite(bytes, 1, size, file) == size;
}

bool get(std::FILE *file, void *bytes, std::size_t size)
{
   return std::fread(bytes, 1, size, file) == size;
}

} // namespace

bool write_header(std::FILE *file, const Header &header)
{
   if (file == nullptr) return false;
   std::uint32_t version = kVersion;
   return put(file, kMagic, sizeof(kMagic)) && put(file, &version, sizeof(version))
      && put(file, &header.frameWidth, sizeof(header.frameWidth))
      && put(file, &header.frameHeight, sizeof(header.frameHeight))
      && put(file, &header.depthWidth, sizeof(header.depthWidth))
      && put(file, &header.depthHeight, sizeof(header.depthHeight)) && std::fflush(file) == 0;
}

bool read_header(std::FILE *file, Header &header)
{
   if (file == nullptr) return false;
   std::uint8_t magic[sizeof(kMagic)]{};
   std::uint32_t version = 0;
   if (!get(file, magic, sizeof(magic)) || std::memcmp(magic, kMagic, sizeof(kMagic)) != 0) return false;
   if (!get(file, &version, sizeof(version)) || version != kVersion) return false;
   return get(file, &header.frameWidth, sizeof(header.frameWidth))
      && get(file, &header.frameHeight, sizeof(header.frameHeight))
      && get(file, &header.depthWidth, sizeof(header.depthWidth))
      && get(file, &header.depthHeight, sizeof(header.depthHeight));
}

bool write_frame(std::FILE *file, const FrameRecord &frame, const std::uint8_t *encoded, std::uint32_t size)
{
   if (file == nullptr || (encoded == nullptr && size != 0)) return false;
   // A size that cannot belong to a depth frame is a refused order, not a truncated
   // file: a reader must never be handed a length it cannot trust.
   if (size > kSizeLimit) return false;
   return put(file, &frame.index, sizeof(frame.index)) && put(file, &frame.ptsMicroseconds, sizeof(frame.ptsMicroseconds))
      && put(file, &size, sizeof(size)) && put(file, encoded, size);
}

int read_frame(std::FILE *file, FrameRecord &frame, std::vector<std::uint8_t> &encoded)
{
   if (file == nullptr) return 0;
   // A clean end is zero bytes at EOF.  A partial index is a record cut short,
   // which is an error even though the read also hit EOF.
   const std::size_t indexBytes = std::fread(&frame.index, 1, sizeof(frame.index), file);
   if (indexBytes != sizeof(frame.index)) return indexBytes == 0 && std::feof(file) != 0 ? 0 : -1;
   if (std::fread(&frame.ptsMicroseconds, sizeof(frame.ptsMicroseconds), 1, file) != 1) return -1;
   std::uint32_t size = 0;
   if (std::fread(&size, sizeof(size), 1, file) != 1) return -1;
   if (size > kSizeLimit) return -1;
   encoded.resize(size);
   if (size != 0 && std::fread(encoded.data(), 1, size, file) != size) return -1;
   return 1;
}

} // namespace prismshade::windows::recording
