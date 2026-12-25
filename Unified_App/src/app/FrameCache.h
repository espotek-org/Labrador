#pragma once
// Skips unchanged frames everywhere, and redraws only the changed rectangle
// into the window's own back buffer where the display stack can keep unchanged
// pixels across presents:
//   - EGL (Wayland, X11-EGL, Android, Pi): EGL_EXT_buffer_age / EGL_KHR_buffer_age
//   - GLX (X11 hardware GPU):              GLX_EXT_buffer_age
//   - GLX (X11 Mesa software / DRISW):     GLX_MESA_copy_sub_buffer
// On platforms without back-buffer age or sub-buffer copy (Windows WGL, macOS
// CGL), unchanged frames are still skipped completely, and changed frames
// redraw in full without paying for an offscreen FBO copy.

#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include <SDL3/SDL.h>
#if defined(IMGUI_IMPL_OPENGL_ES2) || defined(IMGUI_IMPL_OPENGL_ES3)
#include <SDL3/SDL_opengles2.h>
#else
#include <SDL3/SDL_opengl.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

class FrameCache
{
  public:
    enum class Backend
    {
        FullOnly,
        EglBufferAge,
        GlxBufferAge,
        GlxCopySubBuffer,
    };

    void init(SDL_Window* window, bool software_gl)
    {
        m_window = window;
        m_backend = Backend::FullOnly;
        invalidate();

        if (!window)
            return;

        // 1. EGL (Wayland, X11-EGL, Android, Raspberry Pi)
        m_egl_dpy = SDL_EGL_GetCurrentDisplay();
        m_egl_surf = SDL_EGL_GetWindowSurface(window);
        if (m_egl_dpy && m_egl_surf)
        {
            using QueryStr = const char* (*)(void*, int);
            auto queryStr = reinterpret_cast<QueryStr>(SDL_EGL_GetProcAddress("eglQueryString"));
            m_egl_query_surface = reinterpret_cast<EglQuerySurfaceFn>(
                SDL_EGL_GetProcAddress("eglQuerySurface"));
            const char* exts = queryStr ? queryStr(m_egl_dpy, 0x3055 /*EGL_EXTENSIONS*/) : nullptr;
            if (m_egl_query_surface
                && (hasExtension(exts, "EGL_EXT_buffer_age")
                    || hasExtension(exts, "EGL_KHR_buffer_age")))
            {
                m_backend = Backend::EglBufferAge;
                return;
            }
        }

        // 2. GLX (Linux X11 desktop OpenGL)
        const SDL_PropertiesID props = SDL_GetWindowProperties(window);
        m_x11_dpy = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
        if (m_x11_dpy)
        {
            const int screen = (int)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_SCREEN_NUMBER, 0);
            m_x11_win = (unsigned long)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
            using GlxQueryExts = const char* (*)(void*, int);
            auto queryExts = reinterpret_cast<GlxQueryExts>(
                SDL_GL_GetProcAddress("glXQueryExtensionsString"));
            const char* exts = queryExts ? queryExts(m_x11_dpy, screen) : nullptr;
            if (m_x11_win && hasExtension(exts, "GLX_EXT_buffer_age"))
            {
                m_glx_query_drawable = reinterpret_cast<GlxQueryDrawableFn>(
                    SDL_GL_GetProcAddress("glXQueryDrawable"));
                if (m_glx_query_drawable)
                {
                    m_backend = Backend::GlxBufferAge;
                    return;
                }
            }
            if (software_gl && m_x11_win && hasExtension(exts, "GLX_MESA_copy_sub_buffer"))
            {
                m_glx_copy_sub = reinterpret_cast<GlxCopySubBufferFn>(
                    SDL_GL_GetProcAddress("glXCopySubBufferMESA"));
                if (m_glx_copy_sub)
                {
                    m_backend = Backend::GlxCopySubBuffer;
                    return;
                }
            }
        }
    }

    Backend backend() const { return m_backend; }
    const char* backendName() const
    {
        switch (m_backend)
        {
        case Backend::EglBufferAge: return "egl_buffer_age";
        case Backend::GlxBufferAge: return "glx_buffer_age";
        case Backend::GlxCopySubBuffer: return "glx_copy_sub_buffer";
        default: return "full_only";
        }
    }

    void invalidate()
    {
        m_valid = false;
        m_lists.clear();
        m_history.clear();
    }

    // Draws the frame if anything changed (or force_full is set).
    // Returns true if pixels were drawn and present() should be called.
    bool draw(ImDrawData* dd, int fb_w, int fb_h, const ImVec4& bg, bool force_full)
    {
        m_last_drew = false;
        if (!dd || fb_w <= 0 || fb_h <= 0)
            return false;

        const ImVec2 o = dd->DisplayPos;
        const ImVec2 s = dd->FramebufferScale;
        const RectPx full_px { 0, 0, fb_w, fb_h };

        bool full = force_full || !m_valid || fb_w != m_w || fb_h != m_h
            || o.x != m_o.x || o.y != m_o.y || s.x != m_s.x || s.y != m_s.y
            || std::memcmp(&bg, &m_bg, sizeof bg) != 0;

        if (dd->Textures)
            for (const ImTextureData* t : *dd->Textures)
                if (t->Status != ImTextureStatus_OK)
                    full = true;

        const bool track_partial = (m_backend != Backend::FullOnly);

        // Compare draw lists against the previous presented frame.
        const int n = dd->CmdLists.Size;
        std::vector<ListState> now;
        now.reserve(n);

        bool any_change = full || (int)m_lists.size() != n;
        RectPx frame_dirty = emptyRect();

        for (int i = 0; i < n; i++)
        {
            const ImDrawList* l = dd->CmdLists[i];
            ListState ls;
            ls.name = l->_OwnerName;
            ls.vtx_count = l->VtxBuffer.Size;
            ls.idx_count = l->IdxBuffer.Size;
            ls.cmd_count = l->CmdBuffer.Size;
            ls.whole_hash = hashListWhole(l, &ls.has_callback);
            if (ls.has_callback)
                full = true;

            const bool matched_prev = !full && i < (int)m_lists.size()
                && m_lists[i].name == ls.name
                && m_lists[i].vtx_count == ls.vtx_count
                && m_lists[i].idx_count == ls.idx_count
                && m_lists[i].cmd_count == ls.cmd_count
                && m_lists[i].whole_hash == ls.whole_hash;

            if (matched_prev)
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
                            diffCommands(m_lists[i].cmds, ls.cmds, frame_dirty);
                        }
                    }
                }
            }
            now.push_back(std::move(ls));
        }

        // Lists that disappeared since last frame still need their old area cleared.
        if (track_partial && !full && (int)m_lists.size() > n)
        {
            for (int i = n; i < (int)m_lists.size(); i++)
                frame_dirty = unite(frame_dirty, m_lists[i].area);
        }

        if (!any_change)
        {
            // Keep cached per-command state that we moved into `now`.
            m_lists.swap(now);
            return false;
        }

        m_lists.swap(now);
        m_w = fb_w;
        m_h = fb_h;
        m_o = o;
        m_s = s;
        m_bg = bg;
        m_valid = true;

        if (full)
            frame_dirty = full_px;

        if (!full && isEmpty(frame_dirty))
        {
            // Hash differed only on empty/degenerate geometry outside viewport.
            return false;
        }

        // Determine what region of THIS back buffer must be redrawn.
        RectPx draw_dirty = full_px;
        if (track_partial && !full)
        {
            const int age = queryBufferAge();
            if (age == 1 && !m_history.empty())
            {
                draw_dirty = frame_dirty;
            }
            else if (age >= 2 && (size_t)(age - 1) <= m_history.size())
            {
                draw_dirty = frame_dirty;
                for (int k = 0; k < age - 1; k++)
                    draw_dirty = unite(draw_dirty, m_history[k]);
            }
            else
            {
                // age == 0 (fresh/reallocated buffer) or history too short: full redraw.
                draw_dirty = full_px;
            }
        }

        const bool is_full_draw = (draw_dirty.x0 == 0 && draw_dirty.y0 == 0
            && draw_dirty.x1 == fb_w && draw_dirty.y1 == fb_h);

        if (is_full_draw)
        {
            glDisable(GL_SCISSOR_TEST);
            glClearColor(bg.x, bg.y, bg.z, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            ImGui_ImplOpenGL3_RenderDrawData(dd);
        }
        else
        {
            renderPartial(dd, fb_h, o, s, bg, draw_dirty);
        }

        m_last_drew = true;
        m_last_frame_dirty = frame_dirty;
        m_last_draw_dirty = draw_dirty;
        m_last_was_full = is_full_draw;
        return true;
    }

    // Presents the drawn frame and records frame_dirty into swap history.
    void present()
    {
        if (!m_last_drew)
            return;

        if (m_backend == Backend::GlxCopySubBuffer && !m_last_was_full)
        {
            const RectPx& r = m_last_draw_dirty;
            m_glx_copy_sub(m_x11_dpy, m_x11_win, r.x0, m_h - r.y1, r.x1 - r.x0, r.y1 - r.y0);
        }
        else
        {
            SDL_GL_SwapWindow(m_window);
        }

        if (m_backend != Backend::FullOnly)
        {
            m_history.insert(m_history.begin(), m_last_frame_dirty);
            if (m_history.size() > 8)
                m_history.pop_back();
        }
        m_last_drew = false;
    }

  private:
    struct RectPx
    {
        int x0, y0, x1, y1; // top-down framebuffer pixels, half-open [x0, x1) x [y0, y1)
    };
    struct CmdState
    {
        Uint64 hash = 0;
        RectPx area {};
    };
    struct ListState
    {
        const char* name = nullptr;
        int vtx_count = 0;
        int idx_count = 0;
        int cmd_count = 0;
        bool has_callback = false;
        Uint64 whole_hash = 0;
        RectPx area {};
        std::vector<CmdState> cmds;
    };

    static RectPx emptyRect() { return { 1 << 29, 1 << 29, -(1 << 29), -(1 << 29) }; }
    static bool isEmpty(const RectPx& r) { return r.x0 >= r.x1 || r.y0 >= r.y1; }
    static RectPx unite(const RectPx& a, const RectPx& b)
    {
        if (isEmpty(a)) return b;
        if (isEmpty(b)) return a;
        return { std::min(a.x0, b.x0), std::min(a.y0, b.y0),
                 std::max(a.x1, b.x1), std::max(a.y1, b.y1) };
    }
    static bool intersects(const RectPx& a, const RectPx& b)
    {
        return !isEmpty(a) && !isEmpty(b)
            && a.x0 < b.x1 && a.x1 > b.x0 && a.y0 < b.y1 && a.y1 > b.y0;
    }

    static bool hasExtension(const char* exts, const char* name)
    {
        if (!exts || !name)
            return false;
        const size_t len = std::strlen(name);
        const char* p = exts;
        while ((p = std::strstr(p, name)) != nullptr)
        {
            const bool start_ok = (p == exts || p[-1] == ' ');
            const bool end_ok = (p[len] == '\0' || p[len] == ' ');
            if (start_ok && end_ok)
                return true;
            p += len;
        }
        return false;
    }

    // Fast 4-lane unrolled hash (breaks serial multiply chain for ~4x higher IPC).
    static Uint64 hashBytes(Uint64 h, const void* data, size_t n)
    {
        constexpr Uint64 k1 = 0x9E3779B97F4A7C15ull;
        constexpr Uint64 k2 = 0xBF58476D1CE4E5B9ull;
        constexpr Uint64 k3 = 0x94D049BB133111EBull;
        constexpr Uint64 k4 = 0xD6E8FEB86659FD93ull;
        const char* p = static_cast<const char*>(data);
        Uint64 a = h ^ k1, b = h + k2, c = h ^ k3, d = h + k4;
        for (; n >= 32; p += 32, n -= 32)
        {
            Uint64 v0, v1, v2, v3;
            std::memcpy(&v0, p + 0, 8);
            std::memcpy(&v1, p + 8, 8);
            std::memcpy(&v2, p + 16, 8);
            std::memcpy(&v3, p + 24, 8);
            a = (a ^ v0) * k1;
            b = (b ^ v1) * k2;
            c = (c ^ v2) * k3;
            d = (d ^ v3) * k4;
        }
        h = a ^ (b >> 17) ^ (c << 13) ^ (d >> 29);
        for (; n >= 8; p += 8, n -= 8)
        {
            Uint64 v;
            std::memcpy(&v, p, 8);
            h = (h ^ v) * k1;
        }
        if (n > 0)
        {
            Uint64 v = n;
            std::memcpy(&v, p, n);
            h = (h ^ v) * k1;
        }
        h ^= h >> 33;
        h *= k2;
        return h ^ (h >> 33);
    }

    static Uint64 hashListWhole(const ImDrawList* l, bool* has_callback)
    {
        *has_callback = false;
        Uint64 h = 0x517CC1B727220A95ull;
        h = hashBytes(h, l->VtxBuffer.Data, l->VtxBuffer.size_in_bytes());
        h = hashBytes(h, l->IdxBuffer.Data, l->IdxBuffer.size_in_bytes());
        for (const ImDrawCmd& c : l->CmdBuffer)
        {
            if (c.UserCallback != nullptr)
                *has_callback = true;
            const Uint64 meta[4] = {
                (Uint64)c.GetTexID(),
                ((Uint64)c.ElemCount << 32) | c.VtxOffset,
                ((Uint64)c.IdxOffset << 32) | (Uint64)(c.UserCallback != nullptr),
                0
            };
            h = hashBytes(h, &c.ClipRect, sizeof c.ClipRect);
            h = hashBytes(h, meta, 24);
        }
        return h;
    }

    // Computes per-command normalized hashes and pixel bounding boxes.
    // Hashing referenced vertices directly makes each command immune to
    // ImDrawListSplitter channel interleaving and VtxOffset/IdxOffset shifts.
    static void buildCmdStates(const ImDrawList* l, const ImVec2& o, const ImVec2& s,
        int fb_w, int fb_h, ListState& out)
    {
        out.cmds.clear();
        out.cmds.reserve(l->CmdBuffer.Size);
        out.area = emptyRect();

        const ImDrawVert* vtx = l->VtxBuffer.Data;
        const ImDrawIdx* idx = l->IdxBuffer.Data;

        for (const ImDrawCmd& c : l->CmdBuffer)
        {
            CmdState cs;
            cs.area = emptyRect();
            Uint64 h = 0x243F6A8885A308D3ull;
            const Uint64 hdr[2] = { (Uint64)c.GetTexID(), (Uint64)c.ElemCount };
            h = hashBytes(h, &c.ClipRect, sizeof c.ClipRect);
            h = hashBytes(h, hdr, sizeof hdr);

            if (c.ElemCount > 0 && c.UserCallback == nullptr)
            {
                float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
                const unsigned int voff = c.VtxOffset;
                const ImDrawIdx* ip = idx + c.IdxOffset;
                const unsigned int count = c.ElemCount;
                constexpr Uint64 k1 = 0x9E3779B97F4A7C15ull;
                constexpr Uint64 k2 = 0xBF58476D1CE4E5B9ull;
                Uint64 ha = h, hb = h ^ k2;

                for (unsigned int k = 0; k < count; k++)
                {
                    const ImDrawVert& v = vtx[voff + ip[k]];
                    if (v.pos.x < x0) x0 = v.pos.x;
                    if (v.pos.y < y0) y0 = v.pos.y;
                    if (v.pos.x > x1) x1 = v.pos.x;
                    if (v.pos.y > y1) y1 = v.pos.y;
                    Uint64 w0, w1;
                    Uint32 w2;
                    std::memcpy(&w0, &v.pos, 8);
                    std::memcpy(&w1, &v.uv, 8);
                    std::memcpy(&w2, &v.col, 4);
                    ha = (ha ^ w0) * k1;
                    hb = (hb ^ w1 ^ ((Uint64)w2 << 32)) * k2;
                }
                h = ha ^ (hb >> 17) ^ (hb << 23);

                // Clamp vertex bbox to ClipRect, then convert to framebuffer pixels
                // with a 1-pixel safety margin for AA / subpixel rasterization.
                x0 = std::fmax(x0, c.ClipRect.x);
                y0 = std::fmax(y0, c.ClipRect.y);
                x1 = std::fmin(x1, c.ClipRect.z);
                y1 = std::fmin(y1, c.ClipRect.w);
                if (x0 < x1 && y0 < y1)
                {
                    const int px0 = std::clamp((int)std::floor((x0 - o.x) * s.x) - 1, 0, fb_w);
                    const int py0 = std::clamp((int)std::floor((y0 - o.y) * s.y) - 1, 0, fb_h);
                    const int px1 = std::clamp((int)std::ceil((x1 - o.x) * s.x) + 1, 0, fb_w);
                    const int py1 = std::clamp((int)std::ceil((y1 - o.y) * s.y) + 1, 0, fb_h);
                    if (px0 < px1 && py0 < py1)
                        cs.area = { px0, py0, px1, py1 };
                }
            }
            cs.hash = h;
            out.area = unite(out.area, cs.area);
            out.cmds.push_back(cs);
        }
    }

    static void diffCommands(const std::vector<CmdState>& old_cmds,
        const std::vector<CmdState>& new_cmds, RectPx& dirty)
    {
        const size_t n_old = old_cmds.size();
        const size_t n_new = new_cmds.size();
        const size_t n_common = std::min(n_old, n_new);
        for (size_t i = 0; i < n_common; i++)
        {
            if (old_cmds[i].hash != new_cmds[i].hash)
            {
                dirty = unite(dirty, old_cmds[i].area);
                dirty = unite(dirty, new_cmds[i].area);
            }
        }
        for (size_t i = n_common; i < n_old; i++)
            dirty = unite(dirty, old_cmds[i].area);
        for (size_t i = n_common; i < n_new; i++)
            dirty = unite(dirty, new_cmds[i].area);
    }

    int queryBufferAge()
    {
        if (m_backend == Backend::EglBufferAge)
        {
            int age = 0;
            if (m_egl_query_surface(m_egl_dpy, m_egl_surf, 0x313D /*EGL_BUFFER_AGE_EXT*/, &age))
                return age;
            return 0;
        }
        if (m_backend == Backend::GlxBufferAge)
        {
            unsigned int age = 0;
            m_glx_query_drawable(m_x11_dpy, m_x11_win, 0x20F4 /*GLX_BACK_BUFFER_AGE_EXT*/, &age);
            return (int)age;
        }
        if (m_backend == Backend::GlxCopySubBuffer)
            return 1; // back buffer is preserved across glXCopySubBufferMESA
        return 0;
    }

    // Converts a pixel coordinate to a display-space float that converts back
    // to the exact target integer under imgui_impl_opengl3's `(int)((x - o) * s)`.
    static float pxToDisp(int px, float o, float s)
    {
        float d = o + (float)px / s;
        if ((int)((d - o) * s) < px)
            d = std::nextafterf(d, 1e30f);
        return d;
    }

    void renderPartial(ImDrawData* dd, int fb_h, const ImVec2& o, const ImVec2& s,
        const ImVec4& bg, const RectPx& dirty)
    {
        // Clear only the dirty rectangle.
        glEnable(GL_SCISSOR_TEST);
        glScissor(dirty.x0, fb_h - dirty.y1, dirty.x1 - dirty.x0, dirty.y1 - dirty.y0);
        glClearColor(bg.x, bg.y, bg.z, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        // Temporarily filter dd->CmdLists to only lists intersecting `dirty`,
        // and clip their commands' ClipRect to the exact pixel intersection
        // with `dirty` (exact even at fractional DPI scales).
        struct SavedClip { ImDrawCmd* cmd; ImVec4 orig; };
        std::vector<SavedClip> saved_clips;
        ImVector<ImDrawList*> filtered;
        filtered.reserve(dd->CmdLists.Size);

        for (int li = 0; li < dd->CmdLists.Size; li++)
        {
            if (!intersects(m_lists[li].area, dirty))
                continue;
            ImDrawList* l = dd->CmdLists[li];
            bool any_cmd = false;
            for (int ci = 0; ci < l->CmdBuffer.Size; ci++)
            {
                ImDrawCmd& c = l->CmdBuffer[ci];
                if (!intersects(m_lists[li].cmds[ci].area, dirty))
                {
                    saved_clips.push_back({ &c, c.ClipRect });
                    c.ClipRect = ImVec4(0, 0, 0, 0);
                    continue;
                }
                // Match imgui_impl_opengl3.cpp's exact integer scissor box for `c`,
                // intersect it with `dirty`, and write back exact display coords.
                const float cmin_x = (c.ClipRect.x - o.x) * s.x;
                const float cmin_y = (c.ClipRect.y - o.y) * s.y;
                const float cmax_x = (c.ClipRect.z - o.x) * s.x;
                const float cmax_y = (c.ClipRect.w - o.y) * s.y;
                const int fx0 = (int)cmin_x;
                const int fw = (int)(cmax_x - cmin_x);
                const int fy_gl = (int)((float)fb_h - cmax_y);
                const int fh = (int)(cmax_y - cmin_y);
                const int fy1 = fb_h - fy_gl;
                const int fy0 = fy1 - fh;

                const int ix0 = std::max(fx0, dirty.x0);
                const int ix1 = std::min(fx0 + fw, dirty.x1);
                const int iy0 = std::max(fy0, dirty.y0);
                const int iy1 = std::min(fy1, dirty.y1);

                saved_clips.push_back({ &c, c.ClipRect });
                if (ix0 >= ix1 || iy0 >= iy1)
                {
                    c.ClipRect = ImVec4(0, 0, 0, 0);
                }
                else
                {
                    any_cmd = true;
                    c.ClipRect.x = pxToDisp(ix0, o.x, s.x);
                    c.ClipRect.y = pxToDisp(iy0, o.y, s.y);
                    c.ClipRect.z = pxToDisp(ix1, o.x, s.x);
                    c.ClipRect.w = pxToDisp(iy1, o.y, s.y);
                }
            }
            if (any_cmd)
                filtered.push_back(l);
        }

        if (!filtered.empty())
        {
            ImVector<ImDrawList*> orig_lists;
            orig_lists.swap(dd->CmdLists);
            dd->CmdLists.swap(filtered);
            const int orig_count = dd->CmdListsCount;
            dd->CmdListsCount = dd->CmdLists.Size;

            ImGui_ImplOpenGL3_RenderDrawData(dd);

            dd->CmdListsCount = orig_count;
            dd->CmdLists.swap(filtered);
            dd->CmdLists.swap(orig_lists);
        }

        for (const SavedClip& sc : saved_clips)
            sc.cmd->ClipRect = sc.orig;

        glDisable(GL_SCISSOR_TEST);
    }

    using EglQuerySurfaceFn = unsigned int (*)(void*, void*, int, int*);
    using GlxQueryDrawableFn = void (*)(void*, unsigned long, int, unsigned int*);
    using GlxCopySubBufferFn = void (*)(void*, unsigned long, int, int, int, int);

    SDL_Window* m_window = nullptr;
    Backend m_backend = Backend::FullOnly;

    void* m_egl_dpy = nullptr;
    void* m_egl_surf = nullptr;
    EglQuerySurfaceFn m_egl_query_surface = nullptr;

    void* m_x11_dpy = nullptr;
    unsigned long m_x11_win = 0;
    GlxQueryDrawableFn m_glx_query_drawable = nullptr;
    GlxCopySubBufferFn m_glx_copy_sub = nullptr;

    bool m_valid = false;
    int m_w = 0, m_h = 0;
    ImVec2 m_o {}, m_s {};
    ImVec4 m_bg {};
    std::vector<ListState> m_lists;
    std::vector<RectPx> m_history;

    bool m_last_drew = false;
    bool m_last_was_full = true;
    RectPx m_last_frame_dirty {};
    RectPx m_last_draw_dirty {};
};
