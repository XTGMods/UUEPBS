// UUEPBS - native half (plain DLL, no UE4SS headers)
//
// Scripts/main.lua maps this DLL into the game with package.loadlib(path, "*").
// DllMain only starts a service thread; everything else happens there:
//   * reads bridge_in.txt (what Lua found: the character, its meshes, bones, commands)
//   * tracks those meshes and installs the pose hook (win/pose_hook.cpp)
//   * polls the hotkey and runs the slider window (win/slider_window.cpp)
//   * writes bridge_out.txt (rescan / pick requests and command replies for Lua)
// Because nothing is linked against UE4SS, the same DLL works with any UE4SS build
// that runs Lua mods.
#include "core/body_groups.hpp"
#include "core/character_memory.hpp"
#include "core/character_names.hpp"
#include "core/costume_presets.hpp"
#include "core/portrait_requests.hpp"
#include "core/preset_library.hpp"
#include "ui/portraits.hpp"
#include "core/bridge.hpp"
#include "core/json.hpp"
#include "core/looks.hpp"
#include "core/morphs.hpp"
#include "core/preset_cycle.hpp"
#include "core/presets.hpp"
#include "core/hand_settings.hpp"
#include "core/registry.hpp"
#include "ui/panel_view.hpp"
#include "win/gpu_readback.hpp"
#include "win/mesh_overlay.hpp"
#include "win/pose_hook.hpp"
#include "win/slider_window.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <optional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;

    constexpr const char* kVersion = "v2.8.1";

    fs::path module_folder()
    {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&module_folder),
                           &self);
        wchar_t buffer[MAX_PATH * 2]{};
        GetModuleFileNameW(self, buffer, static_cast<DWORD>(std::size(buffer)));
        return fs::path(buffer).parent_path();
    }

    class Log
    {
      public:
        void open(const fs::path& file)
        {
            std::lock_guard guard(m_lock);
            m_file = file;
            std::ofstream out(m_file, std::ios::trunc); // one log per game session
        }

        void line(const std::string& text)
        {
            std::lock_guard guard(m_lock);
            if (m_file.empty())
            {
                return;
            }
            std::ofstream out(m_file, std::ios::app);
            const std::time_t now = std::time(nullptr);
            std::tm local{};
            localtime_s(&local, &now);
            char stamp[32];
            std::strftime(stamp, sizeof(stamp), "%H:%M:%S", &local);
            out << '[' << stamp << "] " << text << '\n';
        }

        fs::path file() const { return m_file; }

      private:
        std::mutex m_lock;
        fs::path m_file;
    };

    Log g_log;

    bool read_whole(const fs::path& file, std::string& out)
    {
        std::ifstream in(file, std::ios::binary);
        if (!in)
        {
            return false;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        out = ss.str();
        return true;
    }

    // Write to a temp file, then swap it in, so Lua never sees half a file.
    bool write_atomically(const fs::path& file, const std::string& text)
    {
        const fs::path tmp = file.wstring() + L".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return false;
            }
            out << text;
        }
        return MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) != 0; // no disk flush: Lua reads it from the cache
    }

    std::string key_label(int vk)
    {
        if (vk >= 0x70 && vk <= 0x87)
        {
            return "F" + std::to_string(vk - 0x70 + 1);
        }
        const UINT scan = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC_EX);
        const LONG lparam = static_cast<LONG>(((scan & 0xFF) << 16) | ((scan & 0xFF00) == 0xE000 ? (1 << 24) : 0));
        wchar_t name[64]{};
        if (scan && GetKeyNameTextW(lparam, name, 64) > 0)
        {
            char utf8[128]{};
            WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof(utf8), nullptr, nullptr);
            return utf8;
        }
        return "key " + std::to_string(vk);
    }

    class Service final : public uuepbs::ui::TargetSource
    {
      public:
        void run()
        {
            m_folder = module_folder();
            m_in = m_folder / L"bridge_in.txt";
            m_out_file = m_folder / L"bridge_out.txt";
            g_log.open(m_folder / L"UUEPBS.log");
            g_log.line(std::string("UUEPBS (Universal Unreal Engine Player Body Sliders) ") + kVersion + " by XTGMods loaded from " + uuepbs::path_to_utf8(m_folder));

            char session[32];
            std::snprintf(session, sizeof(session), "%lx-%llx", GetCurrentProcessId(), static_cast<unsigned long long>(GetTickCount64()));
            {
                std::lock_guard guard(m_lock);
                m_out.session = session;
            }
            uuepbs::Registry::instance().set_safe_reader(&uuepbs::hook::safe_read);

            // Hotkeys are polled every 30 ms; the bridge, file watches and hook upkeep run
            // every 240 ms (Lua itself only looks at the bridge every 400 ms).
            unsigned tick = 0;
            while (!m_quit.load())
            {
                poll_hotkey();
                if (tick % 8 != 0 && morphs_changed() && Clock::now() - last_publish() >= std::chrono::milliseconds(60))
                {
                    publish(); // morph slider drags reach Lua without waiting for the next bridge step
                }
                if (tick++ % 8 == 0)
                {
                    try
                    {
                        step();
                    }
                    catch (const std::exception& e)
                    {
                        g_log.line(std::string("error: ") + e.what());
                    }
                }
                Sleep(30);
            }
        }

        void quit() { m_quit.store(true); }

        // ---- TargetSource (called from the window thread) --------------------
        std::vector<uuepbs::ui::TargetChoice> targets() override
        {
            std::lock_guard guard(m_lock);
            std::vector<uuepbs::ui::TargetChoice> out;
            for (const auto& c : m_state.candidates)
            {
                out.push_back({c.id, c.label, c.key, c.engine});
            }
            return out;
        }

        uuepbs::ui::TargetChoice current_target() override
        {
            std::lock_guard guard(m_lock);
            return {m_state.target.id, m_state.target.label, m_state.target.key, m_state.target.engine};
        }

        void pick_target(const std::string& id) override
        {
            std::lock_guard guard(m_lock);
            ++m_out.pick;
            m_out.pick_id = id;
            m_out_dirty = true;
        }

        void refresh_targets() override
        {
            std::lock_guard guard(m_lock);
            ++m_out.refresh;
            m_out_dirty = true;
        }

        void relist_targets() override
        {
            std::lock_guard guard(m_lock);
            ++m_out.relist;
            m_out_dirty = true;
        }

        void request_rescan() override
        {
            std::lock_guard guard(m_lock);
            ++m_out.rescan;
            m_out_dirty = true;
            m_retry_hook = true; // a refused hook gets another try right away
        }

        void request_portrait(const std::string& id, const std::string& stem, bool retake) override
        {
            std::lock_guard guard(m_portrait_lock);
            if (m_portrait_requests.add(id, stem, retake) && !m_portrait_requests.write(m_folder / L"portrait_requests.txt"))
            {
                g_log.line("could not write portrait_requests.txt");
            }
        }

        void request_thumbnail(const std::string& id, const std::string& preset) override
        {
            std::lock_guard guard(m_portrait_lock);
            if (m_thumbnail_requests.add(id, preset) && !m_thumbnail_requests.write(m_folder / L"thumbnail_requests.txt"))
            {
                g_log.line("could not write thumbnail_requests.txt");
            }
        }

        std::string identity_of(const std::string& key) override
        {
            std::lock_guard guard(m_lock);
            if (m_state.target.key == key && !m_state.target.identity.empty())
            {
                return m_state.target.identity;
            }
            for (const auto& n : m_state.npcs)
            {
                if (n.key == key)
                {
                    return n.identity;
                }
            }
            return {};
        }

        std::string refresh_hotkey_text() override
        {
            const int vk = m_refresh_key.load();
            return vk ? key_label(vk) : std::string();
        }

        std::string link_text() override
        {
            std::lock_guard guard(m_lock);
            if (m_state.session.empty())
            {
                return "waiting for Scripts/main.lua (is the mod enabled in UE4SS?)";
            }
            std::string text = "connected, script " + m_state.setting("version", "?") + ", " + std::to_string(m_state.rigs.size()) + " mesh(es)";
            const std::string game = m_state.setting("game");
            if (!game.empty())
            {
                text += ", game " + game;
            }
            const std::string engine = m_state.setting("engine");
            if (!engine.empty())
            {
                text += ", UE " + engine;
            }
            return text;
        }

        std::string hotkey_text() override { return key_label(m_hotkey.load()); }

        std::string preset_hotkeys_text() override
        {
            const int next = m_next_preset_key.load();
            const int prev = m_prev_preset_key.load();
            if (!next && !prev)
            {
                return {};
            }
            std::string text;
            if (prev)
            {
                text += "previous preset " + key_label(prev);
            }
            if (next)
            {
                text += std::string(text.empty() ? "" : ", ") + "next preset " + key_label(next);
            }
            return text;
        }

        int auto_ground() override
        {
            std::lock_guard guard(m_lock);
            if (m_ground_wish >= 0)
            {
                return m_ground_wish; // clicked, the script has not answered yet
            }
            const std::string on = m_state.setting("ground_ui");
            return on.empty() ? -1 : on == "1" ? 1 : 0; // "" = a script without the switch
        }

        void set_auto_ground(bool on) override
        {
            std::lock_guard guard(m_lock);
            ++m_out.ground;
            m_out.ground_on = on;
            m_ground_wish = on ? 1 : 0;
            m_out_dirty = true;
        }

        bool hand_contact(uuepbs::HandOptions& out, bool& custom) override
        {
            std::lock_guard guard(m_hand_lock);
            if (!m_hand_known)
            {
                return false; // a script without Hand Contact settings
            }
            out = m_hand_ui ? *m_hand_ui : m_hand_config;
            custom = m_hand_ui.has_value();
            return true;
        }

        void set_hand_contact(const uuepbs::HandOptions& o) override
        {
            std::lock_guard guard(m_hand_lock);
            m_hand_ui = uuepbs::hand_settings::clamp(o);
            if (!m_hand_file.empty())
            {
                std::ofstream f(m_hand_file, std::ios::binary | std::ios::trunc);
                f << uuepbs::hand_settings::write(*m_hand_ui);
            }
            apply_hands_locked();
        }

        void reset_hand_contact() override
        {
            std::lock_guard guard(m_hand_lock);
            m_hand_ui.reset();
            if (!m_hand_file.empty())
            {
                std::error_code ec;
                fs::remove(m_hand_file, ec);
            }
            apply_hands_locked();
        }

        std::vector<std::string> hand_status() override
        {
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            return reg.hand_status(reg.active_actor());
        }

        // config.lua's values, or the window's while it has some (m_hand_lock held)
        void apply_hands_locked()
        {
            if (!m_hand_known)
            {
                return;
            }
            uuepbs::HandOptions h = m_hand_ui ? *m_hand_ui : m_hand_config;
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            const uuepbs::HandOptions old = reg.hands();
            std::vector<std::string> folded;
            for (const auto& a : m_hand_anims)
            {
                folded.push_back(uuepbs::fold_case(a));
            }
            if (old.enabled != h.enabled || old.full_within != h.full_within || old.fade_out != h.fade_out || old.strength != h.strength ||
                old.shoulder_turn != h.shoulder_turn || old.stretch != h.stretch || old.fingers != h.fingers || old.feet != h.feet ||
                reg.hand_anims() != folded)
            {
                reg.set_hands(h, m_hand_anims);
                char line[256];
                std::snprintf(line, sizeof line, "hand contact (%s): %s, strength %.2f, contact %.2f-%.2f x arm, shoulder %.0f deg, stretch %.2fx%s%s",
                              m_hand_ui ? "window" : "config.lua", h.enabled ? "on" : "off", h.strength, h.full_within, h.fade_out, h.shoulder_turn,
                              h.stretch, m_hand_list.empty() ? ", every animation" : ", only while playing: ", m_hand_list.c_str());
                g_log.line(line);
            }
        }

        int collision_follow() override
        {
            std::lock_guard guard(m_lock);
            if (m_collision_wish >= 0)
            {
                return m_collision_wish; // clicked, the script has not answered yet
            }
            const std::string on = m_state.setting("collision_ui");
            return on.empty() ? -1 : on == "1" ? 1 : 0; // "" = a script without the switch
        }

        void set_collision_follow(bool on) override
        {
            std::lock_guard guard(m_lock);
            ++m_out.collision;
            m_out.collision_on = on;
            m_collision_wish = on ? 1 : 0;
            m_out_dirty = true;
        }

        std::string physics_mode() override
        {
            std::lock_guard guard(m_lock);
            return m_physics_wish.empty() ? m_state.setting("physics_ui") : m_physics_wish;
        }

        void set_physics_mode(const std::string& mode) override
        {
            std::lock_guard guard(m_lock);
            ++m_out.physics;
            m_out.physics_mode = mode;
            m_physics_wish = mode;
            m_out_dirty = true;
        }

        std::string physics_info() override
        {
            std::lock_guard guard(m_lock);
            return m_state.setting("physics_info");
        }

        std::string compare_hotkey_text() override
        {
            const int vk = m_compare_key.load();
            return vk ? key_label(vk) : std::string();
        }

        std::string write_diagnostics() override
        {
            const uintptr_t comp = uuepbs::Registry::instance().primary_component();
            int32_t bones = 0;
            {
                std::lock_guard guard(m_lock);
                for (const auto& r : m_state.rigs)
                {
                    if (r.address == comp)
                    {
                        bones = static_cast<int32_t>(r.names.size());
                    }
                }
            }
            if (!comp)
            {
                g_log.line("diagnostics: no mesh is tracked yet");
            }
            else
            {
                g_log.line("diagnostics:\n" + uuepbs::hook::diagnose(reinterpret_cast<void*>(comp), bones));
            }
            return uuepbs::path_to_utf8(g_log.file());
        }

      private:
        // ---------------------------------------------------------------- hotkey
        static bool game_has_focus()
        {
            DWORD pid = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &pid);
            return pid == GetCurrentProcessId(); // the game or our own window
        }

        // Edge-triggered: true once per key press while the game or the window has focus.
        static bool pressed(int vk, bool& was_down)
        {
            if (!vk)
            {
                return false;
            }
            const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
            const bool fired = down && !was_down && game_has_focus();
            was_down = down;
            return fired;
        }

        void poll_hotkey()
        {
            if (!m_window_started)
            {
                return;
            }
            if (pressed(m_hotkey.load(), m_key_down))
            {
                uuepbs::ui::toggle();
            }
            if (pressed(m_refresh_key.load(), m_refresh_down))
            {
                refresh_now();
            }
            if (pressed(m_next_preset_key.load(), m_next_preset_down))
            {
                cycle_preset(+1);
            }
            if (pressed(m_prev_preset_key.load(), m_prev_preset_down))
            {
                cycle_preset(-1);
            }
            poll_compare_key();
        }

        // Next / previous preset hotkeys (and "ubs next" / "ubs prev"): loads the following preset
        // onto the character picked in the window (the player unless you picked someone else).
        // Each character keeps its own place in the list. Runs on this thread only.
        std::string cycle_preset(int step)
        {
            if (!m_shelf.ready())
            {
                return "the preset folder is not set up yet";
            }
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            const std::string who = reg.active_actor();
            const std::vector<std::string> names = m_shelf.list();
            const std::string name = uuepbs::PresetCycle::pick(names, m_cycle.current(who), step);
            if (name.empty())
            {
                uuepbs::ui::post_message("No presets to cycle through yet (save one in the Presets tab)");
                return "no presets saved yet";
            }
            m_cycle.remember(who, name); // also when it fails to load, so a broken file is skipped next time
            uuepbs::EditBook book;
            uuepbs::MorphBook morphs;
            std::string message;
            std::string text;
            if (m_shelf.load(name, book, message, &morphs))
            {
                uuepbs::looks::keep_when_absent(morphs, reg.morphs()); // like "ubs load": a preset without looks keeps them
                reg.replace_edits(std::move(book));
                reg.replace_morphs(std::move(morphs));
                text = "Preset " + uuepbs::PresetCycle::position(names, name) + ": " + name + " (" + message + ")";
            }
            else
            {
                text = "Could not load preset " + name + ": " + message;
            }
            g_log.line(text);
            uuepbs::ui::post_message(text);
            return text;
        }

        // Hold-to-compare: the original body shows while CompareKey is down (and the game or the
        // window has focus). The window's Before / After switch ends when the window closes, so
        // the game is never left showing the original by accident.
        void poll_compare_key()
        {
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            const int vk = m_compare_key.load();
            const bool down = vk && (GetAsyncKeyState(vk) & 0x8000) != 0 && game_has_focus();
            reg.set_compare_held(down);
            if (reg.compare().latched() && !uuepbs::ui::visible())
            {
                reg.set_compare(false);
            }
        }

        // Same as the window's Refresh button: rescan the character, relist the picker, and
        // give the pose hook a fresh try (useful when a game sets its character up late).
        void refresh_now()
        {
            refresh_targets();
            request_rescan();
            uuepbs::ui::post_message("Refreshing (" + key_label(m_refresh_key.load()) + ")...");
        }

        // ---------------------------------------------------------------- bridge
        void step()
        {
            read_lua_state();
            watch_body_map();
            keep_hook_going();
            track_window();

            // Once per session, a few seconds after the hook first went in: rescan the character
            // (some games finish setting it up late; VanySlash used to need a manual F7).
            if (m_auto_refresh_at != Clock::time_point{} && Clock::now() >= m_auto_refresh_at)
            {
                m_auto_refresh_at = {};
                g_log.line("automatic refresh after the pose hook went in");
                request_rescan();
            }

            if (uuepbs::Registry::instance().take_rescan_request())
            {
                request_rescan();
            }
            const std::string wd = uuepbs::hook::watchdog();
            if (!wd.empty())
            {
                g_log.line(wd);
                if (wd.rfind("pose hook confirmed", 0) == 0)
                {
                    g_log.line("to pin these values for this game, add to its GameProfiles JSON: " + uuepbs::hook::profile_snippet());
                }
                if (!uuepbs::hook::active())
                {
                    m_hook_attempts.clear(); // start over on the next poll
                    m_last_hook_line.clear();
                }
            }
            report_rigs();
            persist_characters();
            publish();
        }

        // ---------------------------------------------------------------- remembered NPCs
        void restore_character(const std::string& key, const std::string& identity, const std::string& label)
        {
            if (m_characters.restore(uuepbs::Registry::instance(), key, identity, label))
            {
                uuepbs::ui::post_message("Restored " + label + "'s sliders");
            }
        }

        void persist_characters()
        {
            if (!m_characters.ready())
            {
                return;
            }
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            const auto now = Clock::now();
            m_characters.persist(reg, now);
            // The list Lua looks out for (and the window shows), refreshed every few seconds.
            if (now >= m_char_list_check)
            {
                m_char_list_check = now + std::chrono::seconds(3);
                std::vector<std::string> list = m_characters.list();
                reg.set_remembered(list);
                std::lock_guard guard(m_lock);
                if (list != m_out.remembered)
                {
                    m_out.remembered = std::move(list);
                    m_out_dirty = true;
                }
            }
        }

        // Lua refreshes the Character picker only while the window is open (listing actors is
        // expensive on the game thread), so it is told when that is.
        void track_window()
        {
            const bool open = m_window_started && uuepbs::ui::visible();
            std::lock_guard guard(m_lock);
            if (m_out.window_open != open)
            {
                m_out.window_open = open;
                m_out_dirty = true;
                if (!open && m_mesh_overlay)
                {
                    // window closed: the mesh overlay goes, and with it Pick mode and its hold on the game's input
                    uuepbs::overlay::Settings s = uuepbs::overlay::settings();
                    if (s.shown || s.pick)
                    {
                        s.shown = false;
                        s.pick = false;
                        uuepbs::overlay::set_settings(s);
                    }
                }
            }
        }

        // "Hook": { "Slot": 330, "Buffers": "0x610", "ReadIndex": "0x658" } in the game profile pins
        // the pose hook for games where the automatic search struggles.
        void apply_hook_override(const std::string& profile_text)
        {
            uuepbs::json::JsonValue root;
            std::string error;
            uuepbs::json::JsonReader reader(profile_text);
            int slot = -1;
            uint32_t buffers = 0, read = 0;
            if (reader.read(root, error))
            {
                if (const uuepbs::json::JsonValue* h = root.find("Hook"); h && h->kind == uuepbs::json::JsonValue::Kind::Object)
                {
                    auto number = [&](const char* key) -> int64_t {
                        const uuepbs::json::JsonValue* v = h->find(key);
                        if (!v)
                        {
                            return -1;
                        }
                        if (v->kind == uuepbs::json::JsonValue::Kind::Number)
                        {
                            return static_cast<int64_t>(v->number);
                        }
                        if (v->kind == uuepbs::json::JsonValue::Kind::String)
                        {
                            return static_cast<int64_t>(std::strtoll(v->text.c_str(), nullptr, 0)); // "0x610" or "1552"
                        }
                        return -1;
                    };
                    const int64_t s = number("Slot"), b = number("Buffers"), r = number("ReadIndex");
                    if (s >= 0 && b > 0 && r > 0)
                    {
                        slot = static_cast<int>(s);
                        buffers = static_cast<uint32_t>(b);
                        read = static_cast<uint32_t>(r);
                    }
                }
            }
            if (slot != m_override_slot || buffers != m_override_buffers || read != m_override_read)
            {
                m_override_slot = slot;
                m_override_buffers = buffers;
                m_override_read = read;
                uuepbs::hook::set_override(slot, buffers, read);
                if (slot >= 0)
                {
                    g_log.line("game profile pins the pose hook: slot " + std::to_string(slot) + ", buffers " + std::to_string(buffers) + ", read index " +
                               std::to_string(read));
                }
            }
        }

        static uint64_t file_stamp(const fs::path& file)
        {
            WIN32_FILE_ATTRIBUTE_DATA attr{};
            if (file.empty() || !GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &attr))
            {
                return 0;
            }
            return ((static_cast<uint64_t>(attr.ftLastWriteTime.dwHighDateTime) << 32) | attr.ftLastWriteTime.dwLowDateTime) ^ attr.nFileSizeLow;
        }

        // Scripts/BoneDictionary.json and the game profile's "BodyGroups": reloaded whenever
        // either file changes, so edits show up in the Simplified Panel without restarting the game.
        // The same profile read also picks up "MorphGroups" / "ExcludeMorphs".
        void watch_body_map()
        {
            const auto now = Clock::now();
            if (now < m_body_check)
            {
                return;
            }
            m_body_check = now + std::chrono::seconds(2);
            fs::path profile;
            {
                std::lock_guard guard(m_lock);
                const std::string p = m_state.setting("profile_file");
                profile = p.empty() ? fs::path() : uuepbs::path_from_utf8(p);
            }
            const fs::path dict_path = m_folder.parent_path() / L"Scripts" / L"BoneDictionary.json";
            const uint64_t ds = file_stamp(dict_path);
            const uint64_t ps = file_stamp(profile);
            if (m_body_loaded && ds == m_dict_stamp && ps == m_profile_stamp && profile == m_profile_path)
            {
                return;
            }
            m_body_loaded = true;
            m_dict_stamp = ds;
            m_profile_stamp = ps;
            m_profile_path = profile;

            uuepbs::BoneDictionary dict = uuepbs::BoneDictionary::builtin();
            std::string status;
            std::string text, message;
            if (ds && read_whole(dict_path, text))
            {
                uuepbs::BoneDictionary parsed;
                if (uuepbs::BoneDictionary::parse(text, parsed, message))
                {
                    dict = std::move(parsed);
                    status = "BoneDictionary.json (" + message + ")";
                }
                else
                {
                    status = "BoneDictionary.json has a mistake, using the built-in one: " + message;
                }
            }
            else
            {
                status = "built-in dictionary (Scripts\\BoneDictionary.json not found)";
            }
            std::vector<uuepbs::UserGroup> user;
            uuepbs::MorphProfile morph_profile;
            std::string morph_status = "no morph settings in the game profile";
            if (ps && read_whole(profile, text))
            {
                apply_hook_override(text);
                std::string morph_message;
                if (uuepbs::parse_morph_profile(text, morph_profile, morph_message))
                {
                    morph_status = morph_message;
                }
                else
                {
                    morph_status = "game profile morph settings ignored: " + morph_message;
                }
                if (uuepbs::parse_user_groups(text, user, message))
                {
                    if (!user.empty())
                    {
                        status += ", game profile: " + message;
                    }
                }
                else
                {
                    status += ", game profile BodyGroups ignored: " + message;
                }
            }
            g_log.line("simplified panel mapping: " + status + "; morphs: " + morph_status);
            uuepbs::BodyMapSource::instance().set(std::move(dict), std::move(user), status);
            uuepbs::MorphProfileSource::instance().set(std::move(morph_profile), morph_status);
        }

        // Once, some seconds after the hook went in: did the tracked meshes actually get edited?
        void report_rigs()
        {
            if (m_report_at == Clock::time_point{} || Clock::now() < m_report_at)
            {
                return;
            }
            m_report_at = {};
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            const size_t edits = reg.edits().size();
            std::string text = "status after 15 s: " + uuepbs::hook::describe() + ", " + std::to_string(edits) + " edited bone(s), sliders " +
                               (reg.enabled() ? "on" : "off");
            bool any = false;
            for (const auto& r : reg.rigs())
            {
                text += "\n  " + r.label + (r.primary ? " (primary)" : "") + ": " + std::to_string(r.bones) + " bones, " + std::to_string(r.frames) +
                        " poses edited" + (r.follows ? ", follows the main mesh (not edited twice)" : "") + (r.stale ? ", STALE" : "");
                any = any || r.frames > 0;
            }
            if (!any)
            {
                text += "\n  -> the hooked function has not run for any tracked mesh: it is probably the wrong function for this game. "
                        "Please send this log.";
            }
            g_log.line(text);
        }

        void read_lua_state()
        {
            WIN32_FILE_ATTRIBUTE_DATA attr{};
            if (!GetFileAttributesExW(m_in.c_str(), GetFileExInfoStandard, &attr))
            {
                return;
            }
            const uint64_t stamp = (static_cast<uint64_t>(attr.ftLastWriteTime.dwHighDateTime) << 32) | attr.ftLastWriteTime.dwLowDateTime;
            const uint64_t size = (static_cast<uint64_t>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
            if (stamp == m_in_stamp && size == m_in_size && !m_in_retry)
            {
                return;
            }
            std::string text;
            if (!read_whole(m_in, text))
            {
                m_in_retry = true;
                return;
            }
            std::string why;
            auto parsed = uuepbs::bridge::parse_lua_state(text, &why);
            if (!parsed)
            {
                m_in_retry = true; // Lua is mid-write; next poll
                return;
            }
            m_in_retry = false;
            m_in_stamp = stamp;
            m_in_size = size;
            apply(std::move(*parsed));
        }

        void apply(uuepbs::bridge::LuaState state)
        {
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            bool new_session = false;
            {
                std::lock_guard guard(m_lock);
                new_session = state.session != m_state.session;
                m_last_read = Clock::now();
            }
            if (new_session)
            {
                g_log.line("script connected (session " + state.session + ")");
                reg.untrack_all();
                m_rig_keys.clear();
                std::lock_guard guard(m_lock);
                m_out.ack = 0;
                m_out.lua_session = state.session;
                m_out.replies.clear();
                m_hook_attempts.clear();
                m_last_hook_line.clear();
                m_out_dirty = true;
            }

            setup(state);
            // The character picked in the window gets the sliders; others keep their own edits.
            reg.set_active_actor(state.target.key, state.target.label, state.target.id, state.target.engine);
            for (const std::string& key : state.gone)
            {
                const auto edited = reg.edited_actors();
                const auto it = std::find_if(edited.begin(), edited.end(), [&](const uuepbs::ActorSummary& a) { return a.key == key; });
                if (it != edited.end() && key != uuepbs::kPlayerActor)
                {
                    g_log.line("character " + it->label + " is gone" + (it->identity.empty() ? "; its sliders were dropped" : " (still remembered as " + it->identity + ")"));
                    reg.forget_actor(key, false); // despawned, not released: a remembered NPC comes back with its sliders
                }
            }
            // Character Switch Watcher: the player character changed (same pawn, another party member).
            if (!state.switch_who.empty())
            {
                const std::string line = m_characters.switch_player(reg, state.switch_who, Clock::now());
                if (!line.empty())
                {
                    g_log.line("character switch: " + line);
                    uuepbs::ui::post_message("Now playing " + state.switch_who);
                }
            }
            // Per-costume presets: the player put another costume on.
            if (!state.costume.key.empty())
            {
                wear_costume(state.costume);
            }
            // Remembered NPCs: picked in the window, or found near the player by Lua.
            if (state.target.key != uuepbs::kPlayerActor && !state.target.identity.empty())
            {
                reg.set_actor_identity(state.target.key, state.target.identity);
                restore_character(state.target.key, state.target.identity, state.target.label);
            }
            for (const auto& n : state.npcs)
            {
                if (n.key != uuepbs::kPlayerActor)
                {
                    reg.set_actor_identity(n.key, n.identity);
                    restore_character(n.key, n.identity, n.label);
                }
            }
            // Character Switch Watcher: the party members' followers share those sliders (they don't keep NPC files of their own)
            {
                std::vector<uuepbs::CharacterMemory::PartyLink> links;
                for (const auto& p : state.party)
                {
                    reg.set_actor_identity(p.key, "");
                    links.push_back({p.key, p.identity, p.label});
                }
                m_characters.set_party_links(std::move(links));
            }
            sync_rigs(state);
            sync_morph_names(state);
            if (m_mesh_overlay)
            {
                std::vector<uuepbs::overlay::RigChoice> choices;
                for (const auto& r : state.rigs)
                {
                    choices.push_back({r.address, r.owner.empty() ? r.label : r.owner + " / " + r.label, r.actor, r.primary, false, r.names, r.parents, r.reference});
                }
                for (const auto& r : state.views)
                {
                    // costume pieces on other skeletons: shown by the overlay, never edited
                    choices.push_back({r.address, (r.owner.empty() ? r.label : r.owner + " / " + r.label) + " (view only)", r.actor, false, true, r.names, r.parents, {}});
                }
                uuepbs::overlay::set_rigs(std::move(choices), state.target.key);
                uuepbs::overlay::feed(state.mview);
            }

            std::vector<uuepbs::bridge::Command> todo;
            {
                std::lock_guard guard(m_lock);
                for (const auto& c : state.commands)
                {
                    if (c.id > m_out.ack)
                    {
                        todo.push_back(c);
                    }
                }
                m_state = std::move(state);
                if (m_ground_wish >= 0 && m_state.setting("ground_ui") == (m_ground_wish == 1 ? "1" : "0"))
                {
                    m_ground_wish = -1; // the script took the window's Auto Ground switch
                }
                if (m_collision_wish >= 0 && m_state.setting("collision_ui") == (m_collision_wish == 1 ? "1" : "0"))
                {
                    m_collision_wish = -1; // the script took the window's collision switch
                }
                if (!m_physics_wish.empty() && m_state.setting("physics_ui") == m_physics_wish)
                {
                    m_physics_wish.clear(); // the script took the window's Jiggle physics choice
                }
            }
            for (const auto& c : todo)
            {
                const std::string reply = run_command(c);
                std::lock_guard guard(m_lock);
                m_out.ack = std::max(m_out.ack, c.id);
                m_out.replies.push_back({c.id, reply});
                while (m_out.replies.size() > 8)
                {
                    m_out.replies.erase(m_out.replies.begin());
                }
                m_out_dirty = true;
            }
        }

        // Per-costume presets (core/costume_presets.hpp): the costume's linked preset is loaded on the player,
        // a changed costume is offered its old preset in the window, "others" may reset or load one preset.
        void wear_costume(const uuepbs::bridge::Costume& costume)
        {
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            const bool has_sliders = !reg.edits_of(uuepbs::kPlayerActor).empty() || !reg.morphs_of(uuepbs::kPlayerActor).empty();
            const uuepbs::CostumePresets::Action a = m_costumes.wear({costume.path, costume.key, costume.label, costume.meshes}, has_sliders);
            using Kind = uuepbs::CostumePresets::Action::Kind;
            if (a.kind == Kind::Load)
            {
                uuepbs::EditBook book;
                uuepbs::MorphBook morphs;
                std::string message;
                if (m_shelf.load(a.preset, book, message, &morphs))
                {
                    uuepbs::looks::keep_when_absent(morphs, reg.morphs_of(uuepbs::kPlayerActor)); // like Load: a preset without looks keeps them
                    reg.replace_edits_of(uuepbs::kPlayerActor, std::move(book));
                    reg.replace_morphs_of(uuepbs::kPlayerActor, std::move(morphs));
                    g_log.line(a.text + " loaded (" + message + ")");
                    uuepbs::ui::post_message("Costume " + costume.label + ": loaded preset " + a.preset);
                }
                else
                {
                    g_log.line(a.text + ": could not load it: " + message);
                    uuepbs::ui::post_message("Costume " + costume.label + ": could not load preset " + a.preset + " (" + message + ")");
                }
                return;
            }
            if (a.kind == Kind::Reset)
            {
                uuepbs::MorphBook morphs;
                uuepbs::looks::keep_when_absent(morphs, reg.morphs_of(uuepbs::kPlayerActor));
                reg.replace_edits_of(uuepbs::kPlayerActor, {});
                reg.replace_morphs_of(uuepbs::kPlayerActor, std::move(morphs));
                uuepbs::ui::post_message("Costume " + costume.label + ": no preset linked, sliders reset (Presets tab: Persistent sliders keeps them)");
            }
            else if (a.kind == Kind::Ask)
            {
                uuepbs::ui::post_message("Costume " + costume.label + " changed since preset " + a.preset + " was linked (Presets tab)");
            }
            if (!a.text.empty())
            {
                g_log.line(a.text);
            }
        }

        // ubs costume [link <preset> | unlink | autoload on|off | persistent on|off]: what the player wears and the preset it loads; links the costume.
        std::string costume_command(const std::string& argument)
        {
            if (!m_costumes.ready())
            {
                return "the preset folder is not set up yet";
            }
            const auto cur = m_costumes.current();
            if (!cur)
            {
                return "no costume seen yet (CostumePresets in config.lua; the player's meshes tell it)";
            }
            const std::string name = cur->label.empty() ? cur->key : cur->label;
            const std::string verb = fold_arg(argument.substr(0, argument.find(' ')));
            const std::string rest = argument.find(' ') == std::string::npos ? std::string() : argument.substr(argument.find(' ') + 1);
            std::string text;
            if (verb == "link")
            {
                if (rest.empty() || !m_shelf.exists(rest))
                {
                    return "no preset named '" + rest + "' (ubs list shows them)";
                }
                text = m_costumes.link(*cur, rest) ? "'" + rest + "' now loads whenever " + name + " is put on" : "could not write " + uuepbs::path_to_utf8(m_costumes.file());
            }
            else if (verb == "autoload")
            {
                const bool on = fold_arg(rest) != "off";
                text = !m_costumes.set_autoload(on) ? "could not write " + uuepbs::path_to_utf8(m_costumes.file())
                       : on ? std::string("auto-load linked presets on: a costume loads its linked preset when it is put on")
                            : std::string("auto-load linked presets off: linked presets load only by hand (Presets tab > This costume)");
            }
            else if (verb == "persistent")
            {
                const bool on = fold_arg(rest) != "off";
                text = !m_costumes.set_persistent(on) ? "could not write " + uuepbs::path_to_utf8(m_costumes.file())
                       : on ? std::string("persistent sliders on: they stay through every costume without a preset of its own")
                            : std::string("persistent sliders off: a costume without a preset of its own resets the sliders");
            }
            else if (verb == "unlink")
            {
                text = m_costumes.unlink(cur->key) ? name + " no longer loads a preset" : name + " has no preset linked";
            }
            else
            {
                const auto own = m_costumes.link_of(cur->key);
                const auto like = own ? std::nullopt : m_costumes.similar_to(*cur);
                text = "costume: " + name + " (" + cur->key + ", meshes " + cur->meshes + ")\n";
                text += own    ? (m_costumes.autoload() ? "loads preset " : "linked to preset (auto-load off) ") + own->preset
                        : like ? "changed since preset " + like->preset + " was linked (Presets tab > This costume: Use its preset)"
                        : m_costumes.persistent() ? std::string("no preset linked; persistent sliders: they stay as they are")
                                                  : std::string("no preset linked; other costumes: ") + uuepbs::CostumePresets::others_name(m_costumes.others()) +
                                                        (m_costumes.others() == uuepbs::CostumePresets::Others::Preset ? " " + m_costumes.others_preset() : std::string());
                text += "\n" + std::to_string(m_costumes.links().size()) + " costume(s) linked";
                return text;
            }
            uuepbs::ui::post_message(text);
            return text;
        }

        void setup(const uuepbs::bridge::LuaState& state)
        {
            // Lua cannot create folders: it asks for Scripts\GameProfiles here if it went missing.
            const std::string mk = state.setting("mkdir");
            if (!mk.empty() && mk != m_made_dir)
            {
                m_made_dir = mk;
                const fs::path dir = uuepbs::path_from_utf8(mk).lexically_normal();
                const fs::path mod = m_folder.parent_path().lexically_normal();
                const auto rel = dir.lexically_relative(mod);
                if (!rel.empty() && rel.native().rfind(L"..", 0) != 0) // only inside this mod's folder
                {
                    std::error_code ec;
                    fs::create_directories(dir, ec);
                    g_log.line("created folder " + mk + (ec ? " failed: " + ec.message() : ""));
                }
            }

            const int vk = uuepbs::bridge::virtual_key_from_name(state.setting("key", "F6"));
            m_hotkey.store(vk ? vk : VK_F6);
            const std::string refresh_name = state.setting("refresh_key", "F7");
            m_refresh_key.store(uuepbs::bridge::virtual_key_from_name(refresh_name)); // "" or unknown = off
            m_compare_key.store(uuepbs::bridge::virtual_key_from_name(state.setting("compare_key"))); // hold to see the original; "" = off
            // Preset cycling keys: "" or unknown = off; a key already used for the window, Refresh or Compare is ignored.
            auto preset_key = [&](const char* setting) {
                const int k = uuepbs::bridge::virtual_key_from_name(state.setting(setting));
                return (k && k != m_hotkey.load() && k != m_refresh_key.load() && k != m_compare_key.load()) ? k : 0;
            };
            m_next_preset_key.store(preset_key("next_preset_key"));
            m_prev_preset_key.store(preset_key("prev_preset_key"));
            if (m_prev_preset_key.load() == m_next_preset_key.load())
            {
                m_prev_preset_key.store(0);
            }

            // Auto Ground (config.lua AutoGround / AutoGroundMode = "dll"); older scripts send nothing = off.
            {
                uuepbs::GroundOptions g;
                g.enabled = state.setting("ground", "0") == "1";
                g.leg_ik = state.setting("ground_ik", "1") == "1";
                g.extra = std::strtod(state.setting("ground_extra", "0").c_str(), nullptr);
                g.max = std::strtod(state.setting("ground_max", "40").c_str(), nullptr);
                uuepbs::Registry& reg = uuepbs::Registry::instance();
                const uuepbs::GroundOptions old = reg.ground();
                if (old.enabled != g.enabled || old.leg_ik != g.leg_ik || old.extra != g.extra || old.max != g.max)
                {
                    reg.set_ground(g);
                    g_log.line(std::string("auto ground: ") + (g.enabled ? "on" : "off") + (g.enabled ? std::string(", leg IK ") + (g.leg_ik ? "on" : "off") +
                                                                                                   ", extra " + std::to_string(g.extra) + " cm, max " +
                                                                                                   std::to_string(g.max) + " cm"
                                                                                             : std::string()));
                }
            }

            // Hand Contact (config.lua HandContact*); older scripts send nothing = off.
            {
                uuepbs::HandOptions h;
                h.enabled = state.setting("hands", "0") == "1";
                h.full_within = std::strtod(state.setting("hands_near", "0.25").c_str(), nullptr);
                h.fade_out = std::strtod(state.setting("hands_far", "0.45").c_str(), nullptr);
                h.strength = std::strtod(state.setting("hands_strength", "1").c_str(), nullptr);
                h.shoulder_turn = std::strtod(state.setting("hands_shoulder", "30").c_str(), nullptr);
                h.stretch = std::strtod(state.setting("hands_stretch", "1.2").c_str(), nullptr);
                h.fingers = state.setting("hands_fingers", "1") != "0";
                h.feet = state.setting("hands_feet", "1") != "0";
                h = uuepbs::hand_settings::clamp(h);
                std::vector<std::string> anims;
                const std::string list = state.setting("hands_anims");
                for (size_t at = 0; at <= list.size();)
                {
                    size_t comma = list.find(',', at);
                    if (comma == std::string::npos)
                    {
                        comma = list.size();
                    }
                    std::string part = list.substr(at, comma - at);
                    while (!part.empty() && part.front() == ' ')
                    {
                        part.erase(part.begin());
                    }
                    while (!part.empty() && part.back() == ' ')
                    {
                        part.pop_back();
                    }
                    if (!part.empty())
                    {
                        anims.push_back(part);
                    }
                    at = comma + 1;
                }
                std::lock_guard hand_guard(m_hand_lock);
                m_hand_config = h;
                m_hand_anims = anims;
                m_hand_list = list;
                m_hand_known = state.setup.count("hands") > 0;
                apply_hands_locked();
            }

            const std::string folder = state.setting("presets");
            if (!m_shelf_ready || folder != m_shelf_source)
            {
                fs::path dir = folder.empty() ? m_folder.parent_path().parent_path().parent_path().parent_path() / L"UUEPBS Presets" : uuepbs::path_from_utf8(folder);
                dir = dir.lexically_normal();
                migrate_presets(dir);
                m_shelf.set_folder(dir);
                m_characters.set_folder(dir / L"_characters"); // remembered NPC sliders, one file per identity
                m_costumes.set_presets_folder(dir);              // per-costume presets (_library\costumes.json)
                uuepbs::overlay::set_export_folder(uuepbs::path_to_utf8(dir)); // mesh overlay selections (_mesh_selections)
                uuepbs::CharacterNames::instance().set_file(dir / L"_characters" / uuepbs::CharacterNames::kFileName); // names given in the window
                uuepbs::ui::portraits().set_folder(dir / L"_portraits"); // character portraits (yours, or taken by the script)
                m_characters.set_log([](const std::string& t) { g_log.line(t); });
                m_shelf_source = folder;
                g_log.line("presets folder: " + uuepbs::path_to_utf8(m_shelf.folder()));
                {
                    // Hand Contact chosen in the window wins over config.lua while its file exists
                    std::lock_guard hand_guard(m_hand_lock);
                    m_hand_file = dir / uuepbs::hand_settings::kFileName;
                    m_hand_ui.reset();
                    std::ifstream in(m_hand_file, std::ios::binary);
                    if (in)
                    {
                        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                        uuepbs::HandOptions o = m_hand_config;
                        if (uuepbs::hand_settings::read(text, o))
                        {
                            m_hand_ui = o;
                            g_log.line("hand contact: using the window's settings (" + uuepbs::path_to_utf8(m_hand_file) + ")");
                        }
                    }
                    apply_hands_locked();
                }
            }

            if (!m_shelf_ready)
            {
                m_shelf_ready = true;
                const std::string startup = state.setting("startup");
                uuepbs::EditBook book;
                uuepbs::MorphBook morphs;
                std::string message;
                // Both go to the player (default character); NPC sliders last for one game session.
                uuepbs::Registry& r = uuepbs::Registry::instance();
                if (!startup.empty() && m_shelf.load(startup, book, message, &morphs))
                {
                    r.replace_edits_of(uuepbs::kPlayerActor, std::move(book));
                    r.replace_morphs_of(uuepbs::kPlayerActor, std::move(morphs));
                    g_log.line("startup preset: " + message);
                }
                else if (state.setting("restore", "1") == "1" && m_shelf.exists(uuepbs::PresetShelf::kSessionName) &&
                         m_shelf.load(uuepbs::PresetShelf::kSessionName, book, message, &morphs))
                {
                    r.replace_edits_of(uuepbs::kPlayerActor, std::move(book));
                    r.replace_morphs_of(uuepbs::kPlayerActor, std::move(morphs));
                    g_log.line("restored last session: " + message);
                }
            }

            if (!m_window_started)
            {
                uuepbs::ui::Options options;
                options.topmost = state.setting("topmost", "1") == "1";
                options.session_autosave = true;
                const double scale = std::strtod(state.setting("scale", "1").c_str(), nullptr);
                options.extra_scale = static_cast<float>(scale > 0.5 && scale < 3.0 ? scale : 1.0);
                const double font = std::strtod(state.setting("font", "19").c_str(), nullptr);
                options.font_size = static_cast<float>(font >= 12 && font <= 40 ? font : 19.0);
                options.version = kVersion;
                options.targets = this;
                options.costumes = &m_costumes;
                // Mesh overlay prototype (Morphs tab): MeshOverlay in config.lua, off by default.
                m_mesh_overlay = state.setting("mesh_overlay", "0") == "1";
                if (m_mesh_overlay)
                {
                    uuepbs::overlay::start([](const std::string& t) { g_log.line(t); });
                    uuepbs::overlay::set_morph_store(morph_store());
                    options.mesh_overlay = &uuepbs::overlay::control();
                    g_log.line("mesh overlay prototype: on (Morphs tab); GPU API loaded: " + uuepbs::gpu::loaded_apis());
                }
                const std::string renderer = uuepbs::fold_case(state.setting("renderer", "cpu"));
                options.cpu_renderer = renderer != "gpu" && renderer != "d3d11" && renderer != "directx";
                const long fps = std::strtol(state.setting("fps", "30").c_str(), nullptr, 10);
                options.fps = static_cast<int>(fps >= 15 && fps <= 60 ? fps : 30);
                const std::string skins = state.setting("skins");
                options.skins_folder = skins.empty() ? m_folder.parent_path().parent_path().parent_path().parent_path() / L"UUEPBS Skins"
                                                     : uuepbs::path_from_utf8(skins);
                options.skins_folder = options.skins_folder.lexically_normal();
                options.skin = state.setting("skin");
                g_log.line("skins folder: " + uuepbs::path_to_utf8(options.skins_folder));
                g_log.line(std::string("window renderer: ") + (options.cpu_renderer ? "CPU" : "GPU (Direct3D 11)"));
                m_window_started = uuepbs::ui::start(&m_shelf, options);
            }
        }

        // Before 2.1 the mod was XTG Body Slider and kept presets in "<Win64>\RBS Presets". The
        // first time the new default folder is used, those presets are copied into it (the old
        // folder is left as it is).
        static void migrate_presets(const fs::path& dir)
        {
            std::error_code ec;
            if (dir.filename() != L"UUEPBS Presets" || fs::exists(dir, ec))
            {
                return;
            }
            const fs::path old = dir.parent_path() / L"RBS Presets";
            if (!fs::is_directory(old, ec))
            {
                return;
            }
            fs::create_directories(dir, ec);
            if (ec)
            {
                g_log.line("could not create " + uuepbs::path_to_utf8(dir) + ": " + ec.message());
                return;
            }
            int copied = 0;
            for (const auto& entry : fs::directory_iterator(old, ec))
            {
                const std::wstring ext = entry.path().extension().wstring();
                if (entry.is_regular_file(ec) && (_wcsicmp(ext.c_str(), L".json") == 0 || _wcsicmp(ext.c_str(), L".rbs") == 0))
                {
                    if (fs::copy_file(entry.path(), dir / entry.path().filename(), fs::copy_options::skip_existing, ec))
                    {
                        ++copied;
                    }
                }
            }
            g_log.line("copied " + std::to_string(copied) + " preset(s) from " + uuepbs::path_to_utf8(old));
        }

        static std::string rig_key(const uuepbs::bridge::RigInfo& r)
        {
            std::string key = r.label + '|' + r.owner + '|' + r.actor + '|' + (r.primary ? "1" : "0") + '|' + std::to_string(r.names.size());
            for (const auto& n : r.names)
            {
                key += '|' + n;
            }
            for (const auto p : r.parents)
            {
                key += ',' + std::to_string(p);
            }
            return key;
        }

        void sync_rigs(const uuepbs::bridge::LuaState& state)
        {
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            std::set<uintptr_t> wanted;
            for (const auto& r : state.rigs)
            {
                wanted.insert(r.address);
            }
            // Meshes no longer listed go first: since 2.6 Lua sends one character's change at a time
            // (an NPC leaving range while another arrives), and near the 64-mesh limit the newcomer
            // must not be refused for room the leaver still holds. The order of rig lines doesn't matter:
            // everything here is keyed by component address.
            for (auto it = m_rig_keys.begin(); it != m_rig_keys.end();)
            {
                if (!wanted.count(it->first))
                {
                    reg.untrack(it->first);
                    it = m_rig_keys.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            std::string skipped; // one line per change, not one per mesh per bridge update
            for (const auto& r : state.rigs)
            {
                const std::string key = rig_key(r);
                const auto it = m_rig_keys.find(r.address);
                if (it != m_rig_keys.end() && it->second == key && reg.is_tracked(r.address))
                {
                    continue;
                }
                std::string message;
                if (reg.track(r.address, r.label, r.owner, r.names, r.parents, r.primary, message, r.actor))
                {
                    m_rig_keys[r.address] = key;
                    if (!r.reference.empty())
                    {
                        reg.set_reference_pose(r.address, r.reference);
                    }
                    g_log.line(r.owner + ": " + message);
                }
                else
                {
                    m_rig_keys.erase(r.address);
                    skipped += (skipped.empty() ? "" : ", ") + r.owner + " / " + r.label + " (" + message + ")";
                }
            }
            if (skipped != m_last_skipped)
            {
                m_last_skipped = skipped;
                if (!skipped.empty())
                {
                    g_log.line("not tracked: " + skipped);
                }
            }
        }

        // Morph names of every tracked mesh (primary first), shown in the Detailed Panel.
        void sync_morph_names(const uuepbs::bridge::LuaState& state)
        {
            std::vector<std::string> names;
            std::set<std::string> seen;
            auto add_rig = [&](const uuepbs::bridge::RigInfo& r) {
                for (const std::string& m : r.morphs)
                {
                    if (seen.insert(uuepbs::fold_case(m)).second)
                    {
                        names.push_back(m);
                    }
                }
            };
            // Only the active character's meshes: the window edits that character.
            const std::string& active = state.target.key;
            for (const auto& r : state.rigs)
            {
                if (r.primary && r.actor == active)
                {
                    add_rig(r);
                }
            }
            for (const auto& r : state.rigs)
            {
                if (!r.primary && r.actor == active)
                {
                    add_rig(r);
                }
            }
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            if (names.size() != reg.morph_names().size())
            {
                g_log.line(std::to_string(names.size()) + " morph target(s) on the tracked meshes");
            }
            reg.set_morph_names(std::move(names));
            std::set<std::string> animated;
            for (const std::string& m : state.animated_morphs)
            {
                animated.insert(uuepbs::fold_case(m));
            }
            if (animated.size() != reg.animated_morphs().size())
            {
                std::string list;
                for (const std::string& m : state.animated_morphs)
                {
                    list += (list.empty() ? "" : ", ") + m;
                }
                if (!list.empty())
                {
                    g_log.line("morphs the game keeps setting itself (edits may not stick): " + list);
                }
            }
            reg.set_animated_morphs(std::move(animated));
            uuepbs::looks::Report::instance().set(state.looks);
            reg.set_playing(state.playing);
        }

        Clock::time_point last_publish()
        {
            std::lock_guard guard(m_lock);
            return m_last_publish;
        }

        // True when the morph weights Lua should see changed since the last publish.
        bool morphs_changed()
        {
            const uint64_t rev = uuepbs::Registry::instance().morph_revision();
            std::lock_guard guard(m_lock);
            return rev != m_out.morph_revision;
        }

        void keep_hook_going()
        {
            {
                std::lock_guard guard(m_lock);
                if (m_retry_hook)
                {
                    m_retry_hook = false;
                    for (auto& [address, attempt] : m_hook_attempts)
                    {
                        if (!attempt.done)
                        {
                            attempt = {}; // retry now instead of waiting out the back-off
                        }
                    }
                }
            }
            std::vector<std::pair<uintptr_t, int32_t>> rigs;
            {
                std::lock_guard guard(m_lock);
                for (const auto& r : m_state.rigs)
                {
                    if (m_rig_keys.count(r.address))
                    {
                        // Primary first: it decides the slot and layout.
                        if (r.primary)
                        {
                            rigs.insert(rigs.begin(), {r.address, static_cast<int32_t>(r.names.size())});
                        }
                        else
                        {
                            rigs.push_back({r.address, static_cast<int32_t>(r.names.size())});
                        }
                    }
                }
            }
            const auto now = Clock::now();
            for (const auto& [address, bones] : rigs)
            {
                Attempt& a = m_hook_attempts[address];
                if (a.done || now < a.next)
                {
                    continue;
                }
                const uuepbs::hook::Report r = uuepbs::hook::install_for(reinterpret_cast<void*>(address), bones);
                // Each new mesh gets its own attempt, but the outcome is usually the same line ("pose hook live on
                // vtable … slot 378 …"): log it only when it differs from the last one logged for any mesh.
                if (r.message != a.last_message)
                {
                    a.last_message = r.message;
                    if (r.message != m_last_hook_line)
                    {
                        m_last_hook_line = r.message;
                        g_log.line(r.message);
                    }
                }
                switch (r.outcome)
                {
                case uuepbs::hook::Outcome::Installed:
                    a.done = true;
                    set_hook("live", r.message);
                    if (!m_auto_refreshed)
                    {
                        m_auto_refreshed = true;
                        m_auto_refresh_at = now + std::chrono::seconds(3);
                    }
                    if (!m_diag_logged)
                    {
                        // Always record what the hook finder saw, so one log is enough to check a new game.
                        m_diag_logged = true;
                        m_report_at = now + std::chrono::seconds(15);
                        g_log.line("hook finder details:\n" + uuepbs::hook::diagnose(reinterpret_cast<void*>(address), bones));
                    }
                    break;
                case uuepbs::hook::Outcome::NotReadyYet:
                    // Quick retries at first, then slower while a menu or loading screen lasts.
                    ++a.waits;
                    a.next = now + (a.waits < 8 ? std::chrono::milliseconds(250) : a.waits < 40 ? std::chrono::milliseconds(1000)
                                                                                                : std::chrono::milliseconds(2000));
                    if (a.waits == 60 && !m_refusal_logged)
                    {
                        m_refusal_logged = true;
                        g_log.line("still waiting for the pose after a minute; diagnostics follow\n" +
                                   uuepbs::hook::diagnose(reinterpret_cast<void*>(address), bones));
                    }
                    if (!uuepbs::hook::active())
                    {
                        set_hook("waiting", r.message);
                    }
                    break;
                case uuepbs::hook::Outcome::Unsupported:
                    a.next = now + std::chrono::seconds(std::min(30, 5 * (a.failures + 1)));
                    if (++a.failures == 3 && !m_refusal_logged)
                    {
                        m_refusal_logged = true; // once per session, not once per mesh
                        g_log.line("hook refused three times; diagnostics follow\n" + uuepbs::hook::diagnose(reinterpret_cast<void*>(address), bones));
                    }
                    if (!uuepbs::hook::active())
                    {
                        set_hook("failed", r.message);
                    }
                    break;
                }
            }
            if (uuepbs::hook::active())
            {
                set_hook("live", uuepbs::hook::describe());
            }
        }

        void set_hook(const std::string& state, const std::string& text)
        {
            std::lock_guard guard(m_lock);
            if (m_out.hook_state != state || m_out.hook_text != text)
            {
                m_out.hook_state = state;
                m_out.hook_text = text;
                m_out_dirty = true;
            }
        }

        void publish()
        {
            std::string text;
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            uint64_t morph_rev = 0;
            const auto morphs = reg.all_morphs(&morph_rev);
            const bool send_morphs = reg.applying(); // not while off or showing the original (Lua puts the game's values back)
            std::vector<std::pair<std::string, std::string>> keeps;
            for (const auto& a : reg.edited_actors())
            {
                keeps.emplace_back(a.key, a.label);
            }
            std::vector<std::string> scaled = reg.scaling_actors();
            // Character Scale > Camera: none while off or comparing (Lua puts the game's camera back).
            auto cameras = send_morphs ? reg.camera_wishes() : decltype(reg.camera_wishes()){};
            // Height for the collision capsule: none while off or comparing (Lua puts the game's capsule back).
            auto heights = send_morphs ? reg.height_wishes() : decltype(reg.height_wishes()){};
            {
                std::lock_guard guard(m_lock);
                if (morph_rev != m_out.morph_revision)
                {
                    m_out.morph_revision = morph_rev;
                    m_out.morphs.clear();
                    if (send_morphs)
                    {
                        for (const auto& [actor, book] : morphs)
                        {
                            for (const auto& [key, m] : book)
                            {
                                m_out.morphs.push_back({m.name, m.weight, actor});
                            }
                        }
                    }
                    m_out_dirty = true;
                }
                if (keeps != m_out.keeps)
                {
                    m_out.keeps = std::move(keeps);
                    m_out_dirty = true;
                }
                if (scaled != m_out.scaled)
                {
                    m_out.scaled = std::move(scaled);
                    m_out_dirty = true;
                }
                if (cameras != m_out.cameras)
                {
                    m_out.cameras = std::move(cameras);
                    m_out_dirty = true;
                }
                if (heights != m_out.heights)
                {
                    m_out.heights = std::move(heights);
                    m_out_dirty = true;
                }
                const uintptr_t mview = m_mesh_overlay ? uuepbs::overlay::wanted_component() : 0;
                if (mview != m_out.mview)
                {
                    m_out.mview = mview; // the mesh overlay wants Lua to report this component and the camera
                    m_out_dirty = true;
                }
                if (!m_out_dirty && Clock::now() - m_last_publish < std::chrono::seconds(5))
                {
                    return;
                }
                text = uuepbs::bridge::format_dll_state(m_out);
                m_out_dirty = false;
                m_last_publish = Clock::now();
            }
            if (!write_atomically(m_out_file, text))
            {
                std::lock_guard guard(m_lock);
                m_out_dirty = true; // Lua had it open; try again next poll
            }
        }

        // ---------------------------------------------------------------- commands
        std::string status_text()
        {
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            std::string s = std::string("UUEPBS ") + kVersion + " by XTGMods\n";
            s += uuepbs::hook::describe() + "\n";
            s += std::string("sliders ") + (reg.enabled() ? "enabled" : "disabled") + ", " + std::to_string(reg.edits().size()) + " edited bone(s), " +
                 std::to_string(reg.morphs().size()) + " of " + std::to_string(reg.morph_names().size()) + " morph(s) set\n";
            s += "mirroring: " + reg.mirror_source() + "\n";
            {
                const uuepbs::GroundOptions g = reg.ground();
                char line[160];
                std::snprintf(line, sizeof line, "auto ground: %s%s, player lift %.1f cm\n", g.enabled ? "on" : "off (Lua or none)",
                              g.enabled ? (g.leg_ik ? " with leg IK" : " without leg IK") : "", reg.ground_lift_of(uuepbs::kPlayerActor));
                s += line;
                if (g.enabled)
                {
                    s += reg.ground_report();
                }
            }
            {
                const uuepbs::HandOptions h = reg.hands();
                s += std::string("hand contact: ") + (h.enabled ? "on" : "off") + "\n";
                if (h.enabled)
                {
                    s += reg.hands_report();
                }
            }
            for (const auto& a : reg.edited_actors())
            {
                s += std::string("  ") + (a.active ? "* " : "  ") + a.label + ": " + std::to_string(a.bones) + " bone(s), " + std::to_string(a.morphs) +
                     " morph(s)" + (a.identity.empty() ? "" : ", remembered as " + a.identity) + "\n";
            }
            const auto remembered = reg.remembered();
            if (!remembered.empty())
            {
                s += "remembered characters:";
                for (const std::string& id : remembered)
                {
                    s += " " + id;
                }
                s += "\n";
            }
            s += "presets: " + uuepbs::path_to_utf8(m_shelf.folder()) + "\n";
            for (const auto& r : reg.rigs())
            {
                s += "  " + r.owner + " / " + r.label + ": " + std::to_string(r.bones) + " bones, " + std::to_string(r.frames) + " poses" +
                     (r.legs > 0 ? ", " + std::to_string(r.legs) + " leg(s)" : "") +
                     (r.follows ? " (follows the main mesh)" : "") + (r.stale ? " (stale)" : "") + "\n";
            }
            s += "log: " + uuepbs::path_to_utf8(g_log.file());
            return s;
        }

        std::string run_command(const uuepbs::bridge::Command& c)
        {
            uuepbs::Registry& reg = uuepbs::Registry::instance();
            const std::string& v = c.verb;
            if (v == "ui" || v == "toggle" || v.empty())
            {
                uuepbs::ui::toggle();
                return "window toggled";
            }
            if (v == "show" || v == "hide")
            {
                uuepbs::ui::set_visible(v == "show");
                return "window " + v;
            }
            if (v == "status")
            {
                return status_text();
            }
            if (v == "hands")
            {
                const uuepbs::HandOptions h = uuepbs::Registry::instance().hands();
                std::string s = std::string("hand contact: ") + (h.enabled ? "on" : "off (HandContact in config.lua)") + "\n";
                s += uuepbs::Registry::instance().hands_report();
                g_log.line(s);
                return s;
            }
            if (v == "list")
            {
                std::string joined;
                for (const std::string& name : m_shelf.list())
                {
                    joined += (joined.empty() ? "" : "\n") + name;
                }
                return joined.empty() ? "no presets saved yet" : joined;
            }
            if (v == "next" || v == "prev")
            {
                return cycle_preset(v == "next" ? +1 : -1);
            }
            if (v == "load" || v == "save")
            {
                std::string message;
                if (v == "load")
                {
                    uuepbs::EditBook book;
                    uuepbs::MorphBook morphs;
                    if (m_shelf.load(c.argument, book, message, &morphs))
                    {
                        uuepbs::looks::keep_when_absent(morphs, reg.morphs());
                        reg.replace_edits(std::move(book));
                        reg.replace_morphs(std::move(morphs));
                    }
                }
                else
                {
                    const uuepbs::MorphBook morphs = reg.morphs();
                    m_shelf.save(c.argument, reg.edits(), message, &morphs); // the character picked in the window
                }
                uuepbs::ui::post_message(message);
                return message;
            }
            if (v == "costume")
            {
                return costume_command(c.argument);
            }
            if (v == "on" || v == "off")
            {
                reg.set_enabled(v == "on");
                return "sliders " + v;
            }
            if (v == "compare")
            {
                // ubs compare [on|off]: on = show the original body, off = back to the edits, nothing = switch.
                const std::string a = fold_arg(c.argument);
                reg.set_compare(a == "on" ? true : a == "off" ? false : !reg.compare().latched());
                const std::string text = reg.comparing() ? "Showing the original body (before) - edits kept" : "Showing your edits (after)";
                uuepbs::ui::post_message(text);
                return text;
            }
            if (v == "reset")
            {
                if (fold_arg(c.argument) == "all")
                {
                    for (const auto& a : reg.edited_actors())
                    {
                        reg.forget_actor(a.key, true); // remembered NPCs are forgotten too
                    }
                    uuepbs::ui::post_message("All sliders reset on every character");
                    return "all sliders reset on every character";
                }
                reg.clear_edits();
                reg.clear_morphs();
                uuepbs::ui::post_message("All sliders reset");
                return "all sliders of the selected character reset (ubs reset all: every character)";
            }
            if (v == "mesh")
            {
                if (!m_mesh_overlay)
                {
                    return "the mesh overlay prototype is off (MeshOverlay = true in config.lua, then restart the game)";
                }
                return uuepbs::overlay::command(c.argument);
            }
            if (v == "diag")
            {
                return "diagnostics written to " + write_diagnostics();
            }
            if (v == "skin")
            {
                // "ubs skin" lists the skins, "ubs skin <name>" switches (the window thread loads it).
                if (c.argument.empty())
                {
                    const auto names = uuepbs::ui::list_skins();
                    std::string text = "skins (current: " + uuepbs::ui::current_skin() + "):";
                    for (const std::string& n : names)
                    {
                        text += "\n  " + n;
                    }
                    return text;
                }
                uuepbs::ui::request_skin(c.argument);
                return "switching the window skin to '" + c.argument + "' (see the window for the result)";
            }
            if (v == "morph")
            {
                // "ubs morph <name> <weight>" sets one, "ubs morph <name>" gives it back to the game.
                std::string name = c.argument;
                double weight = 0.0;
                bool has_weight = false;
                const size_t space = name.find_last_of(' ');
                if (space != std::string::npos)
                {
                    char* end = nullptr;
                    const std::string tail = name.substr(space + 1);
                    const double w = std::strtod(tail.c_str(), &end);
                    if (end && *end == '\0' && !tail.empty())
                    {
                        weight = w;
                        has_weight = true;
                        name.resize(space);
                    }
                }
                if (name.empty())
                {
                    return "usage: ubs morph <name> [weight]";
                }
                if (has_weight)
                {
                    reg.set_morph(name, weight);
                    return "morph " + name + " set to " + std::to_string(uuepbs::clamp_morph(weight));
                }
                reg.clear_morph(name);
                return "morph " + name + " back to the game's value";
            }
            return "unknown command '" + v + "'";
        }

        static std::string fold_arg(const std::string& text)
        {
            std::string out = uuepbs::fold_case(text);
            while (!out.empty() && out.back() == ' ')
            {
                out.pop_back();
            }
            return out;
        }

        struct Attempt
        {
            bool done{};
            int failures{};
            int waits{};
            Clock::time_point next{};
            std::string last_message;
        };

        std::atomic<bool> m_quit{false};
        std::atomic<int> m_hotkey{VK_F6};
        std::atomic<int> m_refresh_key{VK_F7};
        std::atomic<int> m_compare_key{0}; // CompareKey: hold to show the original body (0 = off)
        bool m_key_down{};
        bool m_refresh_down{};
        std::atomic<int> m_next_preset_key{0};
        std::atomic<int> m_prev_preset_key{0};
        bool m_next_preset_down{};
        bool m_prev_preset_down{};
        uuepbs::PresetCycle m_cycle; // per character: the preset the hotkeys last loaded
        bool m_retry_hook{};
        bool m_window_started{};
        bool m_mesh_overlay{}; // MeshOverlay in config.lua (prototype); decided when the window starts

        fs::path m_folder, m_in, m_out_file;
        uint64_t m_in_stamp{}, m_in_size{};
        bool m_in_retry{};

        std::mutex m_lock; // guards m_state, m_out
        std::mutex m_portrait_lock;
        uuepbs::PortraitRequests m_portrait_requests; // portraits the window asked the script to take
        uuepbs::ThumbnailRequests m_thumbnail_requests; // preset thumbnails (same lock)
        uuepbs::bridge::LuaState m_state;
        uuepbs::bridge::DllState m_out;
        std::mutex m_hand_lock; // Hand Contact settings below
        bool m_hand_known{false};               // the script sent its HandContact settings
        uuepbs::HandOptions m_hand_config{};    // config.lua
        std::optional<uuepbs::HandOptions> m_hand_ui; // set in the window (_hand_contact.txt)
        std::vector<std::string> m_hand_anims;  // config.lua HandContactAnims, split
        std::string m_hand_list;
        fs::path m_hand_file;
        int m_collision_wish{-1}; // collision switch clicked in the window and not yet confirmed by the script (m_lock)
        std::string m_physics_wish; // Jiggle physics choice not yet confirmed by the script (m_lock)
        int m_ground_wish{-1}; // Auto Ground switch clicked in the window and not yet confirmed by the script (m_lock)
        bool m_out_dirty{true};
        Clock::time_point m_last_publish{};
        Clock::time_point m_last_read{};

        std::map<uintptr_t, std::string> m_rig_keys;
        std::string m_last_skipped;
        std::string m_last_hook_line; // last hook install message logged (same line for every mesh is logged once)
        std::map<uintptr_t, Attempt> m_hook_attempts;

        uuepbs::PresetShelf m_shelf;
        uuepbs::CharacterMemory m_characters; // <presets>\_characters
        // Real-time 3D Model Sculptor: finished morphs are files under <presets>\_library\morphs\<costume key>\ and
        // entries of the costume in costumes.json (core/costume_presets.hpp, core/morph_file.hpp).
        uuepbs::overlay::MorphStore morph_store()
        {
            namespace fs = std::filesystem;
            uuepbs::overlay::MorphStore store;
            const auto costume = [this](std::string& why) -> std::optional<uuepbs::CostumePresets::Costume> {
                if (!m_costumes.ready())
                {
                    why = "No presets folder yet: morphs are kept with the costume (per-costume presets)";
                    return std::nullopt;
                }
                const auto cur = m_costumes.current();
                if (!cur)
                {
                    why = "No costume seen yet (CostumePresets in config.lua; the player's meshes tell it): morphs are kept per costume";
                }
                return cur;
            };
            const auto presets = [this] { return m_costumes.file().parent_path().parent_path(); }; // <presets>\_library\costumes.json
            store.save = [this, costume, presets](const std::string& name, const std::string& component, const uuepbs::morph::File& f,
                                                  std::string& written) -> std::string {
                std::string why;
                const auto cur = costume(why);
                if (!cur)
                {
                    return why;
                }
                if (name.empty())
                {
                    return "Give the morph a name first";
                }
                // one file per name; two names that make the same file name get a number
                std::string stem = uuepbs::morph::file_stem(name);
                const std::vector<uuepbs::CostumePresets::Morph> have = m_costumes.morphs_of(cur->key);
                for (int n = 2; n < 100; ++n)
                {
                    const std::string rel = "_library/morphs/" + cur->key + "/" + stem + ".ubsmorph";
                    const bool taken = std::any_of(have.begin(), have.end(), [&](const uuepbs::CostumePresets::Morph& m) {
                        return m.file == rel && uuepbs::fold_case(m.name) != uuepbs::fold_case(name);
                    });
                    if (!taken)
                    {
                        break;
                    }
                    stem = uuepbs::morph::file_stem(name) + " " + std::to_string(n);
                }
                const std::string rel = "_library/morphs/" + cur->key + "/" + stem + ".ubsmorph";
                const fs::path file = (presets() / uuepbs::path_from_utf8(rel)).make_preferred();
                if (!uuepbs::morph::save(file, f, &why))
                {
                    return "Could not write " + uuepbs::path_to_utf8(file) + ": " + why;
                }
                uuepbs::CostumePresets::Morph m;
                m.name = name;
                m.file = rel;
                m.mesh = f.mesh_path;
                m.component = component;
                m.lod = f.lod;
                m.vertices = f.vertex_count;
                m.positions_crc = f.positions_crc;
                m.deltas = static_cast<uint32_t>(f.deltas.size());
                if (!m_costumes.add_morph(*cur, m))
                {
                    return "Wrote the morph file but could not update " + uuepbs::path_to_utf8(m_costumes.file());
                }
                written = uuepbs::path_to_utf8(file);
                g_log.line("sculptor: morph '" + name + "' (" + std::to_string(f.deltas.size()) + " vertices) saved for " + cur->label + ": " + written);
                return {};
            };
            store.list = [this] {
                std::vector<uuepbs::overlay::MorphInfo> out;
                const auto cur = m_costumes.ready() ? m_costumes.current() : std::nullopt;
                if (cur)
                {
                    for (const uuepbs::CostumePresets::Morph& m : m_costumes.morphs_of(cur->key))
                    {
                        out.push_back({m.name, m.mesh, m.component, m.file, m.deltas, m.lod});
                    }
                }
                return out;
            };
            const auto find = [this, costume](const std::string& name, uuepbs::CostumePresets::Morph& out) -> std::string {
                std::string why;
                const auto cur = costume(why);
                if (!cur)
                {
                    return why;
                }
                for (const uuepbs::CostumePresets::Morph& m : m_costumes.morphs_of(cur->key))
                {
                    if (uuepbs::fold_case(m.name) == uuepbs::fold_case(name))
                    {
                        out = m;
                        return {};
                    }
                }
                return "No morph '" + name + "' for " + cur->label;
            };
            store.load = [find, presets](const std::string& name, uuepbs::morph::File& f) -> std::string {
                uuepbs::CostumePresets::Morph m;
                std::string why = find(name, m);
                if (!why.empty())
                {
                    return why;
                }
                const fs::path file = presets() / uuepbs::path_from_utf8(m.file);
                if (!uuepbs::morph::load(file, f, &why))
                {
                    return "Could not read " + uuepbs::path_to_utf8(file) + ": " + why;
                }
                return {};
            };
            store.remove = [this, find, presets](const std::string& name) -> std::string {
                uuepbs::CostumePresets::Morph m;
                const std::string why = find(name, m);
                if (!why.empty())
                {
                    return why;
                }
                const auto cur = m_costumes.current();
                if (!cur || !m_costumes.remove_morph(cur->key, m.name))
                {
                    return "Could not update " + uuepbs::path_to_utf8(m_costumes.file());
                }
                std::error_code ec;
                fs::remove(presets() / uuepbs::path_from_utf8(m.file), ec);
                g_log.line("sculptor: morph '" + m.name + "' deleted");
                return {};
            };
            return store;
        }

        uuepbs::CostumePresets m_costumes;    // <presets>\_library\costumes.json (window and bridge threads; locks itself)
        Clock::time_point m_char_list_check{};
        std::string m_shelf_source;
        std::string m_made_dir;
        bool m_diag_logged{};
        bool m_refusal_logged{};
        bool m_body_loaded{};
        int m_override_slot{-1};
        uint32_t m_override_buffers{}, m_override_read{};
        uint64_t m_dict_stamp{}, m_profile_stamp{};
        fs::path m_profile_path;
        Clock::time_point m_body_check{};
        Clock::time_point m_report_at{};
        Clock::time_point m_auto_refresh_at{};
        bool m_auto_refreshed{};
        bool m_shelf_ready{};
    };

    Service* g_service = nullptr;

    DWORD WINAPI service_main(void*)
    {
        g_service->run();
        return 0;
    }
} // namespace

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        // Pin the DLL: Lua may FreeLibrary it when its state closes (mod reload), but the
        // service thread, the window and the vtable detour must stay mapped until the game exits.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&DllMain), &pinned);

        g_service = new Service(); // lives until the process exits
        HANDLE thread = CreateThread(nullptr, 0, &service_main, nullptr, 0, nullptr);
        if (thread)
        {
            CloseHandle(thread);
        }
    }
    return TRUE;
}
