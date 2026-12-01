/* host_video.c -- SDL2 + OpenGL host surface for the PsyQ shim.
 *
 * Milestone 1: opens a window, runs the event/present loop, maps input.
 * It does NOT yet rasterise PSX primitives (milestone 3) -- it only clears
 * to a background colour so you can confirm the loop and timing are alive.
 */
#include "host_video.h"
/* The game keeps its own console-style main() (source/MAIN.C); we do not let
 * SDL redirect it to SDL_main / WinMain, so handle SDL's main hand-off here. */
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <SDL_opengl.h>
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <execinfo.h>
#  include <unistd.h>
#  include <sys/mman.h>
#endif

/* The PSX runs entirely from writable RAM, so the game freely writes into what
 * the C compiler puts in read-only .rodata (e.g. string literals it edits in
 * place). On the host those pages are read-only and such writes fault. Emulate
 * the console by making the process's read-only data pages writable at startup. */
#if defined(_WIN32)
__attribute__((constructor)) static void port_unprotect_rodata(void)
{
    /* Walk the committed regions and flip read-only data to read/write.
     * Code (PAGE_EXECUTE_*) is left alone. */
    SYSTEM_INFO si; GetSystemInfo(&si);
    unsigned char *p = (unsigned char *)si.lpMinimumApplicationAddress;
    unsigned char *end = (unsigned char *)si.lpMaximumApplicationAddress;
    MEMORY_BASIC_INFORMATION mbi;
    while (p < end && VirtualQuery(p, &mbi, sizeof mbi) == sizeof mbi) {
        if (mbi.State == MEM_COMMIT &&
            (mbi.Protect == PAGE_READONLY || mbi.Protect == PAGE_NOACCESS)) {
            DWORD old;
            VirtualProtect(mbi.BaseAddress, mbi.RegionSize, PAGE_READWRITE, &old); /* best effort */
        }
        p = (unsigned char *)mbi.BaseAddress + mbi.RegionSize;
        if (mbi.RegionSize == 0) break;
    }
}
#else
__attribute__((constructor)) static void port_unprotect_rodata(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long a, b; char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &a, &b, perms) == 3 &&
            perms[0] == 'r' && perms[1] == '-' && perms[2] == '-')
            mprotect((void*)a, b - a, PROT_READ | PROT_WRITE);  /* best effort */
    }
    fclose(f);
}
#endif

/* Temporary crash diagnostics: print a backtrace on SIGSEGV so we can see
 * where the stubbed runtime first falls over. Auto-installed at startup. */
static void port_segv(int sig)
{
    fprintf(stderr, "\n[host] caught signal %d; backtrace:\n", sig);
#if defined(_WIN32)
    void *bt[32];
    USHORT n = CaptureStackBackTrace(0, 32, bt, NULL);
    for (USHORT i = 0; i < n; i++) fprintf(stderr, "  %p\n", bt[i]);
#else
    void *bt[32];
    int n = backtrace(bt, 32);
    backtrace_symbols_fd(bt, n, 2);
#endif
    _exit(139);
}
__attribute__((constructor)) static void port_install_segv(void)
{
    setvbuf(stderr, NULL, _IONBF, 0);   /* unbuffered: debug survives _exit */
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGSEGV, port_segv);
#if !defined(_WIN32)
    signal(SIGBUS, port_segv);
    signal(SIGALRM, port_segv);   /* watchdog: dump where we are after N sec */
    if (getenv("PORT_WATCHDOG")) alarm((unsigned)atoi(getenv("PORT_WATCHDOG")));
#endif
}

/* Host debug printf usable from game TUs whose -include stdio.h resolves to the
 * PsyQ stub (no stderr/fprintf). Declared there as `extern void port_dbgf(...)`. */
#include <stdarg.h>
void port_dbgf(const char *fmt, ...)
{
    va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a);
}

/* On a hybrid laptop (AMD iGPU + NVIDIA dGPU), ask the driver to run us on the
 * high-performance discrete GPU. Exporting these symbols is the documented way
 * for NVIDIA Optimus / AMD PowerXpress to pick the dGPU for this process. */
#if defined(_WIN32)
__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
#endif

static SDL_Window   *g_win;
static SDL_GLContext g_gl;
static SDL_GameController *g_pad;
static int  g_refresh_hz = 60;
static int  g_fps_override = 0;    /* PORT_FPS / F1 toggle overrides SetVideoMode */
static int  g_logical_w = 320, g_logical_h = 240;
static unsigned char g_cr = 0, g_cg = 0, g_cb = 0;
static Uint64 g_last_present;      /* perf-counter ticks */
static unsigned long g_pad_bits;
static int    g_msaa = 0;              /* MSAA sample count actually obtained */
static GLenum g_tex_filter = GL_NEAREST; /* GL_NEAREST or GL_LINEAR (PORT_FILTER) */

#ifndef GL_MULTISAMPLE
#define GL_MULTISAMPLE 0x809D
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

extern void host_xa_update(void);     /* port_xa.c: pump the music stream */

/* ===================================================================
 * GPU upscaler / sharpener (FidelityFX-CAS class).
 *
 * This is the architecturally-correct stand-in for DLSS on an OpenGL
 * primitive renderer: render the scene into an offscreen framebuffer at an
 * internal resolution, then reconstruct to the window with a contrast-
 * adaptive sharpening pass. It is a *spatial* upscaler (single frame, no
 * motion vectors or depth) -- unlike DLSS it needs no DX12/Vulkan device and
 * no per-pixel motion vectors, which this 2D-ortho PSX compositor cannot
 * provide. PORT_RENDER_SCALE sets the internal ratio (DLSS-style modes), and
 * PORT_SHARPEN the sharpening amount. Loaded via SDL_GL_GetProcAddress so it
 * works on Windows (opengl32 exposes only GL 1.1 directly).
 * =================================================================== */
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER            0x8D40
#define GL_COLOR_ATTACHMENT0      0x8CE0
#define GL_FRAMEBUFFER_COMPLETE   0x8CD5
#define GL_FRAGMENT_SHADER        0x8B30
#define GL_VERTEX_SHADER          0x8B31
#define GL_COMPILE_STATUS         0x8B81
#define GL_LINK_STATUS            0x8B82
#endif
#ifndef GL_VERTEX_SHADER
#define GL_VERTEX_SHADER          0x8B31
#endif
#ifndef GL_ARRAY_BUFFER
#define GL_ARRAY_BUFFER           0x8892
#define GL_STATIC_DRAW            0x88E4
#endif
#ifndef GL_TRIANGLE_STRIP
#define GL_TRIANGLE_STRIP         0x0005
#endif
#ifndef GL_ALL_ATTRIB_BITS
#define GL_ALL_ATTRIB_BITS        0x000FFFFF
#endif
#ifndef GL_CLIENT_ALL_ATTRIB_BITS
#define GL_CLIENT_ALL_ATTRIB_BITS 0xFFFFFFFF
#endif
#ifndef GL_FUNC_ADD
#define GL_FUNC_ADD               0x8006
#define GL_FUNC_REVERSE_SUBTRACT  0x800B
#endif
typedef void (APIENTRY *PFNBEQ)(GLenum);
static PFNBEQ p_up_blendeq;
typedef long GLsizeiptr_t;   /* pointer-sized (4 bytes on i686) */
typedef char GLchar;
/* On Windows i686 GL entry points are __stdcall (APIENTRY). Calling them through
 * a cdecl pointer corrupts the stack, so every loaded pointer must be APIENTRY. */
