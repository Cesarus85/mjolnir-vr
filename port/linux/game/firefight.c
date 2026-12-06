/*
FIREFIGHT.C

Campaign Firefight (wave defense) mode for Mjolnir VR / OpenCE.

When game.firefight is enabled on a campaign map (solo or co-op host),
mission scripts (hs_update) and initial scripted placements are held back.
Players can choose any defensible building, bunker or structure in the
active BSP during a brief preparation phase, then hold off escalating waves
of the map's own Covenant, Flood or Sentinel actors.

Design constraints:
- 100% host-authoritative: connected OpenCE clients (desktop, Android, VR,
  web) receive all spawned AI units, supply drops, team navpoints and wave
  notices over the existing distributed co-op netcode (no network version
  change).
- Generic across campaign maps: discovers enemy actor_variant tags by their
  native actor_definition->type and shield/vitality (never by tag name),
  collects valid AI spawn positions from the scenario's encounters in the
  active BSP, and discovers supply-drop items from the map's equipment and
  weapon palettes.
- VR performance friendly: caps simultaneously active enemies while drawing
  from the wave's remaining pool as enemies fall.
*/

#include "cseries.h"
#include "ai/actor_activation.h"
#include "ai/actor_definitions.h"
#include "ai/actor_placement.h"
#include "ai/actor_types.h"
#include "ai/actors.h"
#include "ai/ai.h"
#include "ai/ai_scenario_definitions.h"
#include "ai/ai_script.h"
#include "ai/encounters.h"
#include "ai/path.h"
#include "ai/props.h"
#include "camera/observer.h"
#include "cutscene/cinematics.h"
#include "effects/effects.h"
#include "game/game.h"
#include "game/game_allegiance.h"
#include "game/game_engine_king.h"
#include "game/game_globals.h"
#include "game/players.h"
#include "interface/hud.h"
#include "interface/hud_definitions.h"
#include "interface/hud_messaging.h"
#include "interface/ui_widget.h"
#include "items/equipment.h"
#include "items/equipment_definitions.h"
#include "items/items.h"
#include "items/projectile_definitions.h"
#include "items/weapon_definitions.h"
#include "items/weapons.h"
#include "main/main.h"
#include "math/integer_math.h"
#include "models/model_animation_definitions.h"
#include "networking/network_game_globals.h"
#include "networking/network_game_manager.h"
#include "networking/network_server_manager.h"
#include "objects/damage.h"
#include "objects/objects.h"
#include "physics/collision_bsp.h"
#include "physics/collisions.h"
#include "rasterizer/rasterizer.h"
#include "rasterizer/rasterizer_model_types.h"
#include "render/render.h"
#include "render/render_debug.h"
#include "render/render_debug_geometry.h"
#include "scenario/scenario.h"
#include "scenario/scenario_definitions.h"
#include "shaders/shaders.h"
#include "sound/game_sound.h"
#include "structures/structure_bsp_definitions.h"
#include "tag_files/tag_files.h"
#include "text/draw_string.h"
#include "text/font_group.h"
#include "units/bipeds.h"
#include "units/unit_definitions.h"
#include "units/units.h"

#include "coop_enemies.h"
#include "firefight.h"
#include "network_chat.h"
#include "network_coop.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* port_config.c / platform_log / system_milliseconds */
int config_boolean(char const *name);
long config_integer(char const *name);
char const *config_string(char const *name);
void platform_log(char const *format, ...);
unsigned long system_milliseconds(void);
/* distributed netcode client check (network_distributed.h) */
boolean network_game_distributed_client(void);
/* players.c */
void players_respawn_at_checkpoint(void);
/* rasterizer_debug.c (per-vertex alpha/color shaded triangle) */
void rasterizer_debug_triangle_shaded(
	real_point3d const *p0,
	real_point3d const *p1,
	real_point3d const *p2,
	real_argb_color const *color0,
	real_argb_color const *color1,
	real_argb_color const *color2);

/* ---------- constants */

enum
{
	FIREFIGHT_TIERS = 4,
	FIREFIGHT_MAX_VARIANTS_PER_TIER = 32,
	FIREFIGHT_MAX_ALLY_VARIANTS = 16,
	FIREFIGHT_MAX_ALLIES = 6,
	FIREFIGHT_MAX_SPAWN_POINTS = 512,
	FIREFIGHT_MAX_ACTIVE = 24,
	FIREFIGHT_MAX_BEAMS = 8,
	FIREFIGHT_MAX_FX_BEAMS = 12,
	FIREFIGHT_MAX_WEAPONS = 32,
	FIREFIGHT_MAX_SUPPLY_PACKS = 8,
	FIREFIGHT_MAX_SCORE_RECORDS = 64,
	FIREFIGHT_LEADERBOARD_TOP = 5,
	FIREFIGHT_LEADERBOARD_MAX_ALL = 128,
	FIREFIGHT_MAX_LIVES = 12,
	FIREFIGHT_MAX_COOP_PLAYERS = 8,

	/* UNSC drop-beam visual styles */
	_firefight_fx_supply = 0,
	_firefight_fx_ally,

	/* map-discovered allied unit types */
	_firefight_ally_marines = 0,
	_firefight_ally_sentinels,
	_firefight_ally_elites,

	/* themed wave variants */
	_firefight_wave_normal = 0,
	_firefight_wave_swarm,
	_firefight_wave_strike,
	_firefight_wave_boss,

	/* native Halo audio cues */
	_firefight_cue_tick = 0,
	_firefight_cue_wave_start,
	_firefight_cue_wave_clear,
	_firefight_cue_lock,
	_firefight_cue_breach,
	_firefight_cue_reinforce,

	/* timing (30 ticks/s) */
	FIREFIGHT_PREP_TICKS = 12 * TICKS_PER_SECOND,
	FIREFIGHT_FORTRESS_PREP_TICKS = 15 * TICKS_PER_SECOND,
	FIREFIGHT_ZONE_PREP_TICKS = 18 * TICKS_PER_SECOND,
	FIREFIGHT_ZONE_RELOCATE_TICKS = 16 * TICKS_PER_SECOND,
	FIREFIGHT_RESTART_PREP_TICKS = 8 * TICKS_PER_SECOND,
	FIREFIGHT_INTERMISSION_TICKS = 10 * TICKS_PER_SECOND,
	FIREFIGHT_GAME_OVER_TICKS = 12 * TICKS_PER_SECOND,
	FIREFIGHT_SPAWN_INTERVAL_TICKS = 15,
	FIREFIGHT_SWARM_SPAWN_INTERVAL_TICKS = 11,
	FIREFIGHT_CLEAN_ZONE_MAX_BREACH_TICKS = 3 * TICKS_PER_SECOND,
	FIREFIGHT_ZONE_ABANDON_GRACE_TICKS = 15, /* 0.5 s debounce before RETURN TO FORTRESS triggers */
	FIREFIGHT_ZONE_ABANDON_LIMIT_TICKS = 10 * TICKS_PER_SECOND,
	FIREFIGHT_ZONE_WIN_COUNT = 5,          /* Defend Zone: secure 5 hills to win */
	FIREFIGHT_ZONE_MAX_LOSSES = 3,         /* Defend Zone: 3 hills overrun = defeat */
	FIREFIGHT_FORTRESS_WIN_WAVES = 10,     /* Fortress: survive 10 waves to win */
	FIREFIGHT_ZONE_SQUAD_PAUSE_TICKS = 3 * TICKS_PER_SECOND + 15, /* 3.5 s breather between KotH reinforcement bursts */
	FIREFIGHT_BEAM_TELEGRAPH_TICKS = 24, /* 0.80 s beam charge before enemy materializes */
	FIREFIGHT_BEAM_DURATION_TICKS = 52,  /* ~1.73 s total slipspace beam effect */
	FIREFIGHT_AGGRO_INTERVAL_TICKS = 45,
	FIREFIGHT_RALLY_INTERVAL_TICKS = 30,
	FIREFIGHT_STUCK_CHECK_TICKS = 90,    /* 3 s interval */
	FIREFIGHT_STUCK_LIMIT_CHECKS = 4,    /* ~12 s stalled -> beam-relocate */
	FIREFIGHT_NAVPOINT_THRESHOLD = 3,
	FIREFIGHT_ZONE_RELOCATE_WAVES = 3,
	FIREFIGHT_ZONE_RING_SEGMENTS = 32,
	FIREFIGHT_BEAM_RING_SEGMENTS = 16,
	FIREFIGHT_PATHFINDING_WALKABLE_BIT = 6,

	/* HUD waypoint arrow indices (stock hud_globals->waypoint.arrows) */
	FIREFIGHT_NAV_ENEMY_ICON = 1,    /* default_red */
	FIREFIGHT_NAV_FORTRESS_ICON = 2, /* flag_blue */
	FIREFIGHT_NAV_ZONE_ICON = 8,     /* crown_blue */

	/* ai_script.c / actors.c internal enums */
	FIREFIGHT_FOLLOW_TARGET_PLAYERS = 1,
	FIREFIGHT_ACTOR_STATE_ALERT = 2,
	FIREFIGHT_UNIT_EFFECT_MAGIC_SIGHT = 3,

	/* wave phases */
	_firefight_phase_inactive = 0,
	_firefight_phase_prep,
	_firefight_phase_wave,
	_firefight_phase_intermission,
	_firefight_phase_game_over,
};

#define FIREFIGHT_SCORES_PATH "t:\\firefight_scores.txt"
#define FIREFIGHT_LEADERBOARD_PATH "t:\\firefight_leaderboard.txt"

/* Halo world scale: 1 wu ~= 3.05 m (Spartan sprint ~= 2.25 wu/s) */
#define FIREFIGHT_ZONE_RADIUS 4.2f
#define FIREFIGHT_ZONE_HOLD_BUFFER 1.5f
#define FIREFIGHT_ZONE_BELOW_Z 5.0f
#define FIREFIGHT_ZONE_ABOVE_Z 3.0f
#define FIREFIGHT_MIN_SPAWN_DISTANCE 11.0f
#define FIREFIGHT_MIN_PLAYER_DISTANCE 10.0f
#define FIREFIGHT_IDEAL_MIN_DISTANCE 14.0f
#define FIREFIGHT_IDEAL_MAX_DISTANCE 25.0f
#define FIREFIGHT_MAX_SPAWN_DISTANCE 36.0f
#define FIREFIGHT_ZONE_MIN_SPAWN_DISTANCE 12.0f
#define FIREFIGHT_ZONE_IDEAL_MIN_DISTANCE 15.0f
#define FIREFIGHT_ZONE_IDEAL_MAX_DISTANCE 26.0f
#define FIREFIGHT_ZONE_MAX_SPAWN_DISTANCE 38.0f
#define FIREFIGHT_INDOOR_MIN_SPAWN_DISTANCE 8.0f
#define FIREFIGHT_INDOOR_MIN_PLAYER_DISTANCE 7.5f
#define FIREFIGHT_INDOOR_IDEAL_MIN_DISTANCE 10.0f
#define FIREFIGHT_INDOOR_IDEAL_MAX_DISTANCE 16.5f
#define FIREFIGHT_INDOOR_MAX_SPAWN_DISTANCE 22.0f
#define FIREFIGHT_INDOOR_MAX_PATH_DISTANCE 26.0f
#define FIREFIGHT_OUTDOOR_MAX_PATH_DISTANCE 48.0f
#define FIREFIGHT_DEFEND_ZONE_MIN_DIST 8.0f
#define FIREFIGHT_DEFEND_ZONE_IDEAL_DIST 12.5f
#define FIREFIGHT_DEFEND_ZONE_MAX_DIST 18.0f
#define FIREFIGHT_DEFEND_ZONE_MAX_DZ 3.0f
#define FIREFIGHT_DEFEND_ZONE_MAX_PATH 28.0f
#define FIREFIGHT_ALLY_GUARD_RADIUS 2.0f
#define FIREFIGHT_STUCK_MOVE_EPSILON 0.60f
#define FIREFIGHT_STUCK_PLAYER_DISTANCE 16.0f
#define FIREFIGHT_STUCK_HIDDEN_DISTANCE 7.0f
#define FIREFIGHT_LOS_FLAGS (FLAG(_collision_test_structure_bit) | FLAG(_collision_test_objects_bit) | \
	_collision_test_objects_sight_blocking_flags | FLAG(_collision_test_front_facing_surfaces_bit) | \
	FLAG(_collision_test_back_facing_surfaces_bit))
#define FIREFIGHT_DOOR_BLOCK_FLAGS (FLAG(_collision_test_objects_bit) | FLAG(_collision_test_objects_machines_bit) | \
	FLAG(_collision_test_front_facing_surfaces_bit) | FLAG(_collision_test_back_facing_surfaces_bit))
#define FIREFIGHT_GLASS_CHECK_FLAGS (FLAG(_collision_test_structure_bit) | \
	FLAG(_collision_test_front_facing_surfaces_bit) | FLAG(_collision_test_back_facing_surfaces_bit))

/* ---------- structures */

struct firefight_spawn_point
{
	real_point3d position;
	long surface_index;
	short bsp_index;
	word pad;
};

struct firefight_enemy
{
	long actor_index;
	long unit_index;
	short tier;
	boolean is_swarm;
	boolean nav_marked;
	byte stuck_checks;
	real_point3d last_position;
	real best_player_dist_sq;
};

struct firefight_spawn_beam
{
	real_point3d position;
	real top_z;
	real facing;
	long variant_index;
	short tier;
	boolean materialized;
	boolean has_ceiling;
	unsigned long start_ms;
	long spawn_tick;
	long end_tick;
};

struct firefight_fx_beam
{
	real_point3d position;
	real top_z;
	short style;
	boolean has_ceiling;
	unsigned long start_ms;
	unsigned long duration_ms;
};

struct firefight_ally
{
	long actor_index;
	long unit_index;
	real_point3d rally_point;
	real_point3d rally_anchor;
	long rally_surface_index;
	boolean rally_valid;
};

struct firefight_variant_pool
{
	long variants[FIREFIGHT_MAX_VARIANTS_PER_TIER];
	short count;
};

struct firefight_leaderboard_entry
{
	char map_key[64];
	char mode_tag[12];
	char player_name[24];
	short wave;
	long score;
	long kills;
	short players;
	short allies;
};

/* keep the 82 KB A* workspace in static BSS rather than on a worker stack */
static struct path_state firefight_path_workspace;

static struct
{
	boolean active;
	short mode;
	short phase;
	long phase_end_tick;
	long last_countdown_second;
	long next_spawn_tick;
	long next_aggro_tick;
	long next_rally_tick;
	long next_stuck_tick;

	/* chosen arena start hub (varies each match across active BSP) */
	boolean has_arena_start;
	boolean arena_indoor;
	real_point3d arena_start;
	long arena_start_surface;
	long next_patrol_shift_tick;
	short sentinel_patrol_step;

	/* fortress / defend-zone objective anchor & 3D ring geometry */
	boolean zone_locked;
	boolean zone_breached;
	short zone_breach_count;
	long next_breach_alert_tick;
	boolean zone_abandoned;
	long zone_abandon_ticks;
	long last_abandon_second;
	boolean zone_defenders_in;
	boolean zone_contested;
	boolean zone_overrun_active;
	short zones_secured;
	short zones_lost;
	real zone_capture;           /* Defend Zone: 0..100% friendly capture progress */
	real zone_enemy_progress;    /* Defend Zone: 0..100% hostile takeover progress */
	short last_capture_milestone;
	long next_overrun_alert_tick;
	real fortress_integrity;     /* Fortress: 100..0% stronghold integrity */
	short last_integrity_warn;
	boolean match_victory;
	long victory_bonus;
	char end_reason[64];
	real_point3d zone_center;
	real zone_spire_top_z;
	long zone_surface_index;
	short zone_flag_index;
	long zone_beacon_object;
	real_point3d zone_ring[FIREFIGHT_ZONE_RING_SEGMENTS];
	boolean zone_ring_valid;

	/* wave & score state */
	short wave;
	short wave_kind;
	short remaining_to_spawn;
	short max_active;
	long spawn_interval_ticks;
	short lives;
	long kills;
	long score;
	long wave_breach_ticks;
	long total_zone_bonus;
	short last_remaining_announced;
	boolean starting_gear_checked;
	boolean no_allies_notified;
	boolean game_over_exited;

	/* per-map persistent records & Top-5 leaderboard */
	char map_key[64];
	short map_best_wave;
	long map_best_score;
	boolean new_wave_record;
	boolean new_score_record;
	struct firefight_leaderboard_entry map_top[FIREFIGHT_LEADERBOARD_TOP];
	short map_top_count;
	short last_run_rank;
	short peak_players;

	/* player death & join-in-progress tracking */
	boolean player_was_alive[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	boolean player_seen[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];

	/* active wave enemies & incoming Covenant/UNSC beams */
	struct firefight_enemy enemies[FIREFIGHT_MAX_ACTIVE];
	short enemy_count;
	struct firefight_spawn_beam beams[FIREFIGHT_MAX_BEAMS];
	short beam_count;
	struct firefight_fx_beam fx_beams[FIREFIGHT_MAX_FX_BEAMS];
	short fx_beam_count;
	long spawn_effect_tag;
	long supply_health_packs[FIREFIGHT_MAX_SUPPLY_PACKS];
	short supply_health_pack_count;

	/* allied AI squad (Marines, Sentinels on Forerunner maps, or Sangheili Elites on Flood maps) */
	struct firefight_ally allies[FIREFIGHT_MAX_ALLIES];
	short ally_count;
	short last_desired_allies;
	long ally_encounter_index;
	short ally_squad_index;
	long ally_variants[FIREFIGHT_MAX_ALLY_VARIANTS];
	short ally_variant_count;
	short ally_kind;

	/* map-discovered enemy encounter (for team/follow/magic-sight) */
	long encounter_index;
	short squad_index;
	short encounter_team;

	/* map-discovered actor_variant pools by difficulty tier */
	struct firefight_variant_pool tiers[FIREFIGHT_TIERS];
	boolean tier0_swarm_only;

	/* map-discovered spawn points */
	struct firefight_spawn_point spawn_points[FIREFIGHT_MAX_SPAWN_POINTS];
	short spawn_point_count;

	/* map-discovered supply items */
	long health_pack_tag;
	long overshield_tag;
	long camo_tag;
	long grenade_tags[4];
	short grenade_tag_count;
	long weapon_tags[FIREFIGHT_MAX_WEAPONS];
	short weapon_tag_count;

	/* deterministic local RNG */
	unsigned long rng;
} firefight;

/* ---------- helpers */

static unsigned long firefight_rand(
	void)
{
	firefight.rng = firefight.rng * 1664525UL + 1013904223UL;
	return (firefight.rng >> 16) & 0x7FFFUL;
}

static real firefight_distance_sq(
	real_point3d const *a,
	real_point3d const *b)
{
	real dx = a->x - b->x;
	real dy = a->y - b->y;
	real dz = a->z - b->z;

	return dx * dx + dy * dy + dz * dz;
}

static void firefight_ascii_to_wide(
	char const *text,
	wchar_t *wide,
	short capacity)
{
	short index = 0;

	if (!wide || capacity <= 0)
		return;
	if (text)
	{
		for (; index < capacity - 1 && text[index]; index++)
			wide[index] = (wchar_t)(unsigned char)text[index];
	}
	wide[index] = 0;
}

static void firefight_announce(
	char const *text)
{
	wchar_t wide[160];

	if (!text || !text[0])
		return;
	platform_log("Firefight: %s", text);
	firefight_ascii_to_wide(text, wide, (short)NUMBEROF(wide));
	hud_print_message(0, wide);
	if (game_connection() == _game_connection_network_server)
		network_chat_host_notice(text);
}

static short firefight_wave_kind_for(
	short wave)
{
	if (wave >= 5 && (wave % 5) == 0)
		return _firefight_wave_boss;
	if (wave >= 3 && (wave % 5) == 3)
		return _firefight_wave_swarm;
	if (wave >= 4 && (wave % 5) == 4)
		return _firefight_wave_strike;
	return _firefight_wave_normal;
}

static void firefight_extract_map_key(
	char *out,
	size_t out_size)
{
	struct network_game *net_game =
		game_connection() == _game_connection_network_server ? network_game_get_game() : NULL;
	char const *raw = (net_game && net_game->map.name[0]) ? net_game->map.name : main_get_map_name();
	char const *base;
	size_t len = 0;

	if (!out || out_size == 0)
		return;
	if (!raw || !raw[0])
	{
		snprintf(out, out_size, "unknown");
		return;
	}
	base = raw;
	while (*raw)
	{
		if (*raw == '\\' || *raw == '/')
			base = raw + 1;
		raw++;
	}
	while (base[len] && len + 1 < out_size)
	{
		char c = base[len];

		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
		else if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
			c = '_';
		out[len++] = c;
	}
	out[len] = '\0';
	if (len > 4 && strcmp(out + len - 4, ".map") == 0)
		out[len - 4] = '\0';
	if (!out[0])
		snprintf(out, out_size, "unknown");
}

static char const *firefight_mode_short_tag(
	void)
{
	if (firefight.mode == _firefight_mode_fortress)
		return "FORT";
	if (firefight.mode == _firefight_mode_zone)
		return "ZONE";
	return "SURV";
}

static void firefight_get_host_player_name(
	char *out,
	size_t out_size)
{
	struct data_iterator iterator;
	struct player_datum *player;
	size_t len = 0;

	if (!out || out_size == 0)
		return;
	out[0] = '\0';
	if (player_data)
	{
		data_iterator_new(&iterator, player_data);
		while ((player = (struct player_datum *)data_iterator_next(&iterator)) != NULL)
		{
			short i;

			if (player->quit_out_of_game)
				continue;
			for (i = 0; i < (short)NUMBEROF(player->name) && player->name[i] && len + 1 < out_size; i++)
			{
				wchar_t wc = player->name[i];
				char c = (wc >= 0x20 && wc <= 0x7E) ? (char)wc : '_';

				if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
					c = '_';
				out[len++] = c;
			}
			out[len] = '\0';
			if (len > 0)
				break;
		}
	}
	if (!out[0])
		snprintf(out, out_size, "Spartan");
}

static boolean firefight_leaderboard_better(
	struct firefight_leaderboard_entry const *a,
	struct firefight_leaderboard_entry const *b)
{
	if (a->score != b->score)
		return a->score > b->score;
	if (a->wave != b->wave)
		return a->wave > b->wave;
	return a->kills > b->kills;
}

static void firefight_load_leaderboard(
	void)
{
	FILE *file;
	char line[224];

	firefight.map_top_count = 0;
	firefight.last_run_rank = 0;
	if (!firefight.map_key[0])
		firefight_extract_map_key(firefight.map_key, sizeof(firefight.map_key));

	file = fopen(FIREFIGHT_LEADERBOARD_PATH, "r");
	if (!file)
		return;
	while (fgets(line, (int)sizeof(line), file))
	{
		struct firefight_leaderboard_entry entry;
		int wave = 0, players = 1, allies = 0;

		csmemset(&entry, 0, sizeof(entry));
		if (sscanf(line, "%63s %11s %d %ld %ld %d %d %23s",
			entry.map_key, entry.mode_tag, &wave, &entry.score, &entry.kills,
			&players, &allies, entry.player_name) == 8 &&
			strcmp(entry.map_key, firefight.map_key) == 0)
		{
			short pos = firefight.map_top_count;

			entry.wave = (short)MAX(wave, 1);
			entry.players = (short)PIN(players, 1, FIREFIGHT_MAX_COOP_PLAYERS);
			entry.allies = (short)PIN(allies, 0, FIREFIGHT_MAX_ALLIES);
			if (pos < FIREFIGHT_LEADERBOARD_TOP)
				firefight.map_top_count++;
			else if (!firefight_leaderboard_better(&entry, &firefight.map_top[FIREFIGHT_LEADERBOARD_TOP - 1]))
				continue;
			else
				pos = FIREFIGHT_LEADERBOARD_TOP - 1;

			while (pos > 0 && firefight_leaderboard_better(&entry, &firefight.map_top[pos - 1]))
			{
				firefight.map_top[pos] = firefight.map_top[pos - 1];
				pos--;
			}
			firefight.map_top[pos] = entry;
		}
	}
	fclose(file);
}

static short firefight_total_players(void);

static void firefight_record_leaderboard_run(
	void)
{
	struct firefight_leaderboard_entry others[FIREFIGHT_LEADERBOARD_MAX_ALL];
	struct firefight_leaderboard_entry current[FIREFIGHT_LEADERBOARD_TOP + 1];
	struct firefight_leaderboard_entry run;
	short other_count = 0;
	short cur_count = 0;
	short insert_pos;
	short index;
	FILE *file;

	if (!firefight.map_key[0])
		firefight_extract_map_key(firefight.map_key, sizeof(firefight.map_key));

	firefight.last_run_rank = 0;
	if (firefight.score <= 0 && firefight.kills <= 0 && firefight.wave <= 1)
	{
		firefight_load_leaderboard();
		return;
	}

	csmemset(&run, 0, sizeof(run));
	snprintf(run.map_key, sizeof(run.map_key), "%s", firefight.map_key);
	snprintf(run.mode_tag, sizeof(run.mode_tag), "%s", firefight_mode_short_tag());
	firefight_get_host_player_name(run.player_name, sizeof(run.player_name));
	run.wave = (short)MAX(firefight.wave, 1);
	run.score = MAX(firefight.score, 0L);
	run.kills = MAX(firefight.kills, 0L);
	run.players = (short)PIN(MAX(firefight.peak_players, firefight_total_players()),
		1, FIREFIGHT_MAX_COOP_PLAYERS);
	run.allies = (short)PIN(config_integer("game.firefight_allies"), 0, FIREFIGHT_MAX_ALLIES);

	file = fopen(FIREFIGHT_LEADERBOARD_PATH, "r");
	if (file)
	{
		char line[224];

		while (fgets(line, (int)sizeof(line), file))
		{
			struct firefight_leaderboard_entry entry;
			int wave = 0, players = 1, allies = 0;

			csmemset(&entry, 0, sizeof(entry));
			if (sscanf(line, "%63s %11s %d %ld %ld %d %d %23s",
				entry.map_key, entry.mode_tag, &wave, &entry.score, &entry.kills,
				&players, &allies, entry.player_name) != 8)
			{
				continue;
			}
			entry.wave = (short)MAX(wave, 1);
			entry.players = (short)PIN(players, 1, FIREFIGHT_MAX_COOP_PLAYERS);
			entry.allies = (short)PIN(allies, 0, FIREFIGHT_MAX_ALLIES);
			if (strcmp(entry.map_key, firefight.map_key) == 0)
			{
				short pos = cur_count;

				if (pos < FIREFIGHT_LEADERBOARD_TOP)
					cur_count++;
				else if (!firefight_leaderboard_better(&entry, &current[FIREFIGHT_LEADERBOARD_TOP - 1]))
					continue;
				else
					pos = FIREFIGHT_LEADERBOARD_TOP - 1;
				while (pos > 0 && firefight_leaderboard_better(&entry, &current[pos - 1]))
				{
					current[pos] = current[pos - 1];
					pos--;
				}
				current[pos] = entry;
			}
			else if (other_count < FIREFIGHT_LEADERBOARD_MAX_ALL - FIREFIGHT_LEADERBOARD_TOP)
			{
				others[other_count++] = entry;
			}
		}
		fclose(file);
	}

	insert_pos = cur_count;
	while (insert_pos > 0 && firefight_leaderboard_better(&run, &current[insert_pos - 1]))
	{
		current[insert_pos] = current[insert_pos - 1];
		insert_pos--;
	}
	current[insert_pos] = run;
	if (cur_count < FIREFIGHT_LEADERBOARD_TOP)
		cur_count++;
	if (insert_pos < FIREFIGHT_LEADERBOARD_TOP)
		firefight.last_run_rank = (short)(insert_pos + 1);

	firefight.map_top_count = cur_count;
	for (index = 0; index < cur_count; index++)
		firefight.map_top[index] = current[index];

	file = fopen(FIREFIGHT_LEADERBOARD_PATH, "w");
	if (file)
	{
		for (index = 0; index < other_count; index++)
		{
			fprintf(file, "%s %s %d %ld %ld %d %d %s\n",
				others[index].map_key, others[index].mode_tag,
				(int)others[index].wave, others[index].score, others[index].kills,
				(int)others[index].players, (int)others[index].allies,
				others[index].player_name);
		}
		for (index = 0; index < cur_count; index++)
		{
			fprintf(file, "%s %s %d %ld %ld %d %d %s\n",
				current[index].map_key, current[index].mode_tag,
				(int)current[index].wave, current[index].score, current[index].kills,
				(int)current[index].players, (int)current[index].allies,
				current[index].player_name);
		}
		fclose(file);
		platform_log("Firefight: recorded leaderboard run for %s (rank=#%d, wave=%d, score=%ld, kills=%ld)",
			firefight.map_key, (int)firefight.last_run_rank,
			(int)run.wave, run.score, run.kills);
	}
}

static void firefight_load_map_records(
	void)
{
	FILE *file;
	char line[160];

	firefight.map_best_wave = 0;
	firefight.map_best_score = 0;
	firefight.new_wave_record = FALSE;
	firefight.new_score_record = FALSE;
	firefight_extract_map_key(firefight.map_key, sizeof(firefight.map_key));
	firefight_load_leaderboard();

	file = fopen(FIREFIGHT_SCORES_PATH, "r");
	if (!file)
		return;
	while (fgets(line, (int)sizeof(line), file))
	{
		char key[64];
		int best_wave = 0;
		long best_score = 0;

		if (sscanf(line, "%63s %d %ld", key, &best_wave, &best_score) == 3 &&
			strcmp(key, firefight.map_key) == 0)
		{
			firefight.map_best_wave = (short)MAX(best_wave, 0);
			firefight.map_best_score = MAX(best_score, 0L);
			break;
		}
	}
	fclose(file);
}

static void firefight_update_and_save_records(
	boolean wave_cleared)
{
	struct firefight_score_entry
	{
		char key[64];
		int best_wave;
		long best_score;
	};
	struct firefight_score_entry entries[FIREFIGHT_MAX_SCORE_RECORDS];
	short entry_count = 0;
	boolean changed = FALSE;
	boolean found = FALSE;
	FILE *file;
	short index;

	if (!firefight.map_key[0])
		firefight_extract_map_key(firefight.map_key, sizeof(firefight.map_key));

	if ((wave_cleared || firefight.kills > 0 || firefight.wave > 1) &&
		firefight.wave > firefight.map_best_wave)
	{
		firefight.map_best_wave = firefight.wave;
		firefight.new_wave_record = TRUE;
		changed = TRUE;
	}
	if (firefight.score > 0 && firefight.score > firefight.map_best_score)
	{
		firefight.map_best_score = firefight.score;
		firefight.new_score_record = TRUE;
		changed = TRUE;
	}
	if (!changed)
		return;

	file = fopen(FIREFIGHT_SCORES_PATH, "r");
	if (file)
	{
		char line[160];

		while (entry_count < FIREFIGHT_MAX_SCORE_RECORDS && fgets(line, (int)sizeof(line), file))
		{
			char key[64];
			int best_wave = 0;
			long best_score = 0;

			if (sscanf(line, "%63s %d %ld", key, &best_wave, &best_score) == 3)
			{
				snprintf(entries[entry_count].key, sizeof(entries[entry_count].key), "%s", key);
				entries[entry_count].best_wave = best_wave;
				entries[entry_count].best_score = best_score;
				entry_count++;
			}
		}
		fclose(file);
	}
	for (index = 0; index < entry_count; index++)
	{
		if (strcmp(entries[index].key, firefight.map_key) == 0)
		{
			if (firefight.map_best_wave > entries[index].best_wave)
				entries[index].best_wave = firefight.map_best_wave;
			if (firefight.map_best_score > entries[index].best_score)
				entries[index].best_score = firefight.map_best_score;
			found = TRUE;
			break;
		}
	}
	if (!found && entry_count < FIREFIGHT_MAX_SCORE_RECORDS)
	{
		snprintf(entries[entry_count].key, sizeof(entries[entry_count].key), "%s", firefight.map_key);
		entries[entry_count].best_wave = firefight.map_best_wave;
		entries[entry_count].best_score = firefight.map_best_score;
		entry_count++;
	}
	file = fopen(FIREFIGHT_SCORES_PATH, "w");
	if (file)
	{
		for (index = 0; index < entry_count; index++)
		{
			fprintf(file, "%s %d %ld\n",
				entries[index].key, entries[index].best_wave, entries[index].best_score);
		}
		fclose(file);
		platform_log("Firefight: saved record for %s (best_wave=%d, best_score=%ld)",
			firefight.map_key, (int)firefight.map_best_wave, firefight.map_best_score);
	}
}

static void firefight_play_cue(
	short cue)
{
	long checkpoint_sound = hud_globals ? hud_globals->checkpoint_sound.index : NONE;

	switch (cue)
	{
	case _firefight_cue_tick:
		ui_play_audio_feedback_sound(0);
		break;
	case _firefight_cue_wave_start:
		if (checkpoint_sound != NONE)
			unspatialized_impulse_sound_new(checkpoint_sound, 0.9f);
		ui_play_audio_feedback_sound(1);
		break;
	case _firefight_cue_wave_clear:
		if (checkpoint_sound != NONE)
			unspatialized_impulse_sound_new(checkpoint_sound, 1.0f);
		ui_play_audio_feedback_sound(1);
		break;
	case _firefight_cue_lock:
		if (checkpoint_sound != NONE)
			unspatialized_impulse_sound_new(checkpoint_sound, 0.95f);
		else
			ui_play_audio_feedback_sound(1);
		break;
	case _firefight_cue_breach:
		ui_play_audio_feedback_sound(3);
		break;
	case _firefight_cue_reinforce:
		ui_play_audio_feedback_sound(1);
		break;
	}
}

/* clamps a vertical beam against indoor BSP ceilings; returns TRUE if indoors */
static boolean firefight_beam_ceiling_z(
	real_point3d const *base,
	real max_height,
	real *out_top_z)
{
	struct collision_bsp *bsp = global_collision_bsp_get();
	real_point3d origin;
	real_vector3d up;
	struct collision_bsp_test_vector_result hit;

	*out_top_z = base->z + max_height;
	if (!bsp || !base)
		return FALSE;
	origin = *base;
	origin.z += 0.55f;
	up.i = 0.0f;
	up.j = 0.0f;
	up.k = max_height;
	if (collision_bsp_test_vector(
		FLAG(_collision_test_front_facing_surfaces_bit) | FLAG(_collision_test_back_facing_surfaces_bit),
		bsp,
		0,
		NULL,
		&origin,
		&up,
		REAL_MAX,
		&hit))
	{
		real_point3d ceiling;

		point_from_line3d(&origin, &up, hit.t, &ceiling);
		if (ceiling.z > base->z + 1.1f)
		{
			*out_top_z = ceiling.z - 0.08f;
			return TRUE;
		}
	}
	return FALSE;
}

/* samples 5 upward BSP rays around center; returns TRUE if the arena is indoors */
static boolean firefight_check_indoor(
	real_point3d const *center)
{
	static real const offsets[5][2] = {
		{ 0.0f, 0.0f },
		{ 2.5f, 0.0f },
		{ -2.5f, 0.0f },
		{ 0.0f, 2.5f },
		{ 0.0f, -2.5f }
	};
	short hits = 0;
	short i;

	if (!center)
		return FALSE;
	for (i = 0; i < 5; i++)
	{
		real_point3d probe = *center;
		real top_z;

		probe.x += offsets[i][0];
		probe.y += offsets[i][1];
		if (firefight_beam_ceiling_z(&probe, 16.0f, &top_z))
			hits++;
	}
	return hits >= 3;
}

static void firefight_add_fx_beam(
	real_point3d const *position,
	short style,
	unsigned long duration_ms,
	real max_height)
{
	struct firefight_fx_beam *fx;

	if (!position)
		return;
	if (firefight.fx_beam_count >= FIREFIGHT_MAX_FX_BEAMS)
	{
		/* recycle the oldest FX beam slot */
		csmemmove(&firefight.fx_beams[0], &firefight.fx_beams[1],
			(size_t)(FIREFIGHT_MAX_FX_BEAMS - 1) * sizeof(firefight.fx_beams[0]));
		firefight.fx_beam_count = FIREFIGHT_MAX_FX_BEAMS - 1;
	}
	fx = &firefight.fx_beams[firefight.fx_beam_count++];
	fx->position = *position;
	fx->has_ceiling = firefight_beam_ceiling_z(position, max_height, &fx->top_z);
	fx->style = style;
	fx->start_ms = system_milliseconds();
	fx->duration_ms = duration_ms;
}

static void firefight_update_fx_beams(
	void)
{
	unsigned long now_ms = system_milliseconds();
	short index = 0;

	while (index < firefight.fx_beam_count)
	{
		if (now_ms - firefight.fx_beams[index].start_ms >= firefight.fx_beams[index].duration_ms)
		{
			firefight.fx_beams[index] = firefight.fx_beams[--firefight.fx_beam_count];
			continue;
		}
		index++;
	}
}

static short firefight_living_players(
	real_point3d *positions,
	long *unit_indices,
	short maximum)
{
	struct data_iterator iterator;
	struct player_datum *player;
	short count = 0;

	data_iterator_new(&iterator, player_data);
	while ((player = (struct player_datum *)data_iterator_next(&iterator)) != NULL)
	{
		struct object_datum *unit;

		if (player->unit_index == NONE || player->quit_out_of_game)
			continue;
		unit = object_try_and_get_and_verify_type(player->unit_index, _object_mask_unit);
		if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit))
			continue;
		if (count < maximum)
		{
			if (positions)
				positions[count] = unit->object.position;
			if (unit_indices)
				unit_indices[count] = player->unit_index;
			count++;
		}
	}
	return count;
}

