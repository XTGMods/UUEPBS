// UUEPBS - Morphs tab (prototype): the mesh overlay's controls and vertex picking
//
// The tab only talks to overlay::Control (core/mesh_view.hpp); the overlay itself is a separate window
// over the game (win/mesh_overlay.hpp). This is the first step towards the runtime morph creator: pick a
// region of the mesh by bone weight or with the brush, see what it is weighted to, export it.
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

    void PanelView::draw_morphs()
    {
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
                "removes it, the wheel sizes the brush. Keep this window in front so the game lets go of the mouse.");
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
