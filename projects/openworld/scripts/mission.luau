-- Missions: a small framework in project Luau (docs/missions.md). Each mission is a file in scripts/missions/ that
-- returns a table describing it; this file runs them: start markers, the intro cutscene, steps, checkpoints,
-- failing and retrying, and cleaning up after itself. main.luau calls init, update, fail, reset and on_cutscene, and
-- reads objective / target / state (the HUD) and done (saved).
--
-- A mission table:
--   id, title             "tail", "Tail Job" (entities it spawns are named "<id>_<name>")
--   start = {x, z}        its start marker: walk in on foot, with no stars, to start it
--   intro = "name"        a cutscene played first (cutscenes/<name>.json; not on a retry)
--   setup = function(m)   before the intro and on a retry from the start: spawn what the intro shows
--   steps = {"a", "b"}    in order; each name is a table in the mission:
--     a = { enter = function(m) end,           -- set it up: spawn, mark, m:objective(...)
--           update = function(m, dt) end,      -- return nil to stay, "next", a step's name, or "pass"
--           checkpoint = {pos = {x, z}, rot = degrees, car = true} } -- a retry starts here (in the car: car = true)
--   check = function(m)   every frame while it runs: return a reason to fail it ("He's dead.")
--   cleanup = function(m) optional: anything not spawned with m:spawn
--
-- m, one run of a mission:
--   m.vars                its own state (copied at each checkpoint and given back on a retry from it)
--   m.step, m.time        the step, seconds in it; m.retry: this step was entered by a retry
--   m.wanted              scripts/wanted.luau (m.wanted.level, m.wanted.raise(n))
--   m:spawn(name, props) -> full name; m:name(name) -> full name; m:destroy(name)
--   m:mark(id, {x, z}, color?), m:unmark(id)  a glowing disc and a beam of light
--   m:objective(text, {x, z}?)   the HUD line and where its marker points
--   m:near({x, z}, r), m:here() -> pos (the car while driving), m:driving(), m:in_car(name)
--   m:alive(name), m:alive_count({names}), m:dist(name) (from the player or their car)
--   m:show(big, sub, s), m:fail(reason), m:pass()
local M = {}

local CAR, PLAYER = "player_car", "player"
local START_COLOR = { 1, 0.78, 0.1 }

local missions = {}
local wanted, show
M.state = "idle" -- idle | intro | running | failed | passed
M.objective = ""
M.target = nil   -- {x, z}: where the HUD's marker points (nil: nowhere)
M.done = {}      -- id -> true (saved by main.luau)
M.active = nil   -- the running mission's id
local run, checkpoint = nil, nil
local wait = 0

-- ---------- helpers ----------
local function copy(t)
    if type(t) ~= "table" then return t end
    local c = {}
    for k, v in t do c[k] = copy(v) end
    return c
end

local function mark(id, xz, color)
    local c = color or START_COLOR
    local glow = { c[1] * 8, c[2] * 8, c[3] * 8 }
    world.spawn("marker_" .. id, { primitive = "sphere", pos = { xz[1], 0.04, xz[2] }, ground = true,
        scale = { 2.6, 0.1, 2.6 }, material = { color = c, emissive = glow } })
    world.spawn("marker_" .. id .. "_beam", { primitive = "cube", pos = { xz[1], 10, xz[2] }, ground = true,
        scale = { 0.08, 20, 0.08 }, material = { color = c, emissive = { glow[1] * 0.6, glow[2] * 0.6, glow[3] * 0.6 } } })
end

local function unmark(id)
    world.destroy("marker_" .. id)
    world.destroy("marker_" .. id .. "_beam")
end

local function driving()
    local me = character.state(PLAYER)
    return me ~= nil and me.vehicle ~= nil
end

local function here()
    local me = character.state(PLAYER)
    return world.pos(me and me.vehicle or PLAYER)
end

local function dist2d(p, xz)
    local dx, dz = p[1] - xz[1], p[3] - xz[2]
    return math.sqrt(dx * dx + dz * dz)
end

local function near(xz, r)
    local p = here()
    return p ~= nil and dist2d(p, xz) < r
end

local function playerUp()
    local s = combat.state(PLAYER)
    return s ~= nil and not s.dead
end

-- ---------- a run ----------
local Run = {}
Run.__index = Run

function Run:name(name) return self.def.id .. "_" .. name end
function Run:spawn(name, props)
    local full = self:name(name)
    world.spawn(full, props)
    self.spawned[full] = true
    return full