static short firefight_total_players(
	void)
{
	struct data_iterator iterator;
	struct player_datum *player;
	short count = 0;

	data_iterator_new(&iterator, player_data);
	while ((player = (struct player_datum *)data_iterator_next(&iterator)) != NULL)
	{
		if (!player->quit_out_of_game)
			count++;
	}
	return MAX(count, 1);
}

/* ---------- navmesh & A* reachability helpers */

static boolean firefight_surface_is_walkable(
	struct structure_bsp const *structure,
	long surface_index)
{
	byte const *surfaces;

	if (!structure || !VALID_INDEX(surface_index, structure->pathfinding_surfaces.count))
		return FALSE;
	surfaces = (byte const *)structure->pathfinding_surfaces.address;
	return surfaces != NULL && TEST_FLAG(surfaces[surface_index], FIREFIGHT_PATHFINDING_WALKABLE_BIT);
}

static long firefight_find_walkable_surface(
	real_point3d const *point,
	real_point3d *out_ground)
{
	struct structure_bsp const *structure = global_structure_bsp_get();
	struct collision_bsp *bsp = global_collision_bsp_get();
	real_point3d origin;
	real_vector3d down;
	struct collision_bsp_test_vector_result result;

	if (!structure || !bsp || !point)
		return NONE;
	origin = *point;
	origin.z += 0.85f;
	down.i = 0.0f;
	down.j = 0.0f;
	down.k = -3.5f;
	if (!collision_bsp_test_vector(
		FLAG(_collision_test_front_facing_surfaces_bit),
		bsp,
		0,
		NULL,
		&origin,
		&down,
		REAL_MAX,
		&result))
	{
		return NONE;
	}
	if (!firefight_surface_is_walkable(structure, result.surface_index))
		return NONE;
	if (out_ground)
		point_from_line3d(&origin, &down, result.t, out_ground);
	return result.surface_index;
}

static long firefight_find_nearby_walkable_surface(
	real_point3d const *point,
	real_point3d *out_ground)
{
	long surface;
	short ring, step;

	surface = firefight_find_walkable_surface(point, out_ground);
	if (surface != NONE)
		return surface;
	for (ring = 0; ring < 2; ring++)
	{
		real radius = ring == 0 ? 1.2f : 2.4f;

		for (step = 0; step < 8; step++)
		{
			real angle = (real)step * (_pi * 2.0f / 8.0f);
			real_point3d probe = *point;

			probe.x += (real)cos(angle) * radius;
			probe.y += (real)sin(angle) * radius;
			surface = firefight_find_walkable_surface(&probe, out_ground);
			if (surface != NONE)
				return surface;
		}
	}
	return NONE;
}

/* tests a single torso-height path segment for a closed door or intact breakable glass */
static boolean firefight_segment_blocked_by_door_or_glass(
	real_point3d const *a,
	real_point3d const *b)
{
	struct collision_result hit;
	real_point3d origin;
	real_vector3d delta;

	origin = *a;
	origin.z += 0.65f;
	delta.i = b->x - a->x;
	delta.j = b->y - a->y;
	delta.k = (b->z + 0.65f) - origin.z;
	if (delta.i * delta.i + delta.j * delta.j + delta.k * delta.k < 0.04f)
		return FALSE;
	/* closed blast doors / gates are device_machine objects */
	if (collision_test_vector(FIREFIGHT_DOOR_BLOCK_FLAGS, &origin, &delta, NONE, &hit))
		return TRUE;
	/* intact breakable glass hits with breakables enabled, but misses when breakables are ignored */
	if (collision_test_vector(FIREFIGHT_GLASS_CHECK_FLAGS, &origin, &delta, NONE, &hit) &&
		!collision_test_vector(
			FIREFIGHT_GLASS_CHECK_FLAGS | FLAG(_collision_test_ignore_breakable_surfaces_bit),
			&origin, &delta, NONE, &hit))
	{
		return TRUE;
	}
	return FALSE;
}

static boolean firefight_path_reachable(
	real_point3d const *from,
	long from_surface,
	real_point3d const *to,
	long to_surface,
	real max_path_distance)
{
	struct structure_bsp const *structure = global_structure_bsp_get();
	struct path_input input;
	short node_index;
	short steps = 0;
	real_point3d prev_point;

	if (!from || !to ||
		!firefight_surface_is_walkable(structure, from_surface) ||
		!firefight_surface_is_walkable(structure, to_surface))
	{
		return FALSE;
	}
	path_input_new(&input, 0.35f, FALSE, NONE);
	path_input_set_start(&input, from, from_surface);
	if (max_path_distance > 0.0f)
		path_input_set_search_bounds(&input, max_path_distance);
	path_state_new(&input, &firefight_path_workspace, NULL);
	path_state_destination(&firefight_path_workspace, to, to_surface, 1.5f);
	if (!path_state_find(&firefight_path_workspace))
		return FALSE;

	node_index = firefight_path_workspace.closest_node_index;
	if (!VALID_INDEX(node_index, firefight_path_workspace.node_count))
		return TRUE;

	if (max_path_distance > 0.0f &&
		firefight_path_workspace.node_list[node_index].path_distance_from_origin > max_path_distance)
	{
		return FALSE;
	}

	/* walk the A* chain checking every hop for closed blast doors or intact breakable glass */
	prev_point = *to;
	while (VALID_INDEX(node_index, firefight_path_workspace.node_count) && steps < 64)
	{
		struct path_node const *node = &firefight_path_workspace.node_list[node_index];
		short parent = node->parent_node_index;

		if (firefight_segment_blocked_by_door_or_glass(&node->entry_point, &prev_point))
			return FALSE;
		prev_point = node->entry_point;
		if (parent == NONE || parent == node_index)
			break;
		node_index = parent;
		steps++;
	}
	if (firefight_segment_blocked_by_door_or_glass(from, &prev_point))
		return FALSE;
	return TRUE;
}

static boolean firefight_point_in_bsp_switch(
	real_point3d const *position)
{
	struct firefight_bsp_switch_volume
	{
		short trigger_volume_index;
		short source_structure_bsp_index;
		short destination_structure_bsp_index;
		short cutscene_flag_index;
	};
	struct scenario *scenario = global_scenario_get();
	long index;

	if (!scenario || !position)
		return FALSE;
	for (index = 0; index < scenario->bsp_switch_trigger_volumes.count; index++)
	{
		struct firefight_bsp_switch_volume *vol = TAG_BLOCK_GET_ELEMENT(
			&scenario->bsp_switch_trigger_volumes,
			index,
			struct firefight_bsp_switch_volume);

		if (vol && vol->source_structure_bsp_index == global_structure_bsp_index &&
			scenario_trigger_volume_test_point(vol->trigger_volume_index, position))
		{
			return TRUE;
		}
	}
	return FALSE;
}

/* ---------- tag & scenario discovery (generic across all campaign maps) */

static void firefight_add_variant(
	short tier,
	long variant_index)
{
	struct firefight_variant_pool *pool;
	short index;

	if (tier < 0 || tier >= FIREFIGHT_TIERS || variant_index == NONE)
		return;
	pool = &firefight.tiers[tier];
	for (index = 0; index < pool->count; index++)
	{
		if (pool->variants[index] == variant_index)
			return;
	}
	if (pool->count < FIREFIGHT_MAX_VARIANTS_PER_TIER)
		pool->variants[pool->count++] = variant_index;
}

static boolean firefight_weapon_is_explosive(
	long weapon_tag_index)
{
	struct weapon_definition *wdef;
	struct weapon_trigger_definition *trig;
	struct projectile_definition *pdef;

	if (weapon_tag_index == NONE)
		return FALSE;
	wdef = weapon_definition_get(weapon_tag_index);
	if (!wdef || wdef->weapon.triggers.count <= 0)
		return FALSE;
	trig = TAG_BLOCK_GET_ELEMENT(&wdef->weapon.triggers, 0, struct weapon_trigger_definition);
	if (!trig || trig->projectile.index == NONE)
		return FALSE;
	pdef = projectile_definition_get(trig->projectile.index);
	if (!pdef)
		return FALSE;
	if (pdef->projectile.danger_radius >= 1.5f)
		return TRUE;
	/* Halo 1 rockets and fuel-rod cannons have danger_radius == 0 and detonate via
	projectile.effect with no direct bullet impact_damage (unlike AR/Pistol/Shotgun/
	Sniper/Plasma/Needler) */
	if (pdef->projectile.effect.index != NONE && pdef->projectile.impact_damage.index == NONE)
	{
		if (wdef->weapon.magazines.count > 0)
		{
			struct weapon_magazine_definition *mdef = TAG_BLOCK_GET_ELEMENT(
				&wdef->weapon.magazines, 0, struct weapon_magazine_definition);

			if (mdef && mdef->rounds_loaded_maximum > 4)
				return FALSE;
		}
		return TRUE;
	}
	return FALSE;
}

static short firefight_classify_variant(
	long variant_index,
	boolean is_major)
{
	struct actor_variant_definition *variant;
	struct actor_definition *actor;
	boolean swarm;
	real shield;

	if (variant_index == NONE)
		return NONE;
	variant = actor_variant_definition_get(variant_index);
	if (!variant || variant->actor_reference.index == NONE || variant->unit_reference.index == NONE)
		return NONE;
	actor = actor_definition_get(variant->actor_reference.index);
	if (!actor || !VALID_INDEX(actor->type, NUMBER_OF_ACTOR_TYPES))
		return NONE;
	/* match actors.c swarm sanity check so actor_place never rejects it */
	swarm = TEST_FLAG(actor->flags, _actor_definition_swarm_actor_bit);
	if (swarm != actor_type_get_swarm(actor->type))
		return NONE;
	shield = variant->unit.maximum_shield_vitality;
	switch (actor->type)
	{
	case _actor_grunt:
	case _actor_jackal:
	case _actor_infection_form:
		return is_major ? 1 : 0;
	case _actor_combat_form:
		/* separate Rocket Flood into Tier 3 and shielded Elite Combat Forms into Tier 2
		using native projectile danger_radius & shield/vitality (never tag names) */
		if (variant->ranged_combat.reference.index != NONE &&
			variant->ranged_combat.reference.group_tag == WEAPON_DEFINITION_TAG &&
			firefight_weapon_is_explosive(variant->ranged_combat.reference.index))
		{
			return 3;
		}
		if (is_major || shield >= 30.0f || variant->unit.maximum_body_vitality > 100.0f)
			return 2;
		return 1;
	case _actor_carrier_form:
		return 2;
	case _actor_sentinel:
		return is_major ? 2 : 1;
	case _actor_elite:
		if (is_major || shield > 125.0f || variant->unit.maximum_body_vitality > 125.0f)
			return 2;
		return 1;
	case _actor_assassin:
		return 2;
	case _actor_hunter:
		return 3;
	default:
		/* skip marines, crew, monitors, engineers, mounted weapons */
		return NONE;
	}
}

static void firefight_add_ally_variant(
	long variant_index)
{
	short index;

	if (variant_index == NONE)
		return;
	for (index = 0; index < firefight.ally_variant_count; index++)
	{
		if (firefight.ally_variants[index] == variant_index)
			return;
	}
	if (firefight.ally_variant_count < FIREFIGHT_MAX_ALLY_VARIANTS)
		firefight.ally_variants[firefight.ally_variant_count++] = variant_index;
}

static boolean firefight_variant_is_ally(
	long variant_index,
	short allow_mode)
{
	struct actor_variant_definition *variant;
	struct actor_definition *actor;
	struct unit_definition *unit_def;
	struct animation_graph *graph;
	boolean swarm;

	if (variant_index == NONE)
		return FALSE;
	variant = actor_variant_definition_get(variant_index);
	if (!variant || variant->actor_reference.index == NONE ||
		variant->unit_reference.index == NONE)
	{
		return FALSE;
	}
	actor = actor_definition_get(variant->actor_reference.index);
	if (!actor || !VALID_INDEX(actor->type, NUMBER_OF_ACTOR_TYPES))
		return FALSE;
	swarm = TEST_FLAG(actor->flags, _actor_definition_swarm_actor_bit);
	if (swarm != actor_type_get_swarm(actor->type))
		return FALSE;
	/* reject scripted cutscene/wounded variants (e.g. sitting or suicidal Marines)
	whose animation graph only defines a single seat and would T-pose in combat */
	unit_def = unit_definition_get(variant->unit_reference.index);
	if (!unit_def || unit_def->object.animation_graph.index == NONE)
		return FALSE;
	graph = animation_graph_definition_get(unit_def->object.animation_graph.index);
	if (!graph || graph->unit_seats.count < 2)
		return FALSE;
	/* Sentinels carry an integrated Sentinel Beam on their unit tag so
	ranged_combat.reference can legitimately be NONE */
	if (allow_mode == 2)
		return actor->type == _actor_sentinel;
	if (variant->ranged_combat.reference.index == NONE)
		return FALSE;
	if (allow_mode == 3)
		return actor->type == _actor_elite;
	if (actor->type == _actor_marine)
		return TRUE;
	return allow_mode == 1 && actor->type == _actor_crew;
}

static boolean firefight_variant_is_sentinel(
	long variant_index)
{
	struct actor_variant_definition *variant;
	struct actor_definition *actor;

	if (variant_index == NONE)
		return FALSE;
	variant = actor_variant_definition_get(variant_index);
	if (!variant || variant->actor_reference.index == NONE)
		return FALSE;
	actor = actor_definition_get(variant->actor_reference.index);
	return actor != NULL && actor->type == _actor_sentinel;
}

static boolean firefight_variant_is_elite(
	long variant_index)
{
	struct actor_variant_definition *variant;
	struct actor_definition *actor;

	if (variant_index == NONE)
		return FALSE;
	variant = actor_variant_definition_get(variant_index);
	if (!variant || variant->actor_reference.index == NONE)
		return FALSE;
	actor = actor_definition_get(variant->actor_reference.index);
	return actor != NULL && actor->type == _actor_elite;
}

static boolean firefight_variant_is_swarm(
	long variant_index)
{
	struct actor_variant_definition *variant;
	struct actor_definition *actor;

	if (variant_index == NONE)
		return FALSE;
	variant = actor_variant_definition_get(variant_index);
	if (!variant || variant->actor_reference.index == NONE)
		return FALSE;
	actor = actor_definition_get(variant->actor_reference.index);
	return actor != NULL && TEST_FLAG(actor->flags, _actor_definition_swarm_actor_bit);
}

static void firefight_discover_variants(
	struct scenario *scenario)
{
	long index;
	short tier;
	short non_sentinel_enemies = 0;
	short non_elite_enemies = 0;

	firefight.ally_kind = _firefight_ally_marines;
	firefight.tier0_swarm_only = FALSE;

	for (index = 0; index < scenario->ai_actor_palette.count; index++)
	{
		struct tag_reference *ref = TAG_BLOCK_GET_ELEMENT(
			&scenario->ai_actor_palette, index, struct tag_reference);
		long variant_index;

		if (!ref || ref->index == NONE)
			continue;
		variant_index = ref->index;
		tier = firefight_classify_variant(variant_index, FALSE);
		if (tier != NONE)
		{
			struct actor_variant_definition *variant = actor_variant_definition_get(variant_index);

			firefight_add_variant(tier, variant_index);
			if (variant && variant->major_upgrade_reference.index != NONE)
			{
				short major_tier = firefight_classify_variant(variant->major_upgrade_reference.index, TRUE);

				if (major_tier != NONE)
					firefight_add_variant(major_tier, variant->major_upgrade_reference.index);
			}
		}
		else if (firefight_variant_is_ally(variant_index, 0))
		{
			struct actor_variant_definition *variant = actor_variant_definition_get(variant_index);

			firefight_add_ally_variant(variant_index);
			if (variant && variant->major_upgrade_reference.index != NONE &&
				firefight_variant_is_ally(variant->major_upgrade_reference.index, 0))
			{
				firefight_add_ally_variant(variant->major_upgrade_reference.index);
			}
		}
	}
	/* fall back to armed crew if the map has no armed Marine variants */
	if (firefight.ally_variant_count == 0)
	{
		for (index = 0; index < scenario->ai_actor_palette.count; index++)
		{
			struct tag_reference *ref = TAG_BLOCK_GET_ELEMENT(
				&scenario->ai_actor_palette, index, struct tag_reference);

			if (ref && ref->index != NONE && firefight_variant_is_ally(ref->index, 1))
				firefight_add_ally_variant(ref->index);
		}
	}
	/* count non-Sentinel and non-Elite enemy variants before deciding on ally fallbacks */
	for (tier = 0; tier < FIREFIGHT_TIERS; tier++)
	{
		short i;

		for (i = 0; i < firefight.tiers[tier].count; i++)
		{
			if (!firefight_variant_is_sentinel(firefight.tiers[tier].variants[i]))
				non_sentinel_enemies++;
			if (!firefight_variant_is_elite(firefight.tiers[tier].variants[i]))
				non_elite_enemies++;
		}
	}
	/* on Marine-less Forerunner maps (e.g. The Library, Two Betrayals, The Maw) where
	Flood/Covenant are present, recruit the map's Forerunner Sentinels as allied wingmen
	and keep Sentinels out of the enemy pool while allies are enabled */
	if (firefight.ally_variant_count == 0 && non_sentinel_enemies > 0)
	{
		for (index = 0; index < scenario->ai_actor_palette.count; index++)
		{
			struct tag_reference *ref = TAG_BLOCK_GET_ELEMENT(
				&scenario->ai_actor_palette, index, struct tag_reference);

			if (ref && ref->index != NONE && firefight_variant_is_ally(ref->index, 2))
				firefight_add_ally_variant(ref->index);
		}
		if (firefight.ally_variant_count > 0)
		{
			firefight.ally_kind = _firefight_ally_sentinels;
			if (config_integer("game.firefight_allies") > 0)
			{
				for (tier = 0; tier < FIREFIGHT_TIERS; tier++)
				{
					struct firefight_variant_pool *pool = &firefight.tiers[tier];
					short i = 0;

					while (i < pool->count)
					{
						if (firefight_variant_is_sentinel(pool->variants[i]))
						{
							pool->variants[i] = pool->variants[--pool->count];
							continue;
						}
						i++;
					}
				}
			}
		}
	}
	/* on maps with neither Marines/Crew nor Sentinels (e.g. Keyes) where Flood/other
	enemies exist alongside Elites, recruit the map's armed Sangheili Elites as allied
	warriors and remove Covenant Elites from the enemy pool while allies are enabled */
	if (firefight.ally_variant_count == 0 && non_elite_enemies > 0)
	{
		for (index = 0; index < scenario->ai_actor_palette.count; index++)
		{
			struct tag_reference *ref = TAG_BLOCK_GET_ELEMENT(
				&scenario->ai_actor_palette, index, struct tag_reference);

			if (ref && ref->index != NONE && firefight_variant_is_ally(ref->index, 3))
				firefight_add_ally_variant(ref->index);
		}
		if (firefight.ally_variant_count > 0)
		{
			firefight.ally_kind = _firefight_ally_elites;
			if (config_integer("game.firefight_allies") > 0)
			{
				for (tier = 0; tier < FIREFIGHT_TIERS; tier++)
				{
					struct firefight_variant_pool *pool = &firefight.tiers[tier];
					short i = 0;

					while (i < pool->count)
					{
						if (firefight_variant_is_elite(pool->variants[i]))
						{
							pool->variants[i] = pool->variants[--pool->count];
							continue;
						}
						i++;
					}
				}
			}
		}
	}
	/* detect Flood maps whose Tier 0 only contains swarm Infection Forms so Wave 1
	mixes in Combat/Carrier forms instead of sending only tiny crawlers */
	if (firefight.tiers[0].count > 0)
	{
		short i;
		boolean all_swarm = TRUE;

		for (i = 0; i < firefight.tiers[0].count; i++)
		{
			if (!firefight_variant_is_swarm(firefight.tiers[0].variants[i]))
			{
				all_swarm = FALSE;
				break;
			}
		}
		firefight.tier0_swarm_only = all_swarm;
	}
}

static void firefight_add_spawn_point(
	real_point3d const *position,
	short bsp_index)
{
	short index;

	if (bsp_index != NONE && bsp_index != global_structure_bsp_index)
		return;
	if (firefight.spawn_point_count >= FIREFIGHT_MAX_SPAWN_POINTS)
		return;
	/* deduplicate spots closer than 2.0 world units so tight indoor BSPs keep rich coverage */
	for (index = 0; index < firefight.spawn_point_count; index++)
	{
		if (firefight_distance_sq(&firefight.spawn_points[index].position, position) < 4.0f)
			return;
	}
	firefight.spawn_points[firefight.spawn_point_count].position = *position;
	firefight.spawn_points[firefight.spawn_point_count].surface_index = NONE;
	firefight.spawn_points[firefight.spawn_point_count].bsp_index = bsp_index;
	firefight.spawn_point_count++;
}

static void firefight_discover_encounters_and_spawns(
	struct scenario *scenario)
{
	long enc_index;
	long fallback_encounter = NONE;
	short fallback_squad = 0;
	short fallback_team = NONE;
	long fallback_ally_encounter = NONE;
	long sentinel_ally_bsp = NONE;
	long sentinel_ally_any = NONE;
	long spare_ally_bsp = NONE;
	long spare_ally_any = NONE;
	long braindead_ally_encounter = NONE;

	firefight.encounter_index = NONE;
	firefight.squad_index = 0;
	firefight.encounter_team = NONE;
	firefight.ally_encounter_index = NONE;
	firefight.ally_squad_index = 0;

	for (enc_index = 0; enc_index < scenario->ai_encounters.count; enc_index++)
	{
		struct encounter_definition *enc_def = TAG_BLOCK_GET_ELEMENT(
			&scenario->ai_encounters, enc_index, struct encounter_definition);
		short bsp_index;
		long sq_index, fp_index;
		boolean in_active_bsp;
		boolean braindead;
		boolean is_3d;
		boolean is_human_team;
		boolean is_enemy;
		long datum = NONE;

		if (!enc_def)
			continue;
		bsp_index = TEST_FLAG(enc_def->flags, _encounter_manual_structure_bsp_index_bit) ?
			enc_def->manual_structure_bsp_reference_index :
			enc_def->runtime_structure_bsp_reference_index;
		in_active_bsp = (bsp_index == global_structure_bsp_index || bsp_index == NONE);
		braindead = TEST_FLAG(enc_def->flags, _encounter_braindead_bit);
		is_3d = TEST_FLAG(enc_def->flags, _encounter_3d_firing_positions_bit);
		is_human_team = enc_def->team_index == _game_team_human ||
			enc_def->team_index == _game_team_player ||
			game_team_is_ally(_game_team_player, enc_def->team_index);
		is_enemy = !is_human_team && game_team_is_enemy(_game_team_player, enc_def->team_index);

		if (enc_def->squads.count > 0)
		{
			struct data_iterator enc_iter;
			struct encounter_datum *enc_datum;

			data_iterator_new(&enc_iter, encounter_data);
			while ((enc_datum = (struct encounter_datum *)data_iterator_next(&enc_iter)) != NULL)
			{
				if (DATUM_INDEX_TO_ABSOLUTE_INDEX(enc_iter.datum_index) == enc_index)
				{
					datum = enc_iter.datum_index;
					break;
				}
			}
		}

		/* pick a valid ground enemy encounter to own our Firefight actors */
		if (datum != NONE && is_enemy && !braindead)
		{
			if (firefight.encounter_index == NONE && in_active_bsp && !is_3d)
			{
				firefight.encounter_index = datum;
				firefight.squad_index = 0;
				firefight.encounter_team = enc_def->team_index;
			}
			else if (fallback_encounter == NONE)
			{
				fallback_encounter = datum;
				fallback_squad = 0;
				fallback_team = enc_def->team_index;
			}
		}

		/* pick a distinct encounter for allied UNSC Marines (or 3D encounter for
		allied Forerunner Sentinels on Marine-less Forerunner maps) */
		if (datum != NONE && datum != firefight.encounter_index)
		{
			if (firefight.ally_kind == _firefight_ally_sentinels && is_3d && !braindead)
			{
				if (sentinel_ally_bsp == NONE && in_active_bsp)
					sentinel_ally_bsp = datum;
				else if (sentinel_ally_any == NONE)
					sentinel_ally_any = datum;
			}
			if (is_human_team)
			{
				if (!braindead && firefight.ally_encounter_index == NONE && in_active_bsp)
					firefight.ally_encounter_index = datum;
				else if (!braindead && fallback_ally_encounter == NONE)
					fallback_ally_encounter = datum;
				else if (braindead && braindead_ally_encounter == NONE)
					braindead_ally_encounter = datum;
			}
			else if (!braindead)
			{
				if (spare_ally_bsp == NONE && in_active_bsp)
					spare_ally_bsp = datum;
				else if (spare_ally_any == NONE)
					spare_ally_any = datum;
			}
			else if (braindead_ally_encounter == NONE)
			{
				braindead_ally_encounter = datum;
			}
		}

		/* collect valid ground AI positions from active-BSP encounters only (skipping
		inactive BSPs and mid-air 3D flying firing positions so multi-BSP maps like
		Two Betrayals, AotCR, Keyes and The Maw never exhaust the 512-slot pool) */
		if (in_active_bsp && !is_3d)
		{
			for (sq_index = 0; sq_index < enc_def->squads.count; sq_index++)
			{
				struct squad_definition *squad = TAG_BLOCK_GET_ELEMENT(
					&enc_def->squads, sq_index, struct squad_definition);
				long loc_index;

				if (!squad)
					continue;
				for (loc_index = 0; loc_index < squad->starting_locations.count; loc_index++)
				{
					struct actor_starting_location *loc = TAG_BLOCK_GET_ELEMENT(
						&squad->starting_locations, loc_index, struct actor_starting_location);

					if (loc)
						firefight_add_spawn_point(&loc->position, bsp_index);
				}
			}
			for (fp_index = 0; fp_index < enc_def->firing_positions.count; fp_index++)
			{
				struct firing_position_definition *fp = TAG_BLOCK_GET_ELEMENT(
					&enc_def->firing_positions, fp_index, struct firing_position_definition);

				if (fp)
					firefight_add_spawn_point(&fp->position, bsp_index);
			}
		}
	}

	if (firefight.encounter_index == NONE)
	{
		firefight.encounter_index = fallback_encounter;
		firefight.squad_index = fallback_squad;
		firefight.encounter_team = fallback_team;
	}
	if (firefight.ally_kind == _firefight_ally_sentinels)
	{
		if (sentinel_ally_bsp != NONE && sentinel_ally_bsp != firefight.encounter_index)
			firefight.ally_encounter_index = sentinel_ally_bsp;
		else if (sentinel_ally_any != NONE && sentinel_ally_any != firefight.encounter_index)
			firefight.ally_encounter_index = sentinel_ally_any;
	}
	if (firefight.ally_encounter_index == NONE || firefight.ally_encounter_index == firefight.encounter_index)
		firefight.ally_encounter_index = fallback_ally_encounter;
	if (firefight.ally_encounter_index == NONE || firefight.ally_encounter_index == firefight.encounter_index)
		firefight.ally_encounter_index = spare_ally_bsp;
	if (firefight.ally_encounter_index == NONE || firefight.ally_encounter_index == firefight.encounter_index)
		firefight.ally_encounter_index = spare_ally_any;
	if (firefight.ally_encounter_index == NONE || firefight.ally_encounter_index == firefight.encounter_index)
		firefight.ally_encounter_index = braindead_ally_encounter;
	if (firefight.ally_encounter_index == firefight.encounter_index)
		firefight.ally_encounter_index = NONE;

	/* also include the scenario's own player starting locations as candidate hubs */
	for (enc_index = 0; enc_index < scenario->players.count; enc_index++)
	{
		struct player_starting_location *psl = TAG_BLOCK_GET_ELEMENT(
			&scenario->players, enc_index, struct player_starting_location);

		if (psl)
			firefight_add_spawn_point(&psl->position, psl->structure_bsp_reference_index);
	}
	/* fallback for sparse maps: if fewer than 12 active-BSP ground spots were found,
	also sample 3D encounters in the active BSP (snapped down to walkable floor below) */
	if (firefight.spawn_point_count < 12)
	{
		for (enc_index = 0; enc_index < scenario->ai_encounters.count; enc_index++)
		{
			struct encounter_definition *enc_def = TAG_BLOCK_GET_ELEMENT(
				&scenario->ai_encounters, enc_index, struct encounter_definition);
			short bsp_index;
			long fp_index;

			if (!enc_def || !TEST_FLAG(enc_def->flags, _encounter_3d_firing_positions_bit))
				continue;
			bsp_index = TEST_FLAG(enc_def->flags, _encounter_manual_structure_bsp_index_bit) ?
				enc_def->manual_structure_bsp_reference_index :
				enc_def->runtime_structure_bsp_reference_index;
			if (bsp_index != global_structure_bsp_index && bsp_index != NONE)
				continue;
			for (fp_index = 0; fp_index < enc_def->firing_positions.count; fp_index++)
			{
				struct firing_position_definition *fp = TAG_BLOCK_GET_ELEMENT(
					&enc_def->firing_positions, fp_index, struct firing_position_definition);

				if (fp)
					firefight_add_spawn_point(&fp->position, bsp_index);
			}
		}
	}

