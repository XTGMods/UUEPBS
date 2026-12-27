// Protocol checks for the Lua <-> DLL file bridge.
//   test_bridge <bridge_in.txt written by the Lua harness>
#include "core/bridge.hpp"
#include <cstdio>
#include <fstream>
#include <sstream>
using namespace uuepbs::bridge;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)
int main(int argc, char** argv)
{
    std::string text;
    if (argc > 1) { std::ifstream in(argv[1], std::ios::binary); std::stringstream ss; ss << in.rdbuf(); text = ss.str(); }
    if (!text.empty())
    {
        auto st = parse_lua_state(text);
        CHECK(st && !st->rigs.empty());
        // Every prefix of the file (Lua caught mid-write) must be rejected, never half-applied.
        int accepted = 0;
        for (size_t cut = 0; cut < text.size(); cut += 97) accepted += parse_lua_state(text.substr(0, cut)).has_value();
        CHECK(accepted == 0);
        // Header/trailer mismatch (a newer write over an older, longer file) is rejected too.
        std::string mixed = text;
        mixed.replace(mixed.find(' ', 5) + 1, 1, "9");
        CHECK(!parse_lua_state(mixed));
    }
    std::string why;
    CHECK(!parse_lua_state("UBS1 s 1\nrig\t1000\tMesh\t1\tA\nbones\ta\tb\nparents\t-1\n#end 1\n", &why));
    CHECK(why.find("mismatched") != std::string::npos);
    auto ok = parse_lua_state("UBS1 s 3\r\nsetup\tkey=Home\tpresets=C:\\x y\\UUEPBS Presets\r\nrig\t7FF612340000\tMesh\t1\tBob\r\nbones\tBip001 L Thigh\troot\r\nparents\t-1\t0\r\ncmd\t4\tLOAD\tMy Preset\r\n#end 3\r\n");
    CHECK(ok && ok->rigs[0].address == 0x7FF612340000ull && ok->rigs[0].names[0] == "Bip001 L Thigh" && ok->setting("presets") == "C:\\x y\\UUEPBS Presets");
    CHECK(ok && ok->commands.size() == 1 && ok->commands[0].verb == "load" && ok->commands[0].argument == "My Preset");
    CHECK(virtual_key_from_name("F6") == 0x75 && virtual_key_from_name("Key.F12") == 0x7B && virtual_key_from_name("Home") == 0x24 &&
          virtual_key_from_name("numpad5") == 0x65 && virtual_key_from_name("k") == 'K' && virtual_key_from_name("bogus") == 0);
    DllState d; d.session = "a"; d.lua_session = "b"; d.replies.push_back({7, "line1\nline\t2"});
    const std::string out = format_dll_state(d);
    CHECK(out.find("reply\t7\tline1\\nline 2\n") != std::string::npos && out.ends_with("#end\n") && out.find("for\tb\n") != std::string::npos);
    // morph target names per rig and the "animated" list from Lua; weights back from the DLL
    auto mo = parse_lua_state("UBS1 s 4\nrig\t1000\tBody\t1\tBob\nbones\troot\nparents\t-1\nmorphs\tBreastSize\tBelly\t\nrig\t2000\tShirt\t0\tBob\nbones\troot\nparents\t-1\nmanim\tBelly\n#end 4\n");
    CHECK(mo && mo->rigs.size() == 2 && mo->rigs[0].morphs.size() == 2 && mo->rigs[0].morphs[1] == "Belly" && mo->rigs[1].morphs.empty());
    CHECK(mo && mo->animated_morphs.size() == 1 && mo->animated_morphs[0] == "Belly");
    DllState dm; dm.morph_revision = 12; dm.morphs = {{"BreastSize", 0.8, "player"}, {"Belly\tx", -0.25, "7FF6AB"}};
    dm.keeps = {{"player", "Roku"}, {"7FF6AB", "BP_Guard_C_3"}};
    const std::string mout = format_dll_state(dm);
    CHECK(mout.find("keep\tplayer\tRoku\nkeep\t7FF6AB\tBP_Guard_C_3\nmorph\t12\nmw\tBreastSize\t0.8000\tplayer\nmw\tBelly x\t-0.2500\t7FF6AB\n#end\n") != std::string::npos);
    // several characters: target / candidate / rig actor keys, and characters that are gone
    auto mc = parse_lua_state("UBS1 s 5\ntarget\t4D5E\tGuard\t4D5E\ncand\t1A2B\tRoku (player)\tplayer\ncand\t4D5E\tGuard\t4D5E\ncand\t9\tOld\n"
                              "rig\t1000\tBody\t1\tGuard\t4D5E\nbones\troot\nparents\t-1\nrig\t2000\tBody\t1\tRoku (player)\tplayer\nbones\troot\nparents\t-1\n"
                              "rig\t3000\tOld\t1\tOld\nbones\troot\nparents\t-1\ngone\t77AA\n#end 5\n");
    CHECK(mc && mc->target.key == "4D5E" && mc->candidates.size() == 3 && mc->candidates[0].key == "player" && mc->candidates[2].key == "9");
    CHECK(mc && mc->rigs[0].actor == "4D5E" && mc->rigs[1].actor == "player" && mc->rigs[2].actor == "player"); // old lines: the player
    CHECK(mc && mc->gone.size() == 1 && mc->gone[0] == "77AA");
    // remembered NPCs: identity on the target line, sightings from Lua, the remembered list from the DLL
    auto rn = parse_lua_state("UBS1 s 7\ntarget\t4D5E\tAnca_243\t4D5E\tAnca\nnpc\t77AA\tLacra\tLacra_9\nnpc\t\tbad\n#end 7\n");
    CHECK(rn && rn->target.identity == "Anca" && rn->npcs.size() == 1 && rn->npcs[0].key == "77AA" && rn->npcs[0].identity == "Lacra" && rn->npcs[0].label == "Lacra_9");
    DllState dr; dr.remembered = {"Anca", "BP_NPC_C@SK_Head_B"};
    CHECK(format_dll_state(dr).find("remember\tAnca\nremember\tBP_NPC_C@SK_Head_B\nmorph\t") != std::string::npos);
    // characters whose sliders scale bones (Lua turns their mesh deformers off meanwhile)
    DllState ds; ds.keeps = {{"player", "Eve"}}; ds.scaled = {"player", "4D5E"};
    CHECK(format_dll_state(ds).find("keep\tplayer\tEve\nscaled\tplayer\nscaled\t4D5E\nmorph\t") != std::string::npos);
    auto old = parse_lua_state("UBS1 s 6\ntarget\tauto\tRoku\n#end 6\n");
    CHECK(old && old->target.key == "player");
    CHECK(old && old->target.engine.empty() && mc && mc->candidates[0].engine.empty() && mc->rigs[0].engine.empty() && mc->rigs[0].owner_engine.empty());
    // 2.8: readable labels, with the engine names as an extra last field on each line
    auto en = parse_lua_state("UBS1 s 8\ntarget\tauto\tEve (player)\tplayer\t\tBP_Eve_C_0\ncand\t1A2B\tEve (player)\tplayer\tBP_Eve_C_0\n"
                              "cand\t4D5E\tGuard   12 m\t4D5E\tBP_Guard_C_3\nnpc\t77AA\tLacra_9\tLacra\tLacra_9\nparty\t88BB\tSciel_FaceMesh\tSciel\tBP_Pawn_AICompanion_Sciel_C_2\n"
                              "rig\t1000\tEve Body\t1\tEve (player)\tplayer\tSkeletalMeshComponent_2147482611\tBP_Eve_C_0\nbones\troot\nparents\t-1\n#end 8\n");
    CHECK(en && en->target.label == "Eve (player)" && en->target.engine == "BP_Eve_C_0" && en->target.identity.empty() && en->target.key == "player");
    CHECK(en && en->candidates.size() == 2 && en->candidates[1].label == "Guard   12 m" && en->candidates[1].key == "4D5E" && en->candidates[1].engine == "BP_Guard_C_3");
    CHECK(en && en->npcs.size() == 1 && en->npcs[0].label == "Lacra" && en->npcs[0].engine == "Lacra_9");
    CHECK(en && en->party.size() == 1 && en->party[0].label == "Sciel" && en->party[0].engine == "BP_Pawn_AICompanion_Sciel_C_2");
    CHECK(en && en->rigs.size() == 1 && en->rigs[0].label == "Eve Body" && en->rigs[0].owner == "Eve (player)" && en->rigs[0].actor == "player"
          && en->rigs[0].engine == "SkeletalMeshComponent_2147482611" && en->rigs[0].owner_engine == "BP_Eve_C_0");
    // mesh overlay prototype: the mview report exactly as uuepbs_meshview.lua formats it (12 fields), and
    // view-only meshes (vrig) that come after the edited ones; a broken vrig is dropped, the rigs stay
    auto mv = parse_lua_state("UBS1 s 9\nrig\t1000\tBody\t1\tWuChang (player)\tplayer\nbones\troot\tpelvis\nparents\t-1\t0\n"
                              "vrig\t2000\tJacket\tWuChang (player)\tplayer\nbones\troot\tspine\tarm\nparents\t-1\t0\t1\n"
                              "vrig\t3000\tBroken\tWuChang (player)\tplayer\nbones\troot\tspine\nparents\t-1\n"
                              "mview\t2000\t5A0\t6B0\t10.0000 -20.5000 30.2500\t1.00000 90.00000 -2.50000\t1.000000 1.000000 1.000000\t"
                              "-300.0000 0.0000 160.0000\t-10.00000 45.00000 0.00000\t90.0000\t/Game/W/SK_Jacket.SK_Jacket\t1\n#end 9\n");
    CHECK(mv && mv->rigs.size() == 1 && mv->rigs[0].names.size() == 2);
    CHECK(mv && mv->views.size() == 1 && mv->views[0].address == 0x2000 && mv->views[0].label == "Jacket" && mv->views[0].owner == "WuChang (player)"
          && mv->views[0].actor == "player" && mv->views[0].names.size() == 3 && mv->views[0].parents[2] == 1);
    CHECK(mv && mv->mview.valid && mv->mview.component == 0x2000 && mv->mview.mesh == 0x5A0 && mv->mview.camera == 0x6B0);
    CHECK(mv && mv->mview.location[1] == -20.5 && mv->mview.rotation[1] == 90.0 && mv->mview.camera_location[0] == -300.0
          && mv->mview.camera_rotation[1] == 45.0 && mv->mview.fov == 90.0 && mv->mview.mesh_path == "/Game/W/SK_Jacket.SK_Jacket");
    auto mold = parse_lua_state("UBS1 s 11\nmview\t2000\t5A0\t6B0\t1 2 3\t0 0 0\t1 1 1\t0 0 0\t0 0 0\t90\n#end 11\n");
    CHECK(mv && mv->mview.nanite);
    CHECK(mold && mold->mview.valid && mold->mview.mesh_path.empty() && !mold->mview.nanite); // an older script without the path
    auto mshort = parse_lua_state("UBS1 s 10\nmview\t2000\t5A0\t6B0\t1 2 3\t0 0 0\t1 1 1\t0 0 0\t0 0\t90\n#end 10\n");
    CHECK(mshort && !mshort->mview.valid); // a camera rotation with two numbers is not a sample
    std::printf(fails ? "BRIDGE TESTS FAILED\n" : "bridge tests passed\n");
    return fails;
}
