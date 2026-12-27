// UUEPBS - keeps the game's own input away from the game while vertices are picked (see input_block.hpp)
#include "input_block.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <tlhelp32.h>
#include <windowsx.h>
#include <xinput.h>

#include <atomic>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <set>
#include <string>
#include <type_traits>

namespace uuepbs::input_block
{
    namespace
    {
        using PeekFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
        using GetFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT);
        using PadFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
        using ClipFn = BOOL(WINAPI*)(const RECT*);
        using PosFn = BOOL(WINAPI*)(int, int);
        using CursorFn = HCURSOR(WINAPI*)(HCURSOR);
        using ShowFn = int(WINAPI*)(BOOL);

        std::atomic<bool> g_on{false};
        std::atomic<HWND> g_game{nullptr};
        std::atomic<HWND> g_wheel{nullptr}; // the overlay: gets the wheel the game no longer sees (brush size)
        std::atomic<PeekFn> g_peek_a{nullptr}, g_peek_w{nullptr};
        std::atomic<GetFn> g_get_a{nullptr}, g_get_w{nullptr};
        std::atomic<PadFn> g_pad{nullptr};
        std::atomic<ClipFn> g_clip{nullptr};
        std::atomic<PosFn> g_setpos{nullptr};
        std::atomic<CursorFn> g_setcur{nullptr};
        std::atomic<ShowFn> g_show{nullptr};

        // The cursor: a UE game in "game only" input captures the mouse while its window has focus (hidden,
        // clipped to the window, held in the middle: high precision mouse mode). While blocking, its
        // ClipCursor / SetCursorPos / hide calls are not carried out, and what it last asked for is put
        // back afterwards. Those calls only work on the game window's thread, so the switch happens there,
        // the next time it pumps messages (`g_gen` counts block starts and ends).
        std::atomic<DWORD> g_game_thread{0};
        std::atomic<int> g_gen{0};
        thread_local int t_gen = 0;
        thread_local bool t_forced_show = false; // this thread's cursor was shown by us
        std::atomic<HCURSOR> g_game_cursor{nullptr};
        std::atomic<bool> g_game_cursor_set{false};
        std::atomic<bool> g_game_clip_set{false};
        RECT g_game_clip{};       // game thread only
        bool g_game_clipped{};    // game thread only

        std::mutex g_install;            // set() callers
        std::set<void*> g_slots;         // import slots already pointing at a hook
        std::set<HMODULE> g_modules;     // modules with at least one slot
        std::string g_problem;           // why nothing could be hooked

        bool game_message(const MSG* m)
        {
            const HWND game = g_game.load(std::memory_order_relaxed);
            return game && m->hwnd && (m->hwnd == game || IsChild(game, m->hwnd));
        }

        bool input_message(UINT k)
        {
            // keyboard without the WM_SYS* ones (Alt combinations stay with Windows), the client-area mouse
            // messages, and raw input (UE's mouse movement and, while the mouse is captured, its buttons)
            return k == WM_INPUT || k == WM_KEYDOWN || k == WM_KEYUP || k == WM_CHAR || k == WM_DEADCHAR || k == WM_UNICHAR ||
                   (k >= WM_MOUSEFIRST && k <= WM_MOUSELAST);
        }

        HCURSOR cross()
        {
            static const HCURSOR c = LoadCursorW(nullptr, IDC_CROSS);
            return c;
        }

