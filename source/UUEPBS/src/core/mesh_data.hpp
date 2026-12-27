// UUEPBS - a skeletal mesh LOD as the game's GPU holds it, and the maths to show it (prototype)
//
// The mesh overlay (win/mesh_overlay.hpp) reads one LOD of a character's mesh out of the game once
// (core/mesh_probe.hpp finds the buffers, win/gpu_readback.hpp copies them back from the GPU), keeps it
// here, and every frame skins it with the live bone pose and projects it onto the game window.
//
//   * decode_weights works out the skin weight buffer's format from its contents (8 or 16 bit bone
//     indices and weights, fixed or variable influences per vertex), so no engine version is assumed:
//     every influence list of a real mesh sums to 255 (or 65535) and points into its section's bone map.
//   * skinning is the engine's linear blend: v * RefBasesInv[bone] * ComponentSpace[bone], weighted.
//   * projection uses the camera the game thread last computed (no TAA / upscaler jitter, output pixels,
//     so DLSS / FSR render scales do not matter).
//   * a small CPU depth buffer hides vertices behind the body (no access to the game's depth buffer).
//
// Portable: no Windows headers, everything is host tested (tests/test_mesh.cpp).
#pragma once

#include "xform.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace uuepbs::mesh
{
    constexpr int kMaxInfluences = 12; // UE5 MAX_TOTAL_INFLUENCES (UE4: 8)

    struct Section
    {
        uint16_t material{};
        uint32_t base_index{};
        uint32_t num_triangles{};
        uint32_t base_vertex{};
        uint32_t num_vertices{};
        int32_t max_influences{};
        std::vector<uint16_t> bone_map; // section bone index -> skeleton bone index
    };

    struct Influence
    {
        uint16_t bone{}; // skeleton (reference skeleton) bone index
        float weight{};
    };

    struct WeightFormat
    {
        bool variable{};      // per-vertex influence count from the lookup buffer
        int index_bytes{1};   // 1 or 2
        int weight_bytes{1};  // 1 or 2 (UE 5.2+ can use 16 bit weights)
        int influences{4};    // fixed format: influences per vertex
        std::string describe() const;
    };

    struct Lod
    {
        std::vector<float> positions;   // x y z per vertex, reference pose, component space (cm)
        std::vector<uint32_t> indices;  // triangle list (may be empty: points only)
        std::vector<Section> sections;
        std::vector<uint32_t> first;    // influences of vertex v: influences[first[v] .. first[v + 1])
        std::vector<Influence> influences;
        WeightFormat format;

        size_t vertex_count() const { return positions.size() / 3; }
        size_t triangle_count() const { return indices.size() / 3; }
        float weight_of(size_t vertex, uint16_t bone) const;
        // Index of the section that holds `vertex`, -1 when none does.
        int section_of(size_t vertex) const;
    };

    // ---- validation / decoding of raw buffers --------------------------------------------------------

    // Vertices of every section, in order (sum of num_vertices; 0 when the sections are not contiguous).
    uint32_t section_vertices(const std::vector<Section>& sections);
    uint32_t section_triangles(const std::vector<Section>& sections);

    // Positions: finite, sane magnitudes, a body-sized bounding box. `why` says what failed.
    bool plausible_positions(const float* xyz, size_t vertices, std::string* why = nullptr);

    // Index buffer (16 or 32 bit): every section's triangles use only that section's vertices.
    // Returns the share of good triangles (0..1); `out` gets the indices as 32 bit.
    double check_indices(const uint8_t* data, size_t bytes, int index_size, const std::vector<Section>& sections, uint32_t vertices,
                         std::vector<uint32_t>& out);

    struct WeightDecode
    {
        bool ok{};
        WeightFormat format;
        double valid{}; // share of vertices whose influences sum to full weight and point into the bone map
        std::string text;
    };

    // Tries every format the engine writes and keeps the one the data agrees with (>= 98% of vertices).
    // `lookup` (may be null) is the variable-influence lookup buffer: one uint32 (offset << 8 | count) per vertex.
    WeightDecode decode_weights(const uint8_t* data, size_t bytes, const uint8_t* lookup, size_t lookup_bytes, Lod& lod);

    // Unique triangle edges (pairs of vertex indices), for the wireframe.
    std::vector<uint32_t> unique_edges(const std::vector<uint32_t>& indices);

    // ---- matrices (UE row-vector convention: v' = v * M, translation in row 3) -----------------------

    struct Mat
    {
        double m[4][3]{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 0}};
    };

    Mat to_matrix(const Xform& x);           // FTransform::ToMatrixWithScale
    Mat mul(const Mat& a, const Mat& b);     // a first, then b
    Mat inverse(const Mat& a);               // affine inverse (identity when singular)
    void apply(const Mat& a, const double in[3], double out[3]);

    // Component-space reference pose from the parent-relative one (bridge "ref" line).
    std::vector<Mat> reference_component_space(const std::vector<Xform>& local, const std::vector<int32_t>& parents);

    // A mesh with no pose of its own (a costume piece that follows the main mesh, UE's leader pose): its bones
    // take the leader's bone of the same name (any case). map[i] = leader bone index, or -1.
    std::vector<int32_t> map_bones(const std::vector<std::string>& follower, const std::vector<std::string>& leader);
    // Its pose from the leader's: a mapped bone copies the leader's bone, an unmapped one keeps its bind offset
    // to its parent (from bind_inverse, the mesh's own RefBasesInvMatrix; without it, the parent's pose). Parents come before children
    // (UE's order). Returns the number of mapped bones; out is resized to the follower's bone count.
    size_t follow_pose(const std::vector<int32_t>& map, const std::vector<int32_t>& parents, const std::vector<Mat>& bind_inverse,
                       const std::vector<Mat>& leader_pose, std::vector<Mat>& out);

    // out[v] = sum of weight * (rest[v] * bind_inverse[bone] * pose[bone]) * to_world
    void skin(const Lod& lod, const std::vector<Mat>& bind_inverse, const std::vector<Mat>& pose, const Mat& to_world, std::vector<float>& out);

    // ---- camera / screen -----------------------------------------------------------------------------

    struct View
    {
        double location[3]{};
        double rotation[3]{}; // pitch, yaw, roll in degrees (FRotator)
        double fov{90.0};     // horizontal, degrees (FMinimalViewInfo::FOV)
        int width{0};         // game window client area, pixels
        int height{0};
    };

    struct Screen
    {
        float x{}, y{};
        float depth{}; // distance along the view axis (cm); <= 0 behind the camera
    };

    void project(const View& view, const std::vector<float>& world_xyz, std::vector<Screen>& out);

    constexpr uint32_t kNoTriangle = 0xFFFFFFFFu;

    // Coarse CPU depth buffer (a fraction of the window size) for hiding vertices behind the body. It also keeps
    // which triangle is nearest in each cell, so the sculptor knows the surface under the cursor.
    class DepthBuffer
    {
      public:
        void resize(int width, int height, float scale);
        void clear();
        void triangles(const std::vector<Screen>& pts, const std::vector<uint32_t>& indices);
        bool visible(const Screen& p) const;
        // The nearest triangle (index / 3) at window pixel (x, y), kNoTriangle where none is.
        uint32_t triangle_at(float x, float y) const;
        int width() const { return m_w; }
        int height() const { return m_h; }
        float scale() const { return m_scale; }

      private:
        int m_w{0}, m_h{0};
        float m_scale{0.5f};
        std::vector<float> m_depth;
        std::vector<uint32_t> m_tri;
    };

    // Vertices within `radius` pixels of (x, y) that pass `visible` (empty = all).
    std::vector<uint32_t> brush(const std::vector<Screen>& pts, const std::vector<uint8_t>& visible, float x, float y, float radius);

    // Weight heat map (0 = blue ... 1 = red), as 0xAARRGGBB with premultiplied alpha.
    uint32_t weight_color(float w, float alpha = 1.0f);

    // What a selection of vertices is weighted to: bones by summed weight, highest first.
    struct BoneShare
    {
        uint16_t bone{};
        double weight{}; // summed over the selection
        size_t vertices{};
    };
    std::vector<BoneShare> selection_bones(const Lod& lod, const std::vector<uint8_t>& selected);
} // namespace uuepbs::mesh
