#pragma once
// Draws the app on Windows, with Direct3D 11: on graphics chips back to the
// DirectX 9 ones (feature level 9_1), and with Windows' own software renderer
// (WARP) where no graphics driver works. Everywhere else it is OpenGL.
#ifdef _WIN32

#include "app/FrameCache.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <vector>

class D3D11Renderer
{
  public:
    // After ImGui::CreateContext(). Shows a message and throws where this
    // computer can't draw the app at all.
    void start(SDL_Window* window);
    void stop();

    void newFrame();
    FrameCache::Plan draw(FrameCache& cache, ImDrawData* dd, int window_w, int window_h, const ImVec4& bg,
        bool force_full);
    // The frame drawn last: 8-bit RGB, rows top to bottom. Empty if the device was lost.
    std::vector<unsigned char> readPixels(int* w, int* h);
    void present(FrameCache& cache, const FrameCache::Plan& plan);

    // The driver was updated, reset or taken away. Everything that was on the
    // graphics chip is gone, and only restart() gets it drawing again.
    bool lost() const { return m_lost; }
    void restart();

    void setVsync(bool on) { m_vsync = on; }
    bool drawnByCpu() const { return m_drawn_by_cpu; }

    // An RGBA image to use as an ImTextureID, valid until stop() or restart().
    // Null if the device was lost.
    ID3D11ShaderResourceView* createTexture(const unsigned char* rgba, int w, int h);
    static D3D11Renderer* running() { return s_running; }

  private:
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    [[noreturn]] void fail(const char* what, HRESULT hr) const;
    // False if the device was lost; any other failure ends the app.
    bool check(const char* what, HRESULT hr);
    HRESULT tryStart(D3D_DRIVER_TYPE type, const char** step);
    HRESULT createSwapChain(IDXGIAdapter1* adapter);
    HRESULT createTarget();

    static D3D11Renderer* s_running;

    SDL_Window* m_window = nullptr;
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_context;
    ComPtr<IDXGISwapChain> m_swap_chain;
    // The same one where it can flip; null on Windows 7.
    ComPtr<IDXGISwapChain1> m_flip_chain;
    ComPtr<ID3D11RenderTargetView> m_target;
    std::vector<ComPtr<ID3D11ShaderResourceView>> m_textures;
    int m_w = 0, m_h = 0;
    bool m_vsync = true;
    bool m_window_flipped = false; // ever
    bool m_drawn_by_cpu = false;
    bool m_lost = false;
};

#endif
