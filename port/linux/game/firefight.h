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

/* whether game.firefight is turned on in settings */
boolean firefight_enabled(void);
/* whether Firefight should activate for the campaign map being loaded */
boolean firefight_should_start(void);
/* whether Firefight is active in the current game (solo or co-op host) */
boolean firefight_active(void);
/* whether this actor should use Firefight's relentless advance behavior
(enemies only, never allied Marines) */
boolean firefight_actor_charges(long actor_index);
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
