-- A townsperson out on foot: goes about their day (routine: to work, home, back from lunch, in at the door), and
-- while out walks to somewhere along the streets, stops for a moment, walks on.
-- Gunfire or a killing nearby sends them running (flee), or a few freeze and cower first. Punch one and about a
-- third hit back with their fists (fight, vars.brawl).
-- They keep to sidewalks and verges (random points skip roads) and cross a road only where their path needs to.
-- Each name below is a file in ai/actions/. Vars are defaults; a "brain": {"vars": {...}} overrides them.
return {
    actions = { "routine", "stroll", "pause", "notice_player", "flee", "cower", "fight" },
    vars = { walk_speed = 1.35, stroll_min = 15, stroll_max = 60, brawl = 0.35, run_speed = 3.5 },
}
