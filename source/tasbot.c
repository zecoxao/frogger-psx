/******************************************************************************
*%%%% tasbot.c
*------------------------------------------------------------------------------
*
*	Feedback TAS bot (PC port only).
*
*	A state-reading autopilot that actually plays a level instead of hopping
*	blind. It runs game-side (compiled into the game TU set) so it can read the
*	live game state directly:
*		- Frogs[0]       : frog world pos, grid cell, mode (ready vs jumping)
*		- Cameras[0]     : ca_frog_direction_vectors[] -- the WORLD move vector
*		                   each D-pad direction produces under the current camera
*		                   (so it works regardless of camera twists)
*		- Grid_stacks/Grid_squares : per-cell SAFE / WATER / DEADLY flags
*		- Live_entity list : cars (hazards) and logs/turtles (carriers), with a
*		                   per-entity velocity estimated from frame-to-frame delta
*
*	Each time the frog is STATIONARY (ready for input) it:
*		1. works out which button advances toward home (the level's forward
*		   world axis, captured at level start),
*		2. for the forward cell -- then lateral cells if forward is unsafe --
*		   checks the grid flags and predicts entity positions a few frames
*		   ahead, and
*		3. emits a single-frame D-pad pulse for the best safe hop, or waits.
*
*	It returns PSX pad bits (same active-high layout the host ORs in before
*	PadRead inverts them). Enabled by the PORT_TASBOT env var; returns 0 when
*	disabled or when the frog is not in a ready state. host_video.c calls
*	TasbotInput() for the in-level input when PORT_TASBOT is set.
*
*	CHANGED		PROGRAMMER		REASON
*	-------		----------		------
*	30.11.26	port			Created
*
*%%%**************************************************************************/

#include "mr_all.h"
#include "project.h"
#include "main.h"
#include "frog.h"
#include "grid.h"
#include "camera.h"
#include "entity.h"
#include "form.h"
#include "mapload.h"
#include "scripter.h"
#include "ent_gen.h"

/* Declared explicitly: the force-included PSX <stdlib.h> may not prototype it,
 * and an implicit int return would truncate the pointer on some builds. */
extern char* getenv(const char*);

/* Host-side telemetry sink (host_video.c); the game image has no stderr. */
extern void hostTasLog(const char* tag, long a, long b, long c);

//-----------------------------------------------------------------------------
//	PSX pad bits -- must match host_video.c PB_* (active-high pressed set).
//-----------------------------------------------------------------------------
#define TB_UP     0x0010
#define TB_RIGHT  0x0020
#define TB_DOWN   0x0040
#define TB_LEFT   0x0080

// D-pad button b -> frog controller direction index (FROG_DIRECTION_N/E/S/W).
// Up=N(0) Right=E(1) Down=S(2) Left=W(3).  Index this with 0..3 = N/E/S/W.
static const unsigned long TB_BIT[4] = { TB_UP, TB_RIGHT, TB_DOWN, TB_LEFT };

#define TB_ABS(a) ((a) < 0 ? -(a) : (a))

//-----------------------------------------------------------------------------
//	Game-side externs
//-----------------------------------------------------------------------------
extern FROG				Frogs[];
extern CAMERA			Cameras[];
extern LIVE_ENTITY*		Live_entity_root_ptr;
extern MR_LONG			Grid_base_x;
extern MR_LONG			Grid_base_z;
extern MR_LONG			Grid_xnum;
extern MR_LONG			Grid_znum;
extern GRID_STACK*		Grid_stacks;
extern GRID_SQUARE*		Grid_squares;

// Script table + the two diving-turtle scripts, used to recognise turtles and
// read how long each will stay surfaced (see tb_water_rideable).
extern MR_LONG*			Scripts[];
extern MR_LONG			script_turtle[];
extern MR_LONG			script_org_turtle_swim[];

// Home-bay checkpoints: positions + covered state, so the bot aims for an EMPTY bay.
extern MR_ULONG				Checkpoints;
extern GEN_CHECKPOINT_DATA	Checkpoint_data[];

// Infinite-lives cheat flag (main.c). When non-zero the game skips the lives--
// on death (frog.c), so the run never game-overs -- used to drive the bot through
// every level. It is the same effect as the retail pause-menu code.
extern MR_BOOL				Cheat_infinite_lives_toggle;

//-----------------------------------------------------------------------------
//	Tuning
//-----------------------------------------------------------------------------
#define TB_CELL			256			// world units per grid square (1<<8)
#define TB_ARRIVE_MIN	0			// sample hazards from the DECISION frame: the frog
									// sweeps through the target cell's space as it descends
									// (~frames 2-6), so a car passing the cell any time from
									// now through the dwell can clip it mid-hop. Requiring the
									// cell clear from frame 0 makes the frog wait for a true gap
