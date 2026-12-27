// UUEPBS - file bridge between the Lua script and the DLL
//
// The DLL is loaded by the Lua script with package.loadlib(path, "*"), which
// maps it into the game without calling into it. UE4SS does not export the Lua C
// API, so instead of Lua bindings the two halves talk through two small text
// files next to the DLL. Nothing here depends on a UE4SS version.
//
//   bridge_in.txt   written by Lua, read by the DLL
//     UBS1 <session> <seq>
//     setup <tab> key=value <tab> key=value ...
//     target <tab> <id> <tab> <label> <tab> <actor key> <tab> <identity> <tab> <engine name>
//     cand <tab> <id> <tab> <label> <tab> <actor key> <tab> <engine name>  (one per pickable character)
//     rig <tab> <address hex> <tab> <label> <tab> <primary 0/1> <tab> <owner> <tab> <actor key> <tab> <engine name> <tab> <owner engine name>
//     gone <tab> <actor key>                            (a kept character no longer exists)
//     npc <tab> <actor key> <tab> <identity> <tab> <label> <tab> <engine name>  (a remembered character is loaded)
//     party <tab> <actor key> <tab> <face mesh> <tab> <label> <tab> <engine name>
//     costume <tab> <path key> <tab> <fingerprint key> <tab> <label> <tab> <mesh names>
//                                                       (what the player wears, costume_presets.hpp)
//   Labels are what the window shows (readable names since 2.8: "Eve (player)"); engine names are the
//   object names (BP_Eve_C_0, SkeletalMeshComponent_2147482611). Scripts before 2.8 send no engine name.
//     bones <tab> <name> <tab> <name> ...
//     parents <tab> <index> <tab> <index> ...
//     ref <tab> <10 numbers per bone, space separated>   (optional: qx qy qz qw tx ty tz sx sy sz)
//     morphs <tab> <name> <tab> <name> ...             (optional: the rig's morph targets)
//     manim <tab> <name> <tab> <name> ...              (optional: morphs something else keeps setting)
//     looks <tab> <actor key> <tab> <text>             (optional: what the Looks tab changed on that character)
//     play <tab> <actor key> <tab> <animation name>    (optional: the montage, else the single animation, it plays)
//     cmd <tab> <id> <tab> <verb> <tab> <argument>
//     mview <tab> <component hex> <tab> <mesh asset hex> <tab> <camera manager hex> <tab> <x y z> <tab> <pitch yaw roll>
//           <tab> <scale x y z> <tab> <camera x y z> <tab> <camera pitch yaw roll> <tab> <fov> <tab> <mesh path> <tab> <nanite 0|1>
//     vrig <tab> <address hex> <tab> <label> <tab> <owner> <tab> <actor key>, then bones / parents lines
//                                                       (mesh overlay prototype: a mesh that is not edited, e.g. a costume
//                                                        piece on its own skeleton; the overlay can show it, nothing edits it)
//                                                       (mesh overlay prototype: only while the DLL asks for it)
//     #end <seq>
//
//   bridge_out.txt  written by the DLL (atomically replaced), read by Lua
//     UBS1 <dll session>
//     for <tab> <Lua session the ack and replies belong to>
//     ack <tab> <last command id handled>
//     rescan <tab> <counter>
//     pick <tab> <counter> <tab> <id>
//     refresh <tab> <counter>
//     hook <tab> <waiting|live|failed> <tab> <text>
//     ui <tab> <1 while the slider window is open, else 0>
//     reply <tab> <command id> <tab> <text, newlines as \n>
//     keep <tab> <actor key> <tab> <label>              (characters with edits: Lua keeps their meshes)
//     scaled <tab> <actor key>                          (its sliders scale bones: Lua turns its mesh deformers off)
//     remember <tab> <identity>                         (NPCs with saved sliders: Lua looks out for them)
//     morph <tab> <revision>                            (then one mw line per morph to override)
//     mw <tab> <name> <tab> <weight> <tab> <actor key>
//     cam <tab> <actor key> <tab> <lift cm> <tab> <distance> <tab> <follow 0/1> <tab> <height>
//                                                       (Character Scale > Camera; none = the game's own camera)
//     collui <tab> <counter> <tab> <on 0/1>             (the window's "Collision follows Height" switch was clicked)
//     height <tab> <actor key> <tab> <height>           (Character Scale > Height, != 1; Lua sizes its collision capsule)
//     mview <tab> <component hex>                       (mesh overlay prototype: Lua reports that component and the camera)
//
// Actor keys: "player" for the default character (the controlled pawn or the profile's Target),
// otherwise the actor's address in hex. "primary" is the main mesh of that character.
//     #end
//
// Lua writes its file in place (os.rename cannot replace a file on Windows), so the
// DLL only accepts it when the header and the trailer carry the same sequence number.
#pragma once

