#include "morph_file.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <system_error>

namespace fs = std::filesystem;

namespace uuepbs::morph
{
    namespace
    {
        constexpr char kMagic[8] = {'U', 'B', 'S', 'M', 'O', 'R', 'P', 'H'};
        constexpr size_t kFixedHeader = 40;

        const std::array<uint32_t, 256>& crc_table()
        {
            static const std::array<uint32_t, 256> table = [] {
                std::array<uint32_t, 256> t{};
                for (uint32_t i = 0; i < 256; ++i)
                {
                    uint32_t c = i;
                    for (int k = 0; k < 8; ++k)
                    {
                        c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                    }
                    t[i] = c;
                }
                return t;
            }();
            return table;
        }

        void put_u32(std::string& out, uint32_t v)
        {
            char b[4];
            std::memcpy(b, &v, 4); // little-endian hosts only (x86 / x64, ARM64 Windows)
            out.append(b, 4);
        }

        uint32_t get_u32(std::string_view in, size_t at)
        {
            uint32_t v = 0;
            std::memcpy(&v, in.data() + at, 4);
            return v;
        }

        void say(std::string* why, const std::string& text)
        {
            if (why)
            {
                *why = text;
            }
        }
    } // namespace

    uint32_t crc32(const void* data, size_t bytes, uint32_t crc)
    {
        const auto& t = crc_table();
        const auto* p = static_cast<const unsigned char*>(data);
        crc = ~crc;
        for (size_t i = 0; i < bytes; ++i)
        {
            crc = t[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
        }
        return ~crc;
    }

    uint32_t positions_crc(const std::vector<float>& xyz)
    {
        return crc32(xyz.data(), xyz.size() * sizeof(float));
    }

    std::string encode(const File& f)
    {
        std::string out(kMagic, 8);
        const uint32_t path_bytes = static_cast<uint32_t>(f.mesh_path.size());
        const uint32_t header = static_cast<uint32_t>((kFixedHeader + path_bytes + 3) / 4 * 4);
        put_u32(out, kVersion);
        put_u32(out, header);
        put_u32(out, static_cast<uint32_t>(f.lod));
        put_u32(out, f.vertex_count);
        put_u32(out, f.positions_crc);
        put_u32(out, static_cast<uint32_t>(f.deltas.size()));
        put_u32(out, f.normals ? 1u : 0u);
        put_u32(out, path_bytes);
        out += f.mesh_path;
        out.resize(header, '\0');
        const size_t at = out.size();
        out.resize(at + f.deltas.size() * sizeof(Delta));
        if (!f.deltas.empty())
        {
            std::memcpy(out.data() + at, f.deltas.data(), f.deltas.size() * sizeof(Delta));
        }
        put_u32(out, crc32(out.data(), out.size()));
        return out;
    }

    bool decode(std::string_view in, File& out, std::string* why)
    {
        out = File{};
        if (in.size() < kFixedHeader + 4 || std::memcmp(in.data(), kMagic, 8) != 0)
        {
            say(why, "not a .ubsmorph file");
            return false;
        }
        if (crc32(in.data(), in.size() - 4) != get_u32(in, in.size() - 4))
        {
            say(why, "the file is damaged (checksum)");
            return false;
        }
        const uint32_t version = get_u32(in, 8);
        if (version != kVersion)
        {
            say(why, "made by a newer UUEPBS (format version " + std::to_string(version) + ")");
            return false;
        }
        const uint32_t header = get_u32(in, 12);
        const uint32_t count = get_u32(in, 28);
        const uint32_t path_bytes = get_u32(in, 36);
        if (header < kFixedHeader + path_bytes || header % 4 || header > in.size() - 4 ||
            (in.size() - 4 - header) != static_cast<uint64_t>(count) * sizeof(Delta))
        {
            say(why, "the file is damaged (sizes)");
            return false;
        }
        out.lod = static_cast<int32_t>(get_u32(in, 16));
        out.vertex_count = get_u32(in, 20);
        out.positions_crc = get_u32(in, 24);
        out.normals = (get_u32(in, 32) & 1u) != 0;
        out.mesh_path.assign(in.data() + kFixedHeader, path_bytes);
        out.deltas.resize(count);
        if (count)
        {
            std::memcpy(out.deltas.data(), in.data() + header, static_cast<size_t>(count) * sizeof(Delta));
        }
        for (const Delta& d : out.deltas)
        {
            if (d.vertex >= out.vertex_count)
            {
                out = File{};
                say(why, "the file is damaged (a vertex past the end)");
                return false;
            }
        }
        return true;
    }

    bool save(const fs::path& file, const File& f, std::string* why)
    {
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        fs::path temp = file;
        temp += ".tmp";
        const std::string body = encode(f);
        {
            std::ofstream o(temp, std::ios::binary | std::ios::trunc);
            o.write(body.data(), static_cast<std::streamsize>(body.size()));
            if (!o)
            {
                say(why, "could not write " + temp.string());
                return false;
            }
        }
        fs::rename(temp, file, ec);
        if (ec)
        {
            fs::remove(temp, ec);
            say(why, "could not replace " + file.string() + ": " + ec.message());
            return false;
        }
        return true;
    }

    bool load(const fs::path& file, File& out, std::string* why)
    {
        std::ifstream i(file, std::ios::binary);
        if (!i)
        {
            say(why, "could not open " + file.string());
            return false;
        }
        const std::string body((std::istreambuf_iterator<char>(i)), std::istreambuf_iterator<char>());
        return decode(body, out, why);
    }

    std::vector<float> vertex_normals(const std::vector<float>& p, const std::vector<uint32_t>& idx)
    {
        const size_t n = p.size() / 3;
        std::vector<double> acc(n * 3, 0.0);
        for (size_t t = 0; t + 2 < idx.size(); t += 3)
        {
            const uint32_t a = idx[t], b = idx[t + 1], c = idx[t + 2];
            if (a >= n || b >= n || c >= n)
            {
                continue;
            }
            const double e1[3] = {p[b * 3] - p[a * 3], p[b * 3 + 1] - p[a * 3 + 1], p[b * 3 + 2] - p[a * 3 + 2]};
            const double e2[3] = {p[c * 3] - p[a * 3], p[c * 3 + 1] - p[a * 3 + 1], p[c * 3 + 2] - p[a * 3 + 2]};
            const double cr[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
            for (const uint32_t v : {a, b, c})
            {
                acc[v * 3] += cr[0];
                acc[v * 3 + 1] += cr[1];
                acc[v * 3 + 2] += cr[2];
            }
        }
        std::vector<float> out(n * 3, 0.0f);
        for (size_t v = 0; v < n; ++v)
        {
            const double len = std::sqrt(acc[v * 3] * acc[v * 3] + acc[v * 3 + 1] * acc[v * 3 + 1] + acc[v * 3 + 2] * acc[v * 3 + 2]);
            if (len > 1e-12)
            {
                for (int k = 0; k < 3; ++k)
                {
                    out[v * 3 + k] = static_cast<float>(acc[v * 3 + k] / len);
                }
            }
        }
        return out;
    }

    File make(const std::string& mesh_path, int32_t lod, const std::vector<float>& rest, const std::vector<float>& sculpted,
              const std::vector<uint32_t>& indices, float epsilon)
    {
        File f;
        f.mesh_path = mesh_path;
        f.lod = lod;
        f.vertex_count = static_cast<uint32_t>(rest.size() / 3);
        f.positions_crc = positions_crc(rest);
        f.normals = !indices.empty();
        if (sculpted.size() != rest.size())
        {
            return f;
        }
        std::vector<float> n0, n1;
        if (f.normals)
        {
            n0 = vertex_normals(rest, indices);
            n1 = vertex_normals(sculpted, indices);
        }
        const float eps2 = epsilon * epsilon;
        for (uint32_t v = 0; v < f.vertex_count; ++v)
        {
            Delta d;
            d.vertex = v;
            float moved = 0.0f, turned = 0.0f;
            for (int k = 0; k < 3; ++k)
            {
                d.position[k] = sculpted[v * 3 + k] - rest[v * 3 + k];
                moved += d.position[k] * d.position[k];
                if (f.normals)
                {
                    d.normal[k] = n1[v * 3 + k] - n0[v * 3 + k];
                    turned += d.normal[k] * d.normal[k];
                }
            }
            // a vertex that did not move but whose neighbours did keeps its normal change (smooth shading)
            if (moved > eps2 || turned > 1e-6f)
            {
                if (moved <= eps2)
                {
                    d.position[0] = d.position[1] = d.position[2] = 0.0f;
                }
                f.deltas.push_back(d);
            }
        }
        return f;
    }

    bool fits(const File& f, const std::vector<float>& rest, std::string* why)
    {
        if (f.vertex_count != rest.size() / 3)
        {
            say(why, "made for a mesh with " + std::to_string(f.vertex_count) + " vertices, this one has " + std::to_string(rest.size() / 3));
            return false;
        }
        if (f.positions_crc != positions_crc(rest))
        {
            say(why, "made for another version of this mesh (its vertices differ: a mod update or a replacer?)");
            return false;
        }
        return true;
    }

    bool apply(const File& f, const std::vector<float>& rest, std::vector<float>& positions, float weight, std::string* why)
    {
        if (!fits(f, rest, why) || positions.size() != rest.size())
        {
            if (positions.size() != rest.size() && why && why->empty())
            {
                *why = "the mesh is not read";
            }
            return false;
        }
        for (const Delta& d : f.deltas)
        {
            for (int k = 0; k < 3; ++k)
            {
                positions[d.vertex * 3 + k] += weight * d.position[k];
            }
        }
        return true;
    }

    std::string file_stem(const std::string& name)
    {
        std::string out;
        for (const char c : name)
        {
            const unsigned char u = static_cast<unsigned char>(c);
            const bool bad = u < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' || c == '?' || c == '*';
            out.push_back(bad ? '_' : c);
        }
        while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
        {
            out.pop_back();
        }
        if (out.size() > 80)
        {
            out.resize(80);
        }
        return out.empty() ? std::string("morph") : out;
    }
} // namespace uuepbs::morph
