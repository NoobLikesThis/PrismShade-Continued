#pragma once

#include <filesystem>
#include <string>

// Log encryption for the distribution build.
//
// A build carries one key, baked in at configure time, and every log the previous
// session wrote is encrypted with it at start-up. The same key is compiled into
// PrismShade-LogView.exe, which ships beside the installer so a log can still be
// read back. A different build generates a different key, so a viewer from one
// build reads only its own logs.
namespace prismshade::logging {

// True when this build was given a key. Development builds have none and leave
// their logs as plain text.
bool available();

// Encrypts `source` into `target`. Both are ordinary files; the result carries a
// small header so a wrong build's viewer refuses it rather than printing noise.
bool encrypt_file(const std::filesystem::path &source, const std::filesystem::path &target);

// Decrypts `source` into `text`. Returns false on a wrong key, a wrong file or a
// damaged header.
bool decrypt_file(const std::filesystem::path &source, std::string &text);

// Encrypts every *.log under `folder` into a .plog beside it and deletes the
// plain file. ReShade.log included. Returns how many files were sealed.
unsigned encrypt_previous(const std::filesystem::path &folder);

}