	/* snap every active-BSP spawn point onto a real walkable navmesh surface */
	{
		short sp_index;
		short walkable_count = 0;

		for (sp_index = 0; sp_index < firefight.spawn_point_count; sp_index++)
		{
			struct firefight_spawn_point *sp = &firefight.spawn_points[sp_index];
			real_point3d grounded;
			long surf;

			if (sp->bsp_index != NONE && sp->bsp_index != global_structure_bsp_index)
				continue;
			surf = firefight_find_walkable_surface(&sp->position, &grounded);
			if (surf != NONE)
			{
				sp->position = grounded;
				sp->surface_index = surf;
				walkable_count++;
			}
		}
		platform_log("Firefight: %d/%d spawn spots have walkable navmesh surfaces in BSP %d",
			(int)walkable_count, (int)firefight.spawn_point_count, (int)global_structure_bsp_index);
	}
}

static boolean firefight_equipment_has_duration(
	long tag_index)
{
	struct equipment_definition *def = tag_index != NONE ? equipment_definition_get(tag_index) : NULL;

	return def != NULL && (short)(def->equipment.powerup_time * 30.0f) > 0;
}

static void firefight_try_add_equipment(
	long tag_index)
{
	struct equipment_definition *def;
	boolean valid_time;
	short i;

	if (tag_index == NONE)
		return;
	def = equipment_definition_get(tag_index);
	if (!def)
		return;
	/* players.c silently skips powerups whose powerup_time * 30 <= 0; prefer
	tags with positive powerup_time over decorative variants */
	valid_time = (short)(def->equipment.powerup_time * 30.0f) > 0;
	switch (def->equipment.powerup_type)
	{
	case _equipment_powerup_health:
		if (firefight.health_pack_tag == NONE ||
			(valid_time && !firefight_equipment_has_duration(firefight.health_pack_tag)))
		{
			firefight.health_pack_tag = tag_index;
		}
		break;
	case _equipment_powerup_overshield:
		if (firefight.overshield_tag == NONE ||
			(valid_time && !firefight_equipment_has_duration(firefight.overshield_tag)))
		{
			firefight.overshield_tag = tag_index;
		}
		break;
	case _equipment_powerup_active_camouflage:
		if (firefight.camo_tag == NONE ||
			(valid_time && !firefight_equipment_has_duration(firefight.camo_tag)))
		{
			firefight.camo_tag = tag_index;
		}
		break;
	case _equipment_powerup_grenade:
		for (i = 0; i < firefight.grenade_tag_count; i++)
		{
			if (firefight.grenade_tags[i] == tag_index)
				return;
		}
		if (firefight.grenade_tag_count < (short)NUMBEROF(firefight.grenade_tags))
			firefight.grenade_tags[firefight.grenade_tag_count++] = tag_index;
		break;
	}
}

static void firefight_try_add_weapon(
	long tag_index)
{
	struct weapon_definition *wdef;
	struct weapon_trigger_definition *trig;
	short i;

	if (tag_index == NONE || firefight.weapon_tag_count >= FIREFIGHT_MAX_WEAPONS)
		return;
	for (i = 0; i < firefight.weapon_tag_count; i++)
	{
		if (firefight.weapon_tags[i] == tag_index)
			return;
	}
	wdef = weapon_definition_get(tag_index);
	if (!wdef)
		return;
	/* require first-person model, animations and a projectile trigger so AI-only
	weapons (Energy Sword, Hunter cannon, Sentinel beam) and flag/oddball are skipped */
	if (wdef->weapon.interface_definition.first_person_model.index == NONE ||
		wdef->weapon.interface_definition.first_person_animations.index == NONE ||
		wdef->weapon.triggers.count <= 0)
	{
		return;
	}
	trig = TAG_BLOCK_GET_ELEMENT(&wdef->weapon.triggers, 0, struct weapon_trigger_definition);
	if (!trig || trig->projectile.index == NONE)
		return;
	firefight.weapon_tags[firefight.weapon_tag_count++] = tag_index;
}

static void firefight_discover_supplies(
	struct scenario *scenario)
{
	struct game_globals *globals = scenario_get_game_globals();
	long index;

	firefight.health_pack_tag = NONE;
	firefight.overshield_tag = NONE;
	firefight.camo_tag = NONE;
	firefight.grenade_tag_count = 0;
	firefight.weapon_tag_count = 0;

	for (index = 0; index < scenario->equipment_palette.count; index++)
	{
		struct scenario_object_palette_entry *entry = TAG_BLOCK_GET_ELEMENT(
			&scenario->equipment_palette, index, struct scenario_object_palette_entry);

		if (entry && entry->reference.index != NONE)
			firefight_try_add_equipment(entry->reference.index);
	}
	if (globals)
	{
		for (index = 0; index < globals->cheat_powerups.count; index++)
		{
			struct tag_reference *ref = TAG_BLOCK_GET_ELEMENT(
				&globals->cheat_powerups, index, struct tag_reference);

			if (ref && ref->index != NONE && ref->group_tag == EQUIPMENT_DEFINITION_TAG)
				firefight_try_add_equipment(ref->index);
		}
	}

	/* discover player-usable weapons from scenario palette, actor variants and map globals */
	for (index = 0; index < scenario->weapon_palette.count; index++)
	{
		struct scenario_object_palette_entry *entry = TAG_BLOCK_GET_ELEMENT(
			&scenario->weapon_palette, index, struct scenario_object_palette_entry);

		if (entry && entry->reference.index != NONE)
			firefight_try_add_weapon(entry->reference.index);
	}
	for (index = 0; index < scenario->ai_actor_palette.count; index++)
	{
		struct tag_reference *ref = TAG_BLOCK_GET_ELEMENT(
			&scenario->ai_actor_palette, index, struct tag_reference);
		struct actor_variant_definition *variant;

		if (!ref || ref->index == NONE)
			continue;
		variant = actor_variant_definition_get(ref->index);
		if (!variant)
			continue;
		if (variant->ranged_combat.reference.index != NONE &&
			variant->ranged_combat.reference.group_tag == WEAPON_DEFINITION_TAG)
		{
			firefight_try_add_weapon(variant->ranged_combat.reference.index);
		}
		if (variant->major_upgrade_reference.index != NONE)
		{
			struct actor_variant_definition *major =
				actor_variant_definition_get(variant->major_upgrade_reference.index);

			if (major && major->ranged_combat.reference.index != NONE &&
				major->ranged_combat.reference.group_tag == WEAPON_DEFINITION_TAG)
			{
				firefight_try_add_weapon(major->ranged_combat.reference.index);
			}
		}
	}
	if (globals)
	{
		for (index = 0; index < globals->weapon_list.count; index++)
		{
			struct tag_reference *ref = TAG_BLOCK_GET_ELEMENT(
				&globals->weapon_list, index, struct tag_reference);

			if (ref && ref->index != NONE && ref->group_tag == WEAPON_DEFINITION_TAG)
				firefight_try_add_weapon(ref->index);
		}
	}
}

/* ---------- AI encounter & navpoint management */

static void firefight_configure_encounter(
	void)
{
	struct encounter_datum *encounter;

	if (firefight.encounter_index == NONE)
		return;
	encounter_force_activate(firefight.encounter_index);
	encounter = encounter_try_and_get(firefight.encounter_index);
	if (!encounter)
		return;
	if (encounter->team_index == _game_team_default ||
		encounter->team_index == _game_team_human ||
		encounter->team_index == _game_team_player)
	{
		encounter->team_index = _game_team_covenant;
		ai_update_team_status();
	}
	encounter->force_active = TRUE;
	encounter->active = TRUE;
	encounter->blind = FALSE;
	encounter->deaf = FALSE;
	encounter->stand_down = FALSE;
	encounter->respawn_enabled = FALSE;
	encounter->playfighting = FALSE;
	encounter->follow_target_type = FIREFIGHT_FOLLOW_TARGET_PLAYERS;
	encounter->follow_target_distance = 0.0f;
}

static void firefight_configure_ally_encounter(
	void)
{
	struct encounter_datum *encounter;

	if (firefight.ally_encounter_index == NONE)
		return;
	encounter_force_activate(firefight.ally_encounter_index);
	encounter = encounter_try_and_get(firefight.ally_encounter_index);
	if (!encounter)
		return;
	if (encounter->team_index != _game_team_human)
	{
		encounter->team_index = _game_team_human;
		ai_update_team_status();
	}
	encounter->force_active = TRUE;
	encounter->active = TRUE;
	encounter->blind = FALSE;
	encounter->deaf = FALSE;
	encounter->stand_down = FALSE;
	encounter->respawn_enabled = FALSE;
	encounter->playfighting = FALSE;
	encounter->follow_target_type = FIREFIGHT_FOLLOW_TARGET_PLAYERS;
	encounter->follow_target_distance = 2.0f;
}

static void firefight_prune_allies(
	void)
{
	short index = 0;

	while (index < firefight.ally_count)
	{
		struct firefight_ally *ally = &firefight.allies[index];
		struct object_datum *unit = object_try_and_get_and_verify_type(ally->unit_index, _object_mask_unit);

		if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit))
		{
			firefight.allies[index] = firefight.allies[--firefight.ally_count];
			continue;
		}
		index++;
	}
}

static short firefight_nav_icon(
	short preferred,
	short fallback)
{
	if (hud_globals)
	{
		if (preferred >= 0 && preferred < hud_globals->waypoint.arrows.count)
			return preferred;
		if (fallback >= 0 && fallback < hud_globals->waypoint.arrows.count)
			return fallback;
	}
	return 0;
}

static void firefight_clear_zone_marker(
	void)
{
	firefight.zone_ring_valid = FALSE;
	firefight.zone_breached = FALSE;
	firefight.zone_breach_count = 0;
	firefight.zone_surface_index = NONE;
	if (firefight.zone_flag_index != NONE)
	{
		hud_deactivate_team_nav_point_with_flag(_game_team_player, firefight.zone_flag_index);
		firefight.zone_flag_index = NONE;
	}
	if (firefight.zone_beacon_object != NONE)
	{
		struct object_datum *obj = object_try_and_get_and_verify_type(
			firefight.zone_beacon_object, _object_mask_item);

		hud_deactivate_team_nav_point_with_object(_game_team_player, firefight.zone_beacon_object);
		if (obj && obj->object.parent_object_index == NONE)
			object_delete(firefight.zone_beacon_object);
		firefight.zone_beacon_object = NONE;
	}
}

/* pre-sample a terrain-hugging 3D perimeter ring once whenever a zone locks */
static void firefight_build_zone_ring(
	void)
{
	struct collision_bsp *bsp = global_collision_bsp_get();
	short index;

	firefight.zone_ring_valid = FALSE;
	if (!firefight.zone_locked)
		return;
	for (index = 0; index < FIREFIGHT_ZONE_RING_SEGMENTS; index++)
	{
		real angle = (real)index * (_pi * 2.0f / (real)FIREFIGHT_ZONE_RING_SEGMENTS);
		real_point3d pt;

		pt.x = firefight.zone_center.x + (real)cos(angle) * FIREFIGHT_ZONE_RADIUS;
		pt.y = firefight.zone_center.y + (real)sin(angle) * FIREFIGHT_ZONE_RADIUS;
		pt.z = firefight.zone_center.z;
		if (bsp)
		{
			real_point3d origin = pt;
			real_vector3d down;
			struct collision_bsp_test_vector_result hit;

			origin.z += 2.5f;
			down.i = 0.0f;
			down.j = 0.0f;
			down.k = -8.5f;
			if (collision_bsp_test_vector(
				FLAG(_collision_test_front_facing_surfaces_bit),
				bsp,
				0,
				NULL,
				&origin,
				&down,
				REAL_MAX,
				&hit))
			{
				real_point3d ground;

				point_from_line3d(&origin, &down, hit.t, &ground);
				pt.z = PIN(ground.z,
					firefight.zone_center.z - FIREFIGHT_ZONE_BELOW_Z,
					firefight.zone_center.z + 2.5f);
			}
		}
		firefight.zone_ring[index] = pt;
	}
	firefight_beam_ceiling_z(&firefight.zone_center, 6.5f, &firefight.zone_spire_top_z);
	firefight.zone_ring_valid = TRUE;
}

/* empty item anchor is only needed to give remote unmodified OpenCE co-op clients
Halo's native HUD crown/flag waypoint; solo players already see the 3D KotH beacon */
static boolean firefight_needs_zone_beacon(
	void)
{
	return global_network_game_server_get() != NULL && firefight_total_players() > 1;
}

static void firefight_spawn_zone_beacon(
	void)
{
	long tag_index = firefight.weapon_tag_count > 0 ? firefight.weapon_tags[0] : firefight.health_pack_tag;
	struct object_placement_data placement;
	long obj_index;
	struct object_datum *obj;
	short icon;

	if (tag_index == NONE || !firefight_needs_zone_beacon())
		return;
	object_placement_data_new(&placement, tag_index, NONE);
	placement.position = firefight.zone_center;
	placement.position.z += 0.25f;
	obj_index = object_new(&placement);
	if (obj_index == NONE)
		return;
	obj = object_try_and_get_and_verify_type(obj_index, _object_mask_item);
	if (obj)
	{
		struct item_datum *item = (struct item_datum *)obj;

		SET_FLAG(item->item.flags, _item_does_not_accelerate_bit, TRUE);
		item->item.last_owned_time = game_time_get();
	}
	if (object_try_and_get_and_verify_type(obj_index, _object_mask_weapon))
	{
		struct weapon_datum *weapon = weapon_get(obj_index);

		/* empty beacon weapon so it marks the fortress without granting free ammo */
		weapon->weapon.age = 1.0f;
		weapon->weapon.magazines[0].rounds_total = 0;
		weapon->weapon.magazines[0].rounds_loaded = 0;
		weapon->weapon.magazines[1].rounds_total = 0;
		weapon->weapon.magazines[1].rounds_loaded = 0;
	}
	firefight.zone_beacon_object = obj_index;
	icon = firefight.mode == _firefight_mode_zone ?
		firefight_nav_icon(FIREFIGHT_NAV_ZONE_ICON, FIREFIGHT_NAV_FORTRESS_ICON) :
		firefight_nav_icon(FIREFIGHT_NAV_FORTRESS_ICON, 0);
	hud_activate_team_nav_point_with_object(icon, _game_team_player, obj_index, 1.6f);
}

static void firefight_set_zone_marker(
	void)
{
	short icon;

	if (!firefight.zone_locked)
		return;
	firefight_build_zone_ring();
	if (firefight.zone_flag_index != NONE)
	{
		icon = firefight.mode == _firefight_mode_zone ?
			firefight_nav_icon(FIREFIGHT_NAV_ZONE_ICON, FIREFIGHT_NAV_FORTRESS_ICON) :
			firefight_nav_icon(FIREFIGHT_NAV_FORTRESS_ICON, 0);
		hud_activate_team_nav_point_with_flag(icon, _game_team_player, firefight.zone_flag_index, 1.4f);
	}
	else
	{
		firefight_spawn_zone_beacon();
	}
}

static void firefight_maintain_zone_beacon(
	void)
{
	struct object_datum *obj;

	if (!firefight.zone_locked || firefight.zone_flag_index != NONE)
		return;
	if (!firefight_needs_zone_beacon())
	{
		if (firefight.zone_beacon_object != NONE)
		{
			obj = object_try_and_get_and_verify_type(firefight.zone_beacon_object, _object_mask_item);
			hud_deactivate_team_nav_point_with_object(_game_team_player, firefight.zone_beacon_object);
			if (obj && obj->object.parent_object_index == NONE)
				object_delete(firefight.zone_beacon_object);
			firefight.zone_beacon_object = NONE;
		}
		return;
	}
	if (firefight.zone_beacon_object != NONE)
	{
		obj = object_try_and_get_and_verify_type(firefight.zone_beacon_object, _object_mask_item);
		if (obj && obj->object.parent_object_index == NONE &&
			firefight_distance_sq(&obj->object.position, &firefight.zone_center) < 9.0f)
		{
			((struct item_datum *)obj)->item.last_owned_time = game_time_get();
			return;
		}
		hud_deactivate_team_nav_point_with_object(_game_team_player, firefight.zone_beacon_object);
		if (obj && obj->object.parent_object_index == NONE)
			object_delete(firefight.zone_beacon_object);
		firefight.zone_beacon_object = NONE;
	}
	firefight_spawn_zone_beacon();
}

static void firefight_update_ally_rally_points(
	boolean force)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	long player_units[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count;
	short index;

	if (firefight.ally_count <= 0)
		return;
	player_count = firefight_living_players(players, player_units, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	if (!firefight.zone_locked && player_count <= 0)
		return;

	for (index = 0; index < firefight.ally_count; index++)
	{
		struct firefight_ally *ally = &firefight.allies[index];
		short player_slot = player_count > 0 ? (short)(index % player_count) : 0;
		real_point3d base = firefight.zone_locked ?
			firefight.zone_center : players[player_slot];
		boolean need_update = force || !ally->rally_valid ||
			ally->rally_surface_index == NONE ||
			firefight_distance_sq(&base, &ally->rally_anchor) > 1.44f;

		if (need_update)
		{
			real angle = (real)index * (_pi * 2.0f / (real)MAX(firefight.ally_count, 1));
			real radius = firefight.zone_locked ? 2.8f : 2.2f;
			real_point3d desired = base;
			real_point3d spot;
			real_point3d grounded;
			long surf = NONE;

			if (firefight.ally_kind == _firefight_ally_sentinels)
			{
				angle += (real)(firefight.sentinel_patrol_step & 7) * (_pi * 2.0f / 8.0f);
				radius = firefight.zone_locked ? 3.0f : 2.6f;
			}
			desired.x += (real)cos(angle) * radius;
			desired.y += (real)sin(angle) * radius;
			if (coop_enemies_spread_position(&desired, (short)(index + 1), NULL, &spot))
				surf = firefight_find_walkable_surface(&spot, &grounded);
			if (surf == NONE)
				surf = firefight_find_nearby_walkable_surface(&desired, &grounded);
			if (surf == NONE)
				surf = firefight_find_nearby_walkable_surface(&base, &grounded);
			if (surf == NONE && firefight.zone_locked && firefight.zone_surface_index != NONE)
			{
				grounded = firefight.zone_center;
				surf = firefight.zone_surface_index;
			}
			if (surf == NONE && !firefight.zone_locked && player_count > 0)
			{
				long psurf = biped_find_pathfinding_surface_index(player_units[player_slot], &grounded);

				if (firefight_surface_is_walkable(global_structure_bsp_get(), psurf))
					surf = psurf;
			}
			if (surf != NONE)
			{
				ally->rally_point = grounded;
				ally->rally_surface_index = surf;
				ally->rally_anchor = base;
				ally->rally_valid = TRUE;
			}
		}
		if (ally->actor_index != NONE && ally->unit_index != NONE && ally->rally_valid)
		{
			struct object_datum *unit = object_try_and_get_and_verify_type(ally->unit_index, _object_mask_unit);

			if (unit && firefight_distance_sq(&unit->object.position, &ally->rally_point) > 9.0f)
			{
				actor_set_active(ally->actor_index, TRUE);
				actor_set_dormant(ally->actor_index, FALSE);
			}
		}
	}
}

/* counts how many outer-ring walkable spawn points are genuinely A*-connected to hub */
static short firefight_count_reachable_spawns(
	real_point3d const *hub,
	long hub_surface,
	real min_dist,
	real max_dist,
	real max_path,
	short stop_at)
{
	short index;
	short tested = 0;
	short reachable = 0;
	short start_offset;

	if (firefight.spawn_point_count <= 0 || hub_surface == NONE)
		return 0;
	start_offset = (short)(firefight_rand() % (unsigned long)firefight.spawn_point_count);
	for (index = 0; index < firefight.spawn_point_count && tested < 10 && reachable < stop_at; index++)
	{
		short idx = (short)((start_offset + index) % firefight.spawn_point_count);
		struct firefight_spawn_point const *sp = &firefight.spawn_points[idx];
		real dsq;

		if (sp->surface_index == NONE)
			continue;
		if (sp->bsp_index != NONE && sp->bsp_index != global_structure_bsp_index)
			continue;
		dsq = firefight_distance_sq(&sp->position, hub);
		if (dsq < min_dist * min_dist || dsq > max_dist * max_dist)
			continue;
		if ((real)fabs(sp->position.z - hub->z) > 6.0f)
			continue;
		tested++;
		if (firefight_path_reachable(&sp->position, sp->surface_index, hub, hub_surface, max_path))
			reachable++;
	}
	return reachable;
}

/* picks a varied, well-connected starting arena hub in the active BSP */
static boolean firefight_pick_start_arena(
	void)
{
	short hub_indices[12];
	real hub_scores[12];
	short hub_count = 0;
	short index, other;

	firefight.has_arena_start = FALSE;
	firefight.arena_start_surface = NONE;
	if (firefight.spawn_point_count <= 0)
		return FALSE;

	for (index = 0; index < firefight.spawn_point_count; index++)
	{
		struct firefight_spawn_point const *sp = &firefight.spawn_points[index];
		struct location loc;
		short near_cover = 0;
		short outer_ring = 0;
		short zone_targets = 0;
		real score;
		boolean too_close = FALSE;
		short k;

		if (sp->surface_index == NONE)
			continue;
		if (sp->bsp_index != NONE && sp->bsp_index != global_structure_bsp_index)
			continue;
		if (firefight_point_in_bsp_switch(&sp->position))
			continue;
		scenario_location_from_point(&loc, &sp->position);
		if (loc.cluster_index == NONE)
			continue;

		for (other = 0; other < firefight.spawn_point_count; other++)
		{
			struct firefight_spawn_point const *op = &firefight.spawn_points[other];
			real dsq, dz;

			if (other == index || op->surface_index == NONE)
				continue;
			if (op->bsp_index != NONE && op->bsp_index != global_structure_bsp_index)
				continue;
			dsq = firefight_distance_sq(&sp->position, &op->position);
			dz = (real)fabs(op->position.z - sp->position.z);
			if (dsq <= 100.0f && dz <= 2.5f)
				near_cover++;
			if (dsq >= 64.0f && dsq <= 1156.0f && dz <= 5.5f)
				outer_ring++;
			if (dsq >= FIREFIGHT_DEFEND_ZONE_MIN_DIST * FIREFIGHT_DEFEND_ZONE_MIN_DIST &&
				dsq <= FIREFIGHT_DEFEND_ZONE_MAX_DIST * FIREFIGHT_DEFEND_ZONE_MAX_DIST &&
				dz <= FIREFIGHT_DEFEND_ZONE_MAX_DZ)
			{
				zone_targets++;
			}
		}
		if (outer_ring < (firefight.spawn_point_count < 40 ? 2 : 4))
			continue;
		if (firefight.mode == _firefight_mode_zone && zone_targets < 1)
			continue;
		score = (real)MIN(near_cover, 12) * 3.0f +
			(real)MIN(outer_ring, 20) * 2.0f +
			(real)MIN(zone_targets, 10) * 3.5f +
			(real)(firefight_rand() % 30);

		/* keep hubs spatially diverse (>= 12 wu apart) so matches vary across the map */
		for (k = 0; k < hub_count; k++)
		{
			if (firefight_distance_sq(&sp->position, &firefight.spawn_points[hub_indices[k]].position) < 144.0f)
			{
				if (score > hub_scores[k])
				{
					hub_indices[k] = index;
					hub_scores[k] = score;
				}
				too_close = TRUE;
				break;
			}
		}
		if (too_close)
			continue;

		if (hub_count < (short)NUMBEROF(hub_indices))
		{
			hub_indices[hub_count] = index;
			hub_scores[hub_count] = score;
			hub_count++;
		}
		else
		{
			short worst = 0;

			for (k = 1; k < hub_count; k++)
			{
				if (hub_scores[k] < hub_scores[worst])
					worst = k;
			}
			if (score > hub_scores[worst])
			{
				hub_indices[worst] = index;
				hub_scores[worst] = score;
			}
		}
	}

	/* randomly test diverse top hubs with real A* reachability proofs */
	while (hub_count > 0)
	{
		short pick_slot = (short)(firefight_rand() % (unsigned long)hub_count);
		struct firefight_spawn_point const *hub = &firefight.spawn_points[hub_indices[pick_slot]];
		boolean zone_ok = TRUE;

		hub_indices[pick_slot] = hub_indices[hub_count - 1];
		hub_scores[pick_slot] = hub_scores[hub_count - 1];
		hub_count--;

		{
			boolean hub_indoor = firefight_check_indoor(&hub->position);
			real sp_min = hub_indoor ? FIREFIGHT_INDOOR_MIN_SPAWN_DISTANCE : 12.0f;
			real sp_max = hub_indoor ? FIREFIGHT_INDOOR_MAX_SPAWN_DISTANCE : 34.0f;
			real sp_path = hub_indoor ? FIREFIGHT_INDOOR_MAX_PATH_DISTANCE : 48.0f;
			short min_reach = firefight.spawn_point_count < 40 ? 1 : 2;

			if (firefight_count_reachable_spawns(
				&hub->position, hub->surface_index, sp_min, sp_max, sp_path, 3) < min_reach)
			{
				continue;
			}
		}
		if (firefight.mode == _firefight_mode_zone)
		{
			zone_ok = FALSE;
			for (other = 0; other < firefight.spawn_point_count; other++)
			{
				struct firefight_spawn_point const *zp = &firefight.spawn_points[other];
				real dsq;

				if (zp->surface_index == NONE)
					continue;
				if (zp->bsp_index != NONE && zp->bsp_index != global_structure_bsp_index)
					continue;
				dsq = firefight_distance_sq(&hub->position, &zp->position);
				if (dsq < FIREFIGHT_DEFEND_ZONE_MIN_DIST * FIREFIGHT_DEFEND_ZONE_MIN_DIST ||
					dsq > FIREFIGHT_DEFEND_ZONE_MAX_DIST * FIREFIGHT_DEFEND_ZONE_MAX_DIST ||
					(real)fabs(zp->position.z - hub->position.z) > FIREFIGHT_DEFEND_ZONE_MAX_DZ)
				{
					continue;
				}
				if (firefight_path_reachable(
					&hub->position, hub->surface_index,
					&zp->position, zp->surface_index,
					FIREFIGHT_DEFEND_ZONE_MAX_PATH))
				{
					zone_ok = TRUE;
					break;
				}
			}
		}
		if (!zone_ok)
			continue;

		firefight.arena_start = hub->position;
		firefight.arena_start_surface = hub->surface_index;
		firefight.has_arena_start = TRUE;
		firefight.arena_indoor = firefight_check_indoor(&hub->position);
		platform_log("Firefight: Arena Start selected at (%.1f, %.1f, %.1f) surf=%ld indoor=%d",
			firefight.arena_start.x, firefight.arena_start.y, firefight.arena_start.z,
			firefight.arena_start_surface, (int)firefight.arena_indoor);
		return TRUE;
	}
	return FALSE;
}

static void firefight_orient_players_toward(
	real_point3d const *face_target)
{
	struct data_iterator iterator;
	struct player_datum *player;

	if (!face_target)
		return;
	data_iterator_new(&iterator, player_data);
	while ((player = (struct player_datum *)data_iterator_next(&iterator)) != NULL)
	{
		struct unit_datum *unit;
		real_vector3d forward;

		if (player->unit_index == NONE || player->quit_out_of_game)
			continue;
		unit = (struct unit_datum *)object_try_and_get_and_verify_type(player->unit_index, _object_mask_unit);
		if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit))
			continue;
		forward.i = face_target->x - unit->object.position.x;
		forward.j = face_target->y - unit->object.position.y;
		forward.k = 0.0f;
		if (normalize3d(&forward) > 0.01f)
		{
			unit->unit.desired_facing_vector = forward;
			unit->unit.desired_aiming_vector = forward;
			unit->unit.desired_looking_vector = forward;
			if (player->local_player_index != NONE)
				player_control_set_facing(player->local_player_index, &forward);
		}
	}
}

static void firefight_teleport_players_to(
	real_point3d const *center,
	real_point3d const *face_target)
{
	struct data_iterator iterator;
	struct player_datum *player;
	short slot = 0;

	if (!center)
		return;
	data_iterator_new(&iterator, player_data);
	while ((player = (struct player_datum *)data_iterator_next(&iterator)) != NULL)
	{
		struct unit_datum *unit;
		real_point3d spot = *center;
		real_point3d safe_spot;

		if (player->unit_index == NONE || player->quit_out_of_game)
			continue;
		unit = (struct unit_datum *)object_try_and_get_and_verify_type(player->unit_index, _object_mask_unit);
		if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit))
			continue;
		if (slot > 0)
		{
			if (!coop_enemies_spread_position(center, (short)(slot + 1), NULL, &spot))
				coop_enemies_fallback_position(center, (short)(slot + 1), &spot);
		}
		spot.z += 0.1f;
		/* dry-run biped_fix_position and BSP-switch check so player_teleport never pseudo-kills;
		on maps like Two Betrayals (c40) where player_start[0] lies outside BSP 0, fall back to
		direct teleport onto the verified walkable hub if the player is stranded outside any cluster */
		if (biped_fix_position(player->unit_index, NONE, &spot, &safe_spot, 2.0f, FALSE, TRUE, TRUE) &&
			!firefight_point_in_bsp_switch(&safe_spot))
		{
			if (player_teleport(iterator.datum_index, NONE, &safe_spot) &&
				player->local_player_index != NONE)
			{
				observer_obsolete_position(player->local_player_index);
			}
		}
		else if (unit->object.location.cluster_index == NONE && !firefight_point_in_bsp_switch(&spot))
		{
			if (player_teleport(iterator.datum_index, NONE, &spot) &&
				player->local_player_index != NONE)
			{
				observer_obsolete_position(player->local_player_index);
			}
		}
		slot++;
	}
	if (face_target)
		firefight_orient_players_toward(face_target);
}

static boolean firefight_pick_defend_zone(
	boolean relocating)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	real_point3d prev_center = firefight.zone_center;
	boolean had_prev = relocating && firefight.zone_locked;
	real_point3d ref;
	long ref_surface = NONE;
	short pass;

	if (firefight.spawn_point_count <= 0)
		return FALSE;

	if (had_prev)
	{
		ref = prev_center;
		ref_surface = firefight.zone_surface_index;
		if (ref_surface == NONE)
			ref_surface = firefight_find_nearby_walkable_surface(&ref, &ref);
	}
	else if (firefight.has_arena_start)
	{
		ref = firefight.arena_start;
		ref_surface = firefight.arena_start_surface;
	}
	else if (player_count > 0)
	{
		ref = players[0];
		ref_surface = firefight_find_nearby_walkable_surface(&players[0], &ref);
	}
	else
	{
		return FALSE;
	}

	/* pass 0: realistic 8-18 wu (~25-55m), gentle slope, A*-verified walkable;
	pass 1: slightly wider fallback for very tight or sparse maps */
	for (pass = 0; pass < 2; pass++)
	{
		real min_dist = pass == 0 ?
			(relocating ? 10.0f : FIREFIGHT_DEFEND_ZONE_MIN_DIST) : 6.0f;
		real max_dist = pass == 0 ?
			(relocating ? 22.0f : FIREFIGHT_DEFEND_ZONE_MAX_DIST) : 26.0f;
		real ideal_dist = relocating ? 15.0f : FIREFIGHT_DEFEND_ZONE_IDEAL_DIST;
		real max_dz = pass == 0 ? FIREFIGHT_DEFEND_ZONE_MAX_DZ : 5.0f;
		real max_path = pass == 0 ?
			(relocating ? 34.0f : FIREFIGHT_DEFEND_ZONE_MAX_PATH) : 42.0f;
		short best_indices[10];
		real best_scores[10];
		short best_count = 0;
		short index, other;

		for (index = 0; index < firefight.spawn_point_count; index++)
		{
			struct firefight_spawn_point const *sp = &firefight.spawn_points[index];
			struct location loc;
			real dsq, dist, dz, elev, score;
			short near_cover = 0;
			short outer_ring = 0;

			if (sp->surface_index == NONE)
				continue;
			if (sp->bsp_index != NONE && sp->bsp_index != global_structure_bsp_index)
				continue;
			if (firefight_point_in_bsp_switch(&sp->position))
				continue;
			scenario_location_from_point(&loc, &sp->position);
			if (loc.cluster_index == NONE)
				continue;
			if (had_prev && firefight_distance_sq(&sp->position, &prev_center) < 100.0f)
				continue;
			dsq = firefight_distance_sq(&sp->position, &ref);
			if (dsq < min_dist * min_dist || dsq > max_dist * max_dist)
				continue;
			elev = sp->position.z - ref.z;
			dz = (real)fabs(elev);
			if (dz > max_dz)
				continue;

			for (other = 0; other < firefight.spawn_point_count; other++)
			{
				struct firefight_spawn_point const *op = &firefight.spawn_points[other];
				real odsq;

				if (other == index || op->surface_index == NONE)
					continue;
				if (op->bsp_index != NONE && op->bsp_index != global_structure_bsp_index)
					continue;
				odsq = firefight_distance_sq(&sp->position, &op->position);
				if (odsq <= 100.0f)
					near_cover++;
				else if (odsq >= 144.0f && odsq <= 1296.0f &&
					(real)fabs(op->position.z - sp->position.z) <= 6.0f)
					outer_ring++;
			}
			if (outer_ring < (pass == 0 ? (firefight.spawn_point_count < 40 ? 2 : 4) : 1))
				continue;

			dist = (real)sqrt(dsq);
			score = 60.0f - (real)fabs(dist - ideal_dist) * 3.0f;
			score += PIN(elev * 2.0f, -4.0f, 5.0f);
			score += (real)MIN(near_cover, 10) * 2.5f + (real)MIN(outer_ring, 16) * 1.5f;
			score += (real)(firefight_rand() % 14);

			if (best_count < (short)NUMBEROF(best_indices))
			{
				best_indices[best_count] = index;
				best_scores[best_count] = score;
				best_count++;
			}
			else
			{
				short worst = 0;
				short k;

				for (k = 1; k < best_count; k++)
				{
					if (best_scores[k] < best_scores[worst])
						worst = k;
				}
				if (score > best_scores[worst])
				{
					best_indices[worst] = index;
					best_scores[worst] = score;
				}
			}
		}

		/* verify A* reachability from player/start AND from outer-ring enemy spawns */
		while (best_count > 0)
		{
			short pick_slot = 0;
			short k;
			struct firefight_spawn_point const *cand;

			for (k = 1; k < best_count; k++)
			{
				if (best_scores[k] > best_scores[pick_slot])
					pick_slot = k;
			}
			cand = &firefight.spawn_points[best_indices[pick_slot]];
			best_indices[pick_slot] = best_indices[best_count - 1];
			best_scores[pick_slot] = best_scores[best_count - 1];
			best_count--;

			if (ref_surface != NONE &&
				!firefight_path_reachable(&ref, ref_surface, &cand->position, cand->surface_index, max_path))
			{
				continue;
			}
			if (pass == 0)
			{
				boolean cand_indoor = firefight_check_indoor(&cand->position);
				real sp_min = cand_indoor ? FIREFIGHT_INDOOR_MIN_SPAWN_DISTANCE : 12.0f;
				real sp_max = cand_indoor ? FIREFIGHT_INDOOR_MAX_SPAWN_DISTANCE : 36.0f;
				real sp_path = cand_indoor ? FIREFIGHT_INDOOR_MAX_PATH_DISTANCE : 50.0f;

				if (firefight_count_reachable_spawns(
					&cand->position, cand->surface_index, sp_min, sp_max, sp_path, 2) < 2)
				{
					continue;
				}
			}

			firefight_clear_zone_marker();
			{
				struct scenario *scenario = global_scenario_get();
				long f;
				real chosen_dist = (real)sqrt(firefight_distance_sq(&cand->position, &ref));

				firefight.zone_center = cand->position;
				firefight.zone_surface_index = cand->surface_index;
				firefight.zone_locked = TRUE;
				firefight.zone_flag_index = NONE;
				firefight.arena_indoor = firefight_check_indoor(&firefight.zone_center);

				if (scenario)
				{
					real best_flag_sq = 12.25f;

					for (f = 0; f < scenario->cutscene_flags.count; f++)
					{
						struct scenario_cutscene_flag *flag = TAG_BLOCK_GET_ELEMENT(
							&scenario->cutscene_flags, f, struct scenario_cutscene_flag);

						if (flag)
						{
							real fdsq = firefight_distance_sq(&flag->position, &firefight.zone_center);

							if (fdsq < best_flag_sq)
							{
								best_flag_sq = fdsq;
								firefight.zone_flag_index = (short)f;
							}
						}
					}
				}
				firefight_set_zone_marker();
				firefight_update_ally_rally_points(TRUE);
				platform_log("Firefight: Defend Zone set at (%.1f, %.1f, %.1f) dist=%.1fwu dz=%.1fwu surf=%ld flag=%d",
					firefight.zone_center.x, firefight.zone_center.y, firefight.zone_center.z,
					chosen_dist, firefight.zone_center.z - ref.z,
					firefight.zone_surface_index, (int)firefight.zone_flag_index);
			}
			return TRUE;
		}
	}
	return FALSE;
}

