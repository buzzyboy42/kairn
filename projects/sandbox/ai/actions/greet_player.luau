-- When the player comes within 6 m, walk up to them and face them for a moment. Once every 30 s at most.
local RANGE = 6

return {
    score = function(npc)
        local player = npc:player()
        if not player or npc:distance(player) > RANGE then return 0 end
        if npc.memory.greeted_at and engine.time() - npc.memory.greeted_at < 30 then return 0 end
        return 0.8
    end,

    update = function(npc, dt)
        local player = npc:player()
        if not player or npc.time > 8 then return "done" end
        if npc:distance(player) > 2.2 then
            if not npc:moving() then npc:move_to(player, 1.6) end
            return "running"
        end
        npc:stop()
        npc:face(player)
        npc.memory.face_time = (npc.memory.face_time or 0) + dt
        if npc.memory.face_time > 2 then
            npc.memory.face_time = 0
            npc.memory.greeted_at = engine.time()
            return "done"
        end
        return "running"
    end,
}
