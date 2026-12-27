#include "costume_presets.hpp"

#include "json.hpp"
#include "sculpt.hpp" // fold_case

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>

namespace fs = std::filesystem;

namespace uuepbs
{
    namespace
    {
        using json::JsonReader;
        using json::JsonValue;

        std::string quote(const std::string& s)
        {
            std::string out = "\"";
            for (const char c : s)
            {
                if (c == '"' || c == '\\')
                {
                    out.push_back('\\');
                    out.push_back(c);
                }
                else if (static_cast<unsigned char>(c) < 0x20)
                {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                }
                else
                {
                    out.push_back(c);
                }
            }
            return out + "\"";
        }

        std::string text_of(const JsonValue* v)
        {
            return v && v->kind == JsonValue::Kind::String ? v->text : std::string();
        }

        bool same_preset(const std::string& a, const std::string& b) { return fold_case(a) == fold_case(b); }

        bool write_atomically(const fs::path& file, const std::string& body)
        {
            std::error_code ec;
            fs::create_directories(file.parent_path(), ec);
            fs::path temp = file;
            temp += ".tmp";
            {
                std::ofstream f(temp, std::ios::binary | std::ios::trunc);
                f.write(body.data(), static_cast<std::streamsize>(body.size()));
                if (!f)
                {
                    return false;
                }
            }
            fs::rename(temp, file, ec);
            if (ec)
            {
                fs::remove(temp, ec);
                return false;
            }
            return true;
        }

        std::string shown(const CostumePresets::Costume& c) { return c.label.empty() ? c.key : c.label; }
    } // namespace

    const char* CostumePresets::others_name(Others mode)
    {
        return mode == Others::Preset ? "preset" : "reset";
    }

    std::string CostumePresets::serialize(const Data& data)
    {
        std::string out = "{\n  \"format\": \"UUEPBS costume presets\",\n  \"version\": 1,\n  \"costumes\": {";
        bool first = true;
        std::map<std::string, int> keys; // links and costumes with morphs, in key order
        for (const auto& [key, l] : data.links)
        {
            if (!key.empty() && !l.preset.empty())
            {
                keys[key] = 1;
            }
        }
        for (const auto& [key, m] : data.morphs)
        {
            if (!key.empty() && !m.list.empty())
            {
                keys[key] = 1;
            }
        }
        for (const auto& [key, unused] : keys)
        {
            (void)unused;
            const auto l = data.links.find(key);
            const auto m = data.morphs.find(key);
            const bool linked = l != data.links.end() && !l->second.preset.empty();
            const bool morphed = m != data.morphs.end() && !m->second.list.empty();
            const std::string path = linked ? l->second.path : m->second.path;
            const std::string label = linked ? l->second.label : m->second.label;
            const std::string meshes = linked ? l->second.meshes : m->second.meshes;
            out += first ? "\n" : ",\n";
            first = false;
            out += "    " + quote(key) + ": { \"path\": " + quote(path) + ", \"name\": " + quote(label) + ", \"meshes\": " + quote(meshes) +
                   ", \"preset\": " + quote(linked ? l->second.preset : std::string());
            if (morphed)
            {
                out += ",\n      \"morphs\": [";
                bool firstMorph = true;
                for (const Morph& x : m->second.list)
                {
                    char crc[16], range[96];
                    std::snprintf(crc, sizeof(crc), "%08x", x.positions_crc);
                    std::snprintf(range, sizeof(range), "\"min\": %.6g, \"max\": %.6g", x.min, x.max);
                    out += firstMorph ? "\n" : ",\n";
                    firstMorph = false;
                    out += "        { \"name\": " + quote(x.name) + ", \"file\": " + quote(x.file) + ", \"mesh\": " + quote(x.mesh) +
                           ", \"component\": " + quote(x.component) + ", \"lod\": " + std::to_string(x.lod) + ", \"vertices\": " + std::to_string(x.vertices) +
                           ", \"positions_crc\": \"" + crc + "\", \"deltas\": " + std::to_string(x.deltas) + ", " + range + " }";
                }
                out += " ]";
            }
            out += " }";
        }
        out += first ? "},\n" : "\n  },\n";
        out += std::string("  \"autoload\": ") + (data.autoload ? "true" : "false") + ",\n";
        out += std::string("  \"persistent\": ") + (data.persistent ? "true" : "false") + ",\n";
        out += "  \"others\": " + quote(others_name(data.others)) + ",\n";
        out += "  \"others_preset\": " + quote(data.others_preset) + ",\n";
        out += "  \"last\": " + quote(data.last) + "\n}\n";
        return out;
    }

