-- Open-world test project: terrain, scatter and cells are all in world/. This script runs the HUD
-- (ui/hud.rml), the pause menu (ui/menu.rml, Esc), saving (docs topics "ui" and "save"), and the game on top of
-- the engine's combat (docs topic "combat"): the wanted level and police (scripts/wanted.luau), missions
-- (scripts/mission.luau runs those in scripts/missions/), dying ("WASTED") and being arrested ("BUSTED").
-- Multiplayer (docs topic "multiplayer"): PLAYER is this engine's own player (net.player()); the wanted level and
-- missions run on the host only.

local CAR = "player_car"
local PLAYER = "player" -- this engine's player: "player", or "player_2"... after joining a session (see update)
local RESPAWN = { 0, 0, 8 } -- where the player wakes up after dying or an arrest (y: above the ground)

-- The test guns (tools/blender/make_test_assets.py): the engine's built-in weapons, with models.
combat.define("pistol", { model = "assets/pistol.glb" })
combat.define("smg", { model = "assets/pistol.glb" })
combat.define("rifle", { model = "assets/rifle.glb" })
combat.define("shotgun", { model = "assets/rifle.glb" })
combat.define("bat", { model = "assets/bat.glb" })
-- What the NPCs carry: weaker than the player's, or a fight is over in two seconds. Dropped, they become the
-- player's kind (`drops`), so taking one adds rounds to the player's own gun.
combat.define("street_pistol", { damage = 12, rate = 3, mag = 12, reload = 1.6, range = 100, spread = 3,
    aim_spread = 1, impulse = 6, falloff = 25, noise = 80, model = "assets/pistol.glb", drops = "pistol" })
combat.define("street_smg", { damage = 7, rate = 9, mag = 30, reload = 2, range = 80, spread = 5, aim_spread = 2,
    automatic = true, impulse = 5, falloff = 20, noise = 80, pitch = 1.15, volume = 0.8, model = "assets/pistol.glb",
    drops = "smg" })
combat.define("police_pistol", { damage = 10, rate = 3, mag = 15, reload = 1.5, range = 110, spread = 2.5,
    aim_spread = 0.8, impulse = 6, falloff = 30, noise = 80, model = "assets/pistol.glb", drops = "pistol" })
combat.define("street_bat", { melee = true, swing_clip = "swing", clip = "guard", reload_clip = "", damage = 16,
    rate = 0.8, impulse = 30, reach = 1.6, range = 1.6, arc = 90, hit_at = 0.38, noise = 20, sound = "#impact",
    pitch = 0.9, volume = 0.9, recoil = 0, model = "assets/bat.glb", drops = "bat" })

local wanted = require("scripts/wanted")
local mission = require("scripts/mission")
game = { wanted = wanted, mission = mission } -- for `run` from the MCP: game.mission.status(), game.wanted.level

ui.model("hud", {
    clock = "", weather = "", health = 100, armor = 0,
    prompt = "", driving = false, speed = 0, gear = "N", rpm = 0,
    map_size = 0, map_left = 0, map_top = 0, heading = 0,
    aiming = false, weapon = "", ammo = "", weapons = "",
    stars = 0, stars_flash = false,
    objective = "", target_dist = "", blip = false, blip_left = 0, blip_top = 0, blip_edge = false,
    big = "", sub = "",
})
local hud = ui.open("ui/hud.rml")

local menu
local function resume()
    ui.hide(menu)
    engine.pause(false)
end

local function clockText(t)
    t = t % 24
    return string.format("%02d:%02d", math.floor(t), math.floor((t % 1) * 60))
end

