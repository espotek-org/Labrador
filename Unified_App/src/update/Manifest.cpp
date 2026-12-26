// See Manifest.h. Ported from the 56 Controller Tester's src/update_verify.cpp.

#include "update/Manifest.h"

#include <SDL3/SDL.h>

#include <cstdlib>
#include <sstream>
#include <stdexcept>
#include <vector>

extern "C" {
#include "monocypher-ed25519.h"
}

namespace update
{

namespace
{

constexpr const char* kSignaturePrefix = "signature ";

bool isLowerHex(const std::string& s, size_t len)
{
    if (s.size() != len)
        return false;
    for (const char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    return true;
}

std::vector<uint8_t> unhex(const std::string& s, size_t bytes, const char* what)
{
    if (!isLowerHex(s, bytes * 2))
        throw std::runtime_error(std::string(what) + " is not " + std::to_string(bytes * 2) + " hex characters");
    const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    std::vector<uint8_t> out(bytes);
    for (size_t i = 0; i < bytes; i++)
        out[i] = (uint8_t)(nibble(s[2 * i]) << 4 | nibble(s[2 * i + 1]));
    return out;
}

std::string fileSha512(const std::string& path)
{
    SDL_IOStream* f = SDL_IOFromFile(path.c_str(), "rb");
    if (!f)
        throw std::runtime_error("could not read " + path + ": " + SDL_GetError());
    crypto_sha512_ctx ctx;
    crypto_sha512_init(&ctx);
    std::vector<uint8_t> buf(1 << 16);
    size_t n = 0;
    while ((n = SDL_ReadIO(f, buf.data(), buf.size())) > 0)
        crypto_sha512_update(&ctx, buf.data(), n);
    const bool whole = SDL_GetIOStatus(f) == SDL_IO_STATUS_EOF;
    SDL_CloseIO(f);
    if (!whole)
        throw std::runtime_error("could not read all of " + path);
    uint8_t digest[64];
    crypto_sha512_final(&ctx, digest);
    static const char digits[] = "0123456789abcdef";
    std::string hex;
    for (const uint8_t b : digest)
    {
        hex += digits[b >> 4];
        hex += digits[b & 15];
    }
    return hex;
}

// The value of the manifest's next line, which must be "<name> <value>".
std::string field(std::istringstream& lines, const std::string& name)
{
    std::string line;
    if (!std::getline(lines, line) || line.compare(0, name.size() + 1, name + " ") != 0
        || line.size() == name.size() + 1)
        throw std::runtime_error("the update manifest has no " + name + " where it should be");
    return line.substr(name.size() + 1);
}

} // namespace

Manifest parseSignedManifest(const std::string& text, const std::string& public_key_hex)
{
    // The signature line is the last one; everything before it is signed.
    const size_t at = text.rfind(kSignaturePrefix);
    if (at == std::string::npos || at == 0 || text[at - 1] != '\n')
        throw std::runtime_error("the update manifest has no signature line");
    const std::string body = text.substr(0, at);
    std::string sig_hex = text.substr(at + std::string(kSignaturePrefix).size());
    if (!sig_hex.empty() && sig_hex.back() == '\n')
        sig_hex.pop_back();
    const std::vector<uint8_t> sig = unhex(sig_hex, 64, "the update manifest's signature");
    const std::vector<uint8_t> key = unhex(public_key_hex, 32, "the update public key");
    if (crypto_ed25519_check(sig.data(), key.data(), (const uint8_t*)body.data(), body.size()) != 0)
        throw std::runtime_error("the update manifest's signature is not valid");

    // Only now is the body trusted enough to parse.
    std::istringstream lines(body);
    if (field(lines, "labrador-update") != "1")
        throw std::runtime_error("the update manifest is in a format this version does not know");
    Manifest m;
    m.commit = field(lines, "commit");
    if (!isLowerHex(m.commit, 40))
        throw std::runtime_error("the update manifest's commit is malformed");
    const std::string time = field(lines, "time");
    if (time.size() > 12 || time.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("the update manifest's time is malformed");
    m.time = std::strtoll(time.c_str(), nullptr, 10);
    m.version = field(lines, "version");
    std::string line;
    while (std::getline(lines, line))
    {
        if (line.size() < 131 || line.compare(128, 2, "  ") != 0 || !isLowerHex(line.substr(0, 128), 128))
            throw std::runtime_error("malformed update manifest line: " + line);
        m.sha512[line.substr(130)] = line.substr(0, 128);
    }
    if (m.sha512.empty())
        throw std::runtime_error("the update manifest lists no files");
    return m;
}

void requireAsset(const Manifest& manifest, const std::string& asset, const std::string& path)
{
    const auto it = manifest.sha512.find(asset);
    if (it == manifest.sha512.end())
        throw std::runtime_error("the update manifest does not list " + asset);
    if (fileSha512(path) != it->second)
        throw std::runtime_error("the downloaded " + asset + " is not the file that was signed");
}

} // namespace update
