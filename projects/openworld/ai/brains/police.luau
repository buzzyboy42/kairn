-- A police officer, spawned by scripts/wanted.luau while the player is wanted (global wanted_level).
-- Wanted 1: chase and arrest (arrest calls the global wanted_busted). Wanted 2+: shoot (fight, min_wanted = 2).
-- Not wanted: walk about, then the wanted script sends them away.
return {
    actions = { "stroll", "arrest", "fight" },
    vars = { walk_speed = 1.5, stroll_min = 10, stroll_max = 30, min_wanted = 2, shoot_range = 35, miss = 1.2,
             fire_gap = 0.9, run_speed = 5.2 },
}
