// UUEPBS - contents of the slider window (pure Dear ImGui).
//
// Kept apart from the Win32/D3D11 host so the same drawing code can be run
// headless (tests, screenshots) and the host stays small.
//
// Tabs: Simplified Panel (curated body-part sliders, plus morph groups from the game
// profile), Looks (skin and hair), Detailed Panel (every bone, and every morph target), Presets, Status.
// Every widget is drawn through ui::skin(), so a window skin can restyle all of it.
#pragma once

#include "../core/body_groups.hpp"
#include "../core/changes.hpp"
#include "../core/costume_presets.hpp"
#include "../core/history.hpp"
#include "../core/mesh_view.hpp"
#include "../core/morphs.hpp"
#include "../core/preset_library.hpp"
#include "../core/presets.hpp"
#include "../core/proportions.hpp"
#include "../core/share_code.hpp"
#include "../core/registry.hpp"
#include "../core/symmetry.hpp"

#include <imgui.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace uuepbs::ui
{
    // What the view needs from whoever hosts it.
    class PanelHost
    {
      public:
        virtual ~PanelHost() = default;
        virtual bool hook_active() = 0;
        virtual std::string hook_text() = 0;
        virtual void open_folder(const std::filesystem::path& folder) = 0;
        virtual void set_topmost(bool on) = 0;
        virtual std::string renderer_text() { return {}; }
    };

    struct TargetChoice
    {
        std::string id;
        std::string label;
        std::string key{"player"}; // actor key: "player" for the default character, else its address
        std::string engine;        // engine object name, e.g. BP_Rokuv3_C_0 (empty from older scripts); label is the readable name
    };

    // Characters the user can switch the sliders to (fed by the Lua script).
    class TargetSource
    {
      public:
        virtual ~TargetSource() = default;
        virtual std::vector<TargetChoice> targets() = 0;
        virtual TargetChoice current_target() = 0;
        virtual void pick_target(const std::string& id) = 0; // "auto" = back to the default
        virtual void refresh_targets() = 0;                    // relist after searching the whole world (Refresh)
        virtual void relist_targets() { refresh_targets(); }   // re-sort what is already known (opening the list)
        virtual void request_rescan() = 0;
        virtual std::string link_text() = 0;   // state of the Lua link, for the Status tab
        virtual std::string hotkey_text() = 0; // e.g. "F6"
        virtual std::string write_diagnostics() { return {}; } // returns where it was written
        virtual std::string refresh_hotkey_text() { return {}; } // e.g. "F7", empty = no hotkey
        virtual std::string preset_hotkeys_text() { return {}; } // "previous preset PageUp, next preset PageDown", empty = none
        virtual std::string compare_hotkey_text() { return {}; } // CompareKey, e.g. "F8", empty = no hotkey
        // Auto Ground (config.lua AutoGround): 1 on, 0 off, -1 unknown (older script). The window's switch asks
        // the script, which applies it in either AutoGroundMode and remembers it in the presets folder.
        virtual int auto_ground() { return -1; }
        virtual void set_auto_ground(bool on) { (void)on; }
        // Hand Contact (Character Scale > Animation). False when the DLL has no settings yet. `custom` = set in the
        // window (remembered in the presets folder), else config.lua's values.
        virtual bool hand_contact(HandOptions& out, bool& custom)
        {
            (void)out;
            (void)custom;
            return false;
        }
        virtual void set_hand_contact(const HandOptions& o) { (void)o; }
        virtual void reset_hand_contact() {}
        // Live readout for the character picked in the window.
        virtual std::vector<std::string> hand_status() { return {}; }
        // "Collision follows Height" (config.lua CollisionFollow): 1 on, 0 off, -1 unknown (older script).
        // The script sizes each character's collision capsule with its Height and remembers the switch.
        virtual int collision_follow() { return -1; }
        virtual void set_collision_follow(bool on) { (void)on; }
        // Jiggle physics (config.lua PhysicsMode, uuepbs_physics.lua): "follow", "off", "keep", "" = an older
        // script without it. The window's choice asks the script, which applies and remembers it.
        virtual std::string physics_mode() { return {}; }
        virtual void set_physics_mode(const std::string& mode) { (void)mode; }
        virtual std::string physics_info() { return {}; } // what the script did, one line
        // Who an actor key is across reloads (character_memory.hpp), "" when unknown. Renames are
        // stored under it, so they survive reloads.
        virtual std::string identity_of(const std::string& key) { (void)key; return {}; }
        // Ask the script for a portrait of character `id` ("auto" or an address), saved as
        // "<presets>\_portraits\<stem>.auto.png". `retake` takes a new one even if it has one.
        virtual void request_portrait(const std::string& id, const std::string& stem, bool retake)
        {
            (void)id;
            (void)stem;
            (void)retake;
        }
        // Ask the script for a whole-body picture of character `id` for preset `preset`, saved as
        // "<presets>\_library\<preset>.auto.png" (preset thumbnails).
        virtual void request_thumbnail(const std::string& id, const std::string& preset)
        {
            (void)id;
            (void)preset;
        }
    };


    class PanelView
    {
      public:
        using Clock = std::chrono::steady_clock;

        void configure(const PresetShelf* shelf, PanelHost* host, TargetSource* targets, std::string version, bool topmost);
        // Per-costume presets (Presets tab > This costume); nullptr = the section is not shown.
        void set_costumes(CostumePresets* costumes) { m_costumes = costumes; }
        // Mesh overlay prototype (Morphs tab, morphs_view.cpp); nullptr = the tab is not shown.
        void set_mesh_overlay(overlay::Control* control) { m_mesh_overlay = control; }
        // Applies the active skin's colours and sizes (the built-in look without a skin).
        static void apply_theme(float dpi);

        enum class Tab
        {
            Simplified, // was "Body" before 2.2
            Detailed,   // was "Bones" before 2.2
            Presets,
            Status,
            Scale, // Character Scale (2.8), drawn after Body
            Looks, // skin and hair (looks_view.cpp), drawn after Character Scale
            Morphs, // mesh overlay prototype (morphs_view.cpp), drawn after Presets
        };
        enum class Detail
        {
            Bones,
            Morphs
        };

        void draw();
        void refresh_presets();
        void focus_tab(Tab tab) { m_focus_tab = static_cast<int>(tab); }
        void focus_detail(Detail d) { m_focus_detail = static_cast<int>(d); }
        void select_bone(const std::string& bone) { m_selected = bone; }
        void focus_category(const std::string& name) { m_category = name; }
        void focus_scale_section(const std::string& name) { m_scale_section = name; }
        // Opens (true) or closes (false) the "Choose character" grid on the next frame.
        void show_character_chooser(bool show) { (show ? m_choose_open : m_choose_close) = true; }
        void pick_preset(const std::string& name) { m_picked = name; } // shows its details in the Presets tab
        // Presets tab browser: search text and tag filter (headless previews / tests).
        void search_presets(const std::string& query, std::set<std::string> tags = {});
        void show_preset_list(bool list) { m_preset_list_view = list; }
        const PresetLibrary& preset_library() const { return m_library; }
        void set_message(const std::string& text);

      private:
        void sync();
        bool has_bone(const std::string& bone) const;
        bool has_morph(const std::string& morph) const;
        Spread spread_of(const std::string& bone, Spread fallback) const;
        BoneEdit scale_of(const std::string& bone, Spread fallback) const;
        void write(const std::string& bone, BoneEdit s);
        void write_group(const GroupBones& group, const double axis[3]);
        std::optional<double> morph_of(const std::string& morph) const;
        void write_morph(const std::string& morph, std::optional<double> weight);
        static void tooltip(const char* text);
        void draw_header();
        void draw_target_picker();
        void draw_simplified();
        // Character-creator layout of the Body tab (2.7): body-part categories on the left,
        // the picked category's sliders on the right, in a bordered group under a section bar.
        struct Category
        {
            std::string name;
            size_t parts{0};
            size_t changed{0};
        };
        std::vector<Category> categories() const;
        bool draw_category_rail(const std::vector<Category>& cats, float width); // true when a category was clicked
        // The left column of the Body and Character Scale tabs: a heading, one row per entry, a note.
        bool draw_rail(const char* id, const char* heading, const std::vector<Category>& cats, float width, std::string& picked_name,
                       const char* note);
        // Character Scale tab (height and proportions, see core/proportions.hpp).
        void draw_scale();
        void draw_animation_fixes(); // Character Scale > Animation (Hand Contact)
        void draw_scale_section(const Category& cat, const char* title); // one Character Scale section (the Body tab shows "Overall" as "Height")
        std::vector<Category> scale_categories() const;
        bool scale_available(const ScaleSlider& sl) const;
        void write_scale(const ScaleSlider& sl, double value);
        void draw_category(const Category& cat);
        void refresh_body_sliders();
        bool group_hidden(const GroupBones& gb) const;
        bool slider_hidden(const ScaleSlider& sl) const; // replaced by a named morph and not set
        // Body tab search (m_body_filter): a row matches by its shown name, a group also by its bones, a morph
        // group also by its morph target names. Everything matches an empty search.
        bool body_hit(const GroupBones& gb) const;
        bool body_hit(const ScaleSlider& sl) const;
        bool body_hit(const MorphGroupMorphs& mg) const;
        size_t body_hits(const Category& cat) const; // rows of the category the search leaves
        // One slider row:  label | hairline track | number box (click to type) | [XYZ] | Reset.
        struct RowResult
        {
            bool changed{false};
            bool axes{false};  // XYZ pressed
            bool reset{false}; // Reset pressed
        };
        struct RowSpec
        {
            const char* id{};
            std::string title;
            std::string tip;
            bool edited{false};
            float lo{0.0f}, hi{1.0f};
            bool log{false};
            float neutral{0.0f};          // where the centre tick goes
            const char* format{"%.2f"};   // number box
            bool unset{false};            // number box shows `unset_hint` instead of a value
            const char* unset_hint{"game"};
            bool has_axes{false};
            bool axes_open{false};
            bool reserve_axes{false}; // no XYZ button, but leave its space (tracks line up)
            bool can_reset{false};
            float label_w{0.0f};
        };
        static RowResult part_row(const RowSpec& spec, float& v);
        // Flat 2px track with a centre tick and a 6x16 thumb; a skin with slider images keeps its own slider.
        static bool hairline_slider(const char* id, float* v, float lo, float hi, bool log, float neutral);
        // Lighter full-width bar with a title (and optional right-aligned button). True when the button was pressed.
        static bool section_bar(const char* title, const char* button = nullptr, bool button_enabled = true, const char* icon_key = "reset");
        static bool compact_button(const char* label, const char* icon_key);
        static float compact_button_width(const char* label, const char* icon_key);
        // Title row, character banner (portrait/monogram, name, details, Change character / Rename).
        void draw_character_banner();
        void draw_compare_switch(); // Before | After (core/compare.hpp)
        static float compare_switch_width();
        // "Choose character" modal: a grid of square tiles.
        void draw_character_chooser();
        void draw_rename_popup();
        std::string identity_of(const std::string& key);
        ImTextureData* portrait_for(const std::string& key, const std::string& identity, const std::string& label, const std::string& engine);
        // Same lookup; when there is no image, asks the script to take one (once per character).
        ImTextureData* portrait_or_request(const std::string& id, const std::string& key, const std::string& identity, const std::string& label,
                                           const std::string& engine);
        static std::string portrait_stem(const std::string& key, const std::string& identity, const std::string& label, const std::string& engine);
        // Looks tab (looks_view.cpp): skin and hair recoloured through the outfit's own materials.
        void draw_looks();
        void draw_morphs(); // Real-time 3D Model Sculptor tab (morphs_view.cpp)
        void draw_sculpt(const overlay::Status& st, overlay::Settings& s, bool& changed);
        void draw_looks_rail(float width);
        void draw_looks_category(const char* category);
        void draw_detailed();
        void draw_detailed_bones();
        void draw_detailed_morphs();
        void load_preset(const std::string& name);
        void save_preset(const std::string& name);
        void draw_presets();
        // "Share codes" block of the Presets tab: copy a preset as a one-line code, paste one in.
        void draw_share_codes();
        float share_codes_height() const;
        // "This costume" block of the Presets tab: the player's costume, its preset, linking (costume_presets.hpp).
        void draw_costume();
        float costume_height() const;
        void load_on_player(const std::string& preset); // a costume's preset (the costume is the player's)
        void draw_status();
        void draw_skin_picker();
        void draw_edited_characters();
        bool is_edited(const std::string& key) const;

        // Quality-of-life pieces, each in its own function so the layout can move them around.
        EditSnapshot snapshot() const;
        void track_history();          // records undo steps and handles Ctrl+Z / Ctrl+Y (once per frame)
        void apply_snapshot(const EditSnapshot& s);
        void undo_edit();
        void redo_edit();
        void draw_undo_redo();         // Undo / Redo buttons
        float undo_redo_width() const; // width draw_undo_redo() takes
        void draw_changed_only_filter(); // "Changed only" checkbox of the Simplified Panel
        void refresh_preset_details();
        void draw_preset_details();    // what the picked preset changes, before loading it

        // Preset browser (Presets tab): thumbnails, search, tag filter, tags of the picked preset.
        void sync_library();
        void draw_preset_browser(float height);
        void draw_preset_tags(); // chips of the picked preset + "Add tag"
        bool tag_chip(const char* label, bool active, bool removable = false); // true when clicked
        void request_preset_thumbnail(const std::string& preset);
        // Symmetry tools (Body and Advanced tabs): Symmetry lock, Mirror L to R / R to L, Randomize.
        void draw_symmetry_tools(bool randomize);
        void apply_action(const EditSnapshot& next, const char* what); // one undo step
        void mirror_all(Side from);
        void randomize_body();
        void draw_random_limits(); // "Limits" popup

        const PresetShelf* m_shelf{};
        PanelHost* m_host{};
        TargetSource* m_targets{};
        std::vector<TargetChoice> m_target_list{};
        TargetChoice m_target{};
        Clock::time_point m_target_time{};
        // While the character list is open it takes the fresh nearest-first order that opening it asked for,
        // then stays put, so entries don't move under the mouse.
        bool m_target_combo_open{false};
        char m_rename_buf[96]{};
        bool m_rename_open{false};
        bool m_choose_open{false};
        bool m_choose_close{false};
        std::string m_rename_key{};      // CharacterNames key being renamed
        bool m_rename_stable{false};
        std::string m_rename_label{};    // the game's name, shown in the rename popup
        std::map<std::string, std::string> m_identity_cache{}; // actor key -> identity (refreshed with the list)
        Clock::time_point m_target_combo_since{};
        BodyMap m_body{};
        uint64_t m_body_revision{0};
        std::string m_body_status{};
        std::map<std::string, std::string> m_bone_group{}; // folded bone -> Simplified Panel group title
        // Body tab "universal morphs" (bone-built sliders, proportions.hpp) this mesh gets:
        // it has the bones and no real morph target does the same job.
        std::vector<const ScaleSlider*> m_body_sliders{};
        std::set<std::string> m_covered_sliders{}; // ids of bone-built sliders a named morph target replaces
        std::set<std::string> m_covered_groups{}; // Body tab group titles a named morph target replaces
        std::string m_mirror_text{};
        std::string m_version{};
        bool m_topmost{true};
        int m_focus_tab{-1};
        int m_focus_detail{-1};

        SkeletonView m_skeleton{};
        std::set<std::string> m_bone_keys{};
        uint64_t m_skeleton_revision{~0ull};
        EditBook m_book{};
        uint64_t m_book_revision{~0ull};
        std::vector<RigSummary> m_rigs{};
        std::vector<ActorSummary> m_edited{}; // characters with sliders (active first)
        std::vector<std::string> m_remembered{}; // NPC identities with saved sliders
        Clock::time_point m_rigs_time{};

        // morph targets
        std::vector<std::string> m_morph_names{}; // after the profile's ExcludeMorphs
        std::set<std::string> m_morph_keys{};
        uint64_t m_morph_names_revision{~0ull};
        MorphBook m_morphs{};
        uint64_t m_morph_revision{~0ull};
        MorphProfile m_morph_profile{};
        std::string m_morph_status{};
        uint64_t m_morph_profile_revision{0};
        std::vector<MorphGroupMorphs> m_morph_groups{};
        std::set<std::string> m_animated{};
        size_t m_morphs_hidden{0};
        size_t m_morphs_advanced_only{0}; // morph targets with no Body tab slider (correctives, clothing helpers)
        std::map<std::string, std::string> m_morph_place{}; // folded morph name -> "Chest > Breast enlarge"
        char m_morph_filter[64]{};
        bool m_morph_only_edited{false};

        std::map<std::string, bool> m_group_open{};
        std::string m_category{}; // Simplified Panel category shown on the right
        std::string m_scale_section{}; // Character Scale section shown on the right
        std::string m_look_category{"Skin"}; // Looks tab category shown on the right
        std::map<std::string, Spread> m_spread_hint{};
        char m_filter[64]{};
        bool m_only_edited{false};
        bool m_mirror{true}; // Symmetry lock: an Advanced bone/morph edit also writes its mirror image
        std::string m_selected{};

        std::vector<std::string> m_presets{};
        Clock::time_point m_presets_time{};
        char m_preset_name[96]{};
        std::string m_picked{};
        std::string m_pending{};

        // per-costume presets
        CostumePresets* m_costumes{};
        overlay::Control* m_mesh_overlay{};
        char m_mesh_bone_filter[64]{};
        float m_mesh_threshold{0.5f};
        bool m_sculptor_tab{}, m_sculptor_tab_was{}; // the Real-time 3D Model Sculptor tab is shown (this frame, last frame)
        char m_morph_name[64]{};
        std::string m_morph_delete; // a Delete pressed once, waiting for the second press
        double m_morph_delete_time{};
        uint64_t m_sculpt_said{};
        bool m_nav_paused{}; // keyboard navigation off while the sculpt has the keys
        std::vector<CostumePresets::Link> m_costume_links{};
        Clock::time_point m_costume_time{};

        // share codes
        std::optional<share::Decoded> m_import{}; // last code pasted, until applied/saved/cleared
        std::string m_import_error{};
        char m_import_name[96]{};
        // undo / redo of slider edits (per character)
        EditHistory m_history{};
        std::string m_history_actor{kPlayerActor};

        // Simplified Panel: show only the body parts / morph groups that are changed
        bool m_simplified_changed_only{false};
        char m_body_filter[64]{}; // Body tab search: every category's sliders whose name matches
        char m_char_filter[64]{}; // Choose character search

        // Presets tab: details of the picked preset
        std::string m_details_for{};
        bool m_details_ok{false};
        std::string m_details_error{};
        EditSummary m_details{};
        Clock::time_point m_details_time{};

        // Presets tab: browser
        PresetLibrary m_library{};
        std::filesystem::path m_library_for{};
        Clock::time_point m_library_time{};
        char m_preset_search[64]{};
        char m_new_tag[32]{};
        std::set<std::string> m_tag_filter{}; // folded tags that must all be on a preset
        bool m_preset_list_view{false};       // false = thumbnail grid
        bool m_scroll_to_picked{false};
        std::map<std::string, Clock::time_point> m_thumb_wait{}; // preset -> when its picture was asked for
        // Randomize
        RandomLimits m_random{};
        bool m_random_category_only{false};
        uint64_t m_random_count{0};

        std::vector<std::string> m_skins{};
        Clock::time_point m_skins_time{};

        std::mutex m_message_lock;
        std::string m_message{};
        Clock::time_point m_message_time{};
    };
} // namespace uuepbs::ui
