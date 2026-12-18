-- "Lakeside Pickup": drive to the boathouse on the lake; deal with the crew guarding it; grab the package (the
-- police hear of it: 2 stars); lose them; bring the package to Ray's lock-up in town. Checkpoint: arriving at the
-- boathouse. The framework is scripts/mission.luau.
local BOATHOUSE = { 152, 250 }
local CREW = { { 156, 246, "street_pistol" }, { 158.5, 253, "street_smg" }, { 155, 258, "street_pistol" } }
local PACKAGE = { 155.5, 251 }
local DROP = { -38, 30 }

local L = {
    id = "lakeside",
    title = "Lakeside Pickup",
    start = { -6, 14 },
    intro = "lakeside_intro",
    steps = { "drive", "fight", "grab", "deliver" },
}

local function spawnCrew(m)
    m.vars.crew = {}
    for i, c in CREW do
        table.insert(m.vars.crew, m:spawn("crew_" .. i, {
            model = "assets/mannequin.glb",
            pos = { c[1], 0.05, c[2] }, ground = true,
            rot = { 0, 90 + math.random() * 60, 0 },
            character = {},
            animation = "anims/humanoid.json",
            material = { color = { 0.45, 0.08, 0.08, 1 } },
            brain = { type = "gang", vars = { aggro_range = 22 } },
            weapon = { type = c[3], ammo = 90 },
            health = 100,
        }))
    end
end

-- The crew is there before the intro (it films them).
function L.setup(m) spawnCrew(m) end

L.drive = {
    enter = function(m)
        m:mark("boathouse", BOATHOUSE)
        m:objective("Get to the boathouse on the lake shore.", BOATHOUSE)
    end,
    update = function(m)
        if m:near(BOATHOUSE, 70) then return "next" end
    end,
}

L.fight = {
    checkpoint = { pos = { 190, 232 }, rot = 100, car = true },
    enter = function(m)
        m:unmark("boathouse")
        if m.retry then spawnCrew(m) end
    end,
    update = function(m)
        local left = m:alive_count(m.vars.crew)
        m:objective(string.format("Take out the crew guarding the boathouse (%d left).", left), BOATHOUSE)
        if left == 0 then return "next" end
    end,
}

L.grab = {
    enter = function(m)
        m:spawn("package", { primitive = "cube", pos = { PACKAGE[1], 0.2, PACKAGE[2] }, ground = true,
            scale = { 0.5, 0.36, 0.4 }, material = { color = { 0.42, 0.3, 0.17 }, roughness = 0.9 } })
        m:mark("package", PACKAGE, { 0.2, 0.6, 1 })
        m:objective("Grab the package.", PACKAGE)
    end,
    update = function(m)
        if m:near(PACKAGE, 1.8) and not m:driving() then
            m:destroy("package")
            m:unmark("package")
            m.wanted.raise(2)
            m:show("", "Someone called the police.", 3)
            return "next"
        end
    end,
}

L.deliver = {
    update = function(m)
        if m.wanted.level > 0 then
            if m.vars.marked then m:unmark("drop") end
            m.vars.marked = false
            m:objective("Lose the cops.", nil)
            return
        end
        if not m.vars.marked then m:mark("drop", DROP) end
        m.vars.marked = true
        m:objective("Take the package to the lock-up in town.", DROP)
        if m:near(DROP, 3) then return "pass" end
    end,
}

return L
