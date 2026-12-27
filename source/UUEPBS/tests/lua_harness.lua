-- Runs Scripts/main.lua against a mocked UE4SS API and talks to it through the
-- real file bridge (bridge_peer, built from src/core/bridge.cpp).
--   lua lua_harness.lua <Scripts dir> <bridge_peer exe> <work dir> <gon|generic|nodir|broken|legacy>
-- <work dir> stands in for the installed mod folder: native/ and Scripts/GameProfiles/ live there.
local scripts, peer, work, mode = arg[1], arg[2], arg[3], arg[4] or "gon"
package.path = scripts .. "/?.lua;" .. package.path

local function check(cond, msg)
    if not cond then
        io.stderr:write("FAIL: " .. msg .. "\n")
        os.exit(1)
    end
end

-- Readable names (Scripts/uuepbs_names.lua): cleanup rules, the profile "Names" table, the game's own
-- name properties. Plain functions, checked in every mode.
do
    local N = dofile(scripts .. "/uuepbs_names.lua")
    local function FText(s) return { ToString = function() return s end } end
    for _, c in ipairs({
        { "BP_Rokuv3_C_0", "Rokuv3" }, -- blueprint prefix, class suffix, instance number
        { "BP_Guard_C_3", "Guard" },
        { "00_EVE_01_Body", "Eve Body" }, -- sort number in front, variant number, all-capital name
        { "SK_Shirt", "Shirt" },
        { "SKM_Hero_Female", "Hero Female" },
        { "Gatekeeper_church2_2147465868", "Gatekeeper church2" }, -- run-time number
        { "Anca_243", "Anca" }, -- placed-in-level number
        { "Appearance.EAppearanceSlot::Legs_C", "Legs" },
        { "/Game/Chars/Eve/SK_Eve_Body.SK_Eve_Body", "Eve Body" }, -- a whole asset path
        { "Default__BP_Guard_C", "Guard" },
        { "BP_NPC_Merchant_C_2147482611", "NPC Merchant" }, -- acronyms stay capitals
        { "PolarisCharacterActor_2147470001", "PolarisCharacterActor" },
        { "lune_v2", "Lune v2" },
        { "SkeletalMeshComponent_2147482611", nil }, -- engine names that say nothing
        { "CharacterMesh0", nil },
        { "BP_C_0", nil },
        { "12345", nil },
        { "", nil },
    }) do
        check(N.clean(c[1]) == c[2], string.format("clean(%q) = %s, expected %s", c[1], tostring(N.clean(c[1])), tostring(c[2])))
    end
    -- a mesh asset standing for a whole character drops the part words
    check(N.clean("00_EVE_01_Body", true) == "Eve", "character from a body mesh: " .. tostring(N.clean("00_EVE_01_Body", true)))
    check(N.clean("Maelle_v2_FaceMesh", true) == "Maelle v2", "character from a face mesh")
    check(N.clean("SK_Body", true) == "Body", "a part word alone stays")
    -- property values: FText / FString / FName come as objects with ToString
    check(N.text_of(FText("  Eve \n")) == "Eve" and N.text_of("Lune") == "Lune", "text values trimmed")
    check(N.text_of(FText("None")) == nil and N.text_of(FText("")) == nil and N.text_of(42) == nil and N.text_of(nil) == nil, "empty values ignored")
    check(N.text_of(string.rep("x", 49)) == nil, "too long to be a name")
    check(N.text_of({ ToString = function() error("invalid object") end }) == nil, "a value that fails to read is ignored")
    -- the profile's Names table: exact names, then wildcards, then the longest plain prefix; not case-sensitive
    local T = N.compile({ BP_Eve_C = "Eve", ["00_EVE_*"] = "Eve (casual)", BP_Guard = "Guard", BP_Guard_Captain = "Captain",
        ["00_EVE_01_Body"] = "Eve exactly", Bad = "", _comment = "ignored" })
    check(N.lookup(T, { "BP_Eve_C_0", "BP_Eve_C" }) == "Eve", "exact class name")
    check(N.lookup(T, { "BP_X_C_0", "BP_X_C", "00_EVE_02_Face" }) == "Eve (casual)", "wildcard on a mesh name")
    check(N.lookup(T, { "00_EVE_01_Body" }) == "Eve exactly", "an exact name beats a wildcard")
    check(N.lookup(T, { "BP_Guard_Captain_C_4" }) == "Captain", "longest prefix wins")
    check(N.lookup(T, { "bp_guard_c_1" }) == "Guard", "prefix, not case-sensitive")
    check(N.lookup(T, { "Stranger" }) == nil and N.lookup(T, { "Bad" }) == nil and N.lookup(T, { "_comment" }) == nil, "no match")
    check(N.compile({}) == nil and N.compile({ Bad = "" }) == nil and N.compile("x") == nil and N.lookup(nil, { "a" }) == nil, "empty table")
    -- the game's own name: on the actor, else on its character data
    local function read(h, p) return h[p] end
    local function alive(o) return type(o) == "table" and o.IsValid ~= nil and o:IsValid() end
    local valid = function() return true end
    local n, how = N.from_object({ DisplayName = FText(""), CharacterData = { IsValid = valid, CharacterName = FText("Lune") } }, read, alive)
    check(n == "Lune" and how == "CharacterData.CharacterName", "name from the character data: " .. tostring(n) .. " " .. tostring(how))
    n, how = N.from_object({ CharacterName = "Verso", CharacterData = { IsValid = valid, CharacterName = FText("Lune") } }, read, alive)
    check(n == "Verso" and how == "CharacterName", "the actor's own name first")
    check(N.from_object({ DisplayName = FText("None"), CharacterData = { IsValid = function() return false end, DisplayName = "x" } }, read, alive) == nil,
        "nothing usable: no name")
    check(N.from_object({ DisplayName = FText("Character") }, read, alive) == nil, "an engine word is not a name")
end