#define TB_LAND_MIN		4			// landing window spanning FROG_JUMP_TIME (6): a carrier
#define TB_LAND_MAX		9			// cell must sit under the landing point for EVERY frame
									// of this window.  A wide span means the carrier must
									// ENVELOP the landing point (frog lands near its centre),
									// not just clip its edge -- so a slight misprediction
									// still leaves the frog on solid footing, not in water.
#define TB_TURTLE_MARGIN 22			// a surfaced turtle must have at least this many
									// frames left up before it dives, to be ridden
#define TB_MOVE_VEL		3			// |vel| above this (units/frame) = a moving hazard
#define TB_COOLDOWN		4			// frames to wait after a hop before re-deciding

//-----------------------------------------------------------------------------
//	Per-entity velocity tracker (open-addressed, keyed by LIVE_ENTITY ptr)
//-----------------------------------------------------------------------------
#define TB_TRACK_MAX	1024
#define TB_TRACK_STALE	12			// slots unseen this many frames are dead entities
typedef struct { void* key; MR_LONG px, pz, vx, vz; MR_LONG seen; } TB_TRACK;
static TB_TRACK	tb_track[TB_TRACK_MAX];
static MR_LONG	tb_tick;

// Open-addressed lookup/insert. Entities spawn and despawn constantly over a
// level, so a dead entity's slot is reclaimed: on insert we reuse the first
// stale slot on the probe chain (its old key is a freed entity, never queried
// again), which keeps the table from silently filling up.
static TB_TRACK* tb_track_find(void* key)
{
	MR_ULONG h = (((MR_ULONG)key) >> 4) & (TB_TRACK_MAX - 1);
	MR_LONG  i, stale = -1;
	for (i = 0; i < TB_TRACK_MAX; i++) {
		MR_LONG idx = (h + i) & (TB_TRACK_MAX - 1);
		TB_TRACK* t = &tb_track[idx];
		if (t->key == key) return t;
		if (t->key == NULL) {
			if (stale >= 0) t = &tb_track[stale];
			t->key = key; t->px = t->pz = t->vx = t->vz = 0; t->seen = -1;
			return t;
		}
		if (stale < 0 && t->seen >= 0 && t->seen < tb_tick - TB_TRACK_STALE) stale = idx;
	}
	if (stale >= 0) {
		TB_TRACK* t = &tb_track[stale];
		t->key = key; t->px = t->pz = t->vx = t->vz = 0; t->seen = -1;
		return t;
	}
	return NULL;		// genuinely full (shouldn't happen)
}

// Refresh every live entity's velocity estimate from this frame's position.
static void tb_update_velocities(void)
{
	LIVE_ENTITY* le;
	tb_tick++;
	for (le = Live_entity_root_ptr->le_next; le; le = le->le_next) {
		MR_LONG x, z;
		TB_TRACK* t;
		if (!le->le_lwtrans) continue;
		x = le->le_lwtrans->t[0];
		z = le->le_lwtrans->t[2];
		t = tb_track_find(le);
		if (!t) continue;
		if (t->seen == tb_tick - 1) {		// had a sample last frame
			t->vx = x - t->px;
			t->vz = z - t->pz;
		}
		t->px = x; t->pz = z; t->seen = tb_tick;
	}
}

//-----------------------------------------------------------------------------
//	Grid helpers
//-----------------------------------------------------------------------------
// Flags of the top (highest) grid square of a cell, or 0 if out of bounds/empty.
static MR_ULONG tb_cell_flags(MR_LONG gx, MR_LONG gz)
{
	GRID_STACK*	stack;
	if (gx < 0 || gx >= Grid_xnum || gz < 0 || gz >= Grid_znum) return 0;
	stack = Grid_stacks + (gz * Grid_xnum) + gx;
	if (!stack->gs_numsquares) return 0;
	// top square = last in the stack range
	return (Grid_squares + stack->gs_index + (stack->gs_numsquares - 1))->gs_flags;
}

