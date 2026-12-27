#ifdef _WIN32
#include "app/D3D11Renderer.h"

#include "imgui_impl_dx11.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <stdexcept>
#include <string>

D3D11Renderer* D3D11Renderer::s_running = nullptr;

void D3D11Renderer::fail(const char* what, HRESULT hr) const
{
    char detail[160];
    snprintf(detail, sizeof detail, "%s: 0x%08lX", what, (unsigned long)hr);
    if (!(SDL_GetWindowFlags(m_window) & SDL_WINDOW_HIDDEN)) // --try-start asks nothing
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, SDL_GetWindowTitle(m_window),
            (std::string("This computer's graphics driver can't show the app. Installing the graphics card maker's "
                         "own driver, or Windows updates, usually fixes this.\n\n(") + detail + ")").c_str(),
            m_window);
    throw std::runtime_error(detail);
}

bool D3D11Renderer::check(const char* what, HRESULT hr)
{
    if (SUCCEEDED(hr))
        return true;
    const HRESULT reason = m_device->GetDeviceRemovedReason();
    if (hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET && SUCCEEDED(reason))
        fail(what, hr);
    fprintf(stderr, "Direct3D 11: the graphics device was lost in %s (0x%08lX, reason 0x%08lX)\n", what,
        (unsigned long)hr, (unsigned long)reason);
    m_lost = true;
    return false;
}

void D3D11Renderer::start(SDL_Window* window)
{
    m_window = window;
    const char* step = "";
    HRESULT hr = E_FAIL;
    // Windows' software renderer where the graphics driver can't do all of it.
    for (D3D_DRIVER_TYPE type : { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP })
    {
        hr = tryStart(type, &step);
        if (SUCCEEDED(hr))
        {
            const int level = m_device->GetFeatureLevel();
            fprintf(stderr, "Direct3D 11: level %d_%d, %s, %s\n", level >> 12, (level >> 8) & 0xF,
                m_drawn_by_cpu ? "drawn by the CPU" : "drawn by the graphics chip",
                m_flip_chain ? "flipped" : "copied to the window");
            s_running = this;
            return;
        }
        fprintf(stderr, "Direct3D 11: %s failed (0x%08lX) with %s\n", step, (unsigned long)hr,
            type == D3D_DRIVER_TYPE_HARDWARE ? "the graphics driver" : "the software renderer");
        stop();
    }
    fail(step, hr);
}

HRESULT D3D11Renderer::tryStart(D3D_DRIVER_TYPE type, const char** step)
{
    // Not 11_1: a Windows 7 without its Platform Update refuses a list that has it.
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1 };
    *step = "D3D11CreateDevice";
    HRESULT hr = D3D11CreateDevice(nullptr, type, nullptr, 0, levels, (UINT)std::size(levels), D3D11_SDK_VERSION,
        &m_device, nullptr, &m_context);
    if (FAILED(hr))
        return hr;

    *step = "IDXGIAdapter1";
    ComPtr<IDXGIDevice1> dxgi;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc = {};
    if (FAILED(hr = m_device.As(&dxgi)) || FAILED(hr = dxgi->GetParent(IID_PPV_ARGS(&adapter)))
        || FAILED(hr = adapter->GetDesc1(&desc)))
        return hr;
    // Without a working graphics driver, Windows 8 and later offer their software
    // renderer as if it were hardware, and only its numbers tell (Microsoft Basic
    // Render Driver; DXGI_ADAPTER_FLAG_SOFTWARE is not set then).
    m_drawn_by_cpu = type == D3D_DRIVER_TYPE_WARP || (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c);

    *step = "ImGui_ImplDX11_CreateDeviceObjects";
    if (!ImGui_ImplDX11_Init(m_device.Get(), m_context.Get()) || !ImGui_ImplDX11_CreateDeviceObjects())
        return E_FAIL;
    // ImGui leaves the backend's limit to the app: 2048 on a DirectX 9 chip.
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    const int max_size = ImGui::GetPlatformIO().Renderer_TextureMaxWidth;
    atlas->TexMaxWidth = std::min(atlas->TexMaxWidth, max_size);
    atlas->TexMaxHeight = std::min(atlas->TexMaxHeight, max_size);

    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(m_window, &w, &h);
    m_w = std::clamp(w, 1, max_size);
    m_h = std::clamp(h, 1, max_size);
    *step = "CreateSwapChain";
    if (FAILED(hr = createSwapChain(adapter.Get())))
        return hr;
    *step = "CreateRenderTargetView";
    return createTarget();
}

