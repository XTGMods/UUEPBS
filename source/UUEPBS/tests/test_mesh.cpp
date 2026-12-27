// Host-side tests for the mesh overlay prototype (core/mesh_data, core/mesh_probe):
//   * skin weight decoding finds the format from the data (8/16 bit indices and weights, 1..12 influences,
//     variable influences through the lookup buffer) and refuses data that is not weights
//   * index checks, unique edges, matrices (to_matrix / mul / inverse, reference pose), linear blend skinning
//   * projection matches UE's camera (FOV is horizontal, X forward, Z up), the CPU depth buffer hides the back,
//     the brush, the weight colour ramp, what a selection is weighted to
//   * the finder walks fake engine memory laid out like UE 5 (FRefCountBase LOD, several sections) and UE 4.26
//     (one section, 16 bit weights off) and finds sections, positions, weights, indices and RefBasesInvMatrix,
//     through a fake GPU, and a CPU copy when there is no GPU
//   test_mesh
#include "core/mesh_data.hpp"
#include "core/mesh_probe.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <vector>

using namespace uuepbs;
using namespace uuepbs::mesh;

static int g_fail = 0;
#define CHECK(c)                                                                                                                                     \
    do                                                                                                                                               \
    {                                                                                                                                                \
        if (!(c))                                                                                                                                    \
        {                                                                                                                                            \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c);                                                                                 \
            ++g_fail;                                                                                                                                \
        }                                                                                                                                            \
    } while (0)

static bool near(double a, double b, double eps = 1e-3) { return std::fabs(a - b) <= eps; }

// ---- fake process memory: only blocks we allocated are readable -------------------------------------------

struct Block
{
    std::unique_ptr<uint8_t[]> data;
    size_t size;
};
static std::vector<Block> g_blocks;

static uint8_t* alloc(size_t size)
{
    Block b{std::unique_ptr<uint8_t[]>(new uint8_t[size + 16]()), size};
    // keep 16-byte alignment like FMemory
    uint8_t* p = b.data.get();
    g_blocks.push_back(std::move(b));
    return p;
}

static bool fake_read(uintptr_t address, void* out, size_t size)
{
    for (const Block& b : g_blocks)
    {
        const uintptr_t lo = reinterpret_cast<uintptr_t>(b.data.get());
        if (address >= lo && address + size <= lo + b.size)
        {
            std::memcpy(out, reinterpret_cast<const void*>(address), size);
            return true;
        }
    }
    return false;
}

template <typename T>
static void put(uint8_t* base, size_t at, T v)
{
    std::memcpy(base + at, &v, sizeof(T));
}

static void put_arr(uint8_t* base, size_t at, const void* data, int32_t num)
{
    put<uintptr_t>(base, at, reinterpret_cast<uintptr_t>(data));
    put<int32_t>(base, at + 8, num);
    put<int32_t>(base, at + 12, num);
}

// An RHI buffer object: vtable, refcount, then its size (as FRHIBuffer::Desc.Size), the bytes live "on the GPU".
struct FakeGpu final : GpuBuffers
{
    std::map<uintptr_t, std::vector<uint8_t>> buffers;
    int fetches{0};

    uint8_t* make(const std::vector<uint8_t>& bytes, size_t size_at = 0x10)
    {
        uint8_t* obj = alloc(0x80);
        put<uintptr_t>(obj, 0, 0x140001000ull); // "vtable"
        put<uint32_t>(obj, 8, 1);               // refs
        put<uint32_t>(obj, size_at, static_cast<uint32_t>(bytes.size()));
        buffers[reinterpret_cast<uintptr_t>(obj)] = bytes;
        return obj;
    }
    bool holds(uintptr_t rhi, uint32_t size) override
    {
        const auto it = buffers.find(rhi);
        return it != buffers.end() && it->second.size() >= size;
    }
    bool fetch(uintptr_t rhi, uint32_t size, std::vector<uint8_t>& out, std::string& why) override
    {
        if (!holds(rhi, size))
        {
            why = "no";
            return false;
        }
        ++fetches;
        out.assign(buffers[rhi].begin(), buffers[rhi].begin() + size);
        return true;
    }
    std::string api() const override { return "fake"; }
};