// Is a MOVING hazard (car/truck) predicted to threaten cell (gx,gz) at frame `at`?
// Cars collide by collision-prim, not their FORM grid, so a form test misses them;
// a position + swept-box test around the tracked origin is what works. The box is
// extended along the travel axis by TB_VEHICLE_LEN to cover long vehicles whose
// body overhangs the next cell (a truck in the adjacent column clipped the frog
// mid-hop when only its origin cell was tested).
#define TB_VEHICLE_LEN	0x100		// ~1 extra cell of body each way along travel
static int tb_hazard_at(MR_LONG gx, MR_LONG gz, MR_LONG at)
{
	LIVE_ENTITY* le;
	MR_LONG cx = Grid_base_x + (gx << 8) + 0x80;
	MR_LONG cz = Grid_base_z + (gz << 8) + 0x80;
	for (le = Live_entity_root_ptr->le_next; le; le = le->le_next) {
		TB_TRACK* t;
		MR_LONG fx, fz, tolx, tolz, lenx, lenz;
		if (!le->le_lwtrans) continue;
		t = tb_track_find(le);
		if (!t) continue;
		if ((TB_ABS(t->vx) + TB_ABS(t->vz)) < TB_MOVE_VEL) continue;	// scenery / parked
		fx = t->px + t->vx * at;
		fz = t->pz + t->vz * at;
		// body extent along the travel axis (where vehicles are long), plus half a
		// cell and one frame of swept travel on every side.
		lenx = (TB_ABS(t->vx) >= TB_ABS(t->vz)) ? TB_VEHICLE_LEN : 0;
		lenz = (TB_ABS(t->vz) >  TB_ABS(t->vx)) ? TB_VEHICLE_LEN : 0;
		tolx = 0x80 + TB_ABS(t->vx) + lenx;
		tolz = 0x80 + TB_ABS(t->vz) + lenz;
		if (TB_ABS(fx - cx) < tolx && TB_ABS(fz - cz) < tolz) return 1;
	}
	return 0;
}

// The FORM grid-cell flags the frog would occupy if it landed at world (wx,wz)
// while riding entity `le`, predicted `at` frames ahead; 0 if `le` has no form,
// collision is off, or the point lies off the form grid.  This mirrors exactly
// how the game's ReactFrogWithForm (collide.c) locates the frog on a carrier:
// put the landing point in the entity's local frame, then index fd_grid_squares.
// So a long log reads solid along its whole length and a turtle pack reads solid
// only where turtles actually are -- no more +-span guesswork over open water.
static MR_USHORT tb_entity_form_flags(LIVE_ENTITY* le, MR_LONG wx, MR_LONG wz, MR_LONG at)
{
	ENTITY*		ent = le->le_entity;
	FORM*		form;
	FORM_DATA*	fd;
	TB_TRACK*	t;
	MR_SHORT	(*m)[3];
	MR_LONG		ex, ez, svx, svz, fx, fz, lx, lz;

	if (!ent) return 0;
	if (ent->en_flags & ENTITY_NO_COLLISION) return 0;		// submerged / inactive
	form = Map_form_ptrs[ent->en_form_grid_id];
	if (!form || !form->fo_numformdatas) return 0;
	fd = ((FORM_DATA**)&form->fo_formdata_ptrs)[0];
	if (!fd || !fd->fd_grid_squares) return 0;

	t = tb_track_find(le);
	if (!t) return 0;
	ex = t->px + t->vx * at;
	ez = t->pz + t->vz * at;

	svx = wx - ex;
	svz = wz - ez;
	if (TB_ABS(svx) > 0x4000 || TB_ABS(svz) > 0x4000) return 0;	// far: out of range

	// fcoords = transpose(rotation) * svec, 1.3.12 fixed point (>>12).  svy is 0:
	// carriers are near-horizontal, so the matrix Y column contributes negligibly.
	m = le->le_lwtrans->m;
	fx = (m[0][0] * svx + m[2][0] * svz) >> 12;
	fz = (m[0][2] * svx + m[2][2] * svz) >> 12;

	lx = (fx - form->fo_xofs) >> 8;
	lz = (fz - form->fo_zofs) >> 8;
	if (lx < 0 || lx >= form->fo_xnum || lz < 0 || lz >= form->fo_znum) return 0;
	return fd->fd_grid_squares[lz * form->fo_xnum + lx];
}

// si_type values of the two diving-turtle scripts, resolved once from Scripts[].
static MR_LONG tb_turtle_t0 = -2, tb_turtle_t1 = -2;
static void tb_resolve_turtle_types(void)
{
	MR_LONG i;
	tb_turtle_t0 = tb_turtle_t1 = -1;
	for (i = 0; i < 256; i++) {
		if (Scripts[i] == script_turtle)          tb_turtle_t0 = i;
		if (Scripts[i] == script_org_turtle_swim) tb_turtle_t1 = i;
		if (tb_turtle_t0 >= 0 && tb_turtle_t1 >= 0) break;
	}
}

// Is this live entity a currently-surfaced-but-about-to-dive turtle?  A diving
// turtle counts si_timer up to si_registers[0] frames of surface time, so when
// fewer than TB_TURTLE_MARGIN frames remain it will submerge mid-ride -> unsafe.
static int tb_turtle_leaving(LIVE_ENTITY* le)
{
	SCRIPT_INFO* si = (SCRIPT_INFO*)le->le_script;
	if (!si) return 0;								// unscripted (e.g. a log): fine
	if (si->si_type != tb_turtle_t0 && si->si_type != tb_turtle_t1) return 0;
	return (si->si_registers[0] - (MR_LONG)si->si_timer) < TB_TURTLE_MARGIN;
}

