-- Some freeze instead of running: crouched, arms over the head, for a few seconds; then they run (flee).
-- Only when the scare is close (within 15 m) and they weren't hit; about one in three.
local alarm = require("ai/lib/alarm")

return {
    score = function(npc)
        local a = alarm.check(npc)
        if not a or a.hurt then return 0 end
        if npc.action == "cower" then return 0.97 end
        if alarm.age(npc) > 1.5 or npc.memory.cowered_at == a.at then return 0 end
        npc.memory.cowered_at = a.at -- decide once per scare
        if npc:distance(a.pos) > 15 or math.random() > 0.35 then return 0 end
        return 0.96
    end,

    start = function(npc)
        npc:stop()
        npc:face(npc.memory.alarm.pos)
        npc:play("cower")
        npc.memory.cower_for = 3 + math.random() * 4
    end,

    update = function(npc, dt)
        local a = npc.memory.alarm
        if npc.time > npc.memory.cower_for or a.hurt then return "done" end
        return "running"
    end,

    stop = function(npc)
        npc:restore_animation()
    end,
}
