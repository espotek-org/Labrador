#pragma once

// What the updater trusts. The place updates come from is NOT trusted: the
// manifest there is signed in CI with an Ed25519 key whose public half is in
// the app, and it carries the SHA-512 of every installer. Nothing is installed
// before both checks pass, so somebody who can change the release can withhold
// updates but not ship code.
//
// The format (packaging/update-manifest.sh writes it):
//
//     labrador-update 1
//     commit <40 hex>
//     time <the commit's time, Unix seconds>
//     version <2.0.N>
//     <128 hex SHA-512>  <file name>       (sha512sum's output, 1+ lines)
//     signature <128 hex>
//
// The signature covers every byte before its own line. The time is what makes
// an older manifest harmless: the app only offers builds newer than itself.

#include <cstdint>
#include <map>
#include <string>

namespace update
{

struct Manifest
{
    std::string commit;
    int64_t time = 0;
    std::string version;
    std::map<std::string, std::string> sha512; // file name -> 128 hex characters
};

// Authenticates and parses a manifest. Throws std::runtime_error on a bad
// signature or any malformed line.
Manifest parseSignedManifest(const std::string& text, const std::string& public_key_hex);

// Throws unless the file at `path` (UTF-8) is the one the manifest lists as `asset`.
void requireAsset(const Manifest& manifest, const std::string& asset, const std::string& path);

} // namespace update
