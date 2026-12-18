-- A townsperson who strolls around their spot, rests now and then, and comes over to greet the player.
-- Each name below is a file in ai/actions/. Vars are defaults; an entity's "brain": {"vars": {...}} overrides them.
return {
    actions = { "wander", "rest", "greet_player" },
    vars = { walk_speed = 1.3, wander_radius = 8 },
}