// Can the frog ride on water cell (gx,gz)?  Using the carrier's own form grid
// (tb_entity_form_flags), require a USABLE|SAFE carrier cell under the landing
// point at EVERY frame of the tight landing window -- not just once.  A fast
// carrier that only clips the cell for one instant would drop the frog into open
// water on the actual landing frame; demanding continuous cover keeps the ride
// stable.  Turtles about to dive are excluded (tb_turtle_leaving), and submerged
// turtles are already rejected inside tb_entity_form_flags via ENTITY_NO_COLLISION.
static int tb_water_rideable(MR_LONG wx, MR_LONG wz)
{
	MR_LONG at;

	for (at = TB_LAND_MIN; at <= TB_LAND_MAX; at++) {
		LIVE_ENTITY* le;
		int safe = 0;
		for (le = Live_entity_root_ptr->le_next; le; le = le->le_next) {
			MR_USHORT f;
			if (!le->le_lwtrans || !le->le_entity) continue;
			if (tb_turtle_leaving(le)) continue;			// will dive during the ride
			f = tb_entity_form_flags(le, wx, wz, at);
			if ((f & GRID_SQUARE_USABLE) && (f & GRID_SQUARE_SAFE) &&
			    !(f & (GRID_SQUARE_DEADLY | GRID_SQUARE_POPDEATH))) { safe = 1; break; }
		}
		if (!safe) return 0;
	}
	return 1;
}

//-----------------------------------------------------------------------------
//	Forward-direction capture (the level's "toward home" world axis)
//-----------------------------------------------------------------------------
static GRID_SQUARE*	tb_level_key;		// Grid_squares ptr of current level
static MR_LONG		tb_fwd_ax;			// forward dominant axis: 0 = x, 2 = z
static MR_LONG		tb_fwd_sign;		// +1 / -1 along that axis
static MR_LONG		tb_cool;			// cooldown frames remaining
static MR_LONG		tb_target_col = -1;	// home-slot column this crossing aims for

// Classify button b's world move under the current camera into (axis,sign).
static void tb_button_axis(MR_LONG b, MR_LONG* ax, MR_LONG* sign)
{
	MR_VEC* v = &Cameras[0].ca_frog_direction_vectors[b];
	if (TB_ABS(v->vx) >= TB_ABS(v->vz)) { *ax = 0; *sign = (v->vx >= 0) ? 1 : -1; }
	else                                { *ax = 2; *sign = (v->vz >= 0) ? 1 : -1; }
}

// Find the button (0..3) whose world move matches a target (axis,sign), or -1.
static MR_LONG tb_button_for(MR_LONG ax, MR_LONG sign)
{
	MR_LONG b, bax, bsign;
	for (b = 0; b < 4; b++) {
		tb_button_axis(b, &bax, &bsign);
		if (bax == ax && bsign == sign) return b;
	}
	return -1;
}

#define TB_SURV_SAFE	40			// "effectively safe" survival horizon (frames)
#define TB_NEED			13			// a cell must survive at least this long to use:
									// jump (~6) + cooldown (4) + slack, i.e. the whole
									// time the frog sits there before it can hop again

// Survival estimate for a LANDING at world point (wx,wz), arriving at frame
// `arrive`.  The landing point is the frog's real world position plus one cell
// vector (see tb_button_survival) -- NOT the grid-cell centre -- because a frog
// riding a moving carrier is off-centre, and the game lands it at
// fr_lwtrans + (dir_vector >> 4) (JumpFrog), so prediction must use that point.
//   -1          : unusable / deadly / water with no carrier -> never go there
//   0..SURV_SAFE: land cell; frames until a moving hazard first threatens it
//   SURV_SAFE   : safe for the whole horizon (or a water cell with a carrier)
static MR_LONG tb_point_survival(MR_LONG wx, MR_LONG wz, MR_LONG arrive)
{
	MR_LONG   gx = (wx - Grid_base_x) >> 8;
	MR_LONG   gz = (wz - Grid_base_z) >> 8;
	MR_ULONG  flags = tb_cell_flags(gx, gz);
	MR_LONG   at;

	if (!(flags & GRID_SQUARE_USABLE)) return -1;
	if (flags & (GRID_SQUARE_DEADLY | GRID_SQUARE_POPDEATH)) return -1;

	if (flags & GRID_SQUARE_WATER)						// need a real carrier cell
		return tb_water_rideable(wx, wz) ? TB_SURV_SAFE : -1;

	// Land: frames until a moving hazard first threatens the cell, from arrival on.
	for (at = arrive; at < arrive + TB_SURV_SAFE; at++)
		if (tb_hazard_at(gx, gz, at)) return at - arrive;
	return TB_SURV_SAFE;
}

