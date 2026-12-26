#pragma once
// Skips identical frames everywhere, and redraws only the changed rectangle
// where the graphics stack can keep unchanged pixels across presents:
//   - Windows (D3D11): FLIP_SEQUENTIAL (age=2) + Present1 dirty rect, or
//     DXGI 1.1 SEQUENTIAL (BufferCount=1, age=1) on plain Windows 7
//   - EGL (Wayland, X11-EGL, Android, Pi): EGL_EXT_buffer_age / EGL_KHR_buffer_age
//   - GLX hardware GPU (X11): GLX_EXT_buffer_age
//   - GLX software GL (X11 DRISW): GLX_MESA_copy_sub_buffer (full swap on resize/expose)
//   - Hardware GPUs without buffer_age (macOS): offscreen FBO + glBlitFramebuffer
//   - Software GL without buffer_age or copy_sub_buffer: whole-frame skip only

#include "imgui.h"
#include <SDL3/SDL.h>
#ifdef _WIN32
#include "imgui_impl_dx11.h"
#else
#include "imgui_impl_opengl3.h"
#if defined(IMGUI_IMPL_OPENGL_ES2) || defined(IMGUI_IMPL_OPENGL_ES3)
#include <SDL3/SDL_opengles2.h>
#else
#include <SDL3/SDL_opengl.h>
#endif
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

class FrameCache
{
  public:
    struct RectPx { int x0, y0, x1, y1; }; // top-down framebuffer pixels [x0,x1) x [y0,y1)
    enum class Action { Skip, Full, Partial };
    struct Plan { Action action = Action::Skip; RectPx draw_dirty {}, frame_dirty {}; };

    ~FrameCache()
    {
#if !defined(_WIN32) && !defined(IMGUI_IMPL_OPENGL_ES2) && !defined(IMGUI_IMPL_OPENGL_ES3)
        if (m_fbo && m_gl_del_fbo) m_gl_del_fbo(1, &m_fbo);
        if (m_fbo_tex) glDeleteTextures(1, &m_fbo_tex);
#endif
    }

    void invalidate() { m_valid = false; m_lists.clear(); m_history.clear(); }

