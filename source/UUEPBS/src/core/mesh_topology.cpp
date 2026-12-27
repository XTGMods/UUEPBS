// UUEPBS - Real-time 3D Model Sculptor: welded groups, neighbours, normals, surface picking (mesh_topology.hpp)
#include "mesh_topology.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <unordered_map>

namespace uuepbs::mesh
{
    namespace
    {
        uint32_t find(std::vector<uint32_t>& parent, uint32_t v)
        {
            while (parent[v] != v)
            {
                parent[v] = parent[parent[v]];
                v = parent[v];
            }
            return v;
        }

        uint64_t cell_key(int64_t x, int64_t y, int64_t z)
        {
            // 21 bits a coordinate is +-10 km at 1 cm cells; finer cells wrap, which only costs extra distance checks
            const auto b = [](int64_t v) { return static_cast<uint64_t>(v) & 0x1FFFFFull; };
            return b(x) | b(y) << 21 | b(z) << 42;
        }

        void face(const std::vector<float>& xyz, const std::vector<uint32_t>& indices, uint32_t t, double out[3])
        {
            const uint32_t a = indices[t * 3], b = indices[t * 3 + 1], c = indices[t * 3 + 2];
            const double e1[3] = {xyz[b * 3] - xyz[a * 3], xyz[b * 3 + 1] - xyz[a * 3 + 1], xyz[b * 3 + 2] - xyz[a * 3 + 2]};
            const double e2[3] = {xyz[c * 3] - xyz[a * 3], xyz[c * 3 + 1] - xyz[a * 3 + 1], xyz[c * 3 + 2] - xyz[a * 3 + 2]};
            // area-weighted (twice the area), in whatever winding the mesh uses: all triangles of a mesh agree
            out[0] = e1[1] * e2[2] - e1[2] * e2[1];
            out[1] = e1[2] * e2[0] - e1[0] * e2[2];
            out[2] = e1[0] * e2[1] - e1[1] * e2[0];
        }

        bool unit(double v[3])
        {
            const double l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (!(l > 1e-12))
            {
                return false;
            }
            v[0] /= l, v[1] /= l, v[2] /= l;
            return true;
        }
    } // namespace

    void Topology::clear()
    {
        *this = Topology{};
    }

    void Topology::build(const std::vector<float>& positions, const std::vector<uint32_t>& indices, float weld_cm)
    {
        clear();
        const size_t n = positions.size() / 3;
        if (n == 0)
        {
            return;
        }
        // ---- welds: union of vertices closer than weld_cm (cells of that size, the 27 around each vertex)
        const double cell = std::max(static_cast<double>(weld_cm), 1e-5);
        const double limit2 = static_cast<double>(weld_cm) * weld_cm;
        std::vector<uint32_t> parent(n);
        std::iota(parent.begin(), parent.end(), 0u);
        std::unordered_map<uint64_t, std::vector<uint32_t>> cells;
        cells.reserve(n);
        for (uint32_t v = 0; v < n; ++v)
        {
            const float* p = &positions[v * 3];
            const int64_t cx = static_cast<int64_t>(std::floor(p[0] / cell)), cy = static_cast<int64_t>(std::floor(p[1] / cell)),
                          cz = static_cast<int64_t>(std::floor(p[2] / cell));
            for (int64_t dx = -1; dx <= 1; ++dx)
            {
                for (int64_t dy = -1; dy <= 1; ++dy)
                {
                    for (int64_t dz = -1; dz <= 1; ++dz)
                    {
                        const auto it = cells.find(cell_key(cx + dx, cy + dy, cz + dz));
                        if (it == cells.end())
                        {
                            continue;
                        }
                        for (const uint32_t o : it->second)
                        {
                            const float* q = &positions[o * 3];
                            const double ex = p[0] - q[0], ey = p[1] - q[1], ez = p[2] - q[2];
                            if (ex * ex + ey * ey + ez * ez <= limit2)
                            {
                                const uint32_t ra = find(parent, v), rb = find(parent, o);
                                if (ra != rb)
                                {
                                    parent[std::max(ra, rb)] = std::min(ra, rb);
                                }
                            }
                        }
                    }
                }
            }
            cells[cell_key(cx, cy, cz)].push_back(v);
        }
        // groups numbered in the order of their first vertex
        m_group.assign(n, 0);
        std::vector<uint32_t> id(n, kNoTriangle);
        uint32_t groups = 0;
        for (uint32_t v = 0; v < n; ++v)
        {
            const uint32_t r = find(parent, v);
            if (id[r] == kNoTriangle)
            {
                id[r] = groups++;
            }
            m_group[v] = id[r];
        }
        m_first.assign(groups + 1, 0);
        for (uint32_t v = 0; v < n; ++v)
        {
            ++m_first[m_group[v] + 1];
        }
        for (uint32_t g = 0; g < groups; ++g)
        {
            m_welded += m_first[g + 1] > 1 ? 1 : 0;
            m_first[g + 1] += m_first[g];
        }
        m_members.resize(n);
        {
            std::vector<uint32_t> at(m_first.begin(), m_first.end() - 1);
            for (uint32_t v = 0; v < n; ++v)
            {
                m_members[at[m_group[v]]++] = v;
            }
        }

        // ---- triangles of each group, edges between groups
        std::vector<uint32_t> tri_of;  // (group, triangle) pairs
        std::vector<uint64_t> edges;   // group pairs, low << 32 | high
        tri_of.reserve(indices.size() * 2);
        edges.reserve(indices.size() * 2);
        for (size_t t = 0; t + 2 < indices.size(); t += 3)
        {
            if (indices[t] >= n || indices[t + 1] >= n || indices[t + 2] >= n)
            {
                continue;
            }
            ++m_triangles;
            const uint32_t g[3] = {m_group[indices[t]], m_group[indices[t + 1]], m_group[indices[t + 2]]};
            for (int k = 0; k < 3; ++k)
            {
                if (std::find(g, g + k, g[k]) == g + k) // each group once, even when two corners are welded
                {
                    tri_of.push_back(g[k]);
                    tri_of.push_back(static_cast<uint32_t>(t / 3));
                }
                const uint32_t a = g[k], b = g[(k + 1) % 3];
                if (a != b)
                {
                    edges.push_back(static_cast<uint64_t>(std::min(a, b)) << 32 | std::max(a, b));
                }
            }
        }
        std::sort(edges.begin(), edges.end());
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
        m_nfirst.assign(groups + 1, 0);
        for (const uint64_t e : edges)
        {
            ++m_nfirst[(e >> 32) + 1];
            ++m_nfirst[(e & 0xFFFFFFFFull) + 1];
        }
        for (uint32_t g = 0; g < groups; ++g)
        {
            m_nfirst[g + 1] += m_nfirst[g];
        }
        m_neighbours.resize(m_nfirst.back());
        {
            std::vector<uint32_t> at(m_nfirst.begin(), m_nfirst.end() - 1);
            for (const uint64_t e : edges)
            {
                const uint32_t a = static_cast<uint32_t>(e >> 32), b = static_cast<uint32_t>(e & 0xFFFFFFFFull);
                m_neighbours[at[a]++] = b;
                m_neighbours[at[b]++] = a;
            }
        }
        m_tfirst.assign(groups + 1, 0);
        for (size_t i = 0; i + 1 < tri_of.size(); i += 2)
        {
            ++m_tfirst[tri_of[i] + 1];
        }
        for (uint32_t g = 0; g < groups; ++g)
        {
            m_tfirst[g + 1] += m_tfirst[g];
        }
        m_tris.resize(m_tfirst.back());
        {
            std::vector<uint32_t> at(m_tfirst.begin(), m_tfirst.end() - 1);
            for (size_t i = 0; i + 1 < tri_of.size(); i += 2)
            {
                m_tris[at[tri_of[i]]++] = tri_of[i + 1];
            }
        }
    }