-- Health is the engine's (the player's `health` prop; bullets take it in engine/combat): hard landings and car hits
-- take some too, and it comes back slowly (the prop's regen). Travelled: meters walked or driven. Both are saved.
local fallSpeed = 0
local lastSlot, listFor = nil, 0
local travelled, lastPos = 0, nil

local function hurt(amount, cause)
    if amount > 0 then combat.damage(PLAYER, amount, { cause = cause }) end
end

-- Big centered text ("WASTED", "MISSION PASSED") for a few seconds.
local bigFor = 0
local function show(big, sub, seconds)
    ui.set("hud", { big = big or "", sub = sub or "" })
    bigFor = seconds or 3
end

mission.init(wanted, show)

-- Dead or arrested: a few seconds, then back on your feet at RESPAWN with full health and no stars.
local respawnIn = nil
local function respawn()
    respawnIn = nil
    combat.revive(PLAYER)
    world.set(PLAYER, { pos = RESPAWN, rot = { 0, 0, 0 } })
    if not combat.state(PLAYER).weapon then
        world.set(PLAYER, { weapon = { type = "pistol", ammo = 60, carried = { "fists" }, slot = 1 } })
    end
    wanted.reset()
end

wanted.busted = function(officer)
    if respawnIn then return end
    show("BUSTED", "", 4)
    mission.fail("You were arrested.")
    respawnIn = 4
    character.control(PLAYER, {}) -- stand still
end

function on_cutscene(ev)
    mission.on_cutscene(ev)
end

function on_combat(ev)
    wanted.on_combat(ev)
    -- The view kicks a little with each of the player's shots, and more when they are hit.
    if ev.name == PLAYER and ev.event == "fire" then camera.shake(0.07, 0.12, 20) end
    if ev.name == PLAYER and ev.event == "damage" then camera.shake(math.min(0.5, ev.amount / 50), 0.35, 14) end
    if ev.event == "death" and ev.name == PLAYER and not respawnIn then
        show("WASTED", "", 4)
        mission.fail("You died.")
        respawnIn = 5
    end
end

function on_save()
    local s = combat.state(PLAYER)
    return {health = s.health, travelled = travelled, missions_done = mission.done}
end

function on_load(data)
    combat.revive(PLAYER)
    if data.health then world.set(PLAYER, {health = {value = data.health}}) end
    travelled = data.travelled or 0
    mission.done = data.missions_done or {}
    wanted.reset()
    mission.reset()
end

-- Knocked down (the engine turns characters into ragdolls when a car hits them or they fall hard): it hurts.
function on_ragdoll(ev)
    if ev.name ~= PLAYER or ev.event ~= "start" then return end
    fallSpeed = 0 -- the ragdoll takes the landing; don't count it again when the player gets up
    if ev.cause == "struck" then
        hurt(math.min(80, ev.speed * 6), "struck")
    elseif ev.cause == "fall" then
        hurt(45, "fall")
    end
end

local function distanceText(m)
    return m < 1000 and string.format("%d m", math.floor(m)) or string.format("%.1f km", m / 1000)
end

ui.model("menu", {
    note = "",
    travelled = "0 m",
    save_game = function()
        local ok, info = pcall(save.write, "quick", {label = "openworld"})
        ui.set("menu", {note = ok and string.format("Saved (%.1f KB)", info.bytes / 1024) or tostring(info)})
    end,
    load_game = function()
        local ok, err = pcall(save.load, "quick")
        if not ok then ui.set("menu", {note = string.find(tostring(err), "no save") and "No save yet" or tostring(err)}) end
    end,
    volume = audio.settings().volume or 1,
    time = render.env().time or 12,
    clock = clockText(render.env().time or 12),
    resume = resume,
    quit = function() engine.quit() end,
    -- data-event-change passes ev.value: the slider's new value, as text.
    set_volume = function(v) audio.settings({volume = tonumber(v)}) end,
    set_time = function(v)
        local t = tonumber(v)
        render.env({time = t})
        ui.set("menu", {clock = clockText(t)})
    end,
})
menu = ui.open("ui/menu.rml", {show = false, modal = true})
ui.on(menu, "body", "keydown", function(ev)
    if ev.key == "escape" then resume() end
end)

local function openMenu()
    local t = render.env().time or 12
    ui.set("menu", {volume = audio.settings().volume or 1, time = t, clock = clockText(t), note = "",
                    travelled = distanceText(travelled)})
    ui.show(menu)
    engine.pause(true)
end


local function dist(a, b)
    local dx, dy, dz = a[1] - b[1], a[2] - b[2], a[3] - b[3]
    return math.sqrt(dx * dx + dy * dy + dz * dz)
end

-- The animation graph (anims/humanoid.json): Q / pad LB dives forward (a roll with root motion), and pedestrians
-- strolling past the player now and then look at them and wave.
input.bind("dive", { "key:q", "pad:leftshoulder" })
local greeted = {}   -- name -> time of their last greeting
local waving = {}    -- name -> seconds left
local greetCheck = 0
local animClock = 0
local function updateAnimation(dt, driving)
    animClock += dt
    if input.pressed("dive") and not driving then
        local me = character.state(PLAYER)
        if me and me.grounded and not me.swimming then anim.trigger(PLAYER, "dive") end
    end
    for name, left in pairs(waving) do
        left -= dt
        if left <= 0 or not world.pos(name) then
            if world.pos(name) then
                anim.set(name, "wave", false)
                anim.look_at(name, nil)
            end
            waving[name] = nil
        else
            waving[name] = left
        end
    end
    greetCheck -= dt
    if greetCheck > 0 or driving or wanted.level > 0 then return end
    greetCheck = 0.5
    local now = animClock
    for _, n in ai.nearby(PLAYER, 6) do
        if not n.player and not n.dead and string.sub(n.name, 1, 10) == "townsfolk_" and not waving[n.name]
            and now - (greeted[n.name] or -1e9) > 40 then
            local s = ai.state(n.name)
            if s and s.action == "stroll" and math.random() < 0.35 then
                greeted[n.name] = now
                waving[n.name] = 2.4
                anim.look_at(n.name, PLAYER)
                anim.set(n.name, "wave", true)
            end
            break -- one at a time
        end
    end
end

-- Aiming opens the lens a little: autofocus sits on the crosshair (the screen centre), so the target stays sharp
-- and what is far in front or behind it softens (docs topic "lighting", depth of field).
local aimLens = false
local function updateLens(aiming)
    if aiming == aimLens then return end
    aimLens = aiming
    world.set("camera", {camera = {aperture = aiming and 2.8 or 0, focus = 0}})
end

function on_net(ev)
    if ev.event == "joined" and ev.player ~= net.player() then show("", ev.player .. " joined", 3)
    elseif ev.event == "joined" then show("", "joined the session", 3)
    elseif ev.event == "left" then show("", ev.player .. " left", 3)
    elseif ev.event == "disconnected" then show("", "disconnected", 3) end
end

function update(dt)
    PLAYER = net.player()
    if input.pressed("menu") then
        openMenu()
        return
    end

    local env = render.env()
    local values = {clock = clockText(env.time or 12), weather = env.weather or ""}

    local me = character.state(PLAYER)
    if me and not me.vehicle then -- (in a car it reports the car instead)
        if not me.grounded and not me.swimming then
            fallSpeed = math.max(fallSpeed, -(me.velocity[2] or 0))
        elseif fallSpeed > 0 then
            if fallSpeed > 9 then hurt((fallSpeed - 9) * 12, "fall") end
            fallSpeed = 0
        end
    end
    local cs = combat.state(PLAYER)
    updateLens(cs.aiming == true and not (me and me.vehicle))
    values.health = math.floor((cs.health or 0) / (cs.max or 100) * 100 + 0.5)
    values.armor = math.floor(cs.armor or 0)
    values.weapon = cs.weapon or ""
    values.ammo = not cs.weapon and "" or cs.melee and "" or cs.reloading and "reloading"
        or cs.ammo < 0 and tostring(cs.mag) or string.format("%d / %d", cs.mag, cs.ammo)
    -- The weapon list shows for 2 s after a switch: "fists  [pistol]  smg".
    if cs.weapons and cs.slot ~= lastSlot then
        lastSlot = cs.slot
        listFor = lastSlot and 2 or 0
    end
    listFor = math.max(0, listFor - dt)
    local names = {}
    for i, w in cs.weapons or {} do
        table.insert(names, i == cs.slot and ("[" .. w.type .. "]") or w.type)
    end
    values.weapons = listFor > 0 and table.concat(names, "   ") or ""
    values.aiming = cs.aiming == true and not cs.dead

    if respawnIn then
        respawnIn -= dt
        if respawnIn <= 0 then respawn() end
    end
    if net.role() ~= "client" then -- the host runs the game rules for everyone
        wanted.update(dt)
        mission.update(dt)
    end
    values.stars, values.stars_flash = wanted.hud()
    values.objective = mission.objective
    if bigFor > 0 then
        bigFor -= dt
        if bigFor <= 0 then values.big, values.sub = "", "" end
    end

    local car = vehicle.state(CAR)
    local driving = car ~= nil and car.driver == "player"
    updateAnimation(dt, driving)
    values.driving = driving
    values.prompt = ""
    if driving then
        values.speed = math.floor(math.abs(car.speed) * 3.6 + 0.5)
        values.gear = car.gear < 0 and "R" or car.gear == 0 and "N" or tostring(car.gear)
        values.rpm = math.floor(math.min(100, (car.rpm or 0) / 70))
    elseif car then
        local p, c = world.pos("player"), world.pos(CAR)
        if p and c and dist(p, c) < 5 then values.prompt = "Drive" end
    end
    -- Minimap: the "#map" image (the whole terrain) slid under a 230dp window showing 320 m around the player.
    local map = ui.map()
    local who = driving and CAR or "player"
    local p, props = world.pos(who), world.get(who)
    if p and lastPos then
        local step = dist(p, lastPos)
        if step < 20 then travelled += step end -- a bigger jump is a teleport or a load
    end
    lastPos = p
    if map and p and props then
        local s = 230 / 320 -- dp per meter
        values.map_size = map.size * s
        values.map_left = 115 - (p[1] - map.x) * s
        values.map_top = 115 - (p[3] - map.z) * s
        values.heading = -(props.rot and props.rot[2] or 0)
    end
    -- The mission's blip on the minimap (pinned to the edge when it is further than the map shows) and distance.
    local t = mission.target
    values.blip, values.target_dist = false, ""
    if t and p then
        local s = 230 / 320
        local dx, dz = t[1] - p[1], t[2] - p[3]
        local d = math.sqrt(dx * dx + dz * dz)
        local r = math.min(d * s, 105)
        values.blip = true
        values.blip_edge = d * s > 105
        values.blip_left = 115 + (d > 0.01 and dx / d * r or 0)
        values.blip_top = 115 + (d > 0.01 and dz / d * r or 0)
        values.target_dist = distanceText(d)
    end
    ui.set("hud", values)
end