typedef void (APIENTRY *PFNGENFB)(GLsizei, GLuint*);
typedef void (APIENTRY *PFNBINDFB)(GLenum, GLuint);
typedef void (APIENTRY *PFNFBTEX)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (APIENTRY *PFNCHKFB)(GLenum);
typedef GLuint (*PFNCREATESH)(GLenum);
typedef void (*PFNSHSRC)(GLuint, GLsizei, const GLchar* const*, const GLint*);
typedef void (*PFNCOMPSH)(GLuint);
typedef void (*PFNGETSHIV)(GLuint, GLenum, GLint*);
typedef void (*PFNGETSHLOG)(GLuint, GLsizei, GLsizei*, GLchar*);
typedef GLuint (*PFNCREATEPROG)(void);
typedef void (*PFNATTACH)(GLuint, GLuint);
typedef void (*PFNLINK)(GLuint);
typedef void (*PFNGETPROGIV)(GLuint, GLenum, GLint*);
typedef void (*PFNUSEPROG)(GLuint);
typedef GLint (*PFNGETUNIF)(GLuint, const GLchar*);
typedef void (*PFNUNIF1I)(GLint, GLint);
typedef void (*PFNUNIF1F)(GLint, GLfloat);
typedef void (*PFNUNIF2F)(GLint, GLfloat, GLfloat);
typedef void (*PFNGENBUF)(GLsizei, GLuint*);
typedef void (*PFNBINDBUF)(GLenum, GLuint);
typedef void (*PFNBUFDATA)(GLenum, GLsizeiptr_t, const void*, GLenum);
typedef void (*PFNVAP)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
typedef void (*PFNENVAA)(GLuint);
typedef void (*PFNBINDATTR)(GLuint, GLuint, const GLchar*);
static PFNGENFB     p_glGenFramebuffers;
static PFNBINDFB    p_glBindFramebuffer;
static PFNFBTEX     p_glFramebufferTexture2D;
static PFNCHKFB     p_glCheckFramebufferStatus;
static PFNCREATESH  p_glCreateShader;
static PFNSHSRC     p_glShaderSource;
static PFNCOMPSH    p_glCompileShader;
static PFNGETSHIV   p_glGetShaderiv;
static PFNGETSHLOG  p_glGetShaderInfoLog;
static PFNCREATEPROG p_glCreateProgram;
static PFNATTACH    p_glAttachShader;
static PFNLINK      p_glLinkProgram;
static PFNGETPROGIV p_glGetProgramiv;
static PFNUSEPROG   p_glUseProgram;
static PFNGETUNIF   p_glGetUniformLocation;
static PFNUNIF1I    p_glUniform1i;
static PFNUNIF1F    p_glUniform1f;
static PFNUNIF2F    p_glUniform2f;
static PFNGENBUF    p_glGenBuffers;
static PFNBINDBUF   p_glBindBuffer;
static PFNBUFDATA   p_glBufferData;
static PFNVAP       p_glVertexAttribPointer;
static PFNENVAA     p_glEnableVertexAttribArray;
static PFNENVAA     p_glDisableVertexAttribArray;
static PFNBINDATTR  p_glBindAttribLocation;

static int    g_up_enabled;          /* upscaler active this session */
static GLuint g_up_fbo, g_up_tex, g_up_prog, g_up_vbo;
static GLint  g_up_u_texel, g_up_u_sharp;
static int    g_up_rw, g_up_rh;      /* internal render resolution */
static int    g_up_ww, g_up_wh;      /* window (output) resolution */
static float  g_up_sharp = 0.4f;     /* unsharp amount; PORT_SHARPEN overrides */

static const char *k_cas_vs =
"void main(){\n"
"  gl_Position = gl_Vertex;\n"              /* quad already in NDC (-1..1) */
"  gl_TexCoord[0] = gl_MultiTexCoord0;\n"
"}\n";

static const char *k_cas_fs =
"uniform sampler2D tex;\n"
"uniform vec2 texel;\n"
"uniform float sharp;\n"
"void main(){\n"
"  vec2 uv = gl_TexCoord[0].xy;\n"
"  vec3 c = texture2D(tex, uv).rgb;\n"
"  vec3 n = texture2D(tex, uv+vec2(0.0,-texel.y)).rgb;\n"
"  vec3 s = texture2D(tex, uv+vec2(0.0, texel.y)).rgb;\n"
"  vec3 e = texture2D(tex, uv+vec2( texel.x,0.0)).rgb;\n"
"  vec3 w = texture2D(tex, uv+vec2(-texel.x,0.0)).rgb;\n"
"  vec3 mn = min(c,min(min(n,s),min(e,w)));\n"
"  vec3 mx = max(c,max(max(n,s),max(e,w)));\n"
"  vec3 amp = clamp(min(mn, 1.0-mx)/max(mx,1e-4), 0.0, 1.0);\n"
"  amp = sqrt(amp);\n"
"  float peak = -(0.125 + 0.2*sharp);\n"
"  vec3 wgt = amp*peak;\n"
"  vec3 res = (c + (n+s+e+w)*wgt) / (1.0 + 4.0*wgt);\n"
"  gl_FragColor = vec4(clamp(res,0.0,1.0), 1.0);\n"
"}\n";

static void *up_proc(const char *n) { return SDL_GL_GetProcAddress(n); }