        // On the game window's thread, once per block start / end: free the cursor, or give back the game's.
        void switch_cursor()
        {
            const int gen = g_gen.load();
            if (gen == t_gen || GetCurrentThreadId() != g_game_thread.load(std::memory_order_relaxed))
            {
                return;
            }
            t_gen = gen;
            const ClipFn clip = g_clip.load();
            const CursorFn setcur = g_setcur.load();
            const ShowFn show = g_show.load();
            if (g_on.load())
            {
                if (clip)
                {
                    if (!g_game_clip_set.load())
                    {
                        // the game clipped before the hooks went in: keep what it has, to give it back
                        RECT now{}, desk{};
                        GetClipCursor(&now);
                        desk = {GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                                GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                                GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
                        g_game_clipped = !EqualRect(&now, &desk);
                        g_game_clip = now;
                        g_game_clip_set.store(true);
                    }
                    clip(nullptr);
                }
                if (show && !t_forced_show)
                {
                    int guard = 0;
                    while (show(TRUE) < 0 && ++guard < 64)
                    {
                    }
                    t_forced_show = guard > 0;
                }
                if (setcur)
                {
                    setcur(cross());
                }
                return;
            }
            // given back: what the game last asked for
            if (clip && g_game_clip_set.load())
            {
                clip(g_game_clipped ? &g_game_clip : nullptr);
            }
            if (show && t_forced_show)
            {
                int guard = 0;
                while (show(FALSE) >= 0 && ++guard < 64)
                {
                }
                t_forced_show = false;
            }
            if (setcur && g_game_cursor_set.load())
            {
                setcur(g_game_cursor.load());
            }
        }

        bool mouse_message(UINT k)
        {
            return k >= WM_MOUSEFIRST && k <= WM_MOUSELAST;
        }

        void filter(MSG* m)
        {
            switch_cursor();
            if (!m || !g_on.load(std::memory_order_relaxed) || !input_message(m->message) || !game_message(m))
            {
                return;
            }
            if (const HWND sink = g_wheel.load(std::memory_order_relaxed); sink && mouse_message(m->message))
            {
                // the game has the mouse captured (or the overlay is see-through there): the overlay gets it
                LPARAM lp = m->lParam;
                if (m->message != WM_MOUSEWHEEL && m->message != WM_MOUSEHWHEEL) // those carry screen positions
                {
                    POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                    MapWindowPoints(m->hwnd, sink, &pt, 1);
                    lp = MAKELPARAM(static_cast<short>(pt.x), static_cast<short>(pt.y));
                }
                PostMessageW(sink, m->message, m->wParam, lp);
            }
            // the game's pump gets a message that does nothing (IGCS does the same); WM_INPUT's data is
            // released by the system with the next raw input
            m->message = WM_NULL;
            m->wParam = 0;
            m->lParam = 0;
        }

        BOOL WINAPI peek_a(LPMSG m, HWND h, UINT lo, UINT hi, UINT remove)
        {
            const BOOL got = g_peek_a.load()(m, h, lo, hi, remove);
            if (got && (remove & PM_REMOVE))
            {
                filter(m);
            }
            else
            {
                switch_cursor();
            }
            return got;
        }

        BOOL WINAPI peek_w(LPMSG m, HWND h, UINT lo, UINT hi, UINT remove)
        {
            const BOOL got = g_peek_w.load()(m, h, lo, hi, remove);
            if (got && (remove & PM_REMOVE))
            {
                filter(m);
            }
            else
            {
                switch_cursor();
            }
            return got;
        }

        BOOL WINAPI get_a(LPMSG m, HWND h, UINT lo, UINT hi)
        {
            const BOOL got = g_get_a.load()(m, h, lo, hi);
            if (got > 0)
            {
                filter(m);
            }
            return got;
        }

        BOOL WINAPI get_w(LPMSG m, HWND h, UINT lo, UINT hi)
        {
            const BOOL got = g_get_w.load()(m, h, lo, hi);
            if (got > 0)
            {
                filter(m);
            }
            return got;
        }

        DWORD WINAPI pad(DWORD user, XINPUT_STATE* state)
        {
            const DWORD r = g_pad.load()(user, state);
            if (r == ERROR_SUCCESS && state && g_on.load(std::memory_order_relaxed))
            {
                // still connected, nothing pressed (the packet number moves on, so the game sees the release)
                std::memset(&state->Gamepad, 0, sizeof(state->Gamepad));
            }
            return r;
        }

        // Only the game window's thread is overruled (UE4SS's console, say, keeps its own cursor calls).
        bool overrule()
        {
            return g_on.load(std::memory_order_relaxed) && GetCurrentThreadId() == g_game_thread.load(std::memory_order_relaxed);
        }

        BOOL WINAPI clip_cursor(const RECT* r)
        {
            if (GetCurrentThreadId() == g_game_thread.load(std::memory_order_relaxed))
            {
                g_game_clipped = r != nullptr;
                if (r)
                {
                    g_game_clip = *r;
                }
                g_game_clip_set.store(true);
            }
            if (overrule())
            {
                return TRUE; // the cursor stays free while vertices are picked
            }
            return g_clip.load()(r);
        }

        BOOL WINAPI set_cursor_pos(int x, int y)
        {
            if (overrule())
            {
                return TRUE; // no pulling the cursor back to the middle
            }
            return g_setpos.load()(x, y);
        }

        HCURSOR WINAPI set_cursor(HCURSOR c)
        {
            if (GetCurrentThreadId() != g_game_thread.load(std::memory_order_relaxed))
            {
                return g_setcur.load()(c);
            }
            g_game_cursor.store(c);
            g_game_cursor_set.store(true);
            if (overrule() && !c)
            {
                c = cross(); // no hiding it either
            }
            return g_setcur.load()(c);
        }

        int WINAPI show_cursor(BOOL show)
        {
            if (overrule() && !show)
            {
                return -1; // "hidden", which ends UE's while (ShowCursor(false) >= 0) loop; nothing changes
            }
            return g_show.load()(show);
        }

        // ---- import tables ---------------------------------------------------------------------------------

        struct Target
        {
            const char* name;
            bool xinput; // from an XInput DLL, else from user32
            void* hook;
        };

        const Target kTargets[] = {
            {"PeekMessageA", false, reinterpret_cast<void*>(&peek_a)},
            {"PeekMessageW", false, reinterpret_cast<void*>(&peek_w)},
            {"GetMessageA", false, reinterpret_cast<void*>(&get_a)},
            {"GetMessageW", false, reinterpret_cast<void*>(&get_w)},
            {"XInputGetState", true, reinterpret_cast<void*>(&pad)},
            {"ClipCursor", false, reinterpret_cast<void*>(&clip_cursor)},
            {"SetCursorPos", false, reinterpret_cast<void*>(&set_cursor_pos)},
            {"SetCursor", false, reinterpret_cast<void*>(&set_cursor)},
            {"ShowCursor", false, reinterpret_cast<void*>(&show_cursor)},
        };

        bool same_text(const char* a, const char* b)
        {
            for (; *a && *b; ++a, ++b)
            {
                if (std::tolower(static_cast<unsigned char>(*a)) != std::tolower(static_cast<unsigned char>(*b)))
                {
                    return false;
                }
            }
            return *a == *b;
        }

        bool xinput_dll(const char* name)
        {
            char low[16]{};
            for (size_t i = 0; i < 6 && name[i]; ++i)
            {
                low[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(name[i])));
            }
            return std::strncmp(low, "xinput", 6) == 0;
        }

