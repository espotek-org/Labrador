#pragma once
// Keeps the last picture and draws again only where it changed. ImGui hands
// over one draw list a window (the plot, each panel and each bar is its own),
// so a list whose contents are the same as last frame's needs no drawing. The
// picture lives in a texture, because the window's own back buffer is
// undefined after a swap.
#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#include <SDL3/SDL_opengl_glext.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

class PartialRedraw
{
  public:
    // False if the driver has no framebuffer objects: draw the old way then.
    bool init()
    {
        auto get = [](auto& f, const char* n) { f = reinterpret_cast<std::decay_t<decltype(f)>>(SDL_GL_GetProcAddress(n)); return f != nullptr; };
        return get(gen, "glGenFramebuffers") && get(bind, "glBindFramebuffer") && get(attach, "glFramebufferTexture2D")
            && get(blit, "glBlitFramebuffer") && get(check, "glCheckFramebufferStatus");
    }
    void invalidate() { m_lists.clear(); }

    // rgba, bgra: the picture is kept in a texture of that layout. age: no
    // texture; EGL says how many frames old the back buffer's contents are, so
    // only what changed since then is drawn, straight into it.
    std::string mode = SDL_getenv("LABRADOR_PERF_PARTIAL") ? SDL_getenv("LABRADOR_PERF_PARTIAL") : "";
    SDL_Window* window = nullptr;
    int bufferAge()
    {
        using Query = unsigned (*)(void*, void*, int, int*);
        static const Query query = reinterpret_cast<Query>(SDL_EGL_GetProcAddress("eglQuerySurface"));
        int age = 0;
        if (query) query(SDL_EGL_GetCurrentDisplay(), SDL_EGL_GetWindowSurface(window), 0x313D, &age); // EGL_BUFFER_AGE_EXT
        return age;
    }

