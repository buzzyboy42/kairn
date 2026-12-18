-- "Collections": Marco on Mill Street owes Ray. Rough him up until he pays (he punches back: fight action, vars.brawl;
-- he gives up below half health), without killing him; take the money; his friends turn up with bats; bring the
-- money to Ray at the church. Checkpoint: the money taken, as his friends arrive.
local MARCO = { -78.5, 88 }
local FRIENDS = { { -62, 132 }, { -57, 136 }, { -67, 137 } }
local DROP = { 60, -4 }

local C = {
    id = "collections",
    title = "Collections",
    start = { -30, 10 },
    intro = "collections_intro",
    steps = { "visit", "persuade", "collect", "friends", "deliver" },
}

local function marco(m) return m:name("marco") end

local function spawnMarco(m, beaten)
    m:spawn("marco", {
        model = "assets/mannequin.glb", pos = { MARCO[1], 0.1, MARCO[2] }, ground = true, rot = { 0, -90, 0 },
        character = {}, animation = beaten and "cower" or "anims/humanoid.json",
        material = { color = { 0.2, 0.35, 0.25, 1 } }, health = beaten and 45 or 100,
        brain = not beaten and { type = "gang", vars = { brawl = 1 } } or nil,
    })
end

function C.setup(m) spawnMarco(m, false) end

function C.check(m)
    if (m.step == "visit" or m.step == "persuade") and not m:alive(marco(m)) then
        return "Marco can't pay if he's dead."
    end
end

C.visit = {
    enter = function(m)
        m:mark("marco", MARCO)
        m:objective("See Marco on Mill Street about the money.", MARCO)
    end,
    update = function(m)
        if m:near(MARCO, 9) then return "next" end
    end,
}

C.persuade = {
    enter = function(m)
        m:unmark("marco")
        m:show("", "He won't pay. Rough him up, but don't kill him.", 3.5)
    end,
    update = function(m)
        m:objective("Beat the money out of Marco.", MARCO)
        local s = combat.state(marco(m))
        if s.health <= 50 then
            -- He gives up: stops fighting, cowers, and drops the money.
            world.set(marco(m), { brain = false, weapon = false, animation = "cower" })
            local p = world.pos(marco(m))
            m.vars.money = { p[1], p[3] + 1.6 }
            m:spawn("money", { primitive = "cube", pos = { p[1], 0.12, p[3] + 1.6 }, ground = true,
                scale = { 0.3, 0.12, 0.2 }, material = { color = { 0.2, 0.45, 0.2 }, roughness = 0.8 } })
            m:show("", "\"All right! All right! Take it!\"", 3)
            return "next"
        end
    end,
}

C.collect = {
    enter = function(m) m:mark("money", m.vars.money, { 0.2, 0.6, 1 }) end,
    update = function(m)
        m:objective("Take the money.", m.vars.money)
        if m:near(m.vars.money, 1.8) and not m:driving() then
            m:destroy("money")
            m:unmark("money")
            return "next"
        end
    end,
}

C.friends = {
    checkpoint = { pos = { -71, 84 }, rot = 180 },
    enter = function(m)
        if m.retry then spawnMarco(m, true) end
        m:show("", "Marco's friends are here.", 3)
        m.vars.friends = {}
        for i, f in FRIENDS do
            table.insert(m.vars.friends, m:spawn("friend_" .. i, {
                model = "assets/mannequin.glb", pos = { f[1], 0.1, f[2] }, ground = true, rot = { 0, 180, 0 },
                character = {}, animation = "anims/humanoid.json", material = { color = { 0.25, 0.25, 0.3, 1 } },
                brain = { type = "gang", vars = { aggro_range = 80, run_speed = 4.5 } },
                weapon = "street_bat", health = 100,
            }))
        end
    end,
    update = function(m)
        local left = m:alive_count(m.vars.friends)
        m:objective(string.format("Deal with Marco's friends (%d left).", left), MARCO)
        if left == 0 then return "next" end
    end,
}

C.deliver = {
    update = function(m)
        if m.wanted.level > 0 then
            if m.vars.marked then m:unmark("drop") end
            m.vars.marked = false
            return m:objective("Lose the cops.", nil)
        end
        if not m.vars.marked then m:mark("drop", DROP) end
        m.vars.marked = true
        m:objective("Take the money to Ray at the church.", DROP)
        if m:near(DROP, 3) then return "pass" end
    end,
}

return C