template <typename T>
static std::vector<uint8_t> bytes_of(const std::vector<T>& v)
{
    std::vector<uint8_t> b(v.size() * sizeof(T));
    std::memcpy(b.data(), v.data(), b.size());
    return b;
}

// ---- a small two-section test mesh --------------------------------------------------------------------------

struct TestMesh
{
    std::vector<Section> sections;
    std::vector<float> positions;
    std::vector<uint32_t> indices;
    // per vertex: up to 4 (section-local bone, weight 0..255)
    std::vector<std::vector<std::pair<int, int>>> weights;
};

static TestMesh make_mesh(int grid)
{
    TestMesh m;
    const int per = grid * grid;
    for (int s = 0; s < 2; ++s)
    {
        Section sec;
        sec.material = static_cast<uint16_t>(s);
        sec.base_vertex = static_cast<uint32_t>(s * per);
        sec.num_vertices = static_cast<uint32_t>(per);
        sec.base_index = static_cast<uint32_t>(s * (grid - 1) * (grid - 1) * 6);
        sec.num_triangles = static_cast<uint32_t>((grid - 1) * (grid - 1) * 2);
        sec.max_influences = 4;
        sec.bone_map = s == 0 ? std::vector<uint16_t>{0, 1, 2} : std::vector<uint16_t>{2, 3, 4};
        m.sections.push_back(sec);
        for (int y = 0; y < grid; ++y)
        {
            for (int x = 0; x < grid; ++x)
            {
                m.positions.push_back(static_cast<float>(x * 5));
                m.positions.push_back(static_cast<float>(s * 40));
                m.positions.push_back(static_cast<float>(y * 5 + 100));
                const int a = (x + y) % 3, b = (a + 1) % 3;
                const int wa = 255 - (x * 17 % 120); // largest first, like the engine stores them
                if (x % 3 == 0)
                {
                    m.weights.push_back({{a, 255}}); // one influence
                }
                else
                {
                    m.weights.push_back({{a, wa}, {b, 255 - wa}});
                }
            }
        }
        for (int y = 0; y + 1 < grid; ++y)
        {
            for (int x = 0; x + 1 < grid; ++x)
            {
                const uint32_t i = static_cast<uint32_t>(s * per + y * grid + x);
                m.indices.insert(m.indices.end(), {i, i + 1, i + static_cast<uint32_t>(grid), i + 1, i + static_cast<uint32_t>(grid) + 1,
                                                   i + static_cast<uint32_t>(grid)});
            }
        }
    }
    return m;
}

// Fixed format: per vertex `inf` indices (ib bytes) then `inf` weights (wb bytes).
static std::vector<uint8_t> encode_fixed(const TestMesh& m, int inf, int ib, int wb)
{
    std::vector<uint8_t> out;
    for (const auto& vw : m.weights)
    {
        std::vector<uint8_t> idx(static_cast<size_t>(inf * ib), 0), w(static_cast<size_t>(inf * wb), 0);
        uint32_t total = 0;
        for (size_t k = 0; k < vw.size(); ++k)
        {
            const uint32_t v = wb == 1 ? static_cast<uint32_t>(vw[k].second) : static_cast<uint32_t>(vw[k].second) * 257u; // 255 -> 65535
            std::memcpy(idx.data() + k * ib, &vw[k].first, static_cast<size_t>(ib));
            std::memcpy(w.data() + k * wb, &v, static_cast<size_t>(wb));
            total += v;
        }
        (void)total;
        out.insert(out.end(), idx.begin(), idx.end());
        out.insert(out.end(), w.begin(), w.end());
    }
    return out;
}

