-- Fight a target (needs a weapon; with a melee one, it closes in and swings). The target is whoever hurt this NPC or fired near it (not its own
-- side: the same brain), the player when vars.aggro_range > 0 and the player comes that close in plain sight, or,
-- with vars.min_wanted, the player while the global wanted_level is at least that.
-- Closes in when it can't see the target or is out of vars.shoot_range; otherwise stands, aims and fires every
-- vars.fire_gap s at a point up to vars.miss m off at 20 m (less closer, up to 1.5x further away). When its shots keep hitting something else
-- (a rise in the ground, a tree: its eyes see over what its gun can't), it moves up for a couple of seconds.
-- Up close, blocked shots or no sight for a while (a parked car between them: cars are not in the navmesh) send it
-- to another spot beside the target instead.
-- vars.brawl (0-1): the chance a character without a weapon hits back with its fists when someone punches or clubs
-- it (pedestrians). Brawlers only ever fight whoever hit them.
local alarm = require("ai/lib/alarm")

local function alive(name)
    local s = name and combat.state(name)
    return s ~= nil and not s.dead and world.pos(name) ~= nil
end

local function myBrain(npc)
    npc.memory.brain = npc.memory.brain or (ai.state(npc.name) or {}).brain
    return npc.memory.brain
end

local function enemy(npc, who)
    if not who or who == npc.name or not alive(who) then return false end
    if who == npc:player() then return true end
    local s = ai.state(who)
    return s == nil or s.brain ~= myBrain(npc)
end

-- Hit just now by someone fighting hand to hand: hit back (once decided, for good: some people do, some don't).
local function brawler(npc)
    local v = npc.vars
    if not v.brawl then return nil end
    local me = combat.state(npc.name)
    if me.dead or not me.hurt_by or (me.hurt_ago or 99) > 4 then return nil end
    local them = combat.state(me.hurt_by)
    if not (them and them.melee) then return nil end
    if npc.memory.brawl == nil then npc.memory.brawl = math.random() < v.brawl end
    if not npc.memory.brawl then return nil end
    if not me.weapon then world.set(npc.name, { weapon = "fists" }) end
    return me.hurt_by
end

local function pickTarget(npc)
    local v = npc.vars
    local player = npc:player()
    if v.min_wanted then -- police: only the player, only while wanted enough
        if player and (wanted_level or 0) >= v.min_wanted and alive(player) then return player end
        return nil
    end
    local a = alarm.check(npc)
    if a and alarm.age(npc) < 6 and enemy(npc, a.by) then return a.by end
    if (v.aggro_range or 0) > 0 and player and alive(player) and npc:distance(player) < v.aggro_range
        and npc:can_see(player, v.aggro_range) then
        return player
    end
    return nil
end

return {
    score = function(npc)
        local b = brawler(npc)
        if b then
            npc.memory.target = b
            return 0.99
        end
        local me = combat.state(npc.name)
        if not me.weapon then return 0 end
        if me.melee and npc.vars.brawl then -- a brawler: only whoever hit it, and not for long
            local t = npc.memory.target
            if t and alive(t) and npc:distance(t) < 15 then return 0.99 end
            npc.memory.target = nil
            return 0
        end
        local t = npc.memory.target
        if t and alive(t) and npc:distance(t) < 120 then
            if npc.vars.min_wanted and (wanted_level or 0) < npc.vars.min_wanted then
                npc.memory.target = nil
                return 0
            end
            return 0.98
        end
        npc.memory.target = pickTarget(npc)
        return npc.memory.target and 0.98 or 0
    end,

    start = function(npc)
        npc.memory.next_shot = engine.time() + 0.4 + math.random() * 0.6 -- a moment to react
        npc.memory.replan = 0
    end,

    update = function(npc, dt)
        local t, v = npc.memory.target, npc.vars
        if not alive(t) then
            npc.memory.target = nil
            npc:aim(nil)
            return "done"
        end
        local now = engine.time()
        local dist = npc:distance(t)
        if combat.state(npc.name).melee then -- hand to hand: close in, then swing
            local p = world.pos(t)
            if dist > 1.25 then
                npc:aim(nil)
                if now >= npc.memory.replan then
                    npc.memory.replan = now + 0.4
                    npc:move_to(t, v.run_speed or 4.5)
                end
            else
                npc:stop()
                npc:face(t)
                npc:aim({ p[1], p[2] + 1.3, p[3] })
                if now >= npc.memory.next_shot then
                    npc:fire({ p[1], p[2] + 1.3, p[3] })
                    npc.memory.next_shot = now + (v.punch_gap or 0.9) * (0.8 + math.random() * 0.5)
                end
            end
            return "running"
        end
        local advancing = now < (npc.memory.advance_until or 0)
        if not advancing and dist < (v.shoot_range or 30) and npc:can_see(t, v.shoot_range or 30) then
            npc:stop()
            npc:face(t)
            local p = world.pos(t)
            local chest = { p[1], p[2] + 1.3, p[3] }
            npc:aim(chest)
            if now >= npc.memory.next_shot then
                npc.memory.blind_since = nil
                local r = (v.miss or 1) * math.clamp(dist / 20, 0.3, 1.5)
                local aimAt = { chest[1] + (math.random() * 2 - 1) * r, chest[2] + (math.random() * 2 - 1) * r * 0.6,
                                chest[3] + (math.random() * 2 - 1) * r }
                local r = npc:fire(aimAt)
                npc.memory.next_shot = now + (v.fire_gap or 0.8) * (0.7 + math.random() * 0.6)
                -- Blocked: the shot stopped well short of the target.
                local h = r.fired and r.hits[1]
                local short = h and h.name ~= t and npc:distance(h.pos) < dist - 2
                npc.memory.blocked = short and (npc.memory.blocked or 0) + 1 or 0
                if npc.memory.blocked >= 2 then
                    npc.memory.blocked = 0
                    npc.memory.advance_until = now + 2 + math.random() * 1.5
                    npc.memory.replan = 0
                end
            end
        elseif now >= npc.memory.replan then -- can't see it (or its shots are blocked): go around
            npc.memory.replan = now + 1
            npc:aim(nil)
            npc.memory.blind_since = npc.memory.blind_since or now
            if (advancing or now - npc.memory.blind_since > 2.5) and dist < 12 then
                -- Still nothing after a while up close (a parked car between them is not in the navmesh): try
                -- another spot beside the target.
                npc.memory.blind_since = now
                npc.memory.replan = now + 2.5
                npc:move_to(npc:random_point(6, world.pos(t)) or t, v.run_speed or 4.5)
            else
                npc:move_to(t, v.run_speed or 4.5)
            end
        end
        return "running"
    end,

    stop = function(npc)
        npc:aim(nil)
    end,
}