    // Brings the window's back buffer up to date. False: nothing changed, so
    // there is nothing to show.
    bool draw(ImDrawData* dd, int w, int h, const ImVec4& bg)
    {
        if (w != m_w || h != m_h)
            resize(w, h);
        const ImVec2 o = dd->DisplayPos, s = dd->FramebufferScale;
        ImVec4 dirty(1e9f, 1e9f, -1e9f, -1e9f);
        auto add = [&dirty](const ImVec4& r) {
            dirty.x = std::fmin(dirty.x, r.x); dirty.y = std::fmin(dirty.y, r.y);
            dirty.z = std::fmax(dirty.z, r.z); dirty.w = std::fmax(dirty.w, r.w);
        };
        std::vector<List> now;
        for (const ImDrawList* l : dd->CmdLists)
            now.push_back(describe(l));
        bool all = now.size() != m_lists.size() || std::memcmp(&bg, &m_bg, sizeof bg) != 0;
        for (size_t i = 0; !all && i < now.size(); i++)
        {
            all = now[i].name != m_lists[i].name;
            if (now[i].hash != m_lists[i].hash) { add(now[i].area); add(m_lists[i].area); }
        }
        if (dd->Textures)
            for (const ImTextureData* t : *dd->Textures)
                all |= t->Status != ImTextureStatus_OK; // glyphs being added
        m_lists.swap(now);
        m_bg = bg;
        if (all)
            dirty = ImVec4(o.x, o.y, o.x + dd->DisplaySize.x, o.y + dd->DisplaySize.y);
        if (dirty.x >= dirty.z)
            return false;
        int age = 0;
        if (mode == "age")
        {
            m_history.insert(m_history.begin(), dirty);
            if (m_history.size() > 8) m_history.pop_back();
            age = bufferAge();
            if (age <= 0 || age > (int)m_history.size())
                dirty = ImVec4(o.x, o.y, o.x + dd->DisplaySize.x, o.y + dd->DisplaySize.y);
            else
                for (int i = 1; i < age; i++) add(m_history[i]);
        }
        dirty = ImVec4(std::floor(dirty.x), std::floor(dirty.y), std::ceil(dirty.z), std::ceil(dirty.w));

        if (static const bool trace = SDL_getenv("LABRADOR_PERF_DIRTY") != nullptr; trace)
        {
            static int n = 0;
            if (++n % 40 == 0)
                fprintf(stderr, "dirty: age %d %s %.0f%% of the window\n", age, all ? "all" : "part",
                    100 * (dirty.z - dirty.x) * (dirty.w - dirty.y) / (dd->DisplaySize.x * dd->DisplaySize.y));
        }
        if (SDL_getenv("LABRADOR_PERF_NOBLIT"))
            blit_off = true;
        for (ImDrawList* l : dd->CmdLists)
            for (ImDrawCmd& c : l->CmdBuffer)
            {
                c.ClipRect.x = std::fmax(c.ClipRect.x, dirty.x); c.ClipRect.y = std::fmax(c.ClipRect.y, dirty.y);
                c.ClipRect.z = std::fmin(c.ClipRect.z, dirty.z); c.ClipRect.w = std::fmin(c.ClipRect.w, dirty.w);
            }
        bind(GL_FRAMEBUFFER, mode == "age" ? 0 : m_fbo);
        glEnable(GL_SCISSOR_TEST);
        glScissor((int)((dirty.x - o.x) * s.x), (int)(h - (dirty.w - o.y) * s.y),
            (int)std::ceil((dirty.z - dirty.x) * s.x), (int)std::ceil((dirty.w - dirty.y) * s.y));
        glClearColor(bg.x, bg.y, bg.z, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(dd);
        glDisable(GL_SCISSOR_TEST);
        if (mode == "age")
            return true;
        bind(GL_READ_FRAMEBUFFER, m_fbo);
        bind(GL_DRAW_FRAMEBUFFER, 0);
        if (!blit_off)
            blit(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        bind(GL_FRAMEBUFFER, 0);
        return true;
    }

  private:
    struct List { const char* name; Uint64 hash; ImVec4 area; };
    static Uint64 mix(Uint64 h, const void* data, size_t n)
    {
        const char* p = static_cast<const char*>(data);
        for (; n >= 8; p += 8, n -= 8)
        {
            Uint64 v;
            std::memcpy(&v, p, 8);
            h = (h ^ v) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 32;
        }
        Uint64 v = n;
        std::memcpy(&v, p, n);
        return (h ^ v) * 0x9E3779B97F4A7C15ull;
    }
    static List describe(const ImDrawList* l)
    {
        List d { l->_OwnerName, 1, ImVec4(1e9f, 1e9f, -1e9f, -1e9f) };
        d.hash = mix(d.hash, l->VtxBuffer.Data, l->VtxBuffer.size_in_bytes());
        d.hash = mix(d.hash, l->IdxBuffer.Data, l->IdxBuffer.size_in_bytes());
        for (const ImDrawCmd& c : l->CmdBuffer)
        {
            const Uint64 tex = (Uint64)c.GetTexID(), n = c.ElemCount;
            d.hash = mix(mix(mix(d.hash, &c.ClipRect, sizeof c.ClipRect), &tex, 8), &n, 8);
            if (c.ElemCount == 0) continue;
            d.area.x = std::fmin(d.area.x, c.ClipRect.x); d.area.y = std::fmin(d.area.y, c.ClipRect.y);
            d.area.z = std::fmax(d.area.z, c.ClipRect.z); d.area.w = std::fmax(d.area.w, c.ClipRect.w);
        }
        return d;
    }
    void resize(int w, int h)
    {
        m_w = w; m_h = h;
        if (!m_fbo) { gen(1, &m_fbo); glGenTextures(1, &m_tex); }
        glBindTexture(GL_TEXTURE_2D, m_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, mode == "bgra" ? GL_BGRA : GL_RGBA,
            mode == "bgra" ? GL_UNSIGNED_INT_8_8_8_8_REV : GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        bind(GL_FRAMEBUFFER, m_fbo);
        attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_tex, 0);
        SDL_assert_release(check(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        invalidate();
    }
    PFNGLGENFRAMEBUFFERSPROC gen; PFNGLBINDFRAMEBUFFERPROC bind; PFNGLFRAMEBUFFERTEXTURE2DPROC attach;
    PFNGLBLITFRAMEBUFFERPROC blit; PFNGLCHECKFRAMEBUFFERSTATUSPROC check;
    bool blit_off = false;
    GLuint m_fbo = 0, m_tex = 0;
    int m_w = 0, m_h = 0;
    ImVec4 m_bg {};
    std::vector<List> m_lists;
    std::vector<ImVec4> m_history;
};
