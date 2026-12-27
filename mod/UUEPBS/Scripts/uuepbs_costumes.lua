-- UUEPBS - which costume the player wears (per-costume presets, Presets tab > This costume)
--
-- A costume is told apart by two keys, both worked out from the player's skeletal meshes:
--   * the path key: the asset paths of the costume meshes (face, head, hair, eyes and weapons are not part
--     of a costume by default; a profile's CostumeIgnore / CostumeMeshes changes that)
--   * the fingerprint key: the path key plus, for each mesh, what its asset says about itself - material
--     slot names and count, bone count, morph target count, imported bounds (rounded to 1 cm). A replacer
--     mod keeps the vanilla path but almost never all of these, so it gets its own presets.
-- Only the mesh asset is read, never the component's materials: games (and the Looks tab) put dynamic
-- material instances on the component at run time.
-- The DLL links presets to fingerprint keys; when only the path key matches (a mod updated, a replacer
-- installed) it asks in the window instead of loading anything.
--
-- A costume is reported once it has stayed the same for a moment (games swap meshes in steps).
local C = {}

-- accessories ("ACC_EAR_13M", "SBAccSlot1") and weapons ("CH_W_Sword_01") are swapped on their own, not with the costume
C.DEFAULT_IGNORE = { "face", "head", "hair", "eye", "teeth", "tongue", "lash", "brow", "weapon", "wpn", "_w_", "sword", "acc_", "accslot" }
C.SETTLE_MS = 1500

local function lower_list(list)
    local out = {}
    if type(list) == "table" then
        for _, w in ipairs(list) do
            if type(w) == "string" and w ~= "" then
                out[#out + 1] = w:lower()
            end
        end
    end
    return out
end

local function has_word(text, words)
    text = tostring(text or ""):lower()
    for _, w in ipairs(words) do
        if text:find(w, 1, true) then
            return true
        end
    end
    return false
end

-- 64-bit key as 16 hex digits (two 32-bit FNV-1a passes with different seeds)
function C.hash(text)
    local a, b = 0x811C9DC5, 0x050C5D1F
    for i = 1, #text do
        local c = text:byte(i)
        a = ((a ~ c) * 0x01000193) & 0xFFFFFFFF
        b = ((b ~ c) * 0x01000193) & 0xFFFFFFFF
    end
    return string.format("%08x%08x", a, b)
end

local function each(list, fn)
    if list == nil then
        return
    end
    if type(list) == "table" and list.ForEach == nil then
        for _, v in ipairs(list) do
            fn(v)
        end
        return
    end
    list:ForEach(function(_, v)
        local item = v
        if type(v) == "table" or type(v) == "userdata" then
            local ok, got = pcall(function()
                return v:get()
            end)
            if ok and got ~= nil then
                item = got
            end
        end
        fn(item)
    end)
end

local function text_of(v)
    if v == nil then
        return nil
    end
    if type(v) == "string" then
        return v
    end
    local ok, s = pcall(function()
        return v:ToString()
    end)
    return ok and type(s) == "string" and s or nil
end

local function round(x)
    x = tonumber(x)
    return x and math.floor(x + 0.5) or nil
end

-- What the mesh asset says about itself, e.g. "slots=Body,Skin;bones=184;morphs=3;bounds=40,22,90".
-- Every read is guarded: a field the game's UE4SS build cannot read is left out (the same on every run).
function C.fingerprint(mesh, comp)
    local out = {}
    local slots, count = {}, 0
    pcall(function()
        each(mesh.Materials, function(m)
            count = count + 1
            local name
            pcall(function()
                name = text_of(m.MaterialSlotName)
            end)
            slots[#slots + 1] = name or "?"
        end)
    end)
    out[#out + 1] = "slots" .. count .. "=" .. table.concat(slots, ",")
    local bones
    pcall(function()
        bones = comp and comp:GetNumBones()
    end)
    if tonumber(bones) then
        out[#out + 1] = "bones=" .. math.floor(bones)
    end
    local morphs = 0
    pcall(function()
        each(mesh.MorphTargets, function()
            morphs = morphs + 1
        end)
    end)
    out[#out + 1] = "morphs=" .. morphs
    pcall(function()
        local e = mesh.ImportedBounds.BoxExtent
        local x, y, z = round(e.X), round(e.Y), round(e.Z)
        if x and y and z then
            out[#out + 1] = string.format("bounds=%d,%d,%d", x, y, z)
        end
    end)
    return table.concat(out, ";")
end

-- helpers = { mesh_asset(comp), name_of(obj), path_of(obj), addr_of(obj) (optional), clean(name) -> readable or nil (optional) }
function C.new(opts)
    opts = opts or {}
    local self = {
        ignore = opts.ignore and lower_list(opts.ignore) or lower_list(C.DEFAULT_IGNORE),
        only = opts.only and lower_list(opts.only) or {},
        settleMs = tonumber(opts.settleMs) or C.SETTLE_MS,
        h = opts.helpers or {},
        current = nil, -- { path, key, label, meshes } reported to the DLL
        pending = nil, -- { costume, since }
        watch = {},    -- { comp, ... } the costume meshes (main.lua notices an asset swap on them)
        prints = {},   -- mesh path@address -> fingerprint (asset data does not change while it is loaded)
    }
    if #self.only == 0 then
        self.only = nil
    end
    return setmetatable(self, { __index = C })
end

-- Is this mesh part of the costume? CostumeMeshes (if set) names the ones that are; else everything that
-- is not in CostumeIgnore. Matched in the component name and the asset name, any case.
function C:counts(compName, assetName)
    if self.only then
        return has_word(compName, self.only) or has_word(assetName, self.only)
    end
    return not (has_word(compName, self.ignore) or has_word(assetName, self.ignore))
end

-- The costume made by `comps` (the player's skeletal mesh components), or nil when none counts. `hidden`
-- (component -> true) names meshes that are hidden or have no bones: still watched (an asset swap on them is
-- noticed), but not part of the costume. Wuchang keeps empty, hidden base body parts next to the outfit.
function C:costume_of(comps, hidden)
    local h = self.h
    local parts, seen, watch = {}, {}, {}
    for _, comp in ipairs(comps or {}) do
        local mesh = h.mesh_asset(comp)
        if mesh then
            local an = h.name_of(mesh)
            if an ~= "" and an ~= "None" and self:counts(h.name_of(comp), an) then
                local path = h.path_of(mesh)
                watch[#watch + 1] = comp
                if not seen[path] and not (hidden and hidden[comp]) then
                    seen[path] = true
                    -- by path and object: a replacer loaded later has the same path
                    local at = path .. "@" .. tostring(h.addr_of and h.addr_of(mesh) or "")
                    local fp = self.prints[at]
                    if not fp then
                        fp = C.fingerprint(mesh, comp)
                        self.prints[at] = fp
                    end
                    parts[#parts + 1] = { path = path, name = an, fp = fp }
                end
            end
        end
    end
    if #parts == 0 then
        return nil, watch
    end
    local labels = {}
    for _, p in ipairs(parts) do
        labels[#labels + 1] = (h.clean and h.clean(p.name)) or p.name
    end
    table.sort(parts, function(a, b)
        return a.path < b.path
    end)
    local paths, prints, meshes = {}, {}, {}
    for _, p in ipairs(parts) do
        paths[#paths + 1] = p.path
        prints[#prints + 1] = p.path .. "|" .. p.fp
        meshes[#meshes + 1] = p.name
    end
    local label = table.concat(labels, " + ")
    if #label > 80 then
        label = label:sub(1, 77) .. "..."
    end
    return {
        path = C.hash(table.concat(paths, "\n")),
        key = C.hash(table.concat(prints, "\n")),
        label = label,
        meshes = table.concat(meshes, ", "),
    }, watch
end

-- A collect of the player: remembers what it wears (reported after settleMs without a change).
function C:observe(comps, now, hidden)
    local c, watch = self:costume_of(comps, hidden)
    self.watch = watch
    if not c then
        self.pending = nil -- nothing to tell by (meshes unloaded for a moment): keep the last one
        return
    end
    if self.current and self.current.key == c.key then
        self.current.label, self.current.meshes = c.label, c.meshes
        self.pending = nil
        return
    end
    if not self.pending or self.pending.costume.key ~= c.key then
        self.pending = { costume = c, since = now }
    end
end

-- Each tick: true when the reported costume changed (the bridge needs rewriting).
function C:tick(now)
    local p = self.pending
    if p and now - p.since >= self.settleMs then
        self.pending = nil
        self.current = p.costume
        return true
    end
    return false
end

-- The bridge line ("" when no costume is known yet). clean() strips tabs and line breaks.
function C:line(clean)
    local c = self.current
    if not c then
        return ""
    end
    return "costume\t" .. c.path .. "\t" .. c.key .. "\t" .. clean(c.label) .. "\t" .. clean(c.meshes)
end

return C