        // The real function for a hook: what the slot held, unless that is a delay-load stub of the module.
        void* real_for(const Target& t, const char* dll, void* slot_value, HMODULE module, size_t image)
        {
            const uintptr_t v = reinterpret_cast<uintptr_t>(slot_value);
            const uintptr_t base = reinterpret_cast<uintptr_t>(module);
            if (slot_value && slot_value != t.hook && !(v >= base && v < base + image))
            {
                return slot_value;
            }
            HMODULE from = GetModuleHandleA(dll);
            if (!from && t.xinput)
            {
                from = LoadLibraryA(dll); // a delay-loaded XInput not loaded yet
            }
            return from ? reinterpret_cast<void*>(GetProcAddress(from, t.name)) : nullptr;
        }

        bool set_real(const Target& t, void* real)
        {
            if (!real)
            {
                return false;
            }
            const auto keep = [&](auto& slot) {
                using F = typename std::remove_reference_t<decltype(slot)>::value_type;
                F expected = nullptr;
                slot.compare_exchange_strong(expected, reinterpret_cast<F>(real)); // the first one found stays
            };
            if (t.hook == reinterpret_cast<void*>(&peek_a)) keep(g_peek_a);
            else if (t.hook == reinterpret_cast<void*>(&peek_w)) keep(g_peek_w);
            else if (t.hook == reinterpret_cast<void*>(&get_a)) keep(g_get_a);
            else if (t.hook == reinterpret_cast<void*>(&get_w)) keep(g_get_w);
            else if (t.hook == reinterpret_cast<void*>(&clip_cursor)) keep(g_clip);
            else if (t.hook == reinterpret_cast<void*>(&set_cursor_pos)) keep(g_setpos);
            else if (t.hook == reinterpret_cast<void*>(&set_cursor)) keep(g_setcur);
            else if (t.hook == reinterpret_cast<void*>(&show_cursor)) keep(g_show);
            else keep(g_pad);
            return true;
        }