    std::vector<uint32_t> Topology::expand(const std::vector<uint32_t>& vertices) const
    {
        std::vector<uint32_t> out;
        if (empty())
        {
            out = vertices;
        }
        else
        {
            out.reserve(vertices.size() + vertices.size() / 4);
            for (const uint32_t v : vertices)
            {
                if (v >= m_group.size())
                {
                    continue;
                }
                const uint32_t g = m_group[v];
                out.insert(out.end(), m_members.begin() + m_first[g], m_members.begin() + m_first[g + 1]);
            }
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    void Topology::spread(const std::vector<uint32_t>& vertices, uint8_t value, std::vector<uint8_t>& flags) const
    {
        for (const uint32_t v : empty() ? vertices : expand(vertices))
        {
            if (v < flags.size())
            {
                flags[v] = value;
            }
        }
    }

    bool Topology::normal(uint32_t g, const std::vector<float>& xyz, const std::vector<uint32_t>& indices, double out[3]) const
    {
        out[0] = out[1] = out[2] = 0.0;
        if (g + 1 >= m_tfirst.size() || xyz.size() < m_group.size() * 3)
        {
            return false;
        }
        for (uint32_t i = m_tfirst[g]; i < m_tfirst[g + 1]; ++i)
        {
            const uint32_t t = m_tris[i];
            if (static_cast<size_t>(t) * 3 + 2 >= indices.size())
            {
                continue;
            }
            double f[3];
            face(xyz, indices, t, f);
            out[0] += f[0], out[1] += f[1], out[2] += f[2];
        }
        return unit(out);
    }

    void Topology::normals(const std::vector<float>& xyz, const std::vector<uint32_t>& indices, std::vector<float>& out) const
    {
        const size_t n = m_group.size();
        out.assign(n * 3, 0.0f);
        if (empty() || xyz.size() < n * 3)
        {
            return;
        }
        std::vector<double> sum(group_count() * 3, 0.0);
        for (size_t t = 0; t + 2 < indices.size(); t += 3)
        {
            if (indices[t] >= n || indices[t + 1] >= n || indices[t + 2] >= n)
            {
                continue;
            }
            double f[3];
            face(xyz, indices, static_cast<uint32_t>(t / 3), f);
            const uint32_t g[3] = {m_group[indices[t]], m_group[indices[t + 1]], m_group[indices[t + 2]]};
            for (int k = 0; k < 3; ++k)
            {
                if (std::find(g, g + k, g[k]) == g + k) // a triangle counts once per group
                {
                    sum[g[k] * 3] += f[0], sum[g[k] * 3 + 1] += f[1], sum[g[k] * 3 + 2] += f[2];
                }
            }
        }
        for (size_t v = 0; v < n; ++v)
        {
            double d[3] = {sum[m_group[v] * 3], sum[m_group[v] * 3 + 1], sum[m_group[v] * 3 + 2]};
            if (unit(d))
            {
                out[v * 3] = static_cast<float>(d[0]), out[v * 3 + 1] = static_cast<float>(d[1]), out[v * 3 + 2] = static_cast<float>(d[2]);
            }
        }
    }

    SurfaceHit surface_at(const DepthBuffer& depth, const View& view, const std::vector<Screen>& screen, const std::vector<float>& world,
                          const std::vector<uint32_t>& indices, float x, float y, const Topology* topology)
    {
        SurfaceHit hit;
        const uint32_t t = depth.triangle_at(x, y);
        if (t == kNoTriangle || static_cast<size_t>(t) * 3 + 2 >= indices.size())
        {
            return hit;
        }
        const uint32_t c[3] = {indices[t * 3], indices[t * 3 + 1], indices[t * 3 + 2]};
        for (const uint32_t v : c)
        {
            if (v >= screen.size() || static_cast<size_t>(v) * 3 + 2 >= world.size() || screen[v].depth < 1.0f)
            {
                return hit;
            }
        }
        const Screen &a = screen[c[0]], &b = screen[c[1]], &d = screen[c[2]];
        const double area = (static_cast<double>(b.x) - a.x) * (static_cast<double>(d.y) - a.y) - (static_cast<double>(b.y) - a.y) * (static_cast<double>(d.x) - a.x);
        if (std::fabs(area) < 1e-9)
        {
            return hit;
        }
        // screen-space barycentric weights at the cursor (clamped onto the triangle: the depth buffer is coarser
        // than the window, so the cursor can sit just outside the triangle its cell holds)
        double w[3];
        w[0] = ((static_cast<double>(b.x) - x) * (static_cast<double>(d.y) - y) - (static_cast<double>(b.y) - y) * (static_cast<double>(d.x) - x)) / area;
        w[1] = ((static_cast<double>(d.x) - x) * (static_cast<double>(a.y) - y) - (static_cast<double>(d.y) - y) * (static_cast<double>(a.x) - x)) / area;
        w[2] = 1.0 - w[0] - w[1];
        double total = 0.0;
        for (double& k : w)
        {
            k = std::max(k, 0.0);
            total += k;
        }
        if (total <= 1e-12)
        {
            w[0] = w[1] = w[2] = 1.0 / 3.0;
            total = 1.0;
        }
        // perspective-correct: weights over depth, normalised
        const double z[3] = {a.depth, b.depth, d.depth};
        double pw[3], ptotal = 0.0;
        for (int k = 0; k < 3; ++k)
        {
            pw[k] = w[k] / total / z[k];
            ptotal += pw[k];
        }
        for (int k = 0; k < 3; ++k)
        {
            hit.weights[k] = pw[k] / ptotal;
        }
        hit.depth = static_cast<float>(1.0 / ptotal);
        for (int i = 0; i < 3; ++i)
        {
            hit.point[i] = 0.0;
            for (int k = 0; k < 3; ++k)
            {
                hit.point[i] += hit.weights[k] * world[c[k] * 3 + i];
            }
        }
        face(world, indices, t, hit.face_normal);
        if (!unit(hit.face_normal))
        {
            return hit;
        }
        // toward the camera
        const double to_cam[3] = {view.location[0] - hit.point[0], view.location[1] - hit.point[1], view.location[2] - hit.point[2]};
        const double facing = hit.face_normal[0] * to_cam[0] + hit.face_normal[1] * to_cam[1] + hit.face_normal[2] * to_cam[2];
        if (facing < 0.0)
        {
            for (double& k : hit.face_normal)
            {
                k = -k;
            }
        }
        std::copy(hit.face_normal, hit.face_normal + 3, hit.normal);
        if (topology && topology->vertex_count() * 3 <= world.size())
        {
            double s[3] = {0, 0, 0};
            bool any = false;
            for (int k = 0; k < 3; ++k)
            {
                double n[3];
                if (topology->normal(topology->group_of(c[k]), world, indices, n))
                {
                    const double sign = n[0] * hit.face_normal[0] + n[1] * hit.face_normal[1] + n[2] * hit.face_normal[2] < 0.0 ? -1.0 : 1.0;
                    for (int i = 0; i < 3; ++i)
                    {
                        s[i] += hit.weights[k] * n[i] * sign;
                    }
                    any = true;
                }
            }
            if (any && unit(s))
            {
                std::copy(s, s + 3, hit.normal);
            }
        }
        hit.triangle = t;
        hit.ok = true;
        return hit;
    }
} // namespace uuepbs::mesh