    bool CostumePresets::parse(const std::string& text, Data& out)
    {
        out = Data{};
        std::string_view body = text;
        if (body.size() >= 3 && body.substr(0, 3) == "\xEF\xBB\xBF")
        {
            body.remove_prefix(3);
        }
        JsonValue root;
        std::string error;
        if (!JsonReader(std::string(body)).read(root, error) || root.kind != JsonValue::Kind::Object)
        {
            return false;
        }
        const JsonValue* costumes = root.find("costumes");
        if (!costumes || costumes->kind != JsonValue::Kind::Object)
        {
            return false;
        }
        for (const auto& [key, v] : costumes->members)
        {
            if (key.empty() || v.kind != JsonValue::Kind::Object)
            {
                continue;
            }
            Link l{key, text_of(v.find("path")), text_of(v.find("name")), text_of(v.find("meshes")), text_of(v.find("preset"))};
            if (const JsonValue* morphs = v.find("morphs"); morphs && morphs->kind == JsonValue::Kind::Array)
            {
                MorphSet set{l.path, l.label, l.meshes, {}};
                for (const JsonValue& m : morphs->items)
                {
                    if (m.kind != JsonValue::Kind::Object)
                    {
                        continue;
                    }
                    const auto number = [&](const char* name, double fallback) {
                        const JsonValue* n = m.find(name);
                        return n && n->kind == JsonValue::Kind::Number ? n->number : fallback;
                    };
                    Morph x;
                    x.name = text_of(m.find("name"));
                    x.file = text_of(m.find("file"));
                    if (x.name.empty() || x.file.empty())
                    {
                        continue;
                    }
                    x.mesh = text_of(m.find("mesh"));
                    x.component = text_of(m.find("component"));
                    x.lod = static_cast<int>(number("lod", 0));
                    x.vertices = static_cast<uint32_t>(number("vertices", 0));
                    x.positions_crc = static_cast<uint32_t>(std::strtoul(text_of(m.find("positions_crc")).c_str(), nullptr, 16));
                    x.deltas = static_cast<uint32_t>(number("deltas", 0));
                    x.min = number("min", 0.0);
                    x.max = number("max", 1.0);
                    set.list.push_back(std::move(x));
                }
                if (!set.list.empty())
                {
                    out.morphs[key] = std::move(set);
                }
            }
            if (!l.preset.empty())
            {
                out.links[key] = std::move(l);
            }
        }
        const std::string others = fold_case(text_of(root.find("others")));
        out.others = others == "preset" ? Others::Preset : Others::Reset;
        out.others_preset = text_of(root.find("others_preset"));
        if (out.others == Others::Preset && out.others_preset.empty())
        {
            out.others = Others::Reset;
        }
        const JsonValue* autoload = root.find("autoload");
        out.autoload = !(autoload && autoload->kind == JsonValue::Kind::Bool && !autoload->boolean); // missing = on
        const JsonValue* persistent = root.find("persistent");
        out.persistent = (persistent && persistent->kind == JsonValue::Kind::Bool && persistent->boolean) || others == "keep";
        out.last = text_of(root.find("last"));
        return true;
    }

    void CostumePresets::set_presets_folder(const fs::path& presets_folder)
    {
        std::lock_guard guard(m_lock);
        m_file = presets_folder.empty() ? fs::path() : presets_folder / kFolderName / kFileName;
        m_data = Data{};
        m_stamp = {};
        reload_locked();
    }

    bool CostumePresets::ready() const
    {
        std::lock_guard guard(m_lock);
        return !m_file.empty();
    }

    void CostumePresets::reload_if_changed()
    {
        std::lock_guard guard(m_lock);
        reload_locked();
    }

