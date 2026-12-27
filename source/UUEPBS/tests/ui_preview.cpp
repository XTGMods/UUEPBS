// Headless run of the slider window contents with a tiny software rasterizer,
// so the layout can be checked (and asserts caught) without Windows.
#include "core/body_groups.hpp"
#include "core/character_names.hpp"
#include "core/costume_presets.hpp"
#include "core/looks.hpp"
#include "core/mirror.hpp"
#include "core/preset_library.hpp"
#include "core/presets.hpp"
#include "core/registry.hpp"
#include "core/proportions.hpp"
#include "ui/panel_view.hpp"
#include "ui/portraits.hpp"
#include "ui/skin.hpp"
#include "ui/soft_raster.hpp"

#include <chrono>

#include <imgui.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

using namespace uuepbs;

struct FakeHost : ui::PanelHost
{
    bool hook_active() override { return true; }
    std::string hook_text() override { return "pose hook on vtable 0x77ED320 slot 374 (+0xBB0), buffers +0x600, read index +0x648"; }
    void open_folder(const std::filesystem::path&) override {}
    void set_topmost(bool) override {}
};

struct FakeTargets : ui::TargetSource
{
    std::vector<ui::TargetChoice> targets() override
    {
        return {{"1A2B3C", "Roku (player)", "player", "BP_Rokuv3_C_0"}, {"4D5E6F", "Anca", "4D5E6F", "BP_NPC_Guard_C_2"}, {"778899", "Vendor", "778899", "BP_NPC_Vendor_C_1"}};
    }
    ui::TargetChoice current_target() override { return {"auto", "Roku (player)", "player", "BP_Rokuv3_C_0"}; }
    std::string identity_of(const std::string& key) override { return key == "4D5E6F" ? "Anca" : ""; }
    std::map<std::string, std::string> asked; // portrait requests: id -> file stem
    void request_portrait(const std::string& id, const std::string& stem, bool) override { asked[id] = stem; }
    std::map<std::string, std::string> thumbs; // thumbnail requests: preset -> character id
    void request_thumbnail(const std::string& id, const std::string& preset) override { thumbs[preset] = id; }
    void pick_target(const std::string&) override {}
    void refresh_targets() override {}
    void request_rescan() override {}
    std::string link_text() override { return "connected, script v2.0.0, 2 rigs"; }
    std::string hotkey_text() override { return "F6"; }
    bool hand_contact(HandOptions& out, bool& custom) override
    {
        out = hands;
        custom = true;
        return true;
    }
    void set_hand_contact(const HandOptions& o) override { hands = o; }
    std::vector<std::string> hand_status() override
    {
        return {"Playing: A_Sex-Solo_JerkMed-Futa-LoopA_Montage", "hand_r: on cock_02, 100% corrected, moved 31 cm, shoulder/arm helping",
                "hand_l: on thigh_l, 100% corrected, moved 22 cm"};
    }
    HandOptions hands{true};
    int auto_ground() override { return 1; }
    std::string physics = "follow";
    std::string physics_mode() override { return physics; }
    void set_physics_mode(const std::string& m) override { physics = m; }
    std::string physics_info() override { return "Roku (player): 1 Kawaii, 1 Rigid Body scaled"; }
};