static void encode_variable(const TestMesh& m, int ib, int wb, std::vector<uint8_t>& data, std::vector<uint32_t>& lookup)
{
    data.clear();
    lookup.clear();
    for (const auto& vw : m.weights)
    {
        lookup.push_back((static_cast<uint32_t>(data.size()) << 8) | static_cast<uint32_t>(vw.size()));
        for (const auto& [b, w] : vw)
        {
            data.insert(data.end(), reinterpret_cast<const uint8_t*>(&b), reinterpret_cast<const uint8_t*>(&b) + ib);
        }
        for (const auto& [b, w] : vw)
        {
            const uint32_t v = wb == 1 ? static_cast<uint32_t>(w) : static_cast<uint32_t>(w) * 257u;
            data.insert(data.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + wb);
        }
    }
}

static void test_decode()
{
    const TestMesh m = make_mesh(6);
    for (const auto& [inf, ib, wb] : {std::tuple{4, 1, 1}, std::tuple{8, 2, 1}, std::tuple{4, 1, 2}, std::tuple{12, 2, 2}, std::tuple{2, 1, 1}})
    {
        Lod lod;
        lod.sections = m.sections;
        for (Section& sec : lod.sections)
        {
            sec.max_influences = inf;
        }
        lod.positions = m.positions;
        const std::vector<uint8_t> data = encode_fixed(m, inf, ib, wb);
        const WeightDecode d = decode_weights(data.data(), data.size(), nullptr, 0, lod);
        CHECK(d.ok);
        CHECK(!d.format.variable && d.format.influences == inf && d.format.index_bytes == ib && d.format.weight_bytes == wb);
        // vertex 7 is in section 0: its weights are on skeleton bones bone_map[a], bone_map[b]
        const auto& vw = m.weights[7];
        CHECK(near(lod.weight_of(7, m.sections[0].bone_map[vw[0].first]), vw[0].second / 255.0, 1e-3));
        // vertex 40 is in section 1 (36 per section): bone map {2,3,4}
        const auto& vw2 = m.weights[40];
        CHECK(near(lod.weight_of(40, m.sections[1].bone_map[vw2[1].first]), vw2[1].second / 255.0, 1e-3));
        if (!d.ok || d.format.influences != inf || d.format.index_bytes != ib || d.format.weight_bytes != wb)
        {
            std::printf("  %d/%d/%d: %s\n", inf, ib, wb, d.text.c_str());
        }
    }
    // variable influences with the lookup buffer
    for (const auto& [ib, wb] : {std::pair{1, 1}, std::pair{2, 2}})
    {
        Lod lod;
        lod.sections = m.sections;
        lod.positions = m.positions;
        std::vector<uint8_t> data;
        std::vector<uint32_t> lookup;
        encode_variable(m, ib, wb, data, lookup);
        const std::vector<uint8_t> lk = bytes_of(lookup);
        const WeightDecode d = decode_weights(data.data(), data.size(), lk.data(), lk.size(), lod);
        CHECK(d.ok && d.format.variable && d.format.index_bytes == ib && d.format.weight_bytes == wb);
        if (!d.ok || !d.format.variable)
        {
            std::printf("  variable %d/%d: %s\n", ib, wb, d.text.c_str());
        }
        CHECK(lod.first.size() == lod.vertex_count() + 1 && lod.first.back() == lod.influences.size());
    }
    // positions are not weights; random bytes are not weights
    {
        Lod lod;
        lod.sections = m.sections;
        lod.positions = m.positions;
        const std::vector<uint8_t> pos = bytes_of(m.positions);
        CHECK(!decode_weights(pos.data(), pos.size(), nullptr, 0, lod).ok);
        std::mt19937 rng(7);
        std::vector<uint8_t> junk(m.positions.size() / 3 * 8);
        for (uint8_t& b : junk)
        {
            b = static_cast<uint8_t>(rng());
        }
        CHECK(!decode_weights(junk.data(), junk.size(), nullptr, 0, lod).ok);
        CHECK(lod.first.empty());
    }
}

