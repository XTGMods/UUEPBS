-- UUEPBS - mesh overlay prototype (Scripts/uuepbs_meshview.lua) against a mocked engine.
--   lua meshview_test.lua ../../../mod/UUEPBS/Scripts
-- Checks: the mview line has the 12 tab-separated fields the DLL's bridge parser reads (core/bridge.cpp,
-- test_bridge.cpp checks the same layout), want / active, nothing sent while the overlay is off or the
-- component is unknown, a failing engine call reported once, the Nanite flag (mesh setting and r.Nanite).
local dir = arg[1] or "../../../mod/UUEPBS/Scripts"
package.path = dir .. "/?.lua;" .. package.path

local failures = 0
local function check(cond, what)
    if not cond then
        failures = failures + 1
        print("FAIL: " .. what)
    end
end

local said = {}
paths = 0
local comp = {
    K2_GetComponentLocation = function() return { X = 10, Y = -20.5, Z = 30.25 } end,
    K2_GetComponentRotation = function() return { Pitch = 1, Yaw = 90, Roll = -2.5 } end,
    K2_GetComponentScale = function() return { X = 1, Y = 1, Z = 1 } end,
}
local pcm = {
    GetCameraLocation = function() return { X = -300, Y = 0, Z = 160 } end,
    GetCameraRotation = function() return { Pitch = -10, Yaw = 45, Roll = 0 } end,
    GetFOVAngle = function() return 90 end,
}
asset = {} -- no NaniteSettings (UE before 5.5)
kismet = { GetConsoleVariableIntValue = function(self, name) return name == "r.Nanite" and cvarNanite or 0 end }
cvarNanite = 1
local M = require("uuepbs_meshview")
M.setup({
    say = function(fmt, ...) said[#said + 1] = string.format(fmt, ...) end,
    address_num = function(o) return o == pcm and 0x6B0 or 0 end,
    controller = function() return { PlayerCameraManager = pcm } end,
    mesh_addr = function() return 0x5A0 end,
    mesh_path = function() paths = paths + 1; return "/Game/W/SK_Jacket.SK_Jacket" end,
    mesh_asset = function() return asset end,
    kismet = function() return kismet end,
    find_comp = function(addr) return addr == 0x2000 and comp or nil end,
})

check(not M.active() and not M.sample() and M.line() == nil, "nothing while the DLL asks for nothing")
M.want("1234")
check(M.active() and not M.sample() and M.line() == nil, "an unknown component sends nothing")
M.want("2000")
check(M.sample() and not M.sample(), "a new sample once, then unchanged")
local line = M.line() or ""
local fields = {}
for f in (line .. "\t"):gmatch("([^\t]*)\t") do
    fields[#fields + 1] = f
end
check(#fields == 12, "mview line has 12 fields (got " .. #fields .. "): " .. line)
check(fields[1] == "mview" and fields[2] == "2000" and fields[3] == "5A0" and fields[4] == "6B0", "addresses in hex: " .. line)
check(fields[5] == "10.0000 -20.5000 30.2500" and fields[6]:match("^1%.0+ 90%.0+ %-2%.5") ~= nil, "location / rotation: " .. line)
check(fields[8] == "-300.0000 0.0000 160.0000" and fields[10] == "90.0000", "camera / fov: " .. line)
check(fields[11] == "/Game/W/SK_Jacket.SK_Jacket", "mesh path: " .. line)
check(fields[12] == "0", "no NaniteSettings: not Nanite: " .. line)
M.sample()
check(paths == 1, "the mesh path is asked once per mesh, not per sample")

-- a Nanite mesh (another asset, so it is looked up again): on while r.Nanite is on
local function nanite_field()
    M.sample()
    local f = {}
    for x in ((M.line() or "") .. "\t"):gmatch("([^\t]*)\t") do
        f[#f + 1] = x
    end
    return f[12]
end
asset = { NaniteSettings = { bEnabled = true } }
local naniteMesh = 0x5B0
M.setup({
    say = function(fmt, ...) said[#said + 1] = string.format(fmt, ...) end,
    address_num = function(o) return o == pcm and 0x6B0 or 0 end,
    controller = function() return { PlayerCameraManager = pcm } end,
    mesh_addr = function() return naniteMesh end,
    mesh_path = function() paths = paths + 1; return "/Game/W/SK_Nanite.SK_Nanite" end,
    mesh_asset = function() return asset end,
    kismet = function() return kismet end,
    find_comp = function(addr) return addr == 0x2000 and comp or nil end,
})
check(nanite_field() == "1", "NaniteSettings.bEnabled with r.Nanite 1: nanite")
asset = { NaniteSettings = { bEnabled = false } }
naniteMesh = 0x5C0
check(nanite_field() == "0", "bEnabled false: not nanite")
asset = { NaniteSettings = { bEnabled = true } }
naniteMesh = 0x5D0
cvarNanite = 0
-- r.Nanite is read every few seconds: wait the cache out
local t0 = os.clock()
while os.clock() - t0 < 3.1 do end
check(nanite_field() == "0", "r.Nanite 0: not nanite (the game draws the fallback mesh)")
asset = { NaniteSettings = setmetatable({}, { __index = function() error("no such property") end }) }
naniteMesh = 0x5E0
check(nanite_field() == "0", "a failing lookup: not nanite")
comp.K2_GetComponentScale = function() error("gone") end
M.want("")
M.want("2000")
check(not M.sample() and not M.sample() and #said == 1, "a failing read is said once")
M.want("")
check(not M.active() and M.line() == nil, "off again")

if failures > 0 then
    print(failures .. " meshview check(s) failed")
    os.exit(1)
end
print("meshview tests passed")