#include "camera.hpp"
#include "xform.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uuepbs::bridge
{
    struct RigInfo
    {
        uintptr_t address{};
        std::string label;           // shown in the window (readable name)
        std::string owner;           // the character's label
        std::string actor{"player"}; // key of the character this mesh belongs to
        std::string engine;          // the component's engine name (empty from older scripts)
        std::string owner_engine;    // the character's engine name (empty from older scripts)
        bool primary{};
        std::vector<std::string> names;
        std::vector<int32_t> parents;
        std::vector<Xform> reference; // empty when Lua could not read the reference pose
        std::vector<std::string> morphs; // morph target names of this mesh (may be empty)
    };

    struct Choice
    {
        std::string id;
        std::string label;
        std::string key{"player"}; // actor key
        std::string identity;      // NPC identity across reloads (target line only)
        std::string engine;        // engine object name (empty from older scripts)
    };

    struct NpcSighting
    {
        std::string key;
        std::string identity;
        std::string label;
        std::string engine; // engine object name (empty from older scripts)
    };

    struct Command
    {
        int64_t id{};
        std::string verb;
        std::string argument;
    };

    // The player's costume (uuepbs_costumes.lua): keys are 16 hex digits, empty = not known yet.
    struct Costume
    {
        std::string path;   // the costume meshes' asset paths
        std::string key;    // ... plus what the mesh assets say about themselves (fingerprint)
        std::string label;  // readable, for the window
        std::string meshes; // mesh asset names, comma separated
    };

    // Mesh overlay prototype (win/mesh_overlay.hpp): what the engine says about the component and the camera.
    struct MeshViewSample
    {
        bool valid{};
        uintptr_t component{}, mesh{}, camera{};
        double location[3]{}, rotation[3]{}, scale[3]{1.0, 1.0, 1.0};
        double camera_location[3]{}, camera_rotation[3]{}, fov{};
        std::string mesh_path; // the mesh asset ("/Game/.../SK_Jacket.SK_Jacket"), empty from older scripts
        bool nanite{};         // the mesh is drawn by Nanite (UE 5.5+ skinned Nanite with r.Nanite on): it cannot be sculpted
    };

    struct LuaState
    {
        std::string session;
        int64_t seq{};
        std::map<std::string, std::string> setup;
        Choice target;
        std::vector<Choice> candidates;
        std::vector<RigInfo> rigs;
        std::vector<RigInfo> views; // "vrig": meshes the mesh overlay may show but nothing edits
        std::vector<Command> commands;
        std::vector<std::string> animated_morphs; // "manim": morphs the game keeps overwriting
        std::vector<std::string> gone;            // kept characters that no longer exist
        std::vector<NpcSighting> npcs;            // remembered characters Lua found
        std::string switch_who;                   // Character Switch Watcher: who the player character is (its face mesh)
        std::vector<NpcSighting> party;           // ... and NPCs that are a party member (key, who = face mesh, label)
        Costume costume;                          // what the player wears (per-costume presets)
        std::map<std::string, std::string> looks; // actor key -> what Looks changed there (looks.hpp)
        std::map<std::string, std::string> playing; // actor key -> animation it plays (Hand Contact)
        MeshViewSample mview;                       // mesh overlay prototype

        std::string setting(const std::string& key, const std::string& fallback = {}) const
        {
            const auto it = setup.find(key);
            return it == setup.end() ? fallback : it->second;
        }
    };

    // nullopt when the text is incomplete (Lua still writing) or malformed; `why` says which.
    std::optional<LuaState> parse_lua_state(std::string_view text, std::string* why = nullptr);

    struct Reply
    {
        int64_t id{};
        std::string text;
    };

    struct DllState
    {
        std::string session;
        std::string lua_session;
        int64_t ack{};
        uint64_t rescan{};
        uint64_t pick{};
        std::string pick_id;
        uint64_t refresh{};
        uint64_t relist{}; // re-sort the character list from what Lua already knows (no object search)
        uint64_t ground{};     // Auto Ground switch in the window: bumped on each click ...
        bool ground_on{};      // ... with the wished state
        uint64_t collision{};  // "Collision follows Height" switch in the window: bumped on each click ...
        bool collision_on{};   // ... with the wished state
        uint64_t physics{};       // Jiggle physics choice in the window: bumped on each click ...
        std::string physics_mode; // ... with the wished mode (follow / off / keep)
        std::string hook_state{"waiting"};
        std::string hook_text;
        bool window_open{};
        std::vector<Reply> replies;
        uint64_t morph_revision{};
        struct Morph
        {
            std::string name;
            double weight{};
            std::string actor{"player"};
        };
        std::vector<Morph> morphs; // weights Lua should apply (absent = game's own value)
        std::vector<std::pair<std::string, std::string>> keeps; // characters with edits: key, label
        std::vector<std::string> remembered;                    // identities with saved sliders
        std::vector<std::string> scaled;                        // characters whose sliders scale bones right now
        std::vector<std::pair<std::string, CameraWish>> cameras; // Character Scale > Camera, per actor key
        std::vector<std::pair<std::string, double>> heights;    // Character Scale > Height (!= 1), per actor key
        uintptr_t mview{};                                      // mesh overlay prototype: component Lua should report
    };

    std::string format_dll_state(const DllState& state);

    // Tabs and line breaks cannot appear inside a field.
    std::string clean_field(std::string_view text);
    std::string escape_lines(std::string_view text);

    // Parses virtual key names used in config.lua: "F6", "F1".."F24", "Insert", "Home", "End",
    // "PageUp", "PageDown", "Delete", "Pause", "ScrollLock", "NumpadN", single letters/digits,
    // or a number. 0 when unknown.
    int virtual_key_from_name(std::string_view name);
} // namespace uuepbs::bridge
