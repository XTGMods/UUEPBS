// UUEPBS - skeletal mesh LOD decoding, skinning and projection (see mesh_data.hpp)
#include "mesh_data.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace uuepbs::mesh
{
    namespace
    {
        constexpr double kPi = 3.14159265358979323846;

        uint32_t read_index(const uint8_t* p, int bytes)
        {
            if (bytes == 1)
            {
                return p[0];
            }
            uint16_t v;
            std::memcpy(&v, p, 2);
            return v;
        }
    } // namespace

    std::string WeightFormat::describe() const
    {
        std::string s = variable ? "variable influences" : std::to_string(influences) + " influences";
        s += ", " + std::to_string(index_bytes * 8) + " bit bone indices, " + std::to_string(weight_bytes * 8) + " bit weights";
        return s;
    }

    float Lod::weight_of(size_t vertex, uint16_t bone) const
    {
        if (vertex + 1 >= first.size())
        {
            return 0.0f;
        }
        float w = 0.0f;
        for (uint32_t i = first[vertex]; i < first[vertex + 1]; ++i)
        {
            if (influences[i].bone == bone)
            {
                w += influences[i].weight;
            }
        }
        return w;
    }

    int Lod::section_of(size_t vertex) const
    {
        for (size_t s = 0; s < sections.size(); ++s)
        {
            if (vertex >= sections[s].base_vertex && vertex < static_cast<size_t>(sections[s].base_vertex) + sections[s].num_vertices)
            {
                return static_cast<int>(s);
            }
        }
        return -1;
    }

    uint32_t section_vertices(const std::vector<Section>& sections)
    {
        uint64_t next = 0;
        for (const Section& s : sections)
        {
            if (s.base_vertex != next)
            {
                return 0;
            }
            next += s.num_vertices;
        }
        return next > 0xFFFFFFFFull ? 0 : static_cast<uint32_t>(next);
    }

    uint32_t section_triangles(const std::vector<Section>& sections)
    {
        uint64_t sum = 0;
        for (const Section& s : sections)
        {
            sum = std::max<uint64_t>(sum, static_cast<uint64_t>(s.base_index) / 3 + s.num_triangles);
        }
        return sum > 0xFFFFFFFFull ? 0 : static_cast<uint32_t>(sum);
    }

    bool plausible_positions(const float* xyz, size_t vertices, std::string* why)
    {
        auto fail = [&](const char* text) {
            if (why)
            {
                *why = text;
            }
            return false;
        };
        if (!xyz || vertices < 3)
        {
            return fail("too few vertices");
        }
        size_t sane = 0, zero = 0;
        double lo[3] = {1e30, 1e30, 1e30}, hi[3] = {-1e30, -1e30, -1e30};
        for (size_t i = 0; i < vertices * 3; ++i)
        {
            const float v = xyz[i];
            if (!std::isfinite(v))
            {
                continue;
            }
            const float a = std::fabs(v);
            if (a == 0.0f)
            {
                ++zero;
            }
            if (a == 0.0f || (a > 1.0e-6f && a < 1.0e5f))
            {
                ++sane;
                lo[i % 3] = std::min(lo[i % 3], static_cast<double>(v));
                hi[i % 3] = std::max(hi[i % 3], static_cast<double>(v));
            }
        }
        if (sane < vertices * 3 * 99 / 100)
        {
            return fail("values do not look like positions (not finite or out of range)");
        }
        if (zero > vertices * 3 * 9 / 10)
        {
            return fail("almost every value is zero");
        }
        const double dx = hi[0] - lo[0], dy = hi[1] - lo[1], dz = hi[2] - lo[2];
        const double diag = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (!(diag > 1.0 && diag < 1.0e5))
        {
            return fail("bounding box is not body sized (1 cm .. 1 km)");
        }
        return true;
    }

    double check_indices(const uint8_t* data, size_t bytes, int index_size, const std::vector<Section>& sections, uint32_t vertices,
                         std::vector<uint32_t>& out)
    {
        out.clear();
        if (!data || (index_size != 2 && index_size != 4) || bytes < static_cast<size_t>(index_size) * 3)
        {
            return 0.0;
        }
        const size_t count = bytes / static_cast<size_t>(index_size);
        out.resize(count);
        for (size_t i = 0; i < count; ++i)
        {
            if (index_size == 2)
            {
                uint16_t v;
                std::memcpy(&v, data + i * 2, 2);
                out[i] = v;
            }
            else
            {
                std::memcpy(&out[i], data + i * 4, 4);
            }
        }
        size_t good = 0, total = 0;
        for (const Section& s : sections)
        {
            const uint64_t lo = s.base_vertex, hi = static_cast<uint64_t>(s.base_vertex) + s.num_vertices;
            for (uint32_t t = 0; t < s.num_triangles; ++t)
            {
                const size_t at = static_cast<size_t>(s.base_index) + static_cast<size_t>(t) * 3;
                ++total;
                if (at + 2 >= count)
                {
                    continue;
                }
                bool ok = true;
                for (int k = 0; k < 3; ++k)
                {
                    const uint32_t v = out[at + k];
                    ok = ok && v < vertices && v >= lo && v < hi;
                }
                good += ok ? 1 : 0;
            }
        }
        if (sections.empty())
        {
            for (size_t i = 0; i + 2 < count; i += 3)
            {
                ++total;
                good += (out[i] < vertices && out[i + 1] < vertices && out[i + 2] < vertices) ? 1 : 0;
            }
        }
        return total ? static_cast<double>(good) / static_cast<double>(total) : 0.0;
    }

    namespace
    {
        // One vertex's influences at `p`: `count` indices of `ib` bytes, then `count` weights of `wb` bytes.
        // Returns false when they are not a normalised influence list into `bone_map`.
        bool influences_at(const uint8_t* p, int count, int ib, int wb, const std::vector<uint16_t>& bone_map, std::vector<Influence>& out)
        {
            const uint32_t full = wb == 1 ? 255u : 65535u;
            uint32_t sum = 0;
            const size_t start = out.size();
            for (int k = 0; k < count; ++k)
            {
                const uint32_t w = read_index(p + static_cast<size_t>(count) * ib + static_cast<size_t>(k) * wb, wb);
                if (w == 0)
                {
                    continue;
                }
                const uint32_t local = read_index(p + static_cast<size_t>(k) * ib, ib);
                if (local >= bone_map.size())
                {
                    out.resize(start);
                    return false;
                }
                const uint16_t bone = bone_map[local];
                for (size_t i = start; i < out.size(); ++i)
                {
                    if (out[i].bone == bone)
                    {
                        out.resize(start); // an encoder never lists one bone twice: a misread of another format
                        return false;
                    }
                }
                sum += w;
                out.push_back({bone, static_cast<float>(w) / static_cast<float>(full)});
            }
            // the engine stores weights renormalised to exactly full; allow a rounding step or two
            if (sum + 2 < full || sum > full + 2)
            {
                out.resize(start);
                return false;
            }
            return true;
        }

        struct Trial
        {
            WeightFormat format;
            double valid{};
            double sorted{}; // share of vertices whose weights come largest first (how the engine stores them)
            std::vector<uint32_t> first;
            std::vector<Influence> influences;
        };

        void run_trial(Trial& t, const uint8_t* data, size_t bytes, const uint32_t* lookup, const Lod& lod)
        {
            const size_t n = lod.vertex_count();
            const int ib = t.format.index_bytes, wb = t.format.weight_bytes;
            const size_t stride = static_cast<size_t>(t.format.influences) * static_cast<size_t>(ib + wb);
            t.first.assign(n + 1, 0);
            t.influences.clear();
            t.influences.reserve(n * 4);
            size_t good = 0, ordered = 0;
            static const std::vector<uint16_t> kNone;
            int section = -1;
            for (size_t v = 0; v < n; ++v)
            {
                t.first[v] = static_cast<uint32_t>(t.influences.size());
                if (section < 0 || v < lod.sections[section].base_vertex ||
                    v >= static_cast<size_t>(lod.sections[section].base_vertex) + lod.sections[section].num_vertices)
                {
                    section = lod.section_of(v);
                }
                const std::vector<uint16_t>& map = section >= 0 ? lod.sections[section].bone_map : kNone;
                size_t offset = 0;
                int count = t.format.influences;
                if (t.format.variable)
                {
                    offset = lookup[v] >> 8;
                    count = static_cast<int>(lookup[v] & 0xFF);
                    if (count < 1 || count > kMaxInfluences)
                    {
                        continue;
                    }
                }
                else
                {
                    offset = v * stride;
                }
                const size_t need = static_cast<size_t>(count) * static_cast<size_t>(ib + wb);
                if (offset + need > bytes)
                {
                    continue;
                }
                const size_t before = t.influences.size();
                if (influences_at(data + offset, count, ib, wb, map, t.influences))
                {
                    ++good;
                    bool down = true;
                    for (size_t i = before + 1; i < t.influences.size(); ++i)
                    {
                        down = down && t.influences[i].weight <= t.influences[i - 1].weight;
                    }
                    ordered += down ? 1 : 0;
                }
            }
            t.first[n] = static_cast<uint32_t>(t.influences.size());
            t.valid = n ? static_cast<double>(good) / static_cast<double>(n) : 0.0;
            t.sorted = n ? static_cast<double>(ordered) / static_cast<double>(n) : 0.0;
        }
    } // namespace

    WeightDecode decode_weights(const uint8_t* data, size_t bytes, const uint8_t* lookup, size_t lookup_bytes, Lod& lod)
    {
        WeightDecode result;
        const size_t n = lod.vertex_count();
        if (!data || n == 0 || lod.sections.empty())
        {
            result.text = "no weight data or no sections";
            return result;
        }
        std::vector<Trial> trials;
        const int ibs[2] = {1, 2}, wbs[2] = {1, 2};
        if (bytes % n == 0)
        {
            const size_t stride = bytes / n;
            for (int ib : ibs)
            {
                for (int wb : wbs)
                {
                    if (stride % static_cast<size_t>(ib + wb) == 0)
                    {
                        const size_t m = stride / static_cast<size_t>(ib + wb);
                        if (m >= 1 && m <= static_cast<size_t>(kMaxInfluences))
                        {
                            Trial t;
                            t.format = {false, ib, wb, static_cast<int>(m)};
                            trials.push_back(std::move(t));
                        }
                    }
                }
            }
        }
        std::vector<uint32_t> table;
        if (lookup && lookup_bytes >= n * 4)
        {
            table.resize(n);
            std::memcpy(table.data(), lookup, n * 4);
            for (int ib : ibs)
            {
                for (int wb : wbs)
                {
                    Trial t;
                    t.format = {true, ib, wb, 0};
                    trials.push_back(std::move(t));
                }
            }
        }
        int max_inf = 0;
        for (const Section& s : lod.sections)
        {
            max_inf = std::max(max_inf, s.max_influences);
        }
        // Several formats can read the same bytes without error (24 bytes a vertex: 8 x 16 bit indices + 8 weights,
        // or 12 x 8 bit + 12). The best one checks out on the most vertices; among equals, the one that stores
        // weights largest first like the engine, then the one with the sections' influence count, then fixed.
        const auto rank = [&](const Trial& t) {
            return std::tuple{std::round(t.valid * 200.0), std::round(t.sorted * 100.0), !t.format.variable && t.format.influences == max_inf,
                              !t.format.variable};
        };
        Trial* best = nullptr;
        for (Trial& t : trials)
        {
            run_trial(t, data, bytes, t.format.variable ? table.data() : nullptr, lod);
            char share[32];
            std::snprintf(share, sizeof(share), ": %.1f%%", t.valid * 100.0);
            result.text += (result.text.empty() ? "" : "; ") + t.format.describe() + share;
            if (!best || rank(t) > rank(*best))
            {
                best = &t;
            }
        }
        if (!best)
        {
            result.text = "size " + std::to_string(bytes) + " fits no weight format for " + std::to_string(n) + " vertices";
            return result;
        }
        result.format = best->format;
        result.valid = best->valid;
        result.ok = best->valid >= 0.98;
        if (result.ok)
        {
            lod.format = best->format;
            lod.first = std::move(best->first);
            lod.influences = std::move(best->influences);
        }
        return result;
    }

    std::vector<uint32_t> unique_edges(const std::vector<uint32_t>& indices)
    {
        std::unordered_set<uint64_t> seen;
        seen.reserve(indices.size());
        std::vector<uint32_t> out;
        out.reserve(indices.size());
        for (size_t t = 0; t + 2 < indices.size(); t += 3)
        {
            for (int k = 0; k < 3; ++k)
            {
                uint32_t a = indices[t + k], b = indices[t + (k + 1) % 3];
                if (a == b)
                {
                    continue;
                }
                if (a > b)
                {
                    std::swap(a, b);
                }
                if (seen.insert((static_cast<uint64_t>(a) << 32) | b).second)
                {
                    out.push_back(a);
                    out.push_back(b);
                }
            }
        }
        return out;
    }

    Mat to_matrix(const Xform& t)
    {
        const double x = t.rot[0], y = t.rot[1], z = t.rot[2], w = t.rot[3];
        const double x2 = x + x, y2 = y + y, z2 = z + z;
        const double xx2 = x * x2, yy2 = y * y2, zz2 = z * z2;
        const double yz2 = y * z2, wx2 = w * x2, xy2 = x * y2, wz2 = w * z2, xz2 = x * z2, wy2 = w * y2;
        Mat m;
        m.m[0][0] = (1.0 - (yy2 + zz2)) * t.scl[0];
        m.m[0][1] = (xy2 + wz2) * t.scl[0];
        m.m[0][2] = (xz2 - wy2) * t.scl[0];
        m.m[1][0] = (xy2 - wz2) * t.scl[1];
        m.m[1][1] = (1.0 - (xx2 + zz2)) * t.scl[1];
        m.m[1][2] = (yz2 + wx2) * t.scl[1];
        m.m[2][0] = (xz2 + wy2) * t.scl[2];
        m.m[2][1] = (yz2 - wx2) * t.scl[2];
        m.m[2][2] = (1.0 - (xx2 + yy2)) * t.scl[2];
        m.m[3][0] = t.pos[0];
        m.m[3][1] = t.pos[1];
        m.m[3][2] = t.pos[2];
        return m;
    }

    Mat mul(const Mat& a, const Mat& b)
    {
        Mat c;
        for (int i = 0; i < 4; ++i)
        {
            for (int j = 0; j < 3; ++j)
            {
                c.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j] + (i == 3 ? b.m[3][j] : 0.0);
            }
        }
        return c;
    }

    Mat inverse(const Mat& a)
    {
        const double(&m)[4][3] = a.m;
        const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                           m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        Mat r;
        if (std::fabs(det) < 1e-20)
        {
            return r;
        }
        const double id = 1.0 / det;
        r.m[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) * id;
        r.m[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * id;
        r.m[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * id;
        r.m[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) * id;
        r.m[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * id;
        r.m[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * id;
        r.m[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) * id;
        r.m[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * id;
        r.m[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * id;
        for (int j = 0; j < 3; ++j)
        {
            r.m[3][j] = -(m[3][0] * r.m[0][j] + m[3][1] * r.m[1][j] + m[3][2] * r.m[2][j]);
        }
        return r;
    }

    void apply(const Mat& a, const double in[3], double out[3])
    {
        for (int j = 0; j < 3; ++j)
        {
            out[j] = in[0] * a.m[0][j] + in[1] * a.m[1][j] + in[2] * a.m[2][j] + a.m[3][j];
        }
    }

    std::vector<Mat> reference_component_space(const std::vector<Xform>& local, const std::vector<int32_t>& parents)
    {
        std::vector<Mat> out(local.size());
        for (size_t i = 0; i < local.size(); ++i)
        {
            const Mat l = to_matrix(local[i]);
            const int32_t p = i < parents.size() ? parents[i] : -1;
            out[i] = (p >= 0 && static_cast<size_t>(p) < i) ? mul(l, out[static_cast<size_t>(p)]) : l;
        }
        return out;
    }

    void skin(const Lod& lod, const std::vector<Mat>& bind_inverse, const std::vector<Mat>& pose, const Mat& to_world, std::vector<float>& out)
    {
        const size_t n = lod.vertex_count();
        out.resize(n * 3);
        const size_t bones = std::min(bind_inverse.size(), pose.size());
        std::vector<Mat> skinning(bones);
        for (size_t b = 0; b < bones; ++b)
        {
            skinning[b] = mul(mul(bind_inverse[b], pose[b]), to_world);
        }
        const bool weighted = lod.first.size() == n + 1;
        for (size_t v = 0; v < n; ++v)
        {
            const double p[3] = {lod.positions[v * 3], lod.positions[v * 3 + 1], lod.positions[v * 3 + 2]};
            double acc[3] = {0, 0, 0};
            double total = 0.0;
            if (weighted)
            {
                for (uint32_t i = lod.first[v]; i < lod.first[v + 1]; ++i)
                {
                    const Influence& f = lod.influences[i];
                    if (f.bone >= bones)
                    {
                        continue;
                    }
                    double q[3];
                    apply(skinning[f.bone], p, q);
                    acc[0] += q[0] * f.weight;
                    acc[1] += q[1] * f.weight;
                    acc[2] += q[2] * f.weight;
                    total += f.weight;
                }
            }
            if (total > 1e-6)
            {
                for (int k = 0; k < 3; ++k)
                {
                    out[v * 3 + k] = static_cast<float>(acc[k] / total);
                }
            }
            else
            {
                double q[3];
                apply(to_world, p, q); // no usable weights: rest pose where the component is
                for (int k = 0; k < 3; ++k)
                {
                    out[v * 3 + k] = static_cast<float>(q[k]);
                }
            }
        }
    }

    void project(const View& view, const std::vector<float>& world, std::vector<Screen>& out)
    {
        const size_t n = world.size() / 3;
        out.resize(n);
        const double d2r = kPi / 180.0;
        const double sp = std::sin(view.rotation[0] * d2r), cp = std::cos(view.rotation[0] * d2r);
        const double sy = std::sin(view.rotation[1] * d2r), cy = std::cos(view.rotation[1] * d2r);
        const double sr = std::sin(view.rotation[2] * d2r), cr = std::cos(view.rotation[2] * d2r);
        // FRotationMatrix axes: X forward, Y right, Z up
        const double fx = cp * cy, fy = cp * sy, fz = sp;
        const double rx = sr * sp * cy - cr * sy, ry = sr * sp * sy + cr * cy, rz = -sr * cp;
        const double ux = -(cr * sp * cy + sr * sy), uy = cy * sr - cr * sp * sy, uz = cr * cp;
        const double w = view.width, h = view.height;
        const double aspect = h > 0 ? w / h : 1.0;
        const double t = std::tan(std::clamp(view.fov, 1.0, 170.0) * 0.5 * d2r);
        for (size_t i = 0; i < n; ++i)
        {
            const double dx = world[i * 3] - view.location[0], dy = world[i * 3 + 1] - view.location[1], dz = world[i * 3 + 2] - view.location[2];
            const double f = dx * fx + dy * fy + dz * fz;
            Screen& s = out[i];
            s.depth = static_cast<float>(f);
            if (f < 1.0)
            {
                s.x = s.y = -1e6f;
                continue;
            }
            const double r = dx * rx + dy * ry + dz * rz;
            const double u = dx * ux + dy * uy + dz * uz;
            const double xn = r / (f * t), yn = u * aspect / (f * t);
            s.x = static_cast<float>((1.0 + xn) * 0.5 * w);
            s.y = static_cast<float>((1.0 - yn) * 0.5 * h);
        }
    }

    void DepthBuffer::resize(int width, int height, float scale)
    {
        m_scale = std::clamp(scale, 0.1f, 1.0f);
        m_w = std::max(1, static_cast<int>(width * m_scale));
        m_h = std::max(1, static_cast<int>(height * m_scale));
        m_depth.assign(static_cast<size_t>(m_w) * m_h, 1e30f);
        m_tri.assign(m_depth.size(), kNoTriangle);
    }

    void DepthBuffer::clear()
    {
        std::fill(m_depth.begin(), m_depth.end(), 1e30f);
        std::fill(m_tri.begin(), m_tri.end(), kNoTriangle);
    }

    uint32_t DepthBuffer::triangle_at(float x, float y) const
    {
        const int cx = static_cast<int>(x * m_scale), cy = static_cast<int>(y * m_scale);
        if (cx < 0 || cy < 0 || cx >= m_w || cy >= m_h || m_tri.empty())
        {
            return kNoTriangle;
        }
        return m_tri[static_cast<size_t>(cy) * m_w + cx];
    }

    void DepthBuffer::triangles(const std::vector<Screen>& pts, const std::vector<uint32_t>& indices)
    {
        for (size_t t = 0; t + 2 < indices.size(); t += 3)
        {
            const uint32_t ia = indices[t], ib = indices[t + 1], ic = indices[t + 2];
            if (ia >= pts.size() || ib >= pts.size() || ic >= pts.size())
            {
                continue;
            }
            const Screen &a = pts[ia], &b = pts[ib], &c = pts[ic];
            if (a.depth < 1.0f || b.depth < 1.0f || c.depth < 1.0f)
            {
                continue;
            }
            const float ax = a.x * m_scale, ay = a.y * m_scale, bx = b.x * m_scale, by = b.y * m_scale, cx = c.x * m_scale, cy = c.y * m_scale;
            const float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
            if (std::fabs(area) < 1e-6f)
            {
                continue;
            }
            const int x0 = std::max(0, static_cast<int>(std::floor(std::min({ax, bx, cx}))));
            const int x1 = std::min(m_w - 1, static_cast<int>(std::ceil(std::max({ax, bx, cx}))));
            const int y0 = std::max(0, static_cast<int>(std::floor(std::min({ay, by, cy}))));
            const int y1 = std::min(m_h - 1, static_cast<int>(std::ceil(std::max({ay, by, cy}))));
            if (x0 > x1 || y0 > y1)
            {
                continue;
            }
            // perspective-correct: interpolate 1/depth
            const float za = 1.0f / a.depth, zb = 1.0f / b.depth, zc = 1.0f / c.depth;
            const float inv = 1.0f / area;
            for (int y = y0; y <= y1; ++y)
            {
                const float py = y + 0.5f;
                for (int x = x0; x <= x1; ++x)
                {
                    const float px = x + 0.5f;
                    float w0 = ((bx - px) * (cy - py) - (by - py) * (cx - px)) * inv;
                    float w1 = ((cx - px) * (ay - py) - (cy - py) * (ax - px)) * inv;
                    float w2 = 1.0f - w0 - w1;
                    if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f)
                    {
                        continue;
                    }
                    const float z = 1.0f / (w0 * za + w1 * zb + w2 * zc);
                    const size_t at = static_cast<size_t>(y) * m_w + x;
                    if (z < m_depth[at])
                    {
                        m_depth[at] = z;
                        m_tri[at] = static_cast<uint32_t>(t / 3);
                    }
                }
            }
        }
    }

    bool DepthBuffer::visible(const Screen& p) const
    {
        if (p.depth < 1.0f || m_depth.empty())
        {
            return false;
        }
        const int x = static_cast<int>(p.x * m_scale), y = static_cast<int>(p.y * m_scale);
        if (x < 0 || y < 0 || x >= m_w || y >= m_h)
        {
            return false;
        }
        const float here = m_depth[static_cast<size_t>(y) * m_w + x];
        if (here >= 1e29f)
        {
            return true; // no triangle covers this cell (silhouette): nothing can hide it
        }
        return p.depth <= here * 1.02f + 2.0f;
    }

    std::vector<uint32_t> brush(const std::vector<Screen>& pts, const std::vector<uint8_t>& visible, float x, float y, float radius)
    {
        std::vector<uint32_t> hit;
        const float r2 = radius * radius;
        for (size_t i = 0; i < pts.size(); ++i)
        {
            if (pts[i].depth < 1.0f || (!visible.empty() && (i >= visible.size() || !visible[i])))
            {
                continue;
            }
            const float dx = pts[i].x - x, dy = pts[i].y - y;
            if (dx * dx + dy * dy <= r2)
            {
                hit.push_back(static_cast<uint32_t>(i));
            }
        }
        return hit;
    }

    uint32_t weight_color(float w, float alpha)
    {
        w = std::clamp(w, 0.0f, 1.0f);
        alpha = std::clamp(alpha, 0.0f, 1.0f);
        // blue -> cyan -> green -> yellow -> red (Blender's weight paint ramp)
        float r, g, b;
        if (w < 0.25f)
        {
            r = 0.0f, g = w / 0.25f, b = 1.0f;
        }
        else if (w < 0.5f)
        {
            r = 0.0f, g = 1.0f, b = 1.0f - (w - 0.25f) / 0.25f;
        }
        else if (w < 0.75f)
        {
            r = (w - 0.5f) / 0.25f, g = 1.0f, b = 0.0f;
        }
        else
        {
            r = 1.0f, g = 1.0f - (w - 0.75f) / 0.25f, b = 0.0f;
        }
        const auto byte = [&](float c) { return static_cast<uint32_t>(std::lround(c * alpha * 255.0f)); };
        return (static_cast<uint32_t>(std::lround(alpha * 255.0f)) << 24) | (byte(r) << 16) | (byte(g) << 8) | byte(b);
    }

    std::vector<BoneShare> selection_bones(const Lod& lod, const std::vector<uint8_t>& selected)
    {
        std::vector<BoneShare> shares;
        const size_t n = std::min(selected.size(), lod.vertex_count());
        if (lod.first.size() != lod.vertex_count() + 1)
        {
            return shares;
        }
        std::vector<int> slot;
        for (size_t v = 0; v < n; ++v)
        {
            if (!selected[v])
            {
                continue;
            }
            for (uint32_t i = lod.first[v]; i < lod.first[v + 1]; ++i)
            {
                const Influence& f = lod.influences[i];
                if (f.bone >= slot.size())
                {
                    slot.resize(static_cast<size_t>(f.bone) + 1, -1);
                }
                if (slot[f.bone] < 0)
                {
                    slot[f.bone] = static_cast<int>(shares.size());
                    shares.push_back({f.bone, 0.0, 0});
                }
                BoneShare& s = shares[static_cast<size_t>(slot[f.bone])];
                s.weight += f.weight;
                s.vertices += 1;
            }
        }
        std::sort(shares.begin(), shares.end(), [](const BoneShare& a, const BoneShare& b) { return a.weight > b.weight; });
        return shares;
    }

    std::vector<int32_t> map_bones(const std::vector<std::string>& follower, const std::vector<std::string>& leader)
    {
        const auto lower = [](std::string t) {
            for (char& c : t)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return t;
        };
        std::unordered_map<std::string, int32_t> index;
        for (size_t i = 0; i < leader.size(); ++i)
        {
            index.emplace(lower(leader[i]), static_cast<int32_t>(i)); // the first of two same names wins
        }
        std::vector<int32_t> map(follower.size(), -1);
        for (size_t i = 0; i < follower.size(); ++i)
        {
            if (const auto it = index.find(lower(follower[i])); it != index.end())
            {
                map[i] = it->second;
            }
        }
        return map;
    }

    size_t follow_pose(const std::vector<int32_t>& map, const std::vector<int32_t>& parents, const std::vector<Mat>& bind_inverse,
                       const std::vector<Mat>& leader_pose, std::vector<Mat>& out)
    {
        const size_t n = map.size();
        out.assign(n, Mat{});
        size_t mapped = 0;
        for (size_t b = 0; b < n; ++b)
        {
            const int32_t l = map[b];
            if (l >= 0 && static_cast<size_t>(l) < leader_pose.size())
            {
                out[b] = leader_pose[static_cast<size_t>(l)];
                ++mapped;
                continue;
            }
            const bool have_bind = bind_inverse.size() == n;
            const Mat bind = have_bind ? inverse(bind_inverse[b]) : Mat{}; // reference pose, component space
            const int32_t p = b < parents.size() ? parents[b] : -1;
            if (p >= 0 && static_cast<size_t>(p) < b && have_bind)
            {
                // reference offset to the parent, carried by the parent's posed transform
                out[b] = mul(mul(bind, bind_inverse[static_cast<size_t>(p)]), out[static_cast<size_t>(p)]);
            }
            else if (p >= 0 && static_cast<size_t>(p) < b)
            {
                out[b] = out[static_cast<size_t>(p)]; // no bind offset known: ride on the parent
            }
            else
            {
                out[b] = bind;
            }
        }
        return mapped;
    }
} // namespace uuepbs::mesh