end
function Run:destroy(name)
    local full = string.sub(name, 1, #self.def.id + 1) == self.def.id .. "_" and name or self:name(name)
    world.destroy(full)
    self.spawned[full] = nil
end
function Run:mark(id, xz, color)
    self.marks[id] = true
    mark(self.def.id .. "_" .. id, xz, color)
end
function Run:unmark(id)
    self.marks[id] = nil
    unmark(self.def.id .. "_" .. id)
end
function Run:objective(text, target)
    M.objective = text or ""
    M.target = target
end
function Run:near(xz, r) return near(xz, r) end
function Run:here() return here() end
function Run:driving() return driving() end
function Run:in_car(car)
    local me = character.state(PLAYER)
    return me ~= nil and me.vehicle == car
end
function Run:alive(name)
    local s = world.pos(name) and combat.state(name)
    return s ~= nil and not s.dead
end
function Run:alive_count(names)
    local n = 0
    for _, name in names do
        if self:alive(name) then n += 1 end
    end
    return n
end
function Run:dist(name)
    local p, q = here(), world.pos(name)
    if not p or not q then return 1e9 end
    return dist2d(p, { q[1], q[3] })
end
function Run:show(big, sub, s) show(big, sub, s) end
function Run:fail(reason) self.failing = reason or "" end
function Run:pass() self.passing = true end

-- ---------- the runner ----------
local function byId(id)
    for _, d in missions do
        if d.id == id then return d end
    end
    return nil
end

local function markStarts()
    for _, d in missions do mark("start_" .. d.id, d.start) end
end

local function unmarkStarts()
    for _, d in missions do unmark("start_" .. d.id) end
end

-- Everything a run left in the world (also from before a script reload: by name prefix).
local function sweep()
    for _, name in world.list() do
        for _, d in missions do
            if string.sub(name, 1, #d.id + 1) == d.id .. "_" or string.sub(name, 1, #d.id + 8) == "marker_" .. d.id .. "_" then
                world.destroy(name)
            end
        end
    end
end

local function clearRun()
    if not run then return end
    if run.def.cleanup then run.def.cleanup(run) end
    for name in run.spawned do world.destroy(name) end
    for id in run.marks do unmark(run.def.id .. "_" .. id) end
    run.spawned, run.marks = {}, {}
end

local function enterStep(name, retry)
    local st = run.def[name]
    assert(st, "mission '" .. run.def.id .. "' has no step '" .. tostring(name) .. "'")
    run.step, run.time, run.retry = name, 0, retry == true
    for i, n in run.def.steps do
        if n == name then run.index = i end
    end
    if st.checkpoint and not retry then
        local first = checkpoint == nil and run.index == 1
        checkpoint = { step = name, vars = copy(run.vars) }
        if not first then show("", "Checkpoint", 2) end
    end
    if st.enter then st.enter(run) end
end

local function startSteps()
    M.state = "running"
    show(run.def.title, "", 3)
    enterStep(run.def.steps[1])
end

local function finish(passed, reason)
    clearRun()
    if passed then
        show("MISSION PASSED", run.def.title, 5)
        M.done[run.def.id] = true
        M.state, wait = "passed", 8
    else
        show("MISSION FAILED", reason or "", 4)
        M.state, wait = "failed", 15
    end
    M.objective, M.target = "", nil
end

local function begin(def)
    run = setmetatable({ def = def, vars = {}, spawned = {}, marks = {}, time = 0, wanted = wanted }, Run)
    checkpoint = nil
    M.active = def.id
    unmarkStarts()
    M.objective, M.target = "", nil
    if def.setup then def.setup(run) end
    if def.intro then
        M.state = "intro"
        cutscene.play(def.intro) -- on_cutscene starts the steps when it ends (or is skipped)
    else
        startSteps()
    end
end

-- Puts the player where a checkpoint says (in the player's car when it says car).
local function place(cp)
    if driving() then vehicle.exit(PLAYER) end
    local x, z, rot = cp.pos[1], cp.pos[2], cp.rot or 0
    if cp.car then
        world.set(CAR, { pos = { x, terrain.height(x, z) + 0.6, z }, rot = { 0, rot, 0 } })
        vehicle.enter(PLAYER, CAR)
    else
        world.set(PLAYER, { pos = { x, 0.1, z }, rot = { 0, rot, 0 } })
    end
end

-- After a failure: again from the last checkpoint (or the start).
function M.retry()
    if M.state ~= "failed" or not run then return false end
    local def = run.def
    wanted.reset()
    run.failing, run.passing = nil, nil
    if checkpoint then
        run.vars = copy(checkpoint.vars)
        place(def[checkpoint.step].checkpoint)
        M.state = "running"
        show(def.title, "From the checkpoint", 2)
        enterStep(checkpoint.step, true)
    else
        run.vars = {}
        place({ pos = { def.start[1] + 2, def.start[2] } })
        if def.setup then def.setup(run) end
        startSteps()
    end
    return true
end

-- Starts a mission now (tests: skips walking to the marker).
function M.start(id)
    local def = byId(id)
    if not def then error("no mission '" .. tostring(id) .. "'") end
    if run then
        clearRun()
        run = nil
    end
    begin(def)
end

function M.add(def)
    table.insert(missions, def)
end

function M.list()
    local out = {}
    for _, d in missions do table.insert(out, { id = d.id, title = d.title, done = M.done[d.id] == true }) end
    return out
end

function M.init(w, showFn)
    wanted, show = w, showFn
    M.reset()
end

-- Back to no mission: nothing of any mission left in the world, the start markers out.
function M.reset()
    if run then clearRun() end
    run, checkpoint, M.active = nil, nil, nil
    sweep()
    unmarkStarts()
    M.state, M.objective, M.target = "idle", "", nil
    markStarts()
end

-- Dying, an arrest (main.luau): the run fails.
function M.fail(reason)
    if M.state == "running" or M.state == "intro" then
        if M.state == "intro" then cutscene.stop() end
        finish(false, reason)
    end
end

function M.on_cutscene(ev)
    if M.state == "intro" and run and ev.name == run.def.intro and ev.event == "end" then startSteps() end
end

-- Where things stand, for `run` in the MCP: game.mission.status()
function M.status()
    return { state = M.state, mission = M.active, step = run and run.step, time = run and run.time,
             vars = run and run.vars, checkpoint = checkpoint and checkpoint.step, objective = M.objective }
end

function M.update(dt)
    local s = M.state
    if s == "idle" then
        -- The nearest start marker (not yet passed, when there is one): the HUD points at it; close by, how to start.
        local p = here()
        local best, bd = nil, 1e9
        for _, d in missions do
            local dd = p and dist2d(p, d.start) or 1e9
            local better = best == nil or (M.done[best.id] and not M.done[d.id])
                or (M.done[best.id] == M.done[d.id] and dd < bd)
            if better then best, bd = d, dd end
        end
        M.target = best and best.start or nil
        M.objective = ""
        -- any start marker within reach starts its mission
        for _, d in missions do
            local dd = p and dist2d(p, d.start) or 1e9
            if dd < 25 then
                M.objective = wanted.level > 0 and "Lose the cops before starting " .. d.title .. "."
                    or "Walk into the yellow marker to start " .. d.title .. (M.done[d.id] and " again." or ".")
            end
            if dd < 1.6 and not driving() and playerUp() and wanted.level == 0 then return begin(d) end
        end
    elseif s == "intro" then
        if not cutscene.state().cutscene then startSteps() end -- stopped some other way
    elseif s == "running" then
        run.time += dt
        local reason = run.def.check and run.def.check(run)
        if reason then return finish(false, reason) end
        local st = run.def[run.step]
        local nxt = st.update and st.update(run, dt)
        if run.failing then return finish(false, run.failing) end
        if run.passing or nxt == "pass" then return finish(true) end
        if nxt == "next" then
            nxt = run.def.steps[run.index + 1]
            if not nxt then return finish(true) end
        end
        if nxt then enterStep(nxt) end
    elseif s == "failed" then
        if not playerUp() then return end -- respawning first
        wait -= dt
        M.objective = checkpoint and "Press E to retry from the checkpoint." or "Press E to retry."
        if input.pressed("interact") then -- (it may also have got them into a car: retry puts them where it needs)
            M.retry()
        elseif wait <= 0 then
            M.reset()
        end
    elseif s == "passed" then
        wait -= dt
        if wait <= 0 then M.reset() end
    end
end

M.add(require("scripts/missions/lakeside"))
M.add(require("scripts/missions/tail"))
M.add(require("scripts/missions/collections"))

return M
