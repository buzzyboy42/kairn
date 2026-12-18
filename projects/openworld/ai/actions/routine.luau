-- Go about the day (a population with "routine": true; docs topic "ai"): walk to work, home, or back from lunch,
-- and go in at the door. Being out (strolling, lunch) is left to stroll and pause. Scares and fights still win.
local function far(a, b) return math.abs(a[1] - b[1]) + math.abs(a[3] - b[3]) > 1 end

return {
    score = function(npc)
        local r = npc:routine()
        if r and r.inside then return 0.6 end -- somewhere to be: beats strolling and pausing
        return 0
    end,

    start = function(npc)
        local r = npc:routine()
        npc.memory.pace = npc.memory.pace or (npc.vars.walk_speed or 1.35) * (0.85 + math.random() * 0.3)
        npc.memory.goal = r.goal
        npc.memory.retries = 0
        npc:move_to(r.goal, npc.memory.pace)
    end,

    update = function(npc, dt)
        local r = npc:routine()
        if not r or not r.inside then return "done" end
        if far(r.goal, npc.memory.goal) then -- the day moved on: somewhere else now
            npc.memory.goal = r.goal
            npc:move_to(r.goal, npc.memory.pace)
        end
        if npc:distance(r.goal) < 2.5 then
            npc:go_inside()
            return "done"
        end
        if npc:stuck() then
            npc.memory.retries += 1
            if npc.memory.retries > 3 then return "done" end
            npc:move_to(r.goal, npc.memory.pace)
        end
        return "running"
    end,
}