        bool write_slot(void** slot, void* value)
        {
            DWORD old = 0;
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
            {
                return false;
            }
            InterlockedExchangePointer(slot, value);
            DWORD ignored = 0;
            VirtualProtect(slot, sizeof(void*), old, &ignored);
            return true;
        }

        // One module's import (or delay import) entries: names in `names`, addresses in `slots`.
        void patch_entries(HMODULE module, size_t image, const char* dll, IMAGE_THUNK_DATA* names, IMAGE_THUNK_DATA* slots)
        {
            const bool is_user32 = same_text(dll, "user32.dll");
            const bool is_xinput = xinput_dll(dll);
            if (!is_user32 && !is_xinput)
            {
                return;
            }
            const uintptr_t base = reinterpret_cast<uintptr_t>(module);
            for (; names->u1.AddressOfData; ++names, ++slots)
            {
                if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
                {
                    continue;
                }
                const uintptr_t at = base + static_cast<uintptr_t>(names->u1.AddressOfData);
                if (at + sizeof(IMAGE_IMPORT_BY_NAME) > base + image)
                {
                    return;
                }
                const char* fn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(at)->Name;
                for (const Target& t : kTargets)
                {
                    if (t.xinput != is_xinput || std::strcmp(fn, t.name) != 0)
                    {
                        continue;
                    }
                    void** slot = reinterpret_cast<void**>(&slots->u1.Function);
                    if (g_slots.count(slot) || *slot == t.hook)
                    {
                        break;
                    }
                    if (!set_real(t, real_for(t, dll, *slot, module, image)))
                    {
                        break;
                    }
                    if (write_slot(slot, t.hook))
                    {
                        g_slots.insert(slot);
                        g_modules.insert(module);
                    }
                    break;
                }
            }
        }

