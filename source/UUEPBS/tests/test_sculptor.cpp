// Host-side tests for the Real-time 3D Model Sculptor: the .ubsmorph file (core/morph_file: round trip,
// damage and other meshes refused, atomic save, make/apply with normals) and the sculpt (core/mesh_sculpt:
// move / rotate / scale in the world taken back through each vertex's skinning, the camera maths the
// mouse tools use, the 10-step undo and redo).
//   test_sculptor [work dir]
#include "core/mesh_sculpt.hpp"
#include "core/morph_file.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace uuepbs;
using namespace uuepbs::mesh;
namespace fs = std::filesystem;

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

// A small strip of quads: 4 x 3 vertices in the XZ plane, two triangles per quad.
static void grid(std::vector<float>& xyz, std::vector<uint32_t>& idx)
{
    xyz.clear();
    idx.clear();
    for (int z = 0; z < 3; ++z)
    {
        for (int x = 0; x < 4; ++x)
        {
            xyz.insert(xyz.end(), {x * 10.0f, 0.0f, z * 10.0f + 100.0f});
        }
    }
    for (int z = 0; z < 2; ++z)
    {
        for (int x = 0; x < 3; ++x)
        {
            const uint32_t a = z * 4 + x, b = a + 1, c = a + 4, d = c + 1;
            idx.insert(idx.end(), {a, c, b, b, c, d});
        }
    }
}

static void test_file(const fs::path& dir)
{
    using namespace uuepbs::morph;
    CHECK(crc32("123456789", 9) == 0xCBF43926u); // the standard check value
    std::vector<float> rest, sculpted;
    std::vector<uint32_t> idx;
    grid(rest, idx);
    sculpted = rest;
    sculpted[5 * 3 + 1] += 2.0f; // vertex 5 out along Y
    sculpted[6 * 3 + 1] += 1.0f;
    sculpted[7 * 3] += 0.00001f; // under epsilon
    File f = make("/Game/W/SK_Jacket.SK_Jacket", 0, rest, sculpted, idx);
    CHECK(f.deltas.size() >= 2 && f.vertex_count == 12 && f.positions_crc == positions_crc(rest) && f.normals);
    bool has5 = false, has7 = false;
    for (const Delta& d : f.deltas)
    {
        has5 |= d.vertex == 5 && near(d.position[1], 2.0);
        has7 |= d.vertex == 7 && std::fabs(d.position[0]) > 0.0f;
    }
    CHECK(has5 && !has7);
    // a neighbour of a moved vertex keeps its place but its normal turns: kept with a zero position delta
    bool tilted = false;
    for (const Delta& d : f.deltas)
    {
        tilted |= d.vertex == 1 && d.position[0] == 0.0f && d.position[1] == 0.0f && d.position[2] == 0.0f &&
                  (d.normal[0] != 0.0f || d.normal[1] != 0.0f || d.normal[2] != 0.0f);
    }
    CHECK(tilted);
    for (size_t i = 1; i < f.deltas.size(); ++i)
    {
        CHECK(f.deltas[i - 1].vertex < f.deltas[i].vertex);
    }

    const std::string bytes = encode(f);
    CHECK(bytes.size() == 40 + 28 /* path, padded */ + 28 * f.deltas.size() + 4);
    CHECK(std::memcmp(bytes.data(), "UBSMORPH", 8) == 0);
    File back;
    std::string why;
    CHECK(decode(bytes, back, &why) && back.mesh_path == f.mesh_path && back.deltas.size() == f.deltas.size() && back.positions_crc == f.positions_crc);
    CHECK(std::memcmp(back.deltas.data(), f.deltas.data(), f.deltas.size() * sizeof(Delta)) == 0);
    std::string bad = bytes;
    bad[bad.size() / 2] ^= 0x40;
    CHECK(!decode(bad, back, &why) && !why.empty());
    CHECK(!decode(bytes.substr(0, bytes.size() - 1), back));
    CHECK(!decode("UBSMORPX" + bytes.substr(8), back));
    CHECK(!decode(std::string(), back));

    // apply: back to the sculpt, half way at 0.5, refused on another mesh
    std::vector<float> out = rest;
    CHECK(apply(f, rest, out, 1.0f, &why));
    CHECK(near(out[5 * 3 + 1], 2.0) && near(out[6 * 3 + 1], 1.0) && near(out[0], rest[0]));
    out = rest;
    CHECK(apply(f, rest, out, 0.5f) && near(out[5 * 3 + 1], 1.0));
    std::vector<float> other = rest;
    other[0] += 0.5f; // a mod update moved a vertex
    CHECK(!fits(f, other, &why) && !why.empty() && !apply(f, other, out));
    other = rest;
    other.resize(other.size() - 3); // fewer vertices
    CHECK(!fits(f, other));

    // save / load, atomically: the old file stays until the new one is complete, no temp file left
    std::error_code ec;
    fs::remove_all(dir, ec);
    const fs::path file = dir / "morphs" / "k" / "Jacket bulge.ubsmorph";
    CHECK(save(file, f, &why));
    CHECK(load(file, back, &why) && back.deltas.size() == f.deltas.size());
    f.deltas.resize(1);
    CHECK(save(file, f) && load(file, back) && back.deltas.size() == 1);
    size_t files = 0;
    for (const auto& e : fs::directory_iterator(file.parent_path()))
    {
        (void)e;
        ++files;
    }
    CHECK(files == 1);
    CHECK(!load(dir / "missing.ubsmorph", back, &why));
    File empty = make("", 0, rest, rest, idx);
    CHECK(empty.deltas.empty() && decode(encode(empty), back) && back.deltas.empty());

    CHECK(file_stem("Jacket: bulge?") == "Jacket_ bulge_");
    CHECK(file_stem("") == "morph" && file_stem("..") != ".." && file_stem(std::string(200, 'a')).size() <= 80);
}