static void test_buffers()
{
    const TestMesh m = make_mesh(5);
    CHECK(section_vertices(m.sections) == 50);
    CHECK(section_triangles(m.sections) == 64);
    CHECK(plausible_positions(m.positions.data(), m.positions.size() / 3));
    std::vector<float> uv(m.positions.size(), 0.0f);
    CHECK(!plausible_positions(uv.data(), uv.size() / 3)); // all zero
    std::vector<float> nan(m.positions.size(), std::nanf(""));
    CHECK(!plausible_positions(nan.data(), nan.size() / 3));

    std::vector<uint16_t> i16(m.indices.begin(), m.indices.end());
    std::vector<uint32_t> out;
    CHECK(check_indices(reinterpret_cast<const uint8_t*>(i16.data()), i16.size() * 2, 2, m.sections, 50, out) == 1.0);
    CHECK(out == m.indices);
    CHECK(check_indices(reinterpret_cast<const uint8_t*>(m.indices.data()), m.indices.size() * 4, 4, m.sections, 50, out) == 1.0);
    // 32 bit data read as 16 bit is caught (every other index is 0, triangles leave section 1)
    CHECK(check_indices(reinterpret_cast<const uint8_t*>(m.indices.data()), m.indices.size() * 2, 2, m.sections, 50, out) < 0.9);

    const std::vector<uint32_t> edges = unique_edges({0, 1, 2, 2, 1, 3});
    CHECK(edges.size() == 10); // 5 unique edges
}

static Xform xform(double qx, double qy, double qz, double qw, double tx, double ty, double tz, double s = 1.0)
{
    Xform x{};
    const double n = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
    x.rot[0] = qx / n, x.rot[1] = qy / n, x.rot[2] = qz / n, x.rot[3] = qw / n;
    x.pos[0] = tx, x.pos[1] = ty, x.pos[2] = tz;
    x.scl[0] = x.scl[1] = x.scl[2] = s;
    return x;
}

static void test_matrices()
{
    const Xform a = xform(0.1, 0.2, 0.3, 0.9, 10, -5, 3, 1.5);
    const Mat ma = to_matrix(a);
    const Mat back = mul(ma, inverse(ma));
    const double p[3] = {3, 4, 5};
    double q[3], r[3];
    apply(back, p, q);
    CHECK(near(q[0], 3) && near(q[1], 4) && near(q[2], 5));
    // to_matrix agrees with xf::compose (child then parent)
    const Xform b = xform(-0.3, 0.1, 0.0, 0.95, 1, 2, 3);
    const Mat mc = to_matrix(xf::compose(b, a));
    const Mat mm = mul(to_matrix(b), ma);
    apply(mc, p, q);
    apply(mm, p, r);
    CHECK(near(q[0], r[0]) && near(q[1], r[1]) && near(q[2], r[2]));
    // reference pose: a 2-bone chain
    const std::vector<Mat> cs = reference_component_space({a, b}, {-1, 0});
    apply(cs[1], p, q);
    CHECK(near(q[0], r[0]) && near(q[1], r[1]) && near(q[2], r[2]));
}

static void test_follow_pose()
{
    // a jacket on its own skeleton follows the body (leader pose): bones by name, any case; "Sleeve" is not in the body
    const std::vector<std::string> body = {"root", "pelvis", "spine_01", "upperarm_l"};
    const std::vector<std::string> jacket = {"Root", "spine_01", "UpperArm_L", "Sleeve"};
    const std::vector<int32_t> map = map_bones(jacket, body);
    CHECK(map.size() == 4 && map[0] == 0 && map[1] == 2 && map[2] == 3 && map[3] == -1);
    // jacket reference pose (component space): root at 0, spine at z 100, arm at (20, 0, 140), sleeve 30 further along x
    const std::vector<Xform> local = {xform(0, 0, 0, 1, 0, 0, 0), xform(0, 0, 0, 1, 0, 0, 100), xform(0, 0, 0, 1, 20, 0, 40), xform(0, 0, 0, 1, 30, 0, 0)};
    const std::vector<int32_t> parents = {-1, 0, 1, 2};
    std::vector<Mat> bind;
    for (const Mat& m : reference_component_space(local, parents))
    {
        bind.push_back(inverse(m));
    }
    // body pose: the left arm moved up by 10 and turned 90 degrees about z
    std::vector<Mat> body_pose(4);
    body_pose[2] = to_matrix(xform(0, 0, 0, 1, 0, 0, 100));
    body_pose[3] = to_matrix(xform(0, 0, std::sqrt(0.5), std::sqrt(0.5), 20, 0, 150));
    std::vector<Mat> pose;
    CHECK(follow_pose(map, parents, bind, body_pose, pose) == 3 && pose.size() == 4);
    const double o[3] = {0, 0, 0};
    double q[3];
    apply(pose[2], o, q);
    CHECK(near(q[0], 20) && near(q[1], 0) && near(q[2], 150)); // copied from the body's upperarm_l
    apply(pose[3], o, q);
    CHECK(near(q[0], 20) && near(q[1], 30) && near(q[2], 150)); // the sleeve keeps its 30 along the arm, which now points along y
    // no bind matrices: an unmapped bone rides on its parent, mapped ones still follow
    CHECK(follow_pose(map, parents, {}, body_pose, pose) == 3);
    apply(pose[3], o, q);
    CHECK(near(q[0], 20) && near(q[1], 0) && near(q[2], 150));
    // a leader pose shorter than the map: those bones count as unmapped
    CHECK(follow_pose(map, parents, bind, std::vector<Mat>(2), pose) == 1);
}

