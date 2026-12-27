// The text half of Install.h: messages, quoting and Windows' script.

#include "update/Install.h"

#include <SDL3/SDL.h>

#include <cstdint>
#include <cstdlib>
#include <stdexcept>

namespace update
{

std::string curlFailure(int code, const std::string& output)
{
    const std::string marker = "returned error: ";
    const size_t at = output.find(marker);
    if (at != std::string::npos)
        return "GitHub answered with HTTP error " + std::to_string(std::atoi(output.c_str() + at + marker.size()));
    switch (code)
    {
    case 6: return "could not find github.com. Check the internet connection";
    case 7: return "could not connect to GitHub. Check the internet connection";
    case 18:
    case 28:
    case 56: return "GitHub stopped answering. Check the internet connection";
    case 35:
    case 60: return "could not make a secure connection to GitHub";
    }
    return "the download failed (curl " + std::to_string(code) + "): " + process_run::tail(output);
}

std::string powershellQuote(const std::string& utf8)
{
    // ' and its typographic forms U+2018..U+201B (E2 80 98..9B) all close a
    // single-quoted string; each is escaped by doubling it.
    std::string out = "'";
    for (size_t i = 0; i < utf8.size(); i++)
    {
        const bool curly = (unsigned char)utf8[i] == 0xE2 && i + 2 < utf8.size()
            && (unsigned char)utf8[i + 1] == 0x80 && (unsigned char)utf8[i + 2] >= 0x98
            && (unsigned char)utf8[i + 2] <= 0x9B;
        const std::string piece = utf8.substr(i, curly ? 3 : 1);
        out += piece;
        if (curly || piece == "'")
            out += piece;
        i += piece.size() - 1;
    }
    return out + "'";
}

std::string powershellEncode(const std::string& utf8_script)
{
    char* utf16 = SDL_iconv_string("UTF-16LE", "UTF-8", utf8_script.c_str(), utf8_script.size());
    if (!utf16)
        throw std::runtime_error("could not encode the update script");
    size_t bytes = 0; // SDL ends the string with a zero code unit
    while (utf16[bytes] || utf16[bytes + 1])
        bytes += 2;
    static const char* digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < bytes; i += 3)
    {
        const auto byte = [&](size_t k) -> uint32_t { return k < bytes ? (unsigned char)utf16[k] : 0; };
        const uint32_t v = byte(i) << 16 | byte(i + 1) << 8 | byte(i + 2);
        out += digits[v >> 18 & 63];
        out += digits[v >> 12 & 63];
        out += i + 1 < bytes ? digits[v >> 6 & 63] : '=';
        out += i + 2 < bytes ? digits[v & 63] : '=';
    }
    SDL_free(utf16);
    return out;
}

std::string windowsHandoverScript(const Handover& h)
{
    // Only cmdlets and property reads, so that it also runs in Constrained
    // Language Mode (locked-down PCs).
    const std::string pid = std::to_string(h.app_pid);
    const std::string arguments = "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /Updating=" + pid + " "
        + process_run::windows_quote("/TriedOut=" + h.tried_out_file);
    return "$ErrorActionPreference = 'Stop'\n"
           "Set-Content -LiteralPath " + powershellQuote(h.started_file) + " -Value 'started'\n"
           "$app = " + powershellQuote(h.app) + "\n"
           "$installer = " + powershellQuote(h.installer) + "\n"
           "$result = " + powershellQuote(h.result_file) + "\n"
           "$failed = ''\n"
           "try {\n"
           "    $p = Start-Process -FilePath $installer -ArgumentList " + powershellQuote(arguments)
        + " -Verb RunAs -PassThru -Wait\n"
           "    # 7: labrador.iss tried the new version out, and it didn't run\n"
           "    if ($p.ExitCode -eq 7) { $failed = 'the new version does not run on this computer' }\n"
           "    elseif ($null -ne $p.ExitCode -and $p.ExitCode -ne 0) { $failed = \"the installer could not finish "
           "(code $($p.ExitCode))\" }\n"
           "} catch { $failed = 'Windows was not allowed to install it' }\n"
           "if ($failed) { Set-Content -LiteralPath $result -Value $failed -Encoding UTF8 }\n"
           "# Still open when the installer never got as far as replacing it\n"
           "$open = Get-Process -Id " + pid + " -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $app }\n"
           "if (-not $open) { Start-Process -FilePath $app }\n";
}

} // namespace update
