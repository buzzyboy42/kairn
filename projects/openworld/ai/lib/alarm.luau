-- Shared by the reaction actions (flee, cower, fight): has something frightening happened near this NPC?
-- alarm.check(npc) looks at what it heard (gunshots, a death) and whether it was hurt, and remembers the newest
-- scare in npc.memory.alarm = {pos, at, by, hurt}. Cheap: call it from score().
local alarm = {}

function alarm.check(npc)
    local m = npc.memory
    local now = engine.time()
    local h = npc:health()
    if h.hurt_ago and h.hurt_ago < 1 and (not m.alarm or now - m.alarm.at > 0.5) then
        local by = h.hurt_by
        m.alarm = { pos = by and world.pos(by) or npc:pos(), at = now, by = by, hurt = true }
        return m.alarm
    end
    local n = npc:heard({ "gunshot", "death" }, 1)
    if n and (not m.alarm or now - n.age > m.alarm.at + 0.2) then
        m.alarm = { pos = n.pos, at = now - n.age, by = n.by, hurt = false }
    end
    return m.alarm
end

-- Seconds since the last scare (math.huge if none).
function alarm.age(npc)
    local a = npc.memory.alarm
    return a and engine.time() - a.at or math.huge
end

-- A point to run to: away from pos, about dist further on.
function alarm.away(npc, pos, dist)
    local p = npc:pos()
    local dx, dz = p[1] - pos[1], p[3] - pos[3]
    local l = math.sqrt(dx * dx + dz * dz)
    if l < 0.1 then
        local a = math.random() * math.pi * 2
        dx, dz, l = math.cos(a), math.sin(a), 1
    end
    local goal = { p[1] + dx / l * dist, p[2], p[3] + dz / l * dist }
    return npc:random_point(dist * 0.35, goal) or goal
end

return alarm