static void firefight_lock_fortress_at_players(
	void)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	real_point3d grounded;
	long surf;

	if (player_count <= 0)
		return;
	firefight_clear_zone_marker();
	surf = firefight_find_nearby_walkable_surface(&players[0], &grounded);
	firefight.zone_center = surf != NONE ? grounded : players[0];
	firefight.zone_surface_index = surf;
	firefight.zone_locked = TRUE;
	firefight.zone_flag_index = NONE;
	firefight.arena_indoor = firefight_check_indoor(&firefight.zone_center);
	firefight_set_zone_marker();
	firefight_update_ally_rally_points(TRUE);
	platform_log("Firefight: Fortress locked at (%.1f, %.1f, %.1f) surf=%ld",
		firefight.zone_center.x, firefight.zone_center.y, firefight.zone_center.z,
		firefight.zone_surface_index);
	firefight_play_cue(_firefight_cue_lock);
	firefight_announce("FORTRESS LOCKED! Hold the marked perimeter!");
}

static short firefight_reinforce_allies_up_to(
	short cap,
	boolean announce)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count;
	short desired;
	short target;
	short spawned = 0;

	firefight_prune_allies();
	desired = (short)PIN(config_integer("game.firefight_allies"), 0, FIREFIGHT_MAX_ALLIES);
	firefight.last_desired_allies = desired;
	target = MIN(desired, cap);
	if (target <= firefight.ally_count)
		return 0;
	if (firefight.ally_variant_count <= 0 || firefight.ally_encounter_index == NONE)
	{
		platform_log("Firefight: cannot spawn %d allies (variants=%d, ally_enc=%ld)",
			(int)target, (int)firefight.ally_variant_count, (long)firefight.ally_encounter_index);
		if (announce && !firefight.no_allies_notified)
		{
			firefight.no_allies_notified = TRUE;
			firefight_announce("No allied units on this map (solo Spartan defense)");
		}
		return 0;
	}
	player_count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	if (!firefight.zone_locked && player_count <= 0)
		return 0;

	firefight_configure_ally_encounter();
	while (firefight.ally_count < target)
	{
		struct actor_starting_location location;
		/* Sentinels use 3D flight and can snag on narrow indoor doorways during
		prep, so deploy them directly over the locked Defend Zone when present */
		real_point3d anchor = (firefight.zone_locked &&
			(firefight.ally_kind == _firefight_ally_sentinels || firefight.phase != _firefight_phase_prep ||
				firefight.mode == _firefight_mode_fortress)) ?
			firefight.zone_center : players[firefight.ally_count % MAX(player_count, 1)];
		long variant = firefight.ally_variants[firefight_rand() % (unsigned long)firefight.ally_variant_count];
		long actor_index;
		struct actor_datum *actor;
		struct object_datum *unit;

		csmemset(&location, 0, sizeof(location));
		if (!coop_enemies_spread_position(&anchor, (short)(firefight.ally_count + 1), NULL, &location.position) &&
			!coop_enemies_fallback_position(&anchor, (short)(firefight.ally_count + 1), &location.position))
		{
			platform_log("Firefight: no free spot near player for ally %d", (int)firefight.ally_count);
			break;
		}
		if (firefight.ally_kind == _firefight_ally_sentinels)
		{
			real top_z;

			firefight_beam_ceiling_z(&location.position, 4.0f, &top_z);
			location.position.z = MIN(location.position.z + 1.3f, top_z - 0.55f);
		}
		location.facing = (real)(firefight_rand() % 360) * (_pi / 180.0f);
		location.cluster_index = NONE;
		location.noncombat_sequence_id = NONE;
		location.default_state = FIREFIGHT_ACTOR_STATE_ALERT;
		location.initial_state = FIREFIGHT_ACTOR_STATE_ALERT;
		location.actor_variant_index = NONE;
		location.command_list_index = NONE;

		actor_index = actor_place(
			variant,
			firefight.ally_encounter_index,
			firefight.ally_squad_index,
			&location,
			FALSE,
			0);
		if (actor_index == NONE)
		{
			platform_log("Firefight: actor_place failed for ally %d", (int)firefight.ally_count);
			break;
		}
		actor_set_team(actor_index, _game_team_human);
		actor_braindead(actor_index, FALSE);
		actor_set_active(actor_index, TRUE);
		actor = actor_get(actor_index);
		unit = actor && actor->meta.unit_index != NONE ?
			object_try_and_get_and_verify_type(actor->meta.unit_index, _object_mask_unit) : NULL;
		if (!unit)
			break;
		firefight.allies[firefight.ally_count].actor_index = actor_index;
		firefight.allies[firefight.ally_count].unit_index = actor->meta.unit_index;
		firefight.allies[firefight.ally_count].rally_surface_index = NONE;
		firefight.allies[firefight.ally_count].rally_valid = FALSE;
		firefight.ally_count++;
		spawned++;
		firefight_add_fx_beam(&unit->object.position, _firefight_fx_ally, 1800UL, 14.0f);
		if (firefight.spawn_effect_tag != NONE)
		{
			effect_new_from_object(
				firefight.spawn_effect_tag,
				actor->meta.unit_index,
				actor->meta.unit_index,
				NONE,
				0.0f,
				0.0f,
				NULL,
				NULL);
		}
	}
	if (spawned > 0)
	{
		encounter_update_status(firefight.ally_encounter_index);
		firefight_update_ally_rally_points(TRUE);
		if (announce)
		{
			char message[128];

			firefight_play_cue(_firefight_cue_reinforce);
			if (firefight.ally_kind == _firefight_ally_sentinels)
			{
				snprintf(message, sizeof(message), "Forerunner Sentinels deployed (+%d %s)!",
					(int)spawned, spawned == 1 ? "Sentinel" : "Sentinels");
			}
			else if (firefight.ally_kind == _firefight_ally_elites)
			{
				snprintf(message, sizeof(message), "Sangheili allies arrived (+%d %s)!",
					(int)spawned, spawned == 1 ? "Elite" : "Elites");
			}
			else
			{
				snprintf(message, sizeof(message), "UNSC reinforcements arrived (+%d %s)!",
					(int)spawned, spawned == 1 ? "Marine" : "Marines");
			}
			firefight_announce(message);
		}
	}
	return spawned;
}

static void firefight_reinforce_allies(
	boolean announce)
{
	firefight_reinforce_allies_up_to(FIREFIGHT_MAX_ALLIES, announce);
}

static void firefight_push_aggro(
	void)
{
	real_point3d player_positions[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	long player_units[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count;
	short index;

	firefight_configure_encounter();
	player_count = firefight_living_players(player_positions, player_units, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	if (player_count <= 0)
		return;
	if (firefight.encounter_index != NONE)
	{
		ai_scripting_magically_see_players(DATUM_INDEX_TO_ABSOLUTE_INDEX(firefight.encounter_index));
	}
	for (index = 0; index < firefight.enemy_count; index++)
	{
		struct firefight_enemy *enemy = &firefight.enemies[index];
		struct object_datum *unit = object_try_and_get_and_verify_type(enemy->unit_index, _object_mask_unit);
		long actor_index;
		long nearest_unit = player_units[0];
		real best_dist_sq = 1e30f;
		short p;
		long prop_index;

		if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit))
			continue;
		actor_index = enemy->is_swarm ?
			((struct unit_datum *)unit)->unit.swarm_actor_index :
			((struct unit_datum *)unit)->unit.actor_index;
		if (actor_index == NONE)
			continue;
		enemy->actor_index = actor_index;
		for (p = 0; p < player_count; p++)
		{
			real dsq = firefight_distance_sq(&unit->object.position, &player_positions[p]);

			if (dsq < best_dist_sq)
			{
				best_dist_sq = dsq;
				nearest_unit = player_units[p];
			}
		}
		prop_index = prop_get_base_by_unit_index(actor_index, nearest_unit, TRUE, FALSE);
		if (prop_index != NONE)
			actor_handle_unit_effect(actor_index, prop_index, FIREFIGHT_UNIT_EFFECT_MAGIC_SIGHT);
		{
			struct actor_datum *actor = actor_get(actor_index);

			if (actor)
			{
				actor->external_orders.disable_charging = FALSE;
				actor->emotions.forced_to_charge = TRUE;
			}
		}
	}
	/* keep allied Marines guarding their perimeter and aware of nearby threats only
	(never alerting them to stragglers hidden far behind hills) */
	if (firefight.ally_count > 0)
	{
		firefight_configure_ally_encounter();
		for (index = 0; index < firefight.ally_count; index++)
		{
			struct firefight_ally *ally = &firefight.allies[index];
			struct object_datum *ally_unit = object_try_and_get_and_verify_type(ally->unit_index, _object_mask_unit);
			struct actor_datum *ally_actor = ally->actor_index != NONE ? actor_get(ally->actor_index) : NULL;
			long nearest_enemy = NONE;
			real best_dist_sq = 144.0f; /* 12 world units */
			short e;

			if (!ally_unit || !ally_actor)
				continue;
			ally_actor->external_orders.disable_charging = firefight.zone_locked;
			for (e = 0; e < firefight.enemy_count; e++)
			{
				struct object_datum *enemy_unit = object_try_and_get_and_verify_type(
					firefight.enemies[e].unit_index, _object_mask_unit);

				if (enemy_unit && !TEST_FLAG(enemy_unit->object.damage_flags, _object_dead_bit))
				{
					real dsq = firefight_distance_sq(&ally_unit->object.position, &enemy_unit->object.position);

					if (firefight.zone_locked &&
						firefight_distance_sq(&firefight.zone_center, &enemy_unit->object.position) > 196.0f)
					{
						continue;
					}
					if (dsq < best_dist_sq)
					{
						best_dist_sq = dsq;
						nearest_enemy = firefight.enemies[e].unit_index;
					}
				}
			}
			if (nearest_enemy != NONE)
			{
				long prop_index = prop_get_base_by_unit_index(ally->actor_index, nearest_enemy, TRUE, FALSE);

				if (prop_index != NONE)
					actor_handle_unit_effect(ally->actor_index, prop_index, FIREFIGHT_UNIT_EFFECT_MAGIC_SIGHT);
			}
		}
	}
}

static void firefight_clear_navpoints(
	void)
{
	short index;

	for (index = 0; index < firefight.enemy_count; index++)
	{
		if (firefight.enemies[index].nav_marked && firefight.enemies[index].unit_index != NONE)
		{
			hud_deactivate_team_nav_point_with_object(_game_team_player, firefight.enemies[index].unit_index);
			firefight.enemies[index].nav_marked = FALSE;
		}
	}
}

static short firefight_pending_unmaterialized(
	void);

static void firefight_update_navpoints(
	void)
{
	boolean show = firefight.phase == _firefight_phase_wave &&
		firefight.mode != _firefight_mode_zone &&
		firefight.remaining_to_spawn == 0 &&
		firefight_pending_unmaterialized() == 0 &&
		firefight.enemy_count > 0 &&
		firefight.enemy_count <= FIREFIGHT_NAVPOINT_THRESHOLD;
	short index;

	for (index = 0; index < firefight.enemy_count; index++)
	{
		struct firefight_enemy *enemy = &firefight.enemies[index];

		if (show && !enemy->nav_marked && enemy->unit_index != NONE)
		{
			hud_activate_team_nav_point_with_object(
				firefight_nav_icon(FIREFIGHT_NAV_ENEMY_ICON, 0),
				_game_team_player, enemy->unit_index, 0.55f);
			enemy->nav_marked = TRUE;
		}
		else if (!show && enemy->nav_marked && enemy->unit_index != NONE)
		{
			hud_deactivate_team_nav_point_with_object(_game_team_player, enemy->unit_index);
			enemy->nav_marked = FALSE;
		}
	}
}

/* ---------- spawning enemies & supplies */

static long firefight_pick_variant_for_wave(
	short wave,
	short *out_tier)
{
	unsigned long roll = firefight_rand() % 100;
	short kind = firefight_wave_kind_for(wave);
	short desired_tier;
	short offset;

	if (kind == _firefight_wave_swarm)
	{
		/* fast low-tier swarm rush (Grunts / Jackals / Flood) */
		desired_tier = roll < 65 ? 0 : (roll < 92 ? 1 : 2);
	}
	else if (kind == _firefight_wave_strike)
	{
		/* heavy elite / assassin / combat-form strike squad */
		desired_tier = roll < 15 ? 1 : (roll < 82 ? 2 : 3);
	}
	else if (kind == _firefight_wave_boss)
	{
		/* boss wave: heavy Hunter / Elite Major mix */
		desired_tier = roll < 12 ? 0 : (roll < 38 ? 1 : (roll < 72 ? 2 : 3));
	}
	else if (wave <= 1)
	{
		if (firefight.tier0_swarm_only && firefight.tiers[1].count > 0)
			desired_tier = roll < 45 ? 0 : 1;
		else
			desired_tier = 0;
	}
	else if (wave == 2)
	{
		if (firefight.tier0_swarm_only && firefight.tiers[1].count > 0)
			desired_tier = roll < 35 ? 0 : 1;
		else
			desired_tier = roll < 70 ? 0 : 1;
	}
	else
	{
		desired_tier = roll < 25 ? 0 : (roll < 55 ? 1 : (roll < 85 ? 2 : 3));
	}

	/* fall back cleanly if a map lacks a tier (e.g. no Hunters on Flood maps) */
	for (offset = 0; offset < FIREFIGHT_TIERS; offset++)
	{
		short down = (short)(desired_tier - offset);
		short up = (short)(desired_tier + offset);

		if (down >= 0 && firefight.tiers[down].count > 0)
		{
			*out_tier = down;
			return firefight.tiers[down].variants[firefight_rand() % (unsigned long)firefight.tiers[down].count];
		}
		if (offset > 0 && up < FIREFIGHT_TIERS && firefight.tiers[up].count > 0)
		{
			*out_tier = up;
			return firefight.tiers[up].variants[firefight_rand() % (unsigned long)firefight.tiers[up].count];
		}
	}
	*out_tier = 0;
	return NONE;
}

static boolean firefight_line_blocked(
	real_point3d const *from,
	real_point3d const *to)
{
	struct collision_result collision;
	real_point3d a = *from;
	real_vector3d delta;

	a.z += 0.6f;
	delta.i = to->x - from->x;
	delta.j = to->y - from->y;
	delta.k = (to->z + 0.6f) - a.z;
	return collision_test_vector(FIREFIGHT_LOS_FLAGS, &a, &delta, NONE, &collision);
}

static boolean firefight_pick_spawn_position(
	real_point3d *out_position,
	real *out_facing)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	real_point3d anchor;
	real_point3d anchor_ground;
	long anchor_surface = NONE;
	struct location anchor_loc;
	unsigned long *anchor_pvs = NULL;
	boolean indoor;
	short best_indices[16];
	real best_scores[16];
	short best_count = 0;
	real min_anchor_dist;
	real min_player_dist;
	real ideal_min_dist;
	real ideal_max_dist;
	real max_anchor_dist;
	real max_path_dist;
	short pass;
	short index, p;

	if (player_count <= 0)
		return FALSE;
	if (firefight.zone_locked)
	{
		anchor = firefight.zone_center;
		anchor_surface = firefight.zone_surface_index;
		anchor_ground = anchor;
		if (anchor_surface == NONE)
			anchor_surface = firefight_find_nearby_walkable_surface(&anchor, &anchor_ground);
		indoor = firefight.arena_indoor;
	}
	else
	{
		csmemset(&anchor, 0, sizeof(anchor));
		for (p = 0; p < player_count; p++)
		{
			anchor.x += players[p].x;
			anchor.y += players[p].y;
			anchor.z += players[p].z;
		}
		anchor.x /= (real)player_count;
		anchor.y /= (real)player_count;
		anchor.z /= (real)player_count;
		anchor_surface = firefight_find_nearby_walkable_surface(&players[0], &anchor_ground);
		indoor = firefight_check_indoor(&anchor);
	}

	scenario_location_from_point(&anchor_loc, &anchor);
	if (anchor_loc.cluster_index != NONE && global_structure_bsp_get())
	{
		anchor_pvs = structure_bsp_get_cluster_pvs(
			(struct structure_bsp *)global_structure_bsp_get(),
			anchor_loc.cluster_index);
	}

	if (indoor)
	{
		min_anchor_dist = FIREFIGHT_INDOOR_MIN_SPAWN_DISTANCE;
		min_player_dist = FIREFIGHT_INDOOR_MIN_PLAYER_DISTANCE;
		ideal_min_dist = FIREFIGHT_INDOOR_IDEAL_MIN_DISTANCE;
		ideal_max_dist = FIREFIGHT_INDOOR_IDEAL_MAX_DISTANCE;
		max_anchor_dist = FIREFIGHT_INDOOR_MAX_SPAWN_DISTANCE;
		max_path_dist = FIREFIGHT_INDOOR_MAX_PATH_DISTANCE;
	}
	else
	{
		min_anchor_dist = firefight.zone_locked ? FIREFIGHT_ZONE_MIN_SPAWN_DISTANCE : FIREFIGHT_MIN_SPAWN_DISTANCE;
		min_player_dist = FIREFIGHT_MIN_PLAYER_DISTANCE;
		ideal_min_dist = firefight.zone_locked ? FIREFIGHT_ZONE_IDEAL_MIN_DISTANCE : FIREFIGHT_IDEAL_MIN_DISTANCE;
		ideal_max_dist = firefight.zone_locked ? FIREFIGHT_ZONE_IDEAL_MAX_DISTANCE : FIREFIGHT_IDEAL_MAX_DISTANCE;
		max_anchor_dist = firefight.zone_locked ? FIREFIGHT_ZONE_MAX_SPAWN_DISTANCE : FIREFIGHT_MAX_SPAWN_DISTANCE;
		max_path_dist = FIREFIGHT_OUTDOOR_MAX_PATH_DISTANCE;
	}

	/* pass 0 enforces walkable navmesh spots in the adaptive ring; pass 1 relaxes for tight maps */
	for (pass = 0; pass < 2 && best_count == 0; pass++)
	{
		real pass_min_anchor = pass == 0 ? min_anchor_dist : (indoor ? 6.5f : 8.0f);
		real pass_min_player = pass == 0 ? min_player_dist : 6.0f;
		real pass_max_anchor = pass == 0 ? max_anchor_dist : (indoor ? 28.0f : max_anchor_dist);
		real ideal_mid = (ideal_min_dist + ideal_max_dist) * 0.5f;

		for (index = 0; index < firefight.spawn_point_count; index++)
		{
			struct firefight_spawn_point const *sp = &firefight.spawn_points[index];
			real min_player_sq = 1e30f;
			real anchor_sq, dist, dz, score;
			struct location loc;
			boolean hidden = TRUE;

			if (pass == 0 && sp->surface_index == NONE)
				continue;
			if (sp->bsp_index != NONE && sp->bsp_index != global_structure_bsp_index)
				continue;
			anchor_sq = firefight_distance_sq(&sp->position, &anchor);
			if (anchor_sq < pass_min_anchor * pass_min_anchor ||
				anchor_sq > pass_max_anchor * pass_max_anchor)
			{
				continue;
			}
			for (p = 0; p < player_count; p++)
			{
				real dsq = firefight_distance_sq(&sp->position, &players[p]);

				if (dsq < min_player_sq)
					min_player_sq = dsq;
			}
			if (min_player_sq < pass_min_player * pass_min_player)
				continue;
			scenario_location_from_point(&loc, &sp->position);
			if (loc.cluster_index == NONE)
				continue;
			dist = (real)sqrt(anchor_sq);
			if (dist < ideal_min_dist)
				score = 45.0f - (ideal_min_dist - dist) * 5.0f;
			else if (dist <= ideal_max_dist)
				score = 100.0f - (real)fabs(dist - ideal_mid) * 1.5f;
			else
				score = 55.0f - (dist - ideal_max_dist) * (indoor ? 3.5f : 1.8f);

			dz = (real)fabs(sp->position.z - anchor.z);
			if (dz > (indoor ? 3.5f : 6.0f))
				score -= (dz - (indoor ? 3.5f : 6.0f)) * 14.0f;

			/* indoors, strongly favor PVS-connected hallway clusters over sealed side rooms */
			if (anchor_pvs && BIT_VECTOR_TEST_FLAG(anchor_pvs, loc.cluster_index))
				score += indoor ? 32.0f : 10.0f;

			for (p = 0; p < player_count; p++)
			{
				if (!firefight_line_blocked(&players[p], &sp->position))
				{
					hidden = FALSE;
					break;
				}
			}
			if (hidden && firefight.zone_locked && !firefight_line_blocked(&anchor, &sp->position))
				hidden = FALSE;
			if (hidden)
				score += indoor ? 12.0f : 40.0f;
			score += (real)(firefight_rand() % 20);

			if (best_count < (short)NUMBEROF(best_indices))
			{
				best_indices[best_count] = index;
				best_scores[best_count] = score;
				best_count++;
			}
			else
			{
				short worst = 0;
				short k;

				for (k = 1; k < best_count; k++)
				{
					if (best_scores[k] < best_scores[worst])
						worst = k;
				}
				if (score > best_scores[worst])
				{
					best_indices[worst] = index;
					best_scores[worst] = score;
				}
			}
		}
	}

	/* try top-scored spots, preferring ones cleanly A*-connected without closed doors or glass */
	while (best_count > 0)
	{
		short pick = (short)(firefight_rand() % (unsigned long)best_count);
		struct firefight_spawn_point const *sp = &firefight.spawn_points[best_indices[pick]];
		real_point3d candidate = sp->position;
		real_point3d spread;

		best_indices[pick] = best_indices[best_count - 1];
		best_scores[pick] = best_scores[best_count - 1];
		best_count--;

		if (anchor_surface != NONE && sp->surface_index != NONE &&
			!firefight_path_reachable(&sp->position, sp->surface_index, &anchor_ground, anchor_surface, max_path_dist))
		{
			continue;
		}
		if (coop_enemies_spread_position(&candidate, (short)(firefight_rand() % 12), NULL, &spread) ||
			coop_enemies_fallback_position(&candidate, (short)(1 + (firefight_rand() % 6)), &spread))
		{
			*out_position = spread;
			*out_facing = (real)atan2(anchor.y - spread.y, anchor.x - spread.x);
			return TRUE;
		}
	}

	/* fallback: probe rings around the anchor if no scenario spawn point is in range */
	for (index = 0; index < 16; index++)
	{
		real angle = (real)((index + (short)(firefight_rand() % 16)) % 16) * (_pi * 2.0f / 16.0f);
		real radius = indoor ? (9.0f + (real)(firefight_rand() % 6)) : (14.0f + (real)(firefight_rand() % 10));
		real_point3d probe = anchor;
		real_point3d spread;
		struct location loc;

		probe.x += (real)cos(angle) * radius;
		probe.y += (real)sin(angle) * radius;
		scenario_location_from_point(&loc, &probe);
		if (loc.cluster_index == NONE)
			continue;
		if (coop_enemies_spread_position(&probe, 0, NULL, &spread) ||
			coop_enemies_fallback_position(&probe, 1, &spread))
		{
			*out_position = spread;
			*out_facing = (real)atan2(anchor.y - spread.y, anchor.x - spread.x);
			return TRUE;
		}
	}
	return FALSE;
}

static short firefight_pending_unmaterialized(
	void)
{
	short index;
	short count = 0;

	for (index = 0; index < firefight.beam_count; index++)
	{
		if (!firefight.beams[index].materialized)
			count++;
	}
	return count;
}

static boolean firefight_materialize_enemy(
	struct firefight_spawn_beam const *beam)
{
	struct actor_starting_location location;
	long actor_index;
	long unit_index;
	struct actor_datum *actor;
	struct object_datum *unit;

	if (firefight.enemy_count >= FIREFIGHT_MAX_ACTIVE || firefight.encounter_index == NONE)
		return FALSE;

	csmemset(&location, 0, sizeof(location));
	location.position = beam->position;
	location.facing = beam->facing;
	location.cluster_index = NONE;
	location.noncombat_sequence_id = NONE;
	location.default_state = NONE;
	location.initial_state = NONE;
	location.actor_variant_index = NONE;
	location.command_list_index = NONE;

	firefight_configure_encounter();
	actor_index = actor_place(
		beam->variant_index,
		firefight.encounter_index,
		firefight.squad_index,
		&location,
		FALSE,
		0);
	if (actor_index == NONE)
		return FALSE;

	actor = actor_get(actor_index);
	/* swarm actors (Flood Infection Forms) keep meta.unit_index == NONE and
	prepend each placed unit onto meta.swarm_unit_index */
	unit_index = actor ? (actor->meta.swarm ? actor->meta.swarm_unit_index : actor->meta.unit_index) : NONE;
	unit = unit_index != NONE ?
		object_try_and_get_and_verify_type(unit_index, _object_mask_unit) : NULL;
	if (!unit)
		return FALSE;

	/* play native teleport/respawn flash + sound if the map defines one (also syncs to co-op clients) */
	if (firefight.spawn_effect_tag != NONE)
	{
		effect_new_from_object(
			firefight.spawn_effect_tag,
			unit_index,
			unit_index,
			NONE,
			0.0f,
			0.0f,
			NULL,
			NULL);
	}

	encounter_update_status(firefight.encounter_index);
	{
		struct firefight_enemy *slot = &firefight.enemies[firefight.enemy_count++];

		slot->actor_index = actor_index;
		slot->unit_index = unit_index;
		slot->tier = beam->tier;
		slot->is_swarm = actor->meta.swarm;
		slot->nav_marked = FALSE;
		slot->stuck_checks = 0;
		slot->last_position = unit->object.position;
		slot->best_player_dist_sq = 1e30f;
	}
	/* immediately alert and push the newly spawned enemy toward the players */
	actor->external_orders.disable_charging = FALSE;
	actor->emotions.forced_to_charge = TRUE;
	{
		long player_units[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
		short player_count = firefight_living_players(NULL, player_units, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);

		if (player_count > 0)
		{
			long prop_index = prop_get_base_by_unit_index(actor_index, player_units[0], TRUE, FALSE);

			if (prop_index != NONE)
				actor_handle_unit_effect(actor_index, prop_index, FIREFIGHT_UNIT_EFFECT_MAGIC_SIGHT);
		}
	}
	return TRUE;
}

static void firefight_update_spawn_beams(
	long now)
{
	short index = 0;

	while (index < firefight.beam_count)
	{
		struct firefight_spawn_beam *beam = &firefight.beams[index];

		if (!beam->materialized && now >= beam->spawn_tick)
		{
			if (!firefight_materialize_enemy(beam))
			{
				firefight.remaining_to_spawn++;
				firefight.beams[index] = firefight.beams[--firefight.beam_count];
				continue;
			}
			beam->materialized = TRUE;
		}
		if (beam->materialized && now >= beam->end_tick)
		{
			firefight.beams[index] = firefight.beams[--firefight.beam_count];
			continue;
		}
		index++;
	}
}

static boolean firefight_spawn_one_enemy(
	void)
{
	struct firefight_spawn_beam *beam;
	real_point3d position;
	real facing = 0.0f;
	short tier = 0;
	long variant_index;
	long now = game_time_get();

	if (firefight.enemy_count + firefight_pending_unmaterialized() >= FIREFIGHT_MAX_ACTIVE ||
		firefight.beam_count >= FIREFIGHT_MAX_BEAMS ||
		firefight.encounter_index == NONE)
	{
		return FALSE;
	}
	variant_index = firefight_pick_variant_for_wave(firefight.wave, &tier);
	if (variant_index == NONE)
		return FALSE;
	if (!firefight_pick_spawn_position(&position, &facing))
		return FALSE;

	beam = &firefight.beams[firefight.beam_count++];
	beam->position = position;
	beam->has_ceiling = firefight_beam_ceiling_z(&position, 18.0f, &beam->top_z);
	beam->facing = facing;
	beam->variant_index = variant_index;
	beam->tier = tier;
	beam->materialized = FALSE;
	beam->start_ms = system_milliseconds();
	beam->spawn_tick = now + FIREFIGHT_BEAM_TELEGRAPH_TICKS;
	beam->end_tick = now + FIREFIGHT_BEAM_DURATION_TICKS;
	return TRUE;
}

static long firefight_spawn_supply_item(
	long tag_index,
	real_point3d const *origin,
	short spot_number)
{
	struct object_placement_data placement;
	real_point3d spot;
	long obj_index;
	struct object_datum *obj;

	if (tag_index == NONE || !origin)
		return NONE;
	if (spot_number == 0 || !coop_enemies_spread_position(origin, spot_number, NULL, &spot))
		spot = *origin;
	spot.z += 0.35f;
	object_placement_data_new(&placement, tag_index, NONE);
	placement.position = spot;
	obj_index = object_new(&placement);
	if (obj_index != NONE)
	{
		obj = object_try_and_get_and_verify_type(obj_index, _object_mask_item);
		if (obj)
			((struct item_datum *)obj)->item.last_owned_time = game_time_get();
	}
	return obj_index;
}

static void firefight_track_health_pack(
	long obj_index)
{
	if (obj_index == NONE)
		return;
	if (firefight.supply_health_pack_count >= FIREFIGHT_MAX_SUPPLY_PACKS)
	{
		csmemmove(&firefight.supply_health_packs[0], &firefight.supply_health_packs[1],
			(size_t)(FIREFIGHT_MAX_SUPPLY_PACKS - 1) * sizeof(firefight.supply_health_packs[0]));
		firefight.supply_health_pack_count = FIREFIGHT_MAX_SUPPLY_PACKS - 1;
	}
	firefight.supply_health_packs[firefight.supply_health_pack_count++] = obj_index;
}

/* reliable VR walk-over fallback for Firefight-dropped health packs: honors Halo's
rule (only heals body_vitality < 1.0f, never full health with low shields) even if
the map's equipment tag has powerup_time == 0 or uneven terrain misses the tight sphere */
static void firefight_check_supply_health_packs(
	void)
{
	short index = 0;

	while (index < firefight.supply_health_pack_count)
	{
		long pack_index = firefight.supply_health_packs[index];
		struct object_datum *pack = object_try_and_get_and_verify_type(pack_index, _object_mask_equipment);
		struct data_iterator iterator;
		struct player_datum *player;
		boolean consumed = FALSE;

		if (!pack || pack->object.parent_object_index != NONE)
		{
			firefight.supply_health_packs[index] = firefight.supply_health_packs[--firefight.supply_health_pack_count];
			continue;
		}

		data_iterator_new(&iterator, player_data);
		while ((player = (struct player_datum *)data_iterator_next(&iterator)) != NULL)
		{
			struct object_datum *unit;
			real dx, dy, dz;

			if (player->unit_index == NONE || player->quit_out_of_game)
				continue;
			unit = object_try_and_get_and_verify_type(player->unit_index, _object_mask_unit);
			if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit) ||
				unit->object.body_vitality >= 1.0f)
			{
				continue;
			}
			dx = unit->object.position.x - pack->object.position.x;
			dy = unit->object.position.y - pack->object.position.y;
			dz = unit->object.position.z - pack->object.position.z;
			if (dx * dx + dy * dy <= 1.25f * 1.25f && (real)fabs(dz) <= 1.35f)
			{
				if (object_restore_body(player->unit_index))
				{
					if (player->local_player_index != NONE)
					{
						hud_picked_up_powerup(
							(unsigned short)player->local_player_index,
							pack->definition_index);
						equipment_handle_pickup(pack_index);
					}
					object_delete(pack_index);
					platform_log("Firefight: supply medkit restored player health");
					consumed = TRUE;
					break;
				}
			}
		}
		if (consumed)
		{
			firefight.supply_health_packs[index] = firefight.supply_health_packs[--firefight.supply_health_pack_count];
			continue;
		}
		index++;
	}
}

