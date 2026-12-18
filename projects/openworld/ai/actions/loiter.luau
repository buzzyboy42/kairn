-- Stay near home (where it started): stand a while, then a few steps somewhere else within 5 m.
return {
    score = function(npc)
        npc.memory.home = npc.memory.home or npc:pos()
        return 0.2
    end,

    start = function(npc)
        npc.memory.wait = 4 + math.random() * 8
        if npc:distance(npc.memory.home) > 6 or math.random() < 0.5 then
            npc:move_to(npc:random_point(5, npc.memory.home) or npc.memory.home)
        end
    end,

    update = function(npc, dt)
        if npc:moving() and not npc:stuck() then return "running" end
        if npc.time > npc.memory.wait then return "done" end
        return "running"
    end,
}
