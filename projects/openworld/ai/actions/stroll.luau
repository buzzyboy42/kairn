-- Walk to a random spot 15-60 m away (vars.stroll_min / stroll_max), off the road.
return {
    score = function(npc)
        return 0.3
    end,

    start = function(npc)
        local lo, hi = npc.vars.stroll_min or 15, npc.vars.stroll_max or 60
        local here = npc:pos()
        local target = npc:random_point(hi)
        for _ = 1, 4 do -- prefer somewhere not right next to us
            if npc:distance(target) >= lo then break end
            target = npc:random_point(hi)
        end
        -- everyone walks at a slightly different pace
        npc.memory.pace = npc.memory.pace or (npc.vars.walk_speed or 1.35) * (0.85 + math.random() * 0.3)
        npc:move_to(target, npc.memory.pace)
    end,

    update = function(npc, dt)
        if npc:arrived() or npc:stuck() or npc.time > 90 then return "done" end
        return "running"
    end,
}
