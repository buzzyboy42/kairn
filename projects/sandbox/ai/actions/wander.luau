-- Walk to a random spot near home (where the npc first stood), within vars.wander_radius meters.
return {
    score = function(npc)
        return 0.3
    end,

    start = function(npc)
        npc.memory.home = npc.memory.home or npc:pos()
        npc:move_to(npc:random_point(npc.vars.wander_radius or 8, npc.memory.home))
    end,

    update = function(npc, dt)
        if npc:arrived() or npc:stuck() or npc.time > 20 then
            return "done"
        end
        return "running"
    end,
}
