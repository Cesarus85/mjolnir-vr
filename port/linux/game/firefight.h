/*
FIREFIGHT.H

Campaign Firefight (wave defense) mode for solo and online co-op
(port/linux/game/firefight.c). Runs on the host (or locally in solo)
using the campaign map's own Covenant/Flood/Sentinel actor_variant tags
and equipment/weapon palettes, keeping the distributed co-op netcode
at its existing network version so unmodified OpenCE clients can join.
*/
#ifndef HALO_FIREFIGHT_H
#define HALO_FIREFIGHT_H

#include "cseries.h"
#include "math/real_math.h"

enum
{
	_firefight_mode_survival = 0,
	_firefight_mode_fortress,
	_firefight_mode_zone,
	NUMBER_OF_FIREFIGHT_MODES
};

/* whether game.firefight is turned on in settings */
boolean firefight_enabled(void);
/* configured Firefight objective mode (_firefight_mode_*) */
short firefight_configured_mode(void);
/* short label for the server browser ("Firefight", "Firefight Fortress", "Firefight Zone") */
char const *firefight_mode_label(void);
/* whether Firefight should activate for the campaign map being loaded */
boolean firefight_should_start(void);
/* whether Firefight is active in the current game (solo or co-op host) */
boolean firefight_active(void);
/* whether this actor should use Firefight's relentless advance behavior
(enemies only, never allied Marines) */
boolean firefight_actor_charges(long actor_index);
/* if actor_index is an allied Firefight Marine, fills its desired rally/guard
point, walkable navmesh surface_index and arrival radius and returns TRUE
(action_alert.c, action_guard.c, action_fight.c) */
boolean firefight_ally_guard_point(
	long actor_index,
	real_point3d *out_point,
	long *out_surface_index,
	real *out_radius);
/* whether actor_index is an allied Firefight Marine that should hold its zone
or stay near players instead of pursuing hidden stragglers (action_search.c,
action_uncover.c) */
boolean firefight_ally_holds_position(long actor_index);
/* submits the native King of the Hill hill_shader transparent pass when available (render.c) */
void firefight_render_zone_transparent(void);
/* draws the 3D animated perimeter ring, beacon and enemy spawn beams (render.c) */
void firefight_render_zone_visual(void);
/* draws the compact HUD status strip and Game Over summary card (hud.c) */
void firefight_draw_hud(short local_player_index);
/* set up wave pools, spawn points and initial prep phase on map load */
void firefight_initialize_for_new_map(void);
/* release state when leaving a map */
void firefight_dispose_from_old_map(void);
/* per-tick host update (replaces campaign hs_update while active) */
void firefight_update(void);
/* handles a full team wipe in place of campaign checkpoint revert;
returns TRUE if handled */
boolean firefight_handle_team_wipe(void);

#endif