static void test_skinning()
{
    // two bones: root at the origin, "arm" at z = 100; a vertex fully on the arm, one half and half
    Lod lod;
    lod.positions = {0, 0, 150, 0, 0, 150};
    lod.sections = {Section{0, 0, 0, 0, 2, 2, {0, 1}}};
    lod.first = {0, 1, 3};
    lod.influences = {{1, 1.0f}, {0, 0.5f}, {1, 0.5f}};
    const std::vector<Xform> local = {xform(0, 0, 0, 1, 0, 0, 0), xform(0, 0, 0, 1, 0, 0, 100)};
    std::vector<Mat> bind;
    for (const Mat& m : reference_component_space(local, {-1, 0}))
    {
        bind.push_back(inverse(m));
    }
    // the arm turns 90 degrees about X: (0, 0, 50) above it goes to (0, -50, 0) relative to it
    const double h = std::sqrt(0.5);
    std::vector<Mat> pose = {to_matrix(xform(0, 0, 0, 1, 0, 0, 0)), to_matrix(xform(h, 0, 0, h, 0, 0, 100))};
    Mat world; // the component stands at x = 1000
    world.m[3][0] = 1000;
    std::vector<float> out;
    skin(lod, bind, pose, world, out);
    CHECK(near(out[0], 1000) && near(out[1], -50) && near(out[2], 100));
    CHECK(near(out[3], 1000) && near(out[4], -25) && near(out[5], 125)); // halfway between rest and turned
    // reference pose in = rest positions out
    pose = reference_component_space(local, {-1, 0});
    skin(lod, bind, pose, Mat{}, out);
    CHECK(near(out[2], 150) && near(out[5], 150));
}

static void test_projection()
{
    View v;
    v.width = 1600;
    v.height = 900;
    v.fov = 90;
    std::vector<Screen> s;
    // camera at the origin looking down +X: straight ahead is the centre, 45 degrees right is the right edge
    project(v, {100, 0, 0, 100, 100, 0, 100, 0, 50, -100, 0, 0}, s);
    CHECK(near(s[0].x, 800) && near(s[0].y, 450) && near(s[0].depth, 100));
    CHECK(near(s[1].x, 1600));
    CHECK(near(s[2].x, 800) && near(s[2].y, 450 - 0.5 * 800)); // horizontal FOV: up 50 at 100 = 400 px at this aspect
    CHECK(s[3].depth < 0);
    // yaw 90: looking down +Y; pitch -90 not needed here
    v.rotation[1] = 90;
    project(v, {0, 100, 0, 100, 100, 0}, s);
    CHECK(near(s[0].x, 800) && near(s[1].x, 0)); // +X is now to the left
    // roll does not move the centre
    v.rotation[2] = 30;
    project(v, {0, 100, 0}, s);
    CHECK(near(s[0].x, 800) && near(s[0].y, 450));
}