static int up_load_gl(void) {
    p_glGenFramebuffers        = (PFNGENFB)up_proc("glGenFramebuffers");
    p_glBindFramebuffer        = (PFNBINDFB)up_proc("glBindFramebuffer");
    p_glFramebufferTexture2D   = (PFNFBTEX)up_proc("glFramebufferTexture2D");
    p_glCheckFramebufferStatus = (PFNCHKFB)up_proc("glCheckFramebufferStatus");
    p_glCreateShader   = (PFNCREATESH)up_proc("glCreateShader");
    p_glShaderSource   = (PFNSHSRC)up_proc("glShaderSource");
    p_glCompileShader  = (PFNCOMPSH)up_proc("glCompileShader");
    p_glGetShaderiv    = (PFNGETSHIV)up_proc("glGetShaderiv");
    p_glGetShaderInfoLog = (PFNGETSHLOG)up_proc("glGetShaderInfoLog");
    p_glCreateProgram  = (PFNCREATEPROG)up_proc("glCreateProgram");
    p_glAttachShader   = (PFNATTACH)up_proc("glAttachShader");
    p_glLinkProgram    = (PFNLINK)up_proc("glLinkProgram");
    p_glGetProgramiv   = (PFNGETPROGIV)up_proc("glGetProgramiv");
    p_glUseProgram     = (PFNUSEPROG)up_proc("glUseProgram");
    p_glGetUniformLocation = (PFNGETUNIF)up_proc("glGetUniformLocation");
    p_glUniform1i      = (PFNUNIF1I)up_proc("glUniform1i");
    p_glUniform1f      = (PFNUNIF1F)up_proc("glUniform1f");
    p_glUniform2f      = (PFNUNIF2F)up_proc("glUniform2f");
    p_glGenBuffers     = (PFNGENBUF)up_proc("glGenBuffers");
    p_glBindBuffer     = (PFNBINDBUF)up_proc("glBindBuffer");
    p_glBufferData     = (PFNBUFDATA)up_proc("glBufferData");
    p_glVertexAttribPointer      = (PFNVAP)up_proc("glVertexAttribPointer");
    p_glEnableVertexAttribArray  = (PFNENVAA)up_proc("glEnableVertexAttribArray");
    p_glDisableVertexAttribArray = (PFNENVAA)up_proc("glDisableVertexAttribArray");
    p_glBindAttribLocation       = (PFNBINDATTR)up_proc("glBindAttribLocation");
    p_up_blendeq                 = (PFNBEQ)up_proc("glBlendEquation");
    /* The runtime path is fixed-function; we only need framebuffer objects and
     * glBlendEquation (for the unsharp subtract pass). */
    return p_glGenFramebuffers && p_glBindFramebuffer && p_glFramebufferTexture2D &&
           p_glCheckFramebufferStatus && p_up_blendeq;
}

/* Build the offscreen target + CAS program. render_scale is the internal ratio
 * relative to the logical PSX resolution; window_w/h is the output size. */
static void up_init(int logical_w, int logical_h, int window_w, int window_h) {
    if (getenv("PORT_UPSCALE") && atoi(getenv("PORT_UPSCALE")) == 0) return;  /* off */
    if (!up_load_gl()) { fprintf(stderr, "[upscale] GL2 entry points missing; disabled\n"); return; }
    fprintf(stderr, "[upscale] GL vendor=%s\n          renderer=%s\n          version=%s\n          glsl=%s\n",
            (const char*)glGetString(0x1F00), (const char*)glGetString(0x1F01),
            (const char*)glGetString(0x1F02), (const char*)glGetString(0x8B8C));
    double rscale = getenv("PORT_RENDER_SCALE") ? atof(getenv("PORT_RENDER_SCALE")) : 0.0;
    if (rscale <= 0.0) {                         /* default: internal == window */
        g_up_rw = window_w; g_up_rh = window_h;
    } else {
        g_up_rw = (int)(logical_w * rscale + 0.5);
        g_up_rh = (int)(logical_h * rscale + 0.5);
    }
    if (g_up_rw < logical_w) g_up_rw = logical_w;
    if (g_up_rh < logical_h) g_up_rh = logical_h;
    g_up_ww = window_w; g_up_wh = window_h;
    if (getenv("PORT_SHARPEN")) g_up_sharp = (float)atof(getenv("PORT_SHARPEN"));

    glGenTextures(1, &g_up_tex);
    glBindTexture(GL_TEXTURE_2D, g_up_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_up_rw, g_up_rh, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);

    p_glGenFramebuffers(1, &g_up_fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, g_up_fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_up_tex, 0);
    if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[upscale] incomplete FBO; disabled\n");
        p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return;
    }
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);

    g_up_enabled = 1;
    fprintf(stderr, "[upscale] on: internal %dx%d -> window %dx%d, sharpen %.2f (CAS-style unsharp)\n",
            g_up_rw, g_up_rh, g_up_ww, g_up_wh, g_up_sharp);
}

/* Bind the offscreen target for scene drawing (called at frame start). */
static void up_begin_frame(void) {
    if (!g_up_enabled) return;
    p_glBindFramebuffer(GL_FRAMEBUFFER, g_up_fbo);
}
/* One fullscreen quad with a UV shift (ox,oy) and vertex colour. Immediate mode
 * -- the same path the game and the engine use, which this GL driver is happy
 * with (a GLSL program in this spot corrupts the next frame's immediate-mode
 * draw on both the AMD and NVIDIA drivers here). */
static void up_draw_quad(float ox, float oy, float c) {
    glColor3f(c, c, c);
    glBegin(GL_QUADS);
        glTexCoord2f(0+ox, 0+oy); glVertex2f(-1,-1);
        glTexCoord2f(1+ox, 0+oy); glVertex2f( 1,-1);
        glTexCoord2f(1+ox, 1+oy); glVertex2f( 1, 1);
        glTexCoord2f(0+ox, 1+oy); glVertex2f(-1, 1);
    glEnd();
}

/* Resolve the offscreen scene to the window: bilinear upscale + a fixed-function
 * unsharp-mask sharpen (a CAS-style reconstruction done with blend passes rather
 * than a shader). Result ~ centre*(1+4k) - (N+S+E+W)*k, clamped by the buffer. */
static void up_resolve(void) {
    if (!g_up_enabled) return;
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, g_up_ww, g_up_wh);
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);  glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glDisable(GL_ALPHA_TEST);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, g_up_tex);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

    float k  = 0.25f * g_up_sharp;                 /* per-neighbour sharpen weight */
    float tx = 1.0f / (float)g_up_rw, ty = 1.0f / (float)g_up_rh;

    glDisable(GL_BLEND);
    up_draw_quad(0, 0, 1.0f);                       /* base: bilinear upscale copy */

    if (k > 0.001f && p_up_blendeq) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE);
        p_up_blendeq(GL_FUNC_ADD);                  /* boost centre by 4k */
        up_draw_quad(0, 0, k); up_draw_quad(0, 0, k);
        up_draw_quad(0, 0, k); up_draw_quad(0, 0, k);
        p_up_blendeq(GL_FUNC_REVERSE_SUBTRACT);     /* subtract the 4 neighbours */
        up_draw_quad( tx, 0, k); up_draw_quad(-tx, 0, k);
        up_draw_quad(0,  ty, k); up_draw_quad(0, -ty, k);
        p_up_blendeq(GL_FUNC_ADD);                  /* leave ADD as resting state */
        glDisable(GL_BLEND);
    }
    glColor3f(1, 1, 1);
}

