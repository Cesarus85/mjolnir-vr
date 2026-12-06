# Campaign Firefight

**Campaign Firefight** is a wave-defense mode played directly on Halo: Combat Evolved's campaign levels — solo or in online / LAN co-op for up to **8 players**.

Everything runs on the host using each campaign map's own Covenant, Flood, Sentinel, Marine, weapon and equipment tags. It uses **network version 44** with no tag injection, so unmodified [OpenCE](https://github.com/OpenCommunityEdition/OpenCE) clients on PC, Android and VR can join a Firefight lobby without installing anything extra.

---

## How to start a match

### Solo
1. Open **Campaign** or **Multiplayer → Create Game** and switch the map category to **`FIREFIGHT (BETA)`**.
2. Pick one of the 7 arenas and your difficulty (*Easy*, *Normal*, *Heroic* or *Legendary*).
3. Open **VR Options (`Y`)** or **Server Setup** to choose the Firefight mode (**Defend Zone**, **Fortress** or **Survival**) and **Allies** (`OFF`, `2`, `4` or `6`).
4. Start the game. You spawn directly inside the arena with a short prep countdown before Wave 1 begins.

### Online Co-op & LAN (2–8 players)
1. Open **Multiplayer → Create Game → Internet** (or **LAN**).
2. Switch the map category to **`FIREFIGHT (BETA)`** and choose an arena.
3. In **Server Setup**:
   - **FIREFIGHT:** choose `DEFEND ZONE`, `FORTRESS` or `SURVIVAL`.
   - **FIREFIGHT ALLIES:** choose `OFF`, `2 ALLIES`, `4 ALLIES` or `6 ALLIES`.
   - **MAX PLAYERS:** `2`, `4` (default) or `8`.
   - **LISTING:** `PUBLIC` (visible in the server browser) or `PRIVATE` (join by invite code).
4. Start the lobby, let teammates join (including players on stock OpenCE), and launch.

---

## Game modes & win conditions

Each mode has its own objective and end condition:

| Mode | Core objective | Win condition | Defeat condition |
| --- | --- | --- | --- |
| **Defend Zone** | Hold the holographic hill to charge it from `0%` to `100%` (~50 s uncontested). | **Secure 5 zones** (`FIREFIGHT VICTORY!`) | **3 zones overrun** by enemies, or **0 lives** left |
| **Fortress** | Pick any stronghold during the 15 s prep phase and defend its **100% base integrity**. | **Survive 10 waves** (`FIREFIGHT VICTORY!`) | **Base integrity reaches `0%`**, or **0 lives** left |
| **Survival** | Free-roam wave survival across the arena with no zone ring. | **Endless** (chase Best Wave & Top-5 score) | **0 lives** left |

### Defend Zone (King of the Hill Capture)
- A holographic perimeter ring spawns at a walkable arena landmark and relocates to a new area after each hill concludes.
- **Securing (`0% → 100%`):** Stand inside the ring (or keep at least one living ally inside) with no hostiles in the ring. Capture charges at ~2% per second with milestone alerts at 50% and 75%.
- **Contested:** When both defenders and enemies are inside the ring, capture progress freezes until you clear the hostiles.
- **Overrun:** When enemies enter an unguarded ring (no players and no living allies inside), they actively capture it over ~11–16 seconds. Stepping back inside immediately stops their takeover.
- **Continuous pressure:** Reinforcements arrive in bursts (with a brief 3.5-second breather between squads) until the hill reaches `100%` or falls.
- **Zone secured:** Remaining hill enemies clear out, you earn `+1 Life`, wave points, a Clean Hold bonus (if breaches stayed under 3 s), full ammo/grenade resupply, an UNSC Supply Drop and allied reinforcements, and the next hill lights up across the map.
- **Victory:** Securing the **5th zone** wins the match and awards a Victory Bonus (`+2000`, plus `+500` per remaining life and `+500` per unlost zone).

### Fortress (Stronghold Defense)
- During the 15-second prep timer, move to any tower, bunker, bridge or hallway you want to hold — a glowing preview ring follows you until it locks in.
- **Base integrity (`100% → 0%`):** Enemies standing inside your Fortress ring drain integrity (`1.8%/s` for one hostile, scaling up to `8.0%/s` for a pack), with alerts at `50%` and `25%`. Clearing a wave repairs **`+15%`** integrity.
- **Holding the perimeter:** At least one living player or living ally must stay within the Fortress perimeter during an active wave. Leaving it completely unguarded starts a 10-second `RETURN TO FORTRESS!` countdown; letting it expire costs 1 life and recalls players to base.
- **Victory:** Clearing **Wave 10** wins the match and awards a Victory Bonus (`+2500`, plus `+500` per remaining life and `+20` per integrity percent).

### Survival (Endless)
- No ring and no wave limit — fight wherever the terrain favors you while allied squadmates actively follow the team.
- Ideal for chasing high waves and Top-5 map scores.

---

## Reading the 3D holographic zone & HUD

