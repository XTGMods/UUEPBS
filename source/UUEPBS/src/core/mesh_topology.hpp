// UUEPBS - Real-time 3D Model Sculptor: what a read mesh LOD knows about its own surface
//
// A mesh as the GPU holds it has its points split wherever two triangles need different vertex data (UV seams,
// hard edges, section borders): one point of the surface is several vertices at the same position. The
// sculptor's tools work on the surface, so they work on welded groups:
//   * welds: vertices at the same reference position (within `weld_cm`) are one group; every edit moves the
//     whole group, so a seam never opens
//   * neighbours: the groups joined to a group by a triangle edge (Smooth, "connected only" proportional editing)
//   * triangles of a group, for normals on demand (a hit point's normal, a brush's area normal)
//   * surface picking: which triangle the cursor is on (the overlay's CPU depth buffer stores it) and the point
//     and normal there
//
// Portable: no Windows headers, host tested (tests/test_sculptor.cpp).
#pragma once

#include "mesh_data.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace uuepbs::mesh
{
    class Topology
    {
      public:
        // From the reference positions (x y z per vertex) and the triangle list. weld_cm: how close two vertices
        // must be to count as one point (split vertices are copies, so the default only has to absorb rounding).
        void build(const std::vector<float>& positions, const std::vector<uint32_t>& indices, float weld_cm = 0.001f);
        void clear();
        bool empty() const { return m_group.empty(); }

        size_t vertex_count() const { return m_group.size(); }
        size_t group_count() const { return m_first.empty() ? 0 : m_first.size() - 1; }
        size_t triangle_count() const { return m_triangles; }
        // Groups with more than one vertex (split points).
        size_t welded_groups() const { return m_welded; }

        uint32_t group_of(uint32_t vertex) const { return vertex < m_group.size() ? m_group[vertex] : 0; }
        // Vertices of group g: members()[first(g) .. first(g + 1)).
        uint32_t first(uint32_t g) const { return m_first[g]; }
        const std::vector<uint32_t>& members() const { return m_members; }
        // Groups sharing an edge with group g: neighbours()[neighbour_first(g) .. neighbour_first(g + 1)).
        uint32_t neighbour_first(uint32_t g) const { return m_nfirst[g]; }
        const std::vector<uint32_t>& neighbours() const { return m_neighbours; }
        // Triangles (index / 3) touching group g: triangles()[triangle_first(g) .. triangle_first(g + 1)).
        uint32_t triangle_first(uint32_t g) const { return m_tfirst[g]; }
        const std::vector<uint32_t>& triangles() const { return m_tris; }

        // `vertices` plus every vertex welded to one of them, sorted, no repeats.
        std::vector<uint32_t> expand(const std::vector<uint32_t>& vertices) const;
        // Sets every member of each touched group to the flag of its group: a group is on when any of its members
        // in `vertices` is (selection by brush: one hit marks the whole point).
        void spread(const std::vector<uint32_t>& vertices, uint8_t value, std::vector<uint8_t>& flags) const;

        // Unit normal of group g from the area-weighted normals of its triangles, in the space of `xyz` (any pose).
        // false when it has no triangles of any size.
        bool normal(uint32_t g, const std::vector<float>& xyz, const std::vector<uint32_t>& indices, double out[3]) const;
        // Every vertex's normal (welded groups share one), x y z per vertex.
        void normals(const std::vector<float>& xyz, const std::vector<uint32_t>& indices, std::vector<float>& out) const;

      private:
        std::vector<uint32_t> m_group;              // vertex -> group
        std::vector<uint32_t> m_first, m_members;   // group -> vertices
        std::vector<uint32_t> m_nfirst, m_neighbours;
        std::vector<uint32_t> m_tfirst, m_tris;
        size_t m_triangles{}, m_welded{};
    };

    // What the cursor is on.
    struct SurfaceHit
    {
        bool ok{};
        uint32_t triangle{kNoTriangle}; // index / 3
        double point[3]{};              // world
        double normal[3]{};             // world, unit, toward the camera (smooth over welded groups when a topology is given)
        double face_normal[3]{};        // the triangle's own
        float depth{};                  // along the view axis, cm
        double weights[3]{};            // barycentric weights of the triangle's corners at the point
    };

    // The surface at window pixel (x, y): the triangle `depth` stored there (DepthBuffer::triangle_at), the point
    // on it under the cursor (perspective-correct) and its normal. `screen` and `world` are the projected and
    // world positions of this frame.
    SurfaceHit surface_at(const DepthBuffer& depth, const View& view, const std::vector<Screen>& screen, const std::vector<float>& world,
                          const std::vector<uint32_t>& indices, float x, float y, const Topology* topology = nullptr);
} // namespace uuepbs::mesh