/* picks an offset supply-drop pad inside the perimeter so the emerald UNSC beacon
stands cleanly beside the cyan central Zone Spire instead of overlapping it */
static void firefight_pick_supply_drop_origin(
	real_point3d const *anchor,
	real_point3d *out_origin)
{
	short step;
	short start_step = (short)((firefight.wave * 2) & 7);

	*out_origin = *anchor;
	if (!firefight.zone_locked)
	{
		if (coop_enemies_spread_position(anchor, (short)(1 + (firefight.wave & 3)), NULL, out_origin))
			return;
		return;
	}
	for (step = 0; step < 8; step++)
	{
		real angle = (real)((start_step + step) & 7) * (_pi * 2.0f / 8.0f);
		real_point3d probe = *anchor;
		real_point3d ground;

		probe.x += (real)cos(angle) * 2.35f;
		probe.y += (real)sin(angle) * 2.35f;
		if (firefight_find_walkable_surface(&probe, &ground) != NONE &&
			firefight_distance_sq(&ground, anchor) >= 2.25f)
		{
			*out_origin = ground;
			return;
		}
	}
	if (coop_enemies_spread_position(anchor, 5, NULL, out_origin))
		return;
}

static boolean firefight_weapon_uses_magazines(
	long weapon_tag_index)
{
	struct weapon_definition *wdef = weapon_tag_index != NONE ? weapon_definition_get(weapon_tag_index) : NULL;
	struct weapon_magazine_definition *mdef;

	if (!wdef || wdef->weapon.magazines.count <= 0)
		return FALSE;
	mdef = TAG_BLOCK_GET_ELEMENT(&wdef->weapon.magazines, 0, struct weapon_magazine_definition);
	return mdef != NULL && mdef->rounds_total_maximum > 0;
}

/* refills carried weapons (ballistic magazines & plasma battery) and tops up grenades
between waves so Flood/indoor maps without weapon drops never starve players of ammo */
static void firefight_resupply_players(
	boolean clean_zone_hold)
{
	long units[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short count = firefight_living_players(NULL, units, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	short index;

	for (index = 0; index < count; index++)
	{
		struct unit_datum *unit = (struct unit_datum *)object_try_and_get_and_verify_type(
			units[index], _object_mask_unit);
		short w;

		if (!unit)
			continue;
		unit->object.shield_vitality = 1.0f;
		if (clean_zone_hold && unit->object.body_vitality < 1.0f)
			unit->object.body_vitality = MIN(1.0f, unit->object.body_vitality + 0.25f);

		/* refill every carried weapon */
		for (w = 0; w < MAXIMUM_WEAPONS_PER_UNIT; w++)
		{
			long w_index = unit->unit.weapon_object_indices[w];
			struct weapon_datum *weapon;
			struct weapon_definition *wdef;

			if (w_index == NONE)
				continue;
			weapon = (struct weapon_datum *)object_try_and_get_and_verify_type(w_index, _object_mask_weapon);
			if (!weapon)
				continue;
			wdef = weapon_definition_get(weapon->definition_index);
			if (!wdef)
				continue;
			if (wdef->weapon.magazines.count > 0)
			{
				struct weapon_magazine_definition *mdef = TAG_BLOCK_GET_ELEMENT(
					&wdef->weapon.magazines, 0, struct weapon_magazine_definition);

				if (mdef && mdef->rounds_total_maximum > 0)
				{
					short max_total = mdef->rounds_total_maximum;
					short max_loaded = MAX(mdef->rounds_loaded_maximum, (short)1);
					short add_rounds = (short)MAX(
						max_loaded * (clean_zone_hold ? 3 : 2),
						(max_total * (clean_zone_hold ? 65 : 50)) / 100);
					short min_floor = (short)((max_total * (clean_zone_hold ? 75 : 60)) / 100);
					short target = (short)MAX(weapon->weapon.magazines[0].rounds_total + add_rounds, min_floor);

					weapon->weapon.magazines[0].rounds_total = MIN(max_total, target);
					if (weapon->weapon.magazines[0].rounds_loaded <= 0 &&
						weapon->weapon.magazines[0].rounds_total > 0)
					{
						short load = MIN(max_loaded, weapon->weapon.magazines[0].rounds_total);

						weapon->weapon.magazines[0].rounds_loaded = load;
						weapon->weapon.magazines[0].rounds_total =
							(short)(weapon->weapon.magazines[0].rounds_total - load);
					}
					continue;
				}
			}
			/* battery / plasma weapon: recharge battery age */
			weapon->weapon.age = MAX(0.0f, weapon->weapon.age - (clean_zone_hold ? 0.70f : 0.55f));
		}

		/* ensure players always enter the next wave with grenades */
		if (unit->unit.grenade_counts[0] < 2)
			unit->unit.grenade_counts[0] = 2;
		else if (clean_zone_hold && unit->unit.grenade_counts[0] < 4)
			unit->unit.grenade_counts[0]++;
		if ((clean_zone_hold || (firefight.wave % 2) == 0) &&
			NUMBER_OF_UNIT_GRENADE_TYPES > 1 && unit->unit.grenade_counts[1] < 4)
		{
			unit->unit.grenade_counts[1]++;
		}
	}
}

static void firefight_spawn_pad_item(
	long tag_index,
	real_point3d const *center,
	real angle,
	real radius,
	long *out_obj)
{
	real_point3d pos = *center;
	real_point3d ground;
	long obj;

	if (out_obj)
		*out_obj = NONE;
	if (tag_index == NONE || !center)
		return;
	if (radius > 0.05f)
	{
		pos.x += (real)cos(angle) * radius;
		pos.y += (real)sin(angle) * radius;
		if (firefight_find_walkable_surface(&pos, &ground) != NONE)
			pos = ground;
		else
			pos = *center;
	}
	obj = firefight_spawn_supply_item(tag_index, &pos, 0);
	if (out_obj)
		*out_obj = obj;
}

static void firefight_drop_wave_supplies(
	boolean clean_zone_hold)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);

	if (count <= 0)
		return;
	firefight_resupply_players(clean_zone_hold);
	/* drop a neat supply cluster inside the glowing emerald UNSC Supply Beacon:
	Medkit + 2 distinct bonus weapons (preferring 1 UNSC ballistic weapon) + grenades
	+ Overshield/Camo on even waves or Clean Zone Hold */
	{
		real_point3d anchor = firefight.zone_locked ? firefight.zone_center : players[0];
		real_point3d drop_origin;
		long pack_obj = NONE;
		long first_weapon = NONE;
		long second_weapon = NONE;
		short w_dropped = 0;

		firefight_pick_supply_drop_origin(&anchor, &drop_origin);
		firefight_add_fx_beam(&drop_origin, _firefight_fx_supply, 10000UL, 16.0f);
		firefight_spawn_pad_item(firefight.health_pack_tag, &drop_origin, 0.0f, 0.0f, &pack_obj);
		if (pack_obj != NONE)
			firefight_track_health_pack(pack_obj);

		if (firefight.weapon_tag_count > 0)
		{
			short ballistic[FIREFIGHT_MAX_WEAPONS];
			short b_count = 0;
			short i;

			for (i = 0; i < firefight.weapon_tag_count; i++)
			{
				if (firefight_weapon_uses_magazines(firefight.weapon_tags[i]))
					ballistic[b_count++] = i;
			}
			if (b_count > 0)
				first_weapon = firefight.weapon_tags[ballistic[firefight_rand() % (unsigned long)b_count]];
			else
				first_weapon = firefight.weapon_tags[firefight_rand() % (unsigned long)firefight.weapon_tag_count];
			firefight_spawn_pad_item(first_weapon, &drop_origin, 0.4f, 0.85f, NULL);
			w_dropped++;

			if (firefight.weapon_tag_count > 1)
			{
				short tries;

				for (tries = 0; tries < 6; tries++)
				{
					long cand = firefight.weapon_tags[firefight_rand() % (unsigned long)firefight.weapon_tag_count];

					if (cand != first_weapon)
					{
						second_weapon = cand;
						break;
					}
				}
				if (second_weapon != NONE)
				{
					firefight_spawn_pad_item(second_weapon, &drop_origin, 2.5f, 0.85f, NULL);
					w_dropped++;
				}
			}
		}

		if (firefight.grenade_tag_count > 0)
		{
			firefight_spawn_pad_item(
				firefight.grenade_tags[0], &drop_origin, 4.2f, 0.75f, NULL);
			if (firefight.grenade_tag_count > 1)
			{
				firefight_spawn_pad_item(
					firefight.grenade_tags[1], &drop_origin, 5.2f, 0.75f, NULL);
			}
		}

		if ((firefight.wave % 2 == 0) || clean_zone_hold)
		{
			if (firefight.overshield_tag != NONE &&
				(clean_zone_hold || firefight.wave % 4 == 0 || firefight.camo_tag == NONE))
			{
				firefight_spawn_pad_item(firefight.overshield_tag, &drop_origin, 1.45f, 0.85f, NULL);
			}
			else if (firefight.camo_tag != NONE)
			{
				firefight_spawn_pad_item(firefight.camo_tag, &drop_origin, 1.45f, 0.85f, NULL);
			}
		}
		platform_log("Firefight: Supply Drop at (%.1f, %.1f, %.1f) (hp=%d weap=%d clean_hold=%d ammo_refilled=1)",
			drop_origin.x, drop_origin.y, drop_origin.z,
			pack_obj != NONE ? 1 : 0, (int)w_dropped, (int)clean_zone_hold);
	}
}

static void firefight_ensure_players_armed(
	void)
{
	struct data_iterator iterator;
	struct player_datum *player;

	if (firefight.weapon_tag_count <= 0)
		return;
	data_iterator_new(&iterator, player_data);
	while ((player = (struct player_datum *)data_iterator_next(&iterator)) != NULL)
	{
		struct unit_datum *unit;
		short w;
		boolean has_weapon = FALSE;

		if (player->unit_index == NONE || player->quit_out_of_game)
			continue;
		unit = (struct unit_datum *)object_try_and_get_and_verify_type(player->unit_index, _object_mask_unit);
		if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit))
			continue;
		for (w = 0; w < MAXIMUM_WEAPONS_PER_UNIT; w++)
		{
			if (unit->unit.weapon_object_indices[w] != NONE)
			{
				has_weapon = TRUE;
				break;
			}
		}
		if (!has_weapon)
		{
			short give_count = MIN(firefight.weapon_tag_count, 2);

			for (w = 0; w < give_count; w++)
			{
				struct object_placement_data placement;
				long weapon_index;

				object_placement_data_new(&placement, firefight.weapon_tags[w], NONE);
				placement.position = unit->object.position;
				weapon_index = object_new(&placement);
				if (weapon_index != NONE && !unit_add_weapon_to_inventory(player->unit_index, weapon_index, 2))
					object_delete(weapon_index);
			}
		}
	}
}

/* ---------- wave lifecycle & player death tracking */

static void firefight_start_wave(
	void)
{
	short players = MIN(firefight_total_players(), (short)FIREFIGHT_MAX_COOP_PLAYERS);
	short ally_bonus = (short)(firefight.ally_count / 2);
	short total;
	short kind = firefight_wave_kind_for(firefight.wave);
	char message[160];

	firefight.phase = _firefight_phase_wave;
	firefight.wave_kind = kind;
	firefight.wave_breach_ticks = 0;
	firefight.zone_abandoned = FALSE;
	firefight.zone_abandon_ticks = 0;
	firefight.last_abandon_second = 99;
	firefight.zone_defenders_in = FALSE;
	firefight.zone_contested = FALSE;
	firefight.zone_overrun_active = FALSE;
	firefight.zone_capture = 0.0f;
	firefight.zone_enemy_progress = 0.0f;
	firefight.last_capture_milestone = 0;
	firefight.next_overrun_alert_tick = 0;
	total = (short)(6 + firefight.wave * 3 + (players - 1) * 3 + ally_bonus);
	if (kind == _firefight_wave_swarm)
		total = (short)((total * 5) / 4);
	else if (kind == _firefight_wave_strike)
		total = (short)((total * 85) / 100);
	total = PIN(total, 6, 52);
	firefight.remaining_to_spawn = total;
	firefight.max_active = (short)PIN(10 + players * 2 + (firefight.ally_count / 3), 10, 20);
	firefight.spawn_interval_ticks = kind == _firefight_wave_swarm ?
		FIREFIGHT_SWARM_SPAWN_INTERVAL_TICKS : FIREFIGHT_SPAWN_INTERVAL_TICKS;
	firefight.last_remaining_announced = total + 1;
	firefight.next_spawn_tick = game_time_get();
	firefight.next_aggro_tick = game_time_get() + FIREFIGHT_AGGRO_INTERVAL_TICKS;
	firefight.next_stuck_tick = game_time_get() + FIREFIGHT_STUCK_CHECK_TICKS;

	if (firefight.mode == _firefight_mode_zone)
	{
		char const *tag = kind == _firefight_wave_boss ? " [BOSS]" :
			kind == _firefight_wave_swarm ? " [SWARM]" :
			kind == _firefight_wave_strike ? " [STRIKE]" : "";

		snprintf(message, sizeof(message),
			"ZONE %d/%d ACTIVE%s - Hold the ring to 100%%! (Lives: %d)",
			(int)MIN(firefight.zones_secured + 1, FIREFIGHT_ZONE_WIN_COUNT),
			(int)FIREFIGHT_ZONE_WIN_COUNT,
			tag, (int)firefight.lives);
	}
	else if (firefight.mode == _firefight_mode_fortress)
	{
		char const *tag = kind == _firefight_wave_boss ? " [BOSS]" :
			kind == _firefight_wave_swarm ? " [SWARM]" :
			kind == _firefight_wave_strike ? " [STRIKE]" : "";

		snprintf(message, sizeof(message),
			"FORTRESS WAVE %d/%d%s - %d hostiles incoming! (Base: %d%% | Lives: %d)",
			(int)firefight.wave,
			(int)FIREFIGHT_FORTRESS_WIN_WAVES,
			tag, (int)total, (int)(firefight.fortress_integrity + 0.5f), (int)firefight.lives);
	}
	else if (kind == _firefight_wave_boss)
	{
		snprintf(message, sizeof(message), "BOSS WAVE %d - %d heavy hostiles incoming! (Lives: %d)",
			(int)firefight.wave, (int)total, (int)firefight.lives);
	}
	else if (kind == _firefight_wave_swarm)
	{
		snprintf(message, sizeof(message), "SWARM WAVE %d - %d hostiles rushing! (Lives: %d)",
			(int)firefight.wave, (int)total, (int)firefight.lives);
	}
	else if (kind == _firefight_wave_strike)
	{
		snprintf(message, sizeof(message), "STRIKE TEAM WAVE %d - %d elite hostiles! (Lives: %d)",
			(int)firefight.wave, (int)total, (int)firefight.lives);
	}
	else
	{
		snprintf(message, sizeof(message), "WAVE %d - %d enemies approaching! (Lives: %d)",
			(int)firefight.wave, (int)total, (int)firefight.lives);
	}
	firefight_play_cue(_firefight_cue_wave_start);
	firefight_announce(message);
}

static void firefight_prune_enemies(
	void)
{
	static long const tier_points[FIREFIGHT_TIERS] = { 100, 200, 350, 600 };
	short index = 0;

	while (index < firefight.enemy_count)
	{
		struct firefight_enemy *enemy = &firefight.enemies[index];
		struct object_datum *unit = object_try_and_get_and_verify_type(enemy->unit_index, _object_mask_unit);
		boolean dead = !unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit);

		if (dead)
		{
			if (enemy->nav_marked && enemy->unit_index != NONE)
				hud_deactivate_team_nav_point_with_object(_game_team_player, enemy->unit_index);
			firefight.kills++;
			firefight.score += tier_points[PIN(enemy->tier, 0, FIREFIGHT_TIERS - 1)];
			firefight.enemies[index] = firefight.enemies[--firefight.enemy_count];
			continue;
		}
		index++;
	}
}

static void firefight_check_stuck_enemies(
	void)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	long player_units[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count = firefight_living_players(players, player_units, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	short remaining_total = (short)(firefight.remaining_to_spawn +
		firefight_pending_unmaterialized() + firefight.enemy_count);
	byte limit_checks = remaining_total <= 3 ? 2 : 3;
	short index = 0;

	if (player_count <= 0)
		return;
	while (index < firefight.enemy_count)
	{
		struct firefight_enemy *enemy = &firefight.enemies[index];
		struct object_datum *unit = object_try_and_get_and_verify_type(enemy->unit_index, _object_mask_unit);
		real min_player_sq = 1e30f;
		long nearest_unit = player_units[0];
		boolean hidden_from_all = TRUE;
		boolean barely_moved;
		boolean made_progress = FALSE;
		short p;

		if (!unit)
		{
			index++;
			continue;
		}
		for (p = 0; p < player_count; p++)
		{
			real dsq = firefight_distance_sq(&unit->object.position, &players[p]);

			if (dsq < min_player_sq)
			{
				min_player_sq = dsq;
				nearest_unit = player_units[p];
			}
			if (hidden_from_all && !firefight_line_blocked(&players[p], &unit->object.position))
				hidden_from_all = FALSE;
		}
		if (enemy->best_player_dist_sq > 1e20f ||
			(real)sqrt(min_player_sq) + 1.2f < (real)sqrt(enemy->best_player_dist_sq))
		{
			enemy->best_player_dist_sq = min_player_sq;
			made_progress = TRUE;
		}
		barely_moved = firefight_distance_sq(&unit->object.position, &enemy->last_position) <
			FIREFIGHT_STUCK_MOVE_EPSILON * FIREFIGHT_STUCK_MOVE_EPSILON;
		enemy->last_position = unit->object.position;

		/* flag enemies that are stalled in place OR pacing behind walls without closing in */
		if ((barely_moved || (hidden_from_all && !made_progress)) &&
			(min_player_sq > FIREFIGHT_STUCK_PLAYER_DISTANCE * FIREFIGHT_STUCK_PLAYER_DISTANCE ||
				(hidden_from_all &&
					min_player_sq > FIREFIGHT_STUCK_HIDDEN_DISTANCE * FIREFIGHT_STUCK_HIDDEN_DISTANCE)))
		{
			enemy->stuck_checks++;
			if (enemy->stuck_checks == 1)
			{
				/* wake-up nudge before relocating (resolve live actor for split/merged swarms) */
				long live_actor = enemy->is_swarm ?
					((struct unit_datum *)unit)->unit.swarm_actor_index :
					((struct unit_datum *)unit)->unit.actor_index;

				if (live_actor != NONE)
				{
					struct actor_datum *actor = actor_get(live_actor);
					long prop_index = prop_get_base_by_unit_index(live_actor, nearest_unit, TRUE, FALSE);

					enemy->actor_index = live_actor;
					actor_set_active(live_actor, TRUE);
					actor_set_dormant(live_actor, FALSE);
					if (actor)
					{
						actor->external_orders.disable_charging = FALSE;
						actor->emotions.forced_to_charge = TRUE;
					}
					if (prop_index != NONE)
						actor_handle_unit_effect(live_actor, prop_index, FIREFIGHT_UNIT_EFFECT_MAGIC_SIGHT);
				}
			}
			if (enemy->stuck_checks >= limit_checks)
			{
				/* relocate a hopelessly stuck or corridor-trapped straggler via fresh beam-in;
				object_delete triggers ai_handle_deleted_object which safely deletes a
				normal actor or detaches only this unit from a shared swarm */
				if (enemy->nav_marked)
					hud_deactivate_team_nav_point_with_object(_game_team_player, enemy->unit_index);
				object_delete(enemy->unit_index);
				firefight.enemies[index] = firefight.enemies[--firefight.enemy_count];
				firefight.remaining_to_spawn++;
				platform_log("Firefight: relocated stuck enemy (dist=%.1fwu hidden=%d remaining=%d)",
					(real)sqrt(min_player_sq), (int)hidden_from_all, (int)firefight.remaining_to_spawn);
				continue;
			}
		}
		else
		{
			enemy->stuck_checks = 0;
		}
		index++;
	}
}

static void firefight_track_player_deaths(
	void)
{
	struct data_iterator iterator;
	struct player_datum *player;

	data_iterator_new(&iterator, player_data);
	while ((player = (struct player_datum *)data_iterator_next(&iterator)) != NULL)
	{
		short slot = (short)DATUM_INDEX_TO_ABSOLUTE_INDEX(iterator.datum_index);
		boolean alive = FALSE;

		if (slot < 0 || slot >= HALO_PORT_MAXIMUM_NETWORK_PLAYERS)
			continue;
		if (player->unit_index != NONE && !player->quit_out_of_game)
		{
			struct object_datum *unit = object_try_and_get_and_verify_type(player->unit_index, _object_mask_unit);

			alive = unit && !TEST_FLAG(unit->object.damage_flags, _object_dead_bit);
		}
		if (!firefight.player_seen[slot] && alive)
		{
			firefight.player_seen[slot] = TRUE;
			if (game_time_get() > 3 * TICKS_PER_SECOND)
			{
				char message[160];
				short remaining = (short)(firefight.remaining_to_spawn + firefight.enemy_count);

				firefight_ensure_players_armed();
				snprintf(message, sizeof(message),
					"Reinforcement joined! Wave %d - %d enemies left (Lives: %d)",
					(int)firefight.wave, (int)remaining, (int)firefight.lives);
				firefight_announce(message);
			}
		}
		if (firefight.player_was_alive[slot] && !alive)
		{
			char message[128];

			if (firefight.lives > 0)
				firefight.lives--;
			firefight_play_cue(_firefight_cue_breach);
			snprintf(message, sizeof(message), "Spartan down! Team lives left: %d", (int)firefight.lives);
			firefight_announce(message);
		}
		firefight.player_was_alive[slot] = alive;
	}
}

/* ---------- public API */

boolean firefight_enabled(
	void)
{
	return config_boolean("game.firefight") != 0;
}

short firefight_configured_mode(
	void)
{
	char const *mode = config_string("game.firefight_mode");

	if (mode)
	{
		if (!csstrcasecmp(mode, "fortress"))
			return _firefight_mode_fortress;
		if (!csstrcasecmp(mode, "zone"))
			return _firefight_mode_zone;
	}
	return _firefight_mode_survival;
}

char const *firefight_mode_label(
	void)
{
	switch (firefight_configured_mode())
	{
	case _firefight_mode_fortress:
		return "Firefight Fortress";
	case _firefight_mode_zone:
		return "Firefight Zone";
	default:
		return "Firefight";
	}
}

boolean firefight_should_start(
	void)
{
	struct scenario *scenario = global_scenario_get();

	return firefight_enabled() &&
		!network_game_distributed_client() &&
		scenario != NULL &&
		scenario->type == _scenario_type_solo;
}

boolean firefight_active(
	void)
{
	return firefight.active;
}

boolean firefight_actor_charges(
	long actor_index)
{
	struct actor_datum *actor;

	if (!firefight.active || actor_index == NONE)
		return FALSE;
	actor = actor_get(actor_index);
	return actor != NULL && game_team_is_enemy(_game_team_player, actor->meta.team_index);
}

boolean firefight_ally_guard_point(
	long actor_index,
	real_point3d *out_point,
	long *out_surface_index,
	real *out_radius)
{
	short index;

	if (!firefight.active || actor_index == NONE || !out_point || !out_surface_index || !out_radius)
		return FALSE;
	for (index = 0; index < firefight.ally_count; index++)
	{
		if (firefight.allies[index].actor_index == actor_index &&
			firefight.allies[index].rally_valid &&
			firefight.allies[index].rally_surface_index != NONE)
		{
			*out_point = firefight.allies[index].rally_point;
			if (firefight.ally_kind == _firefight_ally_sentinels)
			{
				real top_z;

				firefight_beam_ceiling_z(out_point, 4.0f, &top_z);
				out_point->z = MIN(out_point->z + 1.4f, top_z - 0.55f);
			}
			*out_surface_index = firefight.allies[index].rally_surface_index;
			*out_radius = FIREFIGHT_ALLY_GUARD_RADIUS;
			return TRUE;
		}
	}
	return FALSE;
}

boolean firefight_ally_holds_position(
	long actor_index)
{
	short index;

	if (!firefight.active || actor_index == NONE)
		return FALSE;
	for (index = 0; index < firefight.ally_count; index++)
	{
		if (firefight.allies[index].actor_index == actor_index)
		{
			struct object_datum *unit;

			if (firefight.zone_locked)
				return TRUE;
			if (!firefight.allies[index].rally_valid)
				return FALSE;
			unit = object_try_and_get_and_verify_type(firefight.allies[index].unit_index, _object_mask_unit);
			return unit != NULL &&
				firefight_distance_sq(&unit->object.position, &firefight.allies[index].rally_point) > 36.0f;
		}
	}
	return FALSE;
}

static void firefight_render_spawn_beams(
	void)
{
	unsigned long now_ms = system_milliseconds();
	short b;

	for (b = 0; b < firefight.beam_count; b++)
	{
		struct firefight_spawn_beam const *beam = &firefight.beams[b];
		real elapsed = (real)(now_ms - beam->start_ms) * 0.001f;
		real charge, fade, burst;
		real portal_r, w_out, w_in;
		real_argb_color outer_col, core_col, ring_col, outline_col;
		real_point3d base = beam->position;
		real_point3d top = beam->position;
		short seg;

		if (elapsed < 0.0f || elapsed > 2.2f)
			continue;
		charge = PIN(elapsed / 0.80f, 0.0f, 1.0f);
		fade = elapsed <= 0.85f ? 1.0f : PIN(1.0f - (elapsed - 0.85f) / 0.88f, 0.0f, 1.0f);
		if (fade <= 0.02f)
			continue;
		burst = MAX(0.0f, 1.0f - (real)fabs(elapsed - 0.82f) * 5.0f);

		portal_r = (0.20f + 1.15f * charge + 0.30f * burst) * fade;
		w_out = (0.12f + 0.42f * charge + 0.25f * burst) * fade;
		w_in = (0.05f + 0.12f * charge + 0.14f * burst) * fade;

		outer_col.alpha = (0.22f + 0.22f * burst) * fade;
		outer_col.red = 0.58f + 0.30f * burst;
		outer_col.green = 0.16f + 0.45f * burst;
		outer_col.blue = 1.0f;

		core_col.alpha = (0.46f + 0.32f * burst) * fade;
		core_col.red = 0.90f;
		core_col.green = 0.78f + 0.20f * burst;
		core_col.blue = 1.0f;

		ring_col.alpha = (0.28f + 0.26f * burst) * fade;
		ring_col.red = 0.72f;
		ring_col.green = 0.22f + 0.45f * burst;
		ring_col.blue = 1.0f;

		outline_col.alpha = 1.0f;
		outline_col.red = (0.88f + 0.12f * burst) * fade;
		outline_col.green = (0.48f + 0.48f * burst) * fade;
		outline_col.blue = 1.0f * fade;

		/* ground slipspace portal collar */
		for (seg = 0; seg < FIREFIGHT_BEAM_RING_SEGMENTS; seg++)
		{
			real a0 = (real)seg * (_pi * 2.0f / (real)FIREFIGHT_BEAM_RING_SEGMENTS);
			real a1 = (real)((seg + 1) % FIREFIGHT_BEAM_RING_SEGMENTS) *
				(_pi * 2.0f / (real)FIREFIGHT_BEAM_RING_SEGMENTS);
			real_point3d b0, b1, t0, t1;

			b0.x = base.x + (real)cos(a0) * portal_r;
			b0.y = base.y + (real)sin(a0) * portal_r;
			b0.z = base.z + 0.10f;
			b1.x = base.x + (real)cos(a1) * portal_r;
			b1.y = base.y + (real)sin(a1) * portal_r;
			b1.z = base.z + 0.10f;
			t0 = b0;
			t1 = b1;
			t0.z += 0.45f * fade;
			t1.z += 0.45f * fade;
			render_debug_quadrilateral(TRUE, &b0, &b1, &t1, &t0, &ring_col);
			render_debug_line(TRUE, &b0, &b1, &outline_col);
		}

		/* descending energy ring during the 0.80 s telegraph */
		if (elapsed < 0.85f)
		{
			real span = PIN(beam->top_z - (base.z + 0.35f), 1.5f, 13.5f);
			real drop_z = base.z + 0.35f + (1.0f - charge) * span;
			real drop_r = portal_r * 0.85f;

			for (seg = 0; seg < FIREFIGHT_BEAM_RING_SEGMENTS; seg++)
			{
				real a0 = (real)seg * (_pi * 2.0f / (real)FIREFIGHT_BEAM_RING_SEGMENTS);
				real a1 = (real)((seg + 1) % FIREFIGHT_BEAM_RING_SEGMENTS) *
					(_pi * 2.0f / (real)FIREFIGHT_BEAM_RING_SEGMENTS);
				real_point3d d0, d1;

				d0.x = base.x + (real)cos(a0) * drop_r;
				d0.y = base.y + (real)sin(a0) * drop_r;
				d0.z = drop_z;
				d1.x = base.x + (real)cos(a1) * drop_r;
				d1.y = base.y + (real)sin(a1) * drop_r;
				d1.z = drop_z;
				render_debug_line(TRUE, &d0, &d1, &outline_col);
			}
		}

		/* matching upper portal ring on indoor ceilings */
		if (beam->has_ceiling)
		{
			real ceil_r = portal_r * 0.75f;

			for (seg = 0; seg < FIREFIGHT_BEAM_RING_SEGMENTS; seg++)
			{
				real a0 = (real)seg * (_pi * 2.0f / (real)FIREFIGHT_BEAM_RING_SEGMENTS);
				real a1 = (real)((seg + 1) % FIREFIGHT_BEAM_RING_SEGMENTS) *
					(_pi * 2.0f / (real)FIREFIGHT_BEAM_RING_SEGMENTS);
				real_point3d c0, c1;

				c0.x = base.x + (real)cos(a0) * ceil_r;
				c0.y = base.y + (real)sin(a0) * ceil_r;
				c0.z = beam->top_z;
				c1.x = base.x + (real)cos(a1) * ceil_r;
				c1.y = base.y + (real)sin(a1) * ceil_r;
				c1.z = beam->top_z;
				render_debug_line(TRUE, &c0, &c1, &outline_col);
			}
		}

		/* vertical sky/ceiling-to-ground Covenant slipspace column */
		base.z += 0.10f;
		top.z = beam->top_z;
		{
			real_point3d p0, p1, p2, p3;

			p0 = base; p1 = base; p2 = top; p3 = top;
			p0.x -= w_out; p1.x += w_out; p2.x += w_out; p3.x -= w_out;
			render_debug_quadrilateral(TRUE, &p0, &p1, &p2, &p3, &outer_col);
			p0 = base; p1 = base; p2 = top; p3 = top;
			p0.y -= w_out; p1.y += w_out; p2.y += w_out; p3.y -= w_out;
			render_debug_quadrilateral(TRUE, &p0, &p1, &p2, &p3, &outer_col);

			p0 = base; p1 = base; p2 = top; p3 = top;
			p0.x -= w_in; p1.x += w_in; p2.x += w_in; p3.x -= w_in;
			render_debug_quadrilateral(TRUE, &p0, &p1, &p2, &p3, &core_col);
			p0 = base; p1 = base; p2 = top; p3 = top;
			p0.y -= w_in; p1.y += w_in; p2.y += w_in; p3.y -= w_in;
			render_debug_quadrilateral(TRUE, &p0, &p1, &p2, &p3, &core_col);

			render_debug_line(TRUE, &base, &top, &outline_col);
		}
	}
}

static void firefight_render_fx_beams(
	void)
{
	unsigned long now_ms = system_milliseconds();
	short index;

	for (index = 0; index < firefight.fx_beam_count; index++)
	{
		struct firefight_fx_beam const *fx = &firefight.fx_beams[index];
		unsigned long age_ms = now_ms - fx->start_ms;
		real t, fade, pulse, radius, w_out, w_in;
		real_argb_color outer_col, core_col, outline_col;
		real_point3d base = fx->position;
		real_point3d top = fx->position;
		short seg;

		if (age_ms >= fx->duration_ms || fx->duration_ms == 0)
			continue;
		t = (real)age_ms / (real)fx->duration_ms;
		fade = t < 0.72f ? 1.0f : PIN((1.0f - t) / 0.28f, 0.0f, 1.0f);
		pulse = 0.80f + 0.20f * (real)sin((real)(age_ms % 6283UL) * 0.008f);

		if (fx->style == _firefight_fx_supply)
		{
			/* bright emerald-green UNSC Supply Drop Beacon */
			radius = (1.45f + 0.16f * pulse) * fade;
			w_out = 0.42f * fade;
			w_in = 0.15f * fade;
			outer_col.alpha = 0.30f * pulse * fade;
			outer_col.red = 0.10f;
			outer_col.green = 1.0f;
			outer_col.blue = 0.38f;
			core_col.alpha = 0.56f * pulse * fade;
			core_col.red = 0.72f;
			core_col.green = 1.0f;
			core_col.blue = 0.80f;
			outline_col.alpha = 1.0f;
			outline_col.red = 0.30f * fade;
			outline_col.green = 1.0f * fade;
			outline_col.blue = 0.52f * fade;
		}
		else
		{
			/* tactical mint-cyan UNSC Marine Drop Beam */
			radius = (0.30f + 0.90f * (1.0f - t)) * fade;
			w_out = 0.32f * fade;
			w_in = 0.10f * fade;
			outer_col.alpha = 0.24f * fade;
			outer_col.red = 0.15f;
			outer_col.green = 0.92f;
			outer_col.blue = 0.85f;
			core_col.alpha = 0.46f * fade;
			core_col.red = 0.72f;
			core_col.green = 1.0f;
			core_col.blue = 0.96f;
			outline_col.alpha = 1.0f;
			outline_col.red = 0.40f * fade;
			outline_col.green = 0.98f * fade;
			outline_col.blue = 0.92f * fade;
		}

		for (seg = 0; seg < FIREFIGHT_BEAM_RING_SEGMENTS; seg++)
		{
			real a0 = (real)seg * (_pi * 2.0f / (real)FIREFIGHT_BEAM_RING_SEGMENTS);
			real a1 = (real)((seg + 1) % FIREFIGHT_BEAM_RING_SEGMENTS) *
				(_pi * 2.0f / (real)FIREFIGHT_BEAM_RING_SEGMENTS);
			real_point3d b0, b1;

			b0.x = base.x + (real)cos(a0) * radius;
			b0.y = base.y + (real)sin(a0) * radius;
			b0.z = base.z + 0.12f;
			b1.x = base.x + (real)cos(a1) * radius;
			b1.y = base.y + (real)sin(a1) * radius;
			b1.z = base.z + 0.12f;
			render_debug_line(TRUE, &b0, &b1, &outline_col);
			if (fx->style == _firefight_fx_supply)
			{
				real_point3d t0 = b0, t1 = b1;

				t0.z += 0.42f * fade;
				t1.z += 0.42f * fade;
				render_debug_quadrilateral(TRUE, &b0, &b1, &t1, &t0, &outer_col);
				render_debug_line(TRUE, &t0, &t1, &outline_col);
			}
		}

		if (fx->has_ceiling)
		{
			real ceil_r = radius * 0.70f;

			for (seg = 0; seg < FIREFIGHT_BEAM_RING_SEGMENTS; seg++)
			{
				real a0 = (real)seg * (_pi * 2.0f / (real)FIREFIGHT_BEAM_RING_SEGMENTS);
				real a1 = (real)((seg + 1) % FIREFIGHT_BEAM_RING_SEGMENTS) *
					(_pi * 2.0f / (real)FIREFIGHT_BEAM_RING_SEGMENTS);
				real_point3d c0, c1;

				c0.x = base.x + (real)cos(a0) * ceil_r;
				c0.y = base.y + (real)sin(a0) * ceil_r;
				c0.z = fx->top_z;
				c1.x = base.x + (real)cos(a1) * ceil_r;
				c1.y = base.y + (real)sin(a1) * ceil_r;
				c1.z = fx->top_z;
				render_debug_line(TRUE, &c0, &c1, &outline_col);
			}
		}

		base.z += 0.12f;
		top.z = fx->top_z;
		{
			real_point3d p0, p1, p2, p3;

			p0 = base; p1 = base; p2 = top; p3 = top;
			p0.x -= w_out; p1.x += w_out; p2.x += w_out; p3.x -= w_out;
			render_debug_quadrilateral(TRUE, &p0, &p1, &p2, &p3, &outer_col);
			p0 = base; p1 = base; p2 = top; p3 = top;
			p0.y -= w_out; p1.y += w_out; p2.y += w_out; p3.y -= w_out;
			render_debug_quadrilateral(TRUE, &p0, &p1, &p2, &p3, &outer_col);

			p0 = base; p1 = base; p2 = top; p3 = top;
			p0.x -= w_in; p1.x += w_in; p2.x += w_in; p3.x -= w_in;
			render_debug_quadrilateral(TRUE, &p0, &p1, &p2, &p3, &core_col);
			p0 = base; p1 = base; p2 = top; p3 = top;
			p0.y -= w_in; p1.y += w_in; p2.y += w_in; p3.y -= w_in;
			render_debug_quadrilateral(TRUE, &p0, &p1, &p2, &p3, &core_col);
		}
	}
}

static boolean firefight_point_in_zone(
	real_point3d const *pos,
	real radius_sq)
{
	real dx = pos->x - firefight.zone_center.x;
	real dy = pos->y - firefight.zone_center.y;

	return pos->z >= firefight.zone_center.z - FIREFIGHT_ZONE_BELOW_Z &&
		pos->z <= firefight.zone_center.z + FIREFIGHT_ZONE_ABOVE_Z &&
		(dx * dx + dy * dy) <= radius_sq;
}

static void firefight_update_zone_breach(
	long now)
{
	short count = 0;
	short index;
	real breach_r_sq = (FIREFIGHT_ZONE_RADIUS + 0.5f) * (FIREFIGHT_ZONE_RADIUS + 0.5f);

	if (!firefight.zone_locked || firefight.phase != _firefight_phase_wave)
	{
		firefight.zone_breached = FALSE;
		firefight.zone_breach_count = 0;
		return;
	}
	for (index = 0; index < firefight.enemy_count; index++)
	{
		struct object_datum *unit = object_try_and_get_and_verify_type(
			firefight.enemies[index].unit_index, _object_mask_unit);

		if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit))
			continue;
		if (firefight_point_in_zone(&unit->object.position, breach_r_sq))
		{
			count++;
		}
	}
	/* also detect untracked Flood Infection Forms popped out of exploding Carrier Forms */
	if (firefight.encounter_index != NONE)
	{
		struct data_iterator actor_iter;
		struct actor_datum *actor;

		data_iterator_new(&actor_iter, actor_data);
		while ((actor = (struct actor_datum *)data_iterator_next(&actor_iter)) != NULL)
		{
			long unit_index;

			if (!actor->meta.swarm || actor->meta.encounter_index != firefight.encounter_index)
				continue;
			unit_index = actor->meta.swarm_unit_index;
			while (unit_index != NONE)
			{
				struct object_datum *unit = object_try_and_get_and_verify_type(unit_index, _object_mask_unit);
				long next_unit;
				boolean tracked = FALSE;

				if (!unit)
					break;
				next_unit = ((struct unit_datum *)unit)->unit.swarm_next_unit_index;
				if (!TEST_FLAG(unit->object.damage_flags, _object_dead_bit) &&
					firefight_point_in_zone(&unit->object.position, breach_r_sq))
				{
					for (index = 0; index < firefight.enemy_count; index++)
					{
						if (firefight.enemies[index].unit_index == unit_index)
						{
							tracked = TRUE;
							break;
						}
					}
					if (!tracked)
						count++;
				}
				unit_index = next_unit;
			}
		}
	}
	if (count > 0)
	{
		if (!firefight.zone_breached && now >= firefight.next_breach_alert_tick)
		{
			firefight_play_cue(_firefight_cue_breach);
			firefight_announce("PERIMETER BREACHED! Clear the zone!");
			firefight.next_breach_alert_tick = now + 12 * TICKS_PER_SECOND;
		}
		firefight.zone_breached = TRUE;
		firefight.zone_breach_count = count;
		firefight.wave_breach_ticks++;
	}
	else
	{
		firefight.zone_breached = FALSE;
		firefight.zone_breach_count = 0;
	}
}