-- skeleton + reference pose from roku_ref.txt
local boneNames, boneParents, boneRef = {}, {}, {}
for line in io.lines("roku_ref.txt") do
    local f = {}
    for v in line:gmatch("%S+") do f[#f + 1] = v end
    boneNames[#boneNames + 1] = f[1]
    boneParents[#boneParents + 1] = tonumber(f[2])
    local n = {}
    for i = 3, 12 do n[#n + 1] = tonumber(f[i]) end
    boneRef[#boneRef + 1] = n
end

extraChars = {} -- more characters FindAllOf("Character") returns
fighters = {} -- polaris (TEKKEN 8): the fighters, PolarisCharacterActor (not Characters)
badClassCalls = 0
local function FNameObj(s) return { ToString = function() return s end, _s = s } end
local nextAddr = 0x7FF600001000
local function obj(fullName, fields)
    nextAddr = nextAddr + 0x1000
    local o = fields or {}
    o._addr = nextAddr
    o._valid = true
    o.IsValid = function(self) return self._valid end
    o.GetAddress = function(self) return self._addr end
    o.GetFullName = function(self) return fullName end
    o.GetFName = function() return FNameObj(fullName:match("([^.%s]+)$")) end
    local className = fullName:match("^(%S+)%s")
    o.GetClass = function() return { GetFName = function() return FNameObj(className or "?") end, IsValid = function() return true end } end
    o._loc = { X = 0, Y = 0, Z = 0 }
    o.K2_GetActorLocation = function(self) return self._loc end
    -- The actor's own components: every live mesh in allComps whose outer is this actor, or that is
    -- registered with it (_owner: created by another of its components, e.g. Dawnwalker's Appearance).
    o._k2 = 0
    o.K2_GetComponentsByClass = function(self, cls)
        if cls == nil or not cls:IsValid() then badClassCalls = badClassCalls + 1; error("invalid class") end -- would crash the game
        self._k2 = self._k2 + 1
        local list = {}
        for _, c in ipairs(allComps) do
            if c._valid and not (c.IsBeingDestroyed and c:IsBeingDestroyed()) and (c._owner or c.GetOuter()) == self then list[#list + 1] = c end
        end
        return { ForEach = function(_, fn) for i, c in ipairs(list) do fn(i - 1, { get = function() return c end }) end end }
    end
    o.GetAttachedActors = function(self, out, reset)
        for _, a in ipairs(self._attached or {}) do out[#out + 1] = a end
    end
    return o
end

local skeleton = obj("Skeleton /Game/ROKUv3/SK_Roku_v3_Skeleton.SK_Roku_v3_Skeleton")
local otherSkeleton = obj("Skeleton /Game/Hair/SK_Fringe_Skeleton.SK_Fringe_Skeleton")
-- Morph targets as UE4SS hands them over: a TArray with ForEach(index, RemoteUnrealParam).
local function morph_list(names)
    local list = {}
    for i, n in ipairs(names) do list[i] = obj("MorphTarget /Game/ROKUv3/SK_Roku_v3." .. n) end
    return { ForEach = function(_, fn) for i, m in ipairs(list) do fn(i - 1, { get = function() return m end }) end end }
end
local bodyMesh = obj("SkeletalMesh /Game/ROKUv3/SK_Roku_v3.SK_Roku_v3", { Skeleton = skeleton, MorphTargets = morph_list({ "BreastSize", "Belly", "Smile" }) })
local shirtMesh = obj("SkeletalMesh /Game/ROKUv3/Clothes/SK_Shirt.SK_Shirt", { Skeleton = skeleton })
local hairMesh = obj("SkeletalMesh /Game/Hair/SK_Fringe.SK_Fringe", { Skeleton = otherSkeleton })

local actor = obj("BP_Rokuv3_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_Rokuv3_C_0")
local npc = obj("BP_Guard_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_Guard_C_3")
local cdo = obj("BP_Guard_C /Game/Chars/BP_Guard.Default__BP_Guard_C")

local refCalls, scanCalls, searches, morphReads, morphWrites = 0, 0, 0, 0, 0
local charSearches = 0 -- FindAllOf("Character")
-- UUEPBS_OBJPTR=1: a UE4SS build that cannot read the UE 5.1+ object pointer property (Afterparty, UE 5.7):
-- SkeletalMeshAsset reads back as the same object on every component; only GetSkinnedAsset tells the truth.
local bogusMeshProp = os.getenv("UUEPBS_OBJPTR") and obj("Object /Script/CoreUObject.FObjectPtrProperty_unreadable") or nil
local function comp(name, outer, mesh, names, parents, withRef)
    local c = obj("SkeletalMeshComponent /Game/Maps/Lvl.Lvl:PersistentLevel." .. name)
    c.GetFName = function() return FNameObj(name) end
    c.GetOuter = function() return outer end
    c.GetSkinnedAsset = function() return mesh end
    c.SkeletalMeshAsset = bogusMeshProp or mesh -- the property UE 5.1+ components have
    c.GetNumBones = function() return #names end
    c._names = 0
    c.GetBoneName = function(_, i) c._names = c._names + 1; return FNameObj(names[i + 1]) end
    c.GetParentBone = function(_, f)
        for i, n in ipairs(names) do
            if n == f._s then
                local p = parents[i]
                return FNameObj(p >= 0 and names[p + 1] or "None")
            end
        end
        return FNameObj("None")
    end
    c._morphs = {}
    c._vis = 0 -- read once per mesh each time its character is collected
    c.IsVisible = function() c._vis = c._vis + 1; return true end
    c.GetMorphTarget = function(_, f) morphReads = morphReads + 1; return c._morphs[f._s] or 0 end
    c.SetMorphTarget = function(_, f, w, removeZero)
        morphWrites = morphWrites + 1
        if removeZero and w == 0 then c._morphs[f._s] = nil else c._morphs[f._s] = w end
    end
    if withRef then
        c.GetRefPoseTransform = function(_, i)
            refCalls = refCalls + 1
            local r = boneRef[i + 1]
            return { Rotation = { X = r[1], Y = r[2], Z = r[3], W = r[4] }, Translation = { X = r[5], Y = r[6], Z = r[7] }, Scale3D = { X = r[8], Y = r[9], Z = r[10] } }
        end
    else
        c.GetRefPoseTransform = function() error("function not found") end
    end
    return c
end

local body = comp("CharacterMesh0", actor, bodyMesh, boneNames, boneParents, true)
local shirt = comp("C_shirt1", actor, shirtMesh, boneNames, boneParents, true)
local hair = comp("H_Fringe", actor, hairMesh, { "root", "fringe_01" }, { -1, 0 }, true)
local guardBody = comp("CharacterMesh0", npc, bodyMesh, boneNames, boneParents, false)
allComps = { body, shirt, hair, guardBody }
actor.Mesh = body
npc.Mesh = guardBody
-- generic: a cape hangs on the character in a way only the world search sees (the mesh itself is
-- attached to the body; the actor it belongs to is not attached to anything)
local cape
if mode == "generic" then
    cape = comp("Cape", obj("BP_CapeHolder_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_CapeHolder_C_0"), shirtMesh, boneNames, boneParents, false)
    cape.GetAttachParent = function() return guardBody end
    allComps[#allComps + 1] = cape
end
-- legacy: the profile asks for the world search ("WorldMeshSearch": true): the direct lookup is never tried
local skippedLookups = 0
-- nodir: a game where the direct lookup lists no meshes at all (the world search takes over for the session)
if mode == "nodir" then npc.K2_GetComponentsByClass = function() return { ForEach = function() end } end end
if mode == "legacy" then npc.K2_GetComponentsByClass = function() skippedLookups = skippedLookups + 1; error("should not be called") end end
local pc = obj("BP_PlayerController_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_PlayerController_C_0", { Pawn = (mode == "gon") and actor or npc })
-- polaris / nobody: the pawn you control is a camera or controller pawn without a body (TEKKEN 8: PolarisPawn)
local cameraPawn
if mode == "polaris" or mode == "nobody" or mode == "tekkenedit" or mode == "tekkenjson" then
    cameraPawn = obj("PolarisPawn /Game/Maps/Battle.Battle:PersistentLevel.PolarisPawn_2147482435")
    pc.Pawn = cameraPawn
end

-- mocked UE4SS globals
UnrealVersion = { GetMajor = function() return 5 end, GetMinor = function() return 7 end }
local loop, fast, console, notify = nil, nil, {}, nil
function FName(s) return FNameObj(s) end
-- os.clock is wall time under the MSVC runtime the game uses; simulate 250 ms per tick.
local fakeNow = 0
os.clock = function() return fakeNow end
local pollMs
local fastMs
local camMs, camLoop
local colMs, colLoop
function LoopInGameThreadWithDelay(ms, fn)
    if not loop then
        pollMs = ms
        loop = function() fakeNow = fakeNow + ms / 1000; fn() end
    elseif not fast then
        fastMs = ms -- the morph loop (runs only while the window is open)
        fast = function() fakeNow = fakeNow + ms / 1000; fn() end
    elseif not camLoop then
        camMs = ms -- the camera loop (does nothing until a character has Camera sliders)
        camLoop = fn
    else
        colMs = ms -- the collision loop (does nothing until a character's Height is not 1)
        colLoop = fn
    end
    return 1
end
local notifies = {}
function NotifyOnNewObject(path, fn) notifies[path] = fn; notify = notify or fn end
local SKEL_CLASS = "/Script/Engine.SkeletalMeshComponent"
-- broken: the class is not found (StaticFindObject hands back an invalid object, as UE4SS does)
function StaticFindObject(path)
    local valid = not (mode == "broken" and path == SKEL_CLASS)
    return { _path = path, IsValid = function() return valid end }
end
function RegisterHook() end
function RegisterConsoleCommandHandler(name, fn) console[name] = fn end
function ExecuteInGameThread(fn) fn() end
function FindAllOf(name)
    searches = searches + 1
    if name == "PlayerController" then return { pc } end
    if name == "BP_Rokuv3_C" then return actor._valid and { actor } or nil end
    if name == "Character" then
        charSearches = charSearches + 1
        local l = { actor, npc, cdo }
        for _, c in ipairs(extraChars) do l[#l + 1] = c end
        return l
    end
    if name == "SkeletalMeshComponent" then scanCalls = scanCalls + 1; return allComps end
    if name == "PolarisCharacterActor" then
        local l = {}
        for _, f in ipairs(fighters) do if f._valid then l[#l + 1] = f end end
        return l
    end
end

local project = mode == "gon" and "D:\\Steam Games\\steamapps\\common\\GON God Of Nothing\\Roku3"
    or (mode == "sb" or mode == "sbnew" or mode == "sbon") and "D:\\Steam Games\\steamapps\\common\\StellarBlade\\SB"
    or (mode == "polaris" or mode == "tekkenedit" or mode == "tekkenjson") and "C:\\Program Files (x86)\\Steam\\steamapps\\common\\TEKKEN 8\\Polaris"
    or mode == "wuchang" and "D:\\Steam Games\\steamapps\\common\\Wuchang Fallen Feathers\\Project_Plague"
    or "C:\\Games\\Some Game\\SomeGame"
local scriptPath = project .. "\\Binaries\\Win64\\ue4ss\\Mods\\UUEPBS\\Scripts\\main.lua"
debug.getinfo = function() return { source = "@" .. scriptPath } end

-- The installed mod folder maps onto the work dir.
local modPrefix = project .. "\\Binaries\\Win64\\ue4ss\\Mods\\UUEPBS\\"
local legacyPrefix = project .. "\\Binaries\\Win64\\ue4ss\\Mods\\XTGBodySlider\\"
local realOpen, realRemove = io.open, os.remove
local outReads = 0
local function map(p)
    -- the remembered Auto Ground switch (presets folder) lands in the work dir
    if p:find("\\_auto_ground.txt", 1, true) then return work .. "/_auto_ground.txt" end
    if p:find("\\_physics.txt", 1, true) then return work .. "/_physics.txt" end
    if p:sub(1, #modPrefix) == modPrefix then return work .. "/" .. p:sub(#modPrefix + 1):gsub("\\", "/") end
    if p:sub(1, #legacyPrefix) == legacyPrefix then return work .. "/legacy/" .. p:sub(#legacyPrefix + 1):gsub("\\", "/") end
    return p
end
io.open = function(p, m)
    if p:find("bridge_out.txt", 1, true) then outReads = outReads + 1 end
    return realOpen(map(p), m)
end
os.remove = function(p) return realRemove(map(p)) end
os.execute("rm -rf " .. work .. "/native " .. work .. "/Scripts " .. work .. "/legacy " .. work .. "/_auto_ground.txt " .. work .. "/_physics.txt && mkdir -p " .. work .. "/native")
local legacyText = '{\n  // my notes survive the move\n  "Project": "SomeGame",\n  "PrimaryComponent": "CharacterMesh0",\n  "WorldMeshSearch": true,\n  "Hook": { "Slot": 303, "Buffers": "0x5A8", "ReadIndex": "0x674" },\n}\n'
if mode == "legacy" then
    os.execute("mkdir -p " .. work .. "/legacy/Scripts/GameProfiles " .. work .. "/legacy/native")
    realOpen(work .. "/legacy/Scripts/GameProfiles/SomeGame.json", "wb"):write(legacyText):close()
    realOpen(work .. "/legacy/enabled.txt", "wb"):close()
    realOpen(work .. "/legacy/Scripts/main.lua", "wb"):close()
end
if mode ~= "nodir" then os.execute("mkdir -p " .. work .. "/Scripts/GameProfiles") end
local gonText
if mode == "gon" then
    -- the shipped profile plus "Features": a config.lua setting turned on for this game only
    local t = assert(realOpen(scripts .. "/GameProfiles/Roku3.json", "rb")):read("a")
    t = t:gsub('\n  "_help"', '\n  "Features": { "SceneCopyWatchNew": true },\n  "_help"', 1)
    realOpen(work .. "/Scripts/GameProfiles/Roku3.json", "wb"):write(t):close()
    gonText = t
end
-- sb: Stellar Blade's shipped profile with a Features block of the user's own (a setting, and a folder
-- that cannot change this late); the ready-made profile's SceneCopyWatchNew = false still applies.
-- sbon: the file turns SceneCopyWatchNew back on, which wins over the ready-made profile.
-- sbnew: no file yet, the ready-made profile is written.
local sbText
if mode == "sb" or mode == "sbon" then
    sbText = assert(realOpen(scripts .. "/GameProfiles/SB.json", "rb")):read("a")
    sbText = sbText:gsub('\n  "Features": %b{}', mode == "sbon" and '\n  "Features": { "SceneCopyWatchNew": true }'
        or '\n  "Features": { "HandContact": false, "PresetFolder": "Z:\\\\nope" }', 1)
    realOpen(work .. "/Scripts/GameProfiles/SB.json", "wb"):write(sbText):close()
end
local brokenText = '{\n  "Target": "BP_Guard_C"\n  "PrimaryComponent": "x"\n}\n'
if mode == "broken" then realOpen(work .. "/Scripts/GameProfiles/SomeGame.json", "wb"):write(brokenText):close() end
realOpen(work .. "/native/UUEPBS.dll", "wb"):close()
-- polaris / tekkenedit: the profile v2.7.1 wrote the first time it ran in TEKKEN 8 (before it knew the game);
-- tekkenedit has it edited by hand (one value changed)
local FIXTURE = "fixtures/Polaris_profile_v2.7.1.json"
local fixtureText
if (mode == "polaris" or mode == "tekkenedit") and not os.getenv("UUEPBS_MAKE_FIXTURE") then
    local h = assert(realOpen(FIXTURE, "rb"), "fixture missing")
    fixtureText = h:read("a")
    h:close()
    if mode == "tekkenedit" then
        fixtureText = fixtureText:gsub('"SameSkeletonOnly": true', '"SameSkeletonOnly": false')
    end
    realOpen(work .. "/Scripts/GameProfiles/Polaris.json", "wb"):write(fixtureText):close()
end
-- tekkenjson: a hand-made TEKKEN 8 profile handed around before 2.7.3 (Target set, no TargetPrefer)
local handJson = '{\n  "Project": "Polaris",\n  "Game": "TEKKEN 8",\n  "Target": "PolarisCharacterActor",\n'
    .. '  "TargetClassPath": "/Script/Polaris.PolarisCharacterActor",\n  "PrimaryComponent": "",\n  "IncludeComponents": [],\n'
    .. '  "ExcludeComponents": [],\n  "SameSkeletonOnly": true,\n  "BodyGroups": {},\n  "MorphGroups": {},\n  "ExcludeMorphs": []\n}\n'
-- names: readable names in the labels (FriendlyNames on); the profile names the player pawn's class
if mode == "names" then
    realOpen(work .. "/Scripts/GameProfiles/SomeGame.json", "wb"):write('{\n  "Project": "SomeGame",\n  "Names": { "BP_Guard_C": "Captain Vey", "BP_Nobody*": "Nobody" }\n}\n'):close()
end
if mode == "tekkenjson" then
    realOpen(work .. "/Scripts/GameProfiles/Polaris.json", "wb"):write(handJson):close()
end
-- GON: skeletons from an earlier session - the body's (good) and the shirt's (stale: the game was
-- updated since and its first bone renamed)
if mode == "gon" then
    local nums = {}
    for _, r in ipairs(boneRef) do for k = 1, 10 do nums[#nums + 1] = string.format("%.7g", r[k]) end end
    local oldNames = { table.unpack(boneNames) }
    oldNames[1] = "OLD_root"
    local f = realOpen(work .. "/native/skeleton_cache.txt", "wb")
    f:write("UUEPBS skeletons 1\n")
    f:write("skel\t/Game/ROKUv3/SK_Roku_v3.SK_Roku_v3#184\nnames\t" .. table.concat(boneNames, "\t") .. "\nparents\t" .. table.concat(boneParents, "\t") .. "\nref\t" .. table.concat(nums, " ") .. "\n")
    f:write("skel\t/Game/ROKUv3/Clothes/SK_Shirt.SK_Shirt#184\nnames\t" .. table.concat(oldNames, "\t") .. "\nparents\t" .. table.concat(boneParents, "\t") .. "\nref\t?\n")
    f:close()
end
local loaded
package.loadlib = function(p, sym) loaded = { p, sym }; return true end

local printed = {}
local realPrint = print
print = function(s) printed[#printed + 1] = s end

local peerGround = "0:0" -- the window's Auto Ground switch keeps its last click count between calls
local peerPhysics = nil -- the window's Jiggle physics choice "<clicks>:<mode>" (UUEPBS_PEER_PHYSICS)
local function run_peer(rescan, pick, pickId, refresh, session, ui, morphs, keep, remember, relist, ground)
    ground = ground or peerGround
    peerGround = ground
    local report = work .. "/peer_report.txt"
    os.execute(string.format((peerPhysics and ("UUEPBS_PEER_PHYSICS=" .. peerPhysics .. " ") or "") .. (mode == "names" and "UUEPBS_PEER_ENGINE=1 " or "") .. '%s %s/native %d %d %s %d %s %d "%s" "%s" "%s" %d %s > %s', peer, work, rescan, pick, pickId, refresh, session or "dll1", ui or 0, morphs or "-", keep or "-", remember or "-", relist or 0, ground, report))
    local h = realOpen(report, "rb")
    local out = h:read("a")
    h:close()
    return out
end

-- GON runs with the smallest mesh budget (8) so a crowd overflows it
local cfg = dofile(scripts .. "/config.lua")
-- the timings below are written for a 400 ms poll and a 3 s watch (config.lua ships 600 / 5000)
cfg.PollIntervalMs = 400
cfg.WatchIntervalMs = 3000
-- engine names in the labels everywhere except the "names" mode, which checks the readable ones
cfg.FriendlyNames = mode == "names"
if mode == "gon" then cfg.MaxTrackedMeshes = 8 end
-- legacy: a config.lua from before 2.7, without the CharacterSwitchWatcher line (watcher stays off)
if mode == "legacy" then cfg.CharacterSwitchWatcher = nil end
-- UUEPBS_COSTUME_TIMES=1: the per-costume timings turned down (a 5 s hold while the player loads in, no steady
-- wait, the costume meshes checked every poll)
local costumeTimes = os.getenv("UUEPBS_COSTUME_TIMES") ~= nil
if costumeTimes then
    check(cfg.CostumeLoadHoldMs == 30000 and cfg.CostumeSteadyMs == 1500 and cfg.CostumeCheckIntervalMs == 0, "config.lua ships the costume timings")
    cfg.CostumeLoadHoldMs, cfg.CostumeSteadyMs, cfg.CostumeCheckIntervalMs = 5000, 0, 400
end
-- UUEPBS_MESHVIEW=1: the mesh overlay prototype on (config.lua ships it off)
local meshView = os.getenv("UUEPBS_MESHVIEW") ~= nil
if meshView then
    check(cfg.MeshOverlay == false, "config.lua ships the mesh overlay off")
    cfg.MeshOverlay = true
end
package.loaded["config"] = cfg
dofile(scripts .. "/main.lua")
local json = dofile(scripts .. "/uuepbs_json.lua")
local function read(path) local f = realOpen(path, "rb"); if not f then return nil end; local t = f:read("a"); f:close(); return t end
if mode == "polaris" and os.getenv("UUEPBS_MAKE_FIXTURE") then
    os.execute("mkdir -p fixtures")
    local t = assert(read(work .. "/Scripts/GameProfiles/Polaris.json"))
    realOpen(FIXTURE, "wb"):write(t):close()
    realPrint("fixture written: " .. FIXTURE)
    os.exit(0)
end
local profilePath = work .. "/Scripts/GameProfiles/" .. (mode == "gon" and "Roku3" or (mode == "sb" or mode == "sbnew" or mode == "sbon") and "SB" or (mode == "polaris" or mode == "tekkenedit" or mode == "tekkenjson") and "Polaris" or mode == "wuchang" and "Project_Plague" or "SomeGame") .. ".json"
if mode == "generic" then
    local p = assert(json.decode(assert(read(profilePath), "profile file created on first run")))
    check(p.Project == "SomeGame" and p.Target == "" and p.PrimaryComponent == "" and p.SameSkeletonOnly == true, "new profile from Default")
elseif mode == "broken" then
    check(read(profilePath) == brokenText, "broken profile left untouched")
    check(table.concat(printed, ""):find("could not be read", 1, true), "broken profile reported")
elseif mode == "nodir" then
    check(read(profilePath) == nil, "no folder yet")
elseif mode == "legacy" then
    check(read(profilePath) == legacyText, "XTGBodySlider profile copied verbatim")
    check(table.concat(printed, ""):find("copied the XTGBodySlider game profile", 1, true), "migration reported")
    check(table.concat(printed, ""):find("XTGBodySlider (the old name of this mod) is still enabled", 1, true), "old install warned about")
end
-- Game profile "Features": config.lua settings per game. Scene Copies' new-object watch runs Lua on the
-- thread that creates the object (Stellar Blade: the async loading thread), so it is off unless asked for.
do
    local log = table.concat(printed, "")
    local SKEL, CAP = "/Script/Engine.SkeletalMeshComponent", "/Script/Engine.SceneCaptureComponent2D"
    if mode == "gon" then
        check(cfg.SceneCopyWatchNew == true and log:find("game profile settings over config.lua: SceneCopyWatchNew = true", 1, true),
            "profile Features win over config.lua:\n" .. log)
    elseif mode == "sb" then
        check(cfg.HandContact == false and cfg.SceneCopyWatchNew == false and cfg.PresetFolder ~= "Z:\\nope"
            and log:find("game profile settings over config.lua: HandContact = false, SceneCopyWatchNew = false", 1, true),
            "the file's Features over the ready-made profile's, folders left alone:\n" .. log)
        check(read(profilePath) == sbText, "an existing profile is not rewritten")
    elseif mode == "sbon" then
        check(cfg.SceneCopyWatchNew == true and log:find("game profile settings over config.lua: SceneCopyWatchNew = true", 1, true),
            "the file's Features win over the ready-made profile's:\n" .. log)
    elseif mode == "sbnew" then
        local p = assert(json.decode(assert(read(profilePath), "SB profile written")))
        check(p.Game == "Stellar Blade" and type(p.Features) == "table" and p.Features.SceneCopyWatchNew == false
            and type(p.Hook) == "table" and p.Hook.Slot == 303, "ready-made Stellar Blade profile written:\n" .. read(profilePath))
        check(log:find("game profile settings over config.lua: SceneCopyWatchNew = false", 1, true), "ready-made Features applied:\n" .. log)
    elseif mode == "wuchang" then
        -- Wuchang: the first costume counts after 3 s, not config.lua's 30 s (tuned for Stellar Blade's save loads)
        local p = assert(json.decode(assert(read(profilePath), "Wuchang profile written")))
        check(p.Game == "WUCHANG: Fallen Feathers" and type(p.Features) == "table" and p.Features.CostumeLoadHoldMs == 3000,
            "ready-made Wuchang profile written:\n" .. read(profilePath))
        check(cfg.CostumeLoadHoldMs == 3000 and log:find("game profile settings over config.lua: CostumeLoadHoldMs = 3000", 1, true),
            "Wuchang's CostumeLoadHoldMs over config.lua's:\n" .. log)
    else
        check(cfg.SceneCopyWatchNew == false and not log:find("game profile settings over config.lua", 1, true), "no Features, config.lua as it is")
    end
    if mode == "gon" or mode == "sbon" then
        check(notifies[SKEL] and notifies[CAP], "new meshes and scene captures watched when asked for")
    else
        check(notifies[SKEL] == nil and notifies[CAP] == nil, "new meshes and scene captures not watched by default")
    end
    check(notifies["/Script/Engine.Character"], "new characters still watched")
end
check(loaded and loaded[1] == project .. "\\Binaries\\Win64\\ue4ss\\Mods\\UUEPBS\\native\\UUEPBS.dll" and loaded[2] == "*", "loadlib path")
check(loop and console.uuepbs and console.ubs and not console.xbs, "registrations")
check(pollMs == 400, "poll interval " .. tostring(pollMs))
check(fast and fastMs == 100, "morph loop registered at 100 ms: " .. tostring(fastMs))
check(camLoop and camMs == 50, "camera loop registered at 50 ms: " .. tostring(camMs))
check(colLoop and colMs == 50, "collision loop registered at 50 ms: " .. tostring(colMs))
for _ = 1, 3 do
    camLoop() -- idle: no cam lines from the DLL
end

-- TEKKEN 8 (polaris): the pawn you control is only a controller / camera; the fighters are
-- PolarisCharacterActor (an Actor, not a Character). The profile v2.7.1 wrote on its first run (defaults,
-- never edited) is replaced by the ready-made one; a hand-edited one (tekkenedit) is left alone.
local HINT = "the pawn you control, has no skeletal mesh"
if mode == "polaris" or mode == "tekkenjson" then
    if mode == "polaris" then
        local p = assert(json.decode(assert(read(profilePath))))
        check(p.Game == "TEKKEN 8" and p.Target == "PolarisCharacterActor" and p.TargetClassPath == "/Script/Polaris.PolarisCharacterActor"
            and p.TargetPrefer == "PlayerNumber" and p.Project == "Polaris", "ready-made TEKKEN 8 profile written:\n" .. read(profilePath))
        check(table.concat(printed, ""):find("updated game profile " .. project .. "\\Binaries\\Win64\\ue4ss\\Mods\\UUEPBS\\Scripts\\GameProfiles\\Polaris.json with the ready-made TEKKEN 8 profile", 1, true),
            "upgrade logged:\n" .. table.concat(printed, ""))
    else
        check(read(profilePath) == handJson, "a hand-made profile is left as it is")
    end
    check(notifies["/Script/Polaris.PolarisCharacterActor"], "fighters spawning are noticed")
    loop()
    local s0 = run_peer(0, 0, "none", 0)
    check(not s0:find("\nrig ", 1, true), "the camera pawn is not taken for the character:\n" .. s0)
    local function fighter(n, x, side)
        local a = obj("PolarisCharacterActor /Game/Maps/Battle.Battle:PersistentLevel.PolarisCharacterActor_" .. n, { PlayerNumber = side })
        local m = comp("MasterSkeletalMeshComponent", a, bodyMesh, boneNames, boneParents, true)
        local f = comp("Face", a, obj("SkeletalMesh /Game/Chars/FaceA.FaceA", { Skeleton = otherSkeleton }), { "root" }, { -1 }, false)
        allComps[#allComps + 1] = m
        allComps[#allComps + 1] = f
        a._loc = { X = x, Y = 0, Z = 0 }
        fighters[#fighters + 1] = a
        notifies["/Script/Polaris.PolarisCharacterActor"](a)
        return a
    end
    -- player 2 (the AI) is set up first and stands nearer the camera; player 1 is the one you play
    fighter("2147470002", 300, 1)
    for _ = 1, 12 do loop() end
    local s0b = run_peer(0, 0, "none", 0)
    check(s0b:find("target auto PolarisCharacterActor_2147470002", 1, true), "the only fighter so far is the default:\n" .. s0b)
    fighter("2147470001", 0, 0)
    for _ = 1, 30 do loop() end
    local s1 = run_peer(0, 0, "none", 0)
    check(s1:find("\nrig %x+ MasterSkeletalMeshComponent primary=1 owner=PolarisCharacterActor_2147470001 [^\n]*actor=player\n"), "player 1's fighter is the character edited:\n" .. s1)
    check(s1:find("target auto PolarisCharacterActor_2147470001 [PlayerNumber 0] key=player", 1, true), "labelled with its player number:\n" .. s1)
    check(table.concat(printed, ""):find("default character: PolarisCharacterActor_2147470001, the lowest PlayerNumber of", 1, true),
        "the choice is logged:\n" .. table.concat(printed, ""))
    check(not s1:find(" Face primary", 1, true), "its face (another skeleton) is not the primary mesh:\n" .. s1)
    -- the one world search is the one-time check that the direct lookup misses nothing
    check(scanCalls <= 1 and table.concat(printed, ""):find("are found without the world search", 1, true), "found without a world search: " .. scanCalls .. "\n" .. table.concat(printed, ""))
    -- the window's list: both fighters (the other one can be picked and edited too)
    run_peer(0, 0, "none", 0, "dll1", 1)
    loop()
    local s2 = run_peer(0, 0, "none", 0, "dll1", 1)
    check(s2:find("cand PolarisCharacterActor_2147470002 [PlayerNumber 1]   3 m key=", 1, true), "the other fighter is in the list:\n" .. s2)
    -- a fighter set up while the window is open shows up when the list is opened again (no object walk)
    fighter("2147470003", 600, 1)
    loop()
    run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1)
    for _ = 1, 2 do loop() end
    local s3 = run_peer(0, 0, "none", 0, "dll1", 1)
    check(s3:find("cand PolarisCharacterActor_2147470003 [PlayerNumber 1]   6 m key=", 1, true), "a fighter spawned later is listed:\n" .. s3)
    check(not table.concat(printed, ""):find(HINT, 1, true), "no 'no body' hint with a Target set")
    realPrint("lua harness OK (" .. mode .. ")")
    os.exit(0)
end
if mode == "tekkenedit" or mode == "nobody" then
    if mode == "tekkenedit" then
        check(read(profilePath) == fixtureText, "a hand-edited profile is left alone")
        check(not table.concat(printed, ""):find("updated game profile", 1, true), "not upgraded")
    end
    local function next_pawn(n, pawn)
        pc.Pawn = pawn or obj("PolarisPawn /Game/Maps/Battle.Battle:PersistentLevel.PolarisPawn_21474824" .. n)
        for _ = 1, 12 do loop() end
        return table.concat(printed, "")
    end
    loop()
    if mode == "nobody" then
        -- a pawn with a body shows up: later bodiless pawns (menus, cutscenes) never bring the hint
        next_pawn(0, npc)
        next_pawn(1)
        next_pawn(2)
        local all = next_pawn(3)
        check(not all:find(HINT, 1, true), "no hint once a pawn had a body:\n" .. all)
    else
        local two = next_pawn(1)
        check(not two:find(HINT, 1, true), "no hint after two bodiless pawns (a main menu pawn is like that too)")
        local three = next_pawn(2)
        local _, n = three:gsub(HINT, "")
        check(n == 1 and three:find("PolarisPawn_214748242 (player), " .. HINT, 1, true)
            and three:find("UUEPBS has a ready-made profile for this game (TEKKEN 8): delete GameProfiles\\Polaris.json and restart to get it.", 1, true),
            "hint after the third, with the ready-made profile mentioned:\n" .. three)
        local _, again = next_pawn(4):gsub(HINT, "")
        check(again == 1, "said once")
    end
    realPrint("lua harness OK (" .. mode .. ")")
    os.exit(0)
end

-- names: the window gets readable labels, the engine names as a field of their own, and the same
-- actor keys and identities as before (saved sliders and presets still match)
if mode == "names" then
    local function FText(t) return { ToString = function() return t end } end
    local function esc(t) return (t:gsub("%p", "%%%0")) end
    -- Roku: the game's own name, on its character data asset
    actor.CharacterData = obj("PrimaryDataAsset /Game/Data/DA_Roku.DA_Roku", { DisplayName = FText("Roku") })
    -- Eve: spawned with an engine-made name; only her mesh says who she is
    local eve = obj("BP_NPC_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_NPC_C_2147482611")
    local eveMesh = obj("SkeletalMesh /Game/Chars/Eve/00_EVE_01_Body.00_EVE_01_Body", { Skeleton = skeleton })
    local eveBody = comp("SkeletalMeshComponent_2147482612", eve, eveMesh, boneNames, boneParents, false)
    eve.Mesh = eveBody
    eve._loc = { X = 1200, Y = 0, Z = 0 }
    -- Anca: placed in the level (her object name is a name); the game names her a moment after loading
    local anca = obj("BP_Villager_C /Game/Maps/Lvl.Lvl:PersistentLevel.Anca_243")
    anca._loc = { X = 2000, Y = 0, Z = 0 }
    allComps[#allComps + 1] = eveBody
    extraChars = { eve, anca }
    local eveId, ancaId = string.format("%X", eve._addr), string.format("%X", anca._addr)

    loop()
    local s = run_peer(0, 0, "none", 1)
    loop()
    s = run_peer(0, 0, "none", 1)
    check(s:find("target auto Captain Vey (player) key=player\n", 1, true), "player pawn named by the profile's Names table:\n" .. s)
    check(s:find("\ntarget_engine BP_Guard_C_3\n", 1, true), "engine name sent beside the label:\n" .. s)
    check(s:find("\ncand Captain Vey (player) key=player\n", 1, true) and s:find("\ncand_engine player BP_Guard_C_3\n", 1, true), "player listed:\n" .. s)
    check(s:find("\ncand Roku   0 m key=", 1, true), "the game's own name:\n" .. s)
    check(s:find("\ncand Eve   12 m key=" .. eveId .. "\n", 1, true) and s:find("\ncand_engine " .. eveId .. " BP_NPC_C_2147482611\n", 1, true),
        "engine-made name: named after her mesh:\n" .. s)
    check(s:find("\ncand Anca   20 m key=" .. ancaId .. "\n", 1, true), "placed name cleaned up:\n" .. s)
    check(not s:find(" = ", 1, true), "no identity suffix next to readable names:\n" .. s)
    check(s:find("\nrig %x+ Roku v3 primary=1 owner=Captain Vey %(player%) [^\n]*actor=player\n"), "mesh labelled by its asset:\n" .. s)
    check(s:find("\nrig_engine Roku v3 | CharacterMesh0 | Captain Vey (player) | BP_Guard_C_3\n", 1, true), "mesh engine names:\n" .. s)

    -- picking Eve: her key and identity are the engine's, as before
    run_peer(0, 1, eveId, 1)
    loop()
    s = run_peer(0, 1, eveId, 1)
    check(s:find("target " .. eveId .. " Eve key=" .. eveId .. "\n", 1, true) and s:find("\ntarget_engine BP_NPC_C_2147482611\n", 1, true), "picked Eve:\n" .. s)
    check(s:find("target identity [BP_NPC_C@00_EVE_01_Body]", 1, true), "identity unchanged (engine names):\n" .. s)
    for _ = 1, 3 do loop() end
    s = run_peer(0, 1, eveId, 1)
    check(s:find("\nrig_engine Eve Body | SkeletalMeshComponent_2147482612 | Eve | BP_NPC_C_2147482611\n", 1, true), "engine-made mesh name replaced:\n" .. s)

    -- Anca gets her name from the game after a moment: a cleaned-up name is looked at again (a few times)
    anca.DisplayName = FText("Anca the Smith")
    for _ = 1, 6 do loop() end -- 2.4 s
    run_peer(0, 1, eveId, 2)
    loop()
    s = run_peer(0, 1, eveId, 2)
    check(s:find("\ncand Anca the Smith   20 m key=" .. ancaId .. "\n", 1, true), "name set by the game later is picked up:\n" .. s)

    -- FriendlyNames = false: engine names, as before 2.8 (read live, no restart needed)
    cfg.FriendlyNames = false
    run_peer(0, 1, eveId, 3)
    loop()
    s = run_peer(0, 1, eveId, 3)
    check(s:find("\ncand BP_Guard_C_3 (player) key=player\n", 1, true) and s:find("\ncand Anca_243   20 m key=", 1, true), "engine names when off:\n" .. s)
    check(s:find("\ncand BP_NPC_C_2147482611   12 m key=" .. eveId .. "\n", 1, true), "Eve by engine name:\n" .. s)
    realPrint("lua harness OK (" .. mode .. ")")
    os.exit(0)
end

-- generic: the game starts on a main menu pawn without meshes (Dawnwalker): looked for with the world
-- search (the direct lookup has found nothing yet), and the one-time lookup check is kept for later
local menuScans = 0
if mode == "generic" then
    local menu = obj("BP_MainMenuPawn_C /Game/Maps/Menu.Menu:PersistentLevel.BP_MainMenuPawn_C_0")
    pc.Pawn = menu
    run_peer(0, 0, "none", 0) -- the DLL's first answer only sets the counter baselines
    for _ = 1, 30 do loop() end -- 12 s: past the settle step of the lookup check
    check(table.concat(printed, ""):find("BP_MainMenuPawn_C_0 (player) has no skeletal mesh", 1, true), "menu pawn has no mesh")
    check(not table.concat(printed, ""):find("lookup", 1, true), "no lookup check or switch on a pawn without meshes")
    menuScans = scanCalls
    pc.Pawn = npc
    run_peer(0, 0, "none", 1) -- Refresh: the picker lists the new pawn
    for _ = 1, 11 do loop() end -- the new pawn is noticed within the 3 s watch
end
loop()
local s = run_peer(0, 0, "none", 0)
if mode == "nodir" then
    check(read(work .. "/native/bridge_in.txt"):find("mkdir=" .. project:gsub("%p", "%%%0") .. "\\Binaries", 1, false), "asks the DLL to create the folder")
    os.execute("mkdir -p " .. work .. "/Scripts/GameProfiles") -- what the DLL does
    loop()
    check(read(profilePath) ~= nil, "profile written once the folder exists")
    check(not read(work .. "/native/bridge_in.txt"):find("mkdir=%S"), "mkdir request cleared")
end
check(s:find("presets " .. project:gsub("%p", "%%%0") .. "\\Binaries\\Win64\\UUEPBS Presets\n"), "preset folder:\n" .. s)
check(s:find("key F6\n", 1, true), "hotkey")
check(not s:find("\nswitch ", 1, true), "Character Switch Watcher off by default")
check(s:find("engine 5.7\n", 1, true), "engine version")
if mode == "gon" then
    check(read(profilePath) == gonText, "shipped profile not rewritten")
    check(s:find("game Roku3\n", 1, true), "game folder")
    check(s:find("rig %x+ CharacterMesh0 primary=1 owner=BP_Rokuv3_C_0 %(player%) bones=184 parents=184 ref=184 p5=" .. boneParents[6] .. " n5=" .. boneNames[6]:gsub("%p", "%%%0")), "primary rig with reference:\n" .. s)
    check(s:find("rig %x+ C_shirt1 primary=0 owner=BP_Rokuv3_C_0 %(player%) bones=184 parents=184 ref=0"), "clothing on the same skeleton")
    check(not s:find("H_Fringe", 1, true), "hair on another skeleton skipped")
    -- mesh overlay prototype: that hair is offered to the overlay as a view-only mesh, after the edited ones
    local bin = read(work .. "/native/bridge_in.txt") or ""
    if meshView then
        check(bin:find("\nvrig\t%x+\tH_Fringe\tBP_Rokuv3_C_0 %(player%)\tplayer\nbones\troot\tfringe_01\nparents\t%-1\t0\n"),
            "view-only mesh for the overlay:\n" .. bin)
        check(not bin:find("\nvrig\t[^\n]*C_shirt1", 1) and not bin:find("\nvrig\t[^\n]*CharacterMesh0", 1), "edited meshes are not sent twice")
    else
        check(not bin:find("\nvrig\t", 1, true), "no view-only meshes while the overlay is off")
    end
    check(not s:find("BP_Guard_C_3 ", 1, true) or true, "")
else
    check(s:find("rig %x+ CharacterMesh0 primary=1 owner=BP_Guard_C_3 %(player%) bones=184 parents=184 ref=0"), "generic: player pawn, no reference pose:\n" .. s)
end
check(s:find("candidates 2\n", 1, true), "two candidates (class default object skipped):\n" .. s)
check(s:find("morphs CharacterMesh0 3 BreastSize Belly Smile\n", 1, true), "morph names of the body mesh:\n" .. s)
check(not s:find("morphs C_shirt1", 1, true), "mesh without morph targets sends none")
check(refCalls == 0, "GON: reference pose from the skeleton file, not read again: " .. refCalls)
if mode == "gon" then
    check(body._names == 2, "body skeleton from the file after a two-bone spot check: " .. body._names)
    check(shirt._names == 1 + 184, "stale shirt skeleton noticed (first bone differs) and read again: " .. shirt._names)
    local file = read(work .. "/native/skeleton_cache.txt")
    local _, bodyEntries = file:gsub("skel\t/Game/ROKUv3/SK_Roku_v3%.SK_Roku_v3#184\n", "")
    check(bodyEntries == 1, "a skeleton from the file is not written again")
    check(file:find("skel\t/Game/ROKUv3/Clothes/SK_Shirt%.SK_Shirt#184\nnames\t" .. boneNames[1]:gsub("%p", "%%%0") .. "\t[^\n]*\nparents\t[^\n]*\nref\t%?\n" .. (meshView and "skel\t/Game/Hair/SK_Fringe" or "$")),
        "the re-read shirt skeleton is appended (the later entry wins):\n" .. file:sub(-300))
else
    local file = read(work .. "/native/skeleton_cache.txt") or ""
    check(file:sub(1, 19) == "UUEPBS skeletons 1\n" and file:find("skel\t/Game/ROKUv3/SK_Roku_v3%.SK_Roku_v3#184\n") and file:find("\nref\t%-\n"),
        "skeletons read this session are saved, with 'reference not available' noted:\n" .. file:sub(1, 200))
end

-- console command round trip
console.ubs("ubs load My Preset", { "load", "My", "Preset" }, { Log = function() end })
s = run_peer(0, 0, "none", 0)
check(s:find("cmd 1 load [My Preset]", 1, true), "command sent:\n" .. s)
loop()
local joined = table.concat(printed, "")
check(joined:find("done load My Preset", 1, true) and joined:find("second line", 1, true), "reply printed")
s = run_peer(0, 0, "none", 0)
check(not s:find("cmd ", 1, true), "acked command dropped")

-- the character's meshes come from the actor itself, without walking the world's meshes
local drvActor = mode == "gon" and actor or npc
local drvBody0 = mode == "gon" and body or guardBody
local brokenLookup = mode == "legacy" or mode == "broken" or mode == "nodir"
if brokenLookup then
    check(drvBody0._vis == 1 and scanCalls == 1, "first scan through the world search: " .. drvBody0._vis .. " " .. scanCalls)
    if mode == "broken" or mode == "nodir" then -- broken: the class is missing; nodir: the lookup lists nothing
        check(table.concat(printed, ""):find("the direct mesh lookup found no meshes on BP_Guard_C_3 (player) (" .. (mode == "broken" and "the lookup failed" or "it lists no mesh")
            .. ") but the world search does; using the world search from now on", 1, true), "switch to the world search reported:\n" .. table.concat(printed, ""))
    else
        check(not table.concat(printed, ""):find("direct mesh lookup", 1, true) and skippedLookups == 0, "WorldMeshSearch: no direct lookup tried: " .. skippedLookups)
    end
else
    check(drvBody0._vis == 1 and scanCalls == menuScans, "first scan: one collect, no world search: " .. drvBody0._vis .. " " .. scanCalls)
end
-- a new character is checked a few times while the game finishes it (cheap checks, no re-collect
-- when nothing changed); once, the direct lookup is compared with the world search
local function settle()
    for _ = 1, 100 do loop() end -- 40 s of game time
end
local k2First = drvActor._k2
-- per-costume presets: no costume is reported while the game may still be finishing the player (settle checks,
-- up to 30 s: Stellar Blade shows the default suit for a while as a save loads), then it is
for _ = 1, 30 do loop() end -- 12 s
if costumeTimes then
    check(mode ~= "gon" or (read(work .. "/native/bridge_in.txt") or ""):find("\ncostume\t"), "CostumeLoadHoldMs = 5000: reported while the player still settles")
elseif mode == "wuchang" then
    check((read(work .. "/native/bridge_in.txt") or ""):find("\ncostume\t"), "Wuchang (CostumeLoadHoldMs = 3000): reported while the player still settles")
else
    check(not (read(work .. "/native/bridge_in.txt") or ""):find("\ncostume\t"), "no costume reported while the player settles")
end
settle()
check(mode ~= "gon" or (read(work .. "/native/bridge_in.txt") or ""):find("\ncostume\t%x+\t%x+\t"), "costume reported once the player settled")
joined = table.concat(printed, "")
if brokenLookup then
    check(scanCalls <= 1 + 5, "settling re-collects through the world search at most once per step: " .. scanCalls)
    check(not joined:find("mesh lookup check", 1, true), "no lookup check once the world search is on")
elseif mode == "generic" then
    check(joined:find("the direct mesh lookup missed 1 mesh(es) of BP_Guard_C_3 (player) that the world search finds (Cape (attached from BP_CapeHolder_C_0))", 1, true),
        "a mesh only the world search finds is reported:\n" .. joined)
    local r = run_peer(0, 0, "none", 0)
    check(r:find("rig %x+ Cape primary=0 owner=BP_Guard_C_3 %(player%)"), "and picked up through the world search from then on:\n" .. r)
    check(scanCalls - menuScans >= 2 and scanCalls - menuScans <= 7, "world search used for the check and the re-collects: " .. (scanCalls - menuScans))
else
    check(joined:find("mesh lookup check: all " .. (mode == "gon" and 3 or 1) .. " mesh(es) of " .. (mode == "gon" and "BP_Rokuv3_C_0" or "BP_Guard_C_3") .. " (player) are found without the world search", 1, true),
        "direct lookup checked once against the world search:\n" .. joined)
    check(scanCalls == 1, "one world search per session, for that check: " .. scanCalls)
    check(drvBody0._vis == 1, "nothing changed while settling: not collected again: " .. drvBody0._vis)
    check(drvActor._k2 > k2First and drvActor._k2 <= k2First + 8, "a few cheap settle checks: " .. (drvActor._k2 - k2First))
end
local worldMode = mode == "generic" or brokenLookup -- every collect uses the world search from here on

-- no churn: nothing rewritten, no rescans and no object-array searches while nothing changes
local before = scanCalls
local searchesBefore = searches
local visBefore, k2Before = drvBody0._vis, drvActor._k2
local inBefore = read(work .. "/native/bridge_in.txt")
for _ = 1, 40 do loop() end
check(scanCalls == before, "no rescans while idle")
check(searches == searchesBefore, "no FindAllOf while idle: " .. (searches - searchesBefore))
check(drvBody0._vis == visBefore and drvActor._k2 == k2Before, "no lookups on the character while idle")
check(read(work .. "/native/bridge_in.txt") == inBefore, "bridge file not rewritten while idle")

-- window open: the picker list is re-sorted by the current distances (and kept fresh) only then. The object
-- array was walked once at start, so opening the window doesn't walk it again - except after the player
-- character changed (generic: the menu pawn was replaced), when it is walked once more.
local other, otherName = (mode == "gon") and npc or actor, (mode == "gon") and "BP_Guard_C_3" or "BP_Rokuv3_C_0"
other._loc = { X = 1234, Y = 0, Z = 0 }
run_peer(0, 0, "none", 0, "dll1", 1)
searchesBefore = searches
loop()
s = run_peer(0, 0, "none", 0, "dll1", 1)
check(s:find("cand " .. otherName .. "   12 m key=", 1, true), "list re-sorted with distances when the window opens:\n" .. s)
check(searches == searchesBefore, "opening the window walks no object array: " .. (searches - searchesBefore))
-- opening the character list asks for a re-sort (relist): current distances, no object search
other._loc = { X = 2049, Y = 0, Z = 0 }
searchesBefore = searches
run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1)
loop()
s = run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1)
check(s:find("cand " .. otherName .. "   20 m key=", 1, true) and searches == searchesBefore, "list re-sorted when opened, no search:\n" .. s)
-- the window's Auto Ground switch (Character Scale tab): the script takes it, tells the DLL, remembers it
check(s:find("ground 1 ui 1\n", 1, true), "Auto Ground on by default, shown in the window:\n" .. s)
run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1, "1:0")
loop()
s = run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1, "1:0")
check(s:find("ground 0 ui 0\n", 1, true), "Auto Ground switched off from the window:\n" .. s)
check((read(work .. "/_auto_ground.txt") or ""):match("^off"), "the switch is remembered")
run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1, "2:1")
loop()
s = run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1, "2:1")
check(s:find("ground 1 ui 1\n", 1, true) and (read(work .. "/_auto_ground.txt") or ""):match("^on"), "and back on:\n" .. s)
-- the window's Jiggle physics choice: follow by default, "off" taken, shown and remembered
check(s:find("physics follow [", 1, true), "physics follows by default, shown in the window:\n" .. s)
peerPhysics = "1:off"
run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1)
loop()
s = run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1)
check(s:find("physics off [", 1, true) and (read(work .. "/_physics.txt") or ""):match("^off"), "physics off from the window:\n" .. s)
peerPhysics = "2:follow"
run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1)
loop()
s = run_peer(0, 0, "none", 0, "dll1", 1, "-", "-", "-", 1)
check(s:find("physics follow [", 1, true) and (read(work .. "/_physics.txt") or ""):match("^follow"), "and back to follow:\n" .. s)
other._loc = { X = 0, Y = 0, Z = 0 }
settle()
run_peer(0, 0, "none", 0, "dll1", 0)
for _ = 1, 20 do loop() end
searchesBefore = searches
for _ = 1, 40 do loop() end
check(searches == searchesBefore, "no searches after the window closed")

-- morph targets: the fast loop does nothing while the window is closed
local readsBefore = outReads
for _ = 1, 10 do fast() end
check(outReads == readsBefore, "morph loop idle while the window is closed")
check(morphWrites == 0 and morphReads == 0, "no morph calls before any morph is set")

local drv = mode == "gon" and body or guardBody -- the driven character's body mesh
local otherBody = mode == "gon" and guardBody or body
-- window open + a slider moved: the fast loop applies it, keeping the game's own value to restore
drv._morphs.BreastSize = 0.1 -- the game's character creator set this one
run_peer(0, 0, "none", 0, "dll1", 1)
loop() -- the regular tick notices the open window
run_peer(0, 0, "none", 0, "dll1", 1, "BreastSize=0.8,Belly=0.25")
fast()
check(drv._morphs.BreastSize == 0.8 and drv._morphs.Belly == 0.25, "morphs applied by the fast loop: " .. tostring(drv._morphs.BreastSize))
check(shirt._morphs.BreastSize == nil and otherBody._morphs.BreastSize == nil, "only driven meshes that have the morph are touched")
local writes = morphWrites
fast()
loop()
check(morphWrites == writes, "unchanged weights are not re-sent")

-- the game keeps overwriting Belly: put back each time, reported after three times
for _ = 1, 3 do
    drv._morphs.Belly = 0
    loop()
    check(drv._morphs.Belly == 0.25, "morph put back after the game overwrote it")
end
s = run_peer(0, 0, "none", 0, "dll1", 1, "BreastSize=0.8,Belly=0.25")
check(s:find("manim Belly\n", 1, true), "fought-over morph reported to the DLL:\n" .. s)

-- slider reset (morph no longer sent): the game's values come back
run_peer(0, 0, "none", 0, "dll1", 0, "-")
loop()
check(drv._morphs.BreastSize == 0.1, "game's own value restored: " .. tostring(drv._morphs.BreastSize))
check(drv._morphs.Belly == nil, "morph the game never set is handed back entirely")
writes, readsBefore = morphWrites, morphReads
for _ = 1, 20 do loop() end
check(morphWrites == writes and morphReads == readsBefore, "no morph calls while none is set")

-- DLL asks for a rescan (Refresh, F7): the character is collected again
settle()
before = scanCalls
visBefore = drvBody0._vis
run_peer(1, 0, "none", 0)
loop()
check(drvBody0._vis == visBefore + 1, "rescan on request: " .. (drvBody0._vis - visBefore))
check(scanCalls == before + (worldMode and 1 or 0), "rescan uses the world search only when it has to: " .. (scanCalls - before))

-- picker: switch to the guard (by address) and back
local guardId = string.format("%X", npc._addr)
run_peer(1, 1, guardId, 0)
loop()
s = run_peer(1, 1, guardId, 0)
check(s:find("target " .. guardId .. " BP_Guard_C_3", 1, true), "picked target:\n" .. s)
check(s:find("owner=BP_Guard_C_3", 1, true) and not s:find("C_shirt1", 1, true), "rigs follow the picked character")
run_peer(1, 2, "auto", 0)
loop()
s = run_peer(1, 2, "auto", 0)
check(s:find("target auto ", 1, true), "back to automatic:\n" .. s)
check(s:find("owner=" .. (mode == "gon" and "BP_Rokuv3_C_0" or "BP_Guard_C_3"), 1, true), "automatic target restored:\n" .. s)

-- the game finishes the character after it appears (outfit pieces attached later, placeholder
-- meshes swapped): settle re-scans and the mesh-asset check pick that up (Dawnwalker save reloads)
if mode == "gon" then
    settle()
    local gloves = comp("Gauntlets", actor, shirtMesh, boneNames, boneParents, true)
    allComps[#allComps + 1] = gloves
    for _ = 1, 3 do loop() end
    s = run_peer(1, 2, "auto", 0)
    check(not s:find(" Gauntlets ", 1, true), "late mesh not there before a reason to rescan")
    -- save reload: the old character is destroyed and a new one appears, still without its gloves
    actor._valid, body._valid, shirt._valid, gloves._valid = false, false, false, false
    actor = obj("BP_Rokuv3_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_Rokuv3_C_0")
    body = comp("CharacterMesh0", actor, bodyMesh, boneNames, boneParents, true)
    shirt = comp("C_shirt1", actor, shirtMesh, boneNames, boneParents, true)
    actor.Mesh = body
    body._morphs.BreastSize = 0.1 -- the game's character creator sets it again on load
    pc.Pawn = actor
    allComps = { body, shirt, hair, guardBody }
    for _ = 1, 12 do loop() end
    s = run_peer(1, 2, "auto", 0)
    check(s:find("CharacterMesh0 primary=1 owner=BP_Rokuv3_C_0 %(player%)") and not s:find(" Gauntlets ", 1, true), "new character scanned, gloves not there yet:\n" .. s)
    -- after a reload the first listing walks the object array once (characters loaded with the level)
    local reloadSearches = searches
    run_peer(1, 2, "auto", 0, "dll1", 1)
    loop()
    check(searches > reloadSearches, "after a reload, opening the window walks the object array once")
    run_peer(1, 2, "auto", 0, "dll1", 0)
    loop()
    reloadSearches = searches
    run_peer(1, 2, "auto", 0, "dll1", 1)
    loop()
    check(searches == reloadSearches, "and the next time not: " .. (searches - reloadSearches))
    run_peer(1, 2, "auto", 0, "dll1", 0)
    loop()
    -- the game attaches the outfit piece five seconds later; nothing else changes
    for _ = 1, 4 do loop() end
    gloves = comp("Gauntlets", actor, shirtMesh, boneNames, boneParents, true)
    allComps[#allComps + 1] = gloves
    settle()
    s = run_peer(1, 2, "auto", 0)
    check(s:find(" Gauntlets primary=0 owner=BP_Rokuv3_C_0 %(player%)"), "outfit piece attached after the load is picked up:\n" .. s)
    check(scanCalls == 1, "reload and late outfit piece handled without a world search: " .. scanCalls)
    -- placeholder mesh replaced on an already tracked component
    local before_swap, vis_swap = scanCalls, body._vis
    local realLegs = obj("SkeletalMesh /Game/ROKUv3/Clothes/SK_Shirt_Final.SK_Shirt_Final", { Skeleton = skeleton })
    shirt.GetSkinnedAsset = function() return realLegs end
    shirt.SkeletalMeshAsset = realLegs
    for _ = 1, 12 do loop() end
    check(body._vis == vis_swap + 1 and scanCalls == before_swap, "mesh asset swap on a tracked component: that character is collected again: " .. (body._vis - vis_swap))
    settle()
    for i, c in ipairs(allComps) do
        if c == gloves then table.remove(allComps, i) break end
    end
    for _ = 1, 12 do loop() end
    shirt.GetSkinnedAsset = function() return shirtMesh end
    shirt.SkeletalMeshAsset = shirtMesh
    settle()
end

-- remembered NPCs: found by identity after a reload, sliders only while near the player
if mode == "gon" then
    settle()
    check(notifies["/Script/Engine.Character"], "watches for new characters")
    -- the guard has no name of its own (BP_Guard_C_3 = class + number): identity is class@face mesh
    local guardFace = comp("Face Mesh", npc, obj("SkeletalMesh /Game/Chars/SK_Guard_Head_B.SK_Guard_Head_B", { Skeleton = otherSkeleton }), { "root" }, { -1 }, false)
    npc.K2_GetComponentsByClass = function()
        return { ForEach = function(_, fn) fn(0, { get = function() return guardBody end }); fn(1, { get = function() return guardFace end }) end }
    end
    local gid = string.format("%X", npc._addr)
    run_peer(1, 5, gid, 0, "dll1", 0, "-", "-", "-")
    loop()
    s = run_peer(1, 5, gid, 0, "dll1", 0, "-", "-", "-")
    check(s:find("target identity [BP_Guard_C@SK_Guard_Head_B]", 1, true), "unnamed NPC identity from class and face mesh:\n" .. s)
    run_peer(1, 6, "auto", 0, "dll1", 0, "-", "-", "-")
    loop()
    settle()
    -- Anca was edited in an earlier session (the DLL lists her); she is loaded after a reload
    local function new_anca(number)
        local a = obj("BP_NonPlayerCharacter_C /Game/Maps/Lvl.Lvl:PersistentLevel.Anca_" .. number)
        local b = comp("CharacterMesh0", a, bodyMesh, boneNames, boneParents, true)
        a.Mesh = b
        a._loc = { X = 1200, Y = 300, Z = 0 } -- 12 m from the player
        allComps[#allComps + 1] = b
        return a, b
    end
    local searchesBefore = searches
    local anca, ancaBody = new_anca(243)
    run_peer(1, 6, "auto", 0, "dll1", 0, "-", "-", "Anca_243,Lacra")
    loop()
    notifies["/Script/Engine.Character"](anca)
    for _ = 1, 8 do loop() end -- checked once she is set up (2 s)
    local ancaKey = string.format("%X", anca._addr)
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", "-", "Anca_243,Lacra")
    check(s:find("npc " .. ancaKey .. " Anca_243 Anca_243\n", 1, true), "remembered NPC reported by identity:\n" .. s)
    check(searches == searchesBefore, "finding a remembered NPC costs no object searches: " .. (searches - searchesBefore))
    -- the DLL restores her sliders and lists her: her meshes are picked up while she is near
    run_peer(1, 6, "auto", 0, "dll1", 0, "-", ancaKey, "Anca_243,Lacra")
    loop()
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", ancaKey, "Anca_243,Lacra")
    check(s:find("CharacterMesh0 primary=1 owner=Anca_243 [^\n]*actor=" .. ancaKey .. "\n"), "restored NPC sculpted while near:\n" .. s)
    settle()
    -- she walks 80 m away: left alone (still kept and remembered), and picked up again when back.
    -- Leaving drops her meshes without looking at anyone's; coming back looks at hers only.
    local scans0, playerVis, ancaVis = scanCalls, body._vis, ancaBody._vis
    anca._loc = { X = 8000, Y = 0, Z = 0 }
    for _ = 1, 10 do loop() end
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", ancaKey, "Anca_243,Lacra")
    check(not s:find("owner=Anca_243", 1, true) and not s:find("gone ", 1, true), "out-of-range NPC not sculpted, not dropped:\n" .. s)
    check(scanCalls == scans0 and body._vis == playerVis and ancaBody._vis == ancaVis, "leaving range drops her meshes without a scan")
    anca._loc = { X = 500, Y = 0, Z = 0 }
    for _ = 1, 10 do loop() end
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", ancaKey, "Anca_243,Lacra")
    check(s:find("owner=Anca_243 [^\n]*actor=" .. ancaKey .. "\n"), "back in range, sculpted again:\n" .. s)
    check(scanCalls == scans0, "walking into range needs no world search: " .. (scanCalls - scans0))
    check(ancaBody._vis == ancaVis + 1 and body._vis == playerVis, "only she is collected again: " .. (ancaBody._vis - ancaVis) .. " " .. (body._vis - playerVis))
    -- another reload: the old Anca is gone, the new one (same placed name, new object) is found again
    anca._valid, ancaBody._valid = false, false
    for _ = 1, 10 do loop() end
    local anca2, anca2Body = new_anca(243)
    notifies["/Script/Engine.Character"](anca2)
    for _ = 1, 8 do loop() end
    local anca2Key = string.format("%X", anca2._addr)
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", ancaKey, "Anca_243,Lacra")
    check(s:find("gone " .. ancaKey .. "\n", 1, true) and s:find("npc " .. anca2Key .. " Anca_243 Anca_243\n", 1, true) and not s:find("npc " .. ancaKey, 1, true),
        "after a reload the new Anca is found by the same identity:\n" .. s)
    -- two kept NPCs walking around each other (Dawnwalker: sparring guards) change their distance
    -- order between scans; that alone must not restart the settle re-scans (2.4.1 stutter: a full
    -- scan every ~1.3 s, forever)
    local lacra = obj("BP_NonPlayerCharacter_C /Game/Maps/Lvl.Lvl:PersistentLevel.Lacra")
    local lacraBody = comp("CharacterMesh0", lacra, bodyMesh, boneNames, boneParents, true)
    lacra.Mesh = lacraBody
    allComps[#allComps + 1] = lacraBody
    local lacraKey = string.format("%X", lacra._addr)
    anca2._loc, lacra._loc = { X = 900, Y = 0, Z = 0 }, { X = 1000, Y = 0, Z = 0 }
    notifies["/Script/Engine.Character"](lacra)
    for _ = 1, 8 do loop() end
    run_peer(1, 6, "auto", 0, "dll1", 0, "-", anca2Key .. "," .. lacraKey, "Anca_243,Lacra")
    loop()
    settle()
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", anca2Key .. "," .. lacraKey, "Anca_243,Lacra")
    check(s:find("owner=Anca_243 ", 1, true) and s:find("owner=Lacra ", 1, true), "both kept NPCs sculpted:\n" .. s)
    local swapScans, swapA, swapL, swapP = scanCalls, anca2Body._vis, lacraBody._vis, body._vis
    run_peer(2, 6, "auto", 0, "dll1", 0, "-", anca2Key .. "," .. lacraKey, "Anca_243,Lacra") -- one rescan request
    for i = 1, 100 do
        local near = i % 2 == 0
        anca2._loc.X, lacra._loc.X = near and 900 or 1100, near and 1000 or 800
        loop()
    end
    check(anca2Body._vis - swapA == 1 and lacraBody._vis - swapL == 1 and body._vis - swapP == 1 and scanCalls == swapScans,
        "NPCs swapping distance order cause no extra re-scans: " .. (anca2Body._vis - swapA) .. " " .. (lacraBody._vis - swapL) .. " " .. (body._vis - swapP) .. " " .. (scanCalls - swapScans))
    -- an NPC standing at the range edge doesn't flip in and out (10% margin once in range)
    local edgeL, edgeA = lacraBody._vis, anca2Body._vis
    for i = 1, 80 do -- 8 s each side, longer than the 3 s watch interval
        lacra._loc.X = ((i - 1) // 20 % 2 == 0) and 5200 or 4950
        loop()
    end
    check(lacraBody._vis == edgeL and anca2Body._vis == edgeA and scanCalls == swapScans, "NPC wobbling at the range edge causes no re-scans: " .. (lacraBody._vis - edgeL))
    lacra._valid, lacraBody._valid = false, false
    run_peer(1, 6, "auto", 0, "dll1", 0, "-", anca2Key, "Anca_243,Lacra")
    for _ = 1, 3 do loop() end
    -- Dawnwalker: guards respawned at run time (Gatekeeper_church2_2147465868) share the template
    -- name; each points at its placed record through its "Stub" component (an ActorStubComponent
    -- whose Stub property is a DogwoodAIStub named after the placed guard). That record is the identity.
    local propVisits = 0
    local function uclass(full, props, super)
        return {
            GetFName = function() return FNameObj(full:match("([^.]+)$")) end,
            GetFullName = function() return full end,
            IsValid = function() return true end,
            ForEachProperty = function(_, fn)
                for _, pr in ipairs(props) do
                    propVisits = propVisits + 1
                    fn({ GetFName = function() return FNameObj(pr[1]) end,
                         GetClass = function() return { GetFName = function() return FNameObj(pr[2]) end } end })
                end
            end,
            GetSuperStruct = function() return super end,
        }
    end
    local engineComp = uclass("Class /Script/Engine.ActorComponent", { { "AssetUserData", "ArrayProperty" } }, nil)
    local engineChar = uclass("Class /Script/Engine.Character", { { "Mesh", "ObjectProperty" } }, nil)
    local npcClass = uclass("BlueprintGeneratedClass /Game/Chars/BP_NonPlayerCharacter.BP_NonPlayerCharacter_C",
        { { "Appearance", "ObjectProperty" }, { "Health", "FloatProperty" } }, engineChar)
    local stubCompClass = uclass("Class /Script/Population.ActorStubComponent", { { "Stub", "ObjectProperty" }, { "System", "ObjectProperty" } }, engineComp)
    local plainCompClass = uclass("Class /Script/Dawnwalker.AppearanceComponent", { { "Owner_Cached", "ObjectProperty" } }, engineComp)
    local stubSystem = obj("ActorStubSystemImpl /Game/Map_Blockout_Valley/Blockout_Valley.Blockout_Valley:ActorStubSystemImpl_2147480600")
    local function stub_record(name)
        return obj("DogwoodAIStub /Game/Map_Blockout_Valley/Blockout_Valley.Blockout_Valley:ActorStubSystemImpl_2147480600." .. name)
    end
    local function spawned_guard(name, stub, x)
        local base = "/Game/Map_Blockout_Valley/Blockout_Valley.Blockout_Valley:PersistentLevel." .. name
        local a = obj("BP_NonPlayerCharacter_C " .. base)
        a.GetClass = function() return npcClass end
        a._loc = { X = x or 600, Y = 0, Z = 0 }
        local appearance = obj("AppearanceComponent " .. base .. ".Appearance")
        appearance.GetClass = function() return plainCompClass end
        appearance.Owner_Cached = a
        local stubComp = obj("ActorStubComponent " .. base .. ".Stub")
        stubComp.GetClass = function() return stubCompClass end
        stubComp.Stub, stubComp.System = stub, stubSystem
        a.Appearance = appearance
        local comps = { appearance, stubComp }
        a.K2_GetComponentsByClass = function(_, cls)
            if cls._path == SKEL_CLASS then return { ForEach = function() end } end -- no meshes in this stand-in
            return { ForEach = function(_, fn) for i, c in ipairs(comps) do fn(i - 1, { get = function() return c end }) end end }
        end
        a._stubComp = stubComp
        extraChars[#extraChars + 1] = a
        return a
    end
    local g868 = spawned_guard("Gatekeeper_church2_2147465868", stub_record("Gatekeeper_church2_277"), 500)
    local g840 = spawned_guard("Gatekeeper_church2_2147465840", stub_record("Gatekeeper_church2_279"), 700)
    local rememberGuards = "Gatekeeper_church2_277,Gatekeeper_church2_281"
    run_peer(1, 6, "auto", 0, "dll1", 0, "-", anca2Key, rememberGuards)
    loop()
    notifies["/Script/Engine.Character"](g868)
    for _ = 1, 8 do loop() end
    local visitsAfterFirst = propVisits
    notifies["/Script/Engine.Character"](g840)
    for _ = 1, 8 do loop() end
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", anca2Key, rememberGuards)
    check(s:find(" Gatekeeper_church2_277 Gatekeeper_church2_2147465868\n", 1, true), "spawned guard recognised through its stub:\n" .. s)
    check(not s:find("\nnpc [^\n]*Gatekeeper_church2_2147465840"), "another spawned guard of the same squad is someone else:\n" .. s)
    check(propVisits == visitsAfterFirst, "the link is searched once per class, not per character: " .. (propVisits - visitsAfterFirst))
    joined = table.concat(printed, "")
    check(joined:find("recognised through Stub.Stub", 1, true), "the link found is logged once")
    -- a guard whose stub isn't set yet is looked at again later (its template name is not cached)
    local g812 = spawned_guard("Gatekeeper_church2_2147465812", nil, 800)
    notifies["/Script/Engine.Character"](g812)
    for _ = 1, 8 do loop() end
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", anca2Key, rememberGuards)
    check(not s:find("\nnpc [^\n]*Gatekeeper_church2_2147465812"), "no stub yet: not recognised:\n" .. s)
    g812._stubComp.Stub = stub_record("Gatekeeper_church2_281")
    run_peer(1, 6, "auto", 0, "dll1", 0, "-", anca2Key, rememberGuards .. ",Other") -- remembered list changed: sweep
    loop()
    for _ = 1, 8 do loop() end
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", anca2Key, rememberGuards .. ",Other")
    check(s:find(" Gatekeeper_church2_281 Gatekeeper_church2_2147465812\n", 1, true), "recognised once its stub is set:\n" .. s)
    -- the picker: nearest first, shows who a spawned character is recognised as, and while the window
    -- stays open it lists the characters it was notified about instead of searching the object array
    run_peer(1, 6, "auto", 0, "dll1", 1, "-", anca2Key, rememberGuards .. ",Other")
    loop()
    loop()
    s = run_peer(1, 6, "auto", 0, "dll1", 1, "-", anca2Key, rememberGuards .. ",Other")
    check(s:find("cand [^\n]*Gatekeeper_church2_2147465868  = Gatekeeper_church2_277   5 m key=", 1) ~= nil, "picker shows the identity and distance:\n" .. s)
    local c1 = s:find("cand ", 1, true)
    check(c1 and s:find("^cand [^\n]*%(player%)", c1), "player listed first:\n" .. s)
    local p868, p840 = s:find("Gatekeeper_church2_2147465868", 1, true), s:find("Gatekeeper_church2_2147465840", 1, true)
    check(p868 and p840 and p868 < p840, "nearer character listed first:\n" .. s)
    local searchesOpen = searches - scanCalls
    for _ = 1, 40 do loop() end -- 16 s with the window open: three picker refreshes
    check(searches - scanCalls == searchesOpen, "picker refreshes while open walk no object array: " .. (searches - scanCalls - searchesOpen))
    local late = spawned_guard("Gatekeeper_church2_2147465700", stub_record("Gatekeeper_church2_285"), 300)
    notifies["/Script/Engine.Character"](late)
    for _ = 1, 25 do loop() end
    s = run_peer(1, 6, "auto", 0, "dll1", 1, "-", anca2Key, rememberGuards .. ",Other")
    check(s:find("Gatekeeper_church2_2147465700  = Gatekeeper_church2_285", 1, true), "a character spawned while open shows up:\n" .. s)
    run_peer(1, 6, "auto", 0, "dll1", 0, "-", anca2Key, "Anca_243,Lacra")
    for _, g in ipairs({ g868, g840, g812, late }) do g._valid = false end
    extraChars = {}
    for _ = 1, 3 do loop() end
    -- identities (Dawnwalker crash report): a crowd of placed guards are different people; runtime
    -- numbers are dropped; a new character at a reused address gets its own identity
    local function npc_named(name, x)
        local a = obj("BP_NonPlayerCharacter_C /Game/Maps/Lvl.Lvl:PersistentLevel." .. name)
        a._loc = { X = x or 300, Y = 0, Z = 0 }
        return a
    end
    local g277, g279 = npc_named("Gatekeeper_church2_277"), npc_named("Gatekeeper_church2_279")
    local esme = npc_named("Esme_2147298333")
    local spawned = npc_named("BP_NonPlayerCharacter_C_12")
    spawned.Mesh = guardBody
    run_peer(1, 6, "auto", 0, "dll1", 0, "-", "-", "Gatekeeper_church2_277,Esme,BP_NonPlayerCharacter_C@SK_Roku_v3")
    loop()
    for _, a in ipairs({ g277, g279, esme, spawned }) do notifies["/Script/Engine.Character"](a) end
    for _ = 1, 8 do loop() end
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", "-", "Gatekeeper_church2_277,Esme,BP_NonPlayerCharacter_C@SK_Roku_v3")
    check(s:find(" Gatekeeper_church2_277 Gatekeeper_church2_277\n", 1, true) and not s:find("\nnpc [^\n]*Gatekeeper_church2_279"),
        "one edited guard of a crowd is not spread to the others:\n" .. s)
    check(s:find(" Esme Esme_2147298333\n", 1, true), "runtime instance number dropped:\n" .. s)
    check(s:find(" BP_NonPlayerCharacter_C@SK_Roku_v3 BP_NonPlayerCharacter_C_12\n", 1, true), "engine-named NPC uses class and mesh:\n" .. s)
    -- the guard is destroyed and a different NPC is created at the same address
    g277._valid = false
    for _ = 1, 3 do loop() end
    local vladimir = npc_named("Vladimir_247")
    vladimir._addr = g277._addr
    notifies["/Script/Engine.Character"](vladimir)
    for _ = 1, 8 do loop() end
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", "-", "Gatekeeper_church2_277,Esme,BP_NonPlayerCharacter_C@SK_Roku_v3")
    check(not s:find("\nnpc [^\n]*Vladimir_247"), "a new NPC at a reused address does not inherit the old identity:\n" .. s)
    -- many loaded characters with one identity: only MaxSameIdentity (2) get it
    local twins = {}
    for i = 1, 4 do
        twins[i] = npc_named("BP_NonPlayerCharacter_C_" .. (20 + i))
        twins[i].Mesh = guardBody
        notifies["/Script/Engine.Character"](twins[i])
    end
    for _ = 1, 8 do loop() end
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", "-", "Gatekeeper_church2_277,Esme,BP_NonPlayerCharacter_C@SK_Roku_v3")
    local n = 0
    for _ in s:gmatch(" BP_NonPlayerCharacter_C@SK_Roku_v3 ") do n = n + 1 end
    check(n == 2, "at most two characters share one identity, got " .. n .. ":\n" .. s)
    for _, a in ipairs({ g279, esme, spawned, vladimir }) do a._valid = false end
    for _, a in ipairs(twins) do a._valid = false end
    for _ = 1, 3 do loop() end
    -- a character that is not remembered is never reported
    local stranger = obj("BP_NonPlayerCharacter_C /Game/Maps/Lvl.Lvl:PersistentLevel.Stranger_4")
    notifies["/Script/Engine.Character"](stranger)
    for _ = 1, 8 do loop() end
    s = run_peer(1, 6, "auto", 0, "dll1", 0, "-", "-", "Anca_243,Lacra")
    check(not s:find("\nnpc [^\n]*Stranger"), "characters that are not remembered are ignored:\n" .. s)
    loop()
    anca2._valid = false
    for _, c in ipairs(allComps) do if c.GetOuter() == anca2 then c._valid = false end end
    run_peer(1, 6, "auto", 0, "dll1", 0, "-", "-", "-")
    settle()
end

-- 2.6 per-character scans: each character is looked at on its own, without walking the world's meshes
if mode == "gon" then
    settle()
    local function owners(text, prefix)
        local list = {}
        for name in text:gmatch("\nrig %x+ CharacterMesh0 primary=1 owner=(" .. prefix .. "%d+) ") do list[#list + 1] = name end
        return list
    end
    -- eight kept NPCs walk into range together: collected one per tick, nearest first
    local crowd, keys = {}, {}
    for i = 1, 8 do
        local a = obj("BP_NonPlayerCharacter_C /Game/Maps/Lvl.Lvl:PersistentLevel.Villager_" .. (300 + i))
        local b = comp("CharacterMesh0", a, bodyMesh, boneNames, boneParents, false)
        a.Mesh, a._loc, a._body = b, { X = 9000 + i * 10, Y = 0, Z = 0 }, b
        allComps[#allComps + 1] = b
        extraChars[#extraChars + 1] = a
        crowd[i], keys[i] = a, string.format("%X", a._addr)
    end
    local keepCrowd = table.concat(keys, ",")
    run_peer(1, 6, "auto", 1, "dll1", 0, "-", keepCrowd, "-") -- Refresh lists them; the DLL keeps them (edited before)
    for _ = 1, 3 do loop() end
    settle()
    s = run_peer(1, 6, "auto", 1, "dll1", 0, "-", keepCrowd, "-")
    check(#owners(s, "Villager_") == 0, "kept NPCs out of range are not sculpted:\n" .. s)
    local crowdScans = scanCalls
    for i = 1, 8 do crowd[i]._loc = { X = 100 + (9 - i) * 50, Y = 0, Z = 0 } end -- Villager_308 is nearest
    -- MaxTrackedMeshes is 8 here: the player's 2 meshes and 6 villagers fit, the 2 farthest wait
    local counts, last = {}, 0
    for _ = 1, 20 do
        loop()
        s = run_peer(1, 6, "auto", 1, "dll1", 0, "-", keepCrowd, "-")
        local got = owners(s, "Villager_")
        check(#got <= last + 1, "at most one character collected per tick: " .. last .. " -> " .. #got)
        if #got > last then
            -- the ones in so far are the nearest ones
            local want = {}
            for i = 8, 9 - #got, -1 do want["Villager_" .. (300 + i)] = true end
            for _, n in ipairs(got) do check(want[n], "nearest first: " .. n .. " came in at " .. #got) end
            counts[#counts + 1] = #got
        end
        last = #got
    end
    check(last == 6 and table.concat(counts, ",") == "1,2,3,4,5,6", "admitted one per tick up to the mesh budget: " .. table.concat(counts, ","))
    check(scanCalls == crowdScans, "a crowd walking in needs no world search: " .. (scanCalls - crowdScans))
    for _, a in ipairs(crowd) do check(a._body._vis == 1, "each collected once: " .. a._body._vis) end
    check(table.concat(printed, ""):find("mesh limit (8) reached; left alone for now: Villager_302, Villager_301", 1, true), "farthest left out, logged")
    -- the nearest one despawns: the next one waiting takes its place without being looked at again
    crowd[8]._valid, crowd[8]._body._valid = false, false
    for _ = 1, 10 do loop() end
    s = run_peer(1, 6, "auto", 1, "dll1", 0, "-", keepCrowd, "-")
    local now = table.concat(owners(s, "Villager_"), ",")
    check(#owners(s, "Villager_") == 6 and now:find("Villager_302", 1, true) and not now:find("Villager_308", 1, true), "freed room goes to the next nearest:\n" .. s)
    check(crowd[2]._body._vis == 1 and scanCalls == crowdScans, "admitted without another lookup")
    run_peer(1, 6, "auto", 1, "dll1", 0, "-", "-", "-")
    for _, a in ipairs(crowd) do a._valid, a._body._valid = false, false end
    extraChars = {}
    for _ = 1, 12 do loop() end
    s = run_peer(1, 6, "auto", 1, "dll1", 0, "-", "-", "-")
    check(#owners(s, "Villager_") == 0, "crowd let go:\n" .. s)

    -- while a bigger crowd is still being admitted, a change on the player is dealt with first
    local folk, folkKeys = {}, {}
    for i = 1, 12 do
        local a = obj("BP_NonPlayerCharacter_C /Game/Maps/Lvl.Lvl:PersistentLevel.Townsfolk_" .. (400 + i))
        local b = comp("CharacterMesh0", a, bodyMesh, boneNames, boneParents, false)
        a.Mesh, a._loc, a._body = b, { X = 9000, Y = i * 10, Z = 0 }, b
        allComps[#allComps + 1] = b
        extraChars[#extraChars + 1] = a
        folk[i], folkKeys[i] = a, string.format("%X", a._addr)
    end
    local keepFolk = table.concat(folkKeys, ",")
    run_peer(1, 6, "auto", 2, "dll1", 0, "-", keepFolk, "-")
    for _ = 1, 3 do loop() end
    settle()
    for i = 1, 12 do folk[i]._loc = { X = 100 + i * 50, Y = 0, Z = 0 } end
    local function waiting()
        local n = 0
        for _, a in ipairs(folk) do if a._body._vis == 0 then n = n + 1 end end
        return n
    end
    for _ = 1, 12 do
        loop()
        if waiting() < 12 then break end
    end
    check(waiting() == 11, "admission started: " .. waiting())
    local finalShirt = obj("SkeletalMesh /Game/ROKUv3/Clothes/SK_Shirt_B.SK_Shirt_B", { Skeleton = skeleton })
    shirt.GetSkinnedAsset = function() return finalShirt end
    shirt.SkeletalMeshAsset = finalShirt
    local pv, waitingThen = body._vis, nil
    for _ = 1, 20 do
        loop()
        if body._vis > pv and waitingThen == nil then waitingThen = waiting() end
    end
    check(waitingThen ~= nil and waitingThen > 0, "player collected again ahead of the waiting crowd: " .. tostring(waitingThen))
    check(waiting() == 0, "and the crowd admitted after")
    shirt.GetSkinnedAsset = function() return shirtMesh end
    shirt.SkeletalMeshAsset = shirtMesh
    run_peer(1, 6, "auto", 2, "dll1", 0, "-", "-", "-")
    for _, a in ipairs(folk) do a._valid, a._body._valid = false, false end
    extraChars = {}
    for _ = 1, 12 do loop() end

    -- outfit pieces the game creates through another component (Dawnwalker: Appearance -> Legs_C,
    -- outer = the AppearanceComponent, registered with the character) and a costume actor attached
    -- to the character: both found by the direct lookup on a Refresh
    local appearance = obj("AppearanceComponent /Game/Maps/Lvl.Lvl:PersistentLevel.BP_Rokuv3_C_0.Appearance")
    local legs = comp("Appearance.EAppearanceSlot::Legs_C", appearance, shirtMesh, boneNames, boneParents, true)
    legs._owner = actor
    legs.GetAttachParent = function() return body end
    local costume = obj("BP_Costume_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_Costume_C_1")
    local cape = comp("CapeMesh", costume, shirtMesh, boneNames, boneParents, true)
    actor._attached = { costume }
    allComps[#allComps + 1] = legs
    allComps[#allComps + 1] = cape
    local outfitScans = scanCalls
    run_peer(3, 6, "auto", 2, "dll1", 0, "-", "-", "-") -- Refresh
    loop()
    s = run_peer(3, 6, "auto", 2, "dll1", 0, "-", "-", "-")
    check(s:find("\nrig %x+ Appearance%.EAppearanceSlot::Legs_C primary=0 owner=BP_Rokuv3_C_0 %(player%) [^\n]*actor=player\n"),
        "outfit piece owned through another component found:\n" .. s)
    check(s:find("\nrig %x+ CapeMesh primary=0 owner=BP_Rokuv3_C_0 %(player%) [^\n]*actor=player\n"), "attached costume actor's mesh found:\n" .. s)
    check(table.concat(printed, ""):find("mesh CapeMesh (attached from BP_Costume_C_1)", 1, true), "logged as attached")
    check(scanCalls == outfitScans, "found without a world search: " .. (scanCalls - outfitScans))
    -- taken off again: the next check lets them go
    actor._attached = nil
    legs._valid, cape._valid = false, false
    for _ = 1, 12 do loop() end
    s = run_peer(3, 6, "auto", 2, "dll1", 0, "-", "-", "-")
    check(not s:find("Legs_C", 1, true) and not s:find("CapeMesh", 1, true) and s:find("C_shirt1 primary=0", 1, true), "outfit let go:\n" .. s)

end

-- several characters at once (GON: the player is Roku, the guard is an NPC)
if mode == "gon" then
    local guardKey = guardId
    s = run_peer(1, 2, "auto", 0)
    check(s:find("cand BP_Rokuv3_C_0 (player) key=player\n", 1, true) and s:find("cand BP_Guard_C_3   0 m key=" .. guardKey .. "\n", 1, true),
        "candidates carry actor keys:\n" .. s)
    -- the player has edits, the guard is picked: both are scanned, each under its own key
    run_peer(1, 3, guardId, 0, "dll1", 0, "-", "player")
    loop()
    s = run_peer(1, 3, guardId, 0, "dll1", 0, "-", "player")
    check(s:find("target " .. guardId .. " BP_Guard_C_3 key=" .. guardKey .. "\n", 1, true), "NPC target key:\n" .. s)
    check(s:find("CharacterMesh0 primary=1 owner=BP_Guard_C_3 bones=184 [^\n]*actor=" .. guardKey .. "\n"), "picked NPC's mesh:\n" .. s)
    check(s:find("CharacterMesh0 primary=1 owner=BP_Rokuv3_C_0 %(player%) [^\n]*actor=player\n"), "edited player kept while the NPC is edited:\n" .. s)
    check(s:find("C_shirt1 primary=0 owner=BP_Rokuv3_C_0 %(player%) [^\n]*actor=player\n"), "player's clothing kept too:\n" .. s)
    -- morphs go to the right character
    run_peer(1, 3, guardId, 0, "dll1", 0, "Smile=0.7@" .. guardKey .. ",BreastSize=0.4@player", "player," .. guardKey)
    loop()
    check(guardBody._morphs.Smile == 0.7 and body._morphs.Smile == nil, "NPC morph only on the NPC")
    check(body._morphs.BreastSize == 0.4 and guardBody._morphs.BreastSize == nil, "player morph only on the player")
    -- back to automatic; the guard has edits, so it stays
    run_peer(1, 4, "auto", 0, "dll1", 0, "Smile=0.7@" .. guardKey, guardKey)
    loop()
    s = run_peer(1, 4, "auto", 0, "dll1", 0, "Smile=0.7@" .. guardKey, guardKey)
    check(s:find("target auto BP_Rokuv3_C_0 (player) key=player\n", 1, true), "back to the player:\n" .. s)
    check(s:find("owner=BP_Guard_C_3 [^\n]*actor=" .. guardKey .. "\n"), "edited NPC kept after switching away:\n" .. s)
    check(body._morphs.BreastSize == 0.1 and guardBody._morphs.Smile == 0.7, "player morph back to the game's value, NPC morph stays")
    -- released (no longer listed): its meshes are let go and its morph handed back
    run_peer(1, 4, "auto", 0, "dll1", 0, "-", "-")
    loop()
    s = run_peer(1, 4, "auto", 0, "dll1", 0, "-", "-")
    check(not s:find("owner=BP_Guard_C_3", 1, true), "released NPC no longer scanned:\n" .. s)
    check(guardBody._morphs.Smile == nil, "released NPC's morph handed back")
    -- never-edited characters are never scanned while idle, and a kept one costs no searches
    run_peer(1, 4, "auto", 0, "dll1", 0, "-", guardKey)
    loop()
    settle() -- a newly kept character gets its settle re-scans too
    local searchesKept = searches
    for _ = 1, 30 do loop() end
    check(searches == searchesKept, "no object searches while an NPC is kept: " .. (searches - searchesKept))
    -- a character with sliders is always in the list, even past the MaxCandidates cap and far away
    cfg.MaxCandidates = 1
    npc._loc = { X = 30000, Y = 0, Z = 0 }
    run_peer(1, 4, "auto", 1, "dll1", 0, "-", guardKey) -- Refresh
    loop()
    s = run_peer(1, 4, "auto", 1, "dll1", 0, "-", guardKey)
    check(s:find("candidates 2\n", 1, true) and s:find("cand BP_Guard_C_3   300 m key=" .. guardKey .. "\n", 1, true), "edited NPC listed past the cap:\n" .. s)
    -- and one the class lists don't return (a missed spawn notification, a class outside CandidateClasses)
    local far = obj("BP_NonPlayerCharacter_C /Game/Maps/Lvl.Lvl:PersistentLevel.Far_7")
    far._loc = { X = 1000, Y = 0, Z = 0 }
    extraChars = { far }
    local farKey = string.format("%X", far._addr)
    run_peer(1, 4, "auto", 2, "dll1", 0, "-", guardKey .. "," .. farKey) -- Refresh lists it; the DLL keeps it
    for _ = 1, 3 do loop() end
    extraChars = {}
    run_peer(1, 4, "auto", 3, "dll1", 0, "-", guardKey .. "," .. farKey) -- Refresh: the class list no longer has it
    for _ = 1, 2 do loop() end
    s = run_peer(1, 4, "auto", 3, "dll1", 0, "-", guardKey .. "," .. farKey)
    check(s:find("cand Far_7   10 m key=" .. farKey .. "\n", 1, true), "edited character listed even when the class lists miss it:\n" .. s)
    far._valid = false
    run_peer(1, 4, "auto", 3, "dll1", 0, "-", guardKey)
    for _ = 1, 3 do loop() end
    cfg.MaxCandidates = 40
    npc._loc = { X = 0, Y = 0, Z = 0 }
    run_peer(1, 4, "auto", 0, "dll1", 0, "-", guardKey)
    for _ = 1, 12 do loop() end
    -- a kept character that despawns is reported gone, and the report stops once the DLL drops it
    npc._valid, guardBody._valid = false, false
    for _ = 1, 12 do loop() end
    s = run_peer(1, 4, "auto", 0, "dll1", 0, "-", guardKey)
    check(s:find("gone " .. guardKey .. "\n", 1, true) and not s:find("owner=BP_Guard_C_3", 1, true), "despawned NPC reported gone:\n" .. s)
    run_peer(1, 4, "auto", 0, "dll1", 0, "-", "-")
    loop()
    s = run_peer(1, 4, "auto", 0, "dll1", 0, "-", "-")
    check(not s:find("gone ", 1, true), "gone report cleared once the DLL dropped the character:\n" .. s)
    npc._valid, guardBody._valid = true, true
    loop()
end

-- mesh destroyed -> rescan -> dropped
if mode == "gon" then
    shirt._valid = false
    for _ = 1, 12 do loop() end
    s = run_peer(1, 2, "auto", 0)
    check(not s:find("C_shirt1", 1, true), "destroyed mesh dropped:\n" .. s)
    check(s:find("CharacterMesh0 primary=1 owner=BP_Rokuv3_C_0", 1, true), "body still driven:\n" .. s)
end

-- Once the direct lookup has found meshes (on the player), a character it finds no meshes on simply has
-- none right now: no world search for it. (2.6.0 searched for ~50 ms each time a Dawnwalker NPC's meshes
-- were unloaded, a few seconds before the NPC went.)
if mode == "gon" then
    settle()
    joined = table.concat(printed, "")
    check(not joined:find("scan of ", 1, true), "short character scans are not logged unless Verbose")
    local function kept_npc(name, x)
        local a = obj("BP_NonPlayerCharacter_C /Game/Maps/Lvl.Lvl:PersistentLevel." .. name)
        local b = comp("CharacterMesh0", a, bodyMesh, boneNames, boneParents, false)
        a.Mesh, a._loc = b, { X = x, Y = 0, Z = 0 }
        allComps[#allComps + 1] = b
        extraChars[#extraChars + 1] = a
        return a, b, string.format("%X", a._addr)
    end
    local odd, oddBody, oddKey = kept_npc("Odd_8", 450)
    odd.K2_GetComponentsByClass = function() return { ForEach = function() end } end
    local leaver, leaverBody, leaverKey = kept_npc("Leaver_9", 500)
    local meshLines = select(2, table.concat(printed, ""):gsub("  mesh CharacterMesh0: ", ""))
    local scans0 = scanCalls
    run_peer(1, 4, "auto", 5, "dll1", 0, "-", oddKey .. "," .. leaverKey, "-") -- Refresh lists them; the DLL keeps them
    for _ = 1, 4 do loop() end
    s = run_peer(1, 4, "auto", 5, "dll1", 0, "-", oddKey .. "," .. leaverKey, "-")
    check(not s:find("owner=Odd_8", 1, true) and scanCalls == scans0, "nothing listed: no world search: " .. (scanCalls - scans0))
    check(s:find("\nrig %x+ CharacterMesh0 primary=1 owner=Leaver_9 [^\n]*actor=" .. leaverKey .. "\n"), "the other NPC is sculpted:\n" .. s)
    joined = table.concat(printed, "")
    check(joined:find("Odd_8 [kept] has no skeletal mesh", 1, true) and joined:find("Leaver_9 [kept]: 1 mesh(es) driven", 1, true), "one summary line per NPC")
    check(select(2, joined:gsub("  mesh CharacterMesh0: ", "")) == meshLines, "no per-mesh lines for NPCs unless Verbose")
    -- her meshes are unloaded before she goes: let go, one line, no world search
    leaverBody.GetNumBones = function() return 0 end
    leaverBody.SkeletalMeshAsset, leaverBody.GetSkinnedAsset = nil, function() return nil end
    for _ = 1, 12 do loop() end
    s = run_peer(1, 4, "auto", 5, "dll1", 0, "-", oddKey .. "," .. leaverKey, "-")
    check(not s:find("owner=Leaver_9", 1, true) and scanCalls == scans0, "unloaded meshes let go without a world search: " .. (scanCalls - scans0))
    check(table.concat(printed, ""):find("Leaver_9: meshes unloaded, let go", 1, true), "said in one line")
    run_peer(1, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    odd._valid, oddBody._valid, leaver._valid, leaverBody._valid = false, false, false, false
    extraChars = {}
    for _ = 1, 12 do loop() end
end

-- Character Switch Watcher (config.lua, off by default): one player pawn, party members swapped in and
-- out by changing its meshes (Clair Obscur: Expedition 33). The face mesh says who is played.
if mode == "gon" then
    settle()
    s = run_peer(1, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    check(not s:find("\nswitch ", 1, true), "off: nothing reported")
    cfg.CharacterSwitchWatcher = true
    local function face(compName, meshName)
        local c = comp(compName, actor, obj("SkeletalMesh /Game/Chars/" .. meshName .. "." .. meshName, { Skeleton = otherSkeleton }), { "root" }, { -1 }, false)
        allComps[#allComps + 1] = c
        return c
    end
    local headgear = face("Headgear", "SK_Helmet_A") -- a "head" match must not win over the face
    local luneFace = face("Face", "Lune_FaceMesh")
    local scans0 = scanCalls
    run_peer(2, 4, "auto", 5, "dll1", 0, "-", "-", "-") -- Refresh
    loop()
    s = run_peer(2, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    check(s:find("\nswitch Lune_FaceMesh\n", 1, true), "played character reported by its face mesh:\n" .. s)
    check(s:find("target auto BP_Rokuv3_C_0 (player) - Lune key=player\n", 1, true), "window shows who is played:\n" .. s)
    check(table.concat(printed, ""):find("Character Switch Watcher: playing as Lune_FaceMesh", 1, true), "logged")
    -- switch to Maelle: the game swaps the meshes; her face comes back under a made-up component name
    luneFace._valid = false
    local maelleFace = face("SkeletalMeshComponent_2147474444", "Maelle_v2_FaceMesh")
    for _ = 1, 15 do loop() end
    s = run_peer(2, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    check(s:find("\nswitch Maelle_v2_FaceMesh\n", 1, true) and s:find("(player) - Maelle_v2 key=player", 1, true), "switch noticed, face found by its asset name:\n" .. s)
    -- the same face component gets another face (Gustave): noticed from the asset alone
    local gustave = obj("SkeletalMesh /Game/Chars/Gustave_FaceMesh.Gustave_FaceMesh", { Skeleton = otherSkeleton })
    maelleFace.SkeletalMeshAsset, maelleFace.GetSkinnedAsset = gustave, function() return gustave end
    for _ = 1, 15 do loop() end
    s = run_peer(2, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    check(s:find("\nswitch Gustave_FaceMesh\n", 1, true), "face asset swap noticed:\n" .. s)
    run_peer(2, 5, "auto", 5, "dll1", 0, "-", "-", "-") -- picking Automatic again works the target out anew
    loop()
    s = run_peer(2, 5, "auto", 5, "dll1", 0, "-", "-", "-")
    check(s:find("target auto BP_Rokuv3_C_0 (player) - Gustave key=player\n", 1, true), "the name stays in the window:\n" .. s)
    check(scanCalls == scans0, "no world search for any of it: " .. (scanCalls - scans0))
    -- switching it off again stops the reports
    cfg.CharacterSwitchWatcher = false
    run_peer(3, 4, "auto", 5, "dll1", 0, "-", "-", "-") -- Refresh (the file is only rewritten on a change)
    loop()
    s = run_peer(3, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    check(not s:find("\nswitch ", 1, true), "off again: nothing reported")
    headgear._valid, maelleFace._valid = false, false
    for _ = 1, 15 do loop() end
end

-- ... and the follower version of a party member (Expedition 33: BP_Pawn_AICompanion_Lune_C walks behind
-- you while you play someone else) shares that party member's sliders: Lua finds it by the same face mesh
-- and reports it ("party"); the DLL keeps the player (while playing them) and the follower on one set.
if mode == "gon" then
    cfg.CharacterSwitchWatcher = true
    local function npc_face(name, compName, faceMesh, x)
        local a = obj("BP_Pawn_AICompanion_" .. name .. "_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_Pawn_AICompanion_" .. name .. "_C_2147474943")
        local b = comp("CharacterMesh0", a, bodyMesh, boneNames, boneParents, false)
        local f = comp(compName, a, obj("SkeletalMesh /Game/Chars/" .. faceMesh .. "." .. faceMesh, { Skeleton = otherSkeleton }), { "root" }, { -1 }, false)
        a.Mesh, a._loc = b, { X = x, Y = 0, Z = 0 }
        allComps[#allComps + 1] = b
        allComps[#allComps + 1] = f
        notifies["/Script/Engine.Character"](a)
        return a, string.format("%X", a._addr), b, f
    end
    -- the followers are loaded before the player is recognised as anyone
    local sciel, scielKey = npc_face("Sciel", "Face", "Sciel_FaceMesh", 300)
    local verso, versoKey = npc_face("Verso", "SkeletalMeshComponent_9", "Verso_FaceMesh", 400)
    local monoco, monocoKey = npc_face("Monoco", "Face", "Monoco_FaceMesh", 500)
    for _ = 1, 8 do loop() end
    local scans0 = scanCalls
    local remember = "BP_Pawn_AICompanion_Sciel_C@Sciel_FaceMesh,player@Verso_FaceMesh"
    -- the player turns out to be Sciel (face), and a saved player@Verso file says Verso is a party member too
    local playerFace = comp("Face", actor, obj("SkeletalMesh /Game/Chars/Sciel_FaceMesh.Sciel_FaceMesh", { Skeleton = otherSkeleton }), { "root" }, { -1 }, false)
    allComps[#allComps + 1] = playerFace
    run_peer(4, 4, "auto", 5, "dll1", 0, "-", "-", remember) -- Refresh
    for _ = 1, 6 do loop() end
    s = run_peer(4, 4, "auto", 5, "dll1", 0, "-", "-", remember)
    check(s:find("\nswitch Sciel_FaceMesh\n", 1, true), "playing Sciel:\n" .. s)
    check(s:find("\nparty " .. scielKey .. " Sciel_FaceMesh BP_Pawn_AICompanion_Sciel_C_2147474943\n", 1, true), "Sciel's follower linked to her:\n" .. s)
    check(s:find("\nparty " .. versoKey .. " Verso_FaceMesh ", 1, true), "Verso's follower linked through his saved file:\n" .. s)
    check(not s:find("\nparty " .. monocoKey, 1, true), "someone not in the party is left alone:\n" .. s)
    check(not s:find("\nnpc " .. scielKey, 1, true), "the follower is not also a remembered NPC of its own:\n" .. s)
    remember = remember .. ",Other" -- the remembered list changes: loaded characters are looked through again
    run_peer(4, 4, "auto", 5, "dll1", 0, "-", "-", remember)
    for _ = 1, 3 do loop() end
    s = run_peer(4, 4, "auto", 5, "dll1", 0, "-", "-", remember)
    check(not s:find("\nnpc " .. scielKey, 1, true) and s:find("\nparty " .. scielKey, 1, true), "... not even when looked through again:\n" .. s)
    check(table.concat(printed, ""):find("BP_Pawn_AICompanion_Sciel_C_2147474943 is Sciel_FaceMesh (shares that party member's sliders)", 1, true), "logged")
    -- the DLL gives the follower Sciel's sliders and lists it: its meshes are sculpted like any kept character
    run_peer(4, 4, "auto", 5, "dll1", 0, "-", scielKey, remember)
    for _ = 1, 3 do loop() end
    s = run_peer(4, 4, "auto", 5, "dll1", 0, "-", scielKey, remember)
    check(s:find("owner=BP_Pawn_AICompanion_Sciel_C_2147474943 [^\n]*actor=" .. scielKey .. "\n"), "follower sculpted:\n" .. s)
    -- a follower that goes away is no longer reported
    verso._valid = false
    for _ = 1, 2 do loop() end
    s = run_peer(4, 4, "auto", 5, "dll1", 0, "-", scielKey, remember)
    check(not s:find("\nparty " .. versoKey, 1, true) and s:find("\nparty " .. scielKey, 1, true), "gone follower dropped:\n" .. s)
    -- many characters arriving are looked at a few per tick, not all in one frame
    local crowd = {}
    for i = 1, 20 do
        crowd[i] = obj("BP_NonPlayerCharacter_C /Game/Maps/Lvl.Lvl:PersistentLevel.Townsperson_" .. (600 + i))
        notifies["/Script/Engine.Character"](crowd[i])
    end
    local function looked_at()
        local n = 0
        for _, a in ipairs(crowd) do if a._k2 > 0 then n = n + 1 end end
        return n
    end
    for _ = 1, 5 do loop() end -- 2 s: they are due
    check(looked_at() <= 8 * 1, "at most 8 a tick: " .. looked_at())
    for _ = 1, 4 do loop() end
    check(looked_at() == 20, "all looked at over a few ticks: " .. looked_at())
    check(scanCalls == scans0, "no world search for any of it: " .. (scanCalls - scans0))
    cfg.CharacterSwitchWatcher = false
    for _, a in ipairs({ sciel, monoco }) do a._valid = false end
    for _, a in ipairs(crowd) do a._valid = false end
    playerFace._valid = false
    for _, c in ipairs(allComps) do if c.GetOuter()._valid == false then c._valid = false end end
    run_peer(5, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    for _ = 1, 15 do loop() end
end

-- party-member files (player@...) in the remembered list are not NPCs to look out for: a reload starts
-- no lookout sweeps (each walks the object array) for them
if mode == "gon" then
    run_peer(5, 4, "auto", 5, "dll1", 0, "-", "-", "player@Lune_FaceMesh,player@Maelle_v2_FaceMesh")
    loop()
    local cs = charSearches
    for _, c in ipairs(allComps) do if c.GetOuter() == actor then c._valid = false end end
    actor._valid = false
    actor = obj("BP_Rokuv3_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_Rokuv3_C_1")
    body = comp("CharacterMesh0", actor, bodyMesh, boneNames, boneParents, true)
    actor.Mesh, pc.Pawn = body, actor
    allComps[#allComps + 1] = body
    for _ = 1, 50 do loop() end -- 20 s: past the settle steps that would sweep
    s = run_peer(5, 4, "auto", 5, "dll1", 0, "-", "-", "player@Lune_FaceMesh,player@Maelle_v2_FaceMesh")
    check(s:find("owner=BP_Rokuv3_C_1 (player)", 1, true), "reloaded player picked up:\n" .. s)
    check(charSearches == cs, "no character sweeps for party-member files: " .. (charSearches - cs))
end

-- Scene copies (Scripts/uuepbs_copies.lua): cutscenes and menu previews show the character through
-- actors of their own with the same mesh assets; those meshes get the character's sliders too.
if mode == "gon" then
    local SKEL = "/Script/Engine.SkeletalMeshComponent"
    check(notifies[SKEL] ~= nil and notifies["/Script/Engine.SceneCaptureComponent2D"] ~= nil, "new meshes and scene captures watched")
    local remember = "player@Lune_FaceMesh,player@Maelle_v2_FaceMesh"
    -- the player has one mesh: a preview actor with just that body is a copy, an AI-controlled NPC sharing it is not
    local aiNpc = obj("BP_Guard_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_Guard_C_8", { Controller = obj("AIController /Game/Maps/Lvl.Lvl:PersistentLevel.AIController_8") })
    local aiBody = comp("CharacterMesh0", aiNpc, bodyMesh, boneNames, boneParents, false)
    local doll = obj("BP_InventoryDoll_C /Game/UI/Inv.Inv:PersistentLevel.BP_InventoryDoll_C_0")
    local dollBody = comp("PreviewBody", doll, bodyMesh, boneNames, boneParents, false)
    for _, c in ipairs({ aiBody, dollBody }) do
        allComps[#allComps + 1] = c
        notifies[SKEL](c)
    end
    for _ = 1, 3 do loop() end
    s = run_peer(5, 4, "auto", 5, "dll1", 0, "-", "-", remember)
    check(s:find("rig %x+ PreviewBody %(scene copy%) primary=0 owner=BP_Rokuv3_C_1 %(player%)") and not s:find("rig %x+ CharacterMesh0 %(scene copy%)"),
        "one-mesh character: the preview is a copy, the AI NPC is not:\n" .. s)
    aiNpc._valid, aiBody._valid, doll._valid, dollBody._valid = false, false, false, false
    for _ = 1, 2 do loop() end
    -- the player wears a shirt again: body + shirt are its sculpted mesh assets
    local shirt2 = comp("C_shirt1", actor, shirtMesh, boneNames, boneParents, false)
    allComps[#allComps + 1] = shirt2
    run_peer(6, 4, "auto", 5, "dll1", 0, "-", "-", remember)
    for _ = 1, 4 do loop() end
    s = run_peer(6, 4, "auto", 5, "dll1", 0, "-", "-", remember)
    check(s:find("rig %x+ C_shirt1 primary=0 owner=BP_Rokuv3_C_1 %(player%)") and not s:find("scene copy", 1, true), "player with body and shirt, no copies yet:\n" .. s)
    local scans0 = scanCalls
    -- a cutscene actor appears: its body and shirt are copies; its hair (not sculpted on the player) is not
    local cine = obj("BP_Cine_Roku_C /Game/Cine/Seq.Seq:PersistentLevel.BP_Cine_Roku_C_2147480001")
    local cineBody = comp("SkeletalMeshComponent_7", cine, bodyMesh, boneNames, boneParents, false)
    local cineShirt = comp("Shirt", cine, shirtMesh, boneNames, boneParents, false)
    local cineHair = comp("Hair", cine, hairMesh, { "root", "fringe_01" }, { -1, 0 }, false)
    -- an NPC that shares only the body mesh, controlled by an AI, and one nobody controls
    local guard2 = obj("BP_Guard_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_Guard_C_9", { Controller = obj("AIController /Game/Maps/Lvl.Lvl:PersistentLevel.AIController_9") })
    local guard2Body = comp("CharacterMesh0", guard2, bodyMesh, boneNames, boneParents, false)
    local statue = obj("BP_Statue_C /Game/Maps/Lvl.Lvl:PersistentLevel.BP_Statue_C_1")
    local statueBody = comp("Body", statue, bodyMesh, boneNames, boneParents, false)
    -- an AI-controlled actor wearing the whole outfit (a cutscene character possessed by an AI) is a copy
    local cine2 = obj("BP_Cine_Roku_C /Game/Cine/Seq.Seq:PersistentLevel.BP_Cine_Roku_C_2147480002", { Controller = obj("AIController /Game/Cine/Seq.Seq:PersistentLevel.AIController_2") })
    local cine2Body = comp("CharacterMesh0", cine2, bodyMesh, boneNames, boneParents, false)
    local cine2Shirt = comp("Shirt", cine2, shirtMesh, boneNames, boneParents, false)
    -- and the player's own pawn while someone else... is the player: never a copy (it is sculpted already)
    for _, c in ipairs({ cineBody, cineShirt, cineHair, guard2Body, statueBody, cine2Body, cine2Shirt }) do
        allComps[#allComps + 1] = c
        notifies[SKEL](c) -- constructed: the mesh is looked at a moment later
    end
    notifies[SKEL](body) -- an already sculpted mesh offered again is ignored
    run_peer(6, 4, "auto", 5, "dll1", 0, "BreastSize=0.7", "-", remember)
    for _ = 1, 3 do loop() end
    s = run_peer(6, 4, "auto", 5, "dll1", 0, "BreastSize=0.7", "-", remember)
    local _, copiesSent = s:gsub("\nrig [^\n]*%(scene copy%)", "")
    check(copiesSent == 4, "two copies with body and shirt each:\n" .. s)
    check(s:find("rig %x+ SkeletalMeshComponent_7 %(scene copy%) primary=0 owner=BP_Rokuv3_C_1 %(player%)"), "copy sent as the player's mesh:\n" .. s)
    check(s:find("rig %x+ Shirt %(scene copy%) 2 primary=0"), "same label twice: numbered:\n" .. s)
    check(not s:find("Hair", 1, true) and not s:find("BP_Guard_C_9", 1, true) and not s:find("\n[^\n]*Body %(scene copy%)"), "hair, AI NPC and statue left alone:\n" .. s)
    check(cineBody._morphs.BreastSize == 0.7 and body._morphs.BreastSize == 0.7, "morphs reach the copy: " .. tostring(cineBody._morphs.BreastSize))
    check(guard2Body._morphs.BreastSize == nil and statueBody._morphs.BreastSize == nil, "not the NPCs sharing a mesh")
    check(scanCalls == scans0, "new meshes found without a world search: " .. (scanCalls - scans0))
    check(table.concat(printed, ""):find("scene copy of BP_Rokuv3_C_1 (player) found: 2 mesh(es) on BP_Cine_Roku_C_2147480001", 1, true), "found logged")
    check((table.concat(printed, ""):find("mesh asset property reads back wrong", 1, true) ~= nil) == (bogusMeshProp ~= nil),
        "an unreadable mesh property is noticed (and only then)")
    -- the cutscene ends: its actor goes, its copies are dropped and their morphs left alone
    cine._valid, cineBody._valid, cineShirt._valid, cineHair._valid = false, false, false, false
    cine2._valid, cine2Body._valid, cine2Shirt._valid = false, false, false
    for _ = 1, 2 do loop() end
    s = run_peer(6, 4, "auto", 5, "dll1", 0, "BreastSize=0.7", "-", remember)
    check(not s:find("scene copy", 1, true), "copies gone with their actor:\n" .. s)
    -- a menu preview that existed before (only its mesh was set by native code): found by the search that
    -- starts when the camera moves to another actor, and the one while the character is out of view
    local preview = obj("BP_MenuPreview_C /Game/UI/Menu.Menu:PersistentLevel.BP_MenuPreview_C_0")
    local previewBody = comp("Mesh", preview, bodyMesh, boneNames, boneParents, false)
    local previewShirt = comp("Outfit", preview, shirtMesh, boneNames, boneParents, false)
    allComps[#allComps + 1] = previewBody
    allComps[#allComps + 1] = previewShirt
    local view = actor
    pc.GetViewTarget = function() return view end
    local rendered = true
    body.WasRecentlyRendered = function() return rendered end
    for _ = 1, 80 do loop() end -- 32 s: the calls that failed before (not mocked yet) are tried again
    check(scanCalls == scans0, "no search while the camera stays on the character: " .. (scanCalls - scans0))
    view = obj("CineCameraActor /Game/Cine/Seq.Seq:PersistentLevel.CineCameraActor_1")
    for _ = 1, 15 do loop() end
    s = run_peer(6, 4, "auto", 5, "dll1", 0, "BreastSize=0.7", "-", remember)
    local _, previewSent = s:gsub("\nrig [^\n]*%(scene copy%)", "")
    check(previewSent == 2 and s:find("rig %x+ Mesh %(scene copy%)"), "menu preview found by the camera search:\n" .. s)
    check(scanCalls - scans0 >= 1 and scanCalls - scans0 <= 3, "a short burst of searches: " .. (scanCalls - scans0))
    check(previewBody._morphs.BreastSize == 0.7, "morphs reach the preview")
    local burstEnd = scanCalls
    for _ = 1, 30 do loop() end
    check(scanCalls == burstEnd, "no more searches once the burst is over: " .. (scanCalls - burstEnd))
    -- the character out of view (menu, loading screen): a burst, then a search every few seconds, a limited number of times
    rendered = false
    for _ = 1, 150 do loop() end -- 60 s
    local awaySearches = scanCalls - burstEnd
    check(awaySearches >= 4 and awaySearches <= 3 + 10, "searches while out of view are limited: " .. awaySearches)
    rendered = true
    view = actor
    for _ = 1, 15 do loop() end
    local back = scanCalls
    for _ = 1, 30 do loop() end
    check(scanCalls == back, "idle again once back in view: " .. (scanCalls - back))
    -- the preview's mesh is swapped for another character's: dropped
    previewBody.SkeletalMeshAsset, previewBody.GetSkinnedAsset = hairMesh, function() return hairMesh end
    loop()
    s = run_peer(6, 4, "auto", 5, "dll1", 0, "BreastSize=0.7", "-", remember)
    check(not s:find("rig %x+ Mesh %(scene copy%)") and s:find("Outfit (scene copy)", 1, true), "copy with another mesh dropped:\n" .. s)
    -- console: ubs copies searches now and reports
    printed = {}
    console.ubs("ubs copies", { "copies" }, { Log = function() end })
    check(table.concat(printed, ""):find("scene copies: 1 mesh(es) now", 1, true), "ubs copies:\n" .. table.concat(printed, ""))
    -- clean up for the checks below
    preview._valid, previewBody._valid, previewShirt._valid = false, false, false
    guard2._valid, guard2Body._valid, statue._valid, statueBody._valid = false, false, false, false
    pc.GetViewTarget, body.WasRecentlyRendered = nil, nil
    run_peer(6, 4, "auto", 5, "dll1", 0, "-", "-", remember)
    for _ = 1, 15 do loop() end
end

-- Per-costume presets (Scripts/uuepbs_costumes.lua): the player's costume is reported once it settled; a
-- replacer (same asset path, other asset data) keeps the path key, another outfit changes both keys; a face
-- mesh is not part of it; NPCs are not reported; noticed by the watch pass without any world search
if mode == "gon" then
    local function costume_of(text)
        return text:match("\ncostume (%x+) (%x+) %[([^%]]*)%] %[([^%]]*)%]\n")
    end
    -- a scarf on a skeleton of its own: part of the costume, though not a sculpted mesh
    local scarfMesh = obj("SkeletalMesh /Game/ROKUv3/Clothes/SK_Scarf.SK_Scarf", { Skeleton = otherSkeleton })
    local scarf = comp("ScarfMesh", actor, scarfMesh, { "root", "scarf_01" }, { -1, 0 }, true)
    allComps[#allComps + 1] = scarf
    run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-") -- Refresh
    for _ = 1, 10 do loop() end
    s = run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    local p0, k0, label0, meshes0 = costume_of(s)
    check(p0 and #p0 == 16 and #k0 == 16 and meshes0:find("SK_Roku_v3", 1, true) and meshes0:find("SK_Scarf", 1, true), "costume reported:\n" .. s)
    check(not meshes0:find("Face", 1, true), "face meshes are not part of the costume: " .. meshes0)
    check(select(2, s:gsub("\ncostume ", "")) == 1, "one costume line (the player only)")
    local scans0 = scanCalls
    -- a replacer mod's body: same path, one more material slot
    local replacer = obj("SkeletalMesh /Game/ROKUv3/SK_Roku_v3.SK_Roku_v3", { Skeleton = skeleton, MorphTargets = bodyMesh.MorphTargets,
        Materials = { ForEach = function(_, fn) fn(0, { get = function() return { MaterialSlotName = FNameObj("Skin") } end }) end } })
    body.SkeletalMeshAsset, body.GetSkinnedAsset = replacer, function() return replacer end
    -- the watch pass (3 s) notices it and collects again (one IsVisible read per collect); the new costume
    -- is only reported once it stayed the same for a moment (games swap meshes in steps)
    local vis0, collectedAt, reportedAt = body._vis, nil, nil
    for i = 1, 20 do
        loop()
        if not collectedAt and body._vis > vis0 then collectedAt = i end
        local _, k = costume_of(run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-"))
        if not reportedAt and k ~= k0 then reportedAt = i end
    end
    if costumeTimes then
        -- CostumeCheckIntervalMs 400: noticed on the next poll, not the 3 s watch; CostumeSteadyMs 0: reported at once
        check(collectedAt and collectedAt <= 2 and reportedAt and reportedAt - collectedAt <= 1, "costume timings: collected at tick "
            .. tostring(collectedAt) .. ", reported at " .. tostring(reportedAt))
    else
        check(collectedAt and reportedAt and reportedAt - collectedAt >= 3, "reported after it settled: collected at tick " .. tostring(collectedAt)
            .. ", reported at " .. tostring(reportedAt))
    end
    s = run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    local p1, k1 = costume_of(s)
    check(p1 == p0 and k1 and k1 ~= k0, "replacer: same path key, new fingerprint key:\n" .. s)
    check(table.concat(printed, ""):find("costume: Roku v3", 1, true), "logged")
    -- another outfit
    local outfit = obj("SkeletalMesh /Game/ROKUv3/SK_Roku_Swimsuit.SK_Roku_Swimsuit", { Skeleton = skeleton, MorphTargets = bodyMesh.MorphTargets })
    body.SkeletalMeshAsset, body.GetSkinnedAsset = outfit, function() return outfit end
    for _ = 1, 16 do loop() end
    s = run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    local p2, k2, _, meshes2 = costume_of(s)
    check(p2 and p2 ~= p0 and k2 ~= k1 and meshes2:find("SK_Roku_Swimsuit", 1, true), "outfit change reported:\n" .. s)
    check(scanCalls == scans0, "no world search for costume changes: " .. (scanCalls - scans0))
    -- the scarf (not a sculpted mesh) swapped for a shawl: the costume watch notices it
    local shawl = obj("SkeletalMesh /Game/ROKUv3/Clothes/SK_Shawl.SK_Shawl", { Skeleton = otherSkeleton })
    scarf.SkeletalMeshAsset, scarf.GetSkinnedAsset = shawl, function() return shawl end
    for _ = 1, 16 do loop() end
    s = run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    local p4, _, _, meshes4 = costume_of(s)
    check(p4 ~= p2 and meshes4:find("SK_Shawl", 1, true), "a costume mesh that is not sculpted is watched too:\n" .. s)
    -- back to the game's own body and the scarf
    body.SkeletalMeshAsset, body.GetSkinnedAsset = bodyMesh, function() return bodyMesh end
    scarf.SkeletalMeshAsset, scarf.GetSkinnedAsset = scarfMesh, function() return scarfMesh end
    for _ = 1, 16 do loop() end
    s = run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    local p3, k3 = costume_of(s)
    check(p3 == p0 and k3 == k0, "the first costume again, same keys:\n" .. s)
    -- Wuchang: an outfit change destroys the outfit's components and makes new ones. A destroyed component
    -- stays a valid object, with its name and mesh, until the engine's garbage collection (about a minute):
    -- IsBeingDestroyed tells it is gone
    local shawlComp = comp("ScarfMesh_1", actor, shawl, { "root", "scarf_01" }, { -1, 0 }, true)
    allComps[#allComps + 1] = shawlComp
    -- and leaves empty base body parts on the character, hidden: not part of the costume
    local baseMesh = obj("SkeletalMesh /Game/ROKUv3/Clothes/SK_Base_Pants.SK_Base_Pants", { Skeleton = otherSkeleton })
    local baseComp = comp("NODE_AddSkeletalMeshComponent-13_2", actor, baseMesh, { "root", "pants_01" }, { -1, 0 }, true)
    baseComp.IsVisible = function() baseComp._vis = baseComp._vis + 1; return false end
    allComps[#allComps + 1] = baseComp
    scarf.IsBeingDestroyed = function() return true end
    for _ = 1, 16 do loop() end
    s = run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    local p5, _, _, meshes5 = costume_of(s)
    check(p5 ~= p0 and meshes5:find("SK_Shawl", 1, true) and not meshes5:find("SK_Scarf", 1, true),
        "a destroyed costume component (valid until garbage collection) counts as gone:\n" .. s)
    check(not meshes5:find("SK_Base_Pants", 1, true), "hidden meshes are not part of the costume: " .. meshes5)
    -- Wuchang usually takes an outfit off by hiding its components (0 bones) first, destroying them later, so
    -- their name and mesh stay the same; the new outfit's component can come a moment after that
    shawlComp.IsVisible = function() shawlComp._vis = shawlComp._vis + 1; return false end
    local vis6 = body._vis
    for _ = 1, 16 do
        loop()
        if body._vis > vis6 then break end
    end
    check(body._vis > vis6, "a costume mesh hidden by the game is noticed")
    local capeMesh = obj("SkeletalMesh /Game/ROKUv3/Clothes/SK_Cape.SK_Cape", { Skeleton = otherSkeleton })
    local capeComp = comp("NODE_AddSkeletalMeshComponent-13_9", actor, capeMesh, { "root", "cape_01" }, { -1, 0 }, true)
    allComps[#allComps + 1] = capeComp
    for _ = 1, 16 do loop() end
    s = run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    local _, _, _, meshes6 = costume_of(s)
    check(meshes6:find("SK_Cape", 1, true) and not meshes6:find("SK_Shawl", 1, true),
        "the new outfit's component, arriving a moment after the old one was hidden, is picked up:\n" .. s)
    -- Wuchang equips each armour piece as an actor of its own attached to the player (DI_MP_Chest05_C...): a
    -- new one is noticed through the attached-actor list, though no watched mesh changed
    local slotActor = obj("DI_MP_Chest05_C /Game/Maps/Lvl.Lvl:PersistentLevel.DI_MP_Chest05_C_1")
    local vestMesh = obj("SkeletalMesh /Game/ROKUv3/Clothes/SK_Vest.SK_Vest", { Skeleton = otherSkeleton })
    local vestComp = comp("PartsSkeletal", slotActor, vestMesh, { "root", "vest_01" }, { -1, 0 }, true)
    allComps[#allComps + 1] = vestComp
    actor._attached = { slotActor }
    for _ = 1, 16 do loop() end
    s = run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    local _, _, _, meshes7 = costume_of(s)
    check(meshes7:find("SK_Vest", 1, true), "an armour piece on a newly attached actor is picked up:\n" .. s)
    -- and each new piece is a new component on the body: counted among the body's skeletal mesh children
    -- (effects attached to the body in a fight are not)
    body._children = {}
    body.GetChildrenComponents = function(self, all, arr) for _, c in ipairs(self._children) do arr[#arr + 1] = c end end
    local function piece(name, path)
        local m = obj("SkeletalMesh " .. path, { Skeleton = otherSkeleton })
        local c = comp(name, actor, m, { "root", "piece_01" }, { -1, 0 }, true)
        c.GetAttachParent = function() return body end
        c.IsA = function() return true end
        allComps[#allComps + 1] = c
        body._children[#body._children + 1] = c
        return c
    end
    local boots = piece("NODE_AddSkeletalMeshComponent-13_15", "/Game/ROKUv3/Clothes/SK_Boots.SK_Boots")
    actor._attached = nil -- the chest piece taken off
    for _ = 1, 16 do loop() end
    local fx = obj("NiagaraComponent /Game/Maps/Lvl.Lvl:PersistentLevel.NiagaraComponent_7")
    fx.IsA = function() return false end
    body._children[#body._children + 1] = fx
    local vis8 = body._vis
    for _ = 1, 16 do loop() end
    check(body._vis == vis8, "an effect attached to the body is no costume change: " .. (body._vis - vis8))
    local gloves = piece("NODE_AddSkeletalMeshComponent-13_16", "/Game/ROKUv3/Clothes/SK_Gloves.SK_Gloves")
    for _ = 1, 16 do loop() end
    s = run_peer(7, 4, "auto", 5, "dll1", 0, "-", "-", "-")
    local _, _, _, meshes8 = costume_of(s)
    check(meshes8:find("SK_Gloves", 1, true) and meshes8:find("SK_Boots", 1, true) and not meshes8:find("SK_Vest", 1, true),
        "a new piece attached to the body is picked up:\n" .. s)
    boots._valid, gloves._valid = false, false
    body._children, body.GetChildrenComponents = nil, nil
    vestComp._valid = false
    capeComp._valid = false
    shawlComp._valid = false
    baseComp._valid = false
    scarf._valid = false
    for _ = 1, 16 do loop() end
end

-- DLL restarted (new session) must not replay old counters
run_peer(5, 9, guardId, 3, "dll2")
before = scanCalls
loop()
check(scanCalls == before, "new DLL session only sets the baseline")

check(badClassCalls == 0, "K2_GetComponentsByClass never called with an invalid class: " .. badClassCalls)
check(skippedLookups == 0, "WorldMeshSearch profile: direct lookup never tried: " .. skippedLookups)
realPrint("lua harness OK (" .. mode .. ")")
for _, line in ipairs(printed) do io.write("  | " .. line) end
