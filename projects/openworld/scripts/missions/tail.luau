-- "Tail Job": a man has been skimming Ray's takings. Follow his sedan from Church Street to his hideout by the tower
-- without being seen (closer than 15 m for 3 s: he spots you) and without losing him (over 160 m for 6 s); take out
-- his crew there; drive the sedan back to Ray's lock-up. The sedan is driven by the engine's pursuit driver
-- (vehicle.pursue, "follow" style, at a marker by the hideout). Checkpoint: arriving at the hideout.
local CAR_AT = { 121, 62, -12 }     -- x, z, heading: parked on Church Street, facing south
local GOAL = { 400, -285 }          -- where he drives (he parks about 12 m short of it)
local HIDEOUT = { 418, -306 }
local GUARDS = { { 410, -298, "street_smg" }, { 428, -300, "street_pistol" }, { 414, -320, "street_pistol" } }
local DROP = { -38, 30 }
local SPOT, LOSE = 15, 160

local T = {
    id = "tail",
    title = "Tail Job",
    start = { 96, -6 },
    intro = "tail_intro",
    steps = { "tail", "hideout", "steal", "deliver" },
}

local function car(m) return m:name("car") end
local function driver(m) return m:name("driver") end

local function spawnCar(m, x, z, heading)
    m:spawn("car", { model = "assets/car.glb", pos = { x, terrain.height(x, z) + 0.5, z }, rot = { 0, heading, 0 },
        vehicle = true, material = { color = { 0.62, 0.64, 0.66 } } })
end

local function spawnDriver(m, x, z, brain)
    m:spawn("driver", { model = "assets/mannequin.glb", pos = { x, 0.1, z }, ground = true, rot = { 0, 90, 0 },
        character = {}, animation = "anims/humanoid.json", material = { color = { 0.3, 0.26, 0.2, 1 } },
        weapon = { type = "street_pistol", ammo = 60 }, health = 100, brain = brain })
end

-- The sedan and its driver beside it (the intro films them); the marker he drives to. The player's car is brought
-- next to the start when it is far away: this one needs a car at once.
function T.setup(m)
    local c = world.pos("player_car")
    if c and ((c[1] - T.start[1]) ^ 2 + (c[3] - T.start[2]) ^ 2) > 60 * 60 then
        world.set("player_car", { pos = { 92, terrain.height(92, -14) + 0.6, -14 }, rot = { 0, 75, 0 } })
    end
    spawnCar(m, CAR_AT[1], CAR_AT[2], CAR_AT[3])
    spawnDriver(m, CAR_AT[1] - 2.5, CAR_AT[2])
    m:spawn("goal", { pos = { GOAL[1], terrain.height(GOAL[1], GOAL[2]) + 1, GOAL[2] } })
end

function T.check(m)
    if not world.pos(car(m)) then return "The sedan is gone." end
end

T.tail = {
    enter = function(m)
        vehicle.enter(driver(m), car(m), 0)
        m.vars.close, m.vars.far = 0, 0
    end,
    update = function(m, dt)
        -- He sets off after 5 s (time to get into a car); losing him counts only after 12 s.
        if m.time > 5 and not m.vars.going then
            m.vars.going = true
            vehicle.pursue(car(m), m:name("goal"), { style = "follow", speed = 13 })
        end
        local d = m:dist(car(m))
        m.vars.close = d < SPOT and m.vars.close + dt or math.max(0, m.vars.close - dt * 0.5)
        m.vars.far = d > LOSE and m.time > 12 and m.vars.far + dt or 0
        if m.vars.close > 3 then return m:fail("He spotted you.") end
        if m.vars.far > 6 then return m:fail("You lost him.") end
        local text = m.vars.close > 0.5 and "Too close! Drop back." or d > LOSE and "You're losing him!"
            or "Follow the sedan without being seen."
        local q = world.pos(car(m))
        m:objective(text, { q[1], q[3] }) -- (the HUD adds the distance)
        -- There: parked near the hideout.
        local s = vehicle.state(car(m))
        local gx, gz = q[1] - GOAL[1], q[3] - GOAL[2]
        if gx * gx + gz * gz < 25 * 25 and math.abs(s.speed) < 1 then
            m.vars.still = (m.vars.still or 0) + dt
            if m.vars.still > 1 then return "next" end
        else
            m.vars.still = 0
        end
    end,
}

T.hideout = {
    checkpoint = { pos = { 360.5, -222.5 }, rot = -34, car = true },
    enter = function(m)
        local brain = { type = "gang", vars = { aggro_range = 35 } }
        if m.retry then -- the sedan parked at the hideout, the driver beside it
            spawnCar(m, 396, -277, -34)
            spawnDriver(m, 398.5, -276, brain)
        else
            vehicle.pursue(car(m), nil)
            vehicle.exit(driver(m))
            world.set(driver(m), { brain = brain })
        end
        m.vars.crew = { driver(m) }
        for i, g in GUARDS do
            table.insert(m.vars.crew, m:spawn("guard_" .. i, {
                model = "assets/mannequin.glb", pos = { g[1], 0.1, g[2] }, ground = true,
                rot = { 0, math.random() * 360, 0 }, character = {}, animation = "anims/humanoid.json",
                material = { color = { 0.45, 0.08, 0.08, 1 } }, brain = brain,
                weapon = { type = g[3], ammo = 90 }, health = 100,
            }))
        end
    end,
    update = function(m)
        local left = m:alive_count(m.vars.crew)
        m:objective(string.format("Take out his crew at the hideout (%d left).", left), HIDEOUT)
        if left == 0 then return "next" end
    end,
}

T.steal = {
    update = function(m)
        local q = world.pos(car(m))
        m:objective("Take the sedan.", { q[1], q[3] })
        if m:in_car(car(m)) then return "next" end
    end,
}

T.deliver = {
    update = function(m)
        if not m:in_car(car(m)) then
            if m.vars.marked then m:unmark("drop") end
            m.vars.marked = false
            local q = world.pos(car(m))
            return m:objective("Get back in the sedan.", { q[1], q[3] })
        end
        if m.wanted.level > 0 then
            if m.vars.marked then m:unmark("drop") end
            m.vars.marked = false
            return m:objective("Lose the cops.", nil)
        end
        if not m.vars.marked then m:mark("drop", DROP) end
        m.vars.marked = true
        m:objective("Drive the sedan to Ray's lock-up.", DROP)
        if m:near(DROP, 4) then return "pass" end
    end,
}

return T