// A stand-in preset thumbnail: a simple figure on a dark backdrop, written as an (uncompressed) PNG.
static void write_figure_png(const std::filesystem::path& file, float hips, float chest, float legs, uint32_t tint)
{
    const int W = 192, H = 256;
    std::vector<uint8_t> raw;
    raw.reserve(size_t(H) * (W * 4 + 1));
    const float r0 = ((tint >> 16) & 255) / 255.0f, g0 = ((tint >> 8) & 255) / 255.0f, b0 = (tint & 255) / 255.0f;
    auto ell = [](float x, float y, float cx, float cy, float rx, float ry) {
        const float dx = (x - cx) / rx, dy = (y - cy) / ry;
        return dx * dx + dy * dy <= 1.0f;
    };
    for (int y = 0; y < H; ++y)
    {
        raw.push_back(0);
        for (int x = 0; x < W; ++x)
        {
            const float fx = float(x), fy = float(y);
            const float cx = W * 0.5f;
            const float leg_top = 150.0f, leg_bot = 150.0f + 92.0f * legs;
            const bool body = ell(fx, fy, cx, 34, 15, 18) ||                                     // head
                              (fy > 50 && fy < 58 && std::fabs(fx - cx) < 6) ||                  // neck
                              ell(fx, fy, cx, 92, 26 + 4 * chest, 40) ||                         // torso
                              ell(fx, fy, cx - 14 * chest, 84, 12 * chest, 11 * chest) ||        // chest
                              ell(fx, fy, cx + 14 * chest, 84, 12 * chest, 11 * chest) ||
                              ell(fx, fy, cx, 138, 30 * hips, 24) ||                             // hips
                              (fy > leg_top && fy < leg_bot && (std::fabs(fx - (cx - 13 * hips)) < 9 * hips || std::fabs(fx - (cx + 13 * hips)) < 9 * hips)) ||
                              (fy > 62 && fy < 140 && (std::fabs(fx - (cx - 42)) < 5 || std::fabs(fx - (cx + 42)) < 5)); // arms
            const float shade = 0.55f + 0.45f * (1.0f - fy / H);
            const float bg = 0.07f + 0.05f * (fy / H);
            const float r = body ? r0 * shade : bg * 0.8f, g = body ? g0 * shade : bg * 1.1f, b = body ? b0 * shade : bg * 1.5f;
            raw.push_back(uint8_t(std::lround(std::min(1.0f, r) * 255)));
            raw.push_back(uint8_t(std::lround(std::min(1.0f, g) * 255)));
            raw.push_back(uint8_t(std::lround(std::min(1.0f, b) * 255)));
            raw.push_back(255);
        }
    }
    auto crc = [](const std::string& s) {
        uint32_t c = 0xFFFFFFFFu;
        for (unsigned char ch : s)
        {
            c ^= ch;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        return c ^ 0xFFFFFFFFu;
    };
    auto be32 = [](uint32_t v) { return std::string{char(v >> 24), char(v >> 16), char(v >> 8), char(v)}; };
    auto chunk = [&](const std::string& kind, const std::string& data) { return be32(uint32_t(data.size())) + kind + data + be32(crc(kind + data)); };
    std::string z = "\x78\x01";
    for (size_t i = 0; i < raw.size(); i += 65535)
    {
        const size_t n = std::min<size_t>(65535, raw.size() - i);
        z += char(i + n >= raw.size() ? 1 : 0);
        z += char(n & 255);
        z += char(n >> 8);
        z += char(~n & 255);
        z += char((~n >> 8) & 255);
        z.append(reinterpret_cast<const char*>(raw.data() + i), n);
    }
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw)
    {
        a = (a + v) % 65521;
        b = (b + a) % 65521;
    }
    z += be32((b << 16) | a);
    std::string png = "\x89PNG\r\n\x1a\n";
    png += chunk("IHDR", be32(W) + be32(H) + std::string{8, 6, 0, 0, 0});
    png += chunk("IDAT", z);
    png += chunk("IEND", "");
    std::ofstream(file, std::ios::binary).write(png.data(), std::streamsize(png.size()));
}

struct Canvas
{
    int w, h;
    std::vector<float> px; // rgb
    Canvas(int W, int H, ImVec4 bg) : w(W), h(H), px(size_t(W) * H * 3)
    {
        for (int i = 0; i < W * H; ++i)
        {
            px[i * 3 + 0] = bg.x;
            px[i * 3 + 1] = bg.y;
            px[i * 3 + 2] = bg.z;
        }
    }
};

static void sample(const ImTextureData* t, float u, float v, float out[4])
{
    const float x = u * t->Width - 0.5f, y = v * t->Height - 0.5f;
    const int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
    const float fx = x - x0, fy = y - y0;
    float acc[4] = {0, 0, 0, 0};
    for (int dy = 0; dy < 2; ++dy)
        for (int dx = 0; dx < 2; ++dx)
        {
            const int xi = std::min(std::max(x0 + dx, 0), t->Width - 1), yi = std::min(std::max(y0 + dy, 0), t->Height - 1);
            const float wgt = (dx ? fx : 1 - fx) * (dy ? fy : 1 - fy);
            const unsigned char* p = t->Pixels + (size_t(yi) * t->Width + xi) * t->BytesPerPixel;
            if (t->BytesPerPixel == 4)
                for (int c = 0; c < 4; ++c)
                    acc[c] += wgt * p[c] / 255.0f;
            else
            {
                acc[0] += wgt;
                acc[1] += wgt;
                acc[2] += wgt;
                acc[3] += wgt * p[0] / 255.0f;
            }
        }
    std::memcpy(out, acc, sizeof(acc));
}