static void test_depth_and_brush()
{
    View v;
    v.width = 400;
    v.height = 400;
    v.fov = 90;
    // a front quad at x = 100 and one behind it at x = 200, both covering the centre
    const std::vector<float> world = {100, -50, -50, 100, 50, -50, 100, 50, 50, 100, -50, 50, 200, -10, -10, 200, 10, -10, 200, 10, 10, 200, -10, 10, 200, 0, 0};
    const std::vector<uint32_t> idx = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    std::vector<Screen> s;
    project(v, world, s);
    DepthBuffer d;
    d.resize(400, 400, 0.5f);
    d.triangles(s, idx);
    CHECK(d.visible(s[0]) && d.visible(s[2]));
    CHECK(!d.visible(s[8])); // the centre of the back quad is behind the front quad
    std::vector<uint8_t> vis(s.size());
    for (size_t i = 0; i < s.size(); ++i)
    {
        vis[i] = d.visible(s[i]) ? 1 : 0;
    }
    const auto hit = brush(s, vis, 200, 200, 30);
    CHECK(hit.empty()); // only hidden vertices near the centre
    const auto all = brush(s, {}, 200, 200, 30);
    CHECK(all.size() >= 1);

    CHECK(weight_color(0.0f) == 0xFF0000FFu);
    CHECK(weight_color(1.0f) == 0xFFFF0000u);
    CHECK((weight_color(0.5f, 0.5f) >> 24) == 128);
}

static void test_selection()
{
    const TestMesh m = make_mesh(4);
    Lod lod;
    lod.sections = m.sections;
    lod.positions = m.positions;
    const std::vector<uint8_t> data = encode_fixed(m, 4, 1, 1);
    CHECK(decode_weights(data.data(), data.size(), nullptr, 0, lod).ok);
    std::vector<uint8_t> sel(lod.vertex_count(), 0);
    sel[0] = sel[1] = 1;
    const auto shares = selection_bones(lod, sel);
    CHECK(!shares.empty());
    double total = 0;
    for (const auto& b : shares)
    {
        total += b.weight;
    }
    CHECK(near(total, 2.0, 1e-3)); // two vertices, full weight each
}

// ---- the finder on fake engine memory --------------------------------------------------------------------

struct Layout
{
    bool refcount_base; // UE5: FSkeletalMeshLODRenderData : FRefCountBase (vtable + count before the sections)
    uint32_t stride;    // sizeof(FSkelMeshRenderSection)
    uint32_t bv, bm, nv;
    int sections;
};

