-- UUEPBS - which costume the player wears (Scripts/uuepbs_costumes.lua) against mocked meshes.
--   lua costumes_test.lua ../../../mod/UUEPBS/Scripts
-- Checks: face / head / hair / weapon meshes are not part of a costume, the order of the components does not
-- change the keys, a replacer (same path, other asset data) keeps the path key and gets another fingerprint key,
-- another outfit changes both, the asset's materials count but the component's never do, CostumeIgnore and
-- CostumeMeshes, a costume is only reported once it settled, unreadable fields do not throw, the bridge line.
local dir = arg[1] or "../../../mod/UUEPBS/Scripts"
package.path = dir .. "/?.lua;" .. package.path

local failures = 0
local function check(cond, what)
    if not cond then
        failures = failures + 1
        print("FAIL: " .. what)
    end
end

local nextAddr = 0x1000
local function FName(s) return { ToString = function() return s end } end
-- a UE4SS TArray: ForEach(index, RemoteUnrealParam)
local function tarray(items)
    return { ForEach = function(_, fn) for i, v in ipairs(items) do fn(i - 1, { get = function() return v end }) end end }
end
local function mesh(path, slots, opts)
    opts = opts or {}
    nextAddr = nextAddr + 0x10
    local mats = {}
    for _, n in ipairs(slots) do mats[#mats + 1] = { MaterialSlotName = FName(n) } end
    local morphs = {}
    for i = 1, opts.morphs or 0 do morphs[i] = { name = "M" .. i } end
    local m = { path = path, name = path:match("%.([^.]+)$"), addr = nextAddr, Materials = tarray(mats), MorphTargets = tarray(morphs),
        ImportedBounds = { BoxExtent = opts.bounds or { X = 40.2, Y = 22.4, Z = 90.6 } } }
    if opts.broken then
        setmetatable(m, { __index = function(_, k) if k == "Materials" or k == "ImportedBounds" then error("cannot read " .. k) end end })
        m.Materials, m.ImportedBounds = nil, nil
    end
    return m
end
local function comp(name, m, bones)
    return { name = name, mesh = m, OverrideMaterials = { "MID_Wet_0" }, GetNumBones = function() return bones or 184 end }
end

local C = require("uuepbs_costumes")
local helpers = {
    mesh_asset = function(c) return c.mesh end,
    name_of = function(o) return o.name end,
    path_of = function(o) return o.path end,
    addr_of = function(o) return o.addr end,
    clean = function(n) return (n:gsub("^SK_", ""):gsub("_", " ")) end,
}

-- the asset's fingerprint
local suit = mesh("/Game/Eve/CH_P_EVE_08.CH_P_EVE_08", { "Skin", "Suit" }, { morphs = 3 })
local fp = C.fingerprint(suit, comp("Body", suit))
check(fp == "slots2=Skin,Suit;bones=184;morphs=3;bounds=40,22,91", "fingerprint: " .. fp)
local broken = mesh("/Game/Eve/Broken.Broken", {}, { broken = true })
local okB, fpB = pcall(C.fingerprint, broken, { GetNumBones = function() error("no") end })
check(okB and fpB == "slots0=;morphs=0", "unreadable fields are left out: " .. tostring(fpB))

local face = mesh("/Game/Eve/CH_P_EVE_Face.CH_P_EVE_Face", { "Face" })
local hair = mesh("/Game/Eve/SK_Ponytail.SK_Ponytail", { "Hair" })
local sword = mesh("/Game/Weapon/SK_Blade.SK_Blade", { "Metal" })
local shoes = mesh("/Game/Eve/SK_Shoes_08.SK_Shoes_08", { "Leather" })
local function wearing(...)
    return { ... }
end

local t = C.new({ helpers = helpers })
local a = t:costume_of(wearing(comp("Body", suit), comp("Face", face), comp("HairMesh", hair), comp("WeaponMesh", sword), comp("Shoes", shoes)))
check(a and a.label == "CH P EVE 08 + Shoes 08", "label from the costume meshes only: " .. tostring(a and a.label))
check(a and a.meshes == "CH_P_EVE_08, SK_Shoes_08", "mesh names sorted by path: " .. tostring(a and a.meshes))
check(a and #a.path == 16 and #a.key == 16 and a.path ~= a.key, "two 16-digit keys")
local b = t:costume_of(wearing(comp("Shoes", shoes), comp("Body", suit), comp("Face", mesh("/Game/Eve/Other_Face.Other_Face", { "Face" }))))
check(b and b.path == a.path and b.key == a.key, "order and the face do not change the costume")
-- the same mesh on two components counts once
local twice = t:costume_of(wearing(comp("Body", suit), comp("Shoes", shoes), comp("ShoesCopy", shoes)))
check(twice.key == a.key, "a mesh on two components counts once")

-- a replacer mod: same path, another asset (other material slots); the component's own materials never count
local replacer = mesh("/Game/Eve/CH_P_EVE_08.CH_P_EVE_08", { "Skin", "Suit", "Straps" }, { morphs = 3 })
local r = t:costume_of(wearing(comp("Body", replacer), comp("Shoes", shoes)))
check(r.path == a.path and r.key ~= a.key, "replacer: same path key, other fingerprint key")
local bc = comp("Body", suit)
bc.OverrideMaterials = { "MID_Dirty_7", "MID_Looks_1" }
check(t:costume_of(wearing(bc, comp("Shoes", shoes))).key == a.key, "component materials (dynamic instances) are ignored")
-- bounds rounded to 1 cm: a re-import that moves a vertex by a millimetre is the same costume
local nudged = mesh("/Game/Eve/CH_P_EVE_08.CH_P_EVE_08", { "Skin", "Suit" }, { morphs = 3, bounds = { X = 40.4, Y = 22.1, Z = 90.9 } })
check(t:costume_of(wearing(comp("Body", nudged), comp("Shoes", shoes))).key == a.key, "bounds rounded to 1 cm")
local bigger = mesh("/Game/Eve/CH_P_EVE_08.CH_P_EVE_08", { "Skin", "Suit" }, { morphs = 3, bounds = { X = 44, Y = 22.4, Z = 90.6 } })
check(t:costume_of(wearing(comp("Body", bigger), comp("Shoes", shoes))).key ~= a.key, "a bigger mesh is another fingerprint")
-- another outfit
local suit2 = mesh("/Game/Eve/CH_P_EVE_12.CH_P_EVE_12", { "Skin", "Suit" }, { morphs = 3 })
local o = t:costume_of(wearing(comp("Body", suit2), comp("Shoes", shoes)))
check(o.path ~= a.path and o.key ~= a.key, "another outfit: both keys change")
-- Stellar Blade: earrings in an accessory slot and the sword come and go without a costume change
local ear = mesh("/Game/Acc/ACC_EAR_13M.ACC_EAR_13M", { "Metal" })
local ear2 = mesh("/Game/Acc/ACC_EAR_02M.ACC_EAR_02M", { "Metal" })
local blade = mesh("/Game/Weapon/CH_W_Sword_01.CH_W_Sword_01", { "Metal" })
local eared = t:costume_of(wearing(comp("CharacterMesh0", suit), comp("SBAccSlot1", ear), comp("SBSkeletalMeshComponent_2147480877", blade)))
local eared2 = t:costume_of(wearing(comp("CharacterMesh0", suit), comp("SBAccSlot1", ear2)))
check(eared.meshes == "CH_P_EVE_08" and eared.key == eared2.key, "accessories and weapons are not part of a costume: " .. eared.meshes)
-- Wuchang: empty, hidden base body parts next to the outfit (main.lua passes the hidden / 0-bone ones): watched,
-- not part of the costume, so the same outfit has the same keys whether or not the game left them there
local baseBody = mesh("/Game/WuChang/WuChang_Base_Body.WuChang_Base_Body", { "Body" })
local jacket = mesh("/Game/WuChang/WUCH_NvJuan_Jacket.WUCH_NvJuan_Jacket", { "Cloth" })
local hiddenComp = comp("NODE_AddSkeletalMeshComponent-13_0", baseBody, 0)
local wu, wuWatch = t:costume_of(wearing(hiddenComp, comp("NODE_AddSkeletalMeshComponent-13_4", jacket)), { [hiddenComp] = true })
local wuPlain = t:costume_of(wearing(comp("NODE_AddSkeletalMeshComponent-13_10", jacket)))
check(wu and wu.meshes == "WUCH_NvJuan_Jacket" and wu.key == wuPlain.key, "hidden / 0-bone meshes are not part of a costume: " .. tostring(wu and wu.meshes))
check(#wuWatch == 2, "hidden meshes are still watched: " .. #wuWatch)
check(t:costume_of(wearing(hiddenComp), { [hiddenComp] = true }) == nil, "only hidden meshes: no costume")
local ws = C.new({ helpers = helpers })
ws:observe(wearing(hiddenComp, comp("Jacket", jacket)), 0, { [hiddenComp] = true })
check(ws:tick(C.SETTLE_MS) and ws.current.key == wuPlain.key, "observe passes the hidden meshes on")

-- nothing that counts: no costume
check(t:costume_of(wearing(comp("Face", face), comp("Hair", hair))) == nil and t:costume_of({}) == nil, "no costume meshes, no costume")

-- profile: CostumeIgnore replaces the list, CostumeMeshes names the meshes that count
local keepHair = C.new({ helpers = helpers, ignore = { "Face" } })
check(keepHair:costume_of(wearing(comp("Body", suit), comp("HairMesh", hair), comp("Face", face))).meshes == "CH_P_EVE_08, SK_Ponytail",
    "CostumeIgnore: hair counts when only face is ignored")
local only = C.new({ helpers = helpers, only = { "eve_08" } })
check(only:costume_of(wearing(comp("Body", suit), comp("Shoes", shoes))).meshes == "CH_P_EVE_08", "CostumeMeshes: only the named ones")

-- reported once it stayed the same for SETTLE_MS
local s = C.new({ helpers = helpers })
check(s:line(function(x) return x end) == "", "nothing known yet: no line")
s:observe(wearing(comp("Body", suit), comp("Shoes", shoes)), 1000)
check(not s:tick(1000 + C.SETTLE_MS - 1) and s.current == nil, "not before it settled")
s:observe(wearing(comp("Body", suit2), comp("Shoes", shoes)), 1500) -- swapped again while settling
check(not s:tick(1000 + C.SETTLE_MS) and s.current == nil, "a change while settling starts over")
check(s:tick(1500 + C.SETTLE_MS) and s.current.key == o.key, "reported once settled")
check(not s:tick(9999), "reported once")
check(#s.watch == 2, "the costume meshes are watched for swaps: " .. #s.watch)
s:observe(wearing(comp("Face", face)), 10000) -- meshes unloaded for a moment
check(not s:tick(20000) and s.current.key == o.key, "no costume meshes for a moment: the last one stays")
s:observe(wearing(comp("Body", suit2), comp("Shoes", shoes)), 20000)
check(s.pending == nil, "the same costume again: nothing pending")
local line = s:line(function(x) return (x:gsub("[\t\n]", " ")) end)
check(line == "costume\t" .. o.path .. "\t" .. o.key .. "\tCH P EVE 12 + Shoes 08\tCH_P_EVE_12, SK_Shoes_08", "bridge line: " .. line)

-- long labels are cut
local many = {}
for i = 1, 12 do many[#many + 1] = comp("Part" .. i, mesh(string.format("/Game/Parts/SK_Armour_Piece_%02d.SK_Armour_Piece_%02d", i, i), { "M" })) end
local long = t:costume_of(many)
check(#long.label <= 80 and long.label:sub(-3) == "...", "long label cut: " .. long.label)

if failures > 0 then
    print(failures .. " failure(s)")
    os.exit(1)
end
print("costumes_test OK")
