// UUEPBS - what the window's Real-time 3D Model Sculptor tab sees of the mesh overlay (portable)
//
// The overlay itself is Windows code (win/mesh_overlay.hpp); the tab (ui/morphs_view.cpp) only talks to
// this interface, so the window still builds and previews on any OS (tests/ui_preview.cpp).
#pragma once

#include "mesh_data.hpp"
#include "xform.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace uuepbs::overlay
{
    struct RigChoice
    {
        uintptr_t address{};
        std::string label;
        std::string actor; // actor key
        bool primary{};
        bool view_only{}; // not edited (e.g. a costume piece on its own skeleton): the overlay only shows it
        std::vector<std::string> bones;
        std::vector<int32_t> parents;
        std::vector<Xform> reference; // parent-relative reference pose (may be empty)
    };

    enum class DrawMode
    {
        Points,
        Wireframe,
    };

    struct Settings
    {
        bool shown{false};      // the overlay window is up and the mesh is read
        DrawMode draw{DrawMode::Points};
        bool depth_test{true};  // hide vertices behind the body (needs the index buffer)
        int weight_bone{-1};    // heat map of this bone's weights (-1: plain)
        float brush{30.0f};     // pick brush radius, pixels
        bool pick{false};       // the overlay takes the mouse: left button selects, right button deselects, wheel = brush size;
                                // with Shift (or G / R / S) the selection is moved, rotated, scaled (mesh_sculpt.hpp)
        bool block_input{true}; // while picking, the game's message pump gets no keyboard / mouse / pad input (win/input_block)
        int lod{-1};            // -1: the first resident LOD
        int fps{30};
        float opacity{0.85f};
        bool live{true};        // the sculpt is written into the game's own mesh (its GPU position buffer), not only drawn
    };

    struct Status
    {
        std::string state{"off"};
        std::string report;     // the probe's findings (also in UUEPBS.log)
        std::string source;     // "GPU (D3D12)", "CPU copy"
        uintptr_t rig{};
        std::string rig_label;
        size_t vertices{}, triangles{}, selected{}, visible{};
        int lod{-1}, lod_count{};
        std::string weights;    // skin weight format
        bool native_camera{}, native_transform{};
        std::string pose_source; // "own", or how it follows the main mesh
        std::string input_block; // input_block::describe() while picking with blocking on, else empty
        double frame_ms{};
        std::vector<std::string> bones;
        std::vector<mesh::BoneShare> selection; // what the selection is weighted to
        // the sculpt (Real-time 3D Model Sculptor)
        std::string mesh_path;  // the mesh asset, from the script
        std::string tool;       // the transform going on ("Move along X", ...), empty when none
        size_t sculpted{};      // vertices away from the mesh as read
        size_t undo_steps{}, redo_steps{};
        std::string live_state;     // where the sculpt shows: the game's mesh, or why only the overlay
        bool live_ok{};
        bool nanite{};              // Nanite draws the mesh: the sculptor is off for it until Nanite is off
        size_t welded{};            // points split over several vertices (seams): each moves as one
        std::string sculpt_message; // the last save / load / undo result
        uint64_t sculpt_revision{}; // grows with every sculpt_message
    };

    // A finished morph of the current costume (its entry in the per-costume JSON, costume_presets.hpp).
    struct MorphInfo
    {
        std::string name;
        std::string mesh;      // mesh asset path
        std::string component; // the mesh as the window named it
        std::string file;      // relative to the presets folder
        uint32_t deltas{};
        int lod{};
    };

    enum class SculptCommand
    {
        Undo,
        Redo,
        Clear,     // the whole mesh back as read (one undo step)
        Save,      // the sculpt as a morph named `name` of the current costume
        Load,      // the morph `name` onto the mesh as read (one undo step)
        Delete,    // the morph `name` and its file
    };

    class Control
    {
      public:
        virtual ~Control() = default;
        virtual Settings settings() = 0;
        virtual void set_settings(const Settings& s) = 0;
        virtual Status status() = 0;
        virtual std::vector<RigChoice> rigs() = 0;
        virtual void choose_rig(uintptr_t component) = 0;
        virtual void reload() = 0;
        virtual void clear_selection() = 0;
        virtual void invert_selection() = 0;
        virtual void select_weighted(int bone, float threshold) = 0;
        virtual std::string export_selection() = 0; // file written, "" on failure
        // Carried out on the overlay's own thread with its next frame; the result shows in Status::sculpt_message.
        virtual void sculpt(SculptCommand command, const std::string& name = {}) = 0;
        virtual std::vector<MorphInfo> morphs() = 0; // of the costume worn now
        // Called by the window every frame it is drawn: the overlay's keys (G R S X Y Z, Enter, Esc, Ctrl+Z,
        // Ctrl+Y) work only while it is (and not while one of its text fields has the keyboard).
        virtual void window_frame(bool text_input) = 0;
        // Whether Ctrl+Z / Ctrl+Y belong to the sculpt right now (picking with the mouse over the game), so the
        // window leaves its own undo alone.
        virtual bool owns_undo_keys() = 0;
    };
} // namespace uuepbs::overlay