/* clears all active wave enemies (including untracked Flood swarms) and in-flight beams
without disturbing players or allied squad members */
static void firefight_clear_wave_enemies(
	void)
{
	short index;

	firefight_clear_navpoints();
	for (index = 0; index < firefight.enemy_count; index++)
	{
		long unit_index = firefight.enemies[index].unit_index;

		if (unit_index != NONE &&
			object_try_and_get_and_verify_type(unit_index, _object_mask_unit) != NULL)
		{
			object_delete(unit_index);
		}
	}
	if (firefight.encounter_index != NONE)
	{
		struct data_iterator actor_iter;
		struct actor_datum *actor;

		data_iterator_new(&actor_iter, actor_data);
		while ((actor = (struct actor_datum *)data_iterator_next(&actor_iter)) != NULL)
		{
			long unit_index;

			if (!actor->meta.swarm || actor->meta.encounter_index != firefight.encounter_index)
				continue;
			unit_index = actor->meta.swarm_unit_index;
			while (unit_index != NONE)
			{
				struct object_datum *unit = object_try_and_get_and_verify_type(unit_index, _object_mask_unit);
				long next_unit;

				if (!unit)
					break;
				next_unit = ((struct unit_datum *)unit)->unit.swarm_next_unit_index;
				object_delete(unit_index);
				unit_index = next_unit;
			}
		}
	}
	firefight.enemy_count = 0;
	firefight.beam_count = 0;
	firefight.remaining_to_spawn = 0;
}

/* transitions cleanly into the Victory or Defeat summary phase, saves per-map records &
Top-5 leaderboard, and keeps players upright in VR before returning to Lobby / Main Menu */
static void firefight_enter_match_end(
	boolean victory,
	char const *reason)
{
	char message[160];
	real_point3d living[1];

	firefight_clear_navpoints();
	firefight_clear_zone_marker();
	firefight.zone_locked = FALSE;
	firefight.zone_breached = FALSE;
	firefight.zone_breach_count = 0;
	firefight.zone_abandoned = FALSE;
	firefight.zone_abandon_ticks = 0;
	firefight.last_abandon_second = 99;
	firefight.zone_defenders_in = FALSE;
	firefight.zone_contested = FALSE;
	firefight.zone_overrun_active = FALSE;
	firefight.match_victory = victory;
	snprintf(firefight.end_reason, sizeof(firefight.end_reason), "%s", reason ? reason : "");
	ai_erase(NONE, NONE, NONE, FALSE);
	firefight.enemy_count = 0;
	firefight.beam_count = 0;
	firefight.fx_beam_count = 0;
	firefight.ally_count = 0;
	firefight.supply_health_pack_count = 0;
	firefight.remaining_to_spawn = 0;
	firefight_update_and_save_records(victory);
	firefight_record_leaderboard_run();

	/* revive wiped players so they stand upright in VR while viewing the summary card */
	if (firefight_living_players(living, NULL, 1) <= 0)
		players_respawn_at_checkpoint();
	firefight.phase = _firefight_phase_game_over;
	firefight.phase_end_tick = game_time_get() + FIREFIGHT_GAME_OVER_TICKS;
	firefight.game_over_exited = FALSE;
	firefight_play_cue(victory ? _firefight_cue_wave_clear : _firefight_cue_breach);

	if (firefight.last_run_rank > 0)
	{
		snprintf(message, sizeof(message),
			"%s%s%s! Rank #%d on %s | Wave %d | Kills: %ld | Score: %ld",
			reason && reason[0] ? reason : "",
			reason && reason[0] ? " - " : "",
			victory ? "FIREFIGHT VICTORY" : "FIREFIGHT OVER",
			(int)firefight.last_run_rank,
			firefight.map_key[0] ? firefight.map_key : "map",
			(int)firefight.wave,
			firefight.kills,
			firefight.score);
	}
	else
	{
		snprintf(message, sizeof(message),
			"%s%s%s! Wave %d | Kills: %ld | Score: %ld%s",
			reason && reason[0] ? reason : "",
			reason && reason[0] ? " - " : "",
			victory ? "FIREFIGHT VICTORY" : "FIREFIGHT OVER",
			(int)firefight.wave,
			firefight.kills,
			firefight.score,
			(firefight.new_wave_record || firefight.new_score_record) ? " [NEW RECORD!]" : "");
	}
	firefight_announce(message);
}

/* concludes a Defend Zone hill (secured at 100% or overrun by hostiles) and either triggers
Victory/Defeat or relocates to the next hill */
static void firefight_complete_defend_zone(
	boolean secured,
	long now)
{
	char message[160];

	firefight_clear_wave_enemies();
	firefight.zone_breached = FALSE;
	firefight.zone_breach_count = 0;
	firefight.zone_abandoned = FALSE;
	firefight.zone_abandon_ticks = 0;
	firefight.last_abandon_second = 99;
	firefight.zone_contested = FALSE;
	firefight.zone_overrun_active = FALSE;
	firefight.zone_capture = secured ? 100.0f : 0.0f;
	firefight.zone_enemy_progress = 0.0f;

	if (secured)
	{
		boolean clean_hold = firefight.wave_breach_ticks < FIREFIGHT_CLEAN_ZONE_MAX_BREACH_TICKS;
		long zone_bonus = clean_hold ? (long)firefight.wave * 250L : 0L;

		firefight.zones_secured++;
		firefight.score += (long)firefight.wave * 500L + zone_bonus;
		firefight.total_zone_bonus += zone_bonus;
		if (firefight.lives < FIREFIGHT_MAX_LIVES)
			firefight.lives++;

		if (firefight.zones_secured >= FIREFIGHT_ZONE_WIN_COUNT)
		{
			firefight.victory_bonus = 2000L + (long)firefight.lives * 500L +
				(long)MAX(0, FIREFIGHT_ZONE_MAX_LOSSES - firefight.zones_lost) * 500L;
			firefight.score += firefight.victory_bonus;
			firefight_enter_match_end(TRUE, "ALL 5 ZONES SECURED");
			return;
		}

		firefight_update_and_save_records(TRUE);
		firefight_pick_defend_zone(TRUE);
		firefight_drop_wave_supplies(clean_hold);
		players_respawn_at_checkpoint();
		firefight_ensure_players_armed();
		firefight_reinforce_allies(TRUE);
		firefight_play_cue(_firefight_cue_wave_clear);
		if (zone_bonus > 0)
		{
			snprintf(message, sizeof(message),
				"ZONE %d/%d SECURED! CLEAN HOLD +%ld! Next zone active in 14s (+1 Life: %d)",
				(int)firefight.zones_secured, (int)FIREFIGHT_ZONE_WIN_COUNT,
				zone_bonus, (int)firefight.lives);
		}
		else
		{
			snprintf(message, sizeof(message),
				"ZONE %d/%d SECURED! Move to the new blue ring - Next in 14s (+1 Life: %d)",
				(int)firefight.zones_secured, (int)FIREFIGHT_ZONE_WIN_COUNT,
				(int)firefight.lives);
		}
		firefight_announce(message);
		firefight.phase = _firefight_phase_intermission;
		firefight.phase_end_tick = now + 14 * TICKS_PER_SECOND;
		firefight.last_countdown_second = 99;
		return;
	}

	firefight.zones_lost++;
	if (firefight.zones_lost >= FIREFIGHT_ZONE_MAX_LOSSES)
	{
		firefight_enter_match_end(FALSE, "3 ZONES OVERRUN");
		return;
	}

	firefight_pick_defend_zone(TRUE);
	firefight_resupply_players(FALSE);
	players_respawn_at_checkpoint();
	firefight_ensure_players_armed();
	firefight_reinforce_allies(TRUE);
	firefight_play_cue(_firefight_cue_breach);
	snprintf(message, sizeof(message),
		"ZONE OVERRUN! (%d/%d lost) Regroup at the next blue ring in 12s!",
		(int)firefight.zones_lost, (int)FIREFIGHT_ZONE_MAX_LOSSES);
	firefight_announce(message);
	firefight.phase = _firefight_phase_intermission;
	firefight.phase_end_tick = now + 12 * TICKS_PER_SECOND;
	firefight.last_countdown_second = 99;
}

/* updates Defend Zone capture/overrun objectives and Fortress integrity/presence during active
waves. Returns TRUE if the current wave or match ended on this tick. */
static boolean firefight_update_zone_presence(
	long now)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count;
	short index;
	real hold_r_sq = (FIREFIGHT_ZONE_RADIUS + FIREFIGHT_ZONE_HOLD_BUFFER) *
		(FIREFIGHT_ZONE_RADIUS + FIREFIGHT_ZONE_HOLD_BUFFER);
	boolean any_inside = FALSE;

	if (!firefight.zone_locked || firefight.phase != _firefight_phase_wave)
	{
		firefight.zone_abandoned = FALSE;
		firefight.zone_abandon_ticks = 0;
		firefight.last_abandon_second = 99;
		firefight.zone_defenders_in = FALSE;
		firefight.zone_contested = FALSE;
		firefight.zone_overrun_active = FALSE;
		return FALSE;
	}

	player_count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	if (player_count <= 0)
	{
		/* never double-penalize while the team is dead awaiting respawn */
		firefight.zone_abandoned = FALSE;
		firefight.zone_abandon_ticks = 0;
		firefight.last_abandon_second = 99;
		firefight.zone_defenders_in = FALSE;
		firefight.zone_contested = FALSE;
		firefight.zone_overrun_active = FALSE;
		return FALSE;
	}

	for (index = 0; index < player_count; index++)
	{
		if (firefight_point_in_zone(&players[index], hold_r_sq))
		{
			any_inside = TRUE;
			break;
		}
	}

	/* living allied squad members holding the perimeter cover tactical player sorties */
	if (!any_inside)
	{
		for (index = 0; index < firefight.ally_count; index++)
		{
			struct object_datum *unit = object_try_and_get_and_verify_type(
				firefight.allies[index].unit_index, _object_mask_unit);

			if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit))
				continue;
			if (firefight_point_in_zone(&unit->object.position, hold_r_sq))
			{
				any_inside = TRUE;
				break;
			}
		}
	}

	firefight.zone_defenders_in = any_inside;
	firefight.zone_contested = any_inside && firefight.zone_breach_count > 0;
	firefight.zone_overrun_active = !any_inside && firefight.zone_breach_count > 0;

	/* ---- DEFEND ZONE: KotH capture (0..100%) vs hostile takeover (0..100%) ---- */
	if (firefight.mode == _firefight_mode_zone)
	{
		if (any_inside && firefight.zone_breach_count == 0)
		{
			/* uncontested hold: charge smoothly toward 100% (~50 s clean hold) */
			firefight.zone_abandoned = FALSE;
			firefight.zone_enemy_progress -= 100.0f / (8.0f * (real)TICKS_PER_SECOND);
			if (firefight.zone_enemy_progress < 0.0f)
				firefight.zone_enemy_progress = 0.0f;
			firefight.zone_capture += 100.0f / (50.0f * (real)TICKS_PER_SECOND);

			if (firefight.zone_capture >= 50.0f && firefight.last_capture_milestone < 50)
			{
				firefight.last_capture_milestone = 50;
				firefight_play_cue(_firefight_cue_tick);
				firefight_announce("Zone 50% secured!");
			}
			else if (firefight.zone_capture >= 75.0f && firefight.last_capture_milestone < 75)
			{
				firefight.last_capture_milestone = 75;
				firefight_play_cue(_firefight_cue_tick);
				firefight_announce("Zone 75% secured - hold the line!");
			}

			if (firefight.zone_capture >= 100.0f)
			{
				firefight.zone_capture = 100.0f;
				firefight_complete_defend_zone(TRUE, now);
				return TRUE;
			}
		}
		else if (firefight.zone_contested)
		{
			/* defenders and enemies both in ring: progress frozen until hostiles are cleared */
			firefight.zone_abandoned = FALSE;
			firefight.zone_enemy_progress -= 100.0f / (12.0f * (real)TICKS_PER_SECOND);
			if (firefight.zone_enemy_progress < 0.0f)
				firefight.zone_enemy_progress = 0.0f;
		}
		else if (firefight.zone_overrun_active)
		{
			/* unopposed enemies inside the ring actively capture it (~11-16 s takeover) */
			real mult = 1.0f + MIN((real)(firefight.zone_breach_count - 1) * 0.15f, 0.50f);

			firefight.zone_abandoned = TRUE;
			firefight.zone_enemy_progress += (100.0f / (16.0f * (real)TICKS_PER_SECOND)) * mult;
			firefight.zone_capture -= 100.0f / (35.0f * (real)TICKS_PER_SECOND);
			if (firefight.zone_capture < 0.0f)
				firefight.zone_capture = 0.0f;
			if (now >= firefight.next_overrun_alert_tick)
			{
				firefight_play_cue(_firefight_cue_breach);
				firefight_announce("HOSTILES CAPTURING ZONE! Get back inside the ring!");
				firefight.next_overrun_alert_tick = now + 5 * TICKS_PER_SECOND;
			}
			if (firefight.zone_enemy_progress >= 100.0f)
			{
				firefight.zone_enemy_progress = 100.0f;
				firefight_complete_defend_zone(FALSE, now);
				return TRUE;
			}
		}
		else
		{
			/* empty ring: gentle decay & golden ring reminder to step inside */
			firefight.zone_abandoned = TRUE;
			firefight.zone_capture -= 100.0f / (160.0f * (real)TICKS_PER_SECOND);
			if (firefight.zone_capture < 0.0f)
				firefight.zone_capture = 0.0f;
		}
		return FALSE;
	}

	/* ---- FORTRESS: stronghold integrity (100..0%) + 10 s abandon timer ---- */
	if (firefight.zone_breach_count > 0)
	{
		real drain_per_sec = MIN(8.0f, 1.8f + (real)(firefight.zone_breach_count - 1) * 1.4f);

		firefight.fortress_integrity -= drain_per_sec / (real)TICKS_PER_SECOND;
		if (firefight.fortress_integrity <= 50.0f && firefight.last_integrity_warn > 50)
		{
			firefight.last_integrity_warn = 50;
			firefight_play_cue(_firefight_cue_breach);
			firefight_announce("WARNING: FORTRESS INTEGRITY AT 50%!");
		}
		else if (firefight.fortress_integrity <= 25.0f && firefight.last_integrity_warn > 25)
		{
			firefight.last_integrity_warn = 25;
			firefight_play_cue(_firefight_cue_breach);
			firefight_announce("CRITICAL: FORTRESS INTEGRITY AT 25%!");
		}
		if (firefight.fortress_integrity <= 0.0f)
		{
			firefight.fortress_integrity = 0.0f;
			firefight_enter_match_end(FALSE, "FORTRESS DESTROYED");
			return TRUE;
		}
	}

	if (any_inside)
	{
		firefight.zone_abandoned = FALSE;
		firefight.zone_abandon_ticks = 0;
		firefight.last_abandon_second = 99;
		return FALSE;
	}

	firefight.zone_abandon_ticks++;
	if (firefight.zone_abandon_ticks < FIREFIGHT_ZONE_ABANDON_GRACE_TICKS)
		return FALSE;

	firefight.zone_abandoned = TRUE;
	if (firefight.zone_abandon_ticks >= FIREFIGHT_ZONE_ABANDON_LIMIT_TICKS)
	{
		char message[144];

		firefight.zone_abandoned = FALSE;
		firefight.zone_abandon_ticks = 0;
		firefight.last_abandon_second = 99;
		if (firefight.wave_breach_ticks < FIREFIGHT_CLEAN_ZONE_MAX_BREACH_TICKS)
			firefight.wave_breach_ticks = FIREFIGHT_CLEAN_ZONE_MAX_BREACH_TICKS;
		if (firefight.lives > 0)
			firefight.lives--;

		if (firefight.lives > 0)
		{
			firefight_teleport_players_to(&firefight.zone_center, NULL);
			firefight_add_fx_beam(&firefight.zone_center, _firefight_fx_ally, 1400UL, 10.0f);
			firefight_play_cue(_firefight_cue_breach);
			platform_log("Firefight: fortress abandoned timeout -> -1 life (lives=%d), returning players to perimeter",
				(int)firefight.lives);
			snprintf(message, sizeof(message),
				"FORTRESS ABANDONED! -1 Life - Returning to base (Lives: %d)",
				(int)firefight.lives);
			firefight_announce(message);
			return FALSE;
		}

		platform_log("Firefight: fortress abandoned with 0 lives remaining -> Game Over");
		firefight_enter_match_end(FALSE, "FORTRESS ABANDONED");
		return TRUE;
	}

	{
		long ticks_left = FIREFIGHT_ZONE_ABANDON_LIMIT_TICKS - firefight.zone_abandon_ticks;
		long secs = (ticks_left + TICKS_PER_SECOND - 1) / TICKS_PER_SECOND;

		if (secs < 1)
			secs = 1;
		if (secs != firefight.last_abandon_second)
		{
			boolean first_warning = (firefight.last_abandon_second == 99);
			char message[128];

			firefight.last_abandon_second = secs;
			if (first_warning)
			{
				firefight_play_cue(_firefight_cue_breach);
				snprintf(message, sizeof(message),
					"FORTRESS UNGUARDED! Return to base in %lds!", secs);
				firefight_announce(message);
			}
			else
			{
				firefight_play_cue(_firefight_cue_tick);
				if (secs <= 5)
				{
					snprintf(message, sizeof(message),
						"RETURN TO FORTRESS! %lds...", secs);
					firefight_announce(message);
				}
			}
		}
	}
	return FALSE;
}

/* subtle cyan overhead diamond above allied Sangheili Elites so players never
mistake friendly Elites for Flood Combat Forms in dark indoor corridors */
static void firefight_render_ally_markers(
	void)
{
	real_argb_color col;
	short index;

	if (firefight.ally_kind != _firefight_ally_elites || firefight.ally_count <= 0)
		return;
	col.alpha = 1.0f;
	col.red = 0.25f;
	col.green = 0.96f;
	col.blue = 1.0f;
	for (index = 0; index < firefight.ally_count; index++)
	{
		struct object_datum *unit = object_try_and_get_and_verify_type(
			firefight.allies[index].unit_index, _object_mask_unit);
		real_point3d c, top, bot, n, s, e, w;
		real r = 0.14f;

		if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit))
			continue;
		c = unit->object.position;
		c.z += 1.08f;
		top = c; top.z += r;
		bot = c; bot.z -= r;
		n = c; n.y += r;
		s = c; s.y -= r;
		e = c; e.x += r;
		w = c; w.x -= r;
		render_debug_line(TRUE, &top, &n, &col);
		render_debug_line(TRUE, &top, &s, &col);
		render_debug_line(TRUE, &top, &e, &col);
		render_debug_line(TRUE, &top, &w, &col);
		render_debug_line(TRUE, &bot, &n, &col);
		render_debug_line(TRUE, &bot, &s, &col);
		render_debug_line(TRUE, &bot, &e, &col);
		render_debug_line(TRUE, &bot, &w, &col);
	}
}

/* static animation color/value storage kept alive until rasterizer_transparent_geometry_draw() */
static real_rgb_color firefight_hill_anim_colors[4];
static real firefight_hill_anim_values[4];

static long firefight_hill_shader_index(
	void)
{
	struct game_globals *game_globals = scenario_get_game_globals();
	struct game_globals_multiplayer_information *mp;

	if (!game_globals || game_globals->multiplayer_information.count <= 0)
		return NONE;
	mp = TAG_BLOCK_GET_ELEMENT(
		&game_globals->multiplayer_information,
		0,
		struct game_globals_multiplayer_information);
	return mp ? mp->hill_shader.index : NONE;
}

static void firefight_zone_palette(
	real t_sec,
	real_rgb_color *base_rgb,
	real_rgb_color *bright_rgb,
	real *out_orbit_speed,
	real *out_rise_speed,
	real *out_pulse)
{
	if (firefight.zone_overrun_active)
	{
		/* blazing crimson strobe when hostiles are actively taking an unguarded hill */
		*out_pulse = 0.58f + 0.42f * (real)sin(t_sec * 14.5f);
		base_rgb->red = 1.0f;
		base_rgb->green = 0.08f;
		base_rgb->blue = 0.06f;
		bright_rgb->red = 1.0f;
		bright_rgb->green = 0.48f;
		bright_rgb->blue = 0.24f;
		*out_orbit_speed = 2.65f;
		*out_rise_speed = 1.25f;
	}
	else if (firefight.zone_breached || firefight.zone_contested)
	{
		/* aggressive pulsing crimson-orange when hostiles enter the zone */
		*out_pulse = 0.65f + 0.35f * (real)sin(t_sec * 10.5f);
		base_rgb->red = 1.0f;
		base_rgb->green = 0.22f;
		base_rgb->blue = 0.06f;
		bright_rgb->red = 1.0f;
		bright_rgb->green = 0.64f;
		bright_rgb->blue = 0.24f;
		*out_orbit_speed = 1.85f;
		*out_rise_speed = 0.85f;
	}
	else if (firefight.zone_abandoned)
	{
		/* urgent warning gold when no defenders are in the perimeter */
		*out_pulse = 0.62f + 0.38f * (real)sin(t_sec * 12.0f);
		base_rgb->red = 1.0f;
		base_rgb->green = 0.72f;
		base_rgb->blue = 0.08f;
		bright_rgb->red = 1.0f;
		bright_rgb->green = 0.96f;
		bright_rgb->blue = 0.56f;
		*out_orbit_speed = 2.20f;
		*out_rise_speed = 1.00f;
	}
	else
	{
		/* serene Bungie hologram cyan (warming toward emerald-cyan as a hill nears 100%) */
		real cap_t = firefight.mode == _firefight_mode_zone ?
			PIN(firefight.zone_capture * 0.01f, 0.0f, 1.0f) : 0.0f;

		*out_pulse = 0.82f + 0.18f * (real)sin(t_sec * (3.1f + cap_t * 3.5f));
		base_rgb->red = 0.10f + 0.06f * cap_t;
		base_rgb->green = (firefight.mode == _firefight_mode_zone ? 0.74f : 0.86f) + 0.22f * cap_t;
		base_rgb->blue = 1.0f - 0.18f * cap_t;
		bright_rgb->red = 0.62f + 0.24f * cap_t;
		bright_rgb->green = 0.96f + 0.04f * cap_t;
		bright_rgb->blue = 1.0f - 0.12f * cap_t;
		*out_orbit_speed = 0.95f + 0.65f * cap_t;
		*out_rise_speed = 0.45f + 0.35f * cap_t;
	}
}

static void firefight_draw_shaded_quad(
	real_point3d const *p0,
	real_point3d const *p1,
	real_point3d const *p2,
	real_point3d const *p3,
	real_argb_color const *c0,
	real_argb_color const *c1,
	real_argb_color const *c2,
	real_argb_color const *c3)
{
	rasterizer_debug_triangle_shaded(p0, p1, p2, c0, c1, c2);
	rasterizer_debug_triangle_shaded(p0, p2, p3, c0, c2, c3);
}

/* samples the terrain-following perimeter ring at a continuous segment index in [0, 32) */
static void firefight_sample_zone_ring(
	real u,
	real_point3d *out_pos)
{
	real const segs = (real)FIREFIGHT_ZONE_RING_SEGMENTS;
	real wrapped;
	short i0, i1;
	real f;

	wrapped = u - (real)floor(u / segs) * segs;
	if (wrapped < 0.0f)
		wrapped += segs;
	i0 = (short)wrapped;
	if (i0 < 0)
		i0 = 0;
	else if (i0 >= FIREFIGHT_ZONE_RING_SEGMENTS)
		i0 = FIREFIGHT_ZONE_RING_SEGMENTS - 1;
	i1 = (short)((i0 + 1) % FIREFIGHT_ZONE_RING_SEGMENTS);
	f = wrapped - (real)i0;
	out_pos->x = firefight.zone_ring[i0].x + (firefight.zone_ring[i1].x - firefight.zone_ring[i0].x) * f;
	out_pos->y = firefight.zone_ring[i0].y + (firefight.zone_ring[i1].y - firefight.zone_ring[i0].y) * f;
	out_pos->z = firefight.zone_ring[i0].z + (firefight.zone_ring[i1].z - firefight.zone_ring[i0].z) * f;
}

