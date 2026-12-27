// UUEPBS - Real-time 3D Model Sculptor: moving selected vertices of a read mesh, with a short undo
//
// The overlay (win/mesh_overlay.cpp) shows a mesh LOD skinned with the live pose. Sculpting changes the
// reference-pose positions of selected vertices, so the change rides along with every pose afterwards,
// as a morph target does. The tools work in the world the player sees: a drag or a key moves, rotates or
// scales the selection there (about its median point, in the camera's plane, Blender style), and each
// vertex's world change is taken back into its reference space through the inverse of its own blended
// skinning matrix.
//
// One transform at a time: begin() with the selection and the current skinning, then transform() as often
// as the mouse moves (always relative to the start), then commit() or cancel(). A commit is one undo step;
// at most kUndoSteps are kept.
//
// Brushes work by strokes instead: stroke_begin(), then stroke_set() for every vertex a dab moves (the first
// time a vertex is touched its old position is kept), then stroke_end(): the whole stroke is one undo step.
//
// Portable: no Windows headers, host tested (tests/test_sculptor.cpp).
#pragma once

#include "mesh_data.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace uuepbs::mesh
{
    constexpr size_t kUndoSteps = 10;

    // ---- the transform maths -------------------------------------------------------------------------

    // The blended skinning matrix of one vertex: sum of weight * (bind_inverse[bone] * pose[bone]), then
    // to_world (exact for translation-only use; the same blend skin() applies). No weights: to_world.
    Mat vertex_matrix(const Lod& lod, const std::vector<Mat>& skinning, size_t vertex, const Mat& to_world);
    // skinning[b] = bind_inverse[b] * pose[b] (component space)
    std::vector<Mat> skinning_matrices(const std::vector<Mat>& bind_inverse, const std::vector<Mat>& pose);

    struct Axes
    {
        double forward[3]{}, right[3]{}, up[3]{};
    };
    Axes view_axes(const View& view);
    // World centimetres per screen pixel at `depth` cm in front of the camera.
    double pixel_size(const View& view, double depth);

    Mat translation(double x, double y, double z);
    // Rotation by `radians` about the axis through `pivot`, turning view right toward view up (counter-
    // clockwise on screen) when the axis is the view's forward axis pointing away from the camera.
    Mat rotation_about(const double pivot[3], const double axis[3], double radians);
    Mat scale_about(const double pivot[3], double factor);
    // Scale along one axis only (Blender's S then X / Y / Z).
    Mat scale_along(const double pivot[3], const double axis[3], double factor);

    // Screen-space angle of (x, y) around (cx, cy), counter-clockwise on screen (y grows down), radians.
    double screen_angle(double cx, double cy, double x, double y);

    // The vertices where `want` differs from `have` (x y z per vertex), as runs {first vertex, count}. Runs
    // closer than `gap` vertices are joined (one write is cheaper than two small ones), and when more than
    // `most` runs are left the closest are joined until `most` remain.
    struct Run
    {
        uint32_t first{}, count{};
    };
    std::vector<Run> changed_runs(const std::vector<float>& want, const std::vector<float>& have, uint32_t gap = 32, size_t most = 64);

    // ---- the sculpt ---------------------------------------------------------------------------------

    class Sculpt
    {
      public:
        enum class Tool
        {
            None,
            Move,
            Rotate,
            Scale
        };

        // A new mesh: rest = the positions as read; the sculpt and its undo start empty.
        void reset(const std::vector<float>& rest);
        const std::vector<float>& rest() const { return m_rest; }
        const std::vector<float>& positions() const { return m_now; }
        size_t vertex_count() const { return m_rest.size() / 3; }
        // Vertices that differ from rest by more than `epsilon` cm.
        size_t moved(float epsilon = 1e-4f) const;
        bool empty() const { return moved() == 0; }

        // Starts a transform of `vertices` (indices into the mesh); each gets its world matrix from
        // `to_world(vertex)` captured now. Returns false (nothing started) for an empty selection.
        // `pivot` gets the selection's median point in world space.
        template <class WorldOf> bool begin(Tool tool, const std::vector<uint32_t>& vertices, WorldOf&& to_world, double pivot[3]);
        bool begin_with(Tool tool, const std::vector<uint32_t>& vertices, const std::vector<Mat>& worlds, double pivot[3]);
        bool active() const { return m_tool != Tool::None; }
        Tool tool() const { return m_tool; }
        const double* pivot() const { return m_pivot; }
        // world' = world * m for every vertex of the transform, from where it started.
        void transform(const Mat& m);
        // Keeps the transform as one undo step (none when nothing moved). `merge` folds it into the last
        // step when that one moved the same vertices (wheel scaling notch by notch).
        void commit(bool merge = false);
        void cancel();

        // Puts every vertex back to rest (one undo step).
        bool clear();
        // Sets the positions to a whole other shape (a loaded morph): one undo step.
        bool set_positions(const std::vector<float>& positions);

        // A brush stroke (cancels a transform going on). stroke_set() moves vertex v to p (rest space); the stroke
        // keeps where each vertex was when it first touched it. stroke_end() keeps it as one undo step,
        // stroke_cancel() puts every touched vertex back.
        void stroke_begin();
        bool stroking() const { return m_stroking; }
        void stroke_set(uint32_t v, const float p[3]);
        size_t stroke_touched() const { return m_stroke.size(); }
        void stroke_end();
        void stroke_cancel();

        bool undo();
        bool redo();
        size_t undo_steps() const { return m_undo.size(); }
        size_t redo_steps() const { return m_redo.size(); }

      private:
        struct Change
        {
            uint32_t vertex{};
            float before[3]{}, after[3]{};
        };
        using Step = std::vector<Change>;
        void push(Step step, bool merge);
        void apply_step(const Step& s, bool forward);

        std::vector<float> m_rest, m_now;
        Tool m_tool{Tool::None};
        std::vector<uint32_t> m_verts;
        std::vector<double> m_world;   // start world position per transformed vertex
        std::vector<Mat> m_inverse;    // inverse of its world matrix
        std::vector<float> m_start;    // its rest-space position when the transform began
        double m_pivot[3]{};
        std::vector<Step> m_undo, m_redo;
        bool m_stroking{};
        Step m_stroke;                  // touched vertices: before = first seen, after = filled in at the end
        std::vector<uint32_t> m_touched; // vertex -> index into m_stroke + 1 (0: not touched), sized lazily
    };

    template <class WorldOf> bool Sculpt::begin(Tool tool, const std::vector<uint32_t>& vertices, WorldOf&& to_world, double pivot[3])
    {
        std::vector<Mat> worlds;
        worlds.reserve(vertices.size());
        for (const uint32_t v : vertices)
        {
            worlds.push_back(to_world(v));
        }
        return begin_with(tool, vertices, worlds, pivot);
    }
} // namespace uuepbs::mesh
