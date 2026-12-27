// UUEPBS - mesh overlay prototype (see mesh_overlay.hpp)
#include "mesh_overlay.hpp"

#include "../core/mesh_probe.hpp"
#include "../core/mesh_sculpt.hpp"
#include "../core/mesh_topology.hpp"
#include "../core/morph_file.hpp"
#include "../core/presets.hpp"
#include "../core/registry.hpp"
#include "gpu_readback.hpp"
#include "input_block.hpp"
#include "pose_hook.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

namespace uuepbs::overlay
{
    namespace
    {
        using Clock = std::chrono::steady_clock;
        constexpr wchar_t kClass[] = L"UUEPBS_MeshOverlay";
        constexpr double kPi = 3.14159265358979323846;

        // ---- shared state (UI thread, bridge thread, overlay thread) ------------------------------------
        std::mutex g_lock;
        std::function<void(const std::string&)> g_log;
        Settings g_settings;
        Status g_status;
        std::vector<RigChoice> g_rigs;
        std::string g_active_actor{kPlayerActor};
        uintptr_t g_chosen{}; // 0 = the active character's main mesh
        bridge::MeshViewSample g_sample;
        bool g_reload{true};
        std::vector<uint8_t> g_selected;
        mesh::Lod g_lod; // read under g_lock by selection helpers; written by the overlay thread
        std::string g_export_folder;
        struct Pending
        {
            SculptCommand command;
            std::string name;
        };
        std::vector<Pending> g_commands; // from the window, carried out by the overlay thread
        MorphStore g_store;
        Clock::time_point g_window_frame{}; // the window last drawn (the sculpt keys only work while it is)
        bool g_text_input{};
        std::atomic<bool> g_owns_undo{false};
        std::atomic<bool> g_running{false};
        std::thread g_thread;

        void log(const std::string& text)
        {
            std::function<void(const std::string&)> f;
            {
                std::lock_guard guard(g_lock);
                f = g_log;
            }
            if (f)
            {
                f("mesh overlay: " + text);
            }
        }

        uintptr_t chosen_locked()
        {
            if (g_chosen)
            {
                for (const RigChoice& r : g_rigs)
                {
                    if (r.address == g_chosen)
                    {
                        return g_chosen;
                    }
                }
            }
            for (const RigChoice& r : g_rigs)
            {
                if (r.actor == g_active_actor && r.primary)
                {
                    return r.address;
                }
            }
            return g_rigs.empty() ? 0 : g_rigs.front().address;
        }

        const RigChoice* rig_locked(uintptr_t a)
        {
            for (const RigChoice& r : g_rigs)
            {
                if (r.address == a)
                {
                    return &r;
                }
            }
            return nullptr;
        }

        // ---- reading engine values natively ----------------------------------------------------------

        bool read(uintptr_t a, void* out, size_t n) { return hook::safe_read(a, out, n); }

        double angle_diff(double a, double b)
        {
            double d = std::fmod(a - b, 360.0);
            if (d > 180.0)
            {
                d -= 360.0;
            }
            if (d < -180.0)
            {
                d += 360.0;
            }
            return std::fabs(d);
        }

        // An FTransform (float or double) at `at`.
        bool transform_at(uintptr_t at, bool dbl, Xform& out)
        {
            if (dbl)
            {
                return read(at, &out, sizeof(Xform));
            }
            XformF f{};
            if (!read(at, &f, sizeof(f)))
            {
                return false;
            }
            for (int k = 0; k < 4; ++k)
            {
                out.rot[k] = f.rot[k];
                out.pos[k] = f.pos[k];
                out.scl[k] = f.scl[k];
            }
            return true;
        }

        bool looks_like(const Xform& x, const double loc[3], const double scale[3], double tolerance)
        {
            const double qn = x.rot[0] * x.rot[0] + x.rot[1] * x.rot[1] + x.rot[2] * x.rot[2] + x.rot[3] * x.rot[3];
            if (!(qn > 0.98 && qn < 1.02))
            {
                return false;
            }
            for (int k = 0; k < 3; ++k)
            {
                if (!(std::fabs(x.pos[k] - loc[k]) <= tolerance && std::fabs(x.scl[k] - scale[k]) <= 1e-3 + std::fabs(scale[k]) * 1e-3))
                {
                    return false;
                }
            }
            return true;
        }

        // USceneComponent::ComponentToWorld (not reflected): the FTransform that matches what the engine reported.
        int find_component_to_world(uintptr_t comp, bool dbl, const bridge::MeshViewSample& s)
        {
            for (uint32_t off = 0x80; off < 0x800; off += 16)
            {
                Xform x{};
                if (transform_at(comp + off, dbl, x) && looks_like(x, s.location, s.scale, 0.5))
                {
                    return static_cast<int>(off);
                }
            }
            return -1;
        }

        struct Pov
        {
            double loc[3]{}, rot[3]{}, fov{};
        };

        bool pov_at(uintptr_t at, bool dbl, Pov& p)
        {
            if (dbl)
            {
                double v[6];
                float fov;
                if (!read(at, v, sizeof(v)) || !read(at + 48, &fov, 4))
                {
                    return false;
                }
                std::copy(v, v + 3, p.loc);
                std::copy(v + 3, v + 6, p.rot);
                p.fov = fov;
                return true;
            }
            float v[7];
            if (!read(at, v, sizeof(v)))
            {
                return false;
            }
            for (int k = 0; k < 3; ++k)
            {
                p.loc[k] = v[k];
                p.rot[k] = v[3 + k];
            }
            p.fov = v[6];
            return true;
        }

        // APlayerCameraManager::CameraCachePrivate.POV: Location, Rotation, FOV back to back (FMinimalViewInfo).
        int find_pov(uintptr_t pcm, bool dbl, const bridge::MeshViewSample& s)
        {
            for (uint32_t off = 0x100; off < 0x4000; off += 4)
            {
                Pov p;
                if (!pov_at(pcm + off, dbl, p))
                {
                    continue;
                }
                bool ok = std::fabs(p.fov - s.fov) < 0.05;
                for (int k = 0; k < 3 && ok; ++k)
                {
                    ok = std::fabs(p.loc[k] - s.camera_location[k]) < 0.5 && angle_diff(p.rot[k], s.camera_rotation[k]) < 0.05;
                }
                if (ok)
                {
                    return static_cast<int>(off);
                }
            }
            return -1;
        }

        mesh::Mat rotator_matrix(const double rot[3], const double loc[3], const double scale[3])
        {
            const double d2r = kPi / 180.0;
            const double sp = std::sin(rot[0] * d2r), cp = std::cos(rot[0] * d2r), sy = std::sin(rot[1] * d2r), cy = std::cos(rot[1] * d2r),
                         sr = std::sin(rot[2] * d2r), cr = std::cos(rot[2] * d2r);
            mesh::Mat m;
            const double axes[3][3] = {{cp * cy, cp * sy, sp},
                                       {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp},
                                       {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp}};
            for (int r = 0; r < 3; ++r)
            {
                for (int c = 0; c < 3; ++c)
                {
                    m.m[r][c] = axes[r][c] * scale[r];
                }
                m.m[3][r] = loc[r];
            }
            return m;
        }

        // The component-space pose the engine finished this frame (the buffer the pose hook edits).
        bool read_pose(uintptr_t comp, const PoseLayout& layout, size_t bones, std::vector<mesh::Mat>& out)
        {
            if (!layout.valid())
            {
                return false;
            }
            int32_t index = 0;
            if (!read(comp + layout.read_index, &index, 4) || (index != 0 && index != 1))
            {
                return false;
            }
            RawArray a{};
            if (!read(comp + layout.buffers + static_cast<uintptr_t>(index) * layout.array_stride, &a, sizeof(a)) || !a.data || a.num <= 0 ||
                static_cast<size_t>(a.num) != bones)
            {
                return false;
            }
            std::vector<uint8_t> raw(static_cast<size_t>(a.num) * layout.elem_size);
            if (!read(reinterpret_cast<uintptr_t>(a.data), raw.data(), raw.size()))
            {
                return false;
            }
            out.resize(bones);
            for (size_t b = 0; b < bones; ++b)
            {
                Xform x{};
                if (layout.elem_size == 96)
                {
                    std::memcpy(&x, raw.data() + b * 96, 96);
                }
                else
                {
                    XformF f{};
                    std::memcpy(&f, raw.data() + b * 48, 48);
                    for (int k = 0; k < 4; ++k)
                    {
                        x.rot[k] = f.rot[k];
                        x.pos[k] = f.pos[k];
                        x.scl[k] = f.scl[k];
                    }
                }
                out[b] = mesh::to_matrix(x);
            }
            return true;
        }

        // ---- the game window ----------------------------------------------------------------------------

        struct FindGame
        {
            HWND best{};
            long area{};
        };

