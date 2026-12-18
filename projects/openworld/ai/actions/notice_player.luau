-- When the player stands close by, stop and look at them for a moment. At most every 20 s.
local RANGE = 3.5

return {
    score = function(npc)
        local player = npc:player()
        if not player or npc:distance(player) > RANGE then return 0 end
        if npc.memory.noticed_at and engine.time() - npc.memory.noticed_at < 20 then return 0 end
        return 0.7
    end,

    start = function(npc)
        npc:stop()
    end,

    update = function(npc, dt)
        local player = npc:player()
        if not player or npc.time > 2.5 then
            npc.memory.noticed_at = engine.time()
            return "done"
        end
        npc:face(player)
        return "running"
    end,
}
