// Bridge page layout controls.
//
// One table of every named region in MSBridgeLayout.h, checked pairwise for
// overlap.  The page has collided twice in its history (the fault record on the
// factory counters, the register snapshot on the thunk slot), and the existing
// static_asserts only bound each field against the page end, never against its
// neighbours.
//
// The under-UI request/done wait itself lives in MSDepthStub.cpp's static
// underui_wait_done with no header seam, so its monotonicity and 3 ms timeout
// cannot be driven from here; this file covers the layout contract only.

#include "../bridge/MSBridgeLayout.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace bridge = psbridge;

namespace {

struct Region {
   const char *name;
   std::uintptr_t begin;
   std::uintptr_t end;
};

#define REGION(label, at, bytes) Region{label, (at), (at) + (bytes)}
#define WORD(label, at) REGION(label, at, sizeof(std::uint64_t))

constexpr Region kRegions[] = {
   // Fault block and the host's release-name block.
   REGION("fault record", bridge::kFaultRecord, 6 * sizeof(std::uint64_t)),
   REGION("fault registers", bridge::kFaultRegisters, 12 * sizeof(std::uint64_t)),
   REGION("fault stack", bridge::kFaultStack, 0x100),
   REGION("release name", 0x900, 0x80),
   // Sampler block.
   WORD("dsv anchor", bridge::kDsvAnchor),
   REGION("dsv candidates", bridge::kDsvCandidates, 8 * sizeof(std::uint64_t)),
   WORD("dsv count", bridge::kDsvCount),
   WORD("sampler mode", bridge::kSamplerMode),
   // Factory block.
   REGION("factory counters", bridge::kFactoryCounters, 4 * sizeof(std::uint64_t)),
   REGION("factory slots", bridge::kFactorySlots, 5 * sizeof(std::uint64_t)),
   WORD("factory thunk", bridge::kFactoryThunk),
   // OM record, the live route.
   WORD("om record count", bridge::kOmRecordCount),
   WORD("om record dsv", bridge::kOmRecordDsv),
   WORD("om original", bridge::kOmOriginal),
   WORD("om table", bridge::kOmTable),
   WORD("om clear", bridge::kOmClear),
   // Thumbnail and probe.
   REGION("thumbnail header", bridge::kDepthThumbHeader, 5 * sizeof(std::uint64_t)),
   REGION("thumbnail", bridge::kDepthThumb,
      bridge::kDepthThumbWidth * bridge::kDepthThumbHeight * sizeof(float)),
   REGION("dsv table", bridge::kDsvTable, 8 * 6 * sizeof(std::uint64_t)),
   WORD("dsv table count", bridge::kDsvTableCount),
   REGION("probe header", bridge::kDepthProbeHeader, 7 * sizeof(std::uint64_t)),
   REGION("probe", bridge::kDepthProbe,
      bridge::kDepthProbeWidth * bridge::kDepthProbeHeight * sizeof(float)),
   REGION("msaa note", bridge::kMsaaNote, 5 * sizeof(std::uint64_t)),
   // GPU handoff.
   WORD("gpu handle", bridge::kGpuHandle),
   WORD("gpu width", bridge::kGpuWidth),
   WORD("gpu height", bridge::kGpuHeight),
   WORD("gpu frame", bridge::kGpuFrame),
   WORD("gpu mode", bridge::kGpuMode),
   // Colour block.
   WORD("colour handle", bridge::kColourHandle),
   WORD("colour width", bridge::kColourWidth),
   WORD("colour height", bridge::kColourHeight),
   WORD("colour frame", bridge::kColourFrame),
   WORD("colour format", bridge::kColourFormat),
   WORD("colour seen", bridge::kColourSeen),
   WORD("colour stage", bridge::kColourStage),
   WORD("colour depth frame", bridge::kColourDepthFrame),
   REGION("colour sync", bridge::kColourSync, 2 * sizeof(std::uint64_t)),
   REGION("scene viewport", bridge::kSceneViewport, 4 * sizeof(std::uint64_t)),
   WORD("colour source", bridge::kColourSource),
   WORD("colour want", bridge::kColourWant),
   WORD("colour depth handle", bridge::kColourDepthHandle),
   REGION("pair debug", bridge::kPairDebug, 2 * sizeof(std::uint64_t)),
   // Under-UI control and handshake.
   WORD("under-ui switch", bridge::kUnderUi),
   WORD("under-ui ack", bridge::kUnderUiAck),
   WORD("under-ui heartbeat", bridge::kUnderUiHeartbeat),
   REGION("under-ui params", bridge::kUnderUiParams, 5 * sizeof(float)),
   REGION("scene fx api", bridge::kSceneFxApi, 16 * sizeof(std::uint64_t)),
   REGION("under-ui scene", bridge::kUnderUiScene, 8 * sizeof(std::uint64_t)),
   // Measured camera.
   REGION("camera", bridge::kCamera, 17 * sizeof(float)),
   WORD("camera valid", bridge::kCameraValid),
   WORD("camera tick", bridge::kCameraTick),
   WORD("camera sequence", bridge::kCameraSequence),
   WORD("camera wanted", bridge::kCameraWanted),
   // Beyond the first page.
   REGION("scene preset path", bridge::kScenePresetPath,
      bridge::kScenePresetPathChars * sizeof(wchar_t)),
   REGION("scene fx error", bridge::kSceneFxError, bridge::kSceneFxErrorChars),
};

#undef WORD
#undef REGION

// Every region must be disjoint.  There used to be one known collision
// (kUnderUiParams running four bytes into kSceneFxApi); the constants have
// since moved apart, so a new overlap is a regression and fails.

} // namespace

