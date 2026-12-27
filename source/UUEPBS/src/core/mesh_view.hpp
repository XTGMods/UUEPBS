// UUEPBS - what the window's Morphs tab sees of the mesh overlay prototype (portable)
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
        bool pick{false};       // the overlay takes the mouse: left button selects, right button deselects, wheel = brush size
        bool block_input{true}; // while picking, the game's message pump gets no keyboard / mouse / pad input (win/input_block)
        int lod{-1};            // -1: the first resident LOD
        int fps{30};
        float opacity{0.85f};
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
    };
} // namespace uuepbs::overlay
