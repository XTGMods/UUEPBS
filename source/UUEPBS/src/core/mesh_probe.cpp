// UUEPBS - skeletal mesh render data finder (see mesh_probe.hpp)
#include "mesh_probe.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>

namespace uuepbs::mesh
{
    namespace
    {
        struct Arr
        {
            uintptr_t data;
            int32_t num;
            int32_t max;
        };

        std::string hex(uint64_t v)
        {
            char b[24];
            std::snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(v));
            return b;
        }

        bool plausible_ptr(uintptr_t p) { return p >= 0x10000 && p < 0x00007FFFFFFFFFFFull && (p & 7) == 0; }

        template <typename T>
        bool peek(Reader read, uintptr_t at, T& out)
        {
            return read(at, &out, sizeof(T));
        }

        bool peek_arr(Reader read, uintptr_t at, Arr& a, int32_t max_num)
        {
            if (!peek(read, at, a))
            {
                return false;
            }
            return a.num >= 1 && a.num <= max_num && a.max >= a.num && a.max <= std::max(max_num * 4, 64) && plausible_ptr(a.data);
        }

        // ---- render sections ------------------------------------------------------------------------

        struct SectionLayout
        {
            uint32_t array{};  // offset of TArray<FSkelMeshRenderSection> in the LOD
            uint32_t stride{}; // sizeof(FSkelMeshRenderSection) (0 when there is one section)
            uint32_t base_vertex{}, num_vertices{}, bone_map{}, influences{};
            std::vector<Section> sections;
        };

        uint32_t u32_at(const std::vector<uint8_t>& b, size_t at)
        {
            uint32_t v = 0;
            if (at + 4 <= b.size())
            {
                std::memcpy(&v, b.data() + at, 4);
            }
            return v;
        }

        uint16_t u16_at(const std::vector<uint8_t>& b, size_t at)
        {
            uint16_t v = 0;
            if (at + 2 <= b.size())
            {
                std::memcpy(&v, b.data() + at, 2);
            }
            return v;
        }

        bool read_bone_map(Reader read, const std::vector<uint8_t>& raw, size_t at, int32_t bones, std::vector<uint16_t>& out)
        {
            Arr a{};
            if (at + sizeof(Arr) > raw.size())
            {
                return false;
            }
            std::memcpy(&a, raw.data() + at, sizeof(Arr));
            if (a.num < 1 || a.num > std::max(bones, 1) || a.max < a.num || !plausible_ptr(a.data))
            {
                return false;
            }
            out.resize(static_cast<size_t>(a.num));
            if (!read(a.data, out.data(), out.size() * 2))
            {
                return false;
            }
            for (uint16_t b : out)
            {
                if (b >= bones)
                {
                    return false;
                }
            }
            return true;
        }

