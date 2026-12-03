-- ============================================================================================
-- 《几猫》 mission balance sheet  (Maho LuaScript)
--
-- `JimaoWorld.dll` binds a native function `Jimao.Tuning(name, value)` and then executes THIS file
-- through the language-agnostic `IScriptService`. Every value below overrides the C++ default; a
-- missing or broken file simply means "the shipped balance", never a broken mission.
--
-- This is the whole point of the binding: the gameplay numbers of the shipping build are tunable
-- WITHOUT recompiling the engine, the gameplay plugin or the executable.
-- ============================================================================================

if Jimao == nil or Jimao.Tuning == nil then
	-- Running outside Jimao3A (or the binding is absent): leave the compiled defaults alone.
	return
end

local function set(name, value)
	Jimao.Tuning(name, value)
end

-- ── the operator ─────────────────────────────────────────────────────────────────────────────
set("player_speed",         5.4)
set("player_sprint_speed",  8.6)
set("player_crouch_speed",  2.7)
set("player_health",        100.0)
set("player_jump_speed",    5.4)

-- ── the PAC-9 ────────────────────────────────────────────────────────────────────────────────
set("weapon_damage",        26.0)
set("weapon_rpm",           720.0)
set("weapon_reload_seconds", 2.1)
set("weapon_hip_fov",       65.0)
set("weapon_ads_fov",       44.0)

-- ── the machines ─────────────────────────────────────────────────────────────────────────────
set("enemy_health_hound",   120.0)
set("enemy_health_gull",     70.0)
set("enemy_fire_interval",  1.90)
set("enemy_telegraph",      0.55)
set("enemy_damage",          7.0)

-- ── the mission ──────────────────────────────────────────────────────────────────────────────
set("wave_size",             2)
set("cut_seconds",           2.4)
set("autoplay_speed",        9.6)