/* submits Bungie's native King of the Hill hill_shader transparent wall via render_dynamic_quad()
whenever the loaded map includes multiplayer_information->hill_shader (custom/MP-derived maps) */
void firefight_render_zone_transparent(
	void)
{
	long shader_index;
	real perimeter = 0.0f;
	real inverse_segment_count;
	real texels_per_unit;
	real previous_u = 0.0f;
	real accumulated_distance = 0.0f;
	real t_sec;
	real_rgb_color base_rgb, bright_rgb;
	real orbit_speed, rise_speed, pulse;
	struct render_animation animation;
	short index;

	if (!firefight.active || !firefight.zone_locked || !firefight.zone_ring_valid)
		return;
	shader_index = firefight_hill_shader_index();
	if (shader_index == NONE)
		return;

	for (index = 0; index < FIREFIGHT_ZONE_RING_SEGMENTS; index++)
	{
		short next = (short)((index + 1) % FIREFIGHT_ZONE_RING_SEGMENTS);

		perimeter += distance3d(&firefight.zone_ring[index], &firefight.zone_ring[next]);
	}
	if (perimeter < 0.5f)
		return;

	t_sec = (real)(system_milliseconds() % 3600000UL) * 0.001f;
	firefight_zone_palette(t_sec, &base_rgb, &bright_rgb, &orbit_speed, &rise_speed, &pulse);
	for (index = 0; index < 4; index++)
	{
		firefight_hill_anim_colors[index].red = PIN(base_rgb.red * (0.80f + 0.20f * pulse), 0.0f, 1.0f);
		firefight_hill_anim_colors[index].green = PIN(base_rgb.green * (0.80f + 0.20f * pulse), 0.0f, 1.0f);
		firefight_hill_anim_colors[index].blue = PIN(base_rgb.blue * (0.80f + 0.20f * pulse), 0.0f, 1.0f);
		firefight_hill_anim_values[index] = 0.0f;
	}
	animation.colors = firefight_hill_anim_colors;
	animation.values = firefight_hill_anim_values;

	inverse_segment_count = (real)(1.0 / floor(perimeter + 0.5f));
	texels_per_unit = 1.0f / (inverse_segment_count * perimeter);

	for (index = 0; index < FIREFIGHT_ZONE_RING_SEGMENTS; index++)
	{
		short next = (short)((index + 1) % FIREFIGHT_ZONE_RING_SEGMENTS);
		struct model_vertex_uncompressed vertices[NUMBER_OF_VERTICES_PER_QUADRILATERAL];
		real_vector3d sides[2];
		real_vector3d normal;
		real edge_length = distance3d(&firefight.zone_ring[index], &firefight.zone_ring[next]);
		real edge_end_u = (edge_length + accumulated_distance) * texels_per_unit;

		accumulated_distance += edge_length;
		csmemset(vertices, 0, sizeof(vertices));
		vertices[0].position = firefight.zone_ring[index];
		vertices[0].position.z += 0.04f;
		vertices[1].position = vertices[0].position;
		vertices[1].position.z += 0.80f;
		vertices[3].position = firefight.zone_ring[next];
		vertices[3].position.z += 0.04f;
		vertices[2].position = vertices[3].position;
		vertices[2].position.z += 0.80f;

		vector_from_points3d(&vertices[0].position, &vertices[1].position, &sides[0]);
		vector_from_points3d(&vertices[1].position, &vertices[2].position, &sides[1]);
		cross_product3d(&sides[0], &sides[1], &normal);
		normalize3d(&normal);
		vertices[0].normal = vertices[1].normal = vertices[2].normal = vertices[3].normal = normal;

		vertices[0].texcoord.x = previous_u * inverse_segment_count;
		vertices[0].texcoord.y = 1.0f;
		vertices[1].texcoord.x = previous_u * inverse_segment_count;
		vertices[1].texcoord.y = 0.2f;
		vertices[2].texcoord.x = edge_end_u * inverse_segment_count;
		vertices[2].texcoord.y = 0.2f;
		vertices[3].texcoord.x = edge_end_u * inverse_segment_count;
		vertices[3].texcoord.y = 1.0f;
		previous_u = edge_end_u;

		render_dynamic_quad(
			vertices,
			shader_index,
			NULL,
			&animation,
			1.0f / inverse_segment_count,
			1.0f);
	}
}

void firefight_render_zone_visual(
	void)
{
	real t_sec;
	real_rgb_color base_rgb, bright_rgb;
	real orbit_speed, rise_speed, pulse;
	short index;

	if (!firefight.active)
		return;
	firefight_render_spawn_beams();
	firefight_render_fx_beams();
	firefight_render_ally_markers();

	t_sec = (real)(system_milliseconds() % 3600000UL) * 0.001f;
	firefight_zone_palette(t_sec, &base_rgb, &bright_rgb, &orbit_speed, &rise_speed, &pulse);

	if (firefight.zone_locked && firefight.zone_ring_valid)
	{
		boolean has_native_hill = firefight_hill_shader_index() != NONE;
		real orbit_rad = t_sec * orbit_speed * 2.1f;
		real orbit_seg = t_sec * orbit_speed * 2.2f;
		real base_alpha = (firefight.zone_abandoned || firefight.zone_breached) ? 0.54f : 0.46f;
		real_point3d spire_base = firefight.zone_center;
		real_point3d spire_top = firefight.zone_center;
		short ring_k;
		short chev_k;

		if (!has_native_hill)
		{
			/* 1) smooth GPU-interpolated vertical gradient KotH energy curtain (bright base
			fading softly to alpha = 0 at the top) with a traveling azimuthal shimmer + glowing rim */
			for (index = 0; index < FIREFIGHT_ZONE_RING_SEGMENTS; index++)
			{
				short next = (short)((index + 1) % FIREFIGHT_ZONE_RING_SEGMENTS);
				real a0 = (real)index * (_pi * 2.0f / (real)FIREFIGHT_ZONE_RING_SEGMENTS);
				real a1 = (real)next * (_pi * 2.0f / (real)FIREFIGHT_ZONE_RING_SEGMENTS);
				real w0 = 0.5f + 0.5f * (real)sin(a0 * 4.0f - orbit_rad);
				real w1 = 0.5f + 0.5f * (real)sin(a1 * 4.0f - orbit_rad);
				real_point3d b0 = firefight.zone_ring[index];
				real_point3d b1 = firefight.zone_ring[next];
				real_point3d t0 = b0;
				real_point3d t1 = b1;
				real_argb_color cb0, cb1, ct0, ct1, rim0, rim1;
				real mix0 = 0.20f + 0.45f * w0;
				real mix1 = 0.20f + 0.45f * w1;

				b0.z += 0.04f;
				b1.z += 0.04f;
				t0.z += 0.88f;
				t1.z += 0.88f;

				cb0.alpha = base_alpha * pulse * (0.72f + 0.28f * w0);
				cb0.red = base_rgb.red + (bright_rgb.red - base_rgb.red) * (0.28f * w0);
				cb0.green = base_rgb.green + (bright_rgb.green - base_rgb.green) * (0.28f * w0);
				cb0.blue = base_rgb.blue + (bright_rgb.blue - base_rgb.blue) * (0.28f * w0);

				cb1.alpha = base_alpha * pulse * (0.72f + 0.28f * w1);
				cb1.red = base_rgb.red + (bright_rgb.red - base_rgb.red) * (0.28f * w1);
				cb1.green = base_rgb.green + (bright_rgb.green - base_rgb.green) * (0.28f * w1);
				cb1.blue = base_rgb.blue + (bright_rgb.blue - base_rgb.blue) * (0.28f * w1);

				ct0 = cb0;
				ct0.alpha = 0.0f;
				ct1 = cb1;
				ct1.alpha = 0.0f;

				firefight_draw_shaded_quad(&b0, &b1, &t1, &t0, &cb0, &cb1, &ct1, &ct0);

				/* batched opaque glowing floor rim pulsing smoothly with the traveling wave */
				rim0.alpha = 1.0f;
				rim0.red = PIN((base_rgb.red + (bright_rgb.red - base_rgb.red) * mix0) * pulse, 0.0f, 1.0f);
				rim0.green = PIN((base_rgb.green + (bright_rgb.green - base_rgb.green) * mix0) * pulse, 0.0f, 1.0f);
				rim0.blue = PIN((base_rgb.blue + (bright_rgb.blue - base_rgb.blue) * mix0) * pulse, 0.0f, 1.0f);

				rim1.alpha = 1.0f;
				rim1.red = PIN((base_rgb.red + (bright_rgb.red - base_rgb.red) * mix1) * pulse, 0.0f, 1.0f);
				rim1.green = PIN((base_rgb.green + (bright_rgb.green - base_rgb.green) * mix1) * pulse, 0.0f, 1.0f);
				rim1.blue = PIN((base_rgb.blue + (bright_rgb.blue - base_rgb.blue) * mix1) * pulse, 0.0f, 1.0f);

				b0.z += 0.01f;
				b1.z += 0.01f;
				rasterizer_debug_line_shaded(&b0, &b1, &rim0, &rim1);
			}

			/* 2) two staggered holographic scanline rings continuously rising & fading out */
			for (ring_k = 0; ring_k < 2; ring_k++)
			{
				real raw_t = t_sec * rise_speed + (real)ring_k * 0.5f;
				real rise_t = raw_t - (real)floor(raw_t);
				real z_off = 0.07f + rise_t * 0.78f;
				real env = (real)sin(rise_t * _pi);
				real ring_alpha = 0.62f * env * pulse;

				if (ring_alpha <= 0.02f)
					continue;
				for (index = 0; index < FIREFIGHT_ZONE_RING_SEGMENTS; index++)
				{
					short next = (short)((index + 1) % FIREFIGHT_ZONE_RING_SEGMENTS);
					real a0 = (real)index * (_pi * 2.0f / (real)FIREFIGHT_ZONE_RING_SEGMENTS);
					real a1 = (real)next * (_pi * 2.0f / (real)FIREFIGHT_ZONE_RING_SEGMENTS);
					real w0 = 0.72f + 0.28f * (real)sin(a0 * 4.0f - orbit_rad);
					real w1 = 0.72f + 0.28f * (real)sin(a1 * 4.0f - orbit_rad);
					real_point3d p0 = firefight.zone_ring[index];
					real_point3d p1 = firefight.zone_ring[next];
					real_argb_color c0, c1;

					p0.z += z_off;
					p1.z += z_off;
					c0.alpha = ring_alpha * w0;
					c0.red = bright_rgb.red;
					c0.green = bright_rgb.green;
					c0.blue = bright_rgb.blue;
					c1.alpha = ring_alpha * w1;
					c1.red = bright_rgb.red;
					c1.green = bright_rgb.green;
					c1.blue = bright_rgb.blue;
					rasterizer_debug_line_shaded(&p0, &p1, &c0, &c1);
				}
			}
		}

		/* 2b) live 3D objective gauge ring on the perimeter wall (batched opaque lines):
		in Defend Zone rises 0..100% with capture progress (or crimson enemy takeover);
		in Fortress displays remaining stronghold integrity 100..0% */
		if (firefight.phase == _firefight_phase_wave)
		{
			real gauge = -1.0f;
			real_argb_color gcol;

			gcol.alpha = 1.0f;
			if (firefight.mode == _firefight_mode_zone)
			{
				if (firefight.zone_overrun_active && firefight.zone_enemy_progress > 1.0f)
				{
					gauge = PIN(firefight.zone_enemy_progress * 0.01f, 0.02f, 1.0f);
					gcol.red = 1.0f;
					gcol.green = 0.16f * pulse;
					gcol.blue = 0.10f;
				}
				else if (firefight.zone_capture > 1.0f)
				{
					gauge = PIN(firefight.zone_capture * 0.01f, 0.02f, 1.0f);
					if (firefight.zone_capture >= 80.0f)
					{
						gcol.red = 0.75f + 0.25f * pulse;
						gcol.green = 1.0f;
						gcol.blue = 0.55f;
					}
					else
					{
						gcol.red = 0.30f;
						gcol.green = 1.0f;
						gcol.blue = 0.72f;
					}
				}
			}
			else if (firefight.mode == _firefight_mode_fortress)
			{
				gauge = PIN(firefight.fortress_integrity * 0.01f, 0.02f, 1.0f);
				if (firefight.fortress_integrity <= 30.0f)
				{
					gcol.red = 1.0f;
					gcol.green = 0.18f * pulse;
					gcol.blue = 0.10f;
				}
				else if (firefight.fortress_integrity <= 60.0f)
				{
					gcol.red = 1.0f;
					gcol.green = 0.76f;
					gcol.blue = 0.18f;
				}
				else
				{
					gcol.red = 0.42f;
					gcol.green = 0.98f;
					gcol.blue = 1.0f;
				}
			}

			if (gauge > 0.0f)
			{
				real z_gauge = 0.08f + gauge * 0.76f;

				for (index = 0; index < FIREFIGHT_ZONE_RING_SEGMENTS; index++)
				{
					short next = (short)((index + 1) % FIREFIGHT_ZONE_RING_SEGMENTS);
					real_point3d p0 = firefight.zone_ring[index];
					real_point3d p1 = firefight.zone_ring[next];

					p0.z += z_gauge;
					p1.z += z_gauge;
					rasterizer_debug_line_shaded(&p0, &p1, &gcol, &gcol);
				}
			}
		}

		/* 3) eight orbiting Bungie KotH upward double-chevrons gliding smoothly around
		and ascending along the terrain-hugging perimeter */
		for (chev_k = 0; chev_k < 8; chev_k++)
		{
			real raw_t = t_sec * rise_speed * 0.90f + (real)chev_k * 0.375f;
			real chev_t = raw_t - (real)floor(raw_t);
			real env = (real)sin(chev_t * _pi);
			real u_center = orbit_seg + (real)chev_k * ((real)FIREFIGHT_ZONE_RING_SEGMENTS / 8.0f);
			real z_mid = 0.16f + chev_t * 0.54f;
			real_point3d p_left, p_apex, p_right, p_base;
			real_argb_color col_apex, col_tip, col_fill_apex, col_fill_tip;

			if (env <= 0.05f)
				continue;

			firefight_sample_zone_ring(u_center - 0.34f, &p_left);
			firefight_sample_zone_ring(u_center, &p_apex);
			firefight_sample_zone_ring(u_center + 0.34f, &p_right);
			p_base = p_apex;

			p_left.z += z_mid - 0.09f;
			p_apex.z += z_mid + 0.07f;
			p_right.z += z_mid - 0.09f;
			p_base.z += z_mid - 0.04f;

			col_fill_apex.alpha = 0.42f * env * pulse;
			col_fill_apex.red = bright_rgb.red;
			col_fill_apex.green = bright_rgb.green;
			col_fill_apex.blue = bright_rgb.blue;
			col_fill_tip.alpha = 0.0f;
			col_fill_tip.red = base_rgb.red;
			col_fill_tip.green = base_rgb.green;
			col_fill_tip.blue = base_rgb.blue;
			rasterizer_debug_triangle_shaded(&p_left, &p_apex, &p_base,
				&col_fill_tip, &col_fill_apex, &col_fill_tip);
			rasterizer_debug_triangle_shaded(&p_base, &p_apex, &p_right,
				&col_fill_tip, &col_fill_apex, &col_fill_tip);

			col_apex.alpha = 0.92f * env * pulse;
			col_apex.red = bright_rgb.red;
			col_apex.green = bright_rgb.green;
			col_apex.blue = bright_rgb.blue;
			col_tip.alpha = 0.14f * env * pulse;
			col_tip.red = base_rgb.red;
			col_tip.green = base_rgb.green;
			col_tip.blue = base_rgb.blue;
			rasterizer_debug_line_shaded(&p_left, &p_apex, &col_tip, &col_apex);
			rasterizer_debug_line_shaded(&p_apex, &p_right, &col_apex, &col_tip);

			/* delicate stacked upper echo chevron */
			{
				real_point3d e_left, e_apex, e_right;
				real_argb_color echo_apex = col_apex;
				real_argb_color echo_tip = col_tip;

				firefight_sample_zone_ring(u_center - 0.25f, &e_left);
				firefight_sample_zone_ring(u_center, &e_apex);
				firefight_sample_zone_ring(u_center + 0.25f, &e_right);
				e_left.z += z_mid + 0.03f;
				e_apex.z += z_mid + 0.16f;
				e_right.z += z_mid + 0.03f;
				echo_apex.alpha *= 0.62f;
				echo_tip.alpha *= 0.40f;
				rasterizer_debug_line_shaded(&e_left, &e_apex, &echo_tip, &echo_apex);
				rasterizer_debug_line_shaded(&e_apex, &e_right, &echo_apex, &echo_tip);
			}
		}

		/* 4) central holographic spire with smooth vertical fade + ascending halo rings */
		spire_base.z += 0.10f;
		spire_top.z = firefight.zone_spire_top_z > spire_base.z + 0.5f ?
			firefight.zone_spire_top_z : spire_base.z + 6.35f;
		{
			real_argb_color axis_bot, axis_top;
			real_argb_color core_bot, core_top;
			real_argb_color aura_bot, aura_top;
			real_point3d p0, p1, p2, p3;
			real w_core = 0.10f;
			real w_aura = 0.24f;
			real spire_span = MIN(spire_top.z - spire_base.z, 4.6f);

			axis_bot.alpha = 0.90f * pulse;
			axis_bot.red = bright_rgb.red;
			axis_bot.green = bright_rgb.green;
			axis_bot.blue = bright_rgb.blue;
			axis_top.alpha = 0.08f * pulse;
			axis_top.red = base_rgb.red;
			axis_top.green = base_rgb.green;
			axis_top.blue = base_rgb.blue;
			rasterizer_debug_line_shaded(&spire_base, &spire_top, &axis_bot, &axis_top);

			core_bot.alpha = 0.46f * pulse;
			core_bot.red = bright_rgb.red;
			core_bot.green = bright_rgb.green;
			core_bot.blue = bright_rgb.blue;
			core_top = core_bot;
			core_top.alpha = 0.0f;

			aura_bot.alpha = 0.22f * pulse;
			aura_bot.red = base_rgb.red;
			aura_bot.green = base_rgb.green;
			aura_bot.blue = base_rgb.blue;
			aura_top = aura_bot;
			aura_top.alpha = 0.0f;

			p0 = spire_base; p1 = spire_base; p2 = spire_top; p3 = spire_top;
			p0.x -= w_aura; p1.x += w_aura; p2.x += w_aura; p3.x -= w_aura;
			firefight_draw_shaded_quad(&p0, &p1, &p2, &p3, &aura_bot, &aura_bot, &aura_top, &aura_top);
			p0 = spire_base; p1 = spire_base; p2 = spire_top; p3 = spire_top;
			p0.y -= w_aura; p1.y += w_aura; p2.y += w_aura; p3.y -= w_aura;
			firefight_draw_shaded_quad(&p0, &p1, &p2, &p3, &aura_bot, &aura_bot, &aura_top, &aura_top);

			p0 = spire_base; p1 = spire_base; p2 = spire_top; p3 = spire_top;
			p0.x -= w_core; p1.x += w_core; p2.x += w_core; p3.x -= w_core;
			firefight_draw_shaded_quad(&p0, &p1, &p2, &p3, &core_bot, &core_bot, &core_top, &core_top);
			p0 = spire_base; p1 = spire_base; p2 = spire_top; p3 = spire_top;
			p0.y -= w_core; p1.y += w_core; p2.y += w_core; p3.y -= w_core;
			firefight_draw_shaded_quad(&p0, &p1, &p2, &p3, &core_bot, &core_bot, &core_top, &core_top);

			/* two ascending beacon halo rings climbing the central spire */
			if (spire_span > 0.6f)
			{
				for (ring_k = 0; ring_k < 2; ring_k++)
				{
					real raw_t = t_sec * rise_speed * 0.72f + (real)ring_k * 0.5f;
					real rt = raw_t - (real)floor(raw_t);
					real env = (real)sin(rt * _pi);
					real rz = spire_base.z + rt * spire_span;
					real rr = 0.24f + 0.14f * (1.0f - rt);
					real_argb_color rcol;
					short seg;

					if (env <= 0.04f)
						continue;
					rcol.alpha = 0.72f * env * pulse;
					rcol.red = bright_rgb.red;
					rcol.green = bright_rgb.green;
					rcol.blue = bright_rgb.blue;
					for (seg = 0; seg < 12; seg++)
					{
						real a0 = (real)seg * (_pi * 2.0f / 12.0f) + orbit_rad * 0.4f;
						real a1 = (real)((seg + 1) % 12) * (_pi * 2.0f / 12.0f) + orbit_rad * 0.4f;
						real_point3d q0, q1;

						q0.x = spire_base.x + (real)cos(a0) * rr;
						q0.y = spire_base.y + (real)sin(a0) * rr;
						q0.z = rz;
						q1.x = spire_base.x + (real)cos(a1) * rr;
						q1.y = spire_base.y + (real)sin(a1) * rr;
						q1.z = rz;
						rasterizer_debug_line_shaded(&q0, &q1, &rcol, &rcol);
					}
				}
			}
		}
		return;
	}

	/* Fortress prep preview: animated emerald-cyan gradient halo around player 0 before lock-in */
	if (firefight.mode == _firefight_mode_fortress &&
		!firefight.zone_locked &&
		firefight.phase == _firefight_phase_prep)
	{
		real_point3d players[1];
		real orbit_rad = t_sec * 1.8f;

		if (firefight_living_players(players, NULL, 1) <= 0)
			return;

		for (index = 0; index < FIREFIGHT_ZONE_RING_SEGMENTS; index++)
		{
			short next = (short)((index + 1) % FIREFIGHT_ZONE_RING_SEGMENTS);
			real a0 = (real)index * (_pi * 2.0f / (real)FIREFIGHT_ZONE_RING_SEGMENTS);
			real a1 = (real)next * (_pi * 2.0f / (real)FIREFIGHT_ZONE_RING_SEGMENTS);
			real w0 = 0.65f + 0.35f * (real)sin(a0 * 4.0f - orbit_rad);
			real w1 = 0.65f + 0.35f * (real)sin(a1 * 4.0f - orbit_rad);
			real_point3d b0, b1, t0, t1;
			real_argb_color cb0, cb1, ct, rim0, rim1;

			b0.x = players[0].x + (real)cos(a0) * FIREFIGHT_ZONE_RADIUS;
			b0.y = players[0].y + (real)sin(a0) * FIREFIGHT_ZONE_RADIUS;
			b0.z = players[0].z + 0.08f;
			b1.x = players[0].x + (real)cos(a1) * FIREFIGHT_ZONE_RADIUS;
			b1.y = players[0].y + (real)sin(a1) * FIREFIGHT_ZONE_RADIUS;
			b1.z = players[0].z + 0.08f;
			t0 = b0; t0.z += 0.38f;
			t1 = b1; t1.z += 0.38f;

			cb0.alpha = 0.32f * pulse * w0;
			cb0.red = 0.16f; cb0.green = 0.94f; cb0.blue = 0.72f;
			cb1.alpha = 0.32f * pulse * w1;
			cb1.red = 0.16f; cb1.green = 0.94f; cb1.blue = 0.72f;
			ct = cb0; ct.alpha = 0.0f;
			firefight_draw_shaded_quad(&b0, &b1, &t1, &t0, &cb0, &cb1, &ct, &ct);

			rim0.alpha = 1.0f;
			rim0.red = 0.25f * pulse * w0;
			rim0.green = 0.98f * pulse * w0;
			rim0.blue = 0.76f * pulse * w0;
			rim1.alpha = 1.0f;
			rim1.red = 0.25f * pulse * w1;
			rim1.green = 0.98f * pulse * w1;
			rim1.blue = 0.76f * pulse * w1;
			rasterizer_debug_line_shaded(&b0, &b1, &rim0, &rim1);
		}
	}
}

static void firefight_draw_hud_row(
	long font_index,
	short left,
	short top,
	short width,
	short line_height,
	short row,
	short justification,
	char const *ascii,
	real red,
	real green,
	real blue)
{
	real_argb_color color;
	rectangle2d bounds;
	wchar_t wide[140];
	short pad = (short)(line_height / 2);

	firefight_ascii_to_wide(ascii, wide, (short)NUMBEROF(wide));
	bounds.x0 = (short)(left + pad);
	bounds.x1 = (short)(left + width - pad);
	bounds.y0 = (short)(top + row * line_height + line_height / 3);
	bounds.y1 = (short)(bounds.y0 + line_height);
	color.alpha = 1.0f;
	color.red = red;
	color.green = green;
	color.blue = blue;
	draw_string_set_draw_mode(font_index, NONE, justification, 0, &color);
	rasterizer_draw_unicode_string(&bounds, NULL, NULL, 0, wide);
}

static void firefight_format_bar(
	real percent,
	char *out,
	short slots)
{
	short filled = (short)((PIN(percent, 0.0f, 100.0f) * (real)slots + 50.0f) / 100.0f);
	short i;

	for (i = 0; i < slots; i++)
		out[i] = i < filled ? '=' : '-';
	out[slots] = '\0';
}

void firefight_draw_hud(
	short local_player_index)
{
	long font_index = hud_get_font_index();
	rectangle2d window;
	struct font_header *font;
	short line_height;
	short window_width;
	short window_height;
	long now;

	if (!firefight.active || local_player_index != local_player_get_next(NONE) || font_index == NONE ||
		ui_widgets_active() || cinematic_in_progress() || (hud_scripted_globals && !hud_scripted_globals->show_hud))
	{
		return;
	}
	window = render.camera.window_bounds;
	offset_rectangle2d(&window, -render.camera.viewport_bounds.x0, -render.camera.viewport_bounds.y0);
	window_width = (short)(window.x1 - window.x0);
	window_height = (short)(window.y1 - window.y0);
	font = font_definition_get(font_index);
	line_height = font ? (short)(font->ascending_height + font->descending_height + font->leading_height) : 0;
	if (line_height <= 0 || window_width <= 0 || window_height <= 0)
		return;
	now = game_time_get();

	if (firefight.phase == _firefight_phase_game_over)
	{
		boolean has_reason = firefight.end_reason[0] != '\0';
		short board_rows = firefight.map_top_count > 0 ? (short)(firefight.map_top_count + 1) : 0;
		short rows = (short)(5 + (has_reason ? 1 : 0) +
			(firefight.total_zone_bonus > 0 ? 1 : 0) +
			(firefight.last_run_rank > 0 ? 1 : 0) + board_rows);
		short width = (short)(28 * line_height);
		real unscaled_h = (real)(rows * line_height + (line_height * 2) / 3);
		real scale = 0.56f;
		short box_w;
		short box_h;
		short left;
		short top;
		short row = 0;
		short rank_idx;
		long ticks_left = firefight.phase_end_tick - now;
		long secs_left = ticks_left > 0 ? (ticks_left + TICKS_PER_SECOND - 1) / TICKS_PER_SECOND : 0;
		boolean to_lobby = global_network_game_server_get() != NULL;
		unsigned long accent_col = firefight.match_victory ? 0xEE48FF98 : 0xEE38C8FF;
		rectangle2d box;
		rectangle2d accent;
		char line[128];

		if ((real)width * scale > (real)window_width * 0.78f)
			scale = ((real)window_width * 0.78f) / (real)width;
		if (unscaled_h * scale > (real)window_height * 0.82f)
			scale = ((real)window_height * 0.82f) / unscaled_h;
		box_w = (short)((real)width * scale);
		box_h = (short)(unscaled_h * scale);
		left = (short)(window.x0 + (window_width - box_w) / 2);
		top = (short)(window.y0 + (window_height - box_h) / 2);

		box.x0 = left;
		box.y0 = top;
		box.x1 = (short)(left + box_w);
		box.y1 = (short)(top + box_h);
		draw_quad(&box, firefight.match_victory ? 0xDC082218 : 0xDC081422);

		accent = box;
		accent.y1 = (short)(box.y0 + 3);
		draw_quad(&accent, accent_col);
		accent = box;
		accent.y0 = (short)(box.y1 - 3);
		draw_quad(&accent, accent_col);

		rasterizer_text_set_scale(scale, (real)left, (real)top);
		if (firefight.match_victory)
		{
			firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
				"FIREFIGHT VICTORY!", 1.0f, 0.92f, 0.30f);
		}
		else
		{
			firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
				"FIREFIGHT OVER", 1.0f, 0.42f, 0.30f);
		}

		snprintf(line, sizeof(line), "%s  -  %s", firefight_mode_label(),
			firefight.map_key[0] ? firefight.map_key : "campaign");
		firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
			line, 0.50f, 0.88f, 1.0f);

		if (has_reason)
		{
			if (firefight.match_victory && firefight.victory_bonus > 0)
			{
				snprintf(line, sizeof(line), "%s  |  Victory Bonus: +%ld",
					firefight.end_reason, firefight.victory_bonus);
				firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
					line, 0.48f, 1.0f, 0.68f);
			}
			else
			{
				firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
					firefight.end_reason, 1.0f, 0.72f, 0.36f);
			}
		}

		if (firefight.mode == _firefight_mode_zone)
		{
			snprintf(line, sizeof(line), "Zones: %d/%d  |  Kills: %ld  |  Score: %ld%s",
				(int)firefight.zones_secured, (int)FIREFIGHT_ZONE_WIN_COUNT,
				firefight.kills, firefight.score,
				(firefight.new_wave_record || firefight.new_score_record) ? "  [NEW BEST!]" : "");
		}
		else
		{
			snprintf(line, sizeof(line), "Wave %d  |  Kills: %ld  |  Score: %ld%s",
				(int)firefight.wave, firefight.kills, firefight.score,
				(firefight.new_wave_record || firefight.new_score_record) ? "  [NEW BEST!]" : "");
		}
		firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
			line, (firefight.new_wave_record || firefight.new_score_record) ? 1.0f : 0.95f,
			(firefight.new_wave_record || firefight.new_score_record) ? 0.88f : 0.95f,
			(firefight.new_wave_record || firefight.new_score_record) ? 0.30f : 0.95f);

		if (firefight.total_zone_bonus > 0)
		{
			snprintf(line, sizeof(line), "Zone Hold Bonus: +%ld", firefight.total_zone_bonus);
			firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
				line, 0.45f, 1.0f, 0.65f);
		}

		if (firefight.last_run_rank > 0)
		{
			snprintf(line, sizeof(line), "NEW TOP 5 PLACEMENT: RANK #%d",
				(int)firefight.last_run_rank);
			firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
				line, 1.0f, 0.90f, 0.30f);
		}

		if (firefight.map_top_count > 0)
		{
			snprintf(line, sizeof(line), "--- TOP %d LEADERBOARD (%s) ---",
				(int)firefight.map_top_count,
				firefight.map_key[0] ? firefight.map_key : "map");
			firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
				line, 0.48f, 0.86f, 1.0f);

			for (rank_idx = 0; rank_idx < firefight.map_top_count; rank_idx++)
			{
				struct firefight_leaderboard_entry const *e = &firefight.map_top[rank_idx];
				boolean is_this_run = (firefight.last_run_rank == rank_idx + 1);
				char display_name[16];
				short c_idx;

				for (c_idx = 0; c_idx < 14 && e->player_name[c_idx]; c_idx++)
					display_name[c_idx] = e->player_name[c_idx] == '_' ? ' ' : e->player_name[c_idx];
				display_name[c_idx] = '\0';

				snprintf(line, sizeof(line), "%s#%d  %s  |  W%d  |  %ld pts  |  %ldK  [%s %dP]",
					is_this_run ? "> " : "",
					(int)(rank_idx + 1),
					display_name,
					(int)e->wave,
					e->score,
					e->kills,
					e->mode_tag,
					(int)e->players);
				if (is_this_run)
				{
					firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
						line, 1.0f, 0.92f, 0.32f);
				}
				else if (rank_idx == 0)
				{
					firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
						line, 0.78f, 0.96f, 1.0f);
				}
				else
				{
					firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
						line, 0.80f, 0.86f, 0.92f);
				}
			}
		}

		snprintf(line, sizeof(line), "Map Best: Wave %d  |  Score %ld",
			(int)firefight.map_best_wave, firefight.map_best_score);
		firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
			line, 0.62f, 0.82f, 0.96f);

		snprintf(line, sizeof(line), "Returning to %s in %lds...",
			to_lobby ? "Lobby" : "Main Menu", secs_left);
		firefight_draw_hud_row(font_index, left, top, width, line_height, row++, 2,
			line, 0.80f, 0.92f, 1.0f);

		rasterizer_text_set_scale(1.0f, 0.0f, 0.0f);
		return;
	}

	/* active play: compact top-center status strip */
	{
		short width = (short)(30 * line_height);
		real unscaled_h = (real)(line_height + (line_height * 2) / 3);
		real scale = 0.50f;
		short box_w;
		short box_h;
		short left;
		short top;
		rectangle2d box;
		char line[128];

		if ((real)width * scale > (real)window_width * 0.66f)
			scale = ((real)window_width * 0.66f) / (real)width;
		if (unscaled_h * scale > (real)window_height * 0.08f)
			scale = ((real)window_height * 0.08f) / unscaled_h;
		box_w = (short)((real)width * scale);
		box_h = (short)(unscaled_h * scale);
		left = (short)(window.x0 + (window_width - box_w) / 2);
		top = (short)(window.y0 + window_height / 36);

		if (firefight.phase == _firefight_phase_prep)
		{
			long secs = firefight.phase_end_tick > now ?
				(firefight.phase_end_tick - now + TICKS_PER_SECOND - 1) / TICKS_PER_SECOND : 0;

			if (firefight.mode == _firefight_mode_zone)
			{
				snprintf(line, sizeof(line), "PREP: %lds  |  GOAL: %d ZONES  |  LIVES: %d",
					secs, (int)FIREFIGHT_ZONE_WIN_COUNT, (int)firefight.lives);
			}
			else if (firefight.mode == _firefight_mode_fortress)
			{
				snprintf(line, sizeof(line), "PICK BASE: %lds  |  GOAL: %d WAVES  |  LIVES: %d",
					secs, (int)FIREFIGHT_FORTRESS_WIN_WAVES, (int)firefight.lives);
			}
			else if (firefight.map_best_wave > 0)
			{
				snprintf(line, sizeof(line), "PREP: %lds  |  LIVES: %d  |  BEST: W%d (%ld)",
					secs, (int)firefight.lives, (int)firefight.map_best_wave, firefight.map_best_score);
			}
			else
			{
				snprintf(line, sizeof(line), "PREP: %lds  |  LIVES: %d  |  %s",
					secs, (int)firefight.lives, firefight_mode_label());
			}
		}
		else if (firefight.phase == _firefight_phase_intermission)
		{
			long secs = firefight.phase_end_tick > now ?
				(firefight.phase_end_tick - now + TICKS_PER_SECOND - 1) / TICKS_PER_SECOND : 0;

			if (firefight.mode == _firefight_mode_zone)
			{
				snprintf(line, sizeof(line), "ZONES: %d/%d (LOST %d/%d)  |  NEXT: %lds  |  LIVES: %d",
					(int)firefight.zones_secured, (int)FIREFIGHT_ZONE_WIN_COUNT,
					(int)firefight.zones_lost, (int)FIREFIGHT_ZONE_MAX_LOSSES,
					secs, (int)firefight.lives);
			}
			else if (firefight.mode == _firefight_mode_fortress)
			{
				snprintf(line, sizeof(line), "WAVE %d/%d CLEAR  |  BASE: %d%%  |  NEXT: %lds  |  LIVES: %d",
					(int)firefight.wave, (int)FIREFIGHT_FORTRESS_WIN_WAVES,
					(int)(firefight.fortress_integrity + 0.5f), secs, (int)firefight.lives);
			}
			else
			{
				snprintf(line, sizeof(line), "WAVE %d CLEAR  |  NEXT: %lds  |  LIVES: %d  |  SCORE: %ld",
					(int)firefight.wave, secs, (int)firefight.lives, firefight.score);
			}
		}
		else if (firefight.mode == _firefight_mode_zone)
		{
			snprintf(line, sizeof(line), "ZONES: %d/%d  |  LOST: %d/%d  |  LIVES: %d  |  SCORE: %ld",
				(int)firefight.zones_secured, (int)FIREFIGHT_ZONE_WIN_COUNT,
				(int)firefight.zones_lost, (int)FIREFIGHT_ZONE_MAX_LOSSES,
				(int)firefight.lives, firefight.score);
		}
		else if (firefight.mode == _firefight_mode_fortress)
		{
			short left_count = (short)(firefight.remaining_to_spawn +
				firefight_pending_unmaterialized() + firefight.enemy_count);
			char const *tag = firefight.wave_kind == _firefight_wave_boss ? " [BOSS]" :
				firefight.wave_kind == _firefight_wave_swarm ? " [SWARM]" :
				firefight.wave_kind == _firefight_wave_strike ? " [STRIKE]" : "";

			snprintf(line, sizeof(line), "WAVE %d/%d%s  |  BASE: %d%%  |  LEFT: %d  |  LIVES: %d",
				(int)firefight.wave, (int)FIREFIGHT_FORTRESS_WIN_WAVES, tag,
				(int)(firefight.fortress_integrity + 0.5f), (int)left_count, (int)firefight.lives);
		}
		else
		{
			short left_count = (short)(firefight.remaining_to_spawn +
				firefight_pending_unmaterialized() + firefight.enemy_count);
			char const *tag = firefight.wave_kind == _firefight_wave_boss ? " [BOSS]" :
				firefight.wave_kind == _firefight_wave_swarm ? " [SWARM]" :
				firefight.wave_kind == _firefight_wave_strike ? " [STRIKE]" : "";

			snprintf(line, sizeof(line), "WAVE %d%s  |  LEFT: %d  |  LIVES: %d  |  SCORE: %ld",
				(int)firefight.wave, tag, (int)left_count, (int)firefight.lives, firefight.score);
		}

		box.x0 = left;
		box.y0 = top;
		box.x1 = (short)(left + box_w);
		box.y1 = (short)(top + box_h);
		draw_quad(&box, 0x90081422);
		rasterizer_text_set_scale(scale, (real)left, (real)top);
		firefight_draw_hud_row(font_index, left, top, width, line_height, 0, 2,
			line, 0.72f, 0.94f, 1.0f);
		rasterizer_text_set_scale(1.0f, 0.0f, 0.0f);

		{
			short alert_top = (short)(box.y1 + 3);

			if (firefight.phase == _firefight_phase_wave && firefight.mode == _firefight_mode_zone)
			{
				char bar[16];
				rectangle2d alert_box;

				alert_box.x0 = left;
				alert_box.y0 = alert_top;
				alert_box.x1 = (short)(left + box_w);
				alert_box.y1 = (short)(alert_top + box_h);

				if (firefight.zone_overrun_active)
				{
					firefight_format_bar(firefight.zone_enemy_progress, bar, 12);
					draw_quad(&alert_box, 0xCC6E0C08);
					snprintf(line, sizeof(line), "ENEMIES TAKING ZONE! [%s] %d%%",
						bar, (int)(firefight.zone_enemy_progress + 0.5f));
					rasterizer_text_set_scale(scale, (real)left, (real)alert_top);
					firefight_draw_hud_row(font_index, left, alert_top, width, line_height, 0, 2,
						line, 1.0f, 0.42f, 0.28f);
				}
				else if (firefight.zone_contested)
				{
					firefight_format_bar(firefight.zone_capture, bar, 12);
					draw_quad(&alert_box, 0xBC581808);
					snprintf(line, sizeof(line), "CONTESTED (%d %s)  [%s] %d%%",
						(int)firefight.zone_breach_count,
						firefight.zone_breach_count == 1 ? "HOSTILE" : "HOSTILES",
						bar, (int)(firefight.zone_capture + 0.5f));
					rasterizer_text_set_scale(scale, (real)left, (real)alert_top);
					firefight_draw_hud_row(font_index, left, alert_top, width, line_height, 0, 2,
						line, 1.0f, 0.72f, 0.28f);
				}
				else if (firefight.zone_abandoned)
				{
					firefight_format_bar(firefight.zone_capture, bar, 12);
					draw_quad(&alert_box, 0xBC583804);
					snprintf(line, sizeof(line), "ENTER ZONE TO CAPTURE!  [%s] %d%%",
						bar, (int)(firefight.zone_capture + 0.5f));
					rasterizer_text_set_scale(scale, (real)left, (real)alert_top);
					firefight_draw_hud_row(font_index, left, alert_top, width, line_height, 0, 2,
						line, 1.0f, 0.90f, 0.28f);
				}
				else
				{
					firefight_format_bar(firefight.zone_capture, bar, 12);
					draw_quad(&alert_box, 0x9C0A2E26);
					snprintf(line, sizeof(line), "SECURING ZONE  [%s] %d%%",
						bar, (int)(firefight.zone_capture + 0.5f));
					rasterizer_text_set_scale(scale, (real)left, (real)alert_top);
					firefight_draw_hud_row(font_index, left, alert_top, width, line_height, 0, 2,
						line, 0.48f, 1.0f, 0.78f);
				}
				rasterizer_text_set_scale(1.0f, 0.0f, 0.0f);
			}
			else
			{
				if (firefight.zone_abandoned)
				{
					long ticks_left = FIREFIGHT_ZONE_ABANDON_LIMIT_TICKS - firefight.zone_abandon_ticks;
					long secs = ticks_left > 0 ?
						(ticks_left + TICKS_PER_SECOND - 1) / TICKS_PER_SECOND : 1;
					rectangle2d alert_box;

					alert_box.x0 = left;
					alert_box.y0 = alert_top;
					alert_box.x1 = (short)(left + box_w);
					alert_box.y1 = (short)(alert_top + box_h);
					draw_quad(&alert_box, 0xCC5C3404);
					snprintf(line, sizeof(line), "RETURN TO FORTRESS!  %lds  (%s)",
						secs,
						firefight.lives <= 1 ? "LAST LIFE!" : "-1 LIFE");
					rasterizer_text_set_scale(scale, (real)left, (real)alert_top);
					firefight_draw_hud_row(font_index, left, alert_top, width, line_height, 0, 2,
						line, 1.0f, 0.90f, 0.28f);
					rasterizer_text_set_scale(1.0f, 0.0f, 0.0f);
					alert_top = (short)(alert_box.y1 + 3);
				}

				if (firefight.zone_breached)
				{
					rectangle2d alert_box;

					alert_box.x0 = left;
					alert_box.y0 = alert_top;
					alert_box.x1 = (short)(left + box_w);
					alert_box.y1 = (short)(alert_top + box_h);
					draw_quad(&alert_box, 0xB8581408);
					snprintf(line, sizeof(line), "FORTRESS BREACHED! BASE %d%% (%d %s)",
						(int)(firefight.fortress_integrity + 0.5f),
						(int)firefight.zone_breach_count,
						firefight.zone_breach_count == 1 ? "HOSTILE" : "HOSTILES");
					rasterizer_text_set_scale(scale, (real)left, (real)alert_top);
					firefight_draw_hud_row(font_index, left, alert_top, width, line_height, 0, 2,
						line, 1.0f, 0.76f, 0.32f);
					rasterizer_text_set_scale(1.0f, 0.0f, 0.0f);
				}
			}
		}
	}
}

