// Host-side tests for the Real-time 3D Model Sculptor: the .ubsmorph file (core/morph_file: round trip,
// damage and other meshes refused, atomic save, make/apply with normals) and the sculpt (core/mesh_sculpt:
// move / rotate / scale in the world taken back through each vertex's skinning, the camera maths the
// mouse tools use, the 10-step undo and redo), the sculptor's foundations (core/mesh_topology: welded seams,
// neighbours, normals, the surface under the cursor; stroke undo; the changed runs written to the game).
//   test_sculptor [work dir]
#include "core/mesh_sculpt.hpp"
#include "core/mesh_topology.hpp"
#include "core/morph_file.hpp"

#include <algorithm>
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

// The grid with its middle column split in two, as a UV seam does: vertices 1 and 5 and 9 get copies 12 13 14
// that the right half's triangles use.
static void seam_grid(std::vector<float>& xyz, std::vector<uint32_t>& idx)
{
    grid(xyz, idx);
    for (const uint32_t v : {1u, 5u, 9u})
    {
        xyz.insert(xyz.end(), {xyz[v * 3], xyz[v * 3 + 1], xyz[v * 3 + 2]});
    }
    // quads x = 1..2 (triangles 2, 3 and 8, 9) use the copies
    for (const size_t t : {2u, 3u, 8u, 9u})
    {
        for (int k = 0; k < 3; ++k)
        {
            uint32_t& i = idx[t * 3 + k];
            i = i == 1 ? 12 : i == 5 ? 13 : i == 9 ? 14 : i;
        }
    }
}

static void test_topology()
{
    std::vector<float> xyz;
    std::vector<uint32_t> idx;
    seam_grid(xyz, idx);
    Topology t;
    t.build(xyz, idx);
    CHECK(t.vertex_count() == 15 && t.group_count() == 12 && t.welded_groups() == 3 && t.triangle_count() == 12);
    CHECK(t.group_of(1) == t.group_of(12) && t.group_of(5) == t.group_of(13) && t.group_of(9) == t.group_of(14) && t.group_of(1) != t.group_of(2));
    // a point a hair away (rounding) still welds; one 0.1 cm away does not
    {
        std::vector<float> near_xyz = xyz;
        near_xyz[12 * 3] += 0.0004f;
        near_xyz[13 * 3] += 0.1f;
        Topology u;
        u.build(near_xyz, idx);
        CHECK(u.group_of(1) == u.group_of(12) && u.group_of(5) != u.group_of(13) && u.welded_groups() == 2);
    }
    // expand / spread: one vertex of a split point brings its copies
    const std::vector<uint32_t> e = t.expand({5, 0});
    CHECK((e == std::vector<uint32_t>{0, 5, 13}));
    std::vector<uint8_t> flags(15, 0);
    t.spread({13}, 1, flags);
    CHECK(flags[5] == 1 && flags[13] == 1 && flags[4] == 0);
    // neighbours across the seam: the middle point (5 / 13) touches 1 4 6 9, and 2 (through the copies), 8
    const uint32_t g = t.group_of(5);
    std::vector<uint32_t> nb(t.neighbours().begin() + t.neighbour_first(g), t.neighbours().begin() + t.neighbour_first(g + 1));
    std::vector<uint32_t> want;
    for (const uint32_t v : {1u, 2u, 4u, 6u, 8u, 9u})
    {
        want.push_back(t.group_of(v));
    }
    std::sort(nb.begin(), nb.end());
    std::sort(want.begin(), want.end());
    CHECK(nb == want);
    // normals: the grid lies in XZ, so every normal is along Y (one sign for all), the same for welded copies
    std::vector<float> normals;
    t.normals(xyz, idx, normals);
    CHECK(normals.size() == 45);
    bool flat = true;
    for (size_t v = 0; v < 15; ++v)
    {
        flat = flat && near(std::fabs(normals[v * 3 + 1]), 1.0, 1e-6) && near(normals[v * 3 + 1], normals[1], 1e-9);
    }
    CHECK(flat);
    double n5[3];
    CHECK(t.normal(g, xyz, idx, n5) && near(std::fabs(n5[1]), 1.0, 1e-9));
    // a fold along the seam: the split point's normal takes both sides
    std::vector<float> bent = xyz;
    for (const uint32_t v : {2u, 6u, 10u, 3u, 7u, 11u})
    {
        bent[v * 3 + 1] -= (bent[v * 3] - 10.0f); // the right half tilts up out of the plane
    }
    double nf[3];
    CHECK(t.normal(g, bent, idx, nf) && std::fabs(nf[0]) > 0.1 && std::fabs(nf[1]) > 0.5);
    // a transform of a seam point moves both copies: the overlay expands the selection before begin()
    Sculpt sc;
    sc.reset(xyz);
    const std::vector<Mat> worlds(t.expand({5}).size(), Mat{});
    double pivot[3];
    CHECK(sc.begin_with(Sculpt::Tool::Move, t.expand({5}), worlds, pivot));
    sc.transform(translation(0, 3, 0));
    sc.commit();
    CHECK(near(sc.positions()[5 * 3 + 1], 3.0) && near(sc.positions()[13 * 3 + 1], 3.0) && sc.moved() == 2);
}

