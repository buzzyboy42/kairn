-- Sandbox gameplay script. The scene itself lives in world/scene.json; this file adds behavior.
-- Edit and save: the engine reloads it.

local spin = 25 -- degrees per second

function update(dt)
    local m = world.get("monkey")
    if m then
        world.set("monkey", { rot = { m.rot[1], m.rot[2] + spin * dt, m.rot[3] } })
    end
end
