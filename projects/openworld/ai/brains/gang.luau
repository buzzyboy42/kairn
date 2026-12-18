-- An armed gang member guarding a spot: hangs around it, and shoots it out with anyone who attacks them, fires
-- near them or (vars.aggro_range > 0) comes close. Give it a weapon: "weapon": "pistol".
return {
    actions = { "loiter", "fight" },
    vars = { walk_speed = 1.3, aggro_range = 0, shoot_range = 30, miss = 1.0, fire_gap = 0.8 },
}
