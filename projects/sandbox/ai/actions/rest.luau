-- Stand still for a few seconds after a walk.
return {
    score = function(npc)
        if npc.last == "wander" then return 0.5 end
        return 0.05
    end,

    start = function(npc)
        npc.memory.rest_for = 2 + math.random() * 4
    end,

    update = function(npc, dt)
        if npc.time > npc.memory.rest_for then return "done" end
        return "running"
    end,
}
