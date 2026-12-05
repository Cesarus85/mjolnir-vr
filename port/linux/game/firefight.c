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
#include "ai/props.h"
#include "cutscene/cinematics.h"
#include "game/game.h"
#include "game/game_allegiance.h"
#include "game/players.h"
#include "interface/hud.h"
#include "interface/hud_definitions.h"
#include "interface/hud_messaging.h"
#include "items/equipment_definitions.h"
#include "items/items.h"
#include "items/weapons.h"
#include "networking/network_game_globals.h"
#include "networking/network_game_manager.h"
#include "objects/objects.h"
#include "physics/collisions.h"
#include "scenario/scenario.h"
#include "scenario/scenario_definitions.h"
#include "structures/structure_bsp_definitions.h"
#include "tag_files/tag_files.h"
#include "units/units.h"

#include "coop_enemies.h"
#include "firefight.h"
#include "network_chat.h"
#include "network_coop.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* port_config.c / platform_log */
int config_boolean(char const *name);
long config_integer(char const *name);
char const *config_string(char const *name);
void platform_log(char const *format, ...);
/* distributed netcode client check (network_distributed.h) */
boolean network_game_distributed_client(void);
/* players.c */
void players_respawn_at_checkpoint(void);

/* ---------- constants */

enum
{
	FIREFIGHT_TIERS = 4,
	FIREFIGHT_MAX_VARIANTS_PER_TIER = 32,
	FIREFIGHT_MAX_ALLY_VARIANTS = 16,
	FIREFIGHT_MAX_ALLIES = 6,
	FIREFIGHT_MAX_SPAWN_POINTS = 512,
	FIREFIGHT_MAX_ACTIVE = 24,
	FIREFIGHT_MAX_WEAPONS = 32,
	FIREFIGHT_MAX_LIVES = 12,

	/* timing (30 ticks/s) */
	FIREFIGHT_PREP_TICKS = 12 * TICKS_PER_SECOND,
	FIREFIGHT_FORTRESS_PREP_TICKS = 15 * TICKS_PER_SECOND,
	FIREFIGHT_ZONE_PREP_TICKS = 18 * TICKS_PER_SECOND,
	FIREFIGHT_ZONE_RELOCATE_TICKS = 16 * TICKS_PER_SECOND,
	FIREFIGHT_RESTART_PREP_TICKS = 8 * TICKS_PER_SECOND,
	FIREFIGHT_INTERMISSION_TICKS = 10 * TICKS_PER_SECOND,
	FIREFIGHT_SPAWN_INTERVAL_TICKS = 15,
	FIREFIGHT_AGGRO_INTERVAL_TICKS = 45,
	FIREFIGHT_RALLY_INTERVAL_TICKS = 30,
	FIREFIGHT_STUCK_CHECK_TICKS = 150,
	FIREFIGHT_STUCK_LIMIT_CHECKS = 5,
	FIREFIGHT_NAVPOINT_THRESHOLD = 3,
	FIREFIGHT_ZONE_RELOCATE_WAVES = 3,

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
};

#define FIREFIGHT_MIN_SPAWN_DISTANCE 15.0f
#define FIREFIGHT_MIN_PLAYER_DISTANCE 14.0f
#define FIREFIGHT_IDEAL_MIN_DISTANCE 18.0f
#define FIREFIGHT_IDEAL_MAX_DISTANCE 36.0f
#define FIREFIGHT_MAX_SPAWN_DISTANCE 48.0f
#define FIREFIGHT_ZONE_MIN_SPAWN_DISTANCE 18.0f
#define FIREFIGHT_ZONE_IDEAL_MIN_DISTANCE 22.0f
#define FIREFIGHT_ZONE_IDEAL_MAX_DISTANCE 42.0f
#define FIREFIGHT_ZONE_MAX_SPAWN_DISTANCE 54.0f
#define FIREFIGHT_ALLY_GUARD_RADIUS 2.2f
#define FIREFIGHT_STUCK_MOVE_EPSILON 0.45f
#define FIREFIGHT_STUCK_PLAYER_DISTANCE 22.0f
#define FIREFIGHT_LOS_FLAGS (FLAG(_collision_test_structure_bit) | FLAG(_collision_test_objects_bit) | \
	_collision_test_objects_sight_blocking_flags | FLAG(_collision_test_front_facing_surfaces_bit) | \
	FLAG(_collision_test_back_facing_surfaces_bit))

/* ---------- structures */

struct firefight_spawn_point
{
	real_point3d position;
	short bsp_index;
	word pad;
};

struct firefight_enemy
{
	long actor_index;
	long unit_index;
	short tier;
	boolean nav_marked;
	byte stuck_checks;
	real_point3d last_position;
};

struct firefight_ally
{
	long actor_index;
	long unit_index;
	real_point3d rally_point;
	real_point3d rally_anchor;
	boolean rally_valid;
};