        // Every way the LOD's section array can be read that the data agrees with.
        std::vector<SectionLayout> section_layouts(Reader read, uintptr_t lod, int32_t bones)
        {
            std::vector<SectionLayout> found;
            for (uint32_t array = 0; array <= 0x40; array += 8)
            {
                Arr a{};
                if (!peek_arr(read, lod + array, a, 256))
                {
                    continue;
                }
                const int32_t n = a.num;
                std::vector<uint32_t> strides;
                if (n == 1)
                {
                    strides.push_back(0);
                }
                else
                {
                    for (uint32_t s = 0x38; s <= 0x200; s += 8)
                    {
                        strides.push_back(s);
                    }
                }
                for (uint32_t stride : strides)
                {
                    const size_t span = n == 1 ? 0x100 : static_cast<size_t>(stride) * n;
                    std::vector<uint8_t> raw(span);
                    if (!read(a.data, raw.data(), raw.size()))
                    {
                        // a single section may sit at the end of a page: try a shorter read
                        if (n != 1)
                        {
                            continue;
                        }
                        raw.resize(0x60);
                        if (!read(a.data, raw.data(), raw.size()))
                        {
                            continue;
                        }
                    }
                    const size_t st = n == 1 ? 0 : stride;
                    // +0 material (u16), +4 first index, +8 triangles: the same since UE 4.2x
                    bool ok = true;
                    uint64_t index_end = 0;
                    for (int32_t i = 0; i < n && ok; ++i)
                    {
                        const uint32_t mat = u16_at(raw, i * st);
                        const uint32_t bi = u32_at(raw, i * st + 4), nt = u32_at(raw, i * st + 8);
                        ok = mat < 1024 && nt > 0 && nt < 8000000 && bi == index_end;
                        index_end = static_cast<uint64_t>(bi) + static_cast<uint64_t>(nt) * 3;
                    }
                    if (!ok)
                    {
                        continue;
                    }
                    const size_t field_end = n == 1 ? raw.size() : stride;
                    for (uint32_t bv = 0x0C; bv <= 0x20; bv += 4)
                    {
                        if (u32_at(raw, bv) != 0)
                        {
                            continue;
                        }
                        for (uint32_t nv = 0x10; nv + 4 <= field_end && nv <= 0x100; nv += 4)
                        {
                            if (nv == bv)
                            {
                                continue;
                            }
                            bool chain = true;
                            uint64_t next = 0;
                            for (int32_t i = 0; i < n && chain; ++i)
                            {
                                const uint32_t b = u32_at(raw, i * st + bv), v = u32_at(raw, i * st + nv);
                                chain = b == next && v >= 3 && v < 4000000;
                                next = static_cast<uint64_t>(b) + v;
                            }
                            if (!chain)
                            {
                                continue;
                            }
                            for (uint32_t bm = 0x10; bm + sizeof(Arr) <= field_end && bm <= 0x100; bm += 8)
                            {
                                if ((bm <= bv && bm + 16 > bv) || (bm <= nv && bm + 16 > nv))
                                {
                                    continue;
                                }
                                SectionLayout lay;
                                lay.array = array;
                                lay.stride = stride;
                                lay.base_vertex = bv;
                                lay.num_vertices = nv;
                                lay.bone_map = bm;
                                bool maps = true;
                                for (int32_t i = 0; i < n && maps; ++i)
                                {
                                    Section s;
                                    s.material = u16_at(raw, i * st);
                                    s.base_index = u32_at(raw, i * st + 4);
                                    s.num_triangles = u32_at(raw, i * st + 8);
                                    s.base_vertex = u32_at(raw, i * st + bv);
                                    s.num_vertices = u32_at(raw, i * st + nv);
                                    maps = read_bone_map(read, raw, i * st + bm, bones, s.bone_map);
                                    lay.sections.push_back(std::move(s));
                                }
                                if (!maps)
                                {
                                    continue;
                                }
                                // MaxBoneInfluences: an int32 1..12 next to the vertex count (UE: right after it)
                                for (const int32_t d : {4, -4, 8, -8, 12})
                                {
                                    const int64_t at = static_cast<int64_t>(nv) + d;
                                    if (at < 0 || static_cast<size_t>(at) + 4 > field_end || static_cast<uint32_t>(at) == bv)
                                    {
                                        continue;
                                    }
                                    bool all = true;
                                    for (int32_t i = 0; i < n && all; ++i)
                                    {
                                        const uint32_t m = u32_at(raw, i * st + static_cast<size_t>(at));
                                        all = m >= 1 && m <= kMaxInfluences;
                                    }
                                    if (all)
                                    {
                                        lay.influences = static_cast<uint32_t>(at);
                                        for (int32_t i = 0; i < n; ++i)
                                        {
                                            lay.sections[i].max_influences = static_cast<int32_t>(u32_at(raw, i * st + static_cast<size_t>(at)));
                                        }
                                        break;
                                    }
                                }
                                found.push_back(std::move(lay));
                            }
                        }
                    }
                    if (!found.empty() && n > 1)
                    {
                        return found; // the first stride the chains agree with
                    }
                }
                if (!found.empty())
                {
                    return found;
                }
            }
            return found;
        }

        // ---- RHI buffer candidates ------------------------------------------------------------------

        struct Candidate
        {
            uint32_t offset{}; // in the LOD
            uint32_t inner{};  // level 2: offset inside the object the LOD points at
            int level{1};
            uintptr_t rhi{};
            std::vector<uint32_t> header; // u32 values of its first bytes
        };

        std::vector<uint32_t> header_of(Reader read, uintptr_t obj)
        {
            uint32_t words[24]{};
            if (!read(obj, words, sizeof(words)))
            {
                return {};
            }
            return std::vector<uint32_t>(words + 2, words + 24); // skip the vtable
        }

        bool mentions(const Candidate& c, uint32_t size)
        {
            return size && std::find(c.header.begin(), c.header.end(), size) != c.header.end();
        }

