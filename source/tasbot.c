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
#include "scripter.h"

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

//-----------------------------------------------------------------------------
//	Tuning
//-----------------------------------------------------------------------------
#define TB_CELL			256			// world units per grid square (1<<8)
#define TB_ARRIVE_MIN	3			// earliest arrival frame to sample a hazard
#define TB_ARRIVE_MAX	9			// latest -- the frog is centred ~6 frames in, moves
									// on quickly, so a wide window over-rejects and the
									// level timer runs out (timeout death)
#define TB_LAND_MIN		5			// tight landing window: a water carrier must cover
#define TB_LAND_MAX		9			// the cell continuously across these frames
#define TB_CARRY_SPAN	3			// a log/turtle-row spans several cells along its
									// travel axis; treat cells within +-this of the
									// entity origin (along that axis) as carried
#define TB_SURFACE_BAND	0x50		// max |carrier Y - row-surface Y| to count as
									// surfaced; a diving turtle sinks beyond this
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

// Is a MOVING hazard (car/...) predicted to sit exactly in cell (gx,gz) at frame
// `at`?  Point footprint -- over-covering cars makes the bot too timid.
static int tb_hazard_at(MR_LONG gx, MR_LONG gz, MR_LONG at)
{
	LIVE_ENTITY* le;
	for (le = Live_entity_root_ptr->le_next; le; le = le->le_next) {
		TB_TRACK* t;
		MR_LONG fx, fz;
		if (!le->le_lwtrans) continue;
		t = tb_track_find(le);
		if (!t) continue;
		if ((TB_ABS(t->vx) + TB_ABS(t->vz)) < TB_MOVE_VEL) continue;	// scenery
		fx = t->px + t->vx * at;
		fz = t->pz + t->vz * at;
		if (((fx - Grid_base_x) >> 8) == gx && ((fz - Grid_base_z) >> 8) == gz) return 1;
	}
	return 0;
}