    // Compares `dd` against the last presented frame per ImDrawCmd (clamped
    // referenced-vertex bbox) and expands `draw_dirty` with swap-chain history.
    Plan plan(const ImDrawData* dd, int fb_w, int fb_h, const ImVec4& bg,
        bool force_full, bool track_partial, int (*age_fn)(void*), void* age_ctx)
    {
        if (!dd || fb_w <= 0 || fb_h <= 0)
            return {};
        const ImVec2 o = dd->DisplayPos, s = dd->FramebufferScale;
        const RectPx full_px { 0, 0, fb_w, fb_h };

        bool full = force_full || !m_valid || fb_w != m_w || fb_h != m_h
            || o.x != m_o.x || o.y != m_o.y || s.x != m_s.x || s.y != m_s.y
            || std::memcmp(&bg, &m_bg, sizeof bg) != 0;
        if (dd->Textures)
            for (const ImTextureData* t : *dd->Textures)
                full |= t->Status != ImTextureStatus_OK;

        const int n = dd->CmdLists.Size;
        std::vector<ListState> now;
        now.reserve(n);
        bool any_change = full || (int)m_lists.size() != n;
        RectPx frame_dirty = emptyRect();

        for (int i = 0; i < n; i++)
        {
            const ImDrawList* l = dd->CmdLists[i];
            bool has_cb = false;
            ListState ls { l->_OwnerName, hashListWhole(l, &has_cb), emptyRect(), {} };
            if (has_cb) full = true;

            if (!full && i < (int)m_lists.size()
                && m_lists[i].name == ls.name && m_lists[i].whole_hash == ls.whole_hash)
            {
                if (track_partial)
                {
                    ls.cmds = std::move(m_lists[i].cmds);
                    ls.area = m_lists[i].area;
                }
            }
            else
            {
                any_change = true;
                if (track_partial)
                {
                    buildCmdStates(l, o, s, fb_w, fb_h, ls);
                    if (!full)
                    {
                        if (i >= (int)m_lists.size() || m_lists[i].name != ls.name)
                        {
                            frame_dirty = unite(frame_dirty, ls.area);
                            if (i < (int)m_lists.size())
                                frame_dirty = unite(frame_dirty, m_lists[i].area);
                        }
                        else
                        {
                            const auto& old_c = m_lists[i].cmds;
                            const size_t total = std::max(old_c.size(), ls.cmds.size());
                            for (size_t k = 0; k < total; k++)
                                if (k >= old_c.size()) frame_dirty = unite(frame_dirty, ls.cmds[k].area);
                                else if (k >= ls.cmds.size()) frame_dirty = unite(frame_dirty, old_c[k].area);
                                else if (old_c[k].hash != ls.cmds[k].hash)
                                    frame_dirty = unite(unite(frame_dirty, old_c[k].area), ls.cmds[k].area);
                        }
                    }
                }
            }
            now.push_back(std::move(ls));
        }
        if (track_partial && !full)
            for (int i = n; i < (int)m_lists.size(); i++)
                frame_dirty = unite(frame_dirty, m_lists[i].area);

        m_lists.swap(now);
        if (!any_change)
            return {};

        m_w = fb_w; m_h = fb_h; m_o = o; m_s = s; m_bg = bg; m_valid = true;
        if (full) frame_dirty = full_px;
        else if (isEmpty(frame_dirty)) return {};

        RectPx draw_dirty = full_px;
        if (track_partial && !full)
        {
            const int age = age_fn ? age_fn(age_ctx) : 0;
            if (age == 1 && !m_history.empty())
                draw_dirty = frame_dirty;
            else if (age >= 2 && (size_t)(age - 1) <= m_history.size())
            {
                draw_dirty = frame_dirty;
                for (int k = 0; k < age - 1; k++)
                    draw_dirty = unite(draw_dirty, m_history[k]);
            }
        }
        const bool is_full = draw_dirty.x0 == 0 && draw_dirty.y0 == 0
            && draw_dirty.x1 == fb_w && draw_dirty.y1 == fb_h;
        return { is_full ? Action::Full : Action::Partial, draw_dirty, frame_dirty };
    }