// Landing world point for pressing button b from the frog's current position.
// A frog hopping OFF a moving carrier is carried along with that carrier for the
// whole jump (the jump is computed in the entity's local frame, which translates
// with it -- see JumpFrog), so the landing drifts by the carrier's velocity times
// the jump duration.  Omitting this drift misplaces the predicted landing by a
// half-cell or more on a fast river row, which is what made carrier-to-carrier
// hops silently drown.  On land (no carrier) the drift term is zero.
static void tb_button_landing(FROG* frog, MR_LONG b, MR_LONG* wx, MR_LONG* wz)
{
	MR_LONG ax, sign, dgx = frog->fr_grid_x, dgz = frog->fr_grid_z;
	tb_button_axis(b, &ax, &sign);
	if (ax == 0) dgx += sign; else dgz += sign;

	// Hopping to a WATER cell is a carrier-to-carrier hop: the jump runs in the
	// carrier's local frame, so the landing drifts by the carrier velocity * jump
	// time (plus the frog's off-centre ride position). Hopping to LAND instead
	// snaps to the destination grid cell centre (JumpFrog's land path), with no
	// drift -- so a carrier->land hop (e.g. onto a home bay) lands on the frog's
	// current column, and must be predicted as the cell centre, not the drifted
	// point, or the bot mis-reads a wall as a bay.
	if (tb_cell_flags(dgx, dgz) & GRID_SQUARE_WATER) {
		MR_VEC* dv = &Cameras[0].ca_frog_direction_vectors[b];
		MR_LONG cx = 0, cz = 0;
		if (frog->fr_entity && frog->fr_entity->en_live_entity) {
			TB_TRACK* t = tb_track_find(frog->fr_entity->en_live_entity);
			if (t) { cx = t->vx * FROG_JUMP_TIME; cz = t->vz * FROG_JUMP_TIME; }
		}
		*wx = frog->fr_lwtrans->t[0] + (dv->vx >> 4) + cx;
		*wz = frog->fr_lwtrans->t[2] + (dv->vz >> 4) + cz;
	} else {
		*wx = Grid_base_x + (dgx << 8) + 0x80;
		*wz = Grid_base_z + (dgz << 8) + 0x80;
	}
}

// Survival of the cell reached by pressing button b (frog lands ~6 frames on).
static MR_LONG tb_button_survival(FROG* frog, MR_LONG b)
{
	MR_LONG wx, wz;
	tb_button_landing(frog, b, &wx, &wz);
	return tb_point_survival(wx, wz, TB_ARRIVE_MIN);
}

//-----------------------------------------------------------------------------
//	Home slots -- the level completes by landing a frog in each. They are the
//	checkpoints sitting on land (the ones on water are bonus-fly spots), and
//	cp_frog_collected_id >= 0 once a frog has filled that slot. The bot must aim
//	for an UNcollected slot and never hop onto a filled one (re-entry kills).
//-----------------------------------------------------------------------------
// The home row z, or -1 if none found. Home checkpoints are on usable non-water land.
static MR_LONG tb_home_row(void)
{
	MR_LONG i, hz = -1;
	for (i = 0; i < (MR_LONG)Checkpoints; i++) {
		MR_LONG cgx = (Checkpoint_data[i].cp_position.vx - Grid_base_x) >> 8;
		MR_LONG cgz = (Checkpoint_data[i].cp_position.vz - Grid_base_z) >> 8;
		MR_ULONG f = tb_cell_flags(cgx, cgz);
		if ((f & GRID_SQUARE_USABLE) && !(f & GRID_SQUARE_WATER)) { hz = cgz; break; }
	}
	return hz;
}

// Is grid cell (gx,gz) an UNcollected home slot?
static int tb_is_open_home(MR_LONG gx, MR_LONG gz)
{
	MR_LONG i;
	for (i = 0; i < (MR_LONG)Checkpoints; i++) {
		GEN_CHECKPOINT_DATA* cp = &Checkpoint_data[i];
		MR_LONG cgx = (cp->cp_position.vx - Grid_base_x) >> 8;
		MR_LONG cgz = (cp->cp_position.vz - Grid_base_z) >> 8;
		MR_ULONG f;
		if (cgx != gx || cgz != gz) continue;
		f = tb_cell_flags(cgx, cgz);
		if (!(f & GRID_SQUARE_USABLE) || (f & GRID_SQUARE_WATER)) continue;	// not a home
		return cp->cp_frog_collected_id < 0;		// open only if not yet collected
	}
	return 0;
}

// Is (gx,gz) a home-row cell the bot must NOT land on (a filled slot, or a wall
// between slots)?  Used to veto a forward hop that would otherwise look "safe".
static int tb_is_blocked_home_cell(MR_LONG gx, MR_LONG gz)
{
	MR_LONG hz = tb_home_row();
	if (hz < 0 || gz != hz) return 0;		// not the home row
	return !tb_is_open_home(gx, gz);		// everything on the home row except an open slot
}

