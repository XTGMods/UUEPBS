// UUEPBS - Real-time 3D Model Sculptor tab: the mesh overlay's controls, vertex picking and sculpting
//
// The tab only talks to overlay::Control (core/mesh_view.hpp); the overlay itself is a separate window
// over the game (win/mesh_overlay.hpp). Pick a region of the mesh by bone weight or with the brush, see what
// it is weighted to, export it (.txt), move / rotate / scale it, and save the result as a morph of the
// costume (.ubsmorph + its entry in the per-costume JSON).
#include "../core/mesh_view.hpp"
#include "panel_view.hpp"
#include "skin.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>

namespace uuepbs::ui
{
    namespace
    {
        float px(float v) { return v * ImGui::GetStyle().FontScaleDpi; }
        const ImVec4& muted() { return skin().color(Role::Muted); }
        const ImVec4& good() { return skin().color(Role::Good); }
        const ImVec4& warn() { return skin().color(Role::Warn); }

        void wrapped(const ImVec4& colour, const std::string& text)
        {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(colour, "%s", text.c_str());
            ImGui::PopTextWrapPos();
        }

        std::string fold(std::string s)
        {
            for (char& c : s)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return s;
        }
    } // namespace

    void PanelView::draw_sculpt(const overlay::Status& st, overlay::Settings& s, bool& changed)
    {
        Skin& sk = skin();
        overlay::Control& ov = *m_mesh_overlay;
        ImGui::Spacing();
        section_bar("Sculpt the selection");
        wrapped(muted(), "In Pick mode, with the mouse over the game: Shift + left drag moves the selection, Shift + middle drag rotates it, "
                         "Shift + wheel scales it. Or as in Blender: G moves, R rotates, S scales, then X / Y / Z holds it to a world axis, "
                         "a click or Enter keeps it, a right click or Esc cancels. Ctrl+Z / Ctrl+Y undo and redo (10 steps), only while this "
                         "window is open.");
        changed |= sk.checkbox("Show it on the game's mesh", &s.live);
        tooltip("Writes the sculpted positions into the mesh's own GPU buffer, so the game draws, animates and shadows the\n"
                "sculpt (experimental). Off puts the mesh back as it was read; the sculpt stays in the overlay.\n"
                "Lighting still uses the old normals. Lasts until the game rebuilds the mesh (a level or costume change):\n"
                "Read mesh again then puts the sculpt back on.");
        if (!st.live_state.empty())
        {
            ImGui::SameLine();
            ImGui::TextColored(st.live_ok ? good() : warn(), "%s", st.live_state.c_str());
        }
        if (!st.tool.empty())
        {
            wrapped(good(), st.tool);
        }
        char line[200];
        std::snprintf(line, sizeof(line), "%zu vertices sculpted; %zu undo, %zu redo steps", st.sculpted, st.undo_steps, st.redo_steps);
        ImGui::TextColored(muted(), "%s", line);
        if (st.welded > 0)
        {
            ImGui::SameLine();
            std::snprintf(line, sizeof(line), "(%zu seam points move as one)", st.welded);
            ImGui::TextColored(muted(), "%s", line);
            tooltip("Where the mesh splits one point of its surface into several vertices (UV seams, hard edges),\n"
                    "selecting and moving any of them takes all of them, so the surface never opens up.");
        }
        ImGui::BeginDisabled(st.nanite);
        ImGui::BeginDisabled(st.undo_steps == 0);
        if (sk.button("Undo##sculpt"))
        {
            ov.sculpt(overlay::SculptCommand::Undo);
        }
        ImGui::EndDisabled();
        tooltip("Ctrl+Z (on this tab, or picking with the mouse over the game)");
        ImGui::SameLine();
        ImGui::BeginDisabled(st.redo_steps == 0);
        if (sk.button("Redo##sculpt"))
        {
            ov.sculpt(overlay::SculptCommand::Redo);
        }
        ImGui::EndDisabled();
        tooltip("Ctrl+Y or Ctrl+Shift+Z");
        ImGui::SameLine();
        ImGui::BeginDisabled(st.sculpted == 0);
        if (sk.button("Reset sculpt"))
        {
            ov.sculpt(overlay::SculptCommand::Clear);
        }
        ImGui::EndDisabled();
        tooltip("Puts the whole mesh back as it was read (one undo step).");
        ImGui::EndDisabled(); // Nanite
        if (st.sculpt_revision != m_sculpt_said && !st.sculpt_message.empty())
        {
            m_sculpt_said = st.sculpt_revision;
            set_message(st.sculpt_message);
        }
        if (!st.sculpt_message.empty())
        {
            wrapped(muted(), st.sculpt_message);
        }

        ImGui::Spacing();
        section_bar("Morphs of this costume");
        ImGui::SetNextItemWidth(px(260.0f));
        ImGui::InputTextWithHint("##morph_name", "Morph name", m_morph_name, sizeof(m_morph_name));
        ImGui::SameLine();
        std::string name = m_morph_name;
        while (!name.empty() && (name.back() == ' ' || name.front() == ' '))
        {
            name = name.back() == ' ' ? name.substr(0, name.size() - 1) : name.substr(1);
        }
        ImGui::BeginDisabled(st.sculpted == 0 || name.empty() || st.nanite);
        if (sk.button("Save as morph"))
        {
            ov.sculpt(overlay::SculptCommand::Save, name);
        }
        ImGui::EndDisabled();
        tooltip("Writes the sculpt as a .ubsmorph file (only the vertices that moved) under _library\\morphs\\<costume> in the presets\n"
                "folder, and lists it with the costume worn in _library\\costumes.json. The same name again replaces it.");
        const std::vector<overlay::MorphInfo> list = ov.morphs();
        if (list.empty())
        {
            ImGui::TextColored(muted(), "No morphs saved for the costume worn now.");
            return;
        }
        if (ImGui::BeginTable("##sculpt_morphs", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
        {
            ImGui::TableSetupColumn("Morph");
            ImGui::TableSetupColumn("Mesh");
            ImGui::TableSetupColumn("Vertices");
            ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableHeadersRow();
            const double now = ImGui::GetTime();
            for (const overlay::MorphInfo& m : list)
            {
                ImGui::PushID(m.name.c_str());
                const bool other = !m.mesh.empty() && !st.mesh_path.empty() && fold(m.mesh) != fold(st.mesh_path);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(m.name.c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(other ? muted() : ImGui::GetStyle().Colors[ImGuiCol_Text], "%s", m.component.empty() ? m.mesh.c_str() : m.component.c_str());
                const std::string about = (m.mesh.empty() ? std::string("(mesh path not known)") : m.mesh) + ", LOD " + std::to_string(m.lod) +
                                          (other ? "\nAnother mesh: pick it in Mesh above to load this." : "");
                tooltip(about.c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::AlignTextToFramePadding();
                ImGui::Text("%u", m.deltas);
                ImGui::TableSetColumnIndex(3);
                ImGui::BeginDisabled(other || st.vertices == 0 || st.nanite);
                if (sk.button("Load"))
                {
                    ov.sculpt(overlay::SculptCommand::Load, m.name);
                    std::snprintf(m_morph_name, sizeof(m_morph_name), "%s", m.name.c_str());
                }
                ImGui::EndDisabled();
                tooltip("Puts the morph on the mesh as read, in place of the sculpt (one undo step).");
                ImGui::SameLine();
                const bool asked = m_morph_delete == m.name && now - m_morph_delete_time < 3.0;
                if (sk.button(asked ? "Sure?" : "Delete"))
                {
                    if (asked)
                    {
                        ov.sculpt(overlay::SculptCommand::Delete, m.name);
                        m_morph_delete.clear();
                    }
                    else
                    {
                        m_morph_delete = m.name;
                        m_morph_delete_time = now;
                    }
                }
                tooltip("Deletes the morph's file and its entry (press twice).");
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }

    void PanelView::draw_morphs()
    {
        m_sculptor_tab = true;
        Skin& sk = skin();
        overlay::Control& ov = *m_mesh_overlay;
        overlay::Settings s = ov.settings();
        const overlay::Status st = ov.status();
        bool changed = false;
        ImGui::BeginChild("##morphs_scroll", ImVec2(0, 0), ImGuiChildFlags_None);

        section_bar("Mesh overlay (prototype)");
        wrapped(muted(), "Draws the character's mesh over the game, read once from the GPU, skinned with the live pose. "
                         "It is a separate see-through window: the game's renderer, upscaler and frame generation are not touched.");
        ImGui::Spacing();
        changed |= sk.checkbox("Show the overlay", &s.shown);
        ImGui::SameLine();
        if (sk.button("Read mesh again", "refresh"))
        {
            ov.reload();
        }
        tooltip("Reads the mesh from the game again (after a costume change, or to try another LOD).");

        // which mesh
        const std::vector<overlay::RigChoice> rigs = ov.rigs();
        if (!rigs.empty())
        {
            std::string current = st.rig_label.empty() ? std::string("(main mesh)") : st.rig_label;
            ImGui::SetNextItemWidth(px(320.0f));
            if (ImGui::BeginCombo("Mesh##mesh_overlay_rig", current.c_str()))
            {
                for (const overlay::RigChoice& r : rigs)
                {
                    const std::string label = r.label + (r.primary ? "  (main)" : "");
                    if (ImGui::Selectable(label.c_str(), r.address == st.rig))
                    {
                        ov.choose_rig(r.address);
                    }
                }
                ImGui::EndCombo();
            }
        }

        // state line
        const bool showing = st.state == "showing";
        wrapped(showing ? good() : (st.state == "off" ? muted() : warn()), "State: " + st.state);
        if (st.vertices)
        {
            char line[256];
            std::snprintf(line, sizeof(line), "LOD %d of %d, %zu vertices (%zu in view), %zu triangles, from %s; weights: %s; %.1f ms a frame", st.lod,
                          st.lod_count, st.vertices, st.visible, st.triangles, st.source.c_str(), st.weights.c_str(), st.frame_ms);
            wrapped(muted(), line);
            if (showing && !st.pose_source.empty() && st.pose_source != "its own")
            {
                wrapped(muted(), "Pose from " + st.pose_source + ": this piece has no pose of its own.");
            }
            if (showing && (!st.native_camera || !st.native_transform))
            {
                wrapped(warn(), std::string("Following the script's reports for the ") + (!st.native_camera ? "camera" : "") +
                                    (!st.native_camera && !st.native_transform ? " and the " : "") + (!st.native_transform ? "character's position" : "") +
                                    " (a few times a second, so it lags when moving).");
            }
        }

        ImGui::Spacing();
        section_bar("Display");
        int mode = s.draw == overlay::DrawMode::Wireframe ? 1 : 0;
        changed |= ImGui::RadioButton("Points", &mode, 0);
        ImGui::SameLine();
        changed |= ImGui::RadioButton("Wireframe", &mode, 1);
        s.draw = mode == 1 ? overlay::DrawMode::Wireframe : overlay::DrawMode::Points;
        ImGui::SameLine();
        changed |= sk.checkbox("Hide the back", &s.depth_test);
        tooltip("A small depth buffer drawn on the CPU from the mesh's own triangles hides what is behind the body.\n"
                "Other meshes (hair, clothes, the scene) do not hide anything.");
        ImGui::SetNextItemWidth(px(220.0f));
        changed |= sk.slider_float("Opacity##mesh_overlay", &s.opacity, 0.1f, 1.0f, "%.2f");
        ImGui::SetNextItemWidth(px(220.0f));
        int lod = s.lod;
        if (ImGui::InputInt("LOD (-1 = auto)##mesh_overlay", &lod))
        {
            s.lod = std::clamp(lod, -1, 7);
            changed = true;
        }

        // weight view: one bone's weights as a heat map
        ImGui::Spacing();
        section_bar("Bone weights");
        {
            const std::string current = s.weight_bone >= 0 && static_cast<size_t>(s.weight_bone) < st.bones.size() ? st.bones[s.weight_bone] : "(none)";
            ImGui::SetNextItemWidth(px(260.0f));
            ImGui::InputTextWithHint("##mesh_bone_filter", "Search bones", m_mesh_bone_filter, sizeof(m_mesh_bone_filter));
            ImGui::SameLine();
            ImGui::SetNextItemWidth(px(260.0f));
            if (ImGui::BeginCombo("Show weights of##mesh_overlay_bone", current.c_str(), ImGuiComboFlags_HeightLarge))
            {
                if (ImGui::Selectable("(none)", s.weight_bone < 0))
                {
                    s.weight_bone = -1;
                    changed = true;
                }
                const std::string filter = fold(m_mesh_bone_filter);
                for (size_t i = 0; i < st.bones.size(); ++i)
                {
                    if (!filter.empty() && fold(st.bones[i]).find(filter) == std::string::npos)
                    {
                        continue;
                    }
                    if (ImGui::Selectable(st.bones[i].c_str(), static_cast<int>(i) == s.weight_bone))
                    {
                        s.weight_bone = static_cast<int>(i);
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SetNextItemWidth(px(220.0f));
            sk.slider_float("Threshold##mesh_overlay", &m_mesh_threshold, 0.01f, 1.0f, "%.2f");
            ImGui::SameLine();
            ImGui::BeginDisabled(s.weight_bone < 0);
            if (sk.button("Select weighted vertices"))
            {
                ov.select_weighted(s.weight_bone, m_mesh_threshold);
            }
            ImGui::EndDisabled();
            tooltip("Adds every vertex with at least this much weight on the bone to the selection.");
        }

        // picking
        ImGui::Spacing();
        section_bar("Pick vertices");
        changed |= sk.checkbox("Pick mode", &s.pick);
        tooltip("While on, the overlay takes the mouse over the game: left button adds what is under the brush, right button\n"
                "removes it, the wheel sizes the brush; with Shift (or G / R / S) they sculpt the selection (below).\n"
                "Keep this window in front so the game lets go of the mouse.");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(px(220.0f));
        changed |= sk.slider_float("Brush##mesh_overlay", &s.brush, 4.0f, 400.0f, "%.0f px");
        changed |= sk.checkbox("Block game input while picking", &s.block_input);
        tooltip("While Pick mode is on, the game's keyboard, mouse and gamepad input is held back before the game sees it\n"
                "(no attacks or skills while you click). This window and the overlay keep theirs. Pick mode off gives it back.\n"
                "Turn off another tool's own input blocking (UUU) meanwhile: it would hold back this window's input too.\n"
                "Console: 'ubs mesh unblock' turns Pick mode off.");
        if (s.pick && s.block_input && !st.input_block.empty())
        {
            const bool on = st.input_block.rfind("blocked", 0) == 0;
            wrapped(on ? good() : warn(), "Game input: " + st.input_block);
        }
        if (sk.button("Clear selection"))
        {
            ov.clear_selection();
        }
        ImGui::SameLine();
        if (sk.button("Invert"))
        {
            ov.invert_selection();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(st.selected == 0);
        if (sk.button("Export selection"))
        {
            const std::string file = ov.export_selection();
            set_message(file.empty() ? "Could not write the selection" : "Selection written to " + file);
        }
        ImGui::EndDisabled();
        char line[128];
        std::snprintf(line, sizeof(line), "%zu vertices selected", st.selected);
        ImGui::TextColored(muted(), "%s", line);
        if (!st.selection.empty() && ImGui::BeginTable("##mesh_selection", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
        {
            ImGui::TableSetupColumn("Bone");
            ImGui::TableSetupColumn("Vertices");
            ImGui::TableSetupColumn("Share of the weight");
            ImGui::TableHeadersRow();
            double total = 0.0;
            for (const mesh::BoneShare& b : st.selection)
            {
                total += b.weight;
            }
            for (size_t i = 0; i < st.selection.size() && i < 10; ++i)
            {
                const mesh::BoneShare& b = st.selection[i];
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(b.bone < st.bones.size() ? st.bones[b.bone].c_str() : "?");
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%zu", b.vertices);
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%.0f%%", total > 0 ? b.weight * 100.0 / total : 0.0);
            }
            ImGui::EndTable();
        }

        draw_sculpt(st, s, changed);

        if (!st.report.empty() && ImGui::CollapsingHeader("What was found in the game's memory"))
        {
            wrapped(muted(), st.report);
        }
        ImGui::EndChild();
        if (changed)
        {
            ov.set_settings(s);
        }
    }
} // namespace uuepbs::ui