    // Filters `dd->CmdLists` to lists intersecting `dirty`, clips their
    // ClipRects to the exact framebuffer-pixel intersection (exact at fractional
    // DPI), optionally prepends `clear_list`, runs `render_fn(dd)`, and restores.
    template <typename RenderFn>
    void renderFiltered(ImDrawData* dd, int fb_h, const RectPx& dirty,
        bool gl_y_flip, ImDrawList* clear_list, RenderFn&& render_fn)
    {
        const ImVec2 o = dd->DisplayPos, s = dd->FramebufferScale;
        struct Saved { ImDrawCmd* cmd; ImVec4 orig; };
        std::vector<Saved> saved;
        ImVector<ImDrawList*> filtered;
        filtered.reserve(dd->CmdLists.Size + (clear_list ? 1 : 0));
        if (clear_list) filtered.push_back(clear_list);

        for (int li = 0; li < dd->CmdLists.Size; li++)
        {
            if (!intersects(m_lists[li].area, dirty)) continue;
            ImDrawList* l = dd->CmdLists[li];
            bool any = false;
            for (int ci = 0; ci < l->CmdBuffer.Size; ci++)
            {
                ImDrawCmd& c = l->CmdBuffer[ci];
                saved.push_back({ &c, c.ClipRect });
                if (!intersects(m_lists[li].cmds[ci].area, dirty))
                {
                    c.ClipRect = ImVec4(0, 0, 0, 0);
                    continue;
                }
                const float x0 = (c.ClipRect.x - o.x) * s.x, y0 = (c.ClipRect.y - o.y) * s.y;
                const float x1 = (c.ClipRect.z - o.x) * s.x, y1 = (c.ClipRect.w - o.y) * s.y;
                const int fx0 = (int)x0, fx1 = gl_y_flip ? fx0 + (int)(x1 - x0) : (int)x1;
                const int fy1 = gl_y_flip ? fb_h - (int)((float)fb_h - y1) : (int)y1;
                const int fy0 = gl_y_flip ? fy1 - (int)(y1 - y0) : (int)y0;
                const int ix0 = std::max(fx0, dirty.x0), ix1 = std::min(fx1, dirty.x1);
                const int iy0 = std::max(fy0, dirty.y0), iy1 = std::min(fy1, dirty.y1);
                if (ix0 >= ix1 || iy0 >= iy1) c.ClipRect = ImVec4(0, 0, 0, 0);
                else
                {
                    any = true;
                    c.ClipRect = { pxToDisp(ix0, o.x, s.x), pxToDisp(iy0, o.y, s.y),
                                   pxToDisp(ix1, o.x, s.x), pxToDisp(iy1, o.y, s.y) };
                }
            }
            if (any) filtered.push_back(l);
        }

        if (!filtered.empty())
        {
            ImVector<ImDrawList*> orig;
            orig.swap(dd->CmdLists);
            dd->CmdLists.swap(filtered);
            const int oc = dd->CmdListsCount, ov = dd->TotalVtxCount, oi = dd->TotalIdxCount;
            dd->CmdListsCount = dd->CmdLists.Size;
            if (clear_list) { dd->TotalVtxCount += clear_list->VtxBuffer.Size; dd->TotalIdxCount += clear_list->IdxBuffer.Size; }
            render_fn(dd);
            dd->CmdListsCount = oc; dd->TotalVtxCount = ov; dd->TotalIdxCount = oi;
            dd->CmdLists.swap(filtered);
            dd->CmdLists.swap(orig);
        }
        for (const Saved& sv : saved) sv.cmd->ClipRect = sv.orig;
    }

    void commitPresent(const RectPx& frame_dirty)
    {
        m_history.insert(m_history.begin(), frame_dirty);
        if (m_history.size() > 8) m_history.pop_back();
    }

#ifdef _WIN32
    // 1-quad opaque clear for `dirty` (works on every D3D11 feature level + WARP).
    static ImDrawList makeClearQuad(const RectPx& dirty, const ImVec2& o, const ImVec2& s, const ImVec4& bg)
    {
        ImDrawList dl(nullptr);
        ImDrawCmd cmd;
        cmd.ClipRect = { pxToDisp(dirty.x0, o.x, s.x), pxToDisp(dirty.y0, o.y, s.y),
                         pxToDisp(dirty.x1, o.x, s.x), pxToDisp(dirty.y1, o.y, s.y) };
        cmd.TexRef = ImGui::GetIO().Fonts->TexRef;
        cmd.ElemCount = 6;
        dl.CmdBuffer.push_back(cmd);
        const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
        const ImU32 col = ImGui::ColorConvertFloat4ToU32(ImVec4(bg.x, bg.y, bg.z, 1.0f));
        dl.VtxBuffer.push_back({ { cmd.ClipRect.x, cmd.ClipRect.y }, uv, col });
        dl.VtxBuffer.push_back({ { cmd.ClipRect.z, cmd.ClipRect.y }, uv, col });
        dl.VtxBuffer.push_back({ { cmd.ClipRect.z, cmd.ClipRect.w }, uv, col });
        dl.VtxBuffer.push_back({ { cmd.ClipRect.x, cmd.ClipRect.w }, uv, col });
        static constexpr ImDrawIdx clear_idx[6] = { 0, 1, 2, 0, 2, 3 };
        for (ImDrawIdx k : clear_idx) dl.IdxBuffer.push_back(k);
        return dl;
    }
#else
    enum class GlBackend { FullOnly, EglAge, GlxAge, GlxCopySub, FboBlit };