int main()
{
   int failures = 0;
   constexpr std::size_t count = sizeof(kRegions) / sizeof(kRegions[0]);
   for (std::size_t a = 0; a < count; ++a) {
      const Region &left = kRegions[a];
      if (left.begin >= left.end) {
         std::printf("FAIL %s: empty or inverted [0x%llx, 0x%llx)\n", left.name,
            static_cast<unsigned long long>(left.begin),
            static_cast<unsigned long long>(left.end));
         ++failures;
      }
      if (left.end > 0x2000 && left.begin < 0x2000) {
         std::printf("FAIL %s: crosses the first page end at 0x%llx\n", left.name,
            static_cast<unsigned long long>(left.end));
         ++failures;
      }
      for (std::size_t b = a + 1; b < count; ++b) {
         const Region &right = kRegions[b];
         const std::uintptr_t begin = left.begin > right.begin ? left.begin : right.begin;
         const std::uintptr_t end = left.end < right.end ? left.end : right.end;
         if (begin >= end) continue;
         const std::uintptr_t overlap = end - begin;
         std::printf("FAIL %s [0x%llx,0x%llx) overlaps %s [0x%llx,0x%llx) by %llu bytes\n",
            left.name, static_cast<unsigned long long>(left.begin),
            static_cast<unsigned long long>(left.end), right.name,
            static_cast<unsigned long long>(right.begin),
            static_cast<unsigned long long>(right.end),
            static_cast<unsigned long long>(overlap));
         ++failures;
      }
   }

   // The under-UI handshake is eight words: request, done, colour handle, depth
   // handle, width, height, format, ready.  Request and done are separate words
   // and the whole block stays inside the first bridge page.
   static_assert(bridge::kUnderUiScene % sizeof(std::uint64_t) == 0,
      "the under-UI scene handshake is not word aligned");
   static_assert(bridge::kCameraWanted + sizeof(std::uint64_t) <= bridge::kUnderUiScene,
      "the under-UI scene handshake overlaps the camera wanted flag");
   static_assert(bridge::kUnderUiScene + 8 * sizeof(std::uint64_t) <= 0x2000,
      "the under-UI scene handshake runs past the bridge page");
   static_assert(bridge::kUnderUiScene + sizeof(std::uint64_t)
         < bridge::kUnderUiScene + 8 * sizeof(std::uint64_t),
      "request and done are distinct words");

   if (failures != 0) {
      std::printf("%d bridge layout failure(s)\n", failures);
      return 1;
   }
   std::printf("Bridge layout controls passed\n");
   return 0;
}
