// UUEPBS - Real-time 3D Model Sculptor: transforms of selected vertices and their undo (mesh_sculpt.hpp)
#include "mesh_sculpt.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace uuepbs::mesh
{
    namespace
    {
        constexpr double kPi = 3.14159265358979323846;

        bool same(const float a[3], const float b[3], float epsilon)
        {
            return std::fabs(a[0] - b[0]) <= epsilon && std::fabs(a[1] - b[1]) <= epsilon && std::fabs(a[2] - b[2]) <= epsilon;
        }
    } // namespace

    std::vector<Mat> skinning_matrices(const std::vector<Mat>& bind_inverse, const std::vector<Mat>& pose)
    {
        const size_t bones = std::min(bind_inverse.size(), pose.size());
        std::vector<Mat> out(bones);
        for (size_t b = 0; b < bones; ++b)
        {
            out[b] = mul(bind_inverse[b], pose[b]);
        }
        return out;
    }

    Mat vertex_matrix(const Lod& lod, const std::vector<Mat>& skinning, size_t v, const Mat& to_world)
    {
        if (lod.first.size() != lod.vertex_count() + 1 || v >= lod.vertex_count())
        {
            return to_world;
        }
        Mat acc;
        for (auto& row : acc.m)
        {
            row[0] = row[1] = row[2] = 0.0;
        }
        double total = 0.0;
        for (uint32_t i = lod.first[v]; i < lod.first[v + 1]; ++i)
        {
            const Influence& f = lod.influences[i];
            if (f.bone >= skinning.size())
            {
                continue;
            }
            for (int r = 0; r < 4; ++r)
            {
                for (int c = 0; c < 3; ++c)
                {
                    acc.m[r][c] += skinning[f.bone].m[r][c] * f.weight;
                }
            }
            total += f.weight;
        }
        if (total <= 1e-6)
        {
            return to_world;
        }
        for (auto& row : acc.m)
        {
            for (double& x : row)
            {
                x /= total;
            }
        }
        return mul(acc, to_world);
    }

    Axes view_axes(const View& view)
    {
        const double d2r = kPi / 180.0;
        const double sp = std::sin(view.rotation[0] * d2r), cp = std::cos(view.rotation[0] * d2r);
        const double sy = std::sin(view.rotation[1] * d2r), cy = std::cos(view.rotation[1] * d2r);
        const double sr = std::sin(view.rotation[2] * d2r), cr = std::cos(view.rotation[2] * d2r);
        Axes a; // FRotationMatrix axes, as project() uses them
        a.forward[0] = cp * cy, a.forward[1] = cp * sy, a.forward[2] = sp;
        a.right[0] = sr * sp * cy - cr * sy, a.right[1] = sr * sp * sy + cr * cy, a.right[2] = -sr * cp;
        a.up[0] = -(cr * sp * cy + sr * sy), a.up[1] = cy * sr - cr * sp * sy, a.up[2] = cr * cp;
        return a;
    }

    double pixel_size(const View& view, double depth)
    {
        const double t = std::tan(std::clamp(view.fov, 1.0, 170.0) * 0.5 * kPi / 180.0);
        return view.width > 0 ? 2.0 * std::max(depth, 1.0) * t / view.width : 0.0; // the same both ways (project() keeps pixels square)
    }

    Mat translation(double x, double y, double z)
    {
        Mat m;
        m.m[3][0] = x, m.m[3][1] = y, m.m[3][2] = z;
        return m;
    }

    Mat rotation_about(const double pivot[3], const double axis[3], double radians)
    {
        double k[3] = {axis[0], axis[1], axis[2]};
        const double len = std::sqrt(k[0] * k[0] + k[1] * k[1] + k[2] * k[2]);
        if (len < 1e-12)
        {
            return Mat{};
        }
        for (double& x : k)
        {
            x /= len;
        }
        // Rodrigues, row vectors: v' = v cos + (k x v) sin + k (k . v)(1 - cos); row i of R is the image of e_i.
        // forward x right = up for the camera's axes, so a positive angle about forward turns right toward up.
        const double c = std::cos(radians), s = std::sin(radians), t = 1.0 - c;
        Mat r;
        for (int i = 0; i < 3; ++i)
        {
            for (int j = 0; j < 3; ++j)
            {
                r.m[i][j] = t * k[i] * k[j] + (i == j ? c : 0.0);
            }
        }
        const double cross[3][3] = {{0.0, k[2], -k[1]}, {-k[2], 0.0, k[0]}, {k[1], -k[0], 0.0}}; // row i: k x e_i
        for (int i = 0; i < 3; ++i)
        {
            for (int j = 0; j < 3; ++j)
            {
                r.m[i][j] += s * cross[i][j];
            }
        }
        return mul(mul(translation(-pivot[0], -pivot[1], -pivot[2]), r), translation(pivot[0], pivot[1], pivot[2]));
    }

    Mat scale_about(const double pivot[3], double factor)
    {
        Mat m;
        for (int i = 0; i < 3; ++i)
        {
            m.m[i][i] = factor;
            m.m[3][i] = pivot[i] * (1.0 - factor);
        }
        return m;
    }

    Mat scale_along(const double pivot[3], const double axis[3], double factor)
    {
        double a[3] = {axis[0], axis[1], axis[2]};
        const double len = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
        if (len < 1e-12)
        {
            return Mat{};
        }
        for (double& x : a)
        {
            x /= len;
        }
        Mat m;
        for (int i = 0; i < 3; ++i)
        {
            for (int j = 0; j < 3; ++j)
            {
                m.m[i][j] = (i == j ? 1.0 : 0.0) + (factor - 1.0) * a[i] * a[j];
            }
        }
        for (int j = 0; j < 3; ++j)
        {
            m.m[3][j] = pivot[j] - (pivot[0] * m.m[0][j] + pivot[1] * m.m[1][j] + pivot[2] * m.m[2][j]);
        }
        return m;
    }

    double screen_angle(double cx, double cy, double x, double y)
    {
        return std::atan2(-(y - cy), x - cx);
    }

    std::vector<Run> changed_runs(const std::vector<float>& want, const std::vector<float>& have, uint32_t gap, size_t most)
    {
        std::vector<Run> runs;
        const size_t n = std::min(want.size(), have.size()) / 3;
        for (size_t v = 0; v < n; ++v)
        {
            if (std::memcmp(&want[v * 3], &have[v * 3], 12) == 0)
            {
                continue;
            }
            const uint32_t at = static_cast<uint32_t>(v);
            if (!runs.empty() && at - (runs.back().first + runs.back().count) <= gap)
            {
                runs.back().count = at - runs.back().first + 1;
            }
            else
            {
                runs.push_back({at, 1});
            }
        }
        most = std::max<size_t>(most, 1);
        while (runs.size() > most)
        {
            // join the two runs with the smallest gap between them
            size_t best = 0;
            uint32_t best_gap = 0xFFFFFFFFu;
            for (size_t i = 0; i + 1 < runs.size(); ++i)
            {
                const uint32_t g = runs[i + 1].first - (runs[i].first + runs[i].count);
                if (g < best_gap)
                {
                    best_gap = g;
                    best = i;
                }
            }
            runs[best].count = runs[best + 1].first + runs[best + 1].count - runs[best].first;
            runs.erase(runs.begin() + static_cast<std::ptrdiff_t>(best) + 1);
        }
        return runs;
    }

    // ---- Sculpt -------------------------------------------------------------------------------------

    void Sculpt::reset(const std::vector<float>& rest)
    {
        m_rest = rest;
        m_now = rest;
        m_tool = Tool::None;
        m_verts.clear();
        m_undo.clear();
        m_redo.clear();
        m_stroking = false;
        m_stroke.clear();
        m_touched.clear();
    }

    void Sculpt::stroke_begin()
    {
        if (active())
        {
            cancel();
        }
        if (m_stroking)
        {
            stroke_end();
        }
        m_stroking = true;
        m_stroke.clear();
        m_touched.assign(vertex_count(), 0);
    }

    void Sculpt::stroke_set(uint32_t v, const float p[3])
    {
        if (!m_stroking || v >= vertex_count())
        {
            return;
        }
        if (m_touched[v] == 0)
        {
            Change c{v, {m_now[v * 3], m_now[v * 3 + 1], m_now[v * 3 + 2]}, {}};
            m_stroke.push_back(c);
            m_touched[v] = static_cast<uint32_t>(m_stroke.size());
        }
        std::copy(p, p + 3, m_now.begin() + v * 3);
    }

    void Sculpt::stroke_end()
    {
        if (!m_stroking)
        {
            return;
        }
        m_stroking = false;
        Step step;
        step.reserve(m_stroke.size());
        for (Change c : m_stroke)
        {
            std::copy(m_now.begin() + c.vertex * 3, m_now.begin() + c.vertex * 3 + 3, c.after);
            if (!same(c.before, c.after, 0.0f))
            {
                step.push_back(c);
            }
        }
        m_stroke.clear();
        m_touched.clear();
        push(std::move(step), false);
    }

    void Sculpt::stroke_cancel()
    {
        if (!m_stroking)
        {
            return;
        }
        for (const Change& c : m_stroke)
        {
            std::copy(c.before, c.before + 3, m_now.begin() + c.vertex * 3);
        }
        m_stroking = false;
        m_stroke.clear();
        m_touched.clear();
    }

    size_t Sculpt::moved(float epsilon) const
    {
        size_t n = 0;
        for (size_t v = 0; v + 2 < m_now.size() && v + 2 < m_rest.size(); v += 3)
        {
            n += same(&m_now[v], &m_rest[v], epsilon) ? 0 : 1;
        }
        return n;
    }

    bool Sculpt::begin_with(Tool tool, const std::vector<uint32_t>& vertices, const std::vector<Mat>& worlds, double pivot[3])
    {
        if (active())
        {
            cancel();
        }
        stroke_end();
        m_verts.clear();
        m_world.clear();
        m_inverse.clear();
        m_start.clear();
        double sum[3] = {0, 0, 0};
        for (size_t i = 0; i < vertices.size() && i < worlds.size(); ++i)
        {
            const uint32_t v = vertices[i];
            if (v >= vertex_count())
            {
                continue;
            }
            const double p[3] = {m_now[v * 3], m_now[v * 3 + 1], m_now[v * 3 + 2]};
            double w[3];
            apply(worlds[i], p, w);
            m_verts.push_back(v);
            m_world.insert(m_world.end(), w, w + 3);
            m_inverse.push_back(inverse(worlds[i]));
            m_start.insert(m_start.end(), m_now.begin() + v * 3, m_now.begin() + v * 3 + 3);
            for (int k = 0; k < 3; ++k)
            {
                sum[k] += w[k];
            }
        }
        if (m_verts.empty() || tool == Tool::None)
        {
            m_verts.clear();
            return false;
        }
        for (int k = 0; k < 3; ++k)
        {
            m_pivot[k] = sum[k] / static_cast<double>(m_verts.size());
            pivot[k] = m_pivot[k];
        }
        m_tool = tool;
        return true;
    }

    void Sculpt::transform(const Mat& m)
    {
        if (!active())
        {
            return;
        }
        for (size_t i = 0; i < m_verts.size(); ++i)
        {
            double w[3], p[3];
            apply(m, &m_world[i * 3], w);
            apply(m_inverse[i], w, p);
            const uint32_t v = m_verts[i];
            for (int k = 0; k < 3; ++k)
            {
                m_now[v * 3 + k] = static_cast<float>(p[k]);
            }
        }
    }

    void Sculpt::commit(bool merge)
    {
        if (!active())
        {
            return;
        }
        Step step;
        for (size_t i = 0; i < m_verts.size(); ++i)
        {
            const uint32_t v = m_verts[i];
            Change c{v, {m_start[i * 3], m_start[i * 3 + 1], m_start[i * 3 + 2]}, {m_now[v * 3], m_now[v * 3 + 1], m_now[v * 3 + 2]}};
            if (!same(c.before, c.after, 0.0f))
            {
                step.push_back(c);
            }
        }
        m_tool = Tool::None;
        m_verts.clear();
        push(std::move(step), merge);
    }

    void Sculpt::cancel()
    {
        for (size_t i = 0; i < m_verts.size(); ++i)
        {
            std::copy(m_start.begin() + i * 3, m_start.begin() + i * 3 + 3, m_now.begin() + m_verts[i] * 3);
        }
        m_tool = Tool::None;
        m_verts.clear();
    }

    void Sculpt::push(Step step, bool merge)
    {
        if (step.empty())
        {
            return;
        }
        m_redo.clear();
        if (merge && !m_undo.empty() && m_undo.back().size() == step.size())
        {
            Step& last = m_undo.back();
            bool match = true;
            for (size_t i = 0; i < step.size() && match; ++i)
            {
                match = last[i].vertex == step[i].vertex;
            }
            if (match)
            {
                for (size_t i = 0; i < step.size(); ++i)
                {
                    std::copy(step[i].after, step[i].after + 3, last[i].after);
                }
                return;
            }
        }
        m_undo.push_back(std::move(step));
        if (m_undo.size() > kUndoSteps)
        {
            m_undo.erase(m_undo.begin());
        }
    }

    void Sculpt::apply_step(const Step& s, bool forward)
    {
        for (const Change& c : s)
        {
            const float* p = forward ? c.after : c.before;
            if (c.vertex < vertex_count())
            {
                std::copy(p, p + 3, m_now.begin() + c.vertex * 3);
            }
        }
    }

    bool Sculpt::set_positions(const std::vector<float>& positions)
    {
        if (active())
        {
            cancel();
        }
        stroke_end();
        if (positions.size() != m_now.size())
        {
            return false;
        }
        Step step;
        for (size_t v = 0; v < vertex_count(); ++v)
        {
            if (!same(&m_now[v * 3], &positions[v * 3], 0.0f))
            {
                step.push_back({static_cast<uint32_t>(v),
                                {m_now[v * 3], m_now[v * 3 + 1], m_now[v * 3 + 2]},
                                {positions[v * 3], positions[v * 3 + 1], positions[v * 3 + 2]}});
            }
        }
        if (step.empty())
        {
            return false;
        }
        m_now = positions;
        push(std::move(step), false);
        return true;
    }

    bool Sculpt::clear()
    {
        return set_positions(m_rest);
    }

    bool Sculpt::undo()
    {
        if (active())
        {
            cancel();
            return true;
        }
        if (m_stroking)
        {
            stroke_cancel(); // Ctrl+Z during a stroke drops the stroke, as during a transform
            return true;
        }
        if (m_undo.empty())
        {
            return false;
        }
        apply_step(m_undo.back(), false);
        m_redo.push_back(std::move(m_undo.back()));
        m_undo.pop_back();
        return true;
    }

    bool Sculpt::redo()
    {
        if (active() || m_stroking || m_redo.empty())
        {
            return false;
        }
        apply_step(m_redo.back(), true);
        m_undo.push_back(std::move(m_redo.back()));
        m_redo.pop_back();
        return true;
    }
} // namespace uuepbs::mesh