        BOOL CALLBACK each_window(HWND hwnd, LPARAM lp)
        {
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd) || IsIconic(hwnd))
            {
                return TRUE;
            }
            wchar_t cls[64]{};
            GetClassNameW(hwnd, cls, 64);
            if (std::wstring(cls).rfind(L"UUEPBS", 0) == 0 || GetWindow(hwnd, GW_OWNER))
            {
                return TRUE; // our own windows, tool / owned windows (console)
            }
            RECT r{};
            GetClientRect(hwnd, &r);
            const long area = (r.right - r.left) * (r.bottom - r.top);
            auto* f = reinterpret_cast<FindGame*>(lp);
            if (area > f->area)
            {
                f->area = area;
                f->best = hwnd;
            }
            return TRUE;
        }

        HWND game_window()
        {
            FindGame f;
            EnumWindows(each_window, reinterpret_cast<LPARAM>(&f));
            return f.best;
        }

        bool our_process_in_front()
        {
            DWORD pid = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &pid);
            return pid == GetCurrentProcessId();
        }

        // ---- drawing ------------------------------------------------------------------------------------

        struct Canvas
        {
            HDC dc{};
            HBITMAP bitmap{};
            HGDIOBJ old{};
            uint32_t* bits{};
            int stride{0}, rows{0}; // allocated size
            int w{0}, h{0};         // the part in use this frame

            void ensure(int width, int height)
            {
                if (width <= stride && height <= rows && bits)
                {
                    return;
                }
                release();
                stride = std::max(width, 64);
                rows = std::max(height, 64);
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
                bi.bmiHeader.biWidth = stride;
                bi.bmiHeader.biHeight = -rows; // top-down
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                dc = CreateCompatibleDC(nullptr);
                void* p = nullptr;
                bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
                bits = static_cast<uint32_t*>(p);
                old = SelectObject(dc, bitmap);
            }

            void release()
            {
                if (dc)
                {
                    SelectObject(dc, old);
                    DeleteObject(bitmap);
                    DeleteDC(dc);
                }
                dc = nullptr;
                bitmap = nullptr;
                bits = nullptr;
                stride = rows = 0;
            }

            void clear(int width, int height)
            {
                ensure(width, height);
                w = width;
                h = height;
                for (int y = 0; y < h; ++y)
                {
                    std::memset(bits + static_cast<size_t>(y) * stride, 0, static_cast<size_t>(w) * 4);
                }
            }

            void blend(int x, int y, uint32_t c) // premultiplied 0xAARRGGBB over the pixel
            {
                if (x < 0 || y < 0 || x >= w || y >= h)
                {
                    return;
                }
                uint32_t& d = bits[static_cast<size_t>(y) * stride + x];
                const uint32_t a = c >> 24, inv = 255 - a;
                uint32_t out = 0;
                for (int s = 0; s < 32; s += 8)
                {
                    const uint32_t sc = (c >> s) & 0xFF, dc_ = (d >> s) & 0xFF;
                    out |= std::min<uint32_t>(255, sc + (dc_ * inv + 127) / 255) << s;
                }
                d = out;
            }

            void dot(float fx, float fy, int size, uint32_t c)
            {
                const int x0 = static_cast<int>(fx) - size / 2, y0 = static_cast<int>(fy) - size / 2;
                for (int y = 0; y < size; ++y)
                {
                    for (int x = 0; x < size; ++x)
                    {
                        blend(x0 + x, y0 + y, c);
                    }
                }
            }

            void line(float ax, float ay, float bx, float by, uint32_t c)
            {
                int x0 = static_cast<int>(ax), y0 = static_cast<int>(ay), x1 = static_cast<int>(bx), y1 = static_cast<int>(by);
                if ((x0 < 0 && x1 < 0) || (y0 < 0 && y1 < 0) || (x0 >= w && x1 >= w) || (y0 >= h && y1 >= h))
                {
                    return;
                }
                const int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
                if (dx > 4000 || -dy > 4000)
                {
                    return; // a vertex behind the camera projected far away
                }
                int err = dx + dy;
                while (true)
                {
                    blend(x0, y0, c);
                    if (x0 == x1 && y0 == y1)
                    {
                        break;
                    }
                    const int e2 = 2 * err;
                    if (e2 >= dy)
                    {
                        err += dy;
                        x0 += sx;
                    }
                    if (e2 <= dx)
                    {
                        err += dx;
                        y0 += sy;
                    }
                }
            }

            void circle(float cx, float cy, float r, uint32_t c)
            {
                const int steps = std::clamp(static_cast<int>(r * 0.8f), 24, 256);
                for (int i = 0; i < steps; ++i)
                {
                    const double a0 = 2.0 * kPi * i / steps, a1 = 2.0 * kPi * (i + 1) / steps;
                    line(cx + static_cast<float>(std::cos(a0) * r), cy + static_cast<float>(std::sin(a0) * r), cx + static_cast<float>(std::cos(a1) * r),
                         cy + static_cast<float>(std::sin(a1) * r), c);
                }
            }
        };

        uint32_t scaled(uint32_t c, float alpha) // premultiplied colour times alpha
        {
            uint32_t out = 0;
            for (int s = 0; s < 32; s += 8)
            {
                out |= static_cast<uint32_t>(std::lround(((c >> s) & 0xFF) * alpha)) << s;
            }
            return out;
        }

        // ---- the overlay thread -------------------------------------------------------------------------

        struct Input
        {
            float x{-1}, y{-1};
            bool add{}, remove{}; // left / right button held (brush)
            bool middle{};
            bool left_shift{}, middle_shift{}; // pressed with Shift: move / rotate the selection
            int left_clicks{}, right_clicks{}, middle_clicks{}; // presses since the last frame
            float wheel{}, wheel_shift{};      // notches; with Shift: scale the selection
        };
        Input g_input; // overlay thread only (the window procedure runs there too)

        void release_if_idle()
        {
            if (!g_input.add && !g_input.remove && !g_input.middle)
            {
                ReleaseCapture();
            }
        }

        LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
        {
            switch (msg)
            {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE; // never take the focus from the game or the slider window
            case WM_MOUSEMOVE:
                g_input.x = static_cast<float>(GET_X_LPARAM(lp));
                g_input.y = static_cast<float>(GET_Y_LPARAM(lp));
                return 0;
            case WM_LBUTTONDOWN:
            case WM_LBUTTONDBLCLK:
                g_input.add = true;
                g_input.left_shift = (wp & MK_SHIFT) != 0;
                ++g_input.left_clicks;
                SetCapture(hwnd);
                return 0;
            case WM_LBUTTONUP:
                g_input.add = false;
                release_if_idle();
                return 0;
            case WM_RBUTTONDOWN:
            case WM_RBUTTONDBLCLK:
                g_input.remove = true;
                ++g_input.right_clicks;
                SetCapture(hwnd);
                return 0;
            case WM_RBUTTONUP:
                g_input.remove = false;
                release_if_idle();
                return 0;
            case WM_MBUTTONDOWN:
            case WM_MBUTTONDBLCLK:
                g_input.middle = true;
                g_input.middle_shift = (wp & MK_SHIFT) != 0;
                ++g_input.middle_clicks;
                SetCapture(hwnd);
                return 0;
            case WM_MBUTTONUP:
                g_input.middle = false;
                release_if_idle();
                return 0;
            case WM_MOUSEWHEEL:
                ((GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) ? g_input.wheel_shift : g_input.wheel) +=
                    static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
                return 0;
            case WM_SETCURSOR:
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
                return TRUE;
            case WM_NCHITTEST:
                return HTCLIENT;
            default:
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
        }

        class Worker
        {
          public:
            void run()
            {
                WNDCLASSEXW wc{};
                wc.cbSize = sizeof(wc);
                wc.lpfnWndProc = proc;
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = kClass;
                RegisterClassExW(&wc);
                m_hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, L"UUEPBS mesh overlay",
                                         WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
                while (g_running)
                {
                    MSG msg;
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
                    {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    const auto t0 = Clock::now();
                    int fps = 30;
                    if (!step(fps))
                    {
                        hide();
                        idle();
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        continue;
                    }
                    const auto spent = Clock::now() - t0;
                    const auto frame = std::chrono::microseconds(1000000 / std::clamp(fps, 5, 120));
                    if (spent < frame)
                    {
                        std::this_thread::sleep_for(frame - spent);
                    }
                }
                hide();
                m_canvas.release();
                DestroyWindow(m_hwnd);
                UnregisterClassW(kClass, GetModuleHandleW(nullptr));
            }

          private:
            void hide()
            {
                input_block::set(false, nullptr, nullptr); // the game gets its input back whenever the overlay is not up
                g_owns_undo.store(false);
                if (m_sculpt && m_sculpt->stroking())
                {
                    m_sculpt->stroke_end(); // a stroke keeps what it did so far
                    sync();
                }
                if (m_sculpt && m_sculpt->active())
                {
                    m_sculpt->cancel(); // a transform does not outlive the overlay (alt-tab, window closed)
                    sync();
                    Settings s;
                    {
                        std::lock_guard guard(g_lock);
                        s = g_settings;
                    }
                    push_to_game(s, true); // ... nor stays half done on the game's mesh
                }
                m_drag = Drag::None;
                if (m_visible)
                {
                    ShowWindow(m_hwnd, SW_HIDE);
                    m_visible = false;
                }
            }

            void set_state(const std::string& state)
            {
                std::lock_guard guard(g_lock);
                g_status.state = state;
            }

            // false: nothing to draw right now
            bool step(int& fps)
            {
                Settings s;
                bridge::MeshViewSample sample;
                uintptr_t rig = 0;
                bool reload = false;
                RigChoice choice, leader;
                {
                    std::lock_guard guard(g_lock);
                    s = g_settings;
                    sample = g_sample;
                    rig = chosen_locked();
                    reload = g_reload;
                    if (const RigChoice* r = rig_locked(rig))
                    {
                        choice = *r;
                        if (r->view_only)
                        {
                            // a mesh nothing edits: its pose may come from its character's main mesh (leader pose)
                            for (const RigChoice& m : g_rigs)
                            {
                                if (!m.view_only && m.primary && m.actor == r->actor)
                                {
                                    leader = m;
                                    break;
                                }
                            }
                        }
                    }
                }
                fps = s.fps;
                m_nanite = sample.valid && sample.nanite;
                if (!s.shown)
                {
                    set_state("off");
                    return false;
                }
                if (!rig)
                {
                    set_state("no character mesh tracked yet");
                    return false;
                }
                if (!sample.valid || sample.component != rig)
                {
                    set_state("waiting for the script to report the mesh and the camera");
                    return false;
                }
                const PoseLayout layout = Registry::instance().layout();
                if (!layout.valid())
                {
                    set_state("waiting for the pose hook (the overlay reads the same pose buffer)");
                    return false;
                }
                const bool dbl = layout.elem_size == 96;
                if (reload || m_rig != rig || m_mesh != sample.mesh)
                {
                    load(sample, choice, s.lod, dbl);
                }
                if (!m_ok)
                {
                    return false;
                }

                // ---- where everything is this frame
                std::vector<mesh::Mat> pose;
                if (read_pose(rig, layout, choice.bones.size(), pose))
                {
                    m_pose_source = "its own";
                }
                else if (leader.address && leader.address != rig && read_pose(leader.address, layout, leader.bones.size(), m_leader_pose))
                {
                    // no pose of its own (UE leader pose / a follower mesh): the main mesh's bones of the same names
                    if (m_map_rig != rig || m_map_leader != leader.address || m_map.size() != choice.bones.size())
                    {
                        m_map = mesh::map_bones(choice.bones, leader.bones);
                        m_map_rig = rig;
                        m_map_leader = leader.address;
                    }
                    const size_t mapped = mesh::follow_pose(m_map, choice.parents, m_bind, m_leader_pose, pose);
                    if (mapped * 4 < pose.size())
                    {
                        set_state("this mesh has no pose of its own, and only " + std::to_string(mapped) + " of its " + std::to_string(pose.size()) +
                                  " bones are in the main mesh");
                        return false;
                    }
                    m_pose_source = "the main mesh, by bone name (" + std::to_string(mapped) + " of " + std::to_string(pose.size()) + " bones)";
                }
                else
                {
                    set_state("the mesh's pose cannot be read (bone count changed?) - Read mesh again");
                    return false;
                }
                if (m_bind.size() != pose.size())
                {
                    set_state("no bind pose for this mesh (no reference pose from the script)");
                    return false;
                }
                // component to world: native once found, else the script's last report
                mesh::Mat to_world = rotator_matrix(sample.rotation, sample.location, sample.scale);
                bool native_xf = false;
                if (m_ctw < 0 || m_ctw_sample != sample.location[0] + sample.location[1] * 3.0 + sample.location[2] * 7.0)
                {
                    m_ctw_sample = sample.location[0] + sample.location[1] * 3.0 + sample.location[2] * 7.0;
                    Xform x{};
                    if (m_ctw < 0 || !transform_at(rig + m_ctw, dbl, x) || !looks_like(x, sample.location, sample.scale, 300.0))
                    {
                        m_ctw = find_component_to_world(rig, dbl, sample);
                        if (m_ctw >= 0)
                        {
                            log("ComponentToWorld at component+" + hex(static_cast<uint32_t>(m_ctw)));
                        }
                    }
                }
                if (m_ctw >= 0)
                {
                    Xform x{};
                    if (transform_at(rig + m_ctw, dbl, x))
                    {
                        to_world = mesh::to_matrix(x);
                        native_xf = true;
                    }
                }
                // camera: native once found, else the script's last report
                Pov pov;
                std::copy(sample.camera_location, sample.camera_location + 3, pov.loc);
                std::copy(sample.camera_rotation, sample.camera_rotation + 3, pov.rot);
                pov.fov = sample.fov;
                bool native_cam = false;
                if (sample.camera)
                {
                    const double key = sample.camera_location[0] + sample.camera_rotation[1] * 13.0 + sample.fov;
                    if (m_pov < 0 || m_pcm != sample.camera || m_pov_sample != key)
                    {
                        m_pov_sample = key;
                        Pov check;
                        if (m_pcm != sample.camera || m_pov < 0 || !pov_at(sample.camera + m_pov, dbl, check) || std::fabs(check.fov - sample.fov) > 5.0)
                        {
                            m_pcm = sample.camera;
                            m_pov = find_pov(sample.camera, dbl, sample);
                            if (m_pov >= 0)
                            {
                                log("camera POV at camera manager+" + hex(static_cast<uint32_t>(m_pov)));
                            }
                        }
                    }
                    if (m_pov >= 0)
                    {
                        native_cam = pov_at(sample.camera + m_pov, dbl, pov);
                    }
                }

                HWND game = game_window();
                if (!game || !our_process_in_front())
                {
                    set_state("hidden while the game is not in front");
                    return false;
                }
                // picking: the game's own input is kept from it (its message pump, input_block.hpp)
                input_block::set(s.pick && s.block_input, game, m_hwnd);
                RECT client{};
                GetClientRect(game, &client);
                POINT origin{0, 0};
                ClientToScreen(game, &origin);
                const int cw = client.right - client.left, ch = client.bottom - client.top;
                if (cw < 16 || ch < 16)
                {
                    return false;
                }

                // ---- skin, project, hide what is behind
                const auto t0 = Clock::now();
                mesh::skin(m_lod, m_bind, pose, to_world, m_world);
                mesh::View view;
                std::copy(pov.loc, pov.loc + 3, view.location);
                std::copy(pov.rot, pov.rot + 3, view.rotation);
                view.fov = pov.fov;
                view.width = cw;
                view.height = ch;
                mesh::project(view, m_world, m_screen);
                const size_t n = m_screen.size();
                m_visible_mask.assign(n, 1);
                const bool depth = s.depth_test && !m_lod.indices.empty();
                if (depth)
                {
                    if (m_depth.width() != static_cast<int>(cw * 0.5f) || m_depth.height() != static_cast<int>(ch * 0.5f))
                    {
                        m_depth.resize(cw, ch, 0.5f);
                    }
                    m_depth.clear();
                    m_depth.triangles(m_screen, m_lod.indices);
                }
                size_t shown = 0;
                float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                for (size_t i = 0; i < n; ++i)
                {
                    const mesh::Screen& p = m_screen[i];
                    const bool in = p.depth >= 1.0f && p.x >= -64 && p.y >= -64 && p.x < cw + 64 && p.y < ch + 64 && (!depth || m_depth.visible(p));
                    m_visible_mask[i] = in ? 1 : 0;
                    if (in)
                    {
                        ++shown;
                        x0 = std::min(x0, p.x);
                        y0 = std::min(y0, p.y);
                        x1 = std::max(x1, p.x);
                        y1 = std::max(y1, p.y);
                    }
                }

                // ---- picking and sculpting
                std::vector<uint8_t> selected;
                Input in;
                bool keys = false;
                {
                    std::lock_guard guard(g_lock);
                    in = g_input;
                    g_input.left_clicks = g_input.right_clicks = g_input.middle_clicks = 0;
                    g_input.wheel_shift = 0.0f;
                    keys = Clock::now() - g_window_frame < std::chrono::milliseconds(500) && !g_text_input;
                }
                POINT cursor{};
                GetCursorPos(&cursor);
                const bool over = cursor.x >= origin.x && cursor.y >= origin.y && cursor.x < origin.x + cw && cursor.y < origin.y + ch;
                // the sculpt keys: only while picking with the mouse over the game and the window open
                keys = keys && s.pick && over;
                g_owns_undo.store(keys);
                commands();
                const bool busy = sculpt_frame(s, in, keys, view, pose, to_world);
                if (m_drag != Drag::None || (m_sculpt && m_sculpt->stroking()))
                {
                    fps = std::max(fps, 60); // the mouse drives the mesh: as smooth as the overlay can
                }
                push_to_game(s);
                // the surface under the cursor (the brushes paint there); shown as a short normal while picking
                m_hit = {};
                if (s.pick && depth && over && in.x >= 0)
                {
                    m_hit = mesh::surface_at(m_depth, view, m_screen, m_world, m_lod.indices, in.x, in.y, m_topo);
                    if (m_hit.ok)
                    {
                        const double len = mesh::pixel_size(view, m_hit.depth) * 24.0; // 24 pixels long
                        const double tip[3] = {m_hit.point[0] + m_hit.normal[0] * len, m_hit.point[1] + m_hit.normal[1] * len,
                                               m_hit.point[2] + m_hit.normal[2] * len};
                        m_hit_from = screen_of(view, m_hit.point);
                        m_hit_to = screen_of(view, tip);
                    }
                }
                {
                    std::lock_guard guard(g_lock);
                    const bool brush = s.pick && !busy && !m_swallow && !in.left_shift;
                    if (brush && (g_input.add || g_input.remove) && g_input.x >= 0)
                    {
                        const auto hit = mesh::brush(m_screen, m_visible_mask, g_input.x, g_input.y, s.brush);
                        g_selected.resize(n, 0);
                        if (m_topo && m_topo->vertex_count() == n)
                        {
                            m_topo->spread(hit, g_input.add ? 1 : 0, g_selected); // a split point is selected whole
                        }
                        else
                        {
                            for (uint32_t v : hit)
                            {
                                g_selected[v] = g_input.add ? 1 : 0;
                            }
                        }
                    }
                    if (s.pick && g_input.wheel != 0.0f)
                    {
                        g_settings.brush = std::clamp(g_settings.brush * std::pow(1.15f, g_input.wheel), 4.0f, 400.0f);
                        s.brush = g_settings.brush;
                        g_input.wheel = 0.0f;
                    }
                    selected = g_selected;
                }

                // ---- window: the whole client area while picking, else just around the character
                int wx = 0, wy = 0, ww = cw, wh = ch;
                if (!s.pick)
                {
                    if (shown == 0)
                    {
                        hide();
                        publish(n, 0, native_cam, native_xf, t0, selected);
                        return true;
                    }
                    const int pad = 8;
                    wx = std::clamp(static_cast<int>(x0) - pad, 0, cw - 1);
                    wy = std::clamp(static_cast<int>(y0) - pad, 0, ch - 1);
                    ww = std::clamp(static_cast<int>(x1) + pad, wx + 1, cw) - wx;
                    wh = std::clamp(static_cast<int>(y1) + pad, wy + 1, ch) - wy;
                }
                draw(s, selected, wx, wy, ww, wh);
                present(origin.x + wx, origin.y + wy, ww, wh, s.pick);
                publish(n, shown, native_cam, native_xf, t0, selected);
                return true;
            }

            static std::string hex(uint32_t v)
            {
                char b[16];
                std::snprintf(b, sizeof(b), "0x%X", v);
                return b;
            }

            // The sculpt's part of the status (g_lock held): also while the overlay is off.
            void publish_sculpt_locked()
            {
                g_status.mesh_path = m_mesh_path;
                g_status.live_ok = false;
                g_status.nanite = m_nanite;
                g_status.welded = m_topo ? m_topo->welded_groups() : 0;
                if (m_nanite)
                {
                    g_status.live_state = "sculpting is off: Nanite draws this mesh, so changes to it cannot show (it comes back when Nanite is off)";
                }
                else if (!m_edit)
                {
                    g_status.live_state.clear();
                }
                else if (!m_edit->gpu)
                {
                    g_status.live_state = "overlay only: this mesh was read from a CPU copy, not the buffer the game draws";
                }
                else if (!m_edit->failed.empty())
                {
                    g_status.live_state = "overlay only: " + m_edit->failed;
                }
                else if (!g_settings.live)
                {
                    g_status.live_state = "overlay only (the game's mesh is as it was read)";
                }
                else
                {
                    g_status.live_state = m_edit->written ? "on the game's mesh (" + m_writer.api() + " position buffer)"
                                                          : "goes onto the game's mesh with the first change";
                    g_status.live_ok = true;
                }
                g_status.tool = m_drag == Drag::None ? std::string() : m_tool_text;
                if (m_sculpt)
                {
                    if (++m_moved_tick % 10 == 0 || m_drag != Drag::None || m_sculpt_changed)
                    {
                        g_status.sculpted = m_sculpt->moved();
                        m_sculpt_changed = false;
                    }
                    g_status.undo_steps = m_sculpt->undo_steps();
                    g_status.redo_steps = m_sculpt->redo_steps();
                }
            }

            void publish(size_t n, size_t shown, bool cam, bool xf, Clock::time_point t0, const std::vector<uint8_t>& selected)
            {
                const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                size_t count = 0;
                for (uint8_t b : selected)
                {
                    count += b;
                }
                std::lock_guard guard(g_lock);
                g_status.state = "showing";
                g_status.vertices = n;
                g_status.visible = shown;
                g_status.native_camera = cam;
                g_status.native_transform = xf;
                g_status.pose_source = m_pose_source;
                g_status.input_block = g_settings.pick && g_settings.block_input ? input_block::describe() : std::string();
                g_status.frame_ms = g_status.frame_ms * 0.9 + ms * 0.1;
                publish_sculpt_locked();
                if (count != g_status.selected || (count && ++m_share_tick % 15 == 0))
                {
                    g_status.selection = mesh::selection_bones(g_lod, selected);
                }
                g_status.selected = count;
            }

            void load(const bridge::MeshViewSample& sample, const RigChoice& choice, int lod, bool dbl)
            {
                (void)dbl;
                if (m_sculpt && m_sculpt->active())
                {
                    m_sculpt->cancel();
                }
                m_sculpt = nullptr;
                m_edit = nullptr;
                m_topo = nullptr;
                m_drag = Drag::None;
                m_rig = sample.component;
                m_mesh = sample.mesh;
                m_ok = false;
                m_ctw = -1;
                m_pov = -1;
                {
                    std::lock_guard guard(g_lock);
                    g_reload = false;
                    const std::string said = g_status.sculpt_message;
                    const uint64_t revision = g_status.sculpt_revision;
                    g_status = Status{};
                    g_status.sculpt_message = said;
                    g_status.sculpt_revision = revision;
                    g_status.state = "reading the mesh";
                    g_status.rig = choice.address;
                    g_status.rig_label = choice.label;
                    g_status.bones = choice.bones;
                }
                gpu::Readback gpu;
                const auto t0 = Clock::now();
                mesh::ProbeResult r = mesh::probe(sample.mesh, static_cast<int32_t>(choice.bones.size()), hook::safe_read, &gpu, lod);
                const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                r.report += gpu.notes();
                char took[64];
                std::snprintf(took, sizeof(took), "read in %.0f ms\n", ms);
                r.report += took;
                log("reading " + choice.label + ":\n" + r.report);
                std::string state;
                if (r.ok)
                {
                    m_lod = std::move(r.lod);
                    m_bind = r.bind_inverse;
                    if (m_bind.size() != choice.bones.size())
                    {
                        // no RefBasesInvMatrix found: invert the reference pose the script sent
                        m_bind.clear();
                        if (choice.reference.size() == choice.bones.size())
                        {
                            for (const mesh::Mat& m : mesh::reference_component_space(choice.reference, choice.parents))
                            {
                                m_bind.push_back(mesh::inverse(m));
                            }
                        }
                    }
                    m_edges = mesh::unique_edges(m_lod.indices);
                    m_ok = true;
                    // the sculpt of this mesh, kept while the game runs (by its positions: another LOD or a changed
                    // mesh starts its own); read again, the mesh shows it again
                    // A mesh whose buffer holds what we wrote into it reads back sculpted: that is its edit, found by
                    // the buffer. One the game has rebuilt reads back as it was: found by its positions, and the
                    // sculpt goes into the new buffer with the next frame.
                    MeshEdit* e = nullptr;
                    for (auto& [key, x] : m_edits)
                    {
                        (void)key;
                        if (x.gpu && x.rhi == r.positions_rhi && x.bytes == r.positions_bytes && x.on_gpu == m_lod.positions && x.on_gpu != x.sculpt.rest())
                        {
                            e = &x;
                            break;
                        }
                    }
                    if (!e)
                    {
                        e = &m_edits[morph::positions_crc(m_lod.positions)];
                        if (e->sculpt.vertex_count() != m_lod.vertex_count())
                        {
                            e->sculpt.reset(m_lod.positions);
                        }
                        e->on_gpu = m_lod.positions;
                    }
                    e->rhi = r.positions_rhi;
                    e->bytes = r.positions_bytes;
                    e->gpu = r.positions_on_gpu && r.positions_rhi != 0;
                    e->failed.clear();
                    m_edit = e;
                    m_sculpt = &e->sculpt;
                    if (e->topo.vertex_count() != m_lod.vertex_count())
                    {
                        // welds and neighbours from the mesh as read (its rest), once per mesh
                        const auto t1 = Clock::now();
                        e->topo.build(e->sculpt.rest(), m_lod.indices);
                        const double topo_ms = std::chrono::duration<double, std::milli>(Clock::now() - t1).count();
                        char line[160];
                        std::snprintf(line, sizeof(line), "sculptor: %zu points (%zu of them split over several vertices), %zu triangles, in %.0f ms",
                                      e->topo.group_count(), e->topo.welded_groups(), e->topo.triangle_count(), topo_ms);
                        log(line);
                    }
                    m_topo = &e->topo;
                    m_lod.positions = m_sculpt->positions();
                    m_gpu_dirty = true;
                    m_lod_index = r.lod_index;
                    m_mesh_path = sample.mesh_path;
                    m_sculpt_changed = true;
                    state = "showing";
                }
                else
                {
                    m_lod = {};
                    state = "could not read this mesh (details in UUEPBS.log)";
                }
                std::lock_guard guard(g_lock);
                g_status.state = state;
                g_status.report = r.report;
                g_status.source = r.source;
                g_status.lod = r.lod_index;
                g_status.lod_count = r.lod_count;
                g_status.vertices = m_lod.vertex_count();
                g_status.triangles = m_lod.triangle_count();
                g_status.weights = m_lod.first.empty() ? "not found" : m_lod.format.describe();
                g_lod = m_lod;
                g_selected.assign(m_lod.vertex_count(), 0);
            }

            void draw(const Settings& s, const std::vector<uint8_t>& selected, int wx, int wy, int ww, int wh)
            {
                m_canvas.clear(ww, wh);
                const float a = std::clamp(s.opacity, 0.1f, 1.0f);
                const bool heat = s.weight_bone >= 0;
                const auto colour = [&](uint32_t v, float alpha) {
                    if (v < selected.size() && selected[v])
                    {
                        return scaled(0xFFFF8C1Au, alpha); // orange
                    }
                    if (!heat)
                    {
                        return scaled(0xFFD8DEE9u, alpha * 0.8f);
                    }
                    const float w = m_lod.weight_of(v, static_cast<uint16_t>(s.weight_bone));
                    return w <= 0.0f ? scaled(0xFF3B4252u, alpha * 0.5f) : mesh::weight_color(w, alpha);
                };
                const float ox = static_cast<float>(wx), oy = static_cast<float>(wy);
                if (s.draw == DrawMode::Wireframe && !m_edges.empty())
                {
                    for (size_t e = 0; e + 1 < m_edges.size(); e += 2)
                    {
                        const uint32_t i = m_edges[e], j = m_edges[e + 1];
                        if (!m_visible_mask[i] || !m_visible_mask[j])
                        {
                            continue;
                        }
                        const mesh::Screen &p = m_screen[i], &q = m_screen[j];
                        m_canvas.line(p.x - ox, p.y - oy, q.x - ox, q.y - oy, colour(i, a * 0.6f));
                    }
                }
                for (size_t i = 0; i < m_screen.size(); ++i)
                {
                    if (!m_visible_mask[i])
                    {
                        continue;
                    }
                    const bool sel = i < selected.size() && selected[i];
                    if (s.draw == DrawMode::Wireframe && !sel && !heat)
                    {
                        continue; // plain wireframe: edges only
                    }
                    m_canvas.dot(m_screen[i].x - ox, m_screen[i].y - oy, sel ? 3 : 2, colour(static_cast<uint32_t>(i), a));
                }
                if (s.pick)
                {
                    float bx, by;
                    {
                        std::lock_guard guard(g_lock);
                        bx = g_input.x;
                        by = g_input.y;
                    }
                    if (bx >= 0)
                    {
                        m_canvas.circle(bx - ox, by - oy, s.brush, 0xE6FFFFFFu);
                    }
                    // a faint tint so it is obvious the mouse belongs to the overlay
                    for (int x = 0; x < ww; ++x)
                    {
                        m_canvas.blend(x, 0, 0x80FF8C1Au);
                        m_canvas.blend(x, wh - 1, 0x80FF8C1Au);
                    }
                }
                if (s.pick && m_drag == Drag::None && m_hit.ok && m_hit_from.depth >= 1.0f && m_hit_to.depth >= 1.0f)
                {
                    // the surface normal under the cursor (where a brush would paint)
                    m_canvas.line(m_hit_from.x - ox, m_hit_from.y - oy, m_hit_to.x - ox, m_hit_to.y - oy, 0xE64FD1E0u);
                    m_canvas.dot(m_hit_from.x - ox, m_hit_from.y - oy, 2, 0xE64FD1E0u);
                }
                if (m_drag != Drag::None && m_pivot_screen.depth >= 1.0f)
                {
                    // the transform: the pivot, the axis it is held to, and (rotate / scale) a line to the mouse
                    const float cx = m_pivot_screen.x - ox, cy = m_pivot_screen.y - oy;
                    if (m_axis >= 0 && m_axis_ok)
                    {
                        static constexpr uint32_t kAxis[3] = {0xFFE04848u, 0xFF70C040u, 0xFF4878E0u}; // X red, Y green, Z blue
                        m_canvas.line(cx - m_axis_dir[0] * 1500.0f, cy - m_axis_dir[1] * 1500.0f, cx + m_axis_dir[0] * 1500.0f,
                                      cy + m_axis_dir[1] * 1500.0f, kAxis[m_axis]);
                    }
                    const mesh::Sculpt::Tool tool = m_sculpt ? m_sculpt->tool() : mesh::Sculpt::Tool::None;
                    if (m_drag == Drag::Modal && tool != mesh::Sculpt::Tool::Move)
                    {
                        float mx, my;
                        {
                            std::lock_guard guard(g_lock);
                            mx = g_input.x;
                            my = g_input.y;
                        }
                        m_canvas.line(cx, cy, mx - ox, my - oy, 0x99FFFFFFu);
                    }
                    m_canvas.dot(cx, cy, 7, 0xFF000000u);
                    m_canvas.dot(cx, cy, 5, 0xFFFFFFFFu);
                }
            }

            void present(int x, int y, int w, int h, bool pick)
            {
                // click-through unless picking
                const LONG_PTR want = WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | (pick ? 0 : WS_EX_TRANSPARENT);
                if (GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE) != want)
                {
                    SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, want);
                }
                POINT dst{x, y}, src{0, 0};
                SIZE size{w, h};
                BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                HDC screen = GetDC(nullptr);
                UpdateLayeredWindow(m_hwnd, screen, &dst, &size, m_canvas.dc, &src, 0, &bf, ULW_ALPHA);
                ReleaseDC(nullptr, screen);
                if (!m_visible)
                {
                    SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    m_visible = true;
                }
            }

            HWND m_hwnd{};
            bool m_visible{false};
            Canvas m_canvas;
            uintptr_t m_rig{}, m_mesh{}, m_pcm{};
            bool m_ok{false};
            mesh::Lod m_lod;
            std::vector<mesh::Mat> m_bind;
            std::vector<mesh::Mat> m_leader_pose;
            std::vector<int32_t> m_map; // follower bone -> main mesh bone (view-only meshes without a pose)
            uintptr_t m_map_rig{}, m_map_leader{};
            std::string m_pose_source;
            std::vector<uint32_t> m_edges;
            std::vector<float> m_world;
            std::vector<mesh::Screen> m_screen;
            std::vector<uint8_t> m_visible_mask;
            mesh::DepthBuffer m_depth;
            int m_ctw{-1}, m_pov{-1};
            double m_ctw_sample{}, m_pov_sample{};
            uint32_t m_share_tick{0};

            // ---- the sculpt (Real-time 3D Model Sculptor)
            enum class Drag
            {
                None,
                ShiftMove,   // Shift + left button held
                ShiftRotate, // Shift + middle button held
                Modal,       // G / R / S: the mouse drives it until a click / Enter (keep) or right click / Esc (cancel)
            };
            struct MeshEdit
            {
                mesh::Sculpt sculpt;
                mesh::Topology topo;       // welds, neighbours (from the mesh as read)
                std::vector<float> on_gpu; // what the game's position buffer holds now
                uintptr_t rhi{};           // that buffer (RHI object) and its size
                uint32_t bytes{};
                bool gpu{};                // read from the GPU (a CPU copy is not what the game draws)
                std::string failed;        // why it is not written (once failed, not tried again until read again)
                bool said{};
                bool written{};            // at least one write went in
            };
            std::map<uint32_t, MeshEdit> m_edits; // by the mesh's positions_crc as read first
            MeshEdit* m_edit{};
            mesh::Sculpt* m_sculpt{};               // the shown mesh's (m_edit->sculpt)
            const mesh::Topology* m_topo{};         // ... and its topology (m_edit->topo)
            bool m_nanite{};                        // Nanite draws the mesh: nothing is sculpted or written
            mesh::SurfaceHit m_hit;                 // the surface under the cursor this frame
            mesh::Screen m_hit_from, m_hit_to;      // its normal on screen
            gpu::Readback m_writer;                 // writes into the game's buffers (keeps its queue)
            bool m_gpu_dirty{};
            bool m_last_live{true};
            Clock::time_point m_last_write{};
            std::string m_mesh_path;
            int m_lod_index{-1};
            Drag m_drag{Drag::None};
            float m_start_x{}, m_start_y{};
            double m_pivot[3]{};
            mesh::Screen m_pivot_screen;
            int m_axis{-1}; // -1 free, 0 1 2 = world X Y Z
            float m_axis_dir[2]{};
            bool m_axis_ok{};
            bool m_key_down[256]{};
            bool m_swallow{}; // a click ended a transform: the brush waits for the buttons to come up
            Clock::time_point m_last_wheel{};
            std::string m_tool_text;
            uint32_t m_moved_tick{};
            bool m_sculpt_changed{};

            void sync()
            {
                if (m_sculpt && m_sculpt->positions().size() == m_lod.positions.size())
                {
                    m_lod.positions = m_sculpt->positions();
                    m_sculpt_changed = true;
                    m_gpu_dirty = true;
                }
            }

            // The sculpt into the game's own position buffer (Settings::live; off puts the mesh back as read): only
            // the runs of vertices that differ (one copy), ~30 times a second, ~60 while the mouse drives the mesh.
            void push_to_game(const Settings& s, bool now_or_never = false)
            {
                if (!m_edit || !m_sculpt || m_nanite)
                {
                    return;
                }
                MeshEdit& e = *m_edit;
                if (s.live != m_last_live)
                {
                    m_last_live = s.live;
                    m_gpu_dirty = true;
                }
                if (!m_gpu_dirty || !e.gpu || !e.failed.empty())
                {
                    return;
                }
                const std::vector<float>& want = s.live ? m_sculpt->positions() : m_sculpt->rest();
                if (want.size() != e.on_gpu.size() || want.size() * 4 != e.bytes)
                {
                    return;
                }
                const auto now = Clock::now();
                const bool editing = m_drag != Drag::None || m_sculpt->stroking();
                if (!now_or_never && now - m_last_write < std::chrono::milliseconds(editing ? 15 : 30))
                {
                    return; // dirty stays set: the next frame writes
                }
                const std::vector<mesh::Run> runs = mesh::changed_runs(want, e.on_gpu);
                m_gpu_dirty = false;
                if (runs.empty())
                {
                    return;
                }
                if (!m_writer.still_same(e.rhi, e.bytes))
                {
                    e.failed = "the game rebuilt this mesh's GPU buffers (Read mesh again puts the sculpt back on it)";
                    log("sculptor: " + e.failed);
                    return;
                }
                std::vector<gpu::Readback::Piece> pieces;
                pieces.reserve(runs.size());
                for (const mesh::Run& r : runs)
                {
                    pieces.push_back({r.first * 12u, r.count * 12u, &want[static_cast<size_t>(r.first) * 3]});
                }
                if (!e.said)
                {
                    e.said = true;
                    log("sculptor: writing into the game's mesh (" + m_writer.api() + " position buffer, " + std::to_string(e.bytes) + " bytes)");
                }
                std::string why;
                m_last_write = now;
                if (m_writer.write(e.rhi, e.bytes, pieces, why))
                {
                    for (const mesh::Run& r : runs)
                    {
                        const size_t a = static_cast<size_t>(r.first) * 3, b = a + static_cast<size_t>(r.count) * 3;
                        std::copy(want.begin() + a, want.begin() + b, e.on_gpu.begin() + a);
                    }
                    e.written = true;
                }
                else
                {
                    e.failed = why;
                    log("sculptor: could not write into the game's mesh: " + why);
                }
            }

            static void say(const std::string& text)
            {
                std::lock_guard guard(g_lock);
                g_status.sculpt_message = text;
                ++g_status.sculpt_revision;
            }

            std::vector<uint32_t> selection()
            {
                std::vector<uint32_t> out;
                std::lock_guard guard(g_lock);
                for (size_t v = 0; v < g_selected.size(); ++v)
                {
                    if (g_selected[v])
                    {
                        out.push_back(static_cast<uint32_t>(v));
                    }
                }
                return out;
            }

            mesh::Screen screen_of(const mesh::View& view, const double p[3])
            {
                std::vector<mesh::Screen> out;
                mesh::project(view, {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])}, out);
                return out.empty() ? mesh::Screen{} : out[0];
            }

            void describe_tool()
            {
                const mesh::Sculpt::Tool t = m_sculpt ? m_sculpt->tool() : mesh::Sculpt::Tool::None;
                m_tool_text = t == mesh::Sculpt::Tool::Move ? "Move" : t == mesh::Sculpt::Tool::Rotate ? "Rotate" : "Scale";
                if (m_axis >= 0)
                {
                    m_tool_text += std::string(" along ") + "XYZ"[m_axis];
                }
                m_tool_text += m_drag == Drag::Modal ? ": click or Enter keeps it, right click or Esc cancels (X / Y / Z hold it to an axis)"
                                                     : ": let go of the button to keep it";
            }

            bool start(mesh::Sculpt::Tool tool, Drag mode, const Input& in, const mesh::View& view, const std::vector<mesh::Mat>& pose,
                       const mesh::Mat& to_world)
            {
                const std::vector<uint32_t> verts = m_topo ? m_topo->expand(selection()) : selection(); // a seam moves as one
                if (verts.empty())
                {
                    say("Select vertices first (left button in Pick mode), then move, rotate or scale them.");
                    return false;
                }
                const std::vector<mesh::Mat> skinning = mesh::skinning_matrices(m_bind, pose);
                const auto world_of = [&](uint32_t v) { return mesh::vertex_matrix(m_lod, skinning, v, to_world); };
                if (!m_sculpt->begin(tool, verts, world_of, m_pivot))
                {
                    return false;
                }
                m_drag = mode;
                m_start_x = in.x;
                m_start_y = in.y;
                m_axis = -1;
                m_pivot_screen = screen_of(view, m_pivot);
                describe_tool();
                return true;
            }

            void finish(bool keep, bool merge = false)
            {
                if (keep)
                {
                    m_sculpt->commit(merge);
                }
                else
                {
                    m_sculpt->cancel();
                }
                m_drag = Drag::None;
                if (!merge)
                {
                    m_last_wheel = {};
                }
                sync();
            }

            // The world matrix of the transform going on, from where the mouse started to (mx, my).
            mesh::Mat transform_for(const mesh::View& view, float mx, float my)
            {
                const mesh::Axes ax = mesh::view_axes(view);
                const mesh::Screen& ps = m_pivot_screen;
                double axis[3] = {0, 0, 0};
                m_axis_ok = false;
                if (m_axis >= 0)
                {
                    axis[m_axis] = 1.0;
                    const double tip[3] = {m_pivot[0] + axis[0] * 10.0, m_pivot[1] + axis[1] * 10.0, m_pivot[2] + axis[2] * 10.0};
                    const mesh::Screen t = screen_of(view, tip);
                    const float dx = t.x - ps.x, dy = t.y - ps.y, len = std::sqrt(dx * dx + dy * dy);
                    if (t.depth >= 1.0f && ps.depth >= 1.0f && len > 1e-3f)
                    {
                        m_axis_dir[0] = dx / len;
                        m_axis_dir[1] = dy / len;
                        m_axis_ok = true;
                    }
                }
                const double dx = mx - m_start_x, dy = my - m_start_y;
                switch (m_sculpt->tool())
                {
                case mesh::Sculpt::Tool::Move:
                {
                    if (m_axis < 0)
                    {
                        const double px = mesh::pixel_size(view, ps.depth);
                        return mesh::translation((ax.right[0] * dx - ax.up[0] * dy) * px, (ax.right[1] * dx - ax.up[1] * dy) * px,
                                                 (ax.right[2] * dx - ax.up[2] * dy) * px);
                    }
                    if (!m_axis_ok)
                    {
                        return mesh::Mat{}; // the axis points at the camera: nothing to drag along
                    }
                    // the mouse's movement along the axis as drawn, in centimetres along the axis
                    const double tip[3] = {m_pivot[0] + axis[0] * 10.0, m_pivot[1] + axis[1] * 10.0, m_pivot[2] + axis[2] * 10.0};
                    const mesh::Screen t = screen_of(view, tip);
                    const double sx = t.x - ps.x, sy = t.y - ps.y, len2 = sx * sx + sy * sy;
                    const double cm = len2 > 1e-6 ? (dx * sx + dy * sy) / len2 * 10.0 : 0.0;
                    return mesh::translation(axis[0] * cm, axis[1] * cm, axis[2] * cm);
                }
                case mesh::Sculpt::Tool::Rotate:
                {
                    double angle = m_drag == Drag::ShiftRotate ? -dx * 0.01 // drag right: clockwise, like turning a knob
                                                               : mesh::screen_angle(ps.x, ps.y, mx, my) - mesh::screen_angle(ps.x, ps.y, m_start_x, m_start_y);
                    if (m_axis < 0)
                    {
                        return mesh::rotation_about(m_pivot, ax.forward, angle);
                    }
                    // turns the way the mouse goes round the pivot whichever way the axis points
                    const double facing = axis[0] * ax.forward[0] + axis[1] * ax.forward[1] + axis[2] * ax.forward[2];
                    angle *= facing >= 0.0 ? 1.0 : -1.0;
                    return mesh::rotation_about(m_pivot, axis, angle);
                }
                case mesh::Sculpt::Tool::Scale:
                {
                    const double d0 = std::max(std::hypot(static_cast<double>(m_start_x - ps.x), static_cast<double>(m_start_y - ps.y)), 5.0);
                    const double f = std::hypot(static_cast<double>(mx - ps.x), static_cast<double>(my - ps.y)) / d0;
                    return m_axis < 0 ? mesh::scale_about(m_pivot, f) : mesh::scale_along(m_pivot, axis, f);
                }
                default:
                    return mesh::Mat{};
                }
            }

            // The sculpt tools for this frame; true while a transform goes on (the brush waits meanwhile).
            bool sculpt_frame(const Settings& s, const Input& in, bool keys, const mesh::View& view, const std::vector<mesh::Mat>& pose,
                              const mesh::Mat& to_world)
            {
                if (!in.add && !in.remove)
                {
                    m_swallow = false;
                }
                static constexpr int kKeys[] = {'G', 'R', 'S', 'X', 'Y', 'Z', VK_RETURN, VK_ESCAPE};
                bool pressed[256]{};
                for (const int vk : kKeys)
                {
                    const bool d = keys && (GetAsyncKeyState(vk) & 0x8000) != 0;
                    pressed[vk] = d && !m_key_down[vk];
                    m_key_down[vk] = d;
                }
                const auto held = [&](int vk) { return keys && (GetAsyncKeyState(vk) & 0x8000) != 0; };
                const bool ctrl = held(VK_CONTROL), shift = held(VK_SHIFT), alt = held(VK_MENU);
                if (!m_sculpt || !s.pick || m_nanite)
                {
                    if (m_sculpt && m_sculpt->active())
                    {
                        finish(false);
                    }
                    if (m_sculpt && m_sculpt->stroking())
                    {
                        m_sculpt->stroke_cancel();
                        sync();
                    }
                    m_drag = Drag::None;
                    if (m_nanite && s.pick && keys && (pressed['G'] || pressed['R'] || pressed['S'] || in.left_shift || in.wheel_shift != 0.0f))
                    {
                        say("Sculpting is off for this mesh: Nanite draws it, so changes cannot show. Turn Nanite off (r.Nanite 0) to sculpt it.");
                    }
                    return false;
                }
                mesh::Sculpt& sc = *m_sculpt;
                using Tool = mesh::Sculpt::Tool;

                // undo / redo: Ctrl+Z, Ctrl+Y or Ctrl+Shift+Z (Ctrl+Z during a transform cancels it)
                if (ctrl && !alt && (pressed['Z'] || pressed['Y']))
                {
                    const bool redo = pressed['Y'] || shift;
                    const bool was = sc.active();
                    const bool did = redo ? sc.redo() : sc.undo();
                    m_drag = Drag::None;
                    sync();
                    say(!did ? (redo ? "Nothing to redo" : "Nothing to undo")
                             : was ? "Transform cancelled"
                                   : (redo ? "Redone (" : "Undone (") + std::to_string(sc.undo_steps()) + " undo / " + std::to_string(sc.redo_steps()) +
                                         " redo steps left)");
                    return false;
                }

                // Blender's keys: G move, R rotate, S scale; again with another key switches the tool
                const Tool key_tool = ctrl || alt ? Tool::None : pressed['G'] ? Tool::Move : pressed['R'] ? Tool::Rotate : pressed['S'] ? Tool::Scale : Tool::None;
                if (key_tool != Tool::None && in.x >= 0 && (m_drag == Drag::None || m_drag == Drag::Modal))
                {
                    if (m_drag == Drag::Modal)
                    {
                        if (sc.tool() == key_tool)
                        {
                            return true;
                        }
                        const float sx = m_start_x, sy = m_start_y;
                        finish(false);
                        if (start(key_tool, Drag::Modal, in, view, pose, to_world))
                        {
                            m_start_x = sx;
                            m_start_y = sy;
                        }
                    }
                    else
                    {
                        start(key_tool, Drag::Modal, in, view, pose, to_world);
                    }
                }
                // Shift + left drag moves, Shift + middle drag rotates
                if (m_drag == Drag::None && in.left_clicks > 0 && in.left_shift && in.add && in.x >= 0)
                {
                    start(Tool::Move, Drag::ShiftMove, in, view, pose, to_world);
                }
                else if (m_drag == Drag::None && in.middle_clicks > 0 && in.middle_shift && in.middle && in.x >= 0)
                {
                    start(Tool::Rotate, Drag::ShiftRotate, in, view, pose, to_world);
                }
                // Shift + wheel scales, a notch at a time (notches in a row are one undo step)
                if (m_drag == Drag::None && in.wheel_shift != 0.0f)
                {
                    const bool merge = m_last_wheel != Clock::time_point{} && Clock::now() - m_last_wheel < std::chrono::milliseconds(1200);
                    if (start(Tool::Scale, Drag::Modal, in, view, pose, to_world))
                    {
                        sc.transform(mesh::scale_about(m_pivot, std::pow(1.1, static_cast<double>(in.wheel_shift))));
                        finish(true, merge);
                        m_last_wheel = Clock::now();
                    }
                    return false;
                }
                if (m_drag == Drag::None)
                {
                    return false;
                }

                if (m_drag == Drag::Modal)
                {
                    for (int k = 0; k < 3; ++k)
                    {
                        if (pressed['X' + k])
                        {
                            m_axis = m_axis == k ? -1 : k;
                            describe_tool();
                        }
                    }
                }
                m_pivot_screen = screen_of(view, m_pivot);
                if (in.x >= 0)
                {
                    sc.transform(transform_for(view, in.x, in.y));
                    sync();
                }
                // keep or drop it
                if (m_drag == Drag::ShiftMove && !in.add)
                {
                    finish(true);
                }
                else if (m_drag == Drag::ShiftRotate && !in.middle)
                {
                    finish(true);
                }
                else if (m_drag == Drag::Modal && (in.left_clicks > 0 || pressed[VK_RETURN]))
                {
                    m_swallow = in.left_clicks > 0;
                    finish(true);
                }
                else if (m_drag == Drag::Modal && (in.right_clicks > 0 || pressed[VK_ESCAPE]))
                {
                    m_swallow = in.right_clicks > 0;
                    finish(false);
                }
                return m_drag != Drag::None || m_swallow;
            }

            // With the overlay off (or waiting): the sculpt still takes the window's buttons (reset, undo, redo,
            // load / save a morph, Show it on the game's mesh) and goes onto the game's mesh; it needs a mesh read once.
            void idle()
            {
                Settings s;
                {
                    std::lock_guard guard(g_lock);
                    s = g_settings;
                    m_nanite = g_sample.valid && g_sample.nanite && g_sample.component == m_rig;
                }
                commands();
                push_to_game(s);
                std::lock_guard guard(g_lock);
                publish_sculpt_locked();
            }

            // What the window asked for (undo buttons, save / load / delete a morph).
            void commands()
            {
                std::vector<Pending> todo;
                MorphStore store;
                {
                    std::lock_guard guard(g_lock);
                    todo.swap(g_commands);
                    if (!todo.empty())
                    {
                        store = g_store;
                    }
                }
                for (const Pending& p : todo)
                {
                    if (!m_sculpt)
                    {
                        say("Show the overlay and read a mesh first.");
                        continue;
                    }
                    if (m_nanite && p.command != SculptCommand::Delete)
                    {
                        say("Sculpting is off for this mesh: Nanite draws it, so changes cannot show. Turn Nanite off (r.Nanite 0) to sculpt it.");
                        continue;
                    }
                    mesh::Sculpt& sc = *m_sculpt;
                    if (sc.active())
                    {
                        finish(false);
                    }
                    sc.stroke_end();
                    switch (p.command)
                    {
                    case SculptCommand::Undo:
                        say(sc.undo() ? "Undone" : "Nothing to undo");
                        break;
                    case SculptCommand::Redo:
                        say(sc.redo() ? "Redone" : "Nothing to redo");
                        break;
                    case SculptCommand::Clear:
                        say(sc.clear() ? "The mesh is back as it was read (Ctrl+Z brings the sculpt back)" : "Nothing is sculpted");
                        break;
                    case SculptCommand::Save:
                    {
                        const morph::File f = morph::make(m_mesh_path, m_lod_index, sc.rest(), sc.positions(), m_lod.indices);
                        if (f.deltas.empty())
                        {
                            say("Nothing is sculpted yet: there is no morph to save.");
                            break;
                        }
                        if (!store.save)
                        {
                            say("Morphs cannot be saved here (no presets folder).");
                            break;
                        }
                        std::string label, file;
                        {
                            std::lock_guard guard(g_lock);
                            label = g_status.rig_label;
                        }
                        const std::string why = store.save(p.name, label, f, file);
                        say(why.empty() ? "Saved '" + p.name + "' (" + std::to_string(f.deltas.size()) + " vertices) to " + file : why);
                        break;
                    }
                    case SculptCommand::Load:
                    {
                        morph::File f;
                        std::string why = store.load ? store.load(p.name, f) : std::string("Morphs cannot be loaded here.");
                        std::vector<float> shape = sc.rest();
                        if (why.empty() && !morph::apply(f, sc.rest(), shape, 1.0f, &why))
                        {
                            why = "'" + p.name + "' does not fit this mesh: " + why;
                        }
                        if (why.empty())
                        {
                            sc.set_positions(shape);
                            why = "Loaded '" + p.name + "' (Ctrl+Z takes it off again)";
                        }
                        say(why);
                        break;
                    }
                    case SculptCommand::Delete:
                    {
                        const std::string why = store.remove ? store.remove(p.name) : std::string("Morphs cannot be deleted here.");
                        say(why.empty() ? "Deleted '" + p.name + "'" : why);
                        break;
                    }
                    }
                    sync();
                }
            }
        };
    } // namespace

    void start(std::function<void(const std::string&)> logger)
    {
        {
            std::lock_guard guard(g_lock);
            g_log = std::move(logger);
        }
        if (g_running.exchange(true))
        {
            return;
        }
        g_thread = std::thread([] {
            Worker w;
            w.run();
        });
    }

    void stop()
    {
        if (!g_running.exchange(false))
        {
            return;
        }
        if (g_thread.joinable())
        {
            g_thread.join();
        }
    }

    void set_rigs(std::vector<RigChoice> rigs, const std::string& active_actor)
    {
        std::lock_guard guard(g_lock);
        g_rigs = std::move(rigs);
        g_active_actor = active_actor.empty() ? std::string(kPlayerActor) : active_actor;
    }

    std::vector<RigChoice> rigs()
    {
        std::lock_guard guard(g_lock);
        return g_rigs;
    }

    void choose_rig(uintptr_t component)
    {
        std::lock_guard guard(g_lock);
        if (g_chosen != component)
        {
            g_chosen = component;
            g_reload = true;
        }
    }

    uintptr_t wanted_component()
    {
        std::lock_guard guard(g_lock);
        return g_settings.shown ? chosen_locked() : 0;
    }

    void feed(const bridge::MeshViewSample& sample)
    {
        std::lock_guard guard(g_lock);
        if (sample.valid)
        {
            g_sample = sample;
        }
    }

    Settings settings()
    {
        std::lock_guard guard(g_lock);
        return g_settings;
    }

    void set_settings(const Settings& s)
    {
        std::lock_guard guard(g_lock);
        if (s.lod != g_settings.lod || (s.shown && !g_settings.shown))
        {
            g_reload = true;
        }
        g_settings = s;
        g_settings.brush = std::clamp(g_settings.brush, 4.0f, 400.0f);
        g_settings.fps = std::clamp(g_settings.fps, 5, 120);
    }

    Status status()
    {
        std::lock_guard guard(g_lock);
        return g_status;
    }

    void reload()
    {
        std::lock_guard guard(g_lock);
        g_reload = true;
    }

    void clear_selection()
    {
        std::lock_guard guard(g_lock);
        std::fill(g_selected.begin(), g_selected.end(), 0);
        g_status.selected = 0;
        g_status.selection.clear();
    }

    void invert_selection()
    {
        std::lock_guard guard(g_lock);
        for (uint8_t& b : g_selected)
        {
            b = b ? 0 : 1;
        }
        g_status.selection = mesh::selection_bones(g_lod, g_selected);
    }

    void select_weighted(int bone, float threshold)
    {
        std::lock_guard guard(g_lock);
        if (bone < 0)
        {
            return;
        }
        g_selected.resize(g_lod.vertex_count(), 0);
        for (size_t v = 0; v < g_lod.vertex_count(); ++v)
        {
            if (g_lod.weight_of(v, static_cast<uint16_t>(bone)) >= threshold)
            {
                g_selected[v] = 1;
            }
        }
        g_status.selection = mesh::selection_bones(g_lod, g_selected);
    }

    std::string export_selection(const std::string& folder)
    {
        std::vector<uint8_t> sel;
        std::string label;
        int lod = -1;
        {
            std::lock_guard guard(g_lock);
            sel = g_selected;
            label = g_status.rig_label;
            lod = g_status.lod;
        }
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path dir = path_from_utf8(folder) / "_mesh_selections";
        fs::create_directories(dir, ec);
        std::string stem;
        for (char c : label)
        {
            stem += (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') ? c : '_';
        }
        const fs::path file = dir / (stem.empty() ? std::string("mesh") : stem + "_lod" + std::to_string(lod) + ".txt");
        std::ofstream out(file, std::ios::trunc);
        if (!out)
        {
            return {};
        }
        out << "# UUEPBS mesh overlay selection: " << label << ", LOD " << lod << ", vertex indices\n";
        for (size_t v = 0; v < sel.size(); ++v)
        {
            if (sel[v])
            {
                out << v << '\n';
            }
        }
        return path_to_utf8(file);
    }

    void set_export_folder(const std::string& folder)
    {
        std::lock_guard guard(g_lock);
        g_export_folder = folder;
    }

    void set_morph_store(MorphStore store)
    {
        std::lock_guard guard(g_lock);
        g_store = std::move(store);
    }

    namespace
    {
        class ControlImpl final : public Control
        {
          public:
            Settings settings() override { return overlay::settings(); }
            void set_settings(const Settings& s) override { overlay::set_settings(s); }
            Status status() override { return overlay::status(); }
            std::vector<RigChoice> rigs() override { return overlay::rigs(); }
            void choose_rig(uintptr_t component) override { overlay::choose_rig(component); }
            void reload() override { overlay::reload(); }
            void clear_selection() override { overlay::clear_selection(); }
            void invert_selection() override { overlay::invert_selection(); }
            void select_weighted(int bone, float threshold) override { overlay::select_weighted(bone, threshold); }
            std::string export_selection() override
            {
                std::string folder;
                {
                    std::lock_guard guard(g_lock);
                    folder = g_export_folder;
                }
                return folder.empty() ? std::string() : overlay::export_selection(folder);
            }
            void sculpt(SculptCommand command, const std::string& name) override
            {
                std::lock_guard guard(g_lock);
                if (g_commands.size() < 16)
                {
                    g_commands.push_back({command, name});
                }
            }
            std::vector<MorphInfo> morphs() override
            {
                std::function<std::vector<MorphInfo>()> list;
                {
                    std::lock_guard guard(g_lock);
                    list = g_store.list;
                }
                return list ? list() : std::vector<MorphInfo>{};
            }
            void window_frame(bool text_input) override
            {
                std::lock_guard guard(g_lock);
                g_window_frame = Clock::now();
                g_text_input = text_input;
            }
            bool owns_undo_keys() override { return g_owns_undo.load(); }
        };
    } // namespace

    Control& control()
    {
        static ControlImpl impl;
        return impl;
    }

    std::string command(const std::string& argument)
    {
        std::string a = argument;
        for (char& c : a)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        Settings s = settings();
        if (a.empty() || a == "on" || a == "off")
        {
            s.shown = a.empty() ? !s.shown : a == "on";
            set_settings(s);
            return std::string("mesh overlay ") + (s.shown ? "on (Morphs tab in the window)" : "off");
        }
        if (a == "read")
        {
            reload();
            return "reading the mesh again";
        }
        if (a == "pick")
        {
            s.pick = !s.pick;
            set_settings(s);
            return std::string("pick mode ") + (s.pick ? "on: left button selects, right button deselects, wheel sizes the brush; "
                                                          "Shift + left drag / middle drag / wheel or G / R / S move, rotate, scale the selection"
                                                        : "off");
        }
        if (a == "unblock")
        {
            s.pick = false; // the overlay lets go of the game's input with its next frame
            set_settings(s);
            return "pick mode off: the game gets its input back";
        }
        if (a == "undo" || a == "redo" || a == "clear")
        {
            control().sculpt(a == "undo" ? SculptCommand::Undo : a == "redo" ? SculptCommand::Redo : SculptCommand::Clear);
            return "sculpt: " + a + " (with the overlay's next frame)";
        }
        if (a.rfind("save ", 0) == 0 && argument.size() > 5)
        {
            control().sculpt(SculptCommand::Save, argument.substr(5));
            return "sculpt: saving '" + argument.substr(5) + "' as a morph of the costume worn (result in the window)";
        }
        if (a == "points" || a == "wire")
        {
            s.draw = a == "wire" ? DrawMode::Wireframe : DrawMode::Points;
            set_settings(s);
            return "drawing " + a;
        }
        if (a.rfind("lod", 0) == 0)
        {
            s.lod = a.size() > 4 ? std::atoi(a.c_str() + 4) : -1;
            set_settings(s);
            return "LOD " + (s.lod < 0 ? std::string("auto") : std::to_string(s.lod));
        }
        if (a.rfind("bone", 0) == 0)
        {
            const std::string name = argument.size() > 5 ? argument.substr(5) : std::string();
            const Status st = status();
            s.weight_bone = -1;
            for (size_t i = 0; i < st.bones.size(); ++i)
            {
                std::string b = st.bones[i];
                for (char& c : b)
                {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
                if (!name.empty() && b == a.substr(5))
                {
                    s.weight_bone = static_cast<int>(i);
                }
            }
            set_settings(s);
            return s.weight_bone >= 0 ? "weights of " + name : "no weight view (bone not found)";
        }
        const Status st = status();
        return "mesh overlay: " + st.state + (st.report.empty() ? "" : "\n" + st.report) +
               "\nubs mesh [on|off|read|pick|unblock|undo|redo|clear|save <name>|points|wire|lod <n>|bone <name>]";
    }
} // namespace uuepbs::overlay
