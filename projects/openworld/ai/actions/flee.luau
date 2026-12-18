-- Gunfire or a killing nearby: run away from it, for as long as the scares keep coming plus 10-20 s.
local alarm = require("ai/lib/alarm")
local RUN = 4.6

return {
    score = function(npc)
        local a = alarm.check(npc)
        if not a then return 0 end
        local age = alarm.age(npc)
        if npc.action == "flee" and age < 20 then return 0.95 end
        if age < 3 then return 0.92 end
        return 0
    end,

    start = function(npc)
        local a = npc.memory.alarm
        npc.memory.flee_from = a.at
        npc.memory.flee_for = 10 + math.random() * 10
        npc:move_to(alarm.away(npc, a.pos, 35), RUN * (0.9 + math.random() * 0.2))
    end,

    update = function(npc, dt)
        local a = npc.memory.alarm
        if a.at > npc.memory.flee_from + 1 then -- a new scare: run on, away from that one
            npc.memory.flee_from = a.at
            npc.time = 0
            npc:move_to(alarm.away(npc, a.pos, 35), RUN)
        elseif npc:arrived() or npc:stuck() then
            if npc.time > npc.memory.flee_for then return "done" end
            npc:move_to(alarm.away(npc, a.pos, 30), RUN * 0.8)
        end
        return "running"
    end,
}