int hostVideoInit(int w, int h)
{
    if (g_win) return 0; /* already up */
    g_logical_w = w; g_logical_h = h;
    if (getenv("PORT_FPS")) { g_refresh_hz = atoi(getenv("PORT_FPS")); g_fps_override = 1; }

    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");  /* keep our watchdog/segv handlers */
    /* DualShock 4 / DualSense: enable SDL's HIDAPI PS controller drivers so the
     * pad is recognised over USB and Bluetooth with correct button mapping. */
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "1");
    SDL_SetMainReady();   /* we use SDL_MAIN_HANDLED; the game owns main() */
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        fprintf(stderr, "[host] SDL_Init failed: %s\n", SDL_GetError());
        return -1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    /* Render the low-res PSX scene at a higher internal resolution: a larger
     * drawable supersamples the geometry (GL rasterises at window resolution,
     * the ortho stays in logical PSX coords). PORT_SCALE sets the multiplier. */
    int scale = 3;
    if (getenv("PORT_SCALE")) { scale = atoi(getenv("PORT_SCALE")); if (scale < 1) scale = 1; }

    /* MSAA smooths the low-poly polygon edges. PORT_MSAA = sample count (0 off).
     * Request it, and fall back cleanly if the driver won't give that many. */
    g_msaa = getenv("PORT_MSAA") ? atoi(getenv("PORT_MSAA")) : 4;
    if (g_msaa < 0) g_msaa = 0;
    for (;;) {
        if (g_msaa > 0) {
            SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, 1);
            SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, g_msaa);
        } else {
            SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, 0);
            SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, 0);
        }
        g_win = SDL_CreateWindow("Frogger (PC port)",
                                 SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                 w * scale, h * scale, SDL_WINDOW_OPENGL);
        if (g_win) g_gl = SDL_GL_CreateContext(g_win);
        if (g_win && g_gl) break;
        if (g_gl) { SDL_GL_DeleteContext(g_gl); g_gl = NULL; }
        if (g_win) { SDL_DestroyWindow(g_win); g_win = NULL; }
        if (g_msaa > 0) {           /* retry at a lower sample count, then off */
            g_msaa = (g_msaa > 2) ? g_msaa / 2 : 0;
            continue;
        }
        fprintf(stderr, "[host] window/GL context failed: %s\n", SDL_GetError());
        return -1;
    }
    SDL_GL_SetSwapInterval(0); /* don't block on vblank; frame cap paces us */

    /* Texture filtering: PORT_FILTER=nearest keeps the crunchy PSX look;
     * default is bilinear, which softens the low-res textures when scaled up. */
    {
        const char *fl = getenv("PORT_FILTER");
        g_tex_filter = (fl && strcmp(fl, "nearest") == 0) ? GL_NEAREST : GL_LINEAR;
    }
    fprintf(stderr, "[host] render: %dx%d (scale %d), MSAA x%d, filter %s\n",
            w * scale, h * scale, scale, g_msaa,
            g_tex_filter == GL_LINEAR ? "linear" : "nearest");

    /* GPU upscaler / sharpener (CAS). Window size is the output; the internal
     * render target may be smaller (PORT_RENDER_SCALE) for DLSS-style modes. */
    {
        int dw = 0, dh = 0; SDL_GL_GetDrawableSize(g_win, &dw, &dh);
        up_init(w, h, dw, dh);
    }

    /* "All controllers": SDL ships built-in mappings + HIDAPI for the common
     * pads, and the community gamecontrollerdb.txt (bundled beside the exe, or
     * pointed to by $SDL_GAMECONTROLLERCONFIG_FILE) adds the long tail of
     * third-party and retro-style pads. Load it if present. */
    {
        const char *db = getenv("SDL_GAMECONTROLLERCONFIG_FILE");
        int added = SDL_GameControllerAddMappingsFromFile(db ? db : "gamecontrollerdb.txt");
        if (added > 0)
            fprintf(stderr, "[host] loaded %d controller mappings from %s\n",
                    added, db ? db : "gamecontrollerdb.txt");
    }

    for (int i = 0; i < SDL_NumJoysticks(); ++i) {
        if (SDL_IsGameController(i)) {
            g_pad = SDL_GameControllerOpen(i);
            if (g_pad) {
                fprintf(stderr, "[host] controller: %s\n",
                        SDL_GameControllerName(g_pad));
                break;
            }
        }
    }
    g_last_present = SDL_GetPerformanceCounter();
    fprintf(stderr, "[host] video up: %dx%d logical\n", w, h);
    return 0;
}

void hostVideoShutdown(void)
{
    if (g_pad) SDL_GameControllerClose(g_pad);
    if (g_gl)  SDL_GL_DeleteContext(g_gl);
    if (g_win) SDL_DestroyWindow(g_win);
    SDL_Quit();
    g_win = NULL; g_gl = NULL; g_pad = NULL;
}

void hostVideoSetRefresh(int hz) { if (hz > 0 && !g_fps_override) g_refresh_hz = hz; }
void hostVideoSetClear(unsigned char r, unsigned char g, unsigned char b)
{ g_cr = r; g_cg = g; g_cb = b; }

/* Standard PSX digital-pad bit layout (active-high here; the pad buffer stores
 * ~bits, active-low). bit3=Start bit0=Select; dpad 4-7; face 12-15; L/R 8-11. */
#define PB_SELECT 0x0001
#define PB_START  0x0008
#define PB_UP     0x0010
#define PB_RIGHT  0x0020
#define PB_DOWN   0x0040
#define PB_LEFT   0x0080
#define PB_L2     0x0100
#define PB_R2     0x0200
#define PB_L1     0x0400
#define PB_R1     0x0800
#define PB_TRI    0x1000
#define PB_CIRCLE 0x2000
#define PB_CROSS  0x4000
#define PB_SQUARE 0x8000