// Column of the nearest UNcollected home slot to column gx (same home row), or -1.
static MR_LONG tb_nearest_open_home_col(MR_LONG gx)
{
	MR_LONG i, best = -1, bestd = 0x7fffffff;
	for (i = 0; i < (MR_LONG)Checkpoints; i++) {
		GEN_CHECKPOINT_DATA* cp = &Checkpoint_data[i];
		MR_LONG cgx = (cp->cp_position.vx - Grid_base_x) >> 8;
		MR_LONG cgz = (cp->cp_position.vz - Grid_base_z) >> 8;
		MR_LONG d;
		if (!tb_is_open_home(cgx, cgz)) continue;
		d = cgx - gx; if (d < 0) d = -d;
		if (d < bestd) { bestd = d; best = cgx; }
	}
	return best;
}

// Leftmost UNcollected home column, or -1. Targeting these left-to-right keeps the
// frog from drifting to the right edge: the second-to-last row drifts left (ride to
// the slot) and the last row drifts right (ride only a little, into the slot).
static MR_LONG tb_leftmost_open_home_col(void)
{
	MR_LONG i, best = -1;
	for (i = 0; i < (MR_LONG)Checkpoints; i++) {
		GEN_CHECKPOINT_DATA* cp = &Checkpoint_data[i];
		MR_LONG cgx = (cp->cp_position.vx - Grid_base_x) >> 8;
		MR_LONG cgz = (cp->cp_position.vz - Grid_base_z) >> 8;
		if (!tb_is_open_home(cgx, cgz)) continue;
		if (best < 0 || cgx < best) best = cgx;
	}
	return best;
}

// How long can the frog safely STAY where it is right now?  On land this is the
// frames until a car threatens the current cell.  On a carrier the frog rides
// WITH it, so it is safe until the carrier dives (turtle) or carries the frog off
// the usable grid -- not what a fixed-point water test would say.
static MR_LONG tb_stay_survival(FROG* frog)
{
	MR_LONG  wx = frog->fr_lwtrans->t[0];
	MR_LONG  wz = frog->fr_lwtrans->t[2];
	MR_LONG  gx = (wx - Grid_base_x) >> 8;
	MR_LONG  gz = (wz - Grid_base_z) >> 8;
	MR_ULONG flags = tb_cell_flags(gx, gz);
	MR_LONG  at;

	if (flags & GRID_SQUARE_WATER) {
		ENTITY*      ent = frog->fr_entity;
		LIVE_ENTITY* le;
		TB_TRACK*    t;
		MR_LONG      rx, rz, ef = TB_SURV_SAFE, d;
		if (!ent || !ent->en_live_entity) return 0;		// adrift -> must move
		le = ent->en_live_entity;
		if (tb_turtle_leaving(le)) return 0;			// about to dive -> get off
		t = tb_track_find(le);
		if (!t) return TB_SURV_SAFE;
		// Frames until the carrier takes the frog outside the usable grid.
		rx = wx - Grid_base_x; rz = wz - Grid_base_z;
		if (t->vx > 0)      { d = ((Grid_xnum << 8) - rx) / t->vx;  if (d < ef) ef = d; }
		else if (t->vx < 0) { d = rx / (-t->vx);                    if (d < ef) ef = d; }
		if (t->vz > 0)      { d = ((Grid_znum << 8) - rz) / t->vz;  if (d < ef) ef = d; }
		else if (t->vz < 0) { d = rz / (-t->vz);                    if (d < ef) ef = d; }
		return ef < 0 ? 0 : ef;
	}

	// Land cell.
	for (at = 0; at < TB_SURV_SAFE; at++)
		if (tb_hazard_at(gx, gz, at)) return at;
	return TB_SURV_SAFE;
}

