// The AI brain runtime, in Luau so it reads like the actions it runs. Runs once when the VM starts.
// C++ (ScriptHost::updateBrains) calls ai._step(name, type, revision, dt) for every entity with a `brain` prop,
// each under its own time budget, and ai._forget(name) when one goes away. See docs/ai.md.
R"LUAU(
local THINK = 0.25         -- seconds between re-scoring a brain's actions
local SWITCH_MARGIN = 0.1  -- another action must beat the running one's score by this much to take over

local brains = {}          -- entity name -> npc
local modules = {}         -- "actions/wander" -> module table, or false when it failed to load
local moduleGen = -1

local function module(kind, name)
    local gen = ai._generation()
    if gen ~= moduleGen then
        modules = {}
        moduleGen = gen
    end
    local key = kind .. "/" .. name
    local m = modules[key]
    if m == nil then
        local mod, err = ai._load(kind, name)
        if mod == nil then
            ai._log(err)
            m = false
        else
            m = mod
        end
        modules[key] = m
    end
    return m or nil
end

local function toPos(target)
    if type(target) == "string" then return world.pos(target) end
    return target
end

-- The object every action gets: npc.name, npc.vars, npc.memory, npc.time, npc.action, plus these helpers.
local Npc = {}
Npc.__index = Npc

function Npc:pos() return world.pos(self.name) end
function Npc:move_to(target, speed)
    local p = toPos(target)
    if p == nil then error("move_to: no entity named '" .. tostring(target) .. "'", 2) end
    nav.move_to(self.name, p, speed or self.vars.walk_speed or 1.4)
end
function Npc:stop() nav.stop(self.name) end
function Npc:arrived() local s = nav.state(self.name); return s ~= nil and s.arrived end
function Npc:moving() local s = nav.state(self.name); return s ~= nil and s.moving end
function Npc:stuck() local s = nav.state(self.name); return s ~= nil and s.stuck end
function Npc:distance(target)
    local p, q = self:pos(), toPos(target)
    if p == nil or q == nil then return math.huge end
    local dx, dy, dz = p[1] - q[1], p[2] - q[2], p[3] - q[3]
    return math.sqrt(dx * dx + dy * dy + dz * dz)
end
function Npc:nearby(radius) return ai.nearby(self.name, radius) end
function Npc:player() return ai.player() end
function Npc:random_point(radius, center) return nav.random_point(center or self:pos(), radius) end
function Npc:routine() return ai.routine(self.name) end
function Npc:go_inside() ai.go_inside(self.name) end
function Npc:face(target)
    local p, q = self:pos(), toPos(target)
    if p == nil or q == nil then return end
    local dx, dz = q[1] - p[1], q[3] - p[3]
    if dx * dx + dz * dz < 1e-6 then return end
    character.control(self.name, { yaw = math.deg(math.atan2(-dx, -dz)) })
end
-- Senses and combat (docs topics "ai" and "combat").
-- npc:heard(kinds?, maxAge?) -> the newest noise it heard ({kind, pos, by, age, dist}), optionally of these kinds
-- ("gunshot" or {"gunshot", "death"}), within maxAge seconds (default 10).
function Npc:heard(kinds, maxAge)
    local want = nil
    if type(kinds) == "string" then want = { [kinds] = true }
    elseif type(kinds) == "table" then want = {} for _, k in kinds do want[k] = true end end
    for _, n in ai.heard(self.name, maxAge or 10) do
        if want == nil or want[n.kind] then return n end
    end
    return nil
end
-- npc:can_see(target, range?) -> whether nothing blocks the line from its eyes to the target (an entity or position).
function Npc:can_see(target, range)
    local p, q = self:pos(), toPos(target)
    if p == nil or q == nil then return false end
    local eye = { p[1], p[2] + 1.6, p[3] }
    local aim = type(target) == "string" and { q[1], q[2] + 1.3, q[3] } or q
    local d = { aim[1] - eye[1], aim[2] - eye[2], aim[3] - eye[3] }
    local dist = math.sqrt(d[1] * d[1] + d[2] * d[2] + d[3] * d[3])
    if dist > (range or 80) then return false end
    local hit = physics.raycast(eye, d, dist - 0.3, self.name)
    return hit == nil or (type(target) == "string" and hit.entity == target)
end
function Npc:aim(target) combat.aim(self.name, target) end
function Npc:fire(target) return combat.fire(self.name, target) end
function Npc:health() return combat.state(self.name) end
function Npc:play(clip, opts)
    local a = { clip = clip, loop = false }
    if opts then for k, v in opts do a[k] = v end end
    world.set(self.name, { animation = a })
    self._clip = true