    void CostumePresets::reload_locked()
    {
        if (m_file.empty())
        {
            return;
        }
        std::error_code ec;
        const auto stamp = fs::last_write_time(m_file, ec);
        if (ec)
        {
            return; // no file yet: nothing linked
        }
        if (stamp == m_stamp)
        {
            return;
        }
        m_stamp = stamp;
        std::ifstream f(m_file, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        Data data;
        if (parse(ss.str(), data))
        {
            m_data = std::move(data);
        }
    }

    bool CostumePresets::write_locked()
    {
        if (m_file.empty() || !write_atomically(m_file, serialize(m_data)))
        {
            return false;
        }
        std::error_code ec;
        m_stamp = fs::last_write_time(m_file, ec);
        return true;
    }

    CostumePresets::Action CostumePresets::wear(const Costume& c, bool has_sliders)
    {
        std::lock_guard guard(m_lock);
        Action a;
        if (c.key.empty() || m_file.empty())
        {
            return a;
        }
        if (m_current && m_current->key == c.key)
        {
            m_current->label = c.label; // the same costume (a readable name may come later)
            m_current->meshes = c.meshes;
            return a;
        }
        reload_locked();
        const bool first = !m_current;
        m_current = c;
        const bool again = first && c.key == m_data.last && has_sliders;
        if (m_data.last != c.key)
        {
            m_data.last = c.key;
            write_locked();
        }
        if (again)
        {
            a.text = "costume " + shown(c) + " (worn last time): the session's sliders stay";
            return a;
        }
        const auto own = m_data.links.find(c.key);
        if (own != m_data.links.end() && !m_data.autoload)
        {
            a.text = "costume " + shown(c) + ": preset " + own->second.preset + " is linked, not loaded (auto-load linked presets off)";
            return a;
        }
        if (own != m_data.links.end())
        {
            a.kind = Action::Kind::Load;
            a.preset = own->second.preset;
            a.text = "costume " + shown(c) + ": its preset " + a.preset;
            return a;
        }
        if (const auto like = similar_locked(c))
        {
            a.kind = Action::Kind::Ask;
            a.preset = like->preset;
            a.text = "costume " + shown(c) + " changed since preset " + like->preset +
                     " was linked to it (a mod update or a replacer?): Presets tab > This costume can use it again";
            return a;
        }
        if (m_data.persistent)
        {
            a.text = "costume " + shown(c) + ": no preset linked, sliders kept (persistent sliders)";
        }
        else if (m_data.others == Others::Preset)
        {
            a.kind = Action::Kind::Load;
            a.preset = m_data.others_preset;
            a.text = "costume " + shown(c) + ": no preset of its own, the preset for other costumes " + a.preset;
        }
        else
        {
            a.kind = Action::Kind::Reset;
            a.text = "costume " + shown(c) + ": no preset of its own, sliders reset (persistent sliders off)";
        }
        return a;
    }

    std::optional<CostumePresets::Costume> CostumePresets::current() const
    {
        std::lock_guard guard(m_lock);
        return m_current;
    }

    std::optional<CostumePresets::Link> CostumePresets::link_of(const std::string& key) const
    {
        std::lock_guard guard(m_lock);
        const auto it = m_data.links.find(key);
        if (it == m_data.links.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    std::optional<CostumePresets::Link> CostumePresets::similar_locked(const Costume& c) const
    {
        if (c.path.empty() || m_data.links.count(c.key))
        {
            return std::nullopt;
        }
        for (const auto& [key, l] : m_data.links)
        {
            if (l.path == c.path)
            {
                return l;
            }
        }
        return std::nullopt;
    }

    std::optional<CostumePresets::Link> CostumePresets::similar_to(const Costume& c) const
    {
        std::lock_guard guard(m_lock);
        return similar_locked(c);
    }

    bool CostumePresets::link(const Costume& c, const std::string& preset)
    {
        std::lock_guard guard(m_lock);
        if (c.key.empty() || preset.empty() || m_file.empty())
        {
            return false;
        }
        reload_locked();
        m_data.links[c.key] = Link{c.key, c.path, c.label, c.meshes, preset};
        return write_locked();
    }

    bool CostumePresets::unlink(const std::string& key)
    {
        std::lock_guard guard(m_lock);
        reload_locked();
        if (!m_data.links.erase(key))
        {
            return false;
        }
        return write_locked();
    }

    bool CostumePresets::adopt(const Costume& c)
    {
        std::lock_guard guard(m_lock);
        reload_locked();
        const auto like = similar_locked(c);
        if (!like)
        {
            return false;
        }
        m_data.links.erase(like->key);
        m_data.links[c.key] = Link{c.key, c.path, c.label, c.meshes, like->preset};
        return write_locked();
    }

    std::vector<CostumePresets::Link> CostumePresets::links() const
    {
        std::lock_guard guard(m_lock);
        std::vector<Link> out;
        for (const auto& [key, l] : m_data.links)
        {
            out.push_back(l);
        }
        std::sort(out.begin(), out.end(), [](const Link& a, const Link& b) {
            const std::string fa = fold_case(a.label), fb = fold_case(b.label);
            return fa != fb ? fa < fb : a.key < b.key;
        });
        return out;
    }

    CostumePresets::Others CostumePresets::others() const
    {
        std::lock_guard guard(m_lock);
        return m_data.others;
    }

    std::string CostumePresets::others_preset() const
    {
        std::lock_guard guard(m_lock);
        return m_data.others_preset;
    }

    bool CostumePresets::set_others(Others mode, const std::string& preset)
    {
        std::lock_guard guard(m_lock);
        if (m_file.empty() || (mode == Others::Preset && preset.empty()))
        {
            return false;
        }
        reload_locked();
        m_data.others = mode;
        m_data.others_preset = mode == Others::Preset ? preset : std::string();
        return write_locked();
    }

    bool CostumePresets::persistent() const
    {
        std::lock_guard guard(m_lock);
        return m_data.persistent;
    }

    bool CostumePresets::set_persistent(bool on)
    {
        std::lock_guard guard(m_lock);
        if (m_file.empty())
        {
            return false;
        }
        reload_locked();
        m_data.persistent = on;
        return write_locked();
    }

    bool CostumePresets::autoload() const
    {
        std::lock_guard guard(m_lock);
        return m_data.autoload;
    }

    bool CostumePresets::set_autoload(bool on)
    {
        std::lock_guard guard(m_lock);
        if (m_file.empty())
        {
            return false;
        }
        reload_locked();
        m_data.autoload = on;
        return write_locked();
    }

    bool CostumePresets::add_morph(const Costume& c, const Morph& m)
    {
        std::lock_guard guard(m_lock);
        if (c.key.empty() || m.name.empty() || m.file.empty() || m_file.empty())
        {
            return false;
        }
        reload_locked();
        MorphSet& set = m_data.morphs[c.key];
        set.path = c.path;
        set.label = c.label;
        set.meshes = c.meshes;
        const auto same = std::find_if(set.list.begin(), set.list.end(), [&](const Morph& x) { return fold_case(x.name) == fold_case(m.name); });
        if (same != set.list.end())
        {
            *same = m;
        }
        else
        {
            set.list.push_back(m);
        }
        return write_locked();
    }

    std::vector<CostumePresets::Morph> CostumePresets::morphs_of(const std::string& key) const
    {
        std::lock_guard guard(m_lock);
        const auto it = m_data.morphs.find(key);
        return it == m_data.morphs.end() ? std::vector<Morph>{} : it->second.list;
    }

    bool CostumePresets::remove_morph(const std::string& key, const std::string& name)
    {
        std::lock_guard guard(m_lock);
        reload_locked();
        const auto it = m_data.morphs.find(key);
        if (it == m_data.morphs.end())
        {
            return false;
        }
        auto& list = it->second.list;
        const auto before = list.size();
        list.erase(std::remove_if(list.begin(), list.end(), [&](const Morph& x) { return fold_case(x.name) == fold_case(name); }), list.end());
        if (list.size() == before)
        {
            return false;
        }
        if (list.empty())
        {
            m_data.morphs.erase(it);
        }
        return write_locked();
    }

    size_t CostumePresets::forget_preset(const std::string& preset)
    {
        std::lock_guard guard(m_lock);
        reload_locked();
        size_t gone = 0;
        for (auto it = m_data.links.begin(); it != m_data.links.end();)
        {
            if (same_preset(it->second.preset, preset))
            {
                it = m_data.links.erase(it);
                ++gone;
            }
            else
            {
                ++it;
            }
        }
        const bool others = m_data.others == Others::Preset && same_preset(m_data.others_preset, preset);
        if (others)
        {
            m_data.others = Others::Reset;
            m_data.others_preset.clear();
        }
        if (gone || others)
        {
            write_locked();
        }
        return gone;
    }
} // namespace uuepbs
