/* port_xa.c -- host playback of the game's CD-XA interleaved music.
 *
 * On the PSX, music is CD-XA ADPCM: the game streams interleaved sectors from
 * L_TUNES{1..5}.STR and the CD hardware decodes the selected channel straight
 * into the SPU. Here we do that decode in software:
 *   - read raw 2352-byte Mode2/Form2 sectors from the .STR (see extract_xa.py),
 *   - keep only the sectors whose subheader channel == the selected channel and
 *     whose submode marks audio,
 *   - decode CD-XA 4-bit ADPCM (stereo, 37800 Hz for these files),
 *   - linearly resample to the audio device rate and push to a ring buffer,
 *   - the SDL audio callback (port_audio.c) mixes the ring on top of the SPU.
 *
 * The decode/stream step runs on the main thread (host_xa_update, once a frame);
 * the audio thread only drains the ring. A mutex guards the ring.
 *
 * playxa.c (host branch) drives this via host_xa_play/stop/set_channel/pause.
 */
#include <SDL.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define XA_RAW        2352
#define XA_SUBMODE_AUDIO 0x04
#define XA_ADPCM_OFF  24            /* ADPCM data offset inside a Form2 sector */
#define XA_ADPCM_LEN  2304          /* 18 sound groups * 128 bytes */
#define XA_IN_RATE    37800         /* these .STR files are 37800 Hz stereo */

/* XA ADPCM filter coefficients (K0/K1, scaled by 64). */
static const int xa_k0[5] = { 0, 60, 115, 98, 122 };
static const int xa_k1[5] = { 0,  0, -52, -55, -60 };

static int clamp16(int v) { return v < -32768 ? -32768 : (v > 32767 ? 32767 : v); }

/* ---- stream + decode state (main thread) ---- */
static FILE *g_str;
static int   g_channel;
static int   g_loop;
static int   g_active;
/* ADPCM history, per output channel (left/right). */
static int   g_l1, g_l2, g_r1, g_r2;
/* linear resampler state: fractional read position between decoded frames. */
static int   g_out_rate = 44100;
static double g_res_pos;                 /* 0..1 position between prev and cur in-sample */
static short g_prev_l, g_prev_r;         /* last decoded input frame (for interpolation) */
static int   g_have_prev;

/* ---- ring buffer of device-rate stereo frames (shared with audio thread) ---- */
#define RING_FRAMES (1 << 18)            /* 262144 frames ~ 6s at 44100 */
static short      *g_ring;               /* RING_FRAMES * 2 shorts */
static volatile int g_rhead, g_rtail;    /* frame indices, head=write tail=read */
static SDL_mutex  *g_lock;
static float       g_gain = 0.85f;

static int ring_count(void) {
    int n = g_rhead - g_rtail;
    if (n < 0) n += RING_FRAMES;
    return n;
}
static int ring_free(void) { return RING_FRAMES - 1 - ring_count(); }

static void ring_push(short l, short r) {
    int next = (g_rhead + 1) & (RING_FRAMES - 1);
    if (next == g_rtail) return;          /* full; drop (shouldn't happen) */
    g_ring[g_rhead * 2] = l;
    g_ring[g_rhead * 2 + 1] = r;
    g_rhead = next;
}

/* Decode one ADPCM sound unit (28 samples) into out[], advancing *h1/*h2. */
static void decode_unit(const unsigned char *grp, int unit, int *h1, int *h2, short out[28]) {
    int param  = grp[4 + unit];
    int shift   = param & 0x0F;
    int filter  = (param >> 4) & 0x0F;
    if (filter > 4) filter = 0;
    if (shift > 12) shift = 9;             /* guard against bad shift */
    int k0 = xa_k0[filter], k1 = xa_k1[filter];
    int o1 = *h1, o2 = *h2;
    for (int s = 0; s < 28; s++) {
        int b = grp[16 + s * 4 + (unit >> 1)];
        int nib = (unit & 1) ? (b >> 4) : (b & 0x0F);
        int v = (nib << 12);
        if (v & 0x8000) v |= ~0xFFFF;      /* sign-extend the 4-bit nibble */
        v >>= shift;
        v = v + ((o1 * k0 + o2 * k1 + 32) >> 6);
        v = clamp16(v);
        out[s] = (short)v;
        o2 = o1; o1 = v;
    }
    *h1 = o1; *h2 = o2;
}

/* Decode one 2304-byte audio sector (stereo) and resample into the ring. */
static void decode_sector_stereo(const unsigned char *adpcm) {
    short li[18 * 112], ri[18 * 112];      /* decoded input-rate frames */
    int n = 0;
    for (int g = 0; g < 18; g++) {
        const unsigned char *grp = adpcm + g * 128;
        for (int blk = 0; blk < 4; blk++) {
            short lu[28], ru[28];
            decode_unit(grp, blk * 2,     &g_l1, &g_l2, lu);  /* left  = even units */
            decode_unit(grp, blk * 2 + 1, &g_r1, &g_r2, ru);  /* right = odd units  */
            for (int s = 0; s < 28; s++) { li[n] = lu[s]; ri[n] = ru[s]; n++; }
        }
    }
    /* Linear resample n input frames (37800 Hz) to the device rate. */
    double step = (double)XA_IN_RATE / (double)g_out_rate;
    short pl = g_prev_l, pr = g_prev_r;
    int have = g_have_prev;
    double pos = g_res_pos;
    int i = 0;
    while (1) {
        if (!have) { pl = li[0]; pr = ri[0]; have = 1; }
        /* produce output frames until pos crosses into the next input frame */
        while (pos < 1.0) {
            int idx = i;
            short cl = li[idx], cr = ri[idx];
            double f = pos;
            short ol = (short)(pl + (int)((cl - pl) * f));
            short or_ = (short)(pr + (int)((cr - pr) * f));
            ring_push((short)(ol * g_gain), (short)(or_ * g_gain));
            pos += step;
        }
        pos -= 1.0;
        pl = li[i]; pr = ri[i];
        i++;
        if (i >= n) break;
    }
    g_prev_l = pl; g_prev_r = pr; g_have_prev = have; g_res_pos = pos;
}