static unsigned long keyboard_bits(void)
{
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    unsigned long b = 0;
    if (k[SDL_SCANCODE_UP])     b |= PB_UP;
    if (k[SDL_SCANCODE_DOWN])   b |= PB_DOWN;
    if (k[SDL_SCANCODE_LEFT])   b |= PB_LEFT;
    if (k[SDL_SCANCODE_RIGHT])  b |= PB_RIGHT;
    if (k[SDL_SCANCODE_RETURN]) b |= PB_START;
    if (k[SDL_SCANCODE_RSHIFT]) b |= PB_SELECT;
    if (k[SDL_SCANCODE_X])      b |= PB_CROSS;
    if (k[SDL_SCANCODE_C])      b |= PB_CIRCLE;
    if (k[SDL_SCANCODE_Z])      b |= PB_SQUARE;
    if (k[SDL_SCANCODE_S])      b |= PB_TRI;
    return b;
}

static unsigned long controller_bits(void)
{
    if (!g_pad) return 0;
    SDL_GameController *c = g_pad;
    unsigned long b = 0;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_UP))    b |= PB_UP;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_DOWN))  b |= PB_DOWN;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_LEFT))  b |= PB_LEFT;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) b |= PB_RIGHT;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_START))      b |= PB_START;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK))       b |= PB_SELECT;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_A))          b |= PB_CROSS;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_B))          b |= PB_CIRCLE;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_X))          b |= PB_SQUARE;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_Y))          b |= PB_TRI;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  b |= PB_L1;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) b |= PB_R1;
    /* triggers (DS4 L2/R2 are axes) */
    if (SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT)  > 8000) b |= PB_L2;
    if (SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000) b |= PB_R2;
    /* left analog stick -> D-pad (so stick works for movement) */
    { int ax = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
      int ay = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
      if (ax < -12000) b |= PB_LEFT; else if (ax > 12000) b |= PB_RIGHT;
      if (ay < -12000) b |= PB_UP;   else if (ay > 12000) b |= PB_DOWN; }
    return b;
}

int hostVideoPump(void)
{
    SDL_Event e;
    int running = 1;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) running = 0;
        else if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE) running = 0;
        else if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_F1) {
            /* cycle the frame-rate cap: 60 -> 120 -> uncapped -> 60 */
            g_fps_override = 1;
            g_refresh_hz = (g_refresh_hz == 60) ? 120 : (g_refresh_hz == 120) ? 0 : 60;
            fprintf(stderr, "[fps] cap = %s\n", g_refresh_hz ? (g_refresh_hz==120?"120":"60") : "uncapped");
        }
        else if (e.type == SDL_CONTROLLERDEVICEADDED && !g_pad)
            g_pad = SDL_GameControllerOpen(e.cdevice.which);
    }
    /* PSX pad bits are active-low in PadRead; the game inverts. We hand out
     * the pressed-bit set and invert in PadRead(). */
    unsigned long autob = 0;
    int tasbot = getenv("PORT_TASBOT") != NULL;   /* feedback TAS: real state-reading play */
    int auto_lvl = (getenv("PORT_TAS") || tasbot) ? 3 : (getenv("PORT_AUTO") ? atoi(getenv("PORT_AUTO")) : 0);
    if (auto_lvl > 0) {                  /* page-aware path into a level (TAS/auto) */
        extern int port_cur_page; static long pf = 0; pf++;
        static int last_page = -1, page_frames = 0;
        if (port_cur_page != last_page) { last_page = port_cur_page; page_frames = 0; }
        else page_frames++;
        /* Page ids (confirmed from TAS screenshots / telemetry):
         *   0x6 = "checking for memory cards" (boot, auto-advances)
         *   0x8 = title menu (START RACE / OPTIONS) -- Cross picks START RACE
         *   0xb = SELECT LEVEL -- Cross confirms the shown level -> gameplay
         *   0x15 = GameMainloop (actual gameplay)
         *   0x16 = LevelComplete -- Cross advances to the next level
         * Gameplay is ONLY 0x15; every other screen (menus, level-complete,
         * game-over, score tallies) is a "press to continue": tap Cross every
         * ~1.5s once it has settled, and Start every ~3s as a fallback. This
         * carries the run from one level into the next without stalling on the
         * level-complete screen. */
        int is_gameplay = (port_cur_page == 0x15);
        if (!is_gameplay && auto_lvl >= 2 && page_frames >= 40) {
            if ((page_frames % 90) < 3) autob |= PB_CROSS;
            if ((page_frames % 180) == 45) autob |= PB_START;
        }
        if (auto_lvl >= 3 && is_gameplay) {
            if (tasbot) {
                /* Feedback TAS: the game-side planner reads frog/grid/traffic
                 * state and returns the safe hop (or 0 to wait). */
                extern unsigned long TasbotInput(void);
                autob |= TasbotInput();
            } else {
                /* Blind PORT_TAS: gentle, spaced hops so the frog has a chance
                 * to clear a lane between traffic rather than hopping into it. */
                long ph = pf % 110;
                if (ph < 3)        autob |= PB_UP;
                else if (ph == 55) autob |= PB_UP;
                else if (ph == 85) { if ((pf / 110) & 1) autob |= PB_LEFT; else autob |= PB_RIGHT; }
            }
        }
    }
    g_pad_bits = controller_bits() | keyboard_bits() | autob;
    return running;
}

unsigned long hostInputRead(void) { return g_pad_bits; }

/* Telemetry sink for the game-side TAS bot (which can't reach stderr: its PSX
 * <stdio.h> declares none). tag points at a string literal in the game image. */
void hostTasLog(const char *tag, long a, long b, long c)
{
    if (getenv("PORT_TASBOT") && getenv("PORT_TASBOT_LOG"))
        fprintf(stderr, "[tasbot] %-6s a=%ld b=%ld c=%ld\n", tag, a, b, c);
}

/* Begin a frame: set up a 2D ortho matching the PSX screen (y-down) and clear.
 * Called from PutDrawEnv. Primitives are then drawn in painter's order. */
