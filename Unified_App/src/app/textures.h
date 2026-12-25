#pragma once

// stb_image -> GPU texture helpers (OpenGL texture id, or D3D11 SRV on Windows).
// Used for the pinout PNGs shown in widget help sections.
#include <cstddef>
#include <cstdint>

#ifdef _WIN32
struct ID3D11Device;
void SetTextureD3D11Device(ID3D11Device* device);
void ReleaseD3D11Textures();
#endif

bool LoadTextureFromMemory(const void* data, size_t data_size, intptr_t* out_texture,
    int* out_width, int* out_height);
bool LoadTextureFromFile(
    const char* file_name, intptr_t* out_texture, int* out_width, int* out_height);