struct firefight_variant_pool
{
	long variants[FIREFIGHT_MAX_VARIANTS_PER_TIER];
	short count;
};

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

	/* fortress / defend-zone objective anchor */
	boolean zone_locked;
	real_point3d zone_center;
	short zone_flag_index;
	long zone_beacon_object;

	/* wave & score state */
	short wave;
	short remaining_to_spawn;
	short max_active;
	short lives;
	long kills;
	long score;
	short last_remaining_announced;
	boolean starting_gear_checked;

	/* player death & join-in-progress tracking */
	boolean player_was_alive[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	boolean player_seen[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];

	/* active wave enemies */
	struct firefight_enemy enemies[FIREFIGHT_MAX_ACTIVE];
	short enemy_count;

	/* allied UNSC Marines (game.firefight_allies) */
	struct firefight_ally allies[FIREFIGHT_MAX_ALLIES];
	short ally_count;
	short last_desired_allies;
	long ally_encounter_index;
	short ally_squad_index;
	long ally_variants[FIREFIGHT_MAX_ALLY_VARIANTS];
	short ally_variant_count;

	/* map-discovered enemy encounter (for team/follow/magic-sight) */
	long encounter_index;
	short squad_index;
	short encounter_team;

	/* map-discovered actor_variant pools by difficulty tier */
	struct firefight_variant_pool tiers[FIREFIGHT_TIERS];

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

static void firefight_announce(
	char const *text)
{
	wchar_t wide[160];
	short index;

	if (!text || !text[0])
		return;
	platform_log("Firefight: %s", text);
	for (index = 0; index < (short)NUMBEROF(wide) - 1 && text[index]; index++)
		wide[index] = (wchar_t)(unsigned char)text[index];
	wide[index] = 0;
	hud_print_message(0, wide);
	if (game_connection() == _game_connection_network_server)
		network_chat_host_notice(text);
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
	case _actor_carrier_form:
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
	boolean allow_crew)
{
	struct actor_variant_definition *variant;
	struct actor_definition *actor;
	boolean swarm;

	if (variant_index == NONE)
		return FALSE;
	variant = actor_variant_definition_get(variant_index);
	if (!variant || variant->actor_reference.index == NONE ||
		variant->unit_reference.index == NONE ||
		variant->ranged_combat.reference.index == NONE)
		return FALSE;
	actor = actor_definition_get(variant->actor_reference.index);
	if (!actor || !VALID_INDEX(actor->type, NUMBER_OF_ACTOR_TYPES))
		return FALSE;
	swarm = TEST_FLAG(actor->flags, _actor_definition_swarm_actor_bit);
	if (swarm != actor_type_get_swarm(actor->type))
		return FALSE;
	if (actor->type == _actor_marine)
		return TRUE;
	return allow_crew && actor->type == _actor_crew;
}

static void firefight_discover_variants(
	struct scenario *scenario)
{
	long index;

	for (index = 0; index < scenario->ai_actor_palette.count; index++)
	{
		struct tag_reference *ref = TAG_BLOCK_GET_ELEMENT(
			&scenario->ai_actor_palette, index, struct tag_reference);
		long variant_index;
		short tier;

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
		else if (firefight_variant_is_ally(variant_index, FALSE))
		{
			struct actor_variant_definition *variant = actor_variant_definition_get(variant_index);

			firefight_add_ally_variant(variant_index);
			if (variant && variant->major_upgrade_reference.index != NONE &&
				firefight_variant_is_ally(variant->major_upgrade_reference.index, FALSE))
			{
				firefight_add_ally_variant(variant->major_upgrade_reference.index);
			}
		}
	}
	/* fall back to crew only if the map has no armed Marine variants */
	if (firefight.ally_variant_count == 0)
	{
		for (index = 0; index < scenario->ai_actor_palette.count; index++)
		{
			struct tag_reference *ref = TAG_BLOCK_GET_ELEMENT(
				&scenario->ai_actor_palette, index, struct tag_reference);

			if (ref && ref->index != NONE && firefight_variant_is_ally(ref->index, TRUE))
				firefight_add_ally_variant(ref->index);
		}
	}
}

static void firefight_add_spawn_point(
	real_point3d const *position,
	short bsp_index)
{
	short index;

	if (firefight.spawn_point_count >= FIREFIGHT_MAX_SPAWN_POINTS)
		return;
	/* deduplicate spots closer than 3.0 world units in the same BSP */
	for (index = 0; index < firefight.spawn_point_count; index++)
	{
		if (firefight.spawn_points[index].bsp_index == bsp_index &&
			firefight_distance_sq(&firefight.spawn_points[index].position, position) < 9.0f)
		{
			return;
		}
	}
	firefight.spawn_points[firefight.spawn_point_count].position = *position;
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

		/* pick a valid enemy encounter to own our Firefight actors */
		if (datum != NONE && is_enemy && !braindead)
		{
			if (firefight.encounter_index == NONE && in_active_bsp)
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

		/* pick a distinct encounter for allied UNSC Marines; most campaign maps
		leave encounter team_index as _game_team_default (0) and assign teams at
		runtime, so any unused second encounter in the active BSP works once its
		runtime team_index is set to _game_team_human */
		if (datum != NONE && datum != firefight.encounter_index)
		{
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

		/* collect valid AI positions across all encounters for perimeter spawning */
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

	if (firefight.encounter_index == NONE)
	{
		firefight.encounter_index = fallback_encounter;
		firefight.squad_index = fallback_squad;
		firefight.encounter_team = fallback_team;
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
}

static void firefight_discover_supplies(
	struct scenario *scenario)
{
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
		struct equipment_definition *def;

		if (!entry || entry->reference.index == NONE)
			continue;
		def = equipment_definition_get(entry->reference.index);
		if (!def)
			continue;
		switch (def->equipment.powerup_type)
		{
		case _equipment_powerup_health:
			if (firefight.health_pack_tag == NONE)
				firefight.health_pack_tag = entry->reference.index;
			break;
		case _equipment_powerup_overshield:
			if (firefight.overshield_tag == NONE)
				firefight.overshield_tag = entry->reference.index;
			break;
		case _equipment_powerup_active_camouflage:
			if (firefight.camo_tag == NONE)
				firefight.camo_tag = entry->reference.index;
			break;
		case _equipment_powerup_grenade:
			if (firefight.grenade_tag_count < (short)NUMBEROF(firefight.grenade_tags))
				firefight.grenade_tags[firefight.grenade_tag_count++] = entry->reference.index;
			break;
		}
	}

	for (index = 0; index < scenario->weapon_palette.count; index++)
	{
		struct scenario_object_palette_entry *entry = TAG_BLOCK_GET_ELEMENT(
			&scenario->weapon_palette, index, struct scenario_object_palette_entry);

		if (!entry || entry->reference.index == NONE)
			continue;
		if (firefight.weapon_tag_count < FIREFIGHT_MAX_WEAPONS)
			firefight.weapon_tags[firefight.weapon_tag_count++] = entry->reference.index;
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

static void firefight_spawn_zone_beacon(
	void)
{
	long tag_index = firefight.weapon_tag_count > 0 ? firefight.weapon_tags[0] : firefight.health_pack_tag;
	struct object_placement_data placement;
	long obj_index;
	struct object_datum *obj;
	short icon;

	if (tag_index == NONE)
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
	short player_count;
	short index;

	if (firefight.ally_count <= 0)
		return;
	player_count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	if (!firefight.zone_locked && player_count <= 0)
		return;

	for (index = 0; index < firefight.ally_count; index++)
	{
		struct firefight_ally *ally = &firefight.allies[index];
		real_point3d base = firefight.zone_locked ?
			firefight.zone_center : players[index % player_count];
		boolean need_update = force || !ally->rally_valid ||
			firefight_distance_sq(&base, &ally->rally_anchor) > 2.25f;

		if (need_update)
		{
			real angle = (real)index * (_pi * 2.0f / (real)MAX(firefight.ally_count, 1));
			real radius = firefight.zone_locked ? 3.4f : 2.8f;
			real_point3d desired = base;
			real_point3d spot;

			desired.x += (real)cos(angle) * radius;
			desired.y += (real)sin(angle) * radius;
			if (coop_enemies_spread_position(&desired, (short)(index + 1), NULL, &spot) ||
				coop_enemies_spread_position(&base, (short)(index + 1), NULL, &spot) ||
				coop_enemies_fallback_position(&base, (short)(index + 1), &spot))
			{
				ally->rally_point = spot;
			}
			else
			{
				ally->rally_point = base;
			}
			ally->rally_anchor = base;
			ally->rally_valid = TRUE;
		}
		if (ally->actor_index != NONE && ally->unit_index != NONE)
		{
			struct object_datum *unit = object_try_and_get_and_verify_type(ally->unit_index, _object_mask_unit);

			if (unit && firefight_distance_sq(&unit->object.position, &ally->rally_point) > 25.0f)
				actor_set_active(ally->actor_index, TRUE);
		}
	}
}

static boolean firefight_pick_defend_zone(
	boolean relocating)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	real_point3d prev_center = firefight.zone_center;
	boolean had_prev = relocating && firefight.zone_locked;
	short best_indices[5];
	real best_scores[5];
	short best_count = 0;
	short index, other;

	if (firefight.spawn_point_count <= 0)
		return FALSE;

	for (index = 0; index < firefight.spawn_point_count; index++)
	{
		struct firefight_spawn_point const *sp = &firefight.spawn_points[index];
		struct location loc;
		real score = 0.0f;
		short near_cover = 0;
		short outer_ring = 0;

		if (sp->bsp_index != NONE && sp->bsp_index != global_structure_bsp_index)
			continue;
		scenario_location_from_point(&loc, &sp->position);
		if (loc.cluster_index == NONE)
			continue;
		if (had_prev && firefight_distance_sq(&sp->position, &prev_center) < 400.0f)
			continue;
		if (player_count > 0)
		{
			real dsq = firefight_distance_sq(&sp->position, &players[0]);
			real dist = (real)sqrt(dsq);
			real elev;

			if (dist < 14.0f || dist > 60.0f)
				continue;
			score += 50.0f - (real)fabs(dist - 30.0f);
			elev = sp->position.z - players[0].z;
			score += PIN(elev * 2.0f, -6.0f, 14.0f);
		}

		for (other = 0; other < firefight.spawn_point_count; other++)
		{
			real dsq;

			if (other == index)
				continue;
			if (firefight.spawn_points[other].bsp_index != NONE &&
				firefight.spawn_points[other].bsp_index != global_structure_bsp_index)
				continue;
			dsq = firefight_distance_sq(&sp->position, &firefight.spawn_points[other].position);
			if (dsq <= 100.0f)
				near_cover++;
			else if (dsq >= 324.0f && dsq <= 2500.0f)
				outer_ring++;
		}
		if (outer_ring < 4)
			continue;
		score += (real)MIN(near_cover, 12) * 3.0f + (real)MIN(outer_ring, 20) * 1.5f;
		score += (real)(firefight_rand() % 18);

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

	if (best_count <= 0)
		return FALSE;

	firefight_clear_zone_marker();
	{
		short pick = best_indices[firefight_rand() % (unsigned long)best_count];
		struct scenario *scenario = global_scenario_get();
		real_point3d chosen = firefight.spawn_points[pick].position;
		real_point3d grounded;
		long f;

		if (coop_enemies_spread_position(&chosen, 1, NULL, &grounded))
			chosen = grounded;
		firefight.zone_center = chosen;
		firefight.zone_locked = TRUE;
		firefight.zone_flag_index = NONE;

		/* reuse a nearby native scenario cutscene_flag if one sits right on the zone */
		if (scenario)
		{
			real best_flag_sq = 12.25f; /* 3.5 wu */

			for (f = 0; f < scenario->cutscene_flags.count; f++)
			{
				struct scenario_cutscene_flag *flag = TAG_BLOCK_GET_ELEMENT(
					&scenario->cutscene_flags, f, struct scenario_cutscene_flag);

				if (flag)
				{
					real dsq = firefight_distance_sq(&flag->position, &chosen);

					if (dsq < best_flag_sq)
					{
						best_flag_sq = dsq;
						firefight.zone_flag_index = (short)f;
					}
				}
			}
		}
		firefight_set_zone_marker();
		firefight_update_ally_rally_points(TRUE);
		platform_log("Firefight: Defend Zone set at (%.1f, %.1f, %.1f) flag=%d",
			firefight.zone_center.x, firefight.zone_center.y, firefight.zone_center.z,
			(int)firefight.zone_flag_index);
	}
	return TRUE;
}

static void firefight_lock_fortress_at_players(
	void)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);

	if (player_count <= 0)
		return;
	firefight_clear_zone_marker();
	firefight.zone_center = players[0];
	firefight.zone_locked = TRUE;
	firefight.zone_flag_index = NONE;
	firefight_set_zone_marker();
	firefight_update_ally_rally_points(TRUE);
	platform_log("Firefight: Fortress locked at (%.1f, %.1f, %.1f)",
		firefight.zone_center.x, firefight.zone_center.y, firefight.zone_center.z);
	firefight_announce("FORTRESS LOCKED! Hold the marked position!");
}

static void firefight_reinforce_allies(
	boolean announce)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short player_count;
	short desired;
	short spawned = 0;

	firefight_prune_allies();
	desired = (short)PIN(config_integer("game.firefight_allies"), 0, FIREFIGHT_MAX_ALLIES);
	firefight.last_desired_allies = desired;
	if (desired <= firefight.ally_count)
		return;
	if (firefight.ally_variant_count <= 0 || firefight.ally_encounter_index == NONE)
	{
		platform_log("Firefight: cannot spawn %d allies (variants=%d, ally_enc=%ld)",
			(int)desired, (int)firefight.ally_variant_count, (long)firefight.ally_encounter_index);
		return;
	}
	player_count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	if (!firefight.zone_locked && player_count <= 0)
		return;

	firefight_configure_ally_encounter();
	while (firefight.ally_count < desired)
	{
		struct actor_starting_location location;
		real_point3d anchor = (firefight.zone_locked &&
			(firefight.phase != _firefight_phase_prep || firefight.mode == _firefight_mode_fortress)) ?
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
		firefight.allies[firefight.ally_count].rally_valid = FALSE;
		firefight.ally_count++;
		spawned++;
	}
	if (spawned > 0)
	{
		encounter_update_status(firefight.ally_encounter_index);
		firefight_update_ally_rally_points(TRUE);
		if (announce)
		{
			char message[128];

			snprintf(message, sizeof(message), "UNSC reinforcements arrived (+%d %s)!",
				(int)spawned, spawned == 1 ? "Marine" : "Marines");
			firefight_announce(message);
		}
	}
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
		long nearest_unit = player_units[0];
		real best_dist_sq = 1e30f;
		short p;
		long prop_index;

		if (!unit || enemy->actor_index == NONE)
			continue;
		for (p = 0; p < player_count; p++)
		{
			real dsq = firefight_distance_sq(&unit->object.position, &player_positions[p]);

			if (dsq < best_dist_sq)
			{
				best_dist_sq = dsq;
				nearest_unit = player_units[p];
			}
		}
		prop_index = prop_get_base_by_unit_index(enemy->actor_index, nearest_unit, TRUE, FALSE);
		if (prop_index != NONE)
			actor_handle_unit_effect(enemy->actor_index, prop_index, FIREFIGHT_UNIT_EFFECT_MAGIC_SIGHT);
		{
			struct actor_datum *actor = actor_get(enemy->actor_index);

			if (actor)
			{
				actor->external_orders.disable_charging = FALSE;
				actor->emotions.forced_to_charge = TRUE;
			}
		}
	}
	/* keep allied Marines following players and aware of nearby wave enemies */
	if (firefight.ally_count > 0)
	{
		firefight_configure_ally_encounter();
		for (index = 0; index < firefight.ally_count; index++)
		{
			struct firefight_ally *ally = &firefight.allies[index];
			struct object_datum *ally_unit = object_try_and_get_and_verify_type(ally->unit_index, _object_mask_unit);
			long nearest_enemy = NONE;
			real best_dist_sq = 900.0f; /* 30 world units */
			short e;

			if (!ally_unit || ally->actor_index == NONE)
				continue;
			for (e = 0; e < firefight.enemy_count; e++)
			{
				struct object_datum *enemy_unit = object_try_and_get_and_verify_type(
					firefight.enemies[e].unit_index, _object_mask_unit);

				if (enemy_unit && !TEST_FLAG(enemy_unit->object.damage_flags, _object_dead_bit))
				{
					real dsq = firefight_distance_sq(&ally_unit->object.position, &enemy_unit->object.position);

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

static void firefight_update_navpoints(
	void)
{
	boolean show = firefight.phase == _firefight_phase_wave &&
		firefight.remaining_to_spawn == 0 &&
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
	short desired_tier;
	short offset;

	if (wave <= 1)
		desired_tier = 0;
	else if (wave == 2)
		desired_tier = roll < 70 ? 0 : 1;
	else if (wave == 3)
		desired_tier = roll < 45 ? 0 : (roll < 85 ? 1 : 2);
	else if (wave == 4)
		desired_tier = roll < 30 ? 0 : (roll < 65 ? 1 : (roll < 90 ? 2 : 3));
	else if (wave % 5 == 0)
		/* boss wave: heavy mix */
		desired_tier = roll < 15 ? 0 : (roll < 45 ? 1 : (roll < 75 ? 2 : 3));
	else
		desired_tier = roll < 25 ? 0 : (roll < 55 ? 1 : (roll < 85 ? 2 : 3));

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
	short best_indices[12];
	real best_scores[12];
	short best_count = 0;
	real min_anchor_dist = firefight.zone_locked ? FIREFIGHT_ZONE_MIN_SPAWN_DISTANCE : FIREFIGHT_MIN_SPAWN_DISTANCE;
	real ideal_min_dist = firefight.zone_locked ? FIREFIGHT_ZONE_IDEAL_MIN_DISTANCE : FIREFIGHT_IDEAL_MIN_DISTANCE;
	real ideal_max_dist = firefight.zone_locked ? FIREFIGHT_ZONE_IDEAL_MAX_DISTANCE : FIREFIGHT_IDEAL_MAX_DISTANCE;
	real max_anchor_dist = firefight.zone_locked ? FIREFIGHT_ZONE_MAX_SPAWN_DISTANCE : FIREFIGHT_MAX_SPAWN_DISTANCE;
	short pass;
	short index, p;

	if (player_count <= 0)
		return FALSE;
	if (firefight.zone_locked)
	{
		anchor = firefight.zone_center;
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
	}

	/* pass 0 enforces the wider outer perimeter; pass 1 relaxes for tight indoor maps */
	for (pass = 0; pass < 2 && best_count == 0; pass++)
	{
		real pass_min_anchor = pass == 0 ? min_anchor_dist : 9.0f;
		real pass_min_player = pass == 0 ? FIREFIGHT_MIN_PLAYER_DISTANCE : 8.0f;
		real ideal_mid = (ideal_min_dist + ideal_max_dist) * 0.5f;

		for (index = 0; index < firefight.spawn_point_count; index++)
		{
			struct firefight_spawn_point const *sp = &firefight.spawn_points[index];
			real min_player_sq = 1e30f;
			real anchor_sq, dist, score;
			struct location loc;
			boolean hidden = TRUE;

			if (sp->bsp_index != NONE && sp->bsp_index != global_structure_bsp_index)
				continue;
			anchor_sq = firefight_distance_sq(&sp->position, &anchor);
			if (anchor_sq < pass_min_anchor * pass_min_anchor ||
				anchor_sq > max_anchor_dist * max_anchor_dist)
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
				score = 40.0f - (ideal_min_dist - dist) * 5.0f;
			else if (dist <= ideal_max_dist)
				score = 100.0f - (real)fabs(dist - ideal_mid) * 1.5f;
			else
				score = 60.0f - (dist - ideal_max_dist) * 1.5f;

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
				score += 45.0f;
			score += (real)(firefight_rand() % 25);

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

	/* try the top-scored perimeter spots with floor & clearance validation */
	while (best_count > 0)
	{
		short pick = (short)(firefight_rand() % (unsigned long)best_count);
		real_point3d candidate = firefight.spawn_points[best_indices[pick]].position;
		real_point3d spread;

		best_indices[pick] = best_indices[best_count - 1];
		best_scores[pick] = best_scores[best_count - 1];
		best_count--;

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
		real radius = 18.0f + (real)(firefight_rand() % 10);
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

static boolean firefight_spawn_one_enemy(
	void)
{
	struct actor_starting_location location;
	short tier = 0;
	long variant_index;
	long actor_index;
	struct actor_datum *actor;
	struct object_datum *unit;

	if (firefight.enemy_count >= FIREFIGHT_MAX_ACTIVE || firefight.encounter_index == NONE)
		return FALSE;
	variant_index = firefight_pick_variant_for_wave(firefight.wave, &tier);
	if (variant_index == NONE)
		return FALSE;

	csmemset(&location, 0, sizeof(location));
	if (!firefight_pick_spawn_position(&location.position, &location.facing))
		return FALSE;
	location.cluster_index = NONE;
	location.noncombat_sequence_id = NONE;
	location.default_state = NONE;
	location.initial_state = NONE;
	location.actor_variant_index = NONE;
	location.command_list_index = NONE;

	firefight_configure_encounter();
	actor_index = actor_place(
		variant_index,
		firefight.encounter_index,
		firefight.squad_index,
		&location,
		FALSE,
		0);
	if (actor_index == NONE)
		return FALSE;

	actor = actor_get(actor_index);
	unit = actor && actor->meta.unit_index != NONE ?
		object_try_and_get_and_verify_type(actor->meta.unit_index, _object_mask_unit) : NULL;
	if (!unit)
		return FALSE;

	encounter_update_status(firefight.encounter_index);
	{
		struct firefight_enemy *slot = &firefight.enemies[firefight.enemy_count++];

		slot->actor_index = actor_index;
		slot->unit_index = actor->meta.unit_index;
		slot->tier = tier;
		slot->nav_marked = FALSE;
		slot->stuck_checks = 0;
		slot->last_position = unit->object.position;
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

static void firefight_spawn_supply_item(
	long tag_index,
	real_point3d const *origin,
	short spot_number)
{
	struct object_placement_data placement;
	real_point3d spot;

	if (tag_index == NONE)
		return;
	if (!coop_enemies_spread_position(origin, spot_number, NULL, &spot))
		spot = *origin;
	spot.z += 0.35f;
	object_placement_data_new(&placement, tag_index, NONE);
	placement.position = spot;
	object_new(&placement);
}

static void firefight_drop_wave_supplies(
	void)
{
	real_point3d players[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	long units[HALO_PORT_MAXIMUM_NETWORK_PLAYERS];
	short count = firefight_living_players(players, units, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	short index;

	if (count <= 0)
		return;
	/* recharge every living player's shields */
	for (index = 0; index < count; index++)
	{
		struct object_datum *unit = object_try_and_get_and_verify_type(units[index], _object_mask_unit);

		if (unit)
			unit->object.shield_vitality = 1.0f;
	}
	/* drop a health pack and grenades at the fortress/zone (or near the first living player) */
	{
		real_point3d drop_origin = firefight.zone_locked ? firefight.zone_center : players[0];

		firefight_spawn_supply_item(firefight.health_pack_tag, &drop_origin, 1);
		if (firefight.grenade_tag_count > 0)
		{
			firefight_spawn_supply_item(
				firefight.grenade_tags[firefight.wave % firefight.grenade_tag_count],
				&drop_origin, 3);
		}
		/* every 2nd wave, drop an overshield/camo or bonus weapon */
		if (firefight.wave % 2 == 0)
		{
			if (firefight.overshield_tag != NONE && (firefight.wave % 4 == 0 || firefight.camo_tag == NONE))
				firefight_spawn_supply_item(firefight.overshield_tag, &drop_origin, 5);
			else if (firefight.camo_tag != NONE)
				firefight_spawn_supply_item(firefight.camo_tag, &drop_origin, 5);
			if (firefight.weapon_tag_count > 0)
			{
				long wtag = firefight.weapon_tags[firefight_rand() % (unsigned long)firefight.weapon_tag_count];

				firefight_spawn_supply_item(wtag, &drop_origin, 7);
			}
		}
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
	short players = firefight_total_players();
	short total;
	char message[160];

	firefight.phase = _firefight_phase_wave;
	total = (short)(6 + firefight.wave * 3 + (players - 1) * 3);
	total = PIN(total, 6, 48);
	firefight.remaining_to_spawn = total;
	firefight.max_active = (short)PIN(10 + players * 2, 10, 18);
	firefight.last_remaining_announced = total + 1;
	firefight.next_spawn_tick = game_time_get();
	firefight.next_aggro_tick = game_time_get() + FIREFIGHT_AGGRO_INTERVAL_TICKS;
	firefight.next_stuck_tick = game_time_get() + FIREFIGHT_STUCK_CHECK_TICKS;

	if (firefight.wave % 5 == 0)
	{
		snprintf(message, sizeof(message), "BOSS WAVE %d - %d enemies incoming! (Lives: %d)",
			(int)firefight.wave, (int)total, (int)firefight.lives);
	}
	else
	{
		snprintf(message, sizeof(message), "WAVE %d - %d enemies approaching! (Lives: %d)",
			(int)firefight.wave, (int)total, (int)firefight.lives);
	}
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
	short player_count = firefight_living_players(players, NULL, HALO_PORT_MAXIMUM_NETWORK_PLAYERS);
	short index = 0;

	if (player_count <= 0)
		return;
	while (index < firefight.enemy_count)
	{
		struct firefight_enemy *enemy = &firefight.enemies[index];
		struct object_datum *unit = object_try_and_get_and_verify_type(enemy->unit_index, _object_mask_unit);

		if (!unit)
		{
			index++;
			continue;
		}
		if (firefight_distance_sq(&unit->object.position, &enemy->last_position) <
			FIREFIGHT_STUCK_MOVE_EPSILON * FIREFIGHT_STUCK_MOVE_EPSILON)
		{
			real min_player_sq = 1e30f;
			short p;

			for (p = 0; p < player_count; p++)
			{
				real dsq = firefight_distance_sq(&unit->object.position, &players[p]);

				if (dsq < min_player_sq)
					min_player_sq = dsq;
			}
			if (min_player_sq > FIREFIGHT_STUCK_PLAYER_DISTANCE * FIREFIGHT_STUCK_PLAYER_DISTANCE)
			{
				enemy->stuck_checks++;
				if (enemy->stuck_checks >= FIREFIGHT_STUCK_LIMIT_CHECKS)
				{
					/* relocate a hopelessly stuck straggler by respawning it */
					if (enemy->nav_marked)
						hud_deactivate_team_nav_point_with_object(_game_team_player, enemy->unit_index);
					if (enemy->actor_index != NONE)
						actor_delete(enemy->actor_index, FALSE);
					object_delete(enemy->unit_index);
					firefight.enemies[index] = firefight.enemies[--firefight.enemy_count];
					firefight.remaining_to_spawn++;
					platform_log("Firefight: relocated stuck enemy (remaining to spawn %d)",
						(int)firefight.remaining_to_spawn);
					continue;
				}
			}
			else
			{
				enemy->stuck_checks = 0;
			}
		}
		else
		{
			enemy->stuck_checks = 0;
			enemy->last_position = unit->object.position;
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
	real *out_radius)
{
	short index;

	if (!firefight.active || actor_index == NONE || !out_point || !out_radius)
		return FALSE;
	for (index = 0; index < firefight.ally_count; index++)
	{
		if (firefight.allies[index].actor_index == actor_index &&
			firefight.allies[index].rally_valid)
		{
			*out_point = firefight.allies[index].rally_point;
			*out_radius = FIREFIGHT_ALLY_GUARD_RADIUS;
			return TRUE;
		}
	}
	return FALSE;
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
	firefight.zone_flag_index = NONE;
	firefight.zone_beacon_object = NONE;
	firefight.health_pack_tag = NONE;
	firefight.overshield_tag = NONE;
	firefight.camo_tag = NONE;
	firefight.rng = 0x5F1E2A91UL;

	if (!firefight_should_start() || !scenario)
		return;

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
	firefight.lives = (short)PIN(5 + (firefight_total_players() - 1) * 2, 5, FIREFIGHT_MAX_LIVES);
	prep_ticks = firefight.mode == _firefight_mode_zone ? FIREFIGHT_ZONE_PREP_TICKS :
		firefight.mode == _firefight_mode_fortress ? FIREFIGHT_FORTRESS_PREP_TICKS :
		FIREFIGHT_PREP_TICKS;
	firefight.phase_end_tick = game_time_get() + prep_ticks;
	firefight.last_countdown_second = 99;
	firefight.rng ^= (unsigned long)game_difficulty_level_get() * 2654435761UL ^
		(unsigned long)firefight.spawn_point_count * 40503UL ^ (unsigned long)total_variants * 1337UL;

	platform_log("Firefight: active mode=%s (%d variants: T0=%d T1=%d T2=%d T3=%d; %d ally variants, ally_enc=%ld; %d spawn spots; %d weapons)",
		firefight_mode_label(),
		(int)total_variants,
		(int)firefight.tiers[0].count, (int)firefight.tiers[1].count,
		(int)firefight.tiers[2].count, (int)firefight.tiers[3].count,
		(int)firefight.ally_variant_count, (long)firefight.ally_encounter_index,
		(int)firefight.spawn_point_count, (int)firefight.weapon_tag_count);
	{
		char message[160];

		if (firefight.mode == _firefight_mode_fortress)
		{
			snprintf(message, sizeof(message),
				"FIREFIGHT FORTRESS: Reach your defense spot! Locking in 15s (Lives: %d)",
				(int)firefight.lives);
		}
		else if (firefight.mode == _firefight_mode_zone)
		{
			snprintf(message, sizeof(message),
				"DEFEND ZONE: Move to the blue marker! Wave 1 in 18s (Lives: %d)",
				(int)firefight.lives);
		}
		else
		{
			snprintf(message, sizeof(message),
				"FIREFIGHT SURVIVAL: Stay alive! Wave 1 in 12s (Lives: %d)",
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
	firefight.zone_flag_index = NONE;
	firefight.zone_beacon_object = NONE;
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

	if (!firefight.starting_gear_checked && now >= 5)
	{
		firefight_ensure_players_armed();
		if (firefight.mode == _firefight_mode_zone && !firefight.zone_locked)
			firefight_pick_defend_zone(FALSE);
		firefight_reinforce_allies(TRUE);
		firefight_update_ally_rally_points(TRUE);
		firefight.next_rally_tick = now + FIREFIGHT_RALLY_INTERVAL_TICKS;
		firefight.starting_gear_checked = TRUE;
	}

	firefight_track_player_deaths();
	firefight_prune_allies();
	firefight_prune_enemies();
	firefight_update_navpoints();

	if (now >= firefight.next_rally_tick)
	{
		firefight_update_ally_rally_points(FALSE);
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
				if (firefight.phase == _firefight_phase_prep &&
					firefight.mode == _firefight_mode_fortress && !firefight.zone_locked)
					snprintf(message, sizeof(message), "Locking fortress in %ld...", seconds_left);
				else
					snprintf(message, sizeof(message), "Wave %d in %ld...", (int)next_wave, seconds_left);
				firefight_announce(message);
			}
		}
		return;
	}

	if (firefight.phase == _firefight_phase_wave)
	{
		short remaining_total;

		/* staggered spawning up to the VR-friendly active cap */
		if (firefight.remaining_to_spawn > 0 &&
			firefight.enemy_count < firefight.max_active &&
			now >= firefight.next_spawn_tick)
		{
			if (firefight_spawn_one_enemy())
				firefight.remaining_to_spawn--;
			firefight.next_spawn_tick = now + FIREFIGHT_SPAWN_INTERVAL_TICKS;
		}

		/* keep enemies aggressively hunting the players */
		if (now >= firefight.next_aggro_tick)
		{
			firefight_push_aggro();
			firefight.next_aggro_tick = now + FIREFIGHT_AGGRO_INTERVAL_TICKS;
		}

		/* relocate enemies stuck far away */
		if (now >= firefight.next_stuck_tick)
		{
			firefight_check_stuck_enemies();
			firefight.next_stuck_tick = now + FIREFIGHT_STUCK_CHECK_TICKS;
		}

		remaining_total = (short)(firefight.remaining_to_spawn + firefight.enemy_count);
		if (remaining_total == 0)
		{
			char message[160];
			long intermission_ticks = FIREFIGHT_INTERMISSION_TICKS;
			boolean relocated = FALSE;

			firefight_clear_navpoints();
			firefight.score += (long)firefight.wave * 500L;
			if (firefight.lives < FIREFIGHT_MAX_LIVES)
				firefight.lives++;
			firefight_drop_wave_supplies();
			/* bring back any dead co-op teammates and reinforce fallen Marines between waves */
			players_respawn_at_checkpoint();
			firefight_ensure_players_armed();
			firefight_reinforce_allies(TRUE);

			if (firefight.mode == _firefight_mode_zone &&
				(firefight.wave % FIREFIGHT_ZONE_RELOCATE_WAVES) == 0 &&
				firefight_pick_defend_zone(TRUE))
			{
				relocated = TRUE;
				intermission_ticks = FIREFIGHT_ZONE_RELOCATE_TICKS;
			}

			if (relocated)
			{
				snprintf(message, sizeof(message),
					"WAVE %d CLEAR! NEW DEFEND ZONE marked! Relocate - Wave %d in 16s",
					(int)firefight.wave, (int)(firefight.wave + 1));
			}
			else
			{
				snprintf(message, sizeof(message),
					"WAVE %d CLEAR! Score: %ld | Kills: %ld | +1 Life (%d) - Next in 10s",
					(int)firefight.wave, firefight.score, firefight.kills, (int)firefight.lives);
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

boolean firefight_handle_team_wipe(
	void)
{
	char message[160];
	long prep_ticks;

	if (!firefight.active)
		return FALSE;

	if (firefight.lives > 0)
	{
		players_respawn_at_checkpoint();
		firefight_ensure_players_armed();
		snprintf(message, sizeof(message), "TEAM RESPAWN! Lives remaining: %d", (int)firefight.lives);
		firefight_announce(message);
		return TRUE;
	}

	/* out of lives: clean game over and restart at Wave 1 */
	firefight_clear_navpoints();
	firefight_clear_zone_marker();
	firefight.zone_locked = FALSE;
	ai_erase(NONE, NONE, NONE, FALSE);
	firefight.enemy_count = 0;
	firefight.ally_count = 0;
	firefight.remaining_to_spawn = 0;
	snprintf(message, sizeof(message),
		"FIREFIGHT OVER - Reached Wave %d | Kills: %ld | Score: %ld - Restarting!",
		(int)firefight.wave, firefight.kills, firefight.score);
	firefight_announce(message);

	firefight.wave = 1;
	firefight.kills = 0;
	firefight.score = 0;
	firefight.lives = (short)PIN(5 + (firefight_total_players() - 1) * 2, 5, FIREFIGHT_MAX_LIVES);
	firefight.phase = _firefight_phase_prep;
	prep_ticks = firefight.mode == _firefight_mode_zone ? FIREFIGHT_ZONE_PREP_TICKS :
		firefight.mode == _firefight_mode_fortress ? FIREFIGHT_FORTRESS_PREP_TICKS :
		FIREFIGHT_RESTART_PREP_TICKS;
	firefight.phase_end_tick = game_time_get() + prep_ticks;
	firefight.last_countdown_second = 99;

	players_respawn_at_checkpoint();
	firefight_ensure_players_armed();
	if (firefight.mode == _firefight_mode_zone)
		firefight_pick_defend_zone(FALSE);
	firefight_reinforce_allies(TRUE);
	firefight_update_ally_rally_points(TRUE);
	return TRUE;
}