// Does entity `le` (predicted to frame `at`) cover cell (gx,gz)?  A carrier is
// long: cells within +-TB_CARRY_SPAN of its origin along its travel axis count.
static int tb_entity_covers(LIVE_ENTITY* le, MR_LONG gx, MR_LONG gz, MR_LONG at)
{
	TB_TRACK* t = tb_track_find(le);
	MR_LONG fx, fz, egx, egz;
	if (!t) return 0;
	fx = t->px + t->vx * at;
	fz = t->pz + t->vz * at;
	egx = (fx - Grid_base_x) >> 8;
	egz = (fz - Grid_base_z) >> 8;
	if (TB_ABS(t->vx) >= TB_ABS(t->vz)) {			// travels along X -> long in X
		return (egz == gz && TB_ABS(egx - gx) <= TB_CARRY_SPAN);
	}
	return (egx == gx && TB_ABS(egz - gz) <= TB_CARRY_SPAN);	// long in Z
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

// Can the frog ride on water cell (gx,gz)?  There must be a carrier covering it in
// the arrival window that is at the water SURFACE -- not a submerging turtle, and
// not a surfaced turtle that is about to dive.  PSX world Y grows downward, so a
// surfaced carrier has the smallest t[1] in its row; we self-calibrate the surface
// as that row minimum and reject anything more than TB_SURFACE_BAND below it.
static int tb_water_rideable(MR_LONG gx, MR_LONG gz)
{
	LIVE_ENTITY* le;
	MR_LONG surf = 0x7fffffff, at;

	// Row surface = min Y of entities currently in this z row.
	for (le = Live_entity_root_ptr->le_next; le; le = le->le_next) {
		if (!le->le_lwtrans) continue;
		if (((le->le_lwtrans->t[2] - Grid_base_z) >> 8) == gz && le->le_lwtrans->t[1] < surf)
			surf = le->le_lwtrans->t[1];
	}
	if (surf == 0x7fffffff) return 0;				// nothing in this row to ride

	// Require a valid carrier under the landing cell at EVERY frame of the tight
	// landing window -- not just once. A fast carrier that only clips the cell at
	// one instant would leave the frog dropping into open water on the actual
	// landing frame; demanding continuous cover keeps the frog on a stable ride.
	for (at = TB_LAND_MIN; at <= TB_LAND_MAX; at++) {
		int covered = 0;
		for (le = Live_entity_root_ptr->le_next; le; le = le->le_next) {
			if (!le->le_lwtrans) continue;
			if (le->le_lwtrans->t[1] > surf + TB_SURFACE_BAND) continue;	// submerging
			if (tb_turtle_leaving(le)) continue;						// will dive soon
			if (tb_entity_covers(le, gx, gz, at)) { covered = 1; break; }
		}
		if (!covered) return 0;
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

// Survival estimate for a cell, for a frog that arrives there at frame `arrive`.
//   -1          : unusable / deadly / water with no carrier -> never go there
//   0..SURV_SAFE: land cell; frames until a moving hazard first enters it
//   SURV_SAFE   : safe for the whole horizon (or a water cell with a carrier)
static MR_LONG tb_cell_survival(MR_LONG gx, MR_LONG gz, MR_LONG arrive)
{
	MR_ULONG flags = tb_cell_flags(gx, gz);
	MR_LONG  at;

	if (!(flags & GRID_SQUARE_USABLE)) return -1;
	if (flags & (GRID_SQUARE_DEADLY | GRID_SQUARE_POPDEATH)) return -1;

	if (flags & GRID_SQUARE_WATER) {					// need a surfaced carrier
		(void)at;
		return tb_water_rideable(gx, gz) ? TB_SURV_SAFE : -1;
	}

	// Land: frames until a moving hazard first occupies the cell, from arrival on.
	for (at = arrive; at < arrive + TB_SURV_SAFE; at++)
		if (tb_hazard_at(gx, gz, at)) return at - arrive;
	return TB_SURV_SAFE;
}

// Survival of the neighbour cell reached by pressing button b (frog arrives ~6f).
static MR_LONG tb_button_survival(FROG* frog, MR_LONG b)
{
	MR_LONG ax, sign, dgx, dgz;
	tb_button_axis(b, &ax, &sign);
	dgx = frog->fr_grid_x; dgz = frog->fr_grid_z;
	if (ax == 0) dgx += sign; else dgz += sign;
	return tb_cell_survival(dgx, dgz, TB_ARRIVE_MIN);
}

//-----------------------------------------------------------------------------
//	TasbotInput -- the per-frame entry point called by the host.
//-----------------------------------------------------------------------------
unsigned long TasbotInput(void)
{
	FROG*	frog = &Frogs[0];
	MR_LONG	fwd, back, stay, ax, sign;

	if (!getenv("PORT_TASBOT")) return 0;

	// Not safe to read game state until a level's data structures exist.
	if (!Live_entity_root_ptr || !Grid_squares || !Grid_stacks) return 0;
	if (Grid_xnum <= 0 || Grid_znum <= 0) return 0;

	// New level? (grid rebuilt) -- re-capture the forward axis and reset.
	if (Grid_squares != tb_level_key) {
		tb_level_key = Grid_squares;
		tb_fwd_ax = -1;
		tb_cool = 0;
		tb_tick = 0;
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

	// Only act when the frog is active and ready to accept a hop.
	if (!(frog->fr_flags & FROG_ACTIVE)) return 0;
	if (frog->fr_mode != FROG_MODE_STATIONARY) { tb_cool = TB_COOLDOWN; return 0; }
	if (tb_cool > 0) { tb_cool--; return 0; }

	// Capture forward the first time the frog is ready: "Up" (dir N) points home.
	if (tb_fwd_ax < 0) {
		tb_button_axis(FROG_DIRECTION_N, &tb_fwd_ax, &tb_fwd_sign);
		hostTasLog("START", tb_fwd_ax, tb_fwd_sign, frog->fr_grid_z);
		// One-time board dump: flags of each row at the frog's current column, so
		// the log reveals which z rows are SAFE / WATER / DEADLY / home.
		if (getenv("PORT_TASBOT_LOG")) {
			MR_LONG gz;
			for (gz = 0; gz < Grid_znum; gz++)
				hostTasLog("ROW", gz, (long)tb_cell_flags(frog->fr_grid_x, gz), frog->fr_grid_x);
		}
	}

	// Diagnostic: when the frog is poised at the river edge, dump the entities in
	// the first water rows (cell x, cell z encoded as x*100+z, Y, x-velocity).
	if (getenv("PORT_TASBOT_LOG") && frog->fr_grid_z == 7) {
		static MR_LONG dumped_at = -1;
		if (tb_tick > dumped_at + 30) {
			LIVE_ENTITY* le; dumped_at = tb_tick;
			for (le = Live_entity_root_ptr->le_next; le; le = le->le_next) {
				MR_LONG egx, egz; TB_TRACK* tr;
				if (!le->le_lwtrans) continue;
				egx = (le->le_lwtrans->t[0] - Grid_base_x) >> 8;
				egz = (le->le_lwtrans->t[2] - Grid_base_z) >> 8;
				if (egz < 7 || egz > 10) continue;
				tr = tb_track_find(le);
				hostTasLog("ENT", egx * 100 + egz, le->le_lwtrans->t[1], tr ? tr->vx : -999);
			}
		}
	}

	// Which buttons are forward / backward right now (under the live camera)?
	fwd  = tb_button_for(tb_fwd_ax, tb_fwd_sign);
	back = tb_button_for(tb_fwd_ax, -tb_fwd_sign);

	// How long is the CURRENT square safe if we just sit here? (water-with-carrier
	// and grass read as safe; a road lane reads the frames until the next car.)
	stay = tb_cell_survival(frog->fr_grid_x, frog->fr_grid_z, 0);

	// 1) Advance if the forward cell survives long enough to stand on.
	if (fwd >= 0 && tb_button_survival(frog, fwd) >= TB_NEED) {
		tb_cool = TB_COOLDOWN;
		{	// diagnostic: if the forward cell is water, note we are committing to a ride
			MR_LONG fax, fsg, dgx = frog->fr_grid_x, dgz = frog->fr_grid_z;
			tb_button_axis(fwd, &fax, &fsg); if (fax == 0) dgx += fsg; else dgz += fsg;
			if (tb_cell_flags(dgx, dgz) & GRID_SQUARE_WATER)
				hostTasLog("RIDE", dgx, dgz, frog->fr_lwtrans ? frog->fr_lwtrans->t[1] : 0);
			else
				hostTasLog("FWD", frog->fr_grid_x, frog->fr_grid_z, frog->fr_lives);
		}
		return TB_BIT[fwd];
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
	//    on ties. Only move if it beats sitting still.
	{
		MR_LONG best_b = -1, best_s = stay, s, i;
		// evaluation order: forward, laterals, backward (ties keep earlier = more
		// progress), so forward wins when equally safe.
		MR_LONG order[4], n = 0;
		if (fwd  >= 0) order[n++] = fwd;
		for (i = 0; i < 4; i++) { tb_button_axis(i, &ax, &sign); if (ax != tb_fwd_ax) order[n++] = i; }
		if (back >= 0) order[n++] = back;
		for (i = 0; i < n; i++) {
			s = tb_button_survival(frog, order[i]);
			if (s > best_s) { best_s = s; best_b = order[i]; }
		}
		if (best_b >= 0) {
			tb_cool = TB_COOLDOWN;
			hostTasLog("DODGE", frog->fr_grid_x, frog->fr_grid_z, best_s);
			return TB_BIT[best_b];
		}
	}

	// 4) Nowhere better than here -- hold and hope (last resort).
	return 0;
}