static void test_surface()
{
    std::vector<float> xyz;
    std::vector<uint32_t> idx;
    grid(xyz, idx); // x 0..30, z 100..120, in the plane y = 0
    Topology t;
    t.build(xyz, idx);
    View view;
    view.location[0] = 15, view.location[1] = -200, view.location[2] = 110;
    view.rotation[1] = 90; // looking along +Y at the grid
    view.width = 400, view.height = 300;
    std::vector<Screen> screen;
    project(view, xyz, screen);
    DepthBuffer depth;
    depth.resize(view.width, view.height, 0.5f);
    depth.clear();
    depth.triangles(screen, idx);
    std::vector<Screen> target;
    project(view, {12.0f, 0.0f, 104.0f}, target); // inside the first quad's... second triangle (b c d of quad 1)
    const SurfaceHit hit = surface_at(depth, view, screen, xyz, idx, target[0].x, target[0].y, &t);
    CHECK(hit.ok && hit.triangle != kNoTriangle);
    CHECK(hit.ok && near(hit.point[0], 12.0, 0.6) && near(hit.point[1], 0.0, 1e-6) && near(hit.point[2], 104.0, 0.6));
    CHECK(hit.ok && near(hit.normal[1], -1.0, 1e-6) && near(hit.face_normal[1], -1.0, 1e-6)); // toward the camera
    CHECK(hit.ok && near(hit.depth, 200.0, 0.5));
    CHECK(hit.ok && near(hit.weights[0] + hit.weights[1] + hit.weights[2], 1.0, 1e-9));
    // the triangle it names really holds the point
    if (hit.ok)
    {
        const uint32_t* c = &idx[hit.triangle * 3];
        double lo[3] = {1e9, 1e9, 1e9}, hi[3] = {-1e9, -1e9, -1e9};
        for (int k = 0; k < 3; ++k)
        {
            for (int i = 0; i < 3; ++i)
            {
                lo[i] = std::min(lo[i], static_cast<double>(xyz[c[k] * 3 + i]));
                hi[i] = std::max(hi[i], static_cast<double>(xyz[c[k] * 3 + i]));
            }
        }
        CHECK(hit.point[0] >= lo[0] - 1e-6 && hit.point[0] <= hi[0] + 1e-6 && hit.point[2] >= lo[2] - 1e-6 && hit.point[2] <= hi[2] + 1e-6);
    }
    // seen from behind, the normal still faces the camera
    View back = view;
    back.location[1] = 200;
    back.rotation[1] = -90;
    project(back, xyz, screen);
    depth.clear();
    depth.triangles(screen, idx);
    project(back, {12.0f, 0.0f, 104.0f}, target);
    const SurfaceHit b = surface_at(depth, back, screen, xyz, idx, target[0].x, target[0].y, &t);
    CHECK(b.ok && near(b.normal[1], 1.0, 1e-6));
    // off the mesh: nothing
    CHECK(!surface_at(depth, view, screen, xyz, idx, 5.0f, 5.0f, &t).ok);
    CHECK(depth.triangle_at(-10.0f, 3.0f) == kNoTriangle && depth.triangle_at(5000.0f, 3.0f) == kNoTriangle);
}