        std::vector<Candidate> candidates(Reader read, uintptr_t lod)
        {
            std::vector<Candidate> out;
            std::set<uintptr_t> seen;
            uintptr_t raw[0x800 / 8]{};
            size_t words = std::size(raw);
            while (words > 8 && !read(lod, raw, words * 8))
            {
                words /= 2; // the LOD may sit near the end of a heap page
            }
            if (words <= 8)
            {
                return out;
            }
            for (size_t i = 0; i < words; ++i)
            {
                const uintptr_t p = raw[i];
                if (!plausible_ptr(p))
                {
                    continue;
                }
                if (seen.insert(p).second)
                {
                    Candidate c;
                    c.offset = static_cast<uint32_t>(i * 8);
                    c.rhi = p;
                    c.header = header_of(read, p);
                    if (!c.header.empty())
                    {
                        out.push_back(std::move(c));
                    }
                }
                uintptr_t inner[12]{};
                if (!read(p, inner, sizeof(inner)))
                {
                    continue;
                }
                for (size_t k = 1; k < std::size(inner); ++k)
                {
                    const uintptr_t q = inner[k];
                    if (!plausible_ptr(q) || !seen.insert(q).second)
                    {
                        continue;
                    }
                    Candidate c;
                    c.offset = static_cast<uint32_t>(i * 8);
                    c.inner = static_cast<uint32_t>(k * 8);
                    c.level = 2;
                    c.rhi = q;
                    c.header = header_of(read, q);
                    if (!c.header.empty())
                    {
                        out.push_back(std::move(c));
                    }
                }
            }
            return out;
        }

        std::string where(const Candidate& c)
        {
            return c.level == 1 ? "LOD+" + hex(c.offset) : "LOD+" + hex(c.offset) + "->+" + hex(c.inner);
        }

        // ---- RefBasesInvMatrix ----------------------------------------------------------------------

        std::vector<Mat> bind_inverse(Reader read, uintptr_t mesh, int32_t bones, std::string& report)
        {
            if (bones < 1)
            {
                return {};
            }
            for (uint32_t off = 0x28; off < 0x1800; off += 8)
            {
                Arr a{};
                if (!peek(read, mesh + off, a) || a.num != bones || a.max < a.num || !plausible_ptr(a.data))
                {
                    continue;
                }
                for (const int width : {4, 8}) // FMatrix44f (UE4 FMatrix) or FMatrix44d
                {
                    const size_t bytes = static_cast<size_t>(bones) * 16 * width;
                    std::vector<uint8_t> raw(bytes);
                    if (!read(a.data, raw.data(), bytes))
                    {
                        continue;
                    }
                    std::vector<Mat> out(static_cast<size_t>(bones));
                    bool ok = true;
                    for (int32_t b = 0; b < bones && ok; ++b)
                    {
                        double f[16];
                        for (int k = 0; k < 16; ++k)
                        {
                            if (width == 4)
                            {
                                float v;
                                std::memcpy(&v, raw.data() + (static_cast<size_t>(b) * 16 + k) * 4, 4);
                                f[k] = v;
                            }
                            else
                            {
                                std::memcpy(&f[k], raw.data() + (static_cast<size_t>(b) * 16 + k) * 8, 8);
                            }
                            ok = ok && std::isfinite(f[k]) && std::fabs(f[k]) < 1e7;
                        }
                        ok = ok && std::fabs(f[3]) < 1e-4 && std::fabs(f[7]) < 1e-4 && std::fabs(f[11]) < 1e-4 && std::fabs(f[15] - 1.0) < 1e-4;
                        // the 3x3 part of a bind matrix is a rotation (times a scale): rows are not zero
                        const double r0 = f[0] * f[0] + f[1] * f[1] + f[2] * f[2];
                        ok = ok && r0 > 1e-6;
                        for (int r = 0; r < 4 && ok; ++r)
                        {
                            for (int c = 0; c < 3; ++c)
                            {
                                out[b].m[r][c] = f[r * 4 + c];
                            }
                        }
                    }
                    if (ok)
                    {
                        report += "RefBasesInvMatrix at mesh+" + hex(off) + (width == 4 ? " (float)" : " (double)") + "\n";
                        return out;
                    }
                }
            }
            report += "RefBasesInvMatrix not found: the reference pose from the script is used\n";
            return {};
        }

        // ---- one LOD --------------------------------------------------------------------------------

        bool fetch_any(Reader read, GpuBuffers* gpu, const Candidate& c, uint32_t size, std::vector<uint8_t>& out, std::string& why)
        {
            (void)read;
            return gpu && gpu->holds(c.rhi, size) && gpu->fetch(c.rhi, size, out, why);
        }