        template <class T>
        T* at_rva(HMODULE module, size_t image, DWORD rva, size_t size = sizeof(T))
        {
            if (!rva || static_cast<size_t>(rva) + size > image)
            {
                return nullptr;
            }
            return reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(module) + rva);
        }

        void patch_module(HMODULE module, size_t image)
        {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
            if (image < sizeof(IMAGE_DOS_HEADER) || dos->e_magic != IMAGE_DOS_SIGNATURE)
            {
                return;
            }
            const auto* nt = at_rva<IMAGE_NT_HEADERS>(module, image, static_cast<DWORD>(dos->e_lfanew));
            if (!nt || nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC)
            {
                return;
            }
            const IMAGE_DATA_DIRECTORY& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
            for (auto* d = at_rva<IMAGE_IMPORT_DESCRIPTOR>(module, image, imports.VirtualAddress); d && d->Name; ++d)
            {
                const char* dll = at_rva<const char>(module, image, d->Name, 1);
                auto* names = at_rva<IMAGE_THUNK_DATA>(module, image, d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk);
                auto* slots = at_rva<IMAGE_THUNK_DATA>(module, image, d->FirstThunk);
                if (dll && names && slots && d->OriginalFirstThunk) // without names the slots can't be told apart
                {
                    patch_entries(module, image, dll, names, slots);
                }
            }
            const IMAGE_DATA_DIRECTORY& delayed = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
            for (auto* d = at_rva<IMAGE_DELAYLOAD_DESCRIPTOR>(module, image, delayed.VirtualAddress); d && d->DllNameRVA; ++d)
            {
                if (!(d->Attributes.RvaBased))
                {
                    continue; // old VA-based descriptors (VC6 era)
                }
                const char* dll = at_rva<const char>(module, image, d->DllNameRVA, 1);
                auto* names = at_rva<IMAGE_THUNK_DATA>(module, image, d->ImportNameTableRVA);
                auto* slots = at_rva<IMAGE_THUNK_DATA>(module, image, d->ImportAddressTableRVA);
                if (dll && names && slots)
                {
                    patch_entries(module, image, dll, names, slots);
                }
            }
        }

        // No C++ objects here: __try cannot share a function with destructors (MSVC C2712).
        void patch_guarded(HMODULE module, size_t image)
        {
            __try
            {
                patch_module(module, image);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                // a module that went away or has odd headers: skip it
            }
        }

        bool under(const std::wstring& path, const std::wstring& folder)
        {
            if (folder.empty() || path.size() < folder.size())
            {
                return false;
            }
            for (size_t i = 0; i < folder.size(); ++i)
            {
                if (std::towlower(path[i]) != std::towlower(folder[i]))
                {
                    return false;
                }
            }
            return true;
        }

        // Every module of the game: not this DLL, not Windows' own (their message loops are not the game's).
        void install()
        {
            HMODULE self = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&install),
                               &self);
            wchar_t windir[MAX_PATH]{};
            GetSystemWindowsDirectoryW(windir, MAX_PATH);
            const std::wstring windows = windir;
            const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
            if (snap == INVALID_HANDLE_VALUE)
            {
                g_problem = "could not list the game's modules";
                return;
            }
            MODULEENTRY32W me{};
            me.dwSize = sizeof(me);
            for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me))
            {
                if (me.hModule == self || under(me.szExePath, windows))
                {
                    continue;
                }
                patch_guarded(me.hModule, me.modBaseSize);
            }
            CloseHandle(snap);
            g_problem = g_slots.empty() ? "found no PeekMessage / GetMessage import to filter" : "";
        }
    } // namespace

    void set(bool on, void* game, void* wheel)
    {
        if (on)
        {
            g_game.store(static_cast<HWND>(game));
            g_wheel.store(static_cast<HWND>(wheel));
            g_game_thread.store(GetWindowThreadProcessId(static_cast<HWND>(game), nullptr));
            if (!g_on.load())
            {
                std::lock_guard guard(g_install);
                install(); // first time: the hooks; later: modules loaded since then
            }
        }
        const bool now = on && !g_slots.empty();
        if (g_on.exchange(now) != now)
        {
            g_gen.fetch_add(1); // the game's thread frees or gives back the cursor when it next pumps messages
            if (const HWND g = g_game.load())
            {
                PostMessageW(g, WM_NULL, 0, 0); // ... which this makes soon
            }
        }
    }

    bool active()
    {
        return g_on.load();
    }

    std::string describe()
    {
        std::lock_guard guard(g_install);
        if (!g_problem.empty())
        {
            return "not blocked: " + g_problem;
        }
        if (!g_on.load())
        {
            return "not blocked";
        }
        return "blocked (" + std::to_string(g_slots.size()) + " import slot(s) in " + std::to_string(g_modules.size()) + " module(s))";
    }
} // namespace uuepbs::input_block
