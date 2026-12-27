// Host-side tests for per-costume presets (core/costume_presets): links by fingerprint key, the two-step
// match (a changed costume is offered its old preset, nothing loads), "Use its preset" moving the link, what
// costumes without a preset do (keep / reset / one preset), the costume worn last time keeping the session's
// sliders, deleted presets dropping their links, the file round trip and hand edits, the preset list untouched.
//   test_costumes [work dir]
#include "core/costume_presets.hpp"
#include "core/presets.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>

using namespace uuepbs;
namespace fs = std::filesystem;
using Kind = CostumePresets::Action::Kind;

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

static std::string read_file(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static const CostumePresets::Costume kSuit{"286eabec376cbef6", "0e0e70436baf08f9", "Eve Suit 08", "CH_P_EVE_08"};
static const CostumePresets::Costume kSuitMod{"286eabec376cbef6", "aaaa70436baf0000", "Eve Suit 08", "CH_P_EVE_08"}; // replacer / update
static const CostumePresets::Costume kSwim{"1111eabec376cbef", "2222e70436baf08f", "Eve Swimsuit", "CH_P_EVE_12"};
static const CostumePresets::Costume kCoat{"3333eabec376cbef", "4444e70436baf08f", "Eve Coat", "CH_P_EVE_20"};

static void test_file()
{
    CostumePresets::Data d;
    d.links["k1"] = {"k1", "p1", "Suit \"08\"", "A, B", "Curvy"};
    d.links["k2"] = {"k2", "p2", "No preset", "", ""}; // not written
    d.others = CostumePresets::Others::Preset;
    d.others_preset = "Athletic";
    d.last = "k1";
    const std::string text = CostumePresets::serialize(d);
    CostumePresets::Data back;
    CHECK(CostumePresets::parse(text, back));
    CHECK(back.links.size() == 1 && back.links["k1"].label == "Suit \"08\"" && back.links["k1"].preset == "Curvy" && back.links["k1"].path == "p1");
    CHECK(back.others == CostumePresets::Others::Preset && back.others_preset == "Athletic" && back.last == "k1");
    CHECK(CostumePresets::serialize(back) == text);
    CostumePresets::Data empty;
    CHECK(CostumePresets::parse(CostumePresets::serialize(empty), back) && back.links.empty() && back.others == CostumePresets::Others::Reset &&
          !back.persistent);
    CostumePresets::Data kept;
    CHECK(back.autoload);
    kept.autoload = false;
    CHECK(CostumePresets::parse(CostumePresets::serialize(kept), back) && !back.autoload);
    kept.autoload = true;
    kept.persistent = true;
    CHECK(CostumePresets::parse(CostumePresets::serialize(kept), back) && back.persistent);
    CHECK(!CostumePresets::parse("{ \"presets\": {} }", back)); // another file
    CHECK(!CostumePresets::parse("not json", back));
    // "others": "preset" without a preset means keep; unknown words too
    CHECK(CostumePresets::parse("{ \"costumes\": {}, \"others\": \"preset\" }", back) && back.others == CostumePresets::Others::Reset &&
          back.autoload); // no "autoload" = on
    CHECK(CostumePresets::parse("{ \"costumes\": {}, \"others\": \"keep\" }", back) && back.persistent); // an earlier build's "keep"
    CHECK(CostumePresets::parse("\xEF\xBB\xBF{ \"costumes\": {}, \"others\": \"RESET\" }", back) && back.others == CostumePresets::Others::Reset);
}

static void test_links(const fs::path& presets)
{
    std::error_code ec;
    fs::remove_all(presets, ec);
    fs::create_directories(presets);
    PresetShelf shelf;
    shelf.set_folder(presets);

    CostumePresets c;
    CHECK(!c.ready());
    CHECK(c.wear(kSuit, false).kind == Kind::None); // no folder: nothing
    c.set_presets_folder(presets);
    CHECK(c.ready() && c.file() == presets / "_library" / "costumes.json");

    // nothing linked yet, persistent sliders off (the default): the sliders are reset; the costume is known
    CHECK(!c.persistent());
    auto a = c.wear(kSuit, true);
    CHECK(a.kind == Kind::Reset && a.text.find("persistent sliders off") != std::string::npos);
    CHECK(c.current() && c.current()->key == kSuit.key);
    CHECK(c.wear(kSuit, true).kind == Kind::None && c.wear(kSuit, true).text.empty()); // the same costume again: silent

    CHECK(c.link(kSuit, "Curvy"));
    CHECK(c.link_of(kSuit.key) && c.link_of(kSuit.key)->preset == "Curvy");
    CHECK(shelf.list().empty()); // the link file is not a preset

    // another costume, then the linked one: its preset loads
    CHECK(c.wear(kSwim, true).kind == Kind::Reset);
    a = c.wear(kSuit, true);
    CHECK(a.kind == Kind::Load && a.preset == "Curvy");

    // a replacer / mod update: same path, another fingerprint: offered, nothing loads
    a = c.wear(kSuitMod, true);
    CHECK(a.kind == Kind::Ask && a.preset == "Curvy" && a.text.find("changed since") != std::string::npos);
    CHECK(c.similar_to(kSuitMod) && c.similar_to(kSuitMod)->key == kSuit.key);
    CHECK(!c.similar_to(kSuit));  // it has its own link
    CHECK(!c.similar_to(kSwim));  // another path
    CHECK(!c.adopt(kSwim));       // nothing to adopt
    // "Use its preset": the link moves to the new key (no duplicate left behind)
    CHECK(c.adopt(kSuitMod));
    CHECK(c.link_of(kSuitMod.key) && c.link_of(kSuitMod.key)->preset == "Curvy" && !c.link_of(kSuit.key));
    CHECK(c.links().size() == 1);
    CHECK(c.wear(kSwim, true).kind == Kind::Reset);
    CHECK(c.wear(kSuitMod, true).kind == Kind::Load);
    // the vanilla costume now only matches by path
    CHECK(c.wear(kSuit, true).kind == Kind::Ask);
    // linking both versions is possible too
    CHECK(c.link(kSuit, "Petite"));
    CHECK(c.wear(kSwim, true).kind == Kind::Reset && c.wear(kSuit, true).preset == "Petite" && c.wear(kSuitMod, true).preset == "Curvy");

    // persistent sliders: costumes without a preset keep the sliders; linked ones still load theirs; a changed one asks
    CHECK(c.set_persistent(true) && c.persistent());
    a = c.wear(kSwim, true);
    CHECK(a.kind == Kind::None && a.text.find("persistent") != std::string::npos);
    CHECK(c.wear(kSuit, true).kind == Kind::Load && c.wear(kCoat, true).kind == Kind::None);
    CHECK(c.set_persistent(false) && !c.persistent());

    // auto-load linked presets off: linked costumes load nothing (sliders stay), the rest is as before
    CHECK(c.autoload());
    CHECK(c.set_autoload(false) && !c.autoload());
    a = c.wear(kSuit, true);
    CHECK(a.kind == Kind::None && a.preset.empty() && a.text.find("auto-load") != std::string::npos);
    CHECK(c.link_of(kSuit.key) && c.link_of(kSuit.key)->preset == "Petite"); // the link is kept
    CHECK(c.wear(kSwim, true).kind == Kind::Reset);
    CHECK(c.wear(kSuitMod, true).kind == Kind::None);
    {
        CostumePresets off;
        off.set_presets_folder(presets);
        CHECK(!off.autoload());
    }
    CHECK(c.set_autoload(true) && c.autoload());
    CHECK(c.wear(kSuit, true).kind == Kind::Load);

    // costumes without a preset: reset, or one preset
    CHECK(c.set_others(CostumePresets::Others::Reset));
    CHECK(c.wear(kSwim, true).kind == Kind::Reset);
    CHECK(!c.set_others(CostumePresets::Others::Preset)); // needs a preset
    CHECK(c.set_others(CostumePresets::Others::Preset, "Athletic"));
    a = c.wear(kCoat, true);
    CHECK(a.kind == Kind::Load && a.preset == "Athletic");
    CHECK(c.wear(kSuit, true).preset == "Petite"); // its own link wins
    CHECK(c.wear(kSuitMod, true).preset == "Curvy");

    // unlink
    CHECK(c.unlink(kSuit.key) && !c.unlink(kSuit.key));
    CHECK(c.links().size() == 1 && c.links()[0].key == kSuitMod.key);

    // the file holds it all; a new run reads it back
    CostumePresets again;
    again.set_presets_folder(presets);
    CHECK(again.links().size() == 1 && again.others() == CostumePresets::Others::Preset && again.others_preset() == "Athletic" && !again.persistent());
    // the costume worn when the game was left, first thing: the session's sliders stay ...
    a = again.wear(kSuitMod, true);
    CHECK(a.kind == Kind::None && a.text.find("worn last time") != std::string::npos);
    // ... unless there are none (RestoreLastSession off): its preset loads
    CostumePresets fresh;
    fresh.set_presets_folder(presets);
    CHECK(fresh.wear(kSuitMod, false).kind == Kind::Load);
    // another costume first thing: its link (here "others") applies
    CostumePresets other;
    other.set_presets_folder(presets);
    CHECK(other.wear(kSwim, true).kind == Kind::Load && other.wear(kSwim, true).kind == Kind::None);

    // a deleted preset drops its links and "others"
    CHECK(c.link(kSwim, "athletic"));
    CHECK(c.forget_preset("ATHLETIC") == 1);
    CHECK(c.links().size() == 1 && c.others() == CostumePresets::Others::Reset && c.others_preset().empty());
    CHECK(c.forget_preset("nothing") == 0);

    // hand edits to the file are picked up
    const std::string text = read_file(c.file());
    CHECK(text.find("\"preset\": \"Curvy\"") != std::string::npos && text.find("\"name\": \"Eve Suit 08\"") != std::string::npos);
    std::string edited = text;
    edited.replace(edited.find("\"Curvy\""), 7, "\"Petite\"");
    fs::file_time_type t = fs::last_write_time(c.file());
    std::ofstream(c.file(), std::ios::binary | std::ios::trunc) << edited;
    fs::last_write_time(c.file(), t + std::chrono::seconds(2));
    c.reload_if_changed();
    CHECK(c.link_of(kSuitMod.key) && c.link_of(kSuitMod.key)->preset == "Petite");
    // a broken file keeps what was read before
    std::ofstream(c.file(), std::ios::binary | std::ios::trunc) << "{ broken";
    fs::last_write_time(c.file(), t + std::chrono::seconds(4));
    c.reload_if_changed();
    CHECK(c.link_of(kSuitMod.key) && c.link_of(kSuitMod.key)->preset == "Petite");
    CHECK(shelf.list().empty());
}

// Real-time 3D Model Sculptor: morphs per costume, kept with or without a linked preset; the link logic untouched
static void test_morphs(const fs::path& presets)
{
    std::error_code ec;
    fs::remove_all(presets, ec);
    fs::create_directories(presets);
    CostumePresets c;
    c.set_presets_folder(presets);
    CostumePresets::Morph m{"Jacket bulge", "_library/morphs/k/Jacket bulge.ubsmorph", "/Game/W/SK_Jacket.SK_Jacket", "Wuch NvJuan Jacket", 0, 17460,
                            0x1a2b3c4du, 1011, 0.0, 1.0};
    CHECK(c.add_morph(kSuit, m));
    CHECK(!c.link_of(kSuit.key)); // a morph is not a linked preset
    CHECK(c.wear(kSuit, false).kind == Kind::Reset);
    auto list = c.morphs_of(kSuit.key);
    CHECK(list.size() == 1 && list[0].positions_crc == 0x1a2b3c4du && list[0].vertices == 17460 && list[0].deltas == 1011);
    m.deltas = 2000;
    m.name = "JACKET BULGE"; // same name, any case: replaced
    CHECK(c.add_morph(kSuit, m) && c.morphs_of(kSuit.key).size() == 1 && c.morphs_of(kSuit.key)[0].deltas == 2000);
    CostumePresets::Morph other = m;
    other.name = "Sleeves";
    other.max = 2.5;
    CHECK(c.add_morph(kSuit, other) && c.morphs_of(kSuit.key).size() == 2);
    CHECK(c.link(kSuit, "Curvy") && c.link_of(kSuit.key)->preset == "Curvy" && c.morphs_of(kSuit.key).size() == 2);
    const std::string text = read_file(c.file());
    CHECK(text.find("\"morphs\": [") != std::string::npos && text.find("\"positions_crc\": \"1a2b3c4d\"") != std::string::npos);
    // read back by another instance (and by the parser alone), then the link goes and the morphs stay
    CostumePresets again;
    again.set_presets_folder(presets);
    list = again.morphs_of(kSuit.key);
    CHECK(list.size() == 2 && list[1].name == "Sleeves" && list[1].max == 2.5 && list[0].mesh == "/Game/W/SK_Jacket.SK_Jacket");
    CHECK(again.unlink(kSuit.key) && again.morphs_of(kSuit.key).size() == 2);
    CostumePresets::Data d;
    CHECK(CostumePresets::parse(read_file(again.file()), d) && d.links.empty() && d.morphs.size() == 1 && d.morphs[kSuit.key].label == "Eve Suit 08");
    CHECK(CostumePresets::serialize(d) == read_file(again.file()));
    CHECK(again.remove_morph(kSuit.key, "sleeves") && !again.remove_morph(kSuit.key, "sleeves") && again.morphs_of(kSuit.key).size() == 1);
    CHECK(again.remove_morph(kSuit.key, "Jacket bulge") && again.morphs_of(kSuit.key).empty());
    CHECK(CostumePresets::parse(read_file(again.file()), d) && d.morphs.empty() && read_file(again.file()).find("\"costumes\": {}") != std::string::npos);
    CHECK(!again.add_morph(kSuit, CostumePresets::Morph{})); // no name, no file
}

int main(int argc, char** argv)
{
    const fs::path root = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "uuepbs_costumes_test";
    test_file();
    test_links(root / "UUEPBS Presets");
    test_morphs(root / "UUEPBS Presets morphs");
    std::printf(g_fail ? "%d failure(s)\n" : "costume presets: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