In **Defend Zone** and **Fortress**, the perimeter uses an animated King-of-the-Hill-style holographic energy wall (and Bungie's native `hill_shader` if a custom map provides one):

| Wall color & motion | Meaning |
| --- | --- |
| **Cyan → Emerald-Cyan** (steady rise & orbit) | Perimeter held; in *Defend Zone*, shifts warmer toward emerald-cyan as capture nears `100%`. |
| **Orange-Red** (fast pulse) | **Contested / Breached** — hostiles are inside the ring. Clear them out! |
| **Blazing Crimson** (rapid strobe) | **Overrun** — enemies are actively taking an unguarded *Defend Zone*. Get back in! |
| **Warning Gold** (urgent pulse) | **Unguarded** — no player or ally is inside the ring (*Defend Zone* stalls; *Fortress* 10 s timer runs). |

- **3D Objective Gauge Ring:** A solid horizontal ring directly on the perimeter wall shows live progress in world space — rising from floor (`0%`) to top (`100%`) as you capture a *Defend Zone* (or climbing in crimson during an enemy takeover), and showing remaining **Base Integrity** (`100% → 0%`) in *Fortress*.
- **HUD Status Strip:** Top-center compact strip shows zones/waves, lives, score, and a live progress bar (`SECURING ZONE`, `CONTESTED`, `ENEMIES TAKING ZONE!`, or `FORTRESS BREACHED!`).

---

## Curated arenas (`FIREFIGHT (BETA)`)

The `FIREFIGHT (BETA)` map list includes 7 campaign arenas tested for open navigation, A*-verified spawns and accessible defense zones:

| Arena | Campaign level | Enemy factions | Allied squad |
| --- | --- | --- | --- |
| **Halo** | `a30` | Covenant | UNSC Marines |
| **The Truth and Reconciliation** | `a50` | Covenant | UNSC Marines |
| **The Silent Cartographer** | `b30` | Covenant | UNSC Marines |
| **Assault on the Control Room** | `b40` | Covenant & Sentinels | UNSC Marines |
| **343 Guilty Spark** | `c10` | Covenant & Flood | UNSC Marines |
| **The Library** *(testing)* | `c20` | Flood | Forerunner Sentinels |
| **Two Betrayals** | `c40` | Covenant & Flood | Forerunner Sentinels |

*(All 10 original campaign missions remain available unchanged under `SINGLEPLAYER`.)*

---

## Waves, allies, supplies & Second Wind

### Wave pacing & scaling
- **Special waves** repeat every 5 waves:
  - Waves **3, 8, 13… — `[SWARM]`:** +25% hostiles, faster spawn cadence, low-tier rush.
  - Waves **4, 9, 14… — `[STRIKE]`:** Elite / heavy combat squads.
  - Waves **5, 10, 15… — `[BOSS]`:** Heavy Hunter, Elite Major and Rocket Flood assaults.
- **Scaling:** Enemy count scales with wave number, human players (`+3` per extra player, capped at 8 players) and active allies (`+1` per 2 allies), while simultaneous active enemies stay capped for smooth VR frame rates.
- **Enemy spawns:** Hostiles arrive through 3D Slipspace drop beams (clamped to ceilings indoors) on A*-verified walkable ground outside closed doors and intact glass.

### Allied squad (`FIREFIGHT ALLIES`)
- Choose `OFF`, `2`, `4` or `6` AI allies (UNSC Marines on human maps, Forerunner Sentinels on Forerunner Flood maps).
- Allies hold your Fortress/Zone perimeter (or follow the team in *Survival*), reinforce between waves, and **cover tactical player sorties** — as long as at least one living ally holds the ring, you can step out to flank enemies or collect supplies.

### Resupply & Supply Drops
- Clearing a wave or securing a zone refills carried weapons and grenades directly and drops an emerald **UNSC Supply Drop** beacon (health pack, bonus weapons, and Overshield or Active Camo on clean holds).

### Lives & Second Wind team respawn
- Matches start with **5 shared lives** in solo (`+2` per extra co-op player, max `12`), earning **`+1 Life`** for every cleared wave or secured zone.
- If the whole team goes down while lives remain, **Second Wind** prevents spawn-camping loops: enemies within `12.5 wu` of the respawn anchor are pushed back into the active wave queue for a **3.5-second breather** (keeping all wave kills intact), players revive with full health, **Overshield** and emergency ammo/grenades, and half the configured ally squad beams in as an escort.

---

## Local Top-5 leaderboards

Every completed match (Victory or Defeat) saves your run to `t:\firefight_leaderboard.txt` and keeps the **Top 5 runs per map** (ranked by score, then wave, then kills) with profile name, mode (`SURV` / `FORT` / `ZONE`), wave, score, kills and player count.

At match end, the **Victory / Firefight Over** card displays the map's Top-5 leaderboard for 12 seconds (highlighting any new Top-5 placement in gold) before returning smoothly to the Main Menu (solo) or Multiplayer Lobby (co-op host).

---

## Configuration (`config.toml` & environment variables)

| Setting | Default | Environment variable | Description |
| --- | --- | --- | --- |
| `game.firefight` | `false` | `HALO_FIREFIGHT` | Run Campaign Firefight instead of mission scripts when loading a campaign level (solo or co-op host). |
| `game.firefight_mode` | `"survival"` | `HALO_FIREFIGHT_MODE` | Objective mode: `"zone"` (secure 5 hills at 100%, 3 overrun = defeat), `"fortress"` (100% base integrity, hold 10 waves), or `"survival"` (endless). |
| `game.firefight_allies` | `0` | `HALO_FIREFIGHT_ALLIES` | Allied AI squad size (`0` to `6`): Marines on human maps, Sentinels on Forerunner maps. |
