// UUEPBS - per-costume presets ("<presets>/_library/costumes.json", Presets tab > This costume)
//
// The script tells which costume the player wears (Scripts/uuepbs_costumes.lua) by two keys:
//   path        the costume meshes' asset paths
//   key         the path plus what the mesh assets say about themselves (material slots, bones, morphs,
//               size): the fingerprint. A replacer mod keeps the vanilla path but not the fingerprint.
// A preset is linked to a fingerprint key. When a costume is put on:
//   1. a link to its key loads that preset on the player (with "autoload" off it only says so: nothing loads,
//      the sliders stay, and Presets tab > This costume can load it by hand);
//   2. else a link to another key with the same path (a costume mod was updated, a replacer installed)
//      loads nothing: the window offers "Use its preset", which moves that link to the new key;
//   3. else, with Persistent sliders on, the sliders stay as they are (they persist through every costume);
//   4. else (the default) "others" says what happens: the sliders are reset, or one preset loads. Sliders that were
//      not saved as a preset are gone then: per costume, only presets are kept.
// The costume worn when the game was left is remembered ("last"): putting it on again first thing keeps
// the sliders the session started with (RestoreLastSession) instead of loading its preset over them.
//
//   {
//     "format": "UUEPBS costume presets",
//     "version": 1,
//     "costumes": {
//       "0e0e70436baf08f9": { "path": "286eabec376cbef6", "name": "Eve Suit 08", "meshes": "CH_P_EVE_08", "preset": "Curvy",
//         "morphs": [ { "name": "Jacket bulge", "file": "_library/morphs/0e0e70436baf08f9/Jacket bulge.ubsmorph",
//                       "mesh": "/Game/.../SK_Jacket.SK_Jacket", "component": "Jacket", "lod": 0, "vertices": 17460,
//                       "positions_crc": "1a2b3c4d", "deltas": 1011, "min": 0, "max": 1 } ] }
//     },                           "preset" may be "" when a costume only has morphs (Real-time 3D Model Sculptor,
//                                  morph_file.hpp: the .ubsmorph file holds the vertex data)
//     "autoload": true,            Auto-load linked presets (Presets tab): off = linked costumes load nothing
//     "persistent": false,         Persistent sliders (Presets tab): costumes without a preset keep the sliders
//     "others": "reset",           reset | preset (with persistent off)
//     "others_preset": "",         the preset "others": "preset" loads
//     "last": "0e0e70436baf08f9"
//   }
//
// It lives in the preset library's folder (preset_library.hpp), so PresetShelf::list() never mistakes it
// for a preset and presets themselves stay as they are. Every member function
// locks: the bridge thread puts costumes on, the window thread links them.
#pragma once

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <cstdint>
#include <string>
#include <vector>

namespace uuepbs
{
    class CostumePresets
    {
      public:
        static constexpr const char* kFolderName = "_library";
        static constexpr const char* kFileName = "costumes.json";

        struct Costume
        {
            std::string path;   // path key
            std::string key;    // fingerprint key
            std::string label;  // readable
            std::string meshes; // mesh asset names
        };
        struct Link
        {
            std::string key;
            std::string path;
            std::string label;
            std::string meshes;
            std::string preset;
        };
        // A finished sculpt of one of the costume's meshes (the vertex data is in `file`, a .ubsmorph).
        struct Morph
        {
            std::string name;
            std::string file;      // relative to the presets folder, '/' separated
            std::string mesh;      // mesh asset path
            std::string component; // the mesh as the window showed it
            int lod{0};
            uint32_t vertices{};
            uint32_t positions_crc{};
            uint32_t deltas{};
            double min{0.0}, max{1.0}; // slider range
        };
        struct MorphSet
        {
            std::string path, label, meshes; // of the costume (also kept when no preset is linked)
            std::vector<Morph> list;
        };
        enum class Others
        {
            Reset,
            Preset
        };
        // What putting a costume on asks for.
        struct Action
        {
            enum class Kind
            {
                None,  // nothing (the same costume, persistent sliders, auto-load off, the session's sliders kept)
                Load,  // load `preset` on the player
                Reset, // reset the player's sliders ("others": "reset")
                Ask    // only the path matches a link: offered in the window, nothing loaded
            } kind{Kind::None};
            std::string preset;
            std::string text; // for the log and the window's message line ("" = say nothing)
        };

        // `presets_folder` empty = not set up. Reads the file.
        void set_presets_folder(const std::filesystem::path& presets_folder);
        bool ready() const;
        const std::filesystem::path& file() const { return m_file; }

        // The script reported a costume. `has_sliders`: the player has sliders right now.
        Action wear(const Costume& c, bool has_sliders);
        std::optional<Costume> current() const;

        std::optional<Link> link_of(const std::string& key) const;
        // A link with the same path and another key (the costume changed since it was linked).
        std::optional<Link> similar_to(const Costume& c) const;
        // Links `preset` to costume `c` (replaces its link). False when it could not be written.
        bool link(const Costume& c, const std::string& preset);
        bool unlink(const std::string& key);
        // Moves the link similar_to(c) found to c's key. False when there is none.
        bool adopt(const Costume& c);
        std::vector<Link> links() const; // sorted by label
        Others others() const;
        std::string others_preset() const;
        bool set_others(Others mode, const std::string& preset = {});
        // Persistent sliders: costumes without a preset of their own keep the sliders instead of "others".
        bool persistent() const;
        bool set_persistent(bool on);
        // Auto-load linked presets (default on): off = a costume with a linked preset loads nothing.
        bool autoload() const;
        bool set_autoload(bool on);
        // Morphs: one per name (any case) and costume; saving one with the same name replaces it.
        bool add_morph(const Costume& c, const Morph& m);
        std::vector<Morph> morphs_of(const std::string& key) const;
        bool remove_morph(const std::string& key, const std::string& name);

        // A deleted preset: links to it (and "others") go. Returns how many links went.
        size_t forget_preset(const std::string& preset);

        // Re-reads the file when it changed on disk (edited by hand). Cheap when it did not.
        void reload_if_changed();

        struct Data
        {
            std::map<std::string, Link> links; // key -> link
            std::map<std::string, MorphSet> morphs; // key -> morphs (costumes with none are not listed)
            bool autoload{true};
            bool persistent{false};
            Others others{Others::Reset};
            std::string others_preset;
            std::string last;
        };
        static std::string serialize(const Data& data);
        // False on anything that is not a costume presets file.
        static bool parse(const std::string& text, Data& out);
        static const char* others_name(Others mode);

      private:
        bool write_locked(); // m_lock held
        void reload_locked();
        std::optional<Link> similar_locked(const Costume& c) const;

        mutable std::mutex m_lock;
        std::filesystem::path m_file;
        Data m_data;
        std::optional<Costume> m_current;
        std::filesystem::file_time_type m_stamp{};
    };
} // namespace uuepbs
