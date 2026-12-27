// UUEPBS - finished sculpts: the .ubsmorph binary file (Real-time 3D Model Sculptor)
//
// A morph is the difference between a mesh's reference pose as read from the GPU and the sculpted one,
// kept only for the vertices that moved. Its metadata (name, which mesh, the file) lives in the per-costume
// JSON (costume_presets.hpp); this is the heavy part. Little-endian, version 1:
//
//   offset  size
//   0       8    "UBSMORPH"
//   8       4    version (1)
//   12      4    header size: where the deltas start (40 + path bytes, rounded up to 4)
//   16      4    LOD (int32)
//   20      4    vertex count of that LOD
//   24      4    CRC32 of the LOD's reference positions as read (float x y z per vertex): a mod update or a
//                replacer that changes or reorders the vertices is refused, instead of drawing spikes
//   28      4    delta count
//   32      4    flags: bit 0 = normal deltas present
//   36      4    mesh asset path length in bytes, then the path (UTF-8), zero-padded to 4
//   header  28 x delta count: uint32 vertex, float position delta x y z, float normal delta x y z
//                (the layout of UE's FMorphTargetDelta: PositionDelta, TangentZDelta, SourceIdx reordered)
//   end-4   4    CRC32 of every byte before it
//
// Written atomically (a temporary file, then renamed over the old one), like the bridge files.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace uuepbs::morph
{
#pragma pack(push, 1)
    struct Delta
    {
        uint32_t vertex{};
        float position[3]{};
        float normal[3]{};
    };
#pragma pack(pop)
    static_assert(sizeof(Delta) == 28, "the file layout");

    constexpr uint32_t kVersion = 1;

    struct File
    {
        std::string mesh_path;     // the mesh asset ("/Game/.../SK_Jacket.SK_Jacket"), may be empty
        int32_t lod{0};
        uint32_t vertex_count{};
        uint32_t positions_crc{};  // positions_crc() of the reference positions the morph was made on
        bool normals{true};
        std::vector<Delta> deltas; // sorted by vertex
    };

    uint32_t crc32(const void* data, size_t bytes, uint32_t crc = 0);
    uint32_t positions_crc(const std::vector<float>& xyz);

    std::string encode(const File& f);
    bool decode(std::string_view bytes, File& out, std::string* why = nullptr);
    bool save(const std::filesystem::path& file, const File& f, std::string* why = nullptr);
    bool load(const std::filesystem::path& file, File& out, std::string* why = nullptr);

    // Smooth vertex normals (area weighted) of a triangle list; zero for vertices in no triangle.
    std::vector<float> vertex_normals(const std::vector<float>& xyz, const std::vector<uint32_t>& indices);

    // The morph from a reference mesh and its sculpted copy: every vertex that moved more than `epsilon` cm,
    // with the change of its normal when `indices` has triangles (else no normals).
    File make(const std::string& mesh_path, int32_t lod, const std::vector<float>& rest, const std::vector<float>& sculpted,
              const std::vector<uint32_t>& indices, float epsilon = 1e-4f);

    // Whether `f` was made on these reference positions (vertex count and CRC).
    bool fits(const File& f, const std::vector<float>& rest, std::string* why = nullptr);
    // positions += weight * deltas. False (nothing changed) when the morph does not fit.
    bool apply(const File& f, const std::vector<float>& rest, std::vector<float>& positions, float weight = 1.0f, std::string* why = nullptr);

    // A name made safe for a file name ("Jacket: bulge?" -> "Jacket_ bulge_"), never empty.
    std::string file_stem(const std::string& name);
} // namespace uuepbs::morph
