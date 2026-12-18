-- Wanted level (0-5 stars) and the police who come with it. main.luau calls wanted.update(dt) every frame and
-- wanted.on_combat(ev) for each combat event. Brains read the global wanted_level (ai/brains/police.luau).
--
-- Crimes count only with a witness (a pedestrian or officer within earshot) or against the police:
--   shooting: 1 star; hurting someone: 2; killing: +1 (at least 2); hurting an officer: 3; killing one: +1 (at least 3).
-- Officers spawn on foot 45-70 m away (2 per star). From two stars, police cars with two officers come too, from a
-- road 100-170 m away: the engine drives them (vehicle.pursue: "block" cuts in front at two stars, "ram" from
-- three). When they catch up (the player on foot within 18 m, or stopped in a car) or get stuck, the officers get
-- out and fight on foot; if the player drives off again they get back in. The stars go after enough time with no
-- officer seeing the player (more stars, longer); they flash meanwhile. In a car or out, the rule is the same.
local W = {}

local COPS = { [0] = 0, 2, 3, 5, 6, 8 } -- officers in all, in cars or on foot
local CARS = { [0] = 0, 0, 1, 2, 2, 3 }
local LOSE_AFTER = { [0] = 0, 12, 16, 20, 24, 28 }
local SPAWN_MIN, SPAWN_MAX = 45, 70
local PLAYER = "player"

W.level = 0
W.unseen = 0 -- seconds since an officer last saw the player
W.busted = nil -- set by main: function(officer)
wanted_level = 0

local cops = {} -- name -> {born = time, dead_at = time | nil, car = car name while in one}
local cars = {} -- name -> {crew = {names}, out = bool, slow = seconds barely moving, style}
local carSerial = 0
local carWait = 0
local flash = 0
local serial = 0
local spawnWait = 0
local seenCheck = 0

local function set(level)
    level = math.clamp(level, 0, 5)
    if level > W.level then W.unseen = 0 end
    W.level = level
    wanted_level = level
end

-- At least `min` stars, then `add` more.
function W.raise(min, add)
    set(math.max(W.level, min) + (add or 0))
end

function W.clear()
    set(0)
end

local function brainOf(name)
    local s = ai.state(name)
    return s and s.brain
end

local function isCop(name) return cops[name] ~= nil end

-- Someone who would call it in: a pedestrian or an officer within radius of the player.
local function witnessed(radius)
    for _, h in ai.nearby(PLAYER, radius) do
        if not h.dead then
            local b = brainOf(h.name)
            if b == "pedestrian" or b == "police" then return true end
        end
    end
    return false
end

function W.on_combat(ev)
    if ev.by ~= PLAYER and not (ev.event == "fire" and ev.name == PLAYER) then return end
    if ev.event == "fire" then
        if W.level < 1 and witnessed(40) then W.raise(1) end
    elseif ev.event == "damage" and ev.name ~= PLAYER then
        if isCop(ev.name) then W.raise(3)
        elseif witnessed(50) then W.raise(2) end
    elseif ev.event == "death" and ev.name ~= PLAYER then
        if isCop(ev.name) then W.raise(3, 1)
        elseif witnessed(60) then W.raise(2, 1) end
    end
end

local function spawnCop()
    local p = world.pos(PLAYER)
    if not p then return end
    for _ = 1, 6 do
        local spot = nav.random_point(p, SPAWN_MAX)
        if spot then
            local dx, dz = spot[1] - p[1], spot[3] - p[3]
            local d = math.sqrt(dx * dx + dz * dz)
            if d >= SPAWN_MIN then
                serial += 1
                local name = "police_" .. serial
                world.spawn(name, {
                    model = "assets/mannequin.glb",
                    pos = { spot[1], spot[2] + 0.05, spot[3] },
                    rot = { 0, math.deg(math.atan2(dx, dz)), 0 }, -- facing the player
                    character = {},
                    animation = "anims/humanoid.json",
                    material = { color = { 0.07, 0.1, 0.3, 1 } },
                    brain = "police",
                    weapon = { type = "police_pistol", ammo = 60 },
                    health = 100,
                })
                cops[name] = { born = engine.time() }
                return name
            end
        end
    end