void hostVideoClear(unsigned char r, unsigned char g, unsigned char b)
{
    if (!g_win) return;
    int ww, hh;
    if (g_up_enabled) {                 /* draw the scene into the offscreen target */
        up_begin_frame();
        ww = g_up_rw; hh = g_up_rh;
    } else {
        SDL_GL_GetDrawableSize(g_win, &ww, &hh);
    }
    glViewport(0, 0, ww, hh);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, (double)g_logical_w, (double)g_logical_h, 0.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    if (g_msaa > 0) glEnable(GL_MULTISAMPLE);
    glClearColor(r / 255.0f, g / 255.0f, b / 255.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
}

/* ---- PSX VRAM texture sampling ----
 * Each (tpage,clut) combo is decoded from the emulated VRAM into a 256x256
 * RGBA GL texture and cached; the cache is dropped when VRAM changes. */
extern unsigned short port_vram[];
extern int            port_vram_gen;

typedef struct { int key; GLuint tex; } TexEntry;
#define TEX_CACHE_MAX 1024
static TexEntry g_texcache[TEX_CACHE_MAX];
static int      g_texcount;
static int      g_texgen = -1;

static unsigned vram_rgba(unsigned short c)  /* PSX 1555 (STP|B5|G5|R5) -> RGBA8 */
{
    if (c == 0) return 0;                     /* 0x0000 is fully transparent */
    unsigned r = (c & 0x1f) << 3;
    unsigned g = ((c >> 5) & 0x1f) << 3;
    unsigned b = ((c >> 10) & 0x1f) << 3;
    return r | (g << 8) | (b << 16) | (0xffu << 24);
}

static GLuint decode_texture(int tpage, int clut)
{
    int tp  = (tpage >> 7) & 3;               /* 0=4bit 1=8bit 2,3=16bit */
    int px  = (tpage & 0xf) * 64;             /* page base X (VRAM pixels) */
    int py  = ((tpage >> 4) & 1) * 256;       /* page base Y */
    int clx = (clut & 0x3f) * 16;             /* CLUT X */
    int cly = (clut >> 6) & 0x1ff;            /* CLUT Y */
    static unsigned rgba[256*256];
    int u, v;
    for (v = 0; v < 256; ++v) {
        unsigned short *row = &port_vram[((py+v) & 511) * 1024];
        for (u = 0; u < 256; ++u) {
            unsigned short texel, c;
            if (tp == 0) {                    /* 4-bit: 4 texels/word, CLUT16 */
                texel = row[(px + (u>>2)) & 1023];
                int idx = (texel >> ((u & 3) * 4)) & 0xf;
                c = port_vram[(cly & 511) * 1024 + ((clx + idx) & 1023)];
            } else if (tp == 1) {             /* 8-bit: 2 texels/word, CLUT256 */
                texel = row[(px + (u>>1)) & 1023];
                int idx = (texel >> ((u & 1) * 8)) & 0xff;
                c = port_vram[(cly & 511) * 1024 + ((clx + idx) & 1023)];
            } else {                          /* 16-bit direct */
                c = row[(px + u) & 1023];
            }
            rgba[v*256 + u] = vram_rgba(c);
        }
    }
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, g_tex_filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, g_tex_filter);
    /* Clamp so bilinear sampling never wraps a page edge into the next texel. */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    return tex;
}

static GLuint get_texture(int tpage, int clut)
{
    int key = ((tpage & 0x1ff) << 16) | (clut & 0xffff), i;
    if (g_texgen != port_vram_gen) {          /* VRAM changed: drop cache */
        for (i = 0; i < g_texcount; ++i) glDeleteTextures(1, &g_texcache[i].tex);
        g_texcount = 0; g_texgen = port_vram_gen;
    }
    for (i = 0; i < g_texcount; ++i) if (g_texcache[i].key == key) return g_texcache[i].tex;
    GLuint tex = decode_texture(tpage, clut);
    if (g_texcount < TEX_CACHE_MAX) { g_texcache[g_texcount].key = key; g_texcache[g_texcount].tex = tex; g_texcount++; }
    return tex;
}

/* PSX semi-transparency (ABR) via GL blending. The GL 1.4 core entry points
 * glBlendEquation and glBlendColor, and the FUNC_ADD / FUNC_REVERSE_SUBTRACT /
 * CONSTANT_ALPHA enums, may be absent from the legacy SDL_opengl.h header, so
 * resolve the functions at runtime and define the constants defensively. */
#ifndef GL_FUNC_ADD
#define GL_FUNC_ADD 0x8006
#endif
#ifndef GL_FUNC_REVERSE_SUBTRACT
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#endif
#ifndef GL_CONSTANT_ALPHA
#define GL_CONSTANT_ALPHA 0x8003
#endif
#ifndef GL_ONE_MINUS_CONSTANT_ALPHA
#define GL_ONE_MINUS_CONSTANT_ALPHA 0x8004
#endif
typedef void (APIENTRY *PFN_blendeq)(GLenum);
typedef void (APIENTRY *PFN_blendcol)(GLclampf, GLclampf, GLclampf, GLclampf);
static PFN_blendeq  p_blend_eq;
static PFN_blendcol p_blend_col;
static int          g_blend_loaded;

static void apply_blend(int blend)   /* blend = 0 opaque, else 1 + ABR(0..3) */
{
    if (!blend) { glDisable(GL_BLEND); return; }
    if (!g_blend_loaded) {
        p_blend_eq  = (PFN_blendeq) SDL_GL_GetProcAddress("glBlendEquation");
        p_blend_col = (PFN_blendcol)SDL_GL_GetProcAddress("glBlendColor");
        g_blend_loaded = 1;
    }
    glEnable(GL_BLEND);
    switch (blend - 1) {
    case 0:  /* 0.5*B + 0.5*F */
        if (p_blend_eq) p_blend_eq(GL_FUNC_ADD);
        if (p_blend_col) { p_blend_col(0,0,0,0.5f); glBlendFunc(GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA); }
        else glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        break;
    case 1:  /* B + F (additive) */
        if (p_blend_eq) p_blend_eq(GL_FUNC_ADD);
        glBlendFunc(GL_ONE, GL_ONE);
        break;
    case 2:  /* B - F (subtractive) */
        if (p_blend_eq) p_blend_eq(GL_FUNC_REVERSE_SUBTRACT);   /* dst - src */
        glBlendFunc(GL_ONE, GL_ONE);
        break;
    case 3:  /* B + 0.25*F */
        if (p_blend_eq) p_blend_eq(GL_FUNC_ADD);
        if (p_blend_col) { p_blend_col(0,0,0,0.25f); glBlendFunc(GL_CONSTANT_ALPHA, GL_ONE); }
        else glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        break;
    }
}