        bool load_lod(Reader read, GpuBuffers* gpu, uintptr_t lod_addr, int32_t bones, ProbeResult& r)
        {
            const std::vector<SectionLayout> layouts = section_layouts(read, lod_addr, bones);
            if (layouts.empty())
            {
                r.report += "  no render sections recognised\n";
                return false;
            }
            const std::vector<Candidate> cands = candidates(read, lod_addr);
            r.report += "  " + std::to_string(layouts.size()) + " section layout(s), " + std::to_string(cands.size()) + " pointers looked at\n";

            for (const SectionLayout& lay : layouts)
            {
                Lod lod;
                lod.sections = lay.sections;
                const uint32_t n = section_vertices(lod.sections);
                const uint32_t tris = section_triangles(lod.sections);
                if (n == 0)
                {
                    continue;
                }
                std::string text = "  sections at LOD+" + hex(lay.array) + " (" + std::to_string(lod.sections.size()) + ", stride " + hex(lay.stride) +
                                   ", first vertex +" + hex(lay.base_vertex) + ", vertices +" + hex(lay.num_vertices) + ", bone map +" + hex(lay.bone_map) +
                                   ", influences +" + hex(lay.influences) + "): " + std::to_string(n) + " vertices, " + std::to_string(tris) + " triangles\n";

                // positions: 12 bytes per vertex
                std::vector<uint8_t> bytes;
                std::string why;
                const Candidate* pos = nullptr;
                for (const Candidate& c : cands)
                {
                    if (!mentions(c, n * 12) || !fetch_any(read, gpu, c, n * 12, bytes, why))
                    {
                        continue;
                    }
                    if (plausible_positions(reinterpret_cast<const float*>(bytes.data()), n, &why))
                    {
                        pos = &c;
                        break;
                    }
                    text += "  " + where(c) + " has the size of the positions but " + why + "\n";
                }
                bool cpu = false;
                if (!pos)
                {
                    // no GPU buffer (or no GPU access): a CPU copy, kept when the mesh allows CPU access
                    for (const Candidate& c : cands)
                    {
                        if (c.level != 1)
                        {
                            continue;
                        }
                        bytes.assign(static_cast<size_t>(n) * 12, 0);
                        if (read(c.rhi, bytes.data(), bytes.size()) && plausible_positions(reinterpret_cast<const float*>(bytes.data()), n))
                        {
                            pos = &c;
                            cpu = true;
                            break;
                        }
                    }
                }
                if (!pos)
                {
                    r.report += text + "  no position buffer with " + std::to_string(n * 12) + " bytes" + (gpu ? "" : " (no GPU access)") + "\n";
                    continue;
                }
                lod.positions.resize(static_cast<size_t>(n) * 3);
                std::memcpy(lod.positions.data(), bytes.data(), lod.positions.size() * 4);
                text += "  positions: " + where(*pos) + (cpu ? " (CPU copy)" : " (GPU)") + "\n";

                // variable-influence lookup (optional): 4 bytes per vertex
                std::vector<uint8_t> lookup;
                std::vector<const Candidate*> lookups;
                for (const Candidate& c : cands)
                {
                    if (&c != pos && mentions(c, n * 4))
                    {
                        lookups.push_back(&c);
                    }
                }

                // skin weights: any other buffer of 2..48 bytes per vertex, or a variable-influence one
                bool weighted = false;
                int max_inf = 1;
                for (const Section& s : lod.sections)
                {
                    max_inf = std::max(max_inf, s.max_influences);
                }
                // a GPU buffer's header says its size; a CPU copy has no header, so try the sizes the sections allow
                std::vector<uint32_t> cpu_sizes;
                for (const int per : {2, 3, 4})
                {
                    cpu_sizes.push_back(n * static_cast<uint32_t>(max_inf * per));
                }
                for (const uint32_t per : {8u, 12u, 16u, 24u, 32u})
                {
                    cpu_sizes.push_back(n * per);
                }
                for (const Candidate& c : cands)
                {
                    if (&c == pos || weighted || (cpu && c.level != 1))
                    {
                        continue;
                    }
                    for (uint32_t size : cpu ? cpu_sizes : c.header)
                    {
                        if (weighted || size < n * 2 || size > n * 48 || size == n * 12)
                        {
                            continue;
                        }
                        if (size % n != 0 && lookups.empty())
                        {
                            continue; // variable influences need the lookup buffer
                        }
                        if (cpu)
                        {
                            bytes.assign(size, 0);
                            if (!read(c.rhi, bytes.data(), size))
                            {
                                continue;
                            }
                        }
                        else if (!fetch_any(read, gpu, c, size, bytes, why))
                        {
                            continue;
                        }
                        WeightDecode d = decode_weights(bytes.data(), bytes.size(), nullptr, 0, lod);
                        for (size_t k = 0; !d.ok && k < lookups.size(); ++k)
                        {
                            if (fetch_any(read, gpu, *lookups[k], n * 4, lookup, why))
                            {
                                d = decode_weights(bytes.data(), bytes.size(), lookup.data(), lookup.size(), lod);
                            }
                        }
                        if (d.ok)
                        {
                            weighted = true;
                            text += "  skin weights: " + where(c) + ", " + std::to_string(size) + " bytes, " + d.format.describe() + " (" +
                                    std::to_string(static_cast<int>(d.valid * 100)) + "% of vertices check out)\n";
                        }
                    }
                }
                if (!weighted)
                {
                    text += "  skin weights not found (max " + std::to_string(max_inf) + " influences): the overlay shows the reference pose\n";
                }

                // triangles: 16 or 32 bit indices
                if (tris > 0)
                {
                    for (const Candidate& c : cands)
                    {
                        int size = 0;
                        if (mentions(c, tris * 6))
                        {
                            size = 2;
                        }
                        else if (mentions(c, tris * 12))
                        {
                            size = 4;
                        }
                        if (!size || cpu || !fetch_any(read, gpu, c, tris * 3 * size, bytes, why))
                        {
                            continue;
                        }
                        std::vector<uint32_t> idx;
                        const double good = check_indices(bytes.data(), bytes.size(), size, lod.sections, n, idx);
                        if (good >= 0.99)
                        {
                            lod.indices = std::move(idx);
                            text += "  indices: " + where(c) + ", " + std::to_string(size * 8) + " bit\n";
                            break;
                        }
                    }
                    if (lod.indices.empty())
                    {
                        text += "  index buffer not found: points only, no depth test\n";
                    }
                }
                r.report += text;
                r.lod = std::move(lod);
                r.positions_rhi = pos->rhi;
                r.positions_bytes = n * 12;
                r.positions_on_gpu = !cpu;
                r.source = cpu ? "CPU copy" : (gpu ? "GPU (" + gpu->api() + ")" : "?");
                return true;
            }
            return false;
        }
    } // namespace

    ProbeResult probe(uintptr_t mesh, int32_t bones, Reader read, GpuBuffers* gpu, int wanted_lod)
    {
        ProbeResult r;
        r.report = "mesh " + hex(mesh) + ", " + std::to_string(bones) + " bones, " + (gpu ? "GPU access: " + gpu->api() : std::string("no GPU access")) + "\n";
        if (!plausible_ptr(mesh) || bones < 1)
        {
            r.report += "no mesh address or bone count\n";
            return r;
        }
        for (uint32_t off = 0x28; off < 0x1800; off += 8)
        {
            uintptr_t render = 0;
            if (!peek(read, mesh + off, render) || !plausible_ptr(render))
            {
                continue;
            }
            for (uint32_t inner = 0; inner <= 0x30; inner += 8)
            {
                Arr lods{};
                if (!peek_arr(read, render + inner, lods, 8))
                {
                    continue;
                }
                std::vector<uintptr_t> ptrs(static_cast<size_t>(lods.num));
                if (!read(lods.data, ptrs.data(), ptrs.size() * 8) || !plausible_ptr(ptrs[0]))
                {
                    continue;
                }
                // a real LOD 0 has render sections
                if (section_layouts(read, ptrs[0], bones).empty())
                {
                    continue;
                }
                r.lod_count = lods.num;
                r.report += "render data at mesh+" + hex(off) + " -> +" + hex(inner) + ": " + std::to_string(lods.num) + " LOD(s)\n";
                r.bind_inverse = bind_inverse(read, mesh, bones, r.report);
                for (int i = 0; i < lods.num; ++i)
                {
                    if (wanted_lod >= 0 && i != wanted_lod)
                    {
                        continue;
                    }
                    if (!plausible_ptr(ptrs[i]))
                    {
                        r.report += "LOD " + std::to_string(i) + ": not loaded\n";
                        continue;
                    }
                    r.report += "LOD " + std::to_string(i) + " at " + hex(ptrs[i]) + "\n";
                    if (load_lod(read, gpu, ptrs[i], bones, r))
                    {
                        r.lod_index = i;
                        r.ok = true;
                        return r;
                    }
                }
                return r; // the render data was found; its LODs did not load
            }
        }
        r.report += "no render data found in the mesh object (unknown layout)\n";
        return r;
    }
} // namespace uuepbs::mesh