end

local function dist2(a, b)
    local dx, dz = a[1] - b[1], a[3] - b[3]
    return math.sqrt(dx * dx + dz * dz)
end

local function styleFor(level) return level >= 3 and "ram" or "block" end

local function spawnCar()
    local p = world.pos(PLAYER)
    local spot, yaw
    for _ = 1, 8 do -- a spot whose lane heads roughly toward the player (no turning around first)
        spot, yaw = vehicle.road_spot(p, 100, 170)
        if not spot then return end
        local fx, fz = -math.sin(math.rad(yaw)), -math.cos(math.rad(yaw))
        if fx * (p[1] - spot[1]) + fz * (p[3] - spot[3]) > 0 then break end
    end
    carSerial += 1
    local name = "police_car_" .. carSerial
    world.spawn(name, {
        model = "assets/car.glb", pos = { spot[1], spot[2] + 0.4, spot[3] }, rot = { 0, yaw, 0 }, vehicle = true,
        material = { color = { 0.9, 0.9, 0.93, 1 } },
    })
    world.spawn(name .. "_lights", {
        primitive = "cube", scale = { 0.95, 0.09, 0.24 }, attach = { to = name, pos = { 0, 1.47, 0.3 } },
        material = { color = { 0.1, 0.1, 0.12, 1 }, emissive = { 0, 0, 0 } },
    })
    local crew = {}
    for seat = 0, 1 do
        serial += 1
        local o = "police_" .. serial
        world.spawn(o, {
            model = "assets/mannequin.glb", pos = { spot[1] + 3 + seat, spot[2] + 0.3, spot[3] },
            character = {}, animation = "anims/humanoid.json", material = { color = { 0.07, 0.1, 0.3, 1 } },
            weapon = { type = "police_pistol", ammo = 60 }, health = 100,
        })
        vehicle.enter(o, name, seat)
        cops[o] = { born = engine.time(), car = name }
        table.insert(crew, o)
    end
    local style = styleFor(W.level)
    vehicle.pursue(name, PLAYER, { style = style, speed = 22 })
    cars[name] = { crew = crew, out = false, slow = 0, style = style }
end

local function removeCar(name)
    local c = cars[name]
    if c then
        for _, o in c.crew do
            if cops[o] and cops[o].car then
                world.destroy(o)
                cops[o] = nil
            end
        end
    end
    world.destroy(name .. "_lights")
    world.destroy(name)
    cars[name] = nil
end

-- Police cars: chase, let the officers out when they catch up, pick them up again if the player drives off.
local function updateCars(dt, p)
    flash += dt
    local on = math.floor(flash * 4) % 2 == 0
    local me = character.state(PLAYER)
    local driving = me ~= nil and me.vehicle ~= nil
    local myCarSpeed = driving and me.speed or 0
    local n = 0
    for name, c in cars do
        local q = world.pos(name)
        local st = q and vehicle.state(name)
        if not st then
            removeCar(name)
            continue
        end
        local d = dist2(q, p)
        local crewAlive = 0
        for _, o in c.crew do
            if cops[o] and not cops[o].dead_at then crewAlive += 1 end
        end
        if W.level == 0 then
            if not c.out then vehicle.pursue(name, nil) end
            if d > 90 then removeCar(name) end
            continue
        end
        if crewAlive == 0 then
            if d > 90 then removeCar(name) end
            continue
        end
        n += 1
        world.set(name .. "_lights", { material = { emissive = on and { 12, 0.2, 0.2 } or { 0.2, 0.4, 14 } } })
        if not c.out then
            c.slow = math.abs(st.speed) < 1 and c.slow + dt or 0
            if (not driving and d < 18) or (driving and d < 14 and myCarSpeed < 3) or (c.slow > 6 and d < 70) then
                vehicle.pursue(name, nil)
                for _, o in c.crew do
                    if cops[o] and cops[o].car then
                        vehicle.exit(o)
                        if not cops[o].dead_at then world.set(o, { brain = "police" }) end
                        cops[o].car = nil
                    end
                end
                c.out = true
            elseif styleFor(W.level) ~= c.style then
                c.style = styleFor(W.level)
                vehicle.pursue(name, PLAYER, { style = c.style, speed = 22 })
            end
        elseif driving and d > 30 then
            -- The player drove off: the officers near the car get back in and the chase goes on.
            local seat = 0
            for _, o in c.crew do
                local oq = cops[o] and not cops[o].dead_at and world.pos(o)
                if oq and dist2(oq, q) < 25 then
                    world.set(o, { brain = false })
                    if vehicle.enter(o, name, seat) then
                        cops[o].car = name
                        seat += 1
                    end
                end
            end
            if seat > 0 then
                c.out = false
                c.slow = 0
                vehicle.pursue(name, PLAYER, { style = styleFor(W.level), speed = 22 })
            end
        end
    end
    return n