static void test_stroke()
{
    std::vector<float> xyz;
    std::vector<uint32_t> idx;
    grid(xyz, idx);
    Sculpt sc;
    sc.reset(xyz);
    sc.stroke_begin();
    CHECK(sc.stroking());
    const float a[3] = {1, 2, 3}, b[3] = {4, 5, 6}, c[3] = {7, 8, 9};
    sc.stroke_set(2, a); // dab 1
    sc.stroke_set(3, b);
    sc.stroke_set(2, c); // dab 2 touches vertex 2 again
    sc.stroke_set(99, c); // outside the mesh: ignored
    CHECK(sc.stroke_touched() == 2 && sc.positions()[2 * 3] == 7.0f);
    sc.stroke_end();
    CHECK(!sc.stroking() && sc.undo_steps() == 1 && sc.moved() == 2);
    CHECK(sc.undo() && sc.positions()[2 * 3] == xyz[2 * 3] && sc.positions()[3 * 3 + 1] == xyz[3 * 3 + 1] && sc.moved() == 0);
    CHECK(sc.redo() && sc.positions()[2 * 3 + 2] == 9.0f && sc.positions()[3 * 3] == 4.0f);
    // cancel puts every touched vertex back; undo during a stroke cancels it
    sc.stroke_begin();
    sc.stroke_set(0, a);
    sc.stroke_cancel();
    CHECK(sc.positions()[0] == xyz[0] && sc.undo_steps() == 1);
    sc.stroke_begin();
    sc.stroke_set(0, a);
    CHECK(sc.undo() && !sc.stroking() && sc.positions()[0] == xyz[0] && sc.undo_steps() == 1);
    // a stroke that ends where it started is no undo step
    const float start[3] = {sc.positions()[6], sc.positions()[7], sc.positions()[8]};
    sc.stroke_begin();
    sc.stroke_set(2, a);
    sc.stroke_set(2, start);
    const size_t before = sc.undo_steps();
    sc.stroke_end();
    CHECK(sc.undo_steps() == before);
    // a transform ends a stroke (kept); strokes count toward the 10 undo steps
    sc.stroke_begin();
    sc.stroke_set(1, b);
    double pivot[3];
    CHECK(sc.begin_with(Sculpt::Tool::Move, {4}, {Mat{}}, pivot));
    CHECK(!sc.stroking() && sc.positions()[1 * 3] == 4.0f);
    sc.cancel();
    for (int i = 0; i < 14; ++i)
    {
        sc.stroke_begin();
        const float p[3] = {static_cast<float>(i), 0, 0};
        sc.stroke_set(5, p);
        sc.stroke_end();
    }
    CHECK(sc.undo_steps() == kUndoSteps);
}

static void test_runs()
{
    std::vector<float> have(300 * 3, 0.0f), want = have;
    CHECK(changed_runs(want, have).empty());
    for (const size_t v : {3u, 5u, 100u, 101u, 140u, 299u})
    {
        want[v * 3 + 1] = 1.0f;
    }
    const std::vector<Run> runs = changed_runs(want, have, 32, 64);
    // 3 and 5 join (gap 1), 100 101 and 140 are 38 apart: two runs; 299 alone
    CHECK(runs.size() == 4);
    CHECK(runs.size() == 4 && runs[0].first == 3 && runs[0].count == 3 && runs[1].first == 100 && runs[1].count == 2 && runs[2].first == 140 &&
          runs[2].count == 1 && runs[3].first == 299 && runs[3].count == 1);
    const std::vector<Run> wide = changed_runs(want, have, 40, 64);
    CHECK(wide.size() == 3 && wide[1].first == 100 && wide[1].count == 41);
    // at most `most` runs: the closest join first (100..101 with 140, then 3..5 with them)
    const std::vector<Run> two = changed_runs(want, have, 0, 2);
    CHECK(two.size() == 2 && two[0].first == 3 && two[0].count == 138 && two[1].first == 299);
    // every changed vertex lies in a run
    size_t covered = 0;
    for (const Run& r : runs)
    {
        for (uint32_t v = r.first; v < r.first + r.count; ++v)
        {
            covered += std::memcmp(&want[v * 3], &have[v * 3], 12) != 0 ? 1 : 0;
        }
    }
    CHECK(covered == 6);
}

int main(int argc, char** argv)
{
    const fs::path root = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "uuepbs_sculptor_test";
    test_file(root);
    test_sculpt();
    test_topology();
    test_surface();
    test_stroke();
    test_runs();
    std::printf(g_fail ? "%d failure(s)\n" : "sculptor: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