static Lod two_bone_lod()
{
    Lod lod;
    std::vector<uint32_t> idx;
    grid(lod.positions, idx);
    lod.indices = idx;
    lod.first.push_back(0);
    for (size_t v = 0; v < lod.vertex_count(); ++v)
    {
        lod.influences.push_back({static_cast<uint16_t>(v < 4 ? 0 : 1), 1.0f}); // bottom row on bone 0, the rest on bone 1
        lod.first.push_back(static_cast<uint32_t>(lod.influences.size()));
    }
    return lod;
}

static void world_of(const Lod& lod, const std::vector<Mat>& skinning, const Mat& to_world, const std::vector<float>& pos, size_t v, double out[3])
{
    const double p[3] = {pos[v * 3], pos[v * 3 + 1], pos[v * 3 + 2]};
    apply(vertex_matrix(lod, skinning, v, to_world), p, out);
}

static void test_sculpt()
{
    Lod lod = two_bone_lod();
    // bone 1 posed: turned 90 degrees about Z and lifted; the component moved in the world
    Mat turn;
    turn.m[0][0] = 0, turn.m[0][1] = 1, turn.m[1][0] = -1, turn.m[1][1] = 0;
    turn.m[3][2] = 20;
    const std::vector<Mat> skinning = {Mat{}, turn};
    const Mat to_world = translation(1000, 2000, 0);

    // vertex_matrix agrees with skin()
    std::vector<float> skinned;
    skin(lod, std::vector<Mat>{Mat{}, Mat{}}, skinning, to_world, skinned);
    for (size_t v = 0; v < lod.vertex_count(); ++v)
    {
        double w[3];
        world_of(lod, skinning, to_world, lod.positions, v, w);
        CHECK(near(w[0], skinned[v * 3]) && near(w[1], skinned[v * 3 + 1]) && near(w[2], skinned[v * 3 + 2]));
    }

    Sculpt s;
    s.reset(lod.positions);
    CHECK(s.empty() && !s.undo() && !s.redo());
    const auto worldOf = [&](uint32_t v) { return vertex_matrix(lod, skinning, v, to_world); };

    // move vertices 5 and 6 (bone 1) by +5 world X: in the world they move along X, in reference space along -Y
    const std::vector<uint32_t> sel = {5, 6};
    double pivot[3];
    CHECK(s.begin(Sculpt::Tool::Move, sel, worldOf, pivot) && s.active());
    double w5[3];
    world_of(lod, skinning, to_world, lod.positions, 5, w5);
    s.transform(translation(2, 0, 0));
    s.transform(translation(5, 0, 0)); // always from the start
    double now5[3];
    world_of(lod, skinning, to_world, s.positions(), 5, now5);
    CHECK(near(now5[0], w5[0] + 5) && near(now5[1], w5[1]) && near(now5[2], w5[2]));
    CHECK(near(s.positions()[5 * 3 + 1], lod.positions[5 * 3 + 1] - 5) && near(s.positions()[5 * 3], lod.positions[5 * 3]));
    s.commit();
    CHECK(s.moved() == 2 && s.undo_steps() == 1 && !s.active());

    // cancel puts the transform back, one step stays
    CHECK(s.begin(Sculpt::Tool::Scale, sel, worldOf, pivot));
    s.transform(scale_about(pivot, 3.0));
    s.cancel();
    world_of(lod, skinning, to_world, s.positions(), 5, now5);
    CHECK(near(now5[0], w5[0] + 5) && s.undo_steps() == 1);

    // scale about the pivot (the mean): the pair moves apart, the pivot stays
    const std::vector<float> before = s.positions();
    CHECK(s.begin(Sculpt::Tool::Scale, sel, worldOf, pivot));
    double a[3], b[3];
    world_of(lod, skinning, to_world, s.positions(), 5, a);
    world_of(lod, skinning, to_world, s.positions(), 6, b);
    CHECK(near(pivot[0], (a[0] + b[0]) / 2) && near(pivot[1], (a[1] + b[1]) / 2));
    s.transform(scale_about(pivot, 2.0));
    double a2[3], b2[3];
    world_of(lod, skinning, to_world, s.positions(), 5, a2);
    world_of(lod, skinning, to_world, s.positions(), 6, b2);
    const double d1 = std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]), d2 = std::hypot(a2[0] - b2[0], a2[1] - b2[1], a2[2] - b2[2]);
    CHECK(near(d2, d1 * 2) && near((a2[0] + b2[0]) / 2, pivot[0]) && near((a2[1] + b2[1]) / 2, pivot[1]));
    s.commit();
    CHECK(s.undo_steps() == 2);
    // wheel notches merge into the step before when they move the same vertices
    CHECK(s.begin(Sculpt::Tool::Scale, sel, worldOf, pivot));
    s.transform(scale_about(pivot, 1.1));
    s.commit(true);
    CHECK(s.undo_steps() == 2);
    CHECK(s.undo() && s.positions() == before); // both notches and the drag go in one step
    CHECK(s.redo() && s.positions() != before && !s.redo());

    // rotation: +90 degrees about forward turns right into up
    View view;
    view.width = 1920, view.height = 1080, view.fov = 90;
    const Axes ax = view_axes(view);
    CHECK(near(ax.forward[0], 1) && near(ax.right[1], 1) && near(ax.up[2], 1));
    const double origin[3] = {0, 0, 0};
    const Mat r = rotation_about(origin, ax.forward, 3.14159265358979 / 2);
    double q[3];
    apply(r, ax.right, q);
    CHECK(near(q[0], ax.up[0]) && near(q[1], ax.up[1]) && near(q[2], ax.up[2]));
    apply(r, ax.forward, q);
    CHECK(near(q[0], 1) && near(q[1], 0) && near(q[2], 0));
    // ... and on screen that is counter-clockwise: a point right of the pivot goes above it
    view.rotation[1] = 30, view.rotation[0] = -10, view.rotation[2] = 5;
    view.location[0] = -300;
    const Axes ax2 = view_axes(view);
    const double piv[3] = {view.location[0] + ax2.forward[0] * 200, view.location[1] + ax2.forward[1] * 200, view.location[2] + ax2.forward[2] * 200};
    const double p0[3] = {piv[0] + ax2.right[0] * 20, piv[1] + ax2.right[1] * 20, piv[2] + ax2.right[2] * 20};
    double p1[3];
    apply(rotation_about(piv, ax2.forward, 0.3), p0, p1);
    std::vector<Screen> sc;
    project(view, {static_cast<float>(piv[0]), static_cast<float>(piv[1]), static_cast<float>(piv[2]), static_cast<float>(p0[0]),
                   static_cast<float>(p0[1]), static_cast<float>(p0[2]), static_cast<float>(p1[0]), static_cast<float>(p1[1]),
                   static_cast<float>(p1[2])},
            sc);
    const double turned = screen_angle(sc[0].x, sc[0].y, sc[2].x, sc[2].y) - screen_angle(sc[0].x, sc[0].y, sc[1].x, sc[1].y);
    CHECK(near(turned, 0.3, 1e-3));
    // pixel_size: a move of pixel_size * 100 along right shows as 100 pixels
    const double px = pixel_size(view, 200.0);
    const double p2[3] = {piv[0] + ax2.right[0] * px * 100, piv[1] + ax2.right[1] * px * 100, piv[2] + ax2.right[2] * px * 100};
    project(view, {static_cast<float>(piv[0]), static_cast<float>(piv[1]), static_cast<float>(piv[2]), static_cast<float>(p2[0]),
                   static_cast<float>(p2[1]), static_cast<float>(p2[2])},
            sc);
    CHECK(near(sc[1].x - sc[0].x, 100.0, 0.05) && near(sc[1].y, sc[0].y, 0.05));
    const double p3[3] = {piv[0] + ax2.up[0] * px * 50, piv[1] + ax2.up[1] * px * 50, piv[2] + ax2.up[2] * px * 50};
    project(view, {static_cast<float>(piv[0]), static_cast<float>(piv[1]), static_cast<float>(piv[2]), static_cast<float>(p3[0]),
                   static_cast<float>(p3[1]), static_cast<float>(p3[2])},
            sc);
    CHECK(near(sc[0].y - sc[1].y, 50.0, 0.05)); // square pixels

    // scale along one axis: only that component changes, the pivot stays
    {
        const double pv[3] = {10, 20, 30}, axis[3] = {0, 0, 2}, p[3] = {13, 24, 35};
        apply(scale_along(pv, axis, 3.0), p, q);
        CHECK(near(q[0], 13) && near(q[1], 24) && near(q[2], 45));
        apply(scale_along(pv, axis, 3.0), pv, q);
        CHECK(near(q[0], 10) && near(q[1], 20) && near(q[2], 30));
    }

    // undo keeps 10 steps; a new step drops the redo
    s.reset(lod.positions);
    for (int i = 0; i < 14; ++i)
    {
        CHECK(s.begin(Sculpt::Tool::Move, {static_cast<uint32_t>(i % 12)}, worldOf, pivot));
        s.transform(translation(0, 0, 1));
        s.commit();
    }
    CHECK(s.undo_steps() == kUndoSteps);
    int undone = 0;
    while (s.undo())
    {
        ++undone;
    }
    CHECK(undone == 10 && s.moved() == 4); // the first 4 steps (vertices 0 to 3) fell off the undo and stay
    s.redo();
    CHECK(s.redo_steps() == 9);
    CHECK(s.begin(Sculpt::Tool::Move, {0}, worldOf, pivot));
    s.transform(translation(0, 0, 1));
    s.commit();
    CHECK(s.redo_steps() == 0);
    // an empty transform is no step; undo while transforming cancels it
    const size_t steps = s.undo_steps();
    CHECK(s.begin(Sculpt::Tool::Rotate, {1, 2}, worldOf, pivot));
    s.commit();
    CHECK(s.undo_steps() == steps);
    const std::vector<float> keep = s.positions();
    CHECK(s.begin(Sculpt::Tool::Move, {1, 2}, worldOf, pivot));
    s.transform(translation(4, 4, 4));
    CHECK(s.undo() && !s.active() && s.positions() == keep && s.undo_steps() == steps);
    // clear: back to rest in one step, undoable
    CHECK(s.clear() && s.empty() && s.undo() && s.positions() == keep);
    CHECK(!s.begin(Sculpt::Tool::Move, {}, worldOf, pivot) && !s.begin(Sculpt::Tool::Move, {999}, worldOf, pivot));
}

int main(int argc, char** argv)
{
    const fs::path root = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "uuepbs_sculptor_test";
    test_file(root);
    test_sculpt();
    std::printf(g_fail ? "%d failure(s)\n" : "sculptor: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
