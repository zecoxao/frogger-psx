/* port_fmv.c -- host playback of the game's PSX MDEC movies (HASLOGO, INTRO,
 * OUTRO, CREDITS).
 *
 * The port has no MDEC decoder. ffmpeg (which natively decodes PSX .STR video)
 * is used offline by port/tools/decode_fmv.sh to turn each movie into an MJPEG
 * frame stream + a WAV, next to the game data. Here we:
 *   - parse the .mjpeg (concatenated JPEG frames),
 *   - decode each frame with stb_image,
 *   - hand the RGB frame to host_video for a letterboxed fullscreen present,
 *   - pace at the movie's frame rate (15 fps),
 *   - play the .wav through the SDL audio callback (host_fmv_mix),
 *   - skip on Start / Cross / Esc, or a window close.
 *
 * stream.c's Play_stream() host branch calls host_fmv_play().
 */
#include <SDL.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_FAILURE_STRINGS
#include "stb_image.h"

/* host_video.c */
extern void hostFmvDrawFrame(const unsigned char *rgb, int fw, int fh);
extern int  hostFmvPumpQuit(void);      /* 0 none, 1 skip, 2 hard quit */

/* ---- FMV audio, drained by the SDL audio callback (port_audio.c) ---- */
static Uint8        *g_wav;             /* SDL_LoadWAV buffer (s16 stereo 44100) */
static Uint32        g_wav_len;         /* bytes */
static volatile Uint32 g_wav_pos;       /* byte cursor */
static volatile int  g_wav_active;

void host_fmv_mix(short *out, int frames) {
    if (!g_wav_active || !g_wav) return;
    short *src = (short *)g_wav;
    Uint32 total = g_wav_len / 2;        /* samples (L+R interleaved) */
    Uint32 pos = g_wav_pos / 2;
    for (int i = 0; i < frames * 2; i++) {
        if (pos >= total) { g_wav_active = 0; break; }
        int v = out[i] + src[pos++];
        out[i] = (short)(v < -32768 ? -32768 : (v > 32767 ? 32767 : v));
    }
    g_wav_pos = pos * 2;
}

static void load_file(const char *path, unsigned char **buf, long *len) {
    *buf = NULL; *len = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n > 0) {
        *buf = (unsigned char *)malloc(n);
        if (*buf && fread(*buf, 1, n, f) == (size_t)n) *len = n;
        else { free(*buf); *buf = NULL; }
    }
    fclose(f);
}

/* Derive the bare movie name ("HASLOGO") from the game's "\HASLOGO.STR;1". */
static void base_name(const char *in, char *out, int cap) {
    const char *p = in;
    const char *slash = strrchr(in, '\\'); if (slash) p = slash + 1;
    int i = 0;
    while (p[i] && p[i] != '.' && p[i] != ';' && i < cap - 1) { out[i] = p[i]; i++; }
    out[i] = 0;
}

/* Returns 1 if the player skipped/quit the movie, 0 if it played to the end. */
int host_fmv_play(const char *filename) {
    if (getenv("PORT_SKIP_FMV")) return 0;   /* skip movies (TAS / fast boot) */
    char base[64]; base_name(filename, base, sizeof base);

    const char *dirs[] = { "fmv/", "", "files/", "build/NTSC-U (USA)/files/fmv/", 0 };
    unsigned char *mjpeg = NULL; long mlen = 0;
    char path[256];
    for (int i = 0; dirs[i] && !mjpeg; i++) {
        snprintf(path, sizeof path, "%s%s.mjpeg", dirs[i], base);
        load_file(path, &mjpeg, &mlen);
    }
    if (!mjpeg) { fprintf(stderr, "[fmv] %s.mjpeg not found (run decode_fmv.sh); skipping\n", base); return 0; }
    fprintf(stderr, "[fmv] playing %s (%ld bytes mjpeg)\n", base, mlen);

    /* audio: load the matching WAV and start it on the mix callback */
    char wavpath[256]; SDL_AudioSpec wspec;
    for (int i = 0; dirs[i]; i++) {
        snprintf(wavpath, sizeof wavpath, "%s%s.wav", dirs[i], base);
        if (SDL_LoadWAV(wavpath, &wspec, &g_wav, &g_wav_len)) break;
        g_wav = NULL;
    }
    g_wav_pos = 0; g_wav_active = g_wav ? 1 : 0;

    int quit = 0;
    long off = 0;
    Uint64 freq = SDL_GetPerformanceFrequency();
    Uint64 next = SDL_GetPerformanceCounter();
    const double period = 1.0 / 15.0;    /* PSX FMV is 15 fps */

    while (off + 2 < mlen) {
        /* find SOI (FFD8) at/after off */
        while (off + 1 < mlen && !(mjpeg[off] == 0xFF && mjpeg[off+1] == 0xD8)) off++;
        if (off + 1 >= mlen) break;
        int w = 0, h = 0, comp = 0;
        unsigned char *rgb = stbi_load_from_memory(mjpeg + off, (int)(mlen - off), &w, &h, &comp, 3);
        /* advance off past this SOI so the next search finds the following frame */
        long frame_start = off; off += 2;
        while (off + 1 < mlen && !(mjpeg[off] == 0xFF && mjpeg[off+1] == 0xD8)) off++;
        (void)frame_start;

        if (rgb) {
            hostFmvDrawFrame(rgb, w, h);
            stbi_image_free(rgb);
        }
        int q = hostFmvPumpQuit();
        if (q) { quit = 1; break; }

        /* pace to 15 fps (sleep then spin) */
        next += (Uint64)(period * (double)freq);
        Uint64 now = SDL_GetPerformanceCounter();
        if (now < next) {
            double ms = (double)(next - now) * 1000.0 / (double)freq;
            if (ms > 2.0) SDL_Delay((Uint32)(ms - 1.0));
            while (SDL_GetPerformanceCounter() < next) { /* spin */ }
        } else if (now - next > freq) {
            next = now;                  /* fell far behind; resync */
        }
    }

    g_wav_active = 0;
    if (g_wav) { SDL_FreeWAV(g_wav); g_wav = NULL; }
    free(mjpeg);
    fprintf(stderr, "[fmv] %s %s\n", base, quit ? "skipped" : "finished");
    return quit;
}