end

-- Can any living officer see the player (within 60 m, clear line from its eyes to the player's chest)?
local function seen()
    local p = world.pos(PLAYER)
    if not p then return false end
    local chest = { p[1], p[2] + 1.3, p[3] }
    local me = character.state(PLAYER)
    local myCar = me and me.vehicle -- seeing the car the player is in counts
    for name, c in cops do
        if not c.dead_at then
            local q = world.pos(name)
            if q then
                local eye = { q[1], q[2] + 1.6, q[3] }
                local d = { chest[1] - eye[1], chest[2] - eye[2], chest[3] - eye[3] }
                local dist = math.sqrt(d[1] * d[1] + d[2] * d[2] + d[3] * d[3])
                if dist < 60 then
                    local hit = physics.raycast(eye, d, dist, c.car or name) -- from a car: not its own roof
                    if hit == nil or hit.entity == PLAYER or hit.entity == myCar then return true end
                end
            end
        end
    end
    return false
end

function W.update(dt)
    local now = engine.time()
    local p = world.pos(PLAYER)
    if not p then return end
    -- Bookkeeping: the dead stay 45 s; off duty, officers leave once out of sight range.
    local alive = 0
    for name, c in cops do
        local st = world.pos(name) and combat.state(name)
        if not st then
            cops[name] = nil
        else
            if st.dead and not c.dead_at then c.dead_at = now end
            local q = world.pos(name)
            local dx, dz = q[1] - p[1], q[3] - p[3]
            local far = dx * dx + dz * dz > 90 * 90
            if c.car then
                -- in a car: removed with it (removeCar)
                if not c.dead_at then alive += 1 end
            elseif (c.dead_at and (now - c.dead_at > 45 or far)) or (not c.dead_at and W.level == 0 and
                (far or now - c.born > 40)) then
                world.destroy(name)
                cops[name] = nil
            elseif not c.dead_at then
                alive += 1
            end
        end
    end
    local carCount = updateCars(dt, p)
    if W.level == 0 then return end

    carWait -= dt
    if carCount < CARS[W.level] and carWait <= 0 and alive + 2 <= COPS[W.level] then
        carWait = 4
        spawnCar()
        return
    end
    spawnWait -= dt
    local reserved = 2 * math.max(0, CARS[W.level] - carCount) -- seats kept for the cars still to come
    if alive < COPS[W.level] - reserved and spawnWait <= 0 then
        spawnWait = 1.2
        spawnCop()
    end

    seenCheck -= dt
    if seenCheck <= 0 then
        seenCheck = 0.25
        if seen() then W.unseen = 0 end
    end
    W.unseen += dt
    if W.unseen > LOSE_AFTER[W.level] then set(0) end
end

-- Removes every officer and the stars (a new game, a load, a respawn).
function W.reset()
    for name in cars do removeCar(name) end
    cars = {}
    for name in cops do world.destroy(name) end
    cops = {}
    set(0)
    W.unseen = 0
end

-- For the HUD: stars on, and whether they flash (no officer can see the player right now).
function W.hud()
    return W.level, W.level > 0 and W.unseen > 1
end

-- Officers from before a script reload (this file's state starts over): send them home.
for _, name in world.list() do
    if string.sub(name, 1, 7) == "police_" then world.destroy(name) end -- officers, cars and their lights
end

function wanted_busted(officer)
    if W.busted then W.busted(officer) end
end

return W
