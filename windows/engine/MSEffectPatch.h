#pragma once

#include <cstddef>

// In-memory effect source patching (ported from PrismShade macOS MSEffectPatch).
//
// Matches upstream community .fx files by SHA-256 and applies verified engine
// patches in memory before preprocessing — community shader files on disk are
// never edited.

enum MSEffectPatchResult {
   MS_EFFECT_PATCH_NONE = 0,
   MS_EFFECT_PATCH_APPLIED = 1,
   MS_EFFECT_PATCH_PRESENT = 2,
};

struct MSEffectPatchRecord {
   const char *effect_name;
   const char *upstream_sha256;
   const char *patched_sha256;
   const unsigned char *patch;
   std::size_t patch_length;
};

void ms_effect_sha256_hex(const unsigned char *data, std::size_t length, char hex[65]);

unsigned char *ms_effect_apply_patch(const unsigned char *source, std::size_t source_length,
                                     const unsigned char *patch, std::size_t patch_length,
                                     std::size_t *out_length);

// Checks `source` against the embedded patch table (including CRLF->LF
// normalization when a file was saved with Windows line endings). On
// MS_EFFECT_PATCH_APPLIED, `*patched` receives a malloc-allocated buffer the
// caller must free().
MSEffectPatchResult ms_effect_patch(const unsigned char *source, std::size_t source_length,
                                    unsigned char **patched, std::size_t *patched_length);

const MSEffectPatchRecord *ms_effect_patch_records(std::size_t *count);