static void reset_decode_state(void) {
    g_l1 = g_l2 = g_r1 = g_r2 = 0;
    g_res_pos = 0.0; g_have_prev = 0; g_prev_l = g_prev_r = 0;
}

/* ---- public API (declared in host_video.h / used by playxa.c + port_audio.c) ---- */

void host_xa_set_output_rate(int rate) { if (rate > 0) g_out_rate = rate; }

void host_xa_play(int file_index, int channel, int loop);   /* fwd */
static int g_test_pending, g_test_f, g_test_c, g_test_lp;

void host_xa_init(void) {
    if (!g_ring) g_ring = (short *)malloc(sizeof(short) * 2 * RING_FRAMES);
    if (!g_lock) g_lock = SDL_CreateMutex();
    /* PORT_XA_TEST="file,channel[,loop]" force-plays a tune so the music path
     * can be exercised without navigating menus. Deferred to the first update
     * (on the main thread) rather than fired here inside audio init. */
    const char *t = getenv("PORT_XA_TEST");
    if (t && !g_test_pending) {
        g_test_lp = 1;
        sscanf(t, "%d,%d,%d", &g_test_f, &g_test_c, &g_test_lp);
        g_test_pending = 1;
    }
}

static FILE *open_str(int file_index) {
    char name[64];
    const char *dirs[] = { "", "files/", "build/NTSC-U (USA)/files/", 0 };
    for (int i = 0; dirs[i]; i++) {
        char path[128];
        snprintf(name, sizeof name, "L_TUNES%d.STR", file_index + 1);
        snprintf(path, sizeof path, "%s%s", dirs[i], name);
        FILE *f = fopen(path, "rb");
        if (f) { fprintf(stderr, "[xa] opened %s\n", path); return f; }
    }
    fprintf(stderr, "[xa] L_TUNES%d.STR not found (music silent)\n", file_index + 1);
    return NULL;
}

void host_xa_play(int file_index, int channel, int loop) {
    host_xa_init();
    SDL_LockMutex(g_lock);
    if (g_str) { fclose(g_str); g_str = NULL; }
    g_str = open_str(file_index);
    g_channel = channel;
    g_loop = loop;
    g_active = (g_str != NULL);
    g_rhead = g_rtail = 0;
    reset_decode_state();
    SDL_UnlockMutex(g_lock);
    fprintf(stderr, "[xa] play file=%d channel=%d loop=%d\n", file_index, channel, loop);
}

void host_xa_stop(void) {
    if (!g_lock) return;
    SDL_LockMutex(g_lock);
    g_active = 0;
    if (g_str) { fclose(g_str); g_str = NULL; }
    g_rhead = g_rtail = 0;
    SDL_UnlockMutex(g_lock);
}

void host_xa_pause(int paused) {
    if (!g_lock) return;
    SDL_LockMutex(g_lock);
    if (g_str) g_active = paused ? 0 : 1;   /* keep file position; just gate refill */
    SDL_UnlockMutex(g_lock);
}

void host_xa_set_channel(int channel) {
    if (!g_lock) return;
    SDL_LockMutex(g_lock);
    if (channel != g_channel) { g_channel = channel; reset_decode_state(); }
    SDL_UnlockMutex(g_lock);
}

/* Main-thread: top up the ring from the stream. Call once per frame. */
void host_xa_update(void) {
    if (!g_lock) return;
    if (g_test_pending) { g_test_pending = 0; host_xa_play(g_test_f, g_test_c, g_test_lp); }
    SDL_LockMutex(g_lock);
    if (!g_active || !g_str) { SDL_UnlockMutex(g_lock); return; }
    int budget = 64;                       /* cap sectors scanned per frame */
    while (g_active && ring_free() > 4096 && budget-- > 0) {
        unsigned char sec[XA_RAW];
        size_t got = fread(sec, 1, XA_RAW, g_str);
        if (got < XA_RAW) {                /* end of file */
            if (g_loop) { fseek(g_str, 0, SEEK_SET); reset_decode_state(); continue; }
            g_active = 0; break;
        }
        if (sec[17] == g_channel && (sec[18] & XA_SUBMODE_AUDIO))
            decode_sector_stereo(sec + XA_ADPCM_OFF);
    }
    SDL_UnlockMutex(g_lock);
}

/* Audio-thread: add up to `frames` stereo frames of music onto out[]. */
void host_xa_mix(short *out, int frames) {
    if (!g_lock || !g_ring) return;
    SDL_LockMutex(g_lock);
    int avail = ring_count();
    int n = frames < avail ? frames : avail;
    for (int i = 0; i < n; i++) {
        out[i * 2]     = (short)clamp16(out[i * 2]     + g_ring[g_rtail * 2]);
        out[i * 2 + 1] = (short)clamp16(out[i * 2 + 1] + g_ring[g_rtail * 2 + 1]);
        g_rtail = (g_rtail + 1) & (RING_FRAMES - 1);
    }
    SDL_UnlockMutex(g_lock);
}