void hostVideoPoly(int n, const int *xy, const unsigned char *rgb,
                   const unsigned char *uv, int tpage, int clut, int blend)
{
    if (!g_win || (n != 3 && n != 4)) return;
    static const int tri3[] = {0,1,2};
    static const int quad[] = {0,1,2, 1,3,2};
    const int *idx = (n==3) ? tri3 : quad;
    int count = (n==3) ? 3 : 6, i;

    /* Near-plane artefact cull: a vertex at/just past the near plane projects to a
     * screen coord far outside the viewport (clamped near the short bound). GL then
     * clips the triangle, but a thin one leaves a long diagonal sliver across the
     * scene (the "bar of light"). The port does no near-plane triangle clipping, so
     * drop any poly with such an out-of-range vertex: a tiny missing background
     * sliver is invisible, the bar is not. Legit on-screen geometry never gets near
     * this bound (a few hundred px even when partly off-screen). PORT_NOCLIPCULL off. */
    if (!getenv("PORT_NOCLIPCULL")) {
        for (i = 0; i < n; ++i)
            if (xy[i*2] < -4096 || xy[i*2] > 4096 || xy[i*2+1] < -4096 || xy[i*2+1] > 4096)
                return;
    }

    if (uv) {
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, get_texture(tpage, clut));
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glEnable(GL_ALPHA_TEST);
        glAlphaFunc(GL_GREATER, 0.5f);        /* drop transparent (STP=0,c==0) texels */
    } else {
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_ALPHA_TEST);
    }
    apply_blend(blend);
    glBegin(GL_TRIANGLES);
    for (i = 0; i < count; ++i) {
        int v = idx[i];
        glColor3ub(rgb[v*3+0], rgb[v*3+1], rgb[v*3+2]);
        if (uv) glTexCoord2f((uv[v*2+0] + 0.5f) / 256.0f, (uv[v*2+1] + 0.5f) / 256.0f);
        glVertex2i(xy[v*2+0], xy[v*2+1]);
    }
    glEnd();
    if (blend) { glDisable(GL_BLEND); if (p_blend_eq) p_blend_eq(GL_FUNC_ADD); }  /* leave ADD as the resting equation */
}

extern int port_last_prims, port_cnt_sprt, port_cnt_tile, port_cnt_tpage, port_tap_ok;
int port_cur_page;
int port_map_active;   /* set by RenderMap each frame the level map is drawn */
/* PORT_LEVEL hook: >0 => GameMainloop refreshes the controller-present cache and
 * clears any spurious pause for this many frames, so the deterministic drop-in
 * is not auto-paused by the "controller unplugged" check (whose cache is
 * normally primed by the menu flow the hook skips). */
int port_hook_refresh_pads;
static void host_screenshot_path(const char *path)
{
    if (!path || !g_win) return;
    int ww, hh; SDL_GL_GetDrawableSize(g_win, &ww, &hh);
    unsigned char *px = (unsigned char*)malloc((size_t)ww*hh*3);
    if (!px) return;
    glReadPixels(0, 0, ww, hh, GL_RGB, GL_UNSIGNED_BYTE, px);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", ww, hh);
        /* GL origin is bottom-left; flip vertically */
        for (int y = hh-1; y >= 0; --y) fwrite(px + (size_t)y*ww*3, 1, (size_t)ww*3, f);
        fclose(f);
        fprintf(stderr, "[host] wrote screenshot %s (%dx%d)\n", path, ww, hh);
    }
    free(px);
}

static void host_screenshot(void)
{
    const char *path = getenv("PORT_SHOT"); if (!path) return;
    fprintf(stderr, "[host] prims=%d sprt=%d tile=%d tpage=%d  tap_init=%d page=0x%x\n",
            port_last_prims, port_cnt_sprt, port_cnt_tile, port_cnt_tpage, port_tap_ok, port_cur_page);
    host_screenshot_path(path);
}

/* TAS harness: log every distinct screen (page id) the game reaches and dump one
 * screenshot per screen, so a single scripted run documents the whole flow.
 * Called from hostVideoPresent after the frame is drawn. */
static void tas_capture(void)
{
    const char *dir = getenv("PORT_TAS");
    if (!dir) return;
    extern int port_cur_page;
    static int seen[64]; static int nseen = 0; static int cur = -999, settle = 0;
    /* Capture the first well-rendered frame of each distinct screen: wait for the
     * page to settle and for real content (>=100 prims, past any LOADING frame). */
    if (port_cur_page != cur) { cur = port_cur_page; settle = 0; }
    else settle++;
    if (settle < 4 || port_last_prims < 100) return;
    int dup = 0; for (int i = 0; i < nseen; i++) if (seen[i] == port_cur_page) dup = 1;
    if (dup || nseen >= 64) return;
    seen[nseen++] = port_cur_page;
    char path[512];
    snprintf(path, sizeof path, "%s/scene_%02d_page0x%x.ppm", dir, nseen, port_cur_page);
    fprintf(stderr, "[tas] scene %d: page 0x%x prims=%d sprt=%d -> %s\n",
            nseen, port_cur_page, port_last_prims, port_cnt_sprt, path);
    host_screenshot_path(path);
}