HRESULT D3D11Renderer::createSwapChain(IDXGIAdapter1* adapter)
{
    HWND hwnd = static_cast<HWND>(
        SDL_GetPointerProperty(SDL_GetWindowProperties(m_window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));

    // Both kinds keep what was drawn before, for FrameCache: two buffers that
    // take turns, or (on Windows 7) one that is copied to the window.
    ComPtr<IDXGIFactory2> factory2;
    HRESULT hr = adapter->GetParent(IID_PPV_ARGS(&factory2));
    if (SUCCEEDED(hr))
    {
        DXGI_SWAP_CHAIN_DESC1 desc = {};
        desc.Width = (UINT)m_w;
        desc.Height = (UINT)m_h;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        hr = factory2->CreateSwapChainForHwnd(m_device.Get(), hwnd, &desc, nullptr, nullptr, &m_flip_chain);
        if (SUCCEEDED(hr))
            hr = m_flip_chain.As(&m_swap_chain);
    }
    // A window that was ever flipped to doesn't show what is copied to it.
    if (FAILED(hr) && !m_window_flipped)
    {
        fprintf(stderr, "Direct3D 11: no flipping (0x%08lX)\n", (unsigned long)hr);
        DXGI_SWAP_CHAIN_DESC desc = {};
        desc.BufferDesc.Width = (UINT)m_w;
        desc.BufferDesc.Height = (UINT)m_h;
        desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 1;
        desc.OutputWindow = hwnd;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL;
        ComPtr<IDXGIFactory1> factory1;
        if (SUCCEEDED(hr = adapter->GetParent(IID_PPV_ARGS(&factory1))))
            hr = factory1->CreateSwapChain(m_device.Get(), &desc, &m_swap_chain);
    }
    if (FAILED(hr))
        return hr;

    // Alt+Enter would otherwise take the window full screen behind SDL's back.
    ComPtr<IDXGIFactory1> factory;
    if (SUCCEEDED(hr = m_swap_chain->GetParent(IID_PPV_ARGS(&factory))))
        hr = factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    return hr;
}

HRESULT D3D11Renderer::createTarget()
{
    ComPtr<ID3D11Texture2D> buffer;
    const HRESULT hr = m_swap_chain->GetBuffer(0, IID_PPV_ARGS(&buffer));
    return FAILED(hr) ? hr : m_device->CreateRenderTargetView(buffer.Get(), nullptr, &m_target);
}

void D3D11Renderer::stop()
{
    s_running = nullptr;
    if (ImGui::GetIO().BackendRendererUserData != nullptr) // tryStart() may not have got that far
        ImGui_ImplDX11_Shutdown();
    m_textures.clear();
    m_target.Reset();
    m_flip_chain.Reset();
    m_swap_chain.Reset();
    if (m_context)
    {
        // A window can't have a second swap chain until the first is really gone.
        m_context->ClearState();
        m_context->Flush();
    }
    m_context.Reset();
    m_device.Reset();
}

void D3D11Renderer::restart()
{
    stop();
    m_lost = false;
    start(m_window);
}

void D3D11Renderer::newFrame()
{
    ImGui_ImplDX11_NewFrame();
}

// The scale that makes `display` cover all of `pixels`: a plain division can
// fall just short, and the last column is then cut off.
static float scaleTo(int pixels, float display)
{
    float scale = (float)pixels / display;
    while (display * scale < (float)pixels)
        scale = std::nextafterf(scale, 1e30f);
    return scale;
}

FrameCache::Plan D3D11Renderer::draw(FrameCache& cache, ImDrawData* dd, int window_w, int window_h, const ImVec4& bg,
    bool force_full)
{
    // A window larger than the chip can draw (2048 pixels on a DirectX 9 one)
    // is drawn at that size, and Windows stretches it.
    const int max_size = ImGui::GetPlatformIO().Renderer_TextureMaxWidth;
    const int w = std::clamp(window_w, 1, max_size), h = std::clamp(window_h, 1, max_size);
    if (w != m_w || h != m_h)
    {
        m_context->OMSetRenderTargets(0, nullptr, nullptr);
        m_target.Reset();
        if (!check("ResizeBuffers", m_swap_chain->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0))
            || !check("CreateRenderTargetView", createTarget()))
            return {};
        m_w = w;
        m_h = h;
    }
    if (w != window_w || h != window_h)
        dd->FramebufferScale = ImVec2(scaleTo(w, dd->DisplaySize.x), scaleTo(h, dd->DisplaySize.y));

    const FrameCache::Plan plan = cache.plan(dd, w, h, bg, force_full, true,
        [](void* self) { return static_cast<D3D11Renderer*>(self)->m_flip_chain ? 2 : 1; }, this);
    if (plan.action == FrameCache::Action::Skip)
    {
        check("standing still", m_device->GetDeviceRemovedReason()); // no Present() will say so
        return plan;
    }

    m_context->OMSetRenderTargets(1, m_target.GetAddressOf(), nullptr);
    if (plan.action == FrameCache::Action::Full)
    {
        const float color[4] = { bg.x, bg.y, bg.z, 1.0f };
        m_context->ClearRenderTargetView(m_target.Get(), color);
        ImGui_ImplDX11_RenderDrawData(dd);
    }
    else
    {
        ImDrawList background = FrameCache::backgroundQuad(dd, plan.draw_dirty, bg);
        cache.renderFiltered(dd, h, plan.draw_dirty, ImGui_ImplDX11_RenderDrawData, &background);
    }
    return plan;
}

