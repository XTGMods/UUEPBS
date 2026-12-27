// UUEPBS - mesh overlay prototype (see mesh_overlay.hpp)
#include "mesh_overlay.hpp"

#include "../core/mesh_probe.hpp"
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
            bool add{}, remove{};
            float wheel{};
        };
        Input g_input; // overlay thread only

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
                g_input.add = true;
                SetCapture(hwnd);
                return 0;
            case WM_LBUTTONUP:
                g_input.add = false;
                ReleaseCapture();
                return 0;
            case WM_RBUTTONDOWN:
                g_input.remove = true;
                SetCapture(hwnd);
                return 0;
            case WM_RBUTTONUP:
                g_input.remove = false;
                ReleaseCapture();
                return 0;
            case WM_MOUSEWHEEL:
                g_input.wheel += static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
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

                // ---- picking
                std::vector<uint8_t> selected;
                {
                    std::lock_guard guard(g_lock);
                    if (s.pick && (g_input.add || g_input.remove) && g_input.x >= 0)
                    {
                        const auto hit = mesh::brush(m_screen, m_visible_mask, g_input.x, g_input.y, s.brush);
                        g_selected.resize(n, 0);
                        for (uint32_t v : hit)
                        {
                            g_selected[v] = g_input.add ? 1 : 0;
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
                if (count != g_status.selected || (count && ++m_share_tick % 15 == 0))
                {
                    g_status.selection = mesh::selection_bones(g_lod, selected);
                }
                g_status.selected = count;
            }

            void load(const bridge::MeshViewSample& sample, const RigChoice& choice, int lod, bool dbl)
            {
                (void)dbl;
                m_rig = sample.component;
                m_mesh = sample.mesh;
                m_ok = false;
                m_ctw = -1;
                m_pov = -1;
                {
                    std::lock_guard guard(g_lock);
                    g_reload = false;
                    g_status = Status{};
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
            return std::string("pick mode ") + (s.pick ? "on: left button selects, right button deselects, wheel sizes the brush" : "off");
        }
        if (a == "unblock")
        {
            s.pick = false; // the overlay lets go of the game's input with its next frame
            set_settings(s);
            return "pick mode off: the game gets its input back";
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
               "\nubs mesh [on|off|read|pick|unblock|points|wire|lod <n>|bone <name>]";
    }
} // namespace uuepbs::overlay