end
function Npc:clip_done()
    local s = anim.state(self.name)
    return s == nil or s.finished
end
function Npc:restore_animation()
    if self._clip then
        world.set(self.name, { animation = self._anim or "locomotion" })
        self._clip = false
    end
end

local function stopCurrent(npc)
    local cur = npc.current
    npc.current = nil
    npc.action = nil
    if cur and cur.mod.stop then cur.mod.stop(npc) end
    if world.pos(npc.name) then
        nav.stop(npc.name)
        npc:restore_animation()
    end
end

local function build(name, typeName, rev)
    local old = brains[name]
    if old then pcall(stopCurrent, old) end
    local npc = setmetatable({
        name = name, type = typeName, rev = rev, gen = ai._generation(),
        memory = old and old.memory or {}, vars = {}, scores = {},
        think = math.random() * THINK, time = 0,
    }, Npc)
    brains[name] = npc
    local brain = module("brains", typeName)
    if brain == nil then
        npc.broken = "ai/brains/" .. typeName .. ".luau did not load"
        return npc
    end
    if type(brain.actions) ~= "table" or #brain.actions == 0 then
        npc.broken = "ai/brains/" .. typeName .. ".luau must return { actions = {\"name\", ...} }"
        ai._log(npc.broken, name)
        return npc
    end
    npc.brain = brain
    if type(brain.vars) == "table" then for k, v in brain.vars do npc.vars[k] = v end end
    local over = ai._vars(name)
    if over then for k, v in over do npc.vars[k] = v end end
    local props = world.get(name)
    npc._anim = props and props.animation
    return npc
end

local function choose(npc)
    local best, bestScore, curScore = nil, 0, 0
    local scores = {}
    for _, actionName in npc.brain.actions do
        local mod = module("actions", actionName)
        if mod then
            local s = mod.score and mod.score(npc) or 0
            if type(s) ~= "number" then
                error("ai/actions/" .. actionName .. ".luau: score() must return a number, got " .. typeof(s), 0)
            end
            scores[actionName] = s
            if npc.current and npc.current.name == actionName then curScore = s end
            if s > bestScore then best, bestScore = { name = actionName, mod = mod }, s end
        end
    end
    npc.scores = scores
    if best == nil then
        if npc.current then stopCurrent(npc) end
        return
    end
    if npc.current then
        if best.name == npc.current.name then return end
        if curScore > 0 and bestScore < curScore + SWITCH_MARGIN then return end
        stopCurrent(npc)
    end
    npc.current = best
    npc.action = best.name
    npc.time = 0
    if best.mod.start then best.mod.start(npc) end
end

local function step(npc, dt)
    npc.think -= dt
    if npc.think <= 0 then
        npc.think = THINK
        choose(npc)
    end
    local cur = npc.current
    if cur then
        npc.time += dt
        local r = "done"
        if cur.mod.update then r = cur.mod.update(npc, dt) end
        if r == "done" then
            stopCurrent(npc)
            npc.last = cur.name
            npc.think = 0
        elseif r ~= "running" then
            error("ai/actions/" .. cur.name .. ".luau: update() must return \"running\" or \"done\", got " .. tostring(r), 0)
        end
    end
end

function ai._step(name, typeName, rev, dt)
    local npc = brains[name]
    if npc == nil or npc.rev ~= rev or npc.type ~= typeName or npc.gen ~= ai._generation() then
        npc = build(name, typeName, rev)
    end
    if npc.broken then return end
    local ok, err = pcall(step, npc, dt)
    if not ok then
        npc.broken = tostring(err)
        pcall(stopCurrent, npc)
        ai._log(npc.broken, name)
    end
end

function ai._forget(name)
    local npc = brains[name]
    brains[name] = nil
    if npc and npc.current and npc.current.mod.stop then pcall(npc.current.mod.stop, npc) end
end

function ai._summary()
    local n, broken, actions = 0, 0, {}
    for _, npc in brains do
        n += 1
        if npc.broken then broken += 1 end
        local a = npc.action or "(none)"
        actions[a] = (actions[a] or 0) + 1
    end
    return n, broken, actions
end

-- ai.state(name): what the brain is doing, for debugging.
function ai.state(name)
    local npc = brains[name]
    if npc == nil then return nil end
    return { brain = npc.type, action = npc.action, time = npc.time, last = npc.last, scores = npc.scores,
             vars = npc.vars, memory = npc.memory, error = npc.broken }
end
)LUAU"