void D3D11Renderer::present(FrameCache& cache, const FrameCache::Plan& plan)
{
    if (plan.action == FrameCache::Action::Skip)
        return; // the window still shows it
    HRESULT hr;
    if (m_flip_chain)
    {
        DXGI_PRESENT_PARAMETERS params = {};
        RECT dirty = { plan.draw_dirty.x0, plan.draw_dirty.y0, plan.draw_dirty.x1, plan.draw_dirty.y1 };
        if (plan.action == FrameCache::Action::Partial)
        {
            params.DirtyRectsCount = 1;
            params.pDirtyRects = &dirty;
        }
        hr = m_flip_chain->Present1(m_vsync ? 1 : 0, 0, &params);
        m_window_flipped = true;
    }
    else
        hr = m_swap_chain->Present(m_vsync ? 1 : 0, 0);
    if (!check("Present", hr))
        return;
    if (hr == DXGI_STATUS_OCCLUDED)
        cache.invalidate(); // nobody can see the window, and what the buffers hold is anyone's guess
    else
        cache.commitPresent(plan.frame_dirty);
}

std::vector<unsigned char> D3D11Renderer::readPixels(int* w, int* h)
{
    ComPtr<ID3D11Texture2D> buffer, copy;
    if (!check("GetBuffer", m_swap_chain->GetBuffer(0, IID_PPV_ARGS(&buffer))))
        return {};
    D3D11_TEXTURE2D_DESC desc;
    buffer->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!check("CreateTexture2D", m_device->CreateTexture2D(&desc, nullptr, &copy)))
        return {};
    m_context->CopyResource(copy.Get(), buffer.Get());
    D3D11_MAPPED_SUBRESOURCE map;
    if (!check("Map", m_context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &map)))
        return {};
    std::vector<unsigned char> rgb((size_t)m_w * m_h * 3);
    for (int y = 0; y < m_h; y++)
    {
        const unsigned char* bgra = static_cast<const unsigned char*>(map.pData) + (size_t)y * map.RowPitch;
        unsigned char* out = &rgb[(size_t)y * m_w * 3];
        for (int x = 0; x < m_w; x++)
            for (int c = 0; c < 3; c++)
                out[x * 3 + c] = bgra[x * 4 + 2 - c];
    }
    m_context->Unmap(copy.Get(), 0);
    *w = m_w;
    *h = m_h;
    return rgb;
}

ID3D11ShaderResourceView* D3D11Renderer::createTexture(const unsigned char* rgba, int w, int h)
{
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = (UINT)w;
    desc.Height = (UINT)h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data = {};
    data.pSysMem = rgba;
    data.SysMemPitch = (UINT)w * 4;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> view;
    if (!check("CreateTexture2D", m_device->CreateTexture2D(&desc, &data, &texture))
        || !check("CreateShaderResourceView", m_device->CreateShaderResourceView(texture.Get(), nullptr, &view)))
        return nullptr;
    m_textures.push_back(view);
    return view.Get();
}

#endif
