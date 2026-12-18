-- Stop for a few seconds after a walk (looking in a window, waiting for someone).
return {
    score = function(npc)
        if npc.last == "stroll" then return 0.5 end
        return 0.05
    end,

    start = function(npc)
        npc.memory.pause_for = 1.5 + math.random() * 6
    end,

    update = function(npc, dt)
        if npc.time > npc.memory.pause_for then return "done" end
        return "running"
    end,
}
