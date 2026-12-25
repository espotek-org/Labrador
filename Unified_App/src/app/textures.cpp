#include "textures.h"

#include <SDL3/SDL.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <vector>
#elif defined(IMGUI_IMPL_OPENGL_ES2) || defined(IMGUI_IMPL_OPENGL_ES3)
#include <SDL3/SDL_opengles2.h>
#else
#include <SDL3/SDL_opengl.h>
#endif

#include <cstdio>
#include <cstdlib>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"

#ifdef _WIN32
static ID3D11Device* g_d3d_device = nullptr;
static std::vector<ID3D11ShaderResourceView*> g_d3d_srvs;

void SetTextureD3D11Device(ID3D11Device* device) { g_d3d_device = device; }

void ReleaseD3D11Textures()
{
    for (ID3D11ShaderResourceView* srv : g_d3d_srvs)
        if (srv) srv->Release();
    g_d3d_srvs.clear();
}
#endif

bool LoadTextureFromMemory(const void* data, size_t data_size, intptr_t* out_texture,
    int* out_width, int* out_height)
{
    int image_width = 0;
    int image_height = 0;
    unsigned char* image_data = stbi_load_from_memory(
        (const unsigned char*)data, (int)data_size, &image_width, &image_height, NULL, 4);
    if (image_data == NULL)
        return false;

#ifdef _WIN32
    if (!g_d3d_device)
    {
        stbi_image_free(image_data);
        return false;
    }
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = (UINT)image_width;
    desc.Height = (UINT)image_height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = {};
    init.pSysMem = image_data;
    init.SysMemPitch = (UINT)(image_width * 4);
    ID3D11Texture2D* tex = nullptr;
    HRESULT hr = g_d3d_device->CreateTexture2D(&desc, &init, &tex);
    stbi_image_free(image_data);
    if (FAILED(hr) || !tex)
    {
        fprintf(stderr, "D3D11 CreateTexture2D failed: 0x%08lX\n", (unsigned long)hr);
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
    srv_desc.Format = desc.Format;
    srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* srv = nullptr;
    hr = g_d3d_device->CreateShaderResourceView(tex, &srv_desc, &srv);
    tex->Release();
    if (FAILED(hr) || !srv)
    {
        fprintf(stderr, "D3D11 CreateShaderResourceView failed: 0x%08lX\n", (unsigned long)hr);
        return false;
    }
    g_d3d_srvs.push_back(srv);
    *out_texture = (intptr_t)srv;
#else
    GLuint image_texture;
    glGenTextures(1, &image_texture);
    glBindTexture(GL_TEXTURE_2D, image_texture);

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

#if !defined(IMGUI_IMPL_OPENGL_ES2) && !defined(IMGUI_IMPL_OPENGL_ES3)
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
#endif
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, image_width, image_height, 0, GL_RGBA,
        GL_UNSIGNED_BYTE, image_data);
    stbi_image_free(image_data);

    *out_texture = (intptr_t)image_texture;
#endif
    *out_width = image_width;
    *out_height = image_height;
    return true;
}

bool LoadTextureFromFile(
    const char* file_name, intptr_t* out_texture, int* out_width, int* out_height)
{
    FILE* f = fopen(file_name, "rb");
    if (f == NULL)
        return false;
    fseek(f, 0, SEEK_END);
    long file_size = ftell(f);
    if (file_size <= 0)
    {
        fclose(f);
        return false;
    }
    fseek(f, 0, SEEK_SET);
    void* file_data = malloc((size_t)file_size);
    size_t read = fread(file_data, 1, (size_t)file_size, f);
    fclose(f);
    if (read != (size_t)file_size)
    {
        free(file_data);
        return false;
    }
    bool ret = LoadTextureFromMemory(file_data, read, out_texture, out_width, out_height);
    free(file_data);
    return ret;
}