static uintptr_t build_fake_mesh(const TestMesh& m, const Layout& L, FakeGpu& gpu, int bones, bool gpu_buffers, std::vector<float>* bind_out)
{
    // sections
    const int ns = L.sections;
    uint8_t* sec = alloc(L.stride * ns + 0x100);
    std::vector<uint16_t*> maps;
    for (int i = 0; i < ns; ++i)
    {
        const Section& s = m.sections[i];
        uint8_t* e = sec + i * L.stride;
        put<uint16_t>(e, 0, s.material);
        put<uint32_t>(e, 4, s.base_index);
        put<uint32_t>(e, 8, s.num_triangles);
        put<uint8_t>(e, 12, 1); // bRecomputeTangent / bCastShadow ...
        put<uint32_t>(e, L.bv, s.base_vertex);
        auto* map = reinterpret_cast<uint16_t*>(alloc(s.bone_map.size() * 2));
        std::memcpy(map, s.bone_map.data(), s.bone_map.size() * 2);
        put_arr(e, L.bm - 16, nullptr, 0); // ClothMappingData (empty) before the bone map
        put_arr(e, L.bm, map, static_cast<int32_t>(s.bone_map.size()));
        put<uint32_t>(e, L.nv, s.num_vertices);
        put<int32_t>(e, L.nv + 4, s.max_influences);
    }
    // sub-mesh of only `ns` sections: vertex/triangle data of those sections
    TestMesh sub = m;
    sub.sections.resize(static_cast<size_t>(ns));
    const uint32_t nverts = section_vertices(sub.sections);
    sub.positions.resize(nverts * 3);
    sub.weights.resize(nverts);
    sub.indices.resize(section_triangles(sub.sections) * 3);

    uint8_t* lod = alloc(0x600);
    const size_t base = L.refcount_base ? 0x10 : 0;
    if (L.refcount_base)
    {
        put<uintptr_t>(lod, 0, 0x140002000ull);
        put<int32_t>(lod, 8, 1);
    }
    put_arr(lod, base, sec, ns);
    // FMultiSizeIndexContainer { uint8 DataTypeSize; FRawStaticIndexBuffer16or32Interface* IndexBuffer; }
    std::vector<uint16_t> i16(sub.indices.begin(), sub.indices.end());
    uint8_t* ibuf_obj = alloc(0x60);
    put<uintptr_t>(ibuf_obj, 0, 0x140003000ull);
    put<uint8_t>(lod, base + 0x10, 2);
    put<uintptr_t>(lod, base + 0x18, reinterpret_cast<uintptr_t>(ibuf_obj));
    // positions: FVertexBuffer::VertexBufferRHI, ..., Data, Stride, NumVertices
    const std::vector<uint8_t> pos_bytes = bytes_of(sub.positions);
    const std::vector<uint8_t> w_bytes = encode_fixed(sub, 4, 1, 1);
    if (gpu_buffers)
    {
        put<uintptr_t>(ibuf_obj, 0x18, reinterpret_cast<uintptr_t>(gpu.make(bytes_of(i16))));
        put<uintptr_t>(lod, base + 0x80, reinterpret_cast<uintptr_t>(gpu.make(pos_bytes)));
        put<uintptr_t>(lod, base + 0x200, reinterpret_cast<uintptr_t>(gpu.make(w_bytes, 0x18)));
        // a colour buffer (4 bytes per vertex) and a tangent buffer (8 per vertex) to confuse the finder
        put<uintptr_t>(lod, base + 0x140, reinterpret_cast<uintptr_t>(gpu.make(std::vector<uint8_t>(nverts * 4, 0x7F))));
        put<uintptr_t>(lod, base + 0x40, reinterpret_cast<uintptr_t>(gpu.make(std::vector<uint8_t>(nverts * 8, 0x80))));
    }
    else
    {
        // CPU copies (bAllowCPUAccess): plain data pointers
        uint8_t* pcpu = alloc(pos_bytes.size());
        std::memcpy(pcpu, pos_bytes.data(), pos_bytes.size());
        put<uintptr_t>(lod, base + 0x98, reinterpret_cast<uintptr_t>(pcpu));
        uint8_t* wcpu = alloc(w_bytes.size());
        std::memcpy(wcpu, w_bytes.data(), w_bytes.size());
        put<uintptr_t>(lod, base + 0x228, reinterpret_cast<uintptr_t>(wcpu));
    }
    put<uint32_t>(lod, base + 0xA0, 12);
    put<uint32_t>(lod, base + 0xA4, nverts);

    // FSkeletalMeshRenderData { TIndirectArray<FSkeletalMeshLODRenderData> LODRenderData; ... }
    uint8_t* lods = alloc(16);
    put<uintptr_t>(lods, 0, reinterpret_cast<uintptr_t>(lod));
    uint8_t* render = alloc(0x40);
    put_arr(render, 0, lods, 1);

    // USkeletalMesh: render data pointer and RefBasesInvMatrix somewhere in it, other arrays around
    uint8_t* mesh_obj = alloc(0x900);
    put<uintptr_t>(mesh_obj, 0, 0x140004000ull);
    const std::vector<int> other(bones, 0);
    int* junk = reinterpret_cast<int*>(alloc(bones * 4));
    put_arr(mesh_obj, 0x200, junk, bones); // an int array of bone count: not matrices
    auto* inv = reinterpret_cast<float*>(alloc(static_cast<size_t>(bones) * 64));
    for (int b = 0; b < bones; ++b)
    {
        float* f = inv + b * 16;
        f[0] = f[5] = f[10] = f[15] = 1.0f;
        f[14] = -static_cast<float>(b * 10); // translate -z * 10
    }
    if (bind_out)
    {
        bind_out->assign(inv, inv + bones * 16);
    }
    put_arr(mesh_obj, 0x3A0, inv, bones);
    put<uintptr_t>(mesh_obj, 0x6D8, reinterpret_cast<uintptr_t>(render));
    return reinterpret_cast<uintptr_t>(mesh_obj);
}

