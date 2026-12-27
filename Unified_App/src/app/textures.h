#pragma once

// stb_image -> OpenGL or Direct3D texture helpers (moved out of the Monash AppBase).
// Used for the pinout PNGs shown in widget help sections.
#include <cstddef>
#include <cstdint>

// *out_texture is an ImTextureID.
bool LoadTextureFromMemory(const void* data, size_t data_size, intptr_t* out_texture,
    int* out_width, int* out_height);
bool LoadTextureFromFile(
    const char* file_name, intptr_t* out_texture, int* out_width, int* out_height);
