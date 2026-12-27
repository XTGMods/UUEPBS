-- UUEPBS - mesh overlay prototype (Morphs tab): reports one mesh component and the player camera to the DLL
--
-- The DLL asks for a component with a bridge_out line "mview <address hex>" while its overlay is on. This
-- module then sends, a few times a second, what the engine says about that component and the camera:
--   mview <comp> <mesh asset> <camera manager> <x y z> <pitch yaw roll> <scale x y z> <camera x y z> <camera pitch yaw roll> <fov> <mesh path> <nanite>
-- (the mesh asset's path, "/Game/.../SK_Jacket.SK_Jacket", names it in the sculptor's saved morphs; nanite is 1
-- when the mesh is drawn by Nanite: its NaniteSettings.bEnabled (UE 5.5+) with r.Nanite not 0. The sculptor
-- cannot change such a mesh, so it switches itself off for it until Nanite is off)
-- The DLL looks for the same numbers in those objects' memory (ComponentToWorld, the camera cache's POV)
-- and from then on reads them itself every frame, so these reports only need to be occasional.
-- Nothing here runs while the overlay is off.
local M = {}

local H = {} -- helpers from main.lua: find_comp(address), mesh_addr(comp), mesh_asset(comp), mesh_path(comp), kismet(), controller(), address_num(obj), say(fmt, ...)
local pathOf = { mesh = nil, path = "", nanite = false } -- the last mesh asset's path and Nanite flag (looked up once per mesh, not per sample)
local cvar = { at = -100, nanite = 1 } -- r.Nanite, read every few seconds
local wanted = nil -- component address (number) the DLL asked for
local lastLine = nil
local failures = 0

function M.setup(helpers)
    H = helpers or {}
end

-- From the bridge_out "mview" line ("" or nil: the overlay is off).
function M.want(hex)
    local n = (hex ~= nil and hex ~= "") and tonumber(hex, 16) or nil
    if n == 0 then
        n = nil
    end
    if n ~= wanted then
        wanted = n
        lastLine = nil
        failures = 0
    end
end

function M.active()
    return wanted ~= nil
end

-- Whether the mesh asset asks for Nanite (UE 5.5+ skeletal meshes: NaniteSettings.bEnabled). Older engines have
-- no such property: false.
local function asset_nanite(comp)
    local on = false
    pcall(function()
        local mesh = H.mesh_asset and H.mesh_asset(comp)
        local settings = mesh and mesh.NaniteSettings
        on = settings ~= nil and settings.bEnabled == true
    end)
    return on
end

-- r.Nanite (1 where it cannot be read: the mesh's own setting then decides).
local function nanite_cvar()
    local now = os.clock()
    if now - cvar.at < 3 then
        return cvar.nanite
    end
    cvar.at = now
    pcall(function()
        local kismet = H.kismet and H.kismet()
        if kismet then
            local v = kismet:GetConsoleVariableIntValue("r.Nanite")
            if type(v) == "number" then
                cvar.nanite = v
            end
        end
    end)
    return cvar.nanite
end

local function xyz(v)
    return tonumber(v.X) or 0, tonumber(v.Y) or 0, tonumber(v.Z) or 0
end

local function pyr(r)
    return tonumber(r.Pitch) or 0, tonumber(r.Yaw) or 0, tonumber(r.Roll) or 0
end

-- Takes a new sample; returns true when the line changed.
function M.sample()
    if not wanted then
        return false
    end
    local comp = H.find_comp and H.find_comp(wanted)
    if not comp then
        return false
    end
    local ok, line = pcall(function()
        local x, y, z = xyz(comp:K2_GetComponentLocation())
        local p, yw, r = pyr(comp:K2_GetComponentRotation())
        local sx, sy, sz = xyz(comp:K2_GetComponentScale())
        local mesh = H.mesh_addr and H.mesh_addr(comp) or 0
        if mesh ~= pathOf.mesh then
            pathOf.mesh = mesh
            pathOf.path = (H.mesh_path and H.mesh_path(comp) or ""):gsub("[\t\r\n]", " ")
            pathOf.nanite = asset_nanite(comp)
        end
        local nanite = pathOf.nanite and nanite_cvar() ~= 0
        local pc = H.controller and H.controller()
        local pcm = pc and pc.PlayerCameraManager
        local pcmAddr = pcm and H.address_num and H.address_num(pcm) or 0
        local cx, cy, cz, cp, cyw, cr, fov = 0, 0, 0, 0, 0, 0, 90
        if pcmAddr and pcmAddr ~= 0 then
            cx, cy, cz = xyz(pcm:GetCameraLocation())
            cp, cyw, cr = pyr(pcm:GetCameraRotation())
            fov = tonumber(pcm:GetFOVAngle()) or 90
        end
        return string.format("mview\t%X\t%X\t%X\t%.4f %.4f %.4f\t%.5f %.5f %.5f\t%.6f %.6f %.6f\t%.4f %.4f %.4f\t%.5f %.5f %.5f\t%.4f\t%s\t%s", wanted,
            mesh or 0, pcmAddr or 0, x, y, z, p, yw, r, sx, sy, sz, cx, cy, cz, cp, cyw, cr, fov, pathOf.path, nanite and "1" or "0")
    end)
    if not ok then
        failures = failures + 1
        if failures == 1 and H.say then
            H.say("mesh overlay: could not read the component or the camera: %s", tostring(line))
        end
        return false
    end
    failures = 0
    if line ~= lastLine then
        lastLine = line
        return true
    end
    return false
end

-- The bridge_in line, nil while the overlay is off or nothing was read yet.
function M.line()
    return wanted and lastLine or nil
end

return M