static void test_probe()
{
    const TestMesh m = make_mesh(8);
    const int bones = 6;
    {
        // UE 5 style: FRefCountBase, two sections of 0x90 bytes
        FakeGpu gpu;
        std::vector<float> bind;
        const uintptr_t mesh = build_fake_mesh(m, {true, 0x90, 0x10, 0x28, 0x38, 2}, gpu, bones, true, &bind);
        const ProbeResult r = probe(mesh, bones, fake_read, &gpu);
        CHECK(r.ok);
        CHECK(r.lod_index == 0 && r.lod_count == 1);
        CHECK(r.lod.sections.size() == 2 && r.lod.vertex_count() == 128);
        CHECK(r.lod.positions == m.positions);
        CHECK(r.lod.indices == m.indices);
        CHECK(!r.lod.first.empty() && r.lod.format.influences == 4);
        CHECK(r.bind_inverse.size() == static_cast<size_t>(bones) && near(r.bind_inverse[3].m[3][2], -30));
        CHECK(r.source == "GPU (fake)");
        // the sculptor writes back into the buffer the positions came from
        CHECK(r.positions_on_gpu && r.positions_bytes == 128 * 12 && gpu.buffers.count(r.positions_rhi) &&
              std::memcmp(gpu.buffers[r.positions_rhi].data(), m.positions.data(), r.positions_bytes) == 0);
        if (!r.ok || r.lod.first.empty() || r.lod.indices.empty())
        {
            std::printf("%s", r.report.c_str());
        }
    }
    {
        // UE 4.26 style: no refcount base, one section, other field offsets
        FakeGpu gpu;
        const uintptr_t mesh = build_fake_mesh(m, {false, 0x70, 0x14, 0x30, 0x40, 1}, gpu, bones, true, nullptr);
        const ProbeResult r = probe(mesh, bones, fake_read, &gpu);
        CHECK(r.ok && r.lod.vertex_count() == 64 && r.lod.sections.size() == 1);
        CHECK(!r.lod.first.empty());
        CHECK(r.lod.indices.size() == 49u * 6u);
        if (!r.ok || r.lod.first.empty())
        {
            std::printf("%s", r.report.c_str());
        }
    }
    {
        // CPU copies only (no GPU access): positions and weights found, no indices
        FakeGpu none;
        const uintptr_t mesh = build_fake_mesh(m, {true, 0x90, 0x10, 0x28, 0x38, 2}, none, bones, false, nullptr);
        const ProbeResult r = probe(mesh, bones, fake_read, nullptr);
        CHECK(r.ok && r.source == "CPU copy" && !r.positions_on_gpu); // not what the game draws: never written
        CHECK(r.lod.positions == m.positions && !r.lod.first.empty() && r.lod.indices.empty());
        if (!r.ok || r.lod.first.empty())
        {
            std::printf("%s", r.report.c_str());
        }
    }
    {
        // wrong bone count: the bone maps do not fit, nothing is taken
        FakeGpu gpu;
        const uintptr_t mesh = build_fake_mesh(m, {true, 0x90, 0x10, 0x28, 0x38, 2}, gpu, bones, true, nullptr);
        const ProbeResult r = probe(mesh, 3, fake_read, &gpu);
        CHECK(!r.ok);
        // not a mesh at all
        uint8_t* blank = alloc(0x2000);
        CHECK(!probe(reinterpret_cast<uintptr_t>(blank), bones, fake_read, &gpu).ok);
    }
}

int main()
{
    test_decode();
    test_buffers();
    test_matrices();
    test_follow_pose();
    test_skinning();
    test_projection();
    test_depth_and_brush();
    test_selection();
    test_probe();
    if (g_fail)
    {
        std::printf("%d check(s) failed\n", g_fail);
        return 1;
    }
    std::printf("mesh overlay maths and finder: all checks passed\n");
    return 0;
}