    void initGL(SDL_Window* window, bool software_gl)
    {
        m_window = window;
        m_gl_backend = GlBackend::FullOnly;
        invalidate();
        if (!window) return;

        auto load = [](auto& fn, SDL_FunctionPointer p) {
            fn = reinterpret_cast<std::decay_t<decltype(fn)>>(p);
            return fn != nullptr;
        };

        // 1. EGL (Wayland, X11-EGL, Android, Raspberry Pi)
        m_egl_dpy = SDL_EGL_GetCurrentDisplay();
        m_egl_surf = SDL_EGL_GetWindowSurface(window);
        if (m_egl_dpy && m_egl_surf)
        {
            const char* (*qstr)(void*, int) = nullptr;
            load(qstr, SDL_EGL_GetProcAddress("eglQueryString"));
            const char* exts = qstr ? qstr(m_egl_dpy, 0x3055) : nullptr;
            if ((hasExt(exts, "EGL_EXT_buffer_age") || hasExt(exts, "EGL_KHR_buffer_age"))
                && load(m_egl_query, SDL_EGL_GetProcAddress("eglQuerySurface")))
            {
                m_gl_backend = GlBackend::EglAge;
                return;
            }
        }

        // 2. GLX (Linux X11)
        const SDL_PropertiesID props = SDL_GetWindowProperties(window);
        m_x11_dpy = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
        if (m_x11_dpy)
        {
            const int scr = (int)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_SCREEN_NUMBER, 0);
            m_x11_win = (unsigned long)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
            const char* (*qexts)(void*, int) = nullptr;
            load(qexts, SDL_GL_GetProcAddress("glXQueryExtensionsString"));
            const char* exts = qexts ? qexts(m_x11_dpy, scr) : nullptr;
            if (m_x11_win && hasExt(exts, "GLX_EXT_buffer_age")
                && load(m_glx_query, SDL_GL_GetProcAddress("glXQueryDrawable")))
            {
                m_gl_backend = GlBackend::GlxAge;
                return;
            }
            if (software_gl && m_x11_win && hasExt(exts, "GLX_MESA_copy_sub_buffer")
                && load(m_glx_copy_sub, SDL_GL_GetProcAddress("glXCopySubBufferMESA")))
            {
                m_gl_backend = GlBackend::GlxCopySub;
                return;
            }
        }

#if !defined(IMGUI_IMPL_OPENGL_ES2) && !defined(IMGUI_IMPL_OPENGL_ES3)
        // 3. Hardware GPUs without buffer_age (macOS): offscreen FBO + blit.
        if (!software_gl
            && load(m_gl_gen_fbo, SDL_GL_GetProcAddress("glGenFramebuffers"))
            && load(m_gl_del_fbo, SDL_GL_GetProcAddress("glDeleteFramebuffers"))
            && load(m_gl_bind_fbo, SDL_GL_GetProcAddress("glBindFramebuffer"))
            && load(m_gl_fbo_tex, SDL_GL_GetProcAddress("glFramebufferTexture2D"))
            && load(m_gl_check_fbo, SDL_GL_GetProcAddress("glCheckFramebufferStatus"))
            && load(m_gl_blit_fbo, SDL_GL_GetProcAddress("glBlitFramebuffer")))
            m_gl_backend = GlBackend::FboBlit;
#endif
    }

    Plan drawGL(ImDrawData* dd, int fb_w, int fb_h, const ImVec4& bg, bool force_full)
    {
        Plan p = plan(dd, fb_w, fb_h, bg, force_full, m_gl_backend != GlBackend::FullOnly, &queryGlAge, this);
        if (p.action == Action::Skip) return p;

#if !defined(IMGUI_IMPL_OPENGL_ES2) && !defined(IMGUI_IMPL_OPENGL_ES3)
        bool use_fbo = false;
        if (m_gl_backend == GlBackend::FboBlit)
        {
            use_fbo = ensureFbo(fb_w, fb_h);
            if (use_fbo) m_gl_bind_fbo(0x8D40, m_fbo);
            else p.action = Action::Full;
        }
#endif
        if (p.action == Action::Full)
        {
            glDisable(GL_SCISSOR_TEST);
            glClearColor(bg.x, bg.y, bg.z, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            ImGui_ImplOpenGL3_RenderDrawData(dd);
        }
        else
        {
            const RectPx& r = p.draw_dirty;
            glEnable(GL_SCISSOR_TEST);
            glScissor(r.x0, fb_h - r.y1, r.x1 - r.x0, r.y1 - r.y0);
            glClearColor(bg.x, bg.y, bg.z, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            renderFiltered(dd, fb_h, r, true, nullptr, ImGui_ImplOpenGL3_RenderDrawData);
            glDisable(GL_SCISSOR_TEST);
        }
#if !defined(IMGUI_IMPL_OPENGL_ES2) && !defined(IMGUI_IMPL_OPENGL_ES3)
        if (use_fbo)
        {
            m_gl_bind_fbo(0x8CA8, m_fbo);
            m_gl_bind_fbo(0x8CA9, 0);
            m_gl_blit_fbo(0, 0, fb_w, fb_h, 0, 0, fb_w, fb_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            m_gl_bind_fbo(0x8D40, 0);
        }
#endif
        return p;
    }

    void presentGL(const Plan& p)
    {
        if (m_gl_backend == GlBackend::GlxCopySub && p.action == Action::Partial)
        {
            const RectPx& r = p.draw_dirty;
            m_glx_copy_sub(m_x11_dpy, m_x11_win, r.x0, m_h - r.y1, r.x1 - r.x0, r.y1 - r.y0);
        }
        else
            SDL_GL_SwapWindow(m_window);
        if (m_gl_backend != GlBackend::FullOnly)
            commitPresent(p.frame_dirty);
    }
#endif

  private:
    struct CmdState { Uint64 hash = 0; RectPx area {}; };
    struct ListState { const char* name = nullptr; Uint64 whole_hash = 0; RectPx area {}; std::vector<CmdState> cmds; };

    static RectPx emptyRect() { return { 1 << 29, 1 << 29, -(1 << 29), -(1 << 29) }; }
    static bool isEmpty(const RectPx& r) { return r.x0 >= r.x1 || r.y0 >= r.y1; }
    static RectPx unite(const RectPx& a, const RectPx& b)
    {
        if (isEmpty(a)) return b;
        if (isEmpty(b)) return a;
        return { std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1) };
    }
    static bool intersects(const RectPx& a, const RectPx& b)
    {
        return !isEmpty(a) && !isEmpty(b) && a.x0 < b.x1 && a.x1 > b.x0 && a.y0 < b.y1 && a.y1 > b.y0;
    }
    static float pxToDisp(int px, float o, float s)
    {
        float d = o + (float)px / s;
        return (int)((d - o) * s) < px ? std::nextafterf(d, 1e30f) : d;
    }
    static bool hasExt(const char* exts, const char* name)
    {
        if (!exts) return false;
        const size_t len = std::strlen(name);
        for (const char* p = exts; (p = std::strstr(p, name)) != nullptr; p += len)
            if ((p == exts || p[-1] == ' ') && (p[len] == '\0' || p[len] == ' '))
                return true;
        return false;
    }

    static Uint64 hashBytes(Uint64 h, const void* data, size_t n)
    {
        constexpr Uint64 k1 = 0x9E3779B97F4A7C15ull, k2 = 0xBF58476D1CE4E5B9ull;
        const char* p = static_cast<const char*>(data);
        Uint64 a = h ^ k1, b = h + k2;
        for (; n >= 16; p += 16, n -= 16)
        {
            Uint64 v0, v1;
            std::memcpy(&v0, p, 8); std::memcpy(&v1, p + 8, 8);
            a = (a ^ v0) * k1; b = (b ^ v1) * k2;
        }
        h = a ^ (b >> 17) ^ (b << 23);
        if (n >= 8) { Uint64 v; std::memcpy(&v, p, 8); h = (h ^ v) * k1; p += 8; n -= 8; }
        if (n > 0) { Uint64 v = n; std::memcpy(&v, p, n); h = (h ^ v) * k1; }
        h = (h ^ (h >> 33)) * k2;
        return h ^ (h >> 33);
    }

    static Uint64 hashListWhole(const ImDrawList* l, bool* has_cb)
    {
        const int counts[3] = { l->VtxBuffer.Size, l->IdxBuffer.Size, l->CmdBuffer.Size };
        Uint64 h = hashBytes(0x517CC1B727220A95ull, counts, sizeof counts);
        h = hashBytes(h, l->VtxBuffer.Data, l->VtxBuffer.size_in_bytes());
        h = hashBytes(h, l->IdxBuffer.Data, l->IdxBuffer.size_in_bytes());
        for (const ImDrawCmd& c : l->CmdBuffer)
        {
            if (c.UserCallback != nullptr) *has_cb = true;
            const Uint64 meta[3] = { (Uint64)c.GetTexID(), ((Uint64)c.ElemCount << 32) | c.VtxOffset,
                ((Uint64)c.IdxOffset << 32) | (Uint64)(c.UserCallback != nullptr) };
            h = hashBytes(hashBytes(h, &c.ClipRect, sizeof c.ClipRect), meta, sizeof meta);
        }
        return h;
    }

    static void buildCmdStates(const ImDrawList* l, const ImVec2& o, const ImVec2& s,
        int fb_w, int fb_h, ListState& out)
    {
        out.cmds.reserve(l->CmdBuffer.Size);
        const ImDrawVert* vtx = l->VtxBuffer.Data;
        const ImDrawIdx* idx = l->IdxBuffer.Data;
        for (const ImDrawCmd& c : l->CmdBuffer)
        {
            CmdState cs { 0, emptyRect() };
            const Uint64 hdr[2] = { (Uint64)c.GetTexID(), c.ElemCount };
            Uint64 h = hashBytes(hashBytes(0x243F6A8885A308D3ull, &c.ClipRect, sizeof c.ClipRect), hdr, sizeof hdr);
            if (c.ElemCount > 0 && c.UserCallback == nullptr)
            {
                float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
                Uint64 ha = h, hb = h ^ 0xBF58476D1CE4E5B9ull;
                const ImDrawIdx* ip = idx + c.IdxOffset;
                for (unsigned int k = 0; k < c.ElemCount; k++)
                {
                    const ImDrawVert& v = vtx[c.VtxOffset + ip[k]];
                    x0 = std::min(x0, v.pos.x); y0 = std::min(y0, v.pos.y);
                    x1 = std::max(x1, v.pos.x); y1 = std::max(y1, v.pos.y);
                    Uint64 w0, w1; Uint32 w2;
                    std::memcpy(&w0, &v.pos, 8); std::memcpy(&w1, &v.uv, 8); std::memcpy(&w2, &v.col, 4);
                    ha = (ha ^ w0) * 0x9E3779B97F4A7C15ull;
                    hb = (hb ^ w1 ^ ((Uint64)w2 << 32)) * 0xBF58476D1CE4E5B9ull;
                }
                h = ha ^ (hb >> 17) ^ (hb << 23);
                x0 = std::fmax(x0, c.ClipRect.x); y0 = std::fmax(y0, c.ClipRect.y);
                x1 = std::fmin(x1, c.ClipRect.z); y1 = std::fmin(y1, c.ClipRect.w);
                if (x0 < x1 && y0 < y1)
                {
                    const int px0 = std::clamp((int)std::floor((x0 - o.x) * s.x) - 1, 0, fb_w);
                    const int py0 = std::clamp((int)std::floor((y0 - o.y) * s.y) - 1, 0, fb_h);
                    const int px1 = std::clamp((int)std::ceil((x1 - o.x) * s.x) + 1, 0, fb_w);
                    const int py1 = std::clamp((int)std::ceil((y1 - o.y) * s.y) + 1, 0, fb_h);
                    if (px0 < px1 && py0 < py1) cs.area = { px0, py0, px1, py1 };
                }
            }
            cs.hash = h;
            out.area = unite(out.area, cs.area);
            out.cmds.push_back(cs);
        }
    }

#ifndef _WIN32
    static int queryGlAge(void* ctx)
    {
        auto* self = static_cast<FrameCache*>(ctx);
        if (self->m_gl_backend == GlBackend::EglAge)
        {
            int age = 0;
            return self->m_egl_query(self->m_egl_dpy, self->m_egl_surf, 0x313D, &age) ? age : 0;
        }
        if (self->m_gl_backend == GlBackend::GlxAge)
        {
            unsigned int age = 0;
            self->m_glx_query(self->m_x11_dpy, self->m_x11_win, 0x20F4, &age);
            return (int)age;
        }
        return (self->m_gl_backend == GlBackend::GlxCopySub || self->m_gl_backend == GlBackend::FboBlit) ? 1 : 0;
    }

#if !defined(IMGUI_IMPL_OPENGL_ES2) && !defined(IMGUI_IMPL_OPENGL_ES3)
    bool ensureFbo(int w, int h)
    {
        if (m_fbo && w == m_fbo_w && h == m_fbo_h) return true;
        if (!m_fbo) { m_gl_gen_fbo(1, &m_fbo); glGenTextures(1, &m_fbo_tex); }
        glBindTexture(GL_TEXTURE_2D, m_fbo_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        m_gl_bind_fbo(0x8D40, m_fbo);
        m_gl_fbo_tex(0x8D40, 0x8CE0, GL_TEXTURE_2D, m_fbo_tex, 0);
        const bool ok = m_gl_check_fbo(0x8D40) == 0x8CD5;
        m_gl_bind_fbo(0x8D40, 0);
        if (!ok) { m_gl_backend = GlBackend::FullOnly; return false; }
        m_fbo_w = w; m_fbo_h = h;
        return true;
    }
    void (*m_gl_gen_fbo)(GLsizei, GLuint*) = nullptr;
    void (*m_gl_del_fbo)(GLsizei, const GLuint*) = nullptr;
    void (*m_gl_bind_fbo)(GLenum, GLuint) = nullptr;
    void (*m_gl_fbo_tex)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
    GLenum (*m_gl_check_fbo)(GLenum) = nullptr;
    void (*m_gl_blit_fbo)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum) = nullptr;
    GLuint m_fbo = 0, m_fbo_tex = 0;
    int m_fbo_w = 0, m_fbo_h = 0;
#endif
    SDL_Window* m_window = nullptr;
    GlBackend m_gl_backend = GlBackend::FullOnly;
    void* m_egl_dpy = nullptr; void* m_egl_surf = nullptr;
    unsigned int (*m_egl_query)(void*, void*, int, int*) = nullptr;
    void* m_x11_dpy = nullptr; unsigned long m_x11_win = 0;
    void (*m_glx_query)(void*, unsigned long, int, unsigned int*) = nullptr;
    void (*m_glx_copy_sub)(void*, unsigned long, int, int, int, int) = nullptr;
#endif

    bool m_valid = false;
    int m_w = 0, m_h = 0;
    ImVec2 m_o {}, m_s {};
    ImVec4 m_bg {};
    std::vector<ListState> m_lists;
    std::vector<RectPx> m_history;
};