static void raster(Canvas& cv, ImDrawData* dd)
{
    for (const ImDrawList* dl : dd->CmdLists)
    {
        for (const ImDrawCmd& cmd : dl->CmdBuffer)
        {
            if (cmd.UserCallback)
                continue;
            const auto* tex = reinterpret_cast<const ImTextureData*>(cmd.GetTexID());
            const int cx0 = std::max(0, (int)(cmd.ClipRect.x - dd->DisplayPos.x)), cy0 = std::max(0, (int)(cmd.ClipRect.y - dd->DisplayPos.y));
            const int cx1 = std::min(cv.w, (int)(cmd.ClipRect.z - dd->DisplayPos.x)), cy1 = std::min(cv.h, (int)(cmd.ClipRect.w - dd->DisplayPos.y));
            for (unsigned e = 0; e < cmd.ElemCount; e += 3)
            {
                const ImDrawVert* v[3];
                for (int k = 0; k < 3; ++k)
                    v[k] = &dl->VtxBuffer[cmd.VtxOffset + dl->IdxBuffer[cmd.IdxOffset + e + k]];
                const float ax = v[0]->pos.x, ay = v[0]->pos.y, bx = v[1]->pos.x, by = v[1]->pos.y, qx = v[2]->pos.x, qy = v[2]->pos.y;
                const float area = (bx - ax) * (qy - ay) - (by - ay) * (qx - ax);
                if (std::fabs(area) < 1e-8f)
                    continue;
                const int x0 = std::max(cx0, (int)std::floor(std::min({ax, bx, qx}))), x1 = std::min(cx1, (int)std::ceil(std::max({ax, bx, qx})));
                const int y0 = std::max(cy0, (int)std::floor(std::min({ay, by, qy}))), y1 = std::min(cy1, (int)std::ceil(std::max({ay, by, qy})));
                float col[3][4];
                for (int k = 0; k < 3; ++k)
                {
                    const ImU32 c = v[k]->col;
                    col[k][0] = ((c >> IM_COL32_R_SHIFT) & 0xFF) / 255.0f;
                    col[k][1] = ((c >> IM_COL32_G_SHIFT) & 0xFF) / 255.0f;
                    col[k][2] = ((c >> IM_COL32_B_SHIFT) & 0xFF) / 255.0f;
                    col[k][3] = ((c >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
                }
                for (int y = y0; y < y1; ++y)
                    for (int x = x0; x < x1; ++x)
                    {
                        const float px = x + 0.5f, py = y + 0.5f;
                        const float w0 = ((bx - px) * (qy - py) - (by - py) * (qx - px)) / area;
                        const float w1 = ((qx - px) * (ay - py) - (qy - py) * (ax - px)) / area;
                        const float w2 = 1 - w0 - w1;
                        if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f)
                            continue;
                        const float u = w0 * v[0]->uv.x + w1 * v[1]->uv.x + w2 * v[2]->uv.x;
                        const float tv = w0 * v[0]->uv.y + w1 * v[1]->uv.y + w2 * v[2]->uv.y;
                        float t[4] = {1, 1, 1, 1};
                        if (tex && tex->Pixels)
                            sample(tex, u, tv, t);
                        float s[4];
                        for (int c = 0; c < 4; ++c)
                            s[c] = (w0 * col[0][c] + w1 * col[1][c] + w2 * col[2][c]) * t[c];
                        float* d = &cv.px[(size_t(y) * cv.w + x) * 3];
                        for (int c = 0; c < 3; ++c)
                            d[c] = s[c] * s[3] + d[c] * (1 - s[3]);
                    }
            }
        }
    }
}

static void save_ppm(const Canvas& cv, const char* path)
{
    FILE* f = std::fopen(path, "wb");
    std::fprintf(f, "P6\n%d %d\n255\n", cv.w, cv.h);
    for (float p : cv.px)
    {
        const int b = (int)std::lround(std::pow(std::min(1.0f, std::max(0.0f, p)), 1.0f) * 255.0f);
        std::fputc(b, f);
    }
    std::fclose(f);
}

static void handle_textures(ImDrawData* dd)
{
    if (!dd->Textures)
        return;
    for (ImTextureData* t : *dd->Textures)
    {
        if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates)
        {
            t->SetTexID((ImTextureID)(intptr_t)t);
            t->SetStatus(ImTextureStatus_OK);
        }
        else if (t->Status == ImTextureStatus_WantDestroy)
        {
            t->SetTexID(ImTextureID_Invalid);
            t->SetStatus(ImTextureStatus_Destroyed);
        }
    }
}

