-- Wanted level 1: run to the player and arrest them on foot (within 1.6 m for 1.5 s): calls the global
-- wanted_busted(officer). Officers don't shoot at level 1.
return {
    score = function(npc)
        local player = npc:player()
        if (wanted_level or 0) ~= 1 or not player then return 0 end
        local s = combat.state(player)
        if s.dead then return 0 end
        return 0.9
    end,

    start = function(npc)
        npc.memory.close_for = 0
        npc.memory.replan = 0
    end,

    update = function(npc, dt)
        local player = npc:player()
        if not player then return "done" end
        local now = engine.time()
        local d = npc:distance(player)
        local me = character.state(player)
        if d < 1.6 and me and not me.vehicle then
            npc:stop()
            npc:face(player)
            npc.memory.close_for += dt
            if npc.memory.close_for > 1.5 and wanted_busted then wanted_busted(npc.name) end
        else
            npc.memory.close_for = 0
            if now >= npc.memory.replan then
                npc.memory.replan = now + 0.75
                npc:move_to(player, npc.vars.run_speed or 4.5)
            end
        end
        return "running"
    end,
}