void firefight_initialize_for_new_map(
	void)
{
	struct scenario *scenario = global_scenario_get();
	short total_variants = 0;
	short tier;
	long prep_ticks;

	csmemset(&firefight, 0, sizeof(firefight));
	firefight.encounter_index = NONE;
	firefight.ally_encounter_index = NONE;
	firefight.arena_start_surface = NONE;
	firefight.zone_surface_index = NONE;
	firefight.zone_flag_index = NONE;
	firefight.zone_beacon_object = NONE;
	firefight.health_pack_tag = NONE;
	firefight.overshield_tag = NONE;
	firefight.camo_tag = NONE;
	firefight.spawn_effect_tag = NONE;
	firefight.rng = 0x5F1E2A91UL ^ (system_milliseconds() * 2654435761UL);

	if (!firefight_should_start() || !scenario)
		return;

	/* discover the map's native respawn/teleport flash effect (replicates to co-op clients) */
	{
		struct game_globals *globals = scenario_get_game_globals();

		if (globals && globals->player_information.count > 0)
		{
			struct game_globals_player_information *pi = TAG_BLOCK_GET_ELEMENT(
				&globals->player_information, 0, struct game_globals_player_information);

			if (pi && pi->coop_respawn_effect.index != NONE)
				firefight.spawn_effect_tag = pi->coop_respawn_effect.index;
		}
	}

	/* establish player <-> human alliance that mission scripts normally set
	(hs_update is held back in Firefight), so human encounters are recognized
	as allies and Marines never treat players as enemies */
	game_allegiance_create(_game_team_player, FALSE, _game_team_human, FALSE, 0, 0, FALSE);

	firefight_discover_variants(scenario);
	firefight_discover_encounters_and_spawns(scenario);
	firefight_discover_supplies(scenario);

	for (tier = 0; tier < FIREFIGHT_TIERS; tier++)
		total_variants = (short)(total_variants + firefight.tiers[tier].count);

	if (total_variants <= 0 || firefight.encounter_index == NONE)
	{
		platform_log("Firefight: map has no enemy variants (%d) or enemy encounter; staying in normal campaign",
			(int)total_variants);
		return;
	}

	/* clear any scripted cinematics or pre-placed actors */
	cinematic_stop();
	ai_erase(NONE, NONE, NONE, FALSE);
	if (players_globals)
		players_globals->input_disabled = FALSE;

	firefight.active = TRUE;
	firefight.mode = firefight_configured_mode();
	firefight.phase = _firefight_phase_prep;
	firefight.wave = 1;
	firefight.fortress_integrity = 100.0f;
	firefight.last_integrity_warn = 100;
	firefight.peak_players = firefight_total_players();
	firefight.lives = (short)PIN(5 + (firefight.peak_players - 1) * 2, 5, FIREFIGHT_MAX_LIVES);
	prep_ticks = firefight.mode == _firefight_mode_zone ? FIREFIGHT_ZONE_PREP_TICKS :
		firefight.mode == _firefight_mode_fortress ? FIREFIGHT_FORTRESS_PREP_TICKS :
		FIREFIGHT_PREP_TICKS;
	firefight.phase_end_tick = game_time_get() + prep_ticks;
	firefight.last_countdown_second = 99;
	firefight.last_abandon_second = 99;
	firefight.rng ^= (unsigned long)game_difficulty_level_get() * 2654435761UL ^
		(unsigned long)firefight.spawn_point_count * 40503UL ^ (unsigned long)total_variants * 1337UL;
	firefight_pick_start_arena();
	firefight_load_map_records();

	{
		struct equipment_definition *hp_def = firefight.health_pack_tag != NONE ?
			equipment_definition_get(firefight.health_pack_tag) : NULL;

		platform_log("Firefight: active mode=%s map=%s best=W%d/%ld (%d variants: T0=%d(swarm=%d) T1=%d T2=%d T3=%d; %d %s variants, ally_enc=%ld; %d spawn spots; hp=0x%lx(pt=%.2f) os=0x%lx camo=0x%lx gren=%d weap=%d)",
			firefight_mode_label(),
			firefight.map_key,
			(int)firefight.map_best_wave,
			firefight.map_best_score,
			(int)total_variants,
			(int)firefight.tiers[0].count, (int)firefight.tier0_swarm_only, (int)firefight.tiers[1].count,
			(int)firefight.tiers[2].count, (int)firefight.tiers[3].count,
			(int)firefight.ally_variant_count,
			firefight.ally_kind == _firefight_ally_sentinels ? "sentinel" :
			firefight.ally_kind == _firefight_ally_elites ? "elite" : "marine",
			(long)firefight.ally_encounter_index,
			(int)firefight.spawn_point_count,
			(unsigned long)firefight.health_pack_tag,
			hp_def ? hp_def->equipment.powerup_time : -1.0f,
			(unsigned long)firefight.overshield_tag,
			(unsigned long)firefight.camo_tag,
			(int)firefight.grenade_tag_count,
			(int)firefight.weapon_tag_count);
	}
	{
		char message[160];

		if (firefight.mode == _firefight_mode_fortress)
		{
			snprintf(message, sizeof(message),
				"FIREFIGHT FORTRESS: Pick your base! Hold %d waves to win (Locking in 15s | Lives: %d)",
				(int)FIREFIGHT_FORTRESS_WIN_WAVES, (int)firefight.lives);
		}
		else if (firefight.mode == _firefight_mode_zone)
		{
			snprintf(message, sizeof(message),
				"DEFEND ZONE: Secure %d zones to win! Move to the blue ring (Starts in 18s | Lives: %d)",
				(int)FIREFIGHT_ZONE_WIN_COUNT, (int)firefight.lives);
		}
		else
		{
			snprintf(message, sizeof(message),
				"FIREFIGHT SURVIVAL (ENDLESS): Stay alive! Wave 1 in 12s (Lives: %d)",
				(int)firefight.lives);
		}
		firefight_announce(message);
	}
}

void firefight_dispose_from_old_map(
	void)
{
	if (firefight.active)
	{
		firefight_clear_navpoints();
		firefight_clear_zone_marker();
	}
	csmemset(&firefight, 0, sizeof(firefight));
	firefight.encounter_index = NONE;
	firefight.ally_encounter_index = NONE;
	firefight.arena_start_surface = NONE;
	firefight.zone_surface_index = NONE;
	firefight.zone_flag_index = NONE;
	firefight.zone_beacon_object = NONE;
	firefight.spawn_effect_tag = NONE;
}

void firefight_update(
	void)
{
	long now = game_time_get();

	if (!firefight.active)
		return;

	/* keep player control active and cinematics off */
	if (players_globals && players_globals->input_disabled)
		players_globals->input_disabled = FALSE;
	if (cinematic_in_progress())
		cinematic_stop();

	if (!firefight.starting_gear_checked)
	{
		real_point3d first_player[1];

		if (firefight_living_players(first_player, NULL, 1) > 0)
		{
			firefight_ensure_players_armed();
			if (firefight.mode == _firefight_mode_zone && !firefight.zone_locked)
				firefight_pick_defend_zone(FALSE);
			if (firefight.has_arena_start)
			{
				firefight_teleport_players_to(
					&firefight.arena_start,
					firefight.zone_locked ? &firefight.zone_center : NULL);
			}
			else if (firefight.zone_locked)
			{
				firefight_orient_players_toward(&firefight.zone_center);
			}
			firefight_reinforce_allies(TRUE);
			firefight_update_ally_rally_points(TRUE);
			firefight.next_rally_tick = now + FIREFIGHT_RALLY_INTERVAL_TICKS;
			firefight.starting_gear_checked = TRUE;
		}
	}

	if (firefight.phase == _firefight_phase_game_over)
	{
		if (now >= firefight.phase_end_tick && !firefight.game_over_exited)
		{
			firefight.game_over_exited = TRUE;
			if (global_network_game_server_get() != NULL)
			{
				platform_log("Firefight: returning network game to lobby");
				network_game_server_port_cooperative_won(NULL);
			}
			else
			{
				platform_log("Firefight: returning solo game to main menu");
				main_menu_load();
			}
		}
		return;
	}

	firefight_track_player_deaths();
	{
		short cur_players = firefight_total_players();

		if (cur_players > firefight.peak_players)
			firefight.peak_players = cur_players;
	}
	firefight_check_supply_health_packs();
	firefight_prune_allies();
	firefight_prune_enemies();
	firefight_update_spawn_beams(now);
	firefight_update_fx_beams();
	firefight_update_zone_breach(now);
	if (firefight_update_zone_presence(now))
		return;
	firefight_update_navpoints();

	if (now >= firefight.next_rally_tick)
	{
		boolean patrol_shift = firefight.ally_kind == _firefight_ally_sentinels &&
			now >= firefight.next_patrol_shift_tick;

		if (patrol_shift)
		{
			firefight.sentinel_patrol_step = (short)((firefight.sentinel_patrol_step + 1) & 7);
			firefight.next_patrol_shift_tick = now + (4 * TICKS_PER_SECOND + 15);
		}
		firefight_update_ally_rally_points(patrol_shift);
		firefight_maintain_zone_beacon();
		firefight.next_rally_tick = now + FIREFIGHT_RALLY_INTERVAL_TICKS;
	}

	if (firefight.phase == _firefight_phase_prep || firefight.phase == _firefight_phase_intermission)
	{
		long ticks_left = firefight.phase_end_tick - now;

		/* if the player raised game.firefight_allies during prep/intermission, bring Marines in right away */
		if (firefight.starting_gear_checked &&
			(short)PIN(config_integer("game.firefight_allies"), 0, FIREFIGHT_MAX_ALLIES) != firefight.last_desired_allies)
		{
			firefight_reinforce_allies(TRUE);
		}

		if (ticks_left <= 0)
		{
			if (firefight.phase == _firefight_phase_intermission)
				firefight.wave++;
			if (firefight.mode == _firefight_mode_fortress && !firefight.zone_locked)
				firefight_lock_fortress_at_players();
			else if (firefight.mode == _firefight_mode_zone && !firefight.zone_locked)
				firefight_pick_defend_zone(FALSE);
			firefight_start_wave();
		}
		else
		{
			long seconds_left = (ticks_left + TICKS_PER_SECOND - 1) / TICKS_PER_SECOND;

			if (seconds_left <= 5 && seconds_left != firefight.last_countdown_second)
			{
				char message[96];
				short next_wave = (short)(firefight.phase == _firefight_phase_intermission ?
					firefight.wave + 1 : firefight.wave);

				firefight.last_countdown_second = seconds_left;
				firefight_play_cue(_firefight_cue_tick);
				if (firefight.phase == _firefight_phase_prep &&
					firefight.mode == _firefight_mode_fortress && !firefight.zone_locked)
					snprintf(message, sizeof(message), "Locking fortress in %ld...", seconds_left);
				else if (firefight.mode == _firefight_mode_zone)
					snprintf(message, sizeof(message), "Zone %d in %ld...", (int)next_wave, seconds_left);
				else
					snprintf(message, sizeof(message), "Wave %d in %ld...", (int)next_wave, seconds_left);
				firefight_announce(message);
			}
		}
		return;
	}

	if (firefight.phase == _firefight_phase_wave)
	{
		short pending = firefight_pending_unmaterialized();
		short remaining_total;

		/* staggered spawning up to the VR-friendly active cap */
		if (firefight.remaining_to_spawn > 0 &&
			firefight.enemy_count + pending < firefight.max_active &&
			now >= firefight.next_spawn_tick)
		{
			if (firefight_spawn_one_enemy())
				firefight.remaining_to_spawn--;
			firefight.next_spawn_tick = now + (firefight.spawn_interval_ticks > 0 ?
				firefight.spawn_interval_ticks : FIREFIGHT_SPAWN_INTERVAL_TICKS);
		}

		/* keep enemies aggressively hunting the players */
		if (now >= firefight.next_aggro_tick)
		{
			firefight_push_aggro();
			firefight.next_aggro_tick = now + FIREFIGHT_AGGRO_INTERVAL_TICKS;
		}

		/* relocate enemies stuck far away or stalled behind hills */
		if (now >= firefight.next_stuck_tick)
		{
			firefight_check_stuck_enemies();
			firefight.next_stuck_tick = now + FIREFIGHT_STUCK_CHECK_TICKS;
		}

		if (firefight.mode == _firefight_mode_zone)
		{
			/* in Defend Zone, reinforcements keep pressuring the hill in bursts until the
			team secures 100% or enemies overrun it */
			if (firefight.remaining_to_spawn == 0 && pending == 0 && firefight.enemy_count <= 2)
			{
				short players = MIN(firefight_total_players(), (short)FIREFIGHT_MAX_COOP_PLAYERS);
				short ally_bonus = (short)(firefight.ally_count / 2);
				short refill = (short)PIN(5 + firefight.wave * 2 + (players - 1) * 2 + ally_bonus, 6, 16);

				firefight.remaining_to_spawn = refill;
				firefight.next_spawn_tick = now + FIREFIGHT_ZONE_SQUAD_PAUSE_TICKS;
			}
			return;
		}

		remaining_total = (short)(firefight.remaining_to_spawn +
			firefight_pending_unmaterialized() + firefight.enemy_count);
		if (remaining_total == 0)
		{
			char message[160];
			long intermission_ticks = FIREFIGHT_INTERMISSION_TICKS;
			boolean clean_hold = firefight.zone_locked &&
				firefight.wave_breach_ticks < FIREFIGHT_CLEAN_ZONE_MAX_BREACH_TICKS;
			long zone_bonus = clean_hold ? (long)firefight.wave * 250L : 0L;

			firefight_clear_navpoints();
			firefight.zone_breached = FALSE;
			firefight.zone_breach_count = 0;
			firefight.zone_abandoned = FALSE;
			firefight.zone_abandon_ticks = 0;
			firefight.last_abandon_second = 99;
			firefight.score += (long)firefight.wave * 500L + zone_bonus;
			firefight.total_zone_bonus += zone_bonus;
			if (firefight.lives < FIREFIGHT_MAX_LIVES)
				firefight.lives++;

			/* Fortress victory after holding all 10 waves */
			if (firefight.mode == _firefight_mode_fortress &&
				firefight.wave >= FIREFIGHT_FORTRESS_WIN_WAVES)
			{
				firefight.victory_bonus = 2500L + (long)firefight.lives * 500L +
					(long)(firefight.fortress_integrity * 20.0f);
				firefight.score += firefight.victory_bonus;
				firefight_enter_match_end(TRUE, "FORTRESS HELD - 10 WAVES");
				return;
			}

			if (firefight.mode == _firefight_mode_fortress)
			{
				firefight.fortress_integrity = MIN(100.0f, firefight.fortress_integrity + 15.0f);
				if (firefight.fortress_integrity > 50.0f)
					firefight.last_integrity_warn = 100;
				else if (firefight.fortress_integrity > 25.0f)
					firefight.last_integrity_warn = 50;
			}

			firefight_update_and_save_records(TRUE);
			firefight_drop_wave_supplies(clean_hold);
			/* bring back any dead co-op teammates and reinforce fallen allies between waves */
			players_respawn_at_checkpoint();
			firefight_ensure_players_armed();
			firefight_reinforce_allies(TRUE);

			firefight_play_cue(_firefight_cue_wave_clear);
			if (firefight.mode == _firefight_mode_fortress)
			{
				snprintf(message, sizeof(message),
					"FORTRESS WAVE %d/%d CLEAR! Base repaired to %d%%%s - Next in 10s",
					(int)firefight.wave, (int)FIREFIGHT_FORTRESS_WIN_WAVES,
					(int)(firefight.fortress_integrity + 0.5f),
					zone_bonus > 0 ? " (CLEAN HOLD!)" : "");
			}
			else if (zone_bonus > 0)
			{
				snprintf(message, sizeof(message),
					"WAVE %d CLEAR! ZONE HELD +%ld! Ammo & Supply Drop ready - Next in 10s",
					(int)firefight.wave, zone_bonus);
			}
			else
			{
				snprintf(message, sizeof(message),
					"WAVE %d CLEAR! Ammo resupplied + Supply Drop (+1 Life: %d) - Next in 10s",
					(int)firefight.wave, (int)firefight.lives);
			}
			firefight_announce(message);

			firefight.phase = _firefight_phase_intermission;
			firefight.phase_end_tick = now + intermission_ticks;
			firefight.last_countdown_second = 99;
		}
		else if ((remaining_total == 3 || remaining_total == 1) &&
			remaining_total < firefight.last_remaining_announced)
		{
			char message[64];

			firefight.last_remaining_announced = remaining_total;
			snprintf(message, sizeof(message), "%d %s remaining",
				(int)remaining_total, remaining_total == 1 ? "enemy" : "enemies");
			firefight_announce(message);
		}
	}
}

/* pushes enemies camping the respawn spot back into the active wave's spawn queue
so a team wipe never traps players in an instant spawn-death loop while keeping all
wave kills intact */
static void firefight_push_back_spawn_campers(
	real_point3d const *respawn_anchor)
{
	real const clear_r_sq = 12.5f * 12.5f;
	long now = game_time_get();
	short index = 0;
	short pushed = 0;

	/* cancel any in-flight Covenant beams and put unmaterialized enemies back in queue */
	for (index = 0; index < firefight.beam_count; index++)
	{
		if (!firefight.beams[index].materialized)
			firefight.remaining_to_spawn++;
	}
	firefight.beam_count = 0;

	if (respawn_anchor)
	{
		index = 0;
		while (index < firefight.enemy_count)
		{
			struct firefight_enemy *enemy = &firefight.enemies[index];
			struct object_datum *unit = object_try_and_get_and_verify_type(
				enemy->unit_index, _object_mask_unit);

			if (unit && !TEST_FLAG(unit->object.damage_flags, _object_dead_bit) &&
				firefight_distance_sq(&unit->object.position, respawn_anchor) <= clear_r_sq)
			{
				if (enemy->nav_marked)
					hud_deactivate_team_nav_point_with_object(_game_team_player, enemy->unit_index);
				object_delete(enemy->unit_index);
				firefight.enemies[index] = firefight.enemies[--firefight.enemy_count];
				firefight.remaining_to_spawn++;
				pushed++;
				continue;
			}
			index++;
		}
		/* also clear untracked Carrier-burst Infection Forms swarming the respawn spot */
		if (firefight.encounter_index != NONE)
		{
			struct data_iterator actor_iter;
			struct actor_datum *actor;

			data_iterator_new(&actor_iter, actor_data);
			while ((actor = (struct actor_datum *)data_iterator_next(&actor_iter)) != NULL)
			{
				long unit_index;

				if (!actor->meta.swarm || actor->meta.encounter_index != firefight.encounter_index)
					continue;
				unit_index = actor->meta.swarm_unit_index;
				while (unit_index != NONE)
				{
					struct object_datum *unit = object_try_and_get_and_verify_type(
						unit_index, _object_mask_unit);
					long next_unit;

					if (!unit)
						break;
					next_unit = ((struct unit_datum *)unit)->unit.swarm_next_unit_index;
					if (!TEST_FLAG(unit->object.damage_flags, _object_dead_bit) &&
						firefight_distance_sq(&unit->object.position, respawn_anchor) <= clear_r_sq)
					{
						object_delete(unit_index);
					}
					unit_index = next_unit;
				}
			}
		}
	}

	/* 3.5-second Second Wind breather before enemies re-beam in from the outer perimeter */
	firefight.next_spawn_tick = now + (3 * TICKS_PER_SECOND + 15);
	firefight.next_aggro_tick = now + (3 * TICKS_PER_SECOND);
	firefight.next_stuck_tick = now + (6 * TICKS_PER_SECOND);
	firefight.zone_breached = FALSE;
	firefight.zone_breach_count = 0;
	firefight.zone_enemy_progress = 0.0f;
	firefight.zone_overrun_active = FALSE;
	if (pushed > 0)
	{
		platform_log("Firefight: Second Wind pushed %d nearby enemies back into wave queue (3.5s breather)",
			(int)pushed);
	}
}

/* grants full health, native Halo Overshield, and emergency ammo/grenade floor on team respawn */
static void firefight_grant_respawn_protection(
	void)
{
	struct data_iterator iterator;
	struct player_datum *player;

	data_iterator_new(&iterator, player_data);
	while ((player = (struct player_datum *)data_iterator_next(&iterator)) != NULL)
	{
		struct unit_datum *unit;
		short w;

		if (player->unit_index == NONE || player->quit_out_of_game)
			continue;
		unit = (struct unit_datum *)object_try_and_get_and_verify_type(player->unit_index, _object_mask_unit);
		if (!unit || TEST_FLAG(unit->object.damage_flags, _object_dead_bit))
			continue;
		unit->object.body_vitality = 1.0f;
		object_double_charge_shield(player->unit_index);
		firefight_add_fx_beam(&unit->object.position, _firefight_fx_ally, 1600UL, 12.0f);

		/* ensure carried weapons are never dry on respawn */
		for (w = 0; w < MAXIMUM_WEAPONS_PER_UNIT; w++)
		{
			long w_index = unit->unit.weapon_object_indices[w];
			struct weapon_datum *weapon;
			struct weapon_definition *wdef;

			if (w_index == NONE)
				continue;
			weapon = (struct weapon_datum *)object_try_and_get_and_verify_type(w_index, _object_mask_weapon);
			if (!weapon)
				continue;
			wdef = weapon_definition_get(weapon->definition_index);
			if (!wdef)
				continue;
			if (wdef->weapon.magazines.count > 0)
			{
				struct weapon_magazine_definition *mdef = TAG_BLOCK_GET_ELEMENT(
					&wdef->weapon.magazines, 0, struct weapon_magazine_definition);

				if (mdef && mdef->rounds_total_maximum > 0)
				{
					short max_total = mdef->rounds_total_maximum;
					short max_loaded = MAX(mdef->rounds_loaded_maximum, (short)1);
					short min_floor = (short)MIN(max_total, MAX(max_loaded * 2, (max_total * 35) / 100));

					if (weapon->weapon.magazines[0].rounds_total < min_floor)
						weapon->weapon.magazines[0].rounds_total = min_floor;
					if (weapon->weapon.magazines[0].rounds_loaded <= 0 &&
						weapon->weapon.magazines[0].rounds_total > 0)
					{
						short load = MIN(max_loaded, weapon->weapon.magazines[0].rounds_total);

						weapon->weapon.magazines[0].rounds_loaded = load;
						weapon->weapon.magazines[0].rounds_total =
							(short)(weapon->weapon.magazines[0].rounds_total - load);
					}
					continue;
				}
			}
			if (weapon->weapon.age > 0.55f)
				weapon->weapon.age = 0.55f;
		}
		if (unit->unit.grenade_counts[0] < 1)
			unit->unit.grenade_counts[0] = 1;
	}
}

boolean firefight_handle_team_wipe(
	void)
{
	char message[160];

	if (!firefight.active)
		return FALSE;
	if (firefight.phase == _firefight_phase_game_over)
	{
		players_respawn_at_checkpoint();
		return TRUE;
	}

	if (firefight.lives > 0)
	{
		real_point3d anchor;
		boolean has_anchor = FALSE;
		short desired_allies;
		short backup_spawned = 0;

		if (firefight.zone_locked)
		{
			anchor = firefight.zone_center;
			has_anchor = TRUE;
		}
		else if (firefight.has_arena_start)
		{
			anchor = firefight.arena_start;
			has_anchor = TRUE;
		}
		if (has_anchor)
			firefight_push_back_spawn_campers(&anchor);

		players_respawn_at_checkpoint();
		firefight_ensure_players_armed();
		if (has_anchor)
		{
			firefight_teleport_players_to(&anchor, NULL);
		}
		else
		{
			real_point3d players[1];

			if (firefight_living_players(players, NULL, 1) > 0)
				firefight_push_back_spawn_campers(&players[0]);
		}
		firefight_grant_respawn_protection();

		/* deploy half the configured allied squad as an emergency respawn escort */
		desired_allies = (short)PIN(config_integer("game.firefight_allies"), 0, FIREFIGHT_MAX_ALLIES);
		if (desired_allies > 0)
		{
			short emergency_cap = (short)MAX(1, desired_allies / 2);

			backup_spawned = firefight_reinforce_allies_up_to(emergency_cap, FALSE);
			firefight_update_ally_rally_points(TRUE);
		}

		firefight_play_cue(_firefight_cue_reinforce);
		if (backup_spawned > 0)
		{
			snprintf(message, sizeof(message),
				"TEAM RESPAWN! Overshield + %d backup %s (Lives: %d)",
				(int)backup_spawned,
				backup_spawned == 1 ? "ally" : "allies",
				(int)firefight.lives);
		}
		else
		{
			snprintf(message, sizeof(message),
				"TEAM RESPAWN! Overshield active - regroup! (Lives: %d)",
				(int)firefight.lives);
		}
		firefight_announce(message);
		return TRUE;
	}

	/* out of lives: enter Defeat summary phase, save highscores, then return
	cleanly to Multiplayer Lobby (co-op host) or Main Menu (solo) */
	firefight_enter_match_end(FALSE, "OUT OF LIVES");
	return TRUE;
}