int main(int argc, char** argv)
{
    const float dpi = argc > 1 ? std::strtof(argv[1], nullptr) : 1.25f;

    // skeleton + fake component
    std::vector<std::string> names;
    std::vector<int32_t> parents;
    std::vector<Xform> refpose;
    {
        std::ifstream f("roku_ref.txt");
        std::string line;
        while (std::getline(f, line))
        {
            std::istringstream in(line);
            std::string n;
            int p;
            Xform x = xf::identity();
            in >> n >> p >> x.rot[0] >> x.rot[1] >> x.rot[2] >> x.rot[3] >> x.pos[0] >> x.pos[1] >> x.pos[2] >> x.scl[0] >> x.scl[1] >> x.scl[2];
            names.push_back(n);
            parents.push_back(p);
            refpose.push_back(x);
        }
    }
    alignas(16) static unsigned char comp[0x1000] = {};
    comp[0] = 0x11; // fake vtable pointer
    // Optional: preview another game's skeleton from a bridge_in.txt (argv[2]).
    if (argc > 2)
    {
        std::ifstream bf(argv[2]);
        std::string line;
        bool primary = false;
        while (std::getline(bf, line))
        {
            std::istringstream in(line);
            std::string kind, item;
            std::getline(in, kind, '\t');
            if (kind == "rig")
            {
                std::string a, b, p;
                std::getline(in, a, '\t');
                std::getline(in, b, '\t');
                std::getline(in, p, '\t');
                primary = p == "1";
            }
            else if (primary && kind == "bones")
            {
                names.clear();
                while (std::getline(in, item, '\t'))
                    names.push_back(item);
            }
            else if (primary && kind == "parents")
            {
                parents.clear();
                while (std::getline(in, item, '\t'))
                    parents.push_back(std::stoi(item));
                break;
            }
        }
        refpose.assign(names.size(), xf::identity());
    }
    else
    {
        // Anatomy bones the reference skeleton lacks, so the Body tab shows its bone-built
        // "universal morphs" (core/bone_parts.hpp) under Groin.
        int pelvis = 0;
        for (int i = 0; i < (int)names.size(); ++i)
            if (names[i] == "pelvis")
                pelvis = i;
        auto add_bone = [&](const char* n, int parent, double x) {
            Xform b = xf::identity();
            b.pos[0] = x;
            names.push_back(n);
            parents.push_back(parent);
            refpose.push_back(b);
            return (int)names.size() - 1;
        };
        const int p1 = add_bone("Penis_01", pelvis, 4.0);
        const int p2 = add_bone("Penis_02", p1, 3.0);
        const int p3 = add_bone("Penis_03", p2, 3.0);
        add_bone("Penis_Glans", p3, 2.5);
        add_bone("Testicle_L", pelvis, 3.0);
        add_bone("Testicle_R", pelvis, 3.0);
    }
    const int nb = (int)names.size();
    static std::vector<Xform> pose;
    pose.assign(names.size(), xf::identity());
    RawArray arr{pose.data(), nb, nb};
    std::memcpy(comp + 0x600, &arr, sizeof(arr));
    Registry& reg = Registry::instance();
    reg.set_layout(PoseLayout{0x600, 0x648, 16, 96});
    std::string msg;
    reg.track((uintptr_t)comp, "CharacterMesh0", "BP_Rokuv3_C_0", names, parents, true, msg);
    reg.set_reference_pose((uintptr_t)comp, refpose);
    alignas(16) static unsigned char comp2[0x1000] = {};
    comp2[0] = 0x22;
    comp2[0xC] = 5;
    reg.track((uintptr_t)comp2, "C_shirt1", "BP_Rokuv3_C_0", names, parents, false, msg);

    auto set = [&](const char* b, double x, double y, double z, Spread s) {
        BoneEdit bs;
        bs.axis[0] = x;
        bs.axis[1] = y;
        bs.axis[2] = z;
        bs.spread = s;
        reg.set_bone(b, bs);
    };
    set("boob_l", 1.3, 1.3, 1.3, Spread::Chain);
    set("boob_r", 1.3, 1.3, 1.3, Spread::Chain);
    set("thigh_l", 1.0, 1.15, 1.15, Spread::Keep);
    set("thigh_r", 1.0, 1.15, 1.15, Spread::Keep);
    set("butt_l", 1.2, 1.2, 1.2, Spread::Chain);
    set("butt_r", 1.2, 1.2, 1.2, Spread::Chain);
    set("spine_01", 1.0, 0.9, 0.9, Spread::Keep);
    {
        EditBook b = reg.edits();
        b["boob_l"].edit.turn[2] = 12.5;
        b["boob_l"].edit.shift[1] = -1.25;
        b["boob_r"].edit = reg.mirror_edit("boob_l", b["boob_l"].edit);
        reg.replace_edits(b);
    }

    for (const auto& [id, v] : {std::pair{"height", 1.06}, {"head", 0.94}, {"leg_length", 1.08}, {"arm_length", 1.04}, {"muscle", 1.12},
                                {"upper_arm_girth", 1.15}, {"thigh_girth", 1.1}, {"penis_length", 1.2},
                                {"breast_cleavage", 0.3}, {"butt_lift", 0.25}, {"waist_width", 0.92},
                                {"camera_follow", 1.0}, {"camera_height", -15.0}, {"camera_distance", 1.2}})
    {
        const EditEntry e = scale_entry(id, v);
        reg.set_bone(e.bone, e.edit);
    }
    reg.on_pose_finalized(comp);

    // An NPC that was picked and edited earlier keeps its sliders (shown in Status > Edited characters).
    alignas(16) static unsigned char comp3[0x1000] = {};
    comp3[0] = 0x33;
    comp3[0xC] = 9;
    reg.set_active_actor("4D5E6F", "BP_NPC_Guard_C_2", "4D5E6F");
    reg.track((uintptr_t)comp3, "CharacterMesh0", "BP_NPC_Guard_C_2", names, parents, true, msg, "4D5E6F");
    set("spine_01", 1.1, 1.1, 1.1, Spread::Keep);
    set("head", 0.9, 0.9, 0.9, Spread::Chain);
    reg.set_morph("Muscle", 0.6);
    reg.set_actor_identity("4D5E6F", "Anca");
    reg.set_remembered({"Anca", "Lacra"});
    reg.set_active_actor("player", "BP_Rokuv3_C_0 (player)", "auto");

    // Morph targets as Lua would report them, a profile with MorphGroups and one exclusion.
    reg.set_morph_names({"BreastSize", "Breast_L_Lift", "Breast_R_Lift", "Belly", "HipWidth", "ThighThickness", "Muscle", "WaistNarrow",
                         "Face_Smile", "Face_Blink_L", "Face_Blink_R", "Corrective_Elbow",
                         // not in the profile: sorted onto the Body tab by name (core/morph_sort)
                         "Morph_NippleHei", "Morph_WaistNarr", "Morph_HipsWide", "Morph_LegFat", "Morph_Chubby", "Form_Felian", "Look-Left",
                         "Look-Right", "Exp_BrowUpL", "Exp_BrowUpR", "Oral_Open", "Speech_Ah", "Morph_SFinery", "Crctve_KneeCapL", "Morph_Helmet",
                         // a real testicle morph: wins over the bone-built Testicle size slider
                         "mGen_Balls"});
    {
        MorphProfile mp;
        std::string mm;
        parse_morph_profile(R"({ "MorphGroups": { "Breasts": ["BreastSize"], "Hips": { "Morphs": ["HipWidth"], "Section": "Body shape" },
                                                    "Thighs": { "Morphs": ["ThighThickness"], "Section": "Body shape" } },
                                 "ExcludeMorphs": ["Corrective_*"] })",
                            mp, mm);
        MorphProfileSource::instance().set(mp, mm);
    }
    reg.set_morph("BreastSize", 0.65);
    reg.set_morph("Breast_L_Lift", 0.3);
    reg.set_morph("Breast_R_Lift", 0.3);
    reg.set_morph("Face_Smile", 1.0);
    reg.set_animated_morphs({"face_smile"});
    // Looks tab: a tan and some sweat, and what the script reported back.
    reg.set_morph("look:skin.tone", -1.25);
    reg.set_morph("look:skin.sweat", 1.5);
    looks::Report::instance().set({{"player", "2 meshes: 4 skin slots changed (tint, roughness); hair: no slots found on these meshes"}});

    // A name the user gave a remembered NPC (shown in the picker and Status > Edited characters).
    CharacterNames::instance().set_file("/tmp/claude-uuepbs-preview/UUEPBS Presets/_characters/_names.txt");
    CharacterNames::instance().set("Anca", "Anca the Guard", true);

    PresetShelf shelf;
    shelf.set_folder("/tmp/claude-uuepbs-preview/UUEPBS Presets");
    {
        const MorphBook morphs = reg.morphs();
        shelf.save("Curvy", reg.edits(), msg, &morphs);
    }
    shelf.save("Petite", EditBook{}, msg);
    shelf.save("Tall legs", reg.edits(), msg);
    shelf.save("Athletic", reg.edits(), msg);
    shelf.save("Soft curves", reg.edits(), msg);
    shelf.save("Heroic", reg.edits(), msg);

    // Preset browser: tags in _library/presets.json, thumbnails next to it (one hand-made, the rest automatic,
    // "Petite" without a picture so its tile shows the monogram).
    const std::filesystem::path library_dir = "/tmp/claude-uuepbs-preview/UUEPBS Presets/_library";
    std::filesystem::remove_all(library_dir);
    {
        PresetLibrary lib;
        lib.set_presets_folder(shelf.folder());
        lib.set_tags("Curvy", {"curvy", "roku"});
        lib.set_tags("Tall legs", {"legs", "roku"});
        lib.set_tags("Athletic", {"fit"});
        lib.set_tags("Soft curves", {"curvy"});
        lib.set_tags("Heroic", {"fit", "roku", "tall"});
        write_figure_png(library_dir / "Curvy.png", 1.35f, 1.3f, 0.95f, 0xC9A48Bu);
        write_figure_png(library_dir / "Tall legs.auto.png", 1.0f, 1.0f, 1.15f, 0xB98F78u);
        write_figure_png(library_dir / "Athletic.auto.png", 1.05f, 0.95f, 1.0f, 0xA77D66u);
        write_figure_png(library_dir / "Soft curves.auto.png", 1.25f, 1.15f, 0.95f, 0xD8B39Au);
        write_figure_png(library_dir / "Heroic.auto.png", 1.0f, 1.1f, 1.1f, 0x9C7460u);
    }

    // Per-costume presets (Presets tab > This costume): the player wears a costume linked to "Curvy", one more is linked.
    CostumePresets costumes;
    costumes.set_presets_folder(shelf.folder());
    {
        const CostumePresets::Costume suit{"286eabec376cbef6", "0e0e70436baf08f9", "Roku v3 + Shirt", "SK_Shirt, SK_Roku_v3"};
        costumes.link({"1111eabec376cbef", "2222e70436baf08f", "Roku Swimsuit", "SK_Roku_Swimsuit"}, "Athletic");
        costumes.link(suit, "Curvy");
        costumes.wear(suit, true);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    io.DisplaySize = ImVec2(std::round(720 * dpi), std::round(900 * dpi));
    io.DeltaTime = 1.0f / 60.0f;
    io.Fonts->AddFontFromFileTTF("/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf", 19.0f);

    // A brand-new skins folder: the DLL writes its README and the bundled example skin there.
    const std::filesystem::path skins = "/tmp/claude-uuepbs-preview/UUEPBS Skins";
    std::filesystem::remove_all(skins);
    ui::skin().set_folder(skins, ""); // built-in look first
    ui::skin().update();
    ui::PanelView::apply_theme(dpi);

    // Portraits: a hand-made one for Anca (by identity), an automatic one for the vendor (by game name).
    const std::filesystem::path portrait_dir = "/tmp/claude-uuepbs-preview/UUEPBS Presets/_portraits";
    std::filesystem::remove_all(portrait_dir);
    std::filesystem::create_directories(portrait_dir);
    {
        const auto example = ui::Skin::list(skins);
        const std::filesystem::path bg = skins / (example.empty() ? std::string() : example.front()) / "background.jpg";
        std::error_code ec;
        std::filesystem::copy_file(bg, portrait_dir / "Anca.jpg", ec);
        std::filesystem::copy_file(bg, portrait_dir / "vendor.auto.jpg", ec);
        if (ec)
            std::printf("  note: no example image to use as a portrait (%s)\n", ec.message().c_str());
    }
    ui::portraits().set_folder(portrait_dir);
    if (ui::Portraits::file_key("Anca: the Guard?") != "anca the guard")
    {
        std::printf("  FAIL: portrait file key\n");
    }

    // Mesh overlay prototype (Morphs tab): an overlay showing Roku's body with a brushed selection.
    struct FakeOverlay final : overlay::Control
    {
        overlay::Settings s{true, overlay::DrawMode::Points, true, 3, 36.0f, true, true, -1, 30, 0.85f};
        overlay::Settings settings() override { return s; }
        void set_settings(const overlay::Settings& n) override { s = n; }
        overlay::Status status() override
        {
            overlay::Status st;
            st.state = "showing";
            st.source = "GPU (D3D12)";
            st.rig = 0x1A2B3C;
            st.rig_label = "Roku v3 / CharacterMesh0";
            st.vertices = 48213;
            st.visible = 21877;
            st.triangles = 81920;
            st.lod = 0;
            st.lod_count = 4;
            st.weights = "8 influences, 8 bit bone indices, 8 bit weights";
            st.native_camera = st.native_transform = true;
            st.frame_ms = 4.2;
            st.input_block = "blocked (5 import slot(s) in 1 module(s))";
            st.bones = {"root", "pelvis", "spine_01", "thigh_l", "calf_l", "thigh_r", "calf_r", "butt_l"};
            st.selected = 1312;
            st.selection = {{3, 902.4, 1201}, {7, 288.1, 640}, {1, 121.5, 410}};
            st.mesh_path = "/Game/Roku/SK_Roku_Body.SK_Roku_Body";
            st.tool = "Move along X: click or Enter keeps it, right click or Esc cancels (X / Y / Z hold it to an axis)";
            st.sculpted = 1011;
            st.live_state = "on the game's mesh (D3D12 position buffer)";
            st.live_ok = true;
            st.undo_steps = 3;
            st.sculpt_message = "Saved 'Jacket bulge' (1011 vertices)";
            st.report = "render data at mesh+0x2F0 -> +0x0: 4 LOD(s)\nRefBasesInvMatrix at mesh+0x3A0 (float)\nLOD 0 at 0x2B4C1D00000\n"
                        "  positions: LOD+0x90 (GPU)\n  skin weights: LOD+0x210, 385704 bytes\n  indices: LOD+0x20->+0x18, 32 bit";
            return st;
        }
        std::vector<overlay::RigChoice> rigs() override { return {{0x1A2B3C, "Roku v3 / CharacterMesh0", "player", true, false, {}, {}, {}},
                                                               {0x1A2C00, "Roku v3 / Jacket (view only)", "player", false, true, {}, {}, {}}}; }
        void choose_rig(uintptr_t) override {}
        void reload() override {}
        void clear_selection() override {}
        void invert_selection() override {}
        void select_weighted(int, float) override {}
        std::string export_selection() override { return {}; }
        void sculpt(overlay::SculptCommand, const std::string&) override {}
        std::vector<overlay::MorphInfo> morphs() override
        {
            return {{"Jacket bulge", "/Game/Roku/SK_Roku_Body.SK_Roku_Body", "Roku v3 / CharacterMesh0", "_library/morphs/k/Jacket bulge.ubsmorph", 1011, 0},
                    {"Sleeves", "/Game/Roku/SK_Roku_Jacket.SK_Roku_Jacket", "Roku v3 / Jacket", "_library/morphs/k/Sleeves.ubsmorph", 2210, 0}};
        }
        void window_frame(bool) override {}
        bool owns_undo_keys() override { return false; }
    } mesh_overlay;

    FakeHost host;
    FakeTargets targets;
    ui::PanelView view;
    view.configure(&shelf, &host, &targets, "v2.4.0", true);
    view.set_costumes(&costumes);
    view.set_mesh_overlay(&mesh_overlay);
    view.refresh_presets();
    view.set_message("Loaded 'Curvy' (7 bone(s), 4 morph(s))");
    view.pick_preset("Curvy");

    struct Shot
    {
        ui::PanelView::Tab tab;
        int detail; // -1, or a PanelView::Detail
        const char* file;
        bool chooser{false}; // with the "Choose character" grid open
        int presets{0};      // Presets tab: 0 grid, 1 list, 2 grid searched for "#roku" with the "fit" tag on
        const char* scale_section{"Proportions"};
        const char* category{"Hips & Legs"}; // Body tab category on the right
    };
    const Shot shots[] = {{ui::PanelView::Tab::Simplified, -1, "preview_simplified.ppm"},
                          {ui::PanelView::Tab::Simplified, -1, "preview_body_face.ppm", false, 0, "Proportions", "Face"},
                          {ui::PanelView::Tab::Simplified, -1, "preview_body_other.ppm", false, 0, "Proportions", "Other"},
                          {ui::PanelView::Tab::Detailed, 0, "preview_detailed.ppm"},
                          {ui::PanelView::Tab::Detailed, 1, "preview_morphs.ppm"},
                          {ui::PanelView::Tab::Simplified, -1, "preview_body_height.ppm", false, 0, "Proportions", "Height"},
                          {ui::PanelView::Tab::Simplified, -1, "preview_body_groin.ppm", false, 0, "Proportions", "Groin"},
                          {ui::PanelView::Tab::Simplified, -1, "preview_body_chest.ppm", false, 0, "Proportions", "Chest"},
                          {ui::PanelView::Tab::Simplified, -1, "preview_body_torso.ppm", false, 0, "Proportions", "Torso"},
                          {ui::PanelView::Tab::Presets, -1, "preview_presets.ppm"},
                          {ui::PanelView::Tab::Presets, -1, "preview_presets_list.ppm", false, 1},
                          {ui::PanelView::Tab::Presets, -1, "preview_presets_search.ppm", false, 2},
                          {ui::PanelView::Tab::Status, -1, "preview_status.ppm"},
                          {ui::PanelView::Tab::Morphs, -1, "preview_mesh_overlay.ppm"},
                          {ui::PanelView::Tab::Simplified, -1, "preview_chooser.ppm", true}};

    ui::SoftRenderer soft;
    int failures = 0;
    for (int pass = 0; pass < 2; ++pass)
    {
        if (pass == 1)
        {
            const auto listed = ui::Skin::list(skins);
            if (listed.empty())
            {
                std::printf("  FAIL: the example skin was not written into a new skins folder\n");
                failures++;
                break;
            }
            ui::Skin::request(listed.front());
        }
        for (const Shot& shot : shots)
        {
            view.focus_tab(shot.tab);
            if (shot.detail >= 0)
                view.focus_detail(static_cast<ui::PanelView::Detail>(shot.detail));
            if (shot.tab == ui::PanelView::Tab::Detailed)
                view.select_bone("boob_l");
            view.focus_category(shot.category);
            view.focus_scale_section(shot.scale_section);
            view.show_character_chooser(shot.chooser);
            view.show_preset_list(shot.presets == 1);
            if (shot.presets == 2)
                view.search_presets("#roku", {"fit"});
            else
                view.search_presets("");
            for (int frame = 0; frame < 4; ++frame)
            {
                if (ui::skin().update())
                    ui::PanelView::apply_theme(dpi);
                ui::portraits().update(ImGui::GetTime());
                ui::preset_thumbnails().update(ImGui::GetTime());
                ImGui::NewFrame();
                view.draw();
                ImGui::Render();
                handle_textures(ImGui::GetDrawData());
            }
            if (shot.chooser && (targets.asked.count("1A2B3C") == 0 || targets.asked["1A2B3C"] != "BP_Rokuv3_C_0" || targets.asked.count("4D5E6F")))
            {
                std::printf("  FAIL: portrait requests (want one for the player's engine name, none for Anca who has a picture)\n");
                failures++;
            }
            if (shot.tab == ui::PanelView::Tab::Presets && shot.presets == 0 && ui::preset_thumbnails().loaded() < 5)
            {
                std::printf("  FAIL: preset thumbnails not shown in the browser (%zu loaded)\n", ui::preset_thumbnails().loaded());
                failures++;
            }
            if (shot.tab == ui::PanelView::Tab::Presets && view.preset_library().tags("heroic").size() != 3)
            {
                std::printf("  FAIL: preset tags not read from _library/presets.json\n");
                failures++;
            }
            if (shot.chooser && ui::portraits().loaded() < 2)
            {
                std::printf("  FAIL: portraits not shown in the character grid (%zu loaded)\n", ui::portraits().loaded());
                failures++;
            }
            if (pass == 1 && &shot == &shots[0])
            {
                std::printf("skin: %s\n", ui::skin().status().c_str());
                for (const std::string& p : ui::skin().problems())
                {
                    std::printf("  FAIL: skin problem: %s\n", p.c_str());
                    failures++;
                }
            }
            const std::string file = std::string(pass ? "skin_" : "") + shot.file;
            const ImVec4 bgc = ui::skin().color(ui::Role::Window);
            Canvas cv((int)io.DisplaySize.x, (int)io.DisplaySize.y, ImVec4(bgc.x, bgc.y, bgc.z, 1));
            raster(cv, ImGui::GetDrawData());
            save_ppm(cv, file.c_str());
            std::printf("wrote %s\n", file.c_str());

            // Same frame through the shipping CPU renderer: compare with the reference raster and time it.
            soft.resize(cv.w, cv.h);
            const uint32_t bg = ui::skin().clear_rgb();
            const auto tf = std::chrono::steady_clock::now();
            soft.render(ImGui::GetDrawData(), bg, true); // first draw: nothing cached yet
            const double first_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tf).count();
            std::vector<uint32_t> first(soft.pixels(), soft.pixels() + size_t(cv.w) * cv.h);
            const auto t0 = std::chrono::steady_clock::now();
            const int runs = 30;
            for (int r = 0; r < runs; ++r)
                soft.render(ImGui::GetDrawData(), bg, true); // force: time real draws
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / runs;
            const auto t1 = std::chrono::steady_clock::now();
            for (int r = 0; r < runs; ++r)
                soft.render(ImGui::GetDrawData(), bg, false); // unchanged: fingerprint only
            const double skip_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count() / runs;
            double sum = 0; int worst = 0; size_t off = 0;
            std::string soft_name = std::string("soft_") + file;
            FILE* f = std::fopen(soft_name.c_str(), "wb");
            std::fprintf(f, "P6\n%d %d\n255\n", cv.w, cv.h);
            for (int i = 0; i < cv.w * cv.h; ++i)
            {
                const uint32_t p = soft.pixels()[i];
                const int sp[3] = {int((p >> 16) & 255), int((p >> 8) & 255), int(p & 255)};
                for (int ch = 0; ch < 3; ++ch)
                {
                    const int ref = (int)std::lround(std::min(1.0f, std::max(0.0f, cv.px[i * 3 + ch])) * 255.0f);
                    const int d = std::abs(ref - sp[ch]);
                    sum += d; worst = std::max(worst, d); off += d > 48;
                    std::fputc(sp[ch], f);
                }
            }
            std::fclose(f);
            const double mean = sum / (cv.w * cv.h * 3.0);
            if (soft.render(ImGui::GetDrawData(), bg, false))
            {
                std::printf("  FAIL: an unchanged frame was drawn again\n");
                failures++;
            }
            std::printf("  cpu renderer: %.2f ms first draw, %.2f ms/frame drawn, %.3f ms skipped (%zu fast rects, %zu cached, %zu triangles), mean diff %.3f, "
                        "pixels off by >48: %zu\n",
                        first_ms, ms, skip_ms, soft.stats().fast_rects, soft.stats().cached_quads, soft.stats().triangles, mean, off);
            if (std::memcmp(first.data(), soft.pixels(), first.size() * 4) != 0)
            {
                std::printf("  FAIL: a frame drawn from the quad cache differs from the first draw\n");
                failures++;
            }
            if (mean > 1.0 || off > size_t(cv.w * cv.h) / 500)
            {
                std::printf("  FAIL: CPU renderer differs from the reference\n");
                failures++;
            }
        }
    }

    // Switching back to the built-in look must release the skin's textures.
    ui::Skin::request("");
    for (int frame = 0; frame < 3; ++frame)
    {
        if (ui::skin().update())
            ui::PanelView::apply_theme(dpi);
        ImGui::NewFrame();
        view.draw();
        ImGui::Render();
        handle_textures(ImGui::GetDrawData());
    }
    ui::skin().update();
    const int user_textures =
        ImGui::GetPlatformIO().Textures.Size - ImGui::GetIO().Fonts->TexList.Size - static_cast<int>(ui::portraits().loaded()) -
        static_cast<int>(ui::preset_thumbnails().loaded()); // portraits and thumbnails are not the skin's
    std::printf("skin textures left after switching back: %d\n", user_textures);
    if (ui::skin().name() != "" || user_textures != 0)
    {
        std::printf("  FAIL: built-in look not restored cleanly\n");
        failures++;
    }
    ui::skin().shutdown();
    ui::portraits().shutdown();
    ui::preset_thumbnails().shutdown();
    ImGui::DestroyContext();
    return failures;
}