void hostVideoPresent(void)
{
    if (!g_win) return;
    up_resolve();   /* upscale/sharpen the offscreen scene to the window (if enabled) */
    tas_capture();  /* TAS harness: one screenshot per distinct screen reached */
    /* PORT_SHOT_EVERY=N with PORT_SHOT_DIR=<dir>: dump a numbered PPM every N
     * presented frames, so a single run yields a time-lapse of the bot playing. */
    if (getenv("PORT_SHOT_EVERY") && getenv("PORT_SHOT_DIR")) {
        static long fc = 0; static int idx = 0;
        int every = atoi(getenv("PORT_SHOT_EVERY")); if (every < 1) every = 60;
        if ((fc++ % every) == 0) {
            char path[512];
            snprintf(path, sizeof path, "%s/shot_%03d.ppm", getenv("PORT_SHOT_DIR"), idx++);
            host_screenshot_path(path);
        }
    }
    { static long fc=0; long want = getenv("PORT_SHOT_FRAME")?atol(getenv("PORT_SHOT_FRAME")):180;
      if (++fc == want) host_screenshot(); }
    /* PORT_SHOT_ON_PRIMS=N: capture the first frame whose OT drew > N prims */
    if (getenv("PORT_SHOT_ON_PRIMS")) { static int done=0;
      if (!done && port_last_prims > atoi(getenv("PORT_SHOT_ON_PRIMS"))) { host_screenshot(); done=1; } }
    /* PORT_SHOT_ON_MAP=N: capture the Nth frame in which the level map was drawn
     * (skip early frames to get past LOADING; default 1). */
    if (getenv("PORT_SHOT_ON_MAP")) { static int done=0; static int mapframes=0;
      int want = atoi(getenv("PORT_SHOT_ON_MAP")); if (want < 1) want = 1;
      if (port_map_active) mapframes++;
      if (!done && mapframes >= want) { host_screenshot(); done=1; } }
    port_map_active = 0;
    /* PORT_SHOT_PAGE=0xNN: capture a frame on that option-page with >200 prims.
     * PORT_SHOT_PAGE_SKIP=N skips the first N matching frames (lets the intro
     * camera swoop settle before capturing). */
    if (getenv("PORT_SHOT_PAGE")) { static int done=0, seen=0;
      int want = (int)strtol(getenv("PORT_SHOT_PAGE"), 0, 0);
      int skip = getenv("PORT_SHOT_PAGE_SKIP") ? atoi(getenv("PORT_SHOT_PAGE_SKIP")) : 0;
      int minp = getenv("PORT_SHOT_PAGE_MIN") ? atoi(getenv("PORT_SHOT_PAGE_MIN")) : 200;
      if (!done && port_cur_page == want && port_last_prims > minp) {
          if (seen++ >= skip) { host_screenshot(); done=1; } } }
    /* PORT_PAGE_SHOW: log the option-page id + prim count whenever it changes */
    if (getenv("PORT_PAGE_SHOW")) { static int last = -999;
        if (port_cur_page != last) {
            fprintf(stderr, "[page] 0x%x (prims=%d sprt=%d)\n", port_cur_page, port_last_prims, port_cnt_sprt);
            last = port_cur_page;
        }
    }
    /* PORT_SHOT_ON_SPRITE=N: capture the first frame drawing > N sprites */
    if (getenv("PORT_SHOT_ON_SPRITE")) { static int done=0;
      int thr = atoi(getenv("PORT_SHOT_ON_SPRITE"));
      if (!done && port_cnt_sprt > thr) { host_screenshot(); done=1; } }
    SDL_GL_SwapWindow(g_win);          /* present; frame was cleared by PutDrawEnv */

    host_xa_update();                  /* top up CD-XA music stream (main thread) */

    /* Precise fixed-schedule pacer. This game steps one logic frame per present,
     * so its speed IS the present rate: it must be paced to exactly the target
     * Hz (NOT the display's refresh -- a 120/144 Hz panel would overspeed it).
     * Advance a fixed deadline by one period each frame (no drift), sleep to
     * ~1.2 ms before it, then spin the remainder for sub-ms accuracy. */
    Uint64 freq = SDL_GetPerformanceFrequency();
    static Uint64 g_next_present;
    if (g_refresh_hz > 0) {            /* cap to target; 0 = uncapped */
        Uint64 period = (freq + (Uint64)g_refresh_hz / 2) / (Uint64)g_refresh_hz; /* rounded */
        Uint64 now = SDL_GetPerformanceCounter();
        if (g_next_present == 0) g_next_present = now;
        g_next_present += period;
        if (now + period * 4 < g_next_present) g_next_present = now + period; /* clock jumped */
        if (now < g_next_present) {
            double remain_ms = (double)(g_next_present - now) * 1000.0 / (double)freq;
            if (remain_ms > 2.0) SDL_Delay((Uint32)(remain_ms - 1.2));
            while (SDL_GetPerformanceCounter() < g_next_present) { /* spin to the exact tick */ }
        } else if (now - g_next_present > period * 4) {
            g_next_present = now;      /* fell far behind (hitch); resync, don't catch up fast */
        }
    } else {
        g_next_present = 0;            /* uncapped: reset schedule for when a cap returns */
    }
    g_last_present = SDL_GetPerformanceCounter();

    /* optional actual-fps readout (PORT_FPS_SHOW=1) */
    if (getenv("PORT_FPS_SHOW")) {
        static Uint64 t0; static int fr;
        if (!t0) t0 = SDL_GetPerformanceCounter();
        if (++fr >= 120) {
            double dt = (double)(SDL_GetPerformanceCounter() - t0) / freq;
            fprintf(stderr, "[fps] %.1f (cap %d)\n", fr/dt, g_refresh_hz);
            fr = 0; t0 = SDL_GetPerformanceCounter();
        }
    }
}

/* ================= FMV display (port_fmv.c drives this) ================= */
static GLuint g_fmv_tex;

/* Upload an RGB frame and present it letterboxed to the window. */
void hostFmvDrawFrame(const unsigned char *rgb, int fw, int fh)
{
    if (!g_win || fw <= 0 || fh <= 0) return;
    if (g_up_enabled && p_glBindFramebuffer) p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    int ww, wh; SDL_GL_GetDrawableSize(g_win, &ww, &wh);
    glViewport(0, 0, ww, wh);
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glOrtho(0.0, (double)ww, (double)wh, 0.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_ALPHA_TEST);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    if (!g_fmv_tex) glGenTextures(1, &g_fmv_tex);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, g_fmv_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, fw, fh, 0, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glColor3f(1, 1, 1);
    /* letterbox: fit fw:fh inside ww:wh */
    double ia = (double)fw / fh, sa = (double)ww / wh;
    int dw, dh;
    if (ia > sa) { dw = ww; dh = (int)(ww / ia + 0.5); }
    else         { dh = wh; dw = (int)(wh * ia + 0.5); }
    int ox = (ww - dw) / 2, oy = (wh - dh) / 2;
    glBegin(GL_QUADS);
        glTexCoord2f(0, 0); glVertex2i(ox,      oy);
        glTexCoord2f(1, 0); glVertex2i(ox + dw, oy);
        glTexCoord2f(1, 1); glVertex2i(ox + dw, oy + dh);
        glTexCoord2f(0, 1); glVertex2i(ox,      oy + dh);
    glEnd();
    { static int fc = 0; fc++;
      if (getenv("PORT_FMV_SHOT") && fc == atoi(getenv("PORT_FMV_SHOT"))) host_screenshot(); }
    SDL_GL_SwapWindow(g_win);
}

/* Poll events during FMV; 0 = keep playing, 1 = skip, 2 = window closed. */
int hostFmvPumpQuit(void)
{
    SDL_Event e; int q = 0;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) q = 2;
        else if (e.type == SDL_KEYDOWN) {
            SDL_Scancode s = e.key.keysym.scancode;
            if (s == SDL_SCANCODE_RETURN || s == SDL_SCANCODE_X || s == SDL_SCANCODE_ESCAPE) q = 1;
        } else if (e.type == SDL_CONTROLLERBUTTONDOWN) {
            if (e.cbutton.button == SDL_CONTROLLER_BUTTON_START ||
                e.cbutton.button == SDL_CONTROLLER_BUTTON_A) q = 1;
        } else if (e.type == SDL_CONTROLLERDEVICEADDED && !g_pad) {
            g_pad = SDL_GameControllerOpen(e.cdevice.which);
        }
    }
    return q;
}
