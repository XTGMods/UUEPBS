// UUEPBS - mesh overlay (prototype): a character's vertices drawn over the game, coloured by bone weight
//
// What it does:
//   * reads one LOD of the picked mesh once (core/mesh_probe.hpp + win/gpu_readback.hpp)
//   * every frame skins it with the live pose (the same component-space pose buffer the pose hook edits),
//     puts it where the component is in the world and projects it with the game's camera
//   * draws points or a wireframe, a weight heat map for one bone, the selection, and a brush in pick mode
//   * Real-time 3D Model Sculptor: moves, rotates and scales the selection (Shift + left drag / middle drag /
//     wheel, or Blender's G / R / S with X / Y / Z), 10 undo steps, saves the result as a .ubsmorph morph of
//     the costume worn (core/mesh_sculpt.hpp, core/morph_file.hpp). The sculpt is written into the game's own
//     position buffer; split seam vertices move as one (core/mesh_topology.hpp), the surface under the cursor
//     is known (for the brushes), and a mesh drawn by Nanite is left alone.
//
// How it is drawn: a separate layered, click-through, top-most window over the game's client area, filled
// on the CPU and handed to the desktop compositor with UpdateLayeredWindow. It has no Direct3D device and
// no swap chain, and nothing hooks the game's Present, so DLSS / FSR / XeSS upscaling, NVIDIA DLSS frame
// generation, AMD FSR / AFMF frame generation, ReShade, RTSS and the Steam overlay neither see it nor are
// disturbed by it. (See docs/mesh-overlay-prototype.md for what this costs and the known limits.)
//
// Where the numbers come from: Lua sends the component, its mesh asset and the player camera manager once in
// a while (bridge "mview" line) with the values the engine reports for them. The overlay finds the same
// values in those objects' memory (ComponentToWorld, the camera cache's POV) and from then on reads them
// natively every frame, so it follows the character and camera at the overlay's frame rate.
#pragma once

#include "../core/bridge.hpp"
#include "../core/mesh_view.hpp"
#include "../core/morph_file.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace uuepbs::overlay
{
    void start(std::function<void(const std::string&)> log);
    void stop();

    // Tracked meshes (from the bridge) and the active character's key; the first primary mesh of that
    // character is picked until one is chosen.
    void set_rigs(std::vector<RigChoice> rigs, const std::string& active_actor);
    std::vector<RigChoice> rigs();
    void choose_rig(uintptr_t component);

    // The component Lua should report (bridge_out "mview"), 0 while the overlay is off.
    uintptr_t wanted_component();
    void feed(const bridge::MeshViewSample& sample);

    Settings settings();
    void set_settings(const Settings& s);
    Status status();

    void reload(); // read the mesh again (another LOD, after a costume change)
    void clear_selection();
    void invert_selection();
    void select_weighted(int bone, float threshold); // add every vertex with at least `threshold` weight on `bone`
    // Writes the selected vertex indices (one per line) and returns the file name, "" on failure.
    std::string export_selection(const std::string& folder);
    void set_export_folder(const std::string& folder); // the presets folder (selections go to <presets>/_mesh_selections)

    // Where finished morphs go: the per-costume JSON and its morph files (set by dllmain). Each returns ""
    // when done, else why not; they run on the overlay's thread.
    struct MorphStore
    {
        // `component` names the mesh as the window shows it; `file` gets the file written
        std::function<std::string(const std::string& name, const std::string& component, const morph::File& f, std::string& file)> save;
        std::function<std::vector<MorphInfo>()> list; // the costume worn now (any thread)
        std::function<std::string(const std::string& name, morph::File& out)> load;
        std::function<std::string(const std::string& name)> remove;
    };
    void set_morph_store(MorphStore store);

    // The same, for the window's Real-time 3D Model Sculptor tab (ui/morphs_view.cpp).
    Control& control();

    // Console: ubs mesh [on|off|read|pick|unblock|undo|redo|clear|save <name>|points|wire|lod <n>|bone <name>]
    std::string command(const std::string& argument);
} // namespace uuepbs::overlay