//-----------------------------------------------------------------------------
//	TasbotInput -- the per-frame entry point called by the host.
//-----------------------------------------------------------------------------
unsigned long TasbotInput(void)
{
	FROG*	frog = &Frogs[0];
	MR_LONG	fwd, back, stay, ax, sign;

	if (!getenv("PORT_TASBOT")) return 0;

	// PORT_TASBOT_CHEAT: hold the infinite-lives cheat on, so a lost life never
	// ends the run and the bot can march through every level (the point of the
	// retail code the user pointed to). Set each frame -- idempotent and cheap.
	if (getenv("PORT_TASBOT_CHEAT")) Cheat_infinite_lives_toggle = 1;

	// Not safe to read game state until a level's data structures exist.
	if (!Live_entity_root_ptr || !Grid_squares || !Grid_stacks) return 0;
	if (Grid_xnum <= 0 || Grid_znum <= 0) return 0;

	// New level? (grid rebuilt) -- re-capture the forward axis and reset.
	if (Grid_squares != tb_level_key) {
		tb_level_key = Grid_squares;
		tb_fwd_ax = -1;
		tb_cool = 0;
		tb_tick = 0;
		tb_target_col = -1;
		{ MR_LONG i; for (i = 0; i < TB_TRACK_MAX; i++) tb_track[i].key = NULL; }
	}
	if (tb_turtle_t0 == -2) tb_resolve_turtle_types();

	tb_update_velocities();

	// Death telemetry: log the frog's grid cell the first frame it starts dying.
	{
		static MR_LONG was_dying = 0;
		if (frog->fr_mode == FROG_MODE_DYING) {
			if (!was_dying) { hostTasLog("DIE", frog->fr_grid_x, frog->fr_grid_z, frog->fr_lives); was_dying = 1; }
		} else was_dying = 0;
	}

	// Home telemetry: count collected home slots (land checkpoints) vs total; log when
	// it changes, and WIN when all are filled (the level is complete).
	{
		static MR_LONG last_filled = -1, last_key = 0;
		MR_LONG i, homes = 0, filled = 0;
		if ((MR_LONG)(MR_LONG*)Grid_squares != last_key) { last_key = (MR_LONG)(MR_LONG*)Grid_squares; last_filled = -1; }
		for (i = 0; i < (MR_LONG)Checkpoints; i++) {
			GEN_CHECKPOINT_DATA* cp = &Checkpoint_data[i];
			MR_LONG cgx = (cp->cp_position.vx - Grid_base_x) >> 8;
			MR_LONG cgz = (cp->cp_position.vz - Grid_base_z) >> 8;
			MR_ULONG f = tb_cell_flags(cgx, cgz);
			if (!(f & GRID_SQUARE_USABLE) || (f & GRID_SQUARE_WATER)) continue;	// bonus-fly, not home
			homes++;
			if (cp->cp_frog_collected_id >= 0) filled++;
		}
		if (filled != last_filled) {
			hostTasLog(filled >= homes && homes > 0 ? "WIN" : "FILL", filled, homes, frog->fr_lives);
			last_filled = filled;
		}
	}

	// Only act when the frog is active and ready to accept a hop.
	if (!(frog->fr_flags & FROG_ACTIVE)) return 0;
	if (frog->fr_mode != FROG_MODE_STATIONARY) { tb_cool = TB_COOLDOWN; return 0; }
	if (tb_cool > 0) { tb_cool--; return 0; }

	// Capture forward the first time the frog is ready: "Up" (dir N) points home.
	if (tb_fwd_ax < 0) {
		tb_button_axis(FROG_DIRECTION_N, &tb_fwd_ax, &tb_fwd_sign);
		hostTasLog("START", tb_fwd_ax, tb_fwd_sign, frog->fr_grid_z);
	}

	// Which buttons are forward / backward right now (under the live camera)?
	fwd  = tb_button_for(tb_fwd_ax, tb_fwd_sign);
	back = tb_button_for(tb_fwd_ax, -tb_fwd_sign);

	// How long is the CURRENT square safe if we just sit here? (a carrier ride reads
	// safe until it dives / leaves the grid; grass reads safe; a road lane reads the
	// frames until the next car.)
	stay = tb_stay_survival(frog);

	// The home row and whether the frog is poised just below it. On that row every
	// cell reads as "safe land" (bays, filled slots and the walls between are all
	// usable), so forward progress alone would march the frog onto a filled slot or
	// a wall and die -- home targeting below vetoes those and aims for an open slot.
	{
	MR_LONG home_z = tb_home_row();
	MR_LONG fwx, fwz, fgx, fgz, fwd_ok = 0;

	// Home routing: the row below home (home_z-1) drifts one way, the row below that
	// (home_z-2) the other, so any slot is reachable -- ride the lower-of-two row to
	// get at/past the target column, then ride the last row INTO it. Pick a target
	// open slot while two rows out and keep it for the crossing.
	if (home_z >= 0) {
		if (frog->fr_grid_z < home_z - 2) tb_target_col = -1;		// mid-river: no target yet
		else if (tb_target_col < 0 || !tb_is_open_home(tb_target_col, home_z))
			tb_target_col = tb_leftmost_open_home_col();		// fill left-to-right
	}

	if (fwd >= 0) {
		tb_button_landing(frog, fwd, &fwx, &fwz);
		fgx = (fwx - Grid_base_x) >> 8; fgz = (fwz - Grid_base_z) >> 8;
		// Advance if the forward landing survives AND is not a blocked home-row cell
		// (filled slot or inter-slot wall). An OPEN home slot is allowed (scores).
		fwd_ok = !tb_is_blocked_home_cell(fgx, fgz) && tb_button_survival(frog, fwd) >= TB_NEED;

		// On the second-to-last row (home_z-2), don't advance until the sideways drift
		// has carried the frog to or past the target column -- otherwise it reaches the
		// last row too far along to reach the remaining slots and rides off the edge.
		if (home_z >= 0 && frog->fr_grid_z == home_z - 2 && tb_target_col >= 0) {
			MR_LONG drift = 0;
			if (frog->fr_entity && frog->fr_entity->en_live_entity) {
				TB_TRACK* t = tb_track_find(frog->fr_entity->en_live_entity);
				if (t) drift = t->vx;
			}
			// wait while the drift still needs to bring us toward the target column
			if ((drift < 0 && frog->fr_grid_x > tb_target_col) ||
			    (drift > 0 && frog->fr_grid_x < tb_target_col))
				fwd_ok = 0;
		}
	}

	// 1) Advance.
	if (fwd_ok) {
		tb_cool = TB_COOLDOWN;
		if (tb_cell_flags(fgx, fgz) & GRID_SQUARE_WATER)
			hostTasLog("RIDE", fgx, fgz, frog->fr_lwtrans ? frog->fr_lwtrans->t[1] : 0);
		else if (tb_is_open_home(fgx, fgz))
			hostTasLog("HOME", fgx, fgz, frog->fr_lives);		// scored a home slot
		else
			hostTasLog("FWD", frog->fr_grid_x, frog->fr_grid_z, frog->fr_lives);
		return TB_BIT[fwd];
	}

	// 1b) On the row just below home but not under an open slot: if the carrier is
	//     already drifting toward the nearest open slot, just ride (the WAIT below)
	//     and hop up when aligned. But if the carrier drifts AWAY from it (toward the
	//     map edge, past the slot), hop sideways toward the slot now -- otherwise the
	//     frog rides off the edge away from the homes it still needs.
	if (home_z >= 0 && frog->fr_grid_z == home_z - 1) {
		MR_LONG col = (tb_target_col >= 0) ? tb_target_col : tb_nearest_open_home_col(frog->fr_grid_x);
		if (col >= 0 && col != frog->fr_grid_x) {
			MR_LONG want = (col > frog->fr_grid_x) ? 1 : -1;	// world-x dir toward slot
			MR_LONG drift = 0;
			if (frog->fr_entity && frog->fr_entity->en_live_entity) {
				TB_TRACK* t = tb_track_find(frog->fr_entity->en_live_entity);
				if (t) drift = t->vx;
			}
			// drift carrying us toward the slot? (same sign). If so, ride; else steer.
			if (!((drift > 0 && want > 0) || (drift < 0 && want < 0)) || stay < TB_NEED) {
				MR_LONG lb = tb_button_for(0, want);
				if (lb >= 0 && tb_button_survival(frog, lb) >= TB_NEED) {
					tb_cool = TB_COOLDOWN;
					hostTasLog("HSTEER", frog->fr_grid_x, col, frog->fr_grid_z);
					return TB_BIT[lb];
				}
			}
		}
	}

	// 2) Can't advance yet. If the current square stays safe a while, wait for a
	//    gap rather than hopping somewhere worse (prevents timer-less dithering).
	if (stay >= TB_NEED) {
		static MR_LONG stall_at = -0x7fff;
		if (frog->fr_grid_z != stall_at) {
			hostTasLog("WAIT", frog->fr_grid_x, frog->fr_grid_z, stay);
			stall_at = frog->fr_grid_z;
		}
		return 0;
	}

	// 3) The current square is about to be hit AND forward is blocked -> dodge to
	//    the most survivable neighbour (any of the 4), preferring forward progress
	//    on ties. Blocked home-row cells (filled slots / walls) are never a dodge
	//    target. Only move if it beats sitting still.
	{
		MR_LONG best_b = -1, best_s = stay, s, i, bgx, bgz, dx, dz;
		MR_LONG order[4], n = 0;
		if (fwd  >= 0) order[n++] = fwd;
		for (i = 0; i < 4; i++) { tb_button_axis(i, &ax, &sign); if (ax != tb_fwd_ax) order[n++] = i; }
		if (back >= 0) order[n++] = back;
		for (i = 0; i < n; i++) {
			MR_LONG bwx, bwz;
			tb_button_landing(frog, order[i], &bwx, &bwz);
			bgx = (bwx - Grid_base_x) >> 8; bgz = (bwz - Grid_base_z) >> 8;
			if (tb_is_blocked_home_cell(bgx, bgz)) continue;	// never hop onto a filled slot/wall
			s = tb_button_survival(frog, order[i]);
			if (s > best_s) { best_s = s; best_b = order[i]; }
		}
		(void)dx; (void)dz;
		if (best_b >= 0) {
			tb_cool = TB_COOLDOWN;
			hostTasLog("DODGE", frog->fr_grid_x, frog->fr_grid_z, best_s);
			return TB_BIT[best_b];
		}
	}

	// 4) Nowhere better than here -- hold and hope (last resort).
	return 0;
	}
}

