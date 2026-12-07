#include "utils/glutil.h"
#include "utils/logger.h"
#include "utils/dialog.h"
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/stat.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>

#include <psp2/gxm.h>

extern SceGxmMultisampleMode vita_menu_msaa_mode(void);

extern unsigned char vglInitWithCustomThreshold(int legacy_pool_size, int width, int height, int ram_threshold,
                                                 int cdram_threshold, int phycont_threshold, int cdlg_threshold,
                                                 unsigned int msaa);
// SCE_KERNEL_MAX_MAIN_CDIALOG_MEM_SIZE (lib/vitagl/source/utils/mem_utils.h) -- the fixed
// size of the separate "common dialog" memory region on Vita. Passing this exact value as
// cdlg_threshold makes vitaGL reserve 0 bytes of it for itself (same as vglInitExtended's
// own hardcoded behavior), leaving it fully available for sceMsgDialog (see dialog.c).
#define VGL_CDLG_THRESHOLD 0x8C6000

static EGLDisplay display;
static EGLSurface surface;
static EGLContext context;

static int s_frame_counter = 0;
static unsigned int s_draw_calls_since_diag = 0;

#ifdef DUMP_COMPILED_SHADERS
// Defined further below, alongside the rest of the shader binary cache --
// forward-declared here so gl_init() (which calls it right after context
// creation) doesn't need the whole cache implementation moved above it.
static void shader_cache_init(void);
#endif

// "Enemigos invisibles" investigation: the periodic single-point-in-time
// snapshot in gl_log_render_diag only ever caught 2 texture IDs (910013,
// 560008) across the whole of log_082's combat section, even long after the
// troll's assets loaded successfully -- but a single sample per ~60 frames
// can easily always land between an enemy's draw calls and miss its texture
// entirely. This tracks every DISTINCT texture bound across an entire diag
// window instead of one instant, so a third ID either shows up somewhere in
// that window or genuinely never does.
//
// log_084 hit exactly 16/16 in every sampled window during real troll combat
// -- meaning player/UI/environment textures alone already fill the old cap,
// and track_seen_texture() silently stops recording once full (see below).
// That makes the earlier "16 distinct textures, consistent with the enemy
// being drawn" conclusion UNVERIFIED: we can't tell whether a 17th+ ID (the
// troll's own) was ever reached or was silently dropped. Raised the cap so a
// real answer is possible, and the cap-hit path below now says so explicitly
// instead of just under-reporting a stale-looking number.
#define MAX_TRACKED_TEXTURES 64
static GLuint s_seen_textures[MAX_TRACKED_TEXTURES];
// Program bound at the moment each s_seen_textures[i] was first seen this
// window -- log_088's [gl_shader_variant] lines identified specific programs
// using the shared shader template's AL/AT (separate AlphaSampler) variant,
// but gl_diag3's once-per-60-frames program=%d sample never once landed on
// one of them across the whole log, so it couldn't say whether an enemy's
// own texture is ever drawn by an alpha_map=1 program. Recording the program
// alongside each distinct texture (same per-draw hook, no extra sampling
// cadence) answers that directly instead of hoping a periodic snapshot gets
// lucky.
static GLint s_seen_texture_programs[MAX_TRACKED_TEXTURES];
static int s_seen_textures_count = 0;
// True at least once this diag window if a bound texture couldn't be
// recorded because s_seen_textures was already full -- distinguishes "we
// counted every distinct texture and it was exactly N" from "there were more
// than N and we stopped counting", which the old code couldn't tell apart.
static int s_seen_textures_overflowed = 0;

// "Enemigos invisibles" investigation: GL_Diffuse_L1_iPhone_FS/VS.glsl (the
// shared lit-character shader template, see shaders.pak) hardcodes vertex
// alpha to 1.0 and derives final alpha from the diffuse texture's own alpha
// channel UNLESS the engine compiles this template with AL/AT defined, in
// which case a SEPARATE AlphaSampler texture overwrites it instead. If
// monster materials use the AL/AT variant while the player's don't (or vice
// versa), and that second sampler isn't bound to a valid texture for
// whichever entities go through this path, GLES2's "sampling an unbound unit
// returns (0,0,0,0)" behavior would silently zero every affected fragment's
// alpha -- exactly the observed symptom. This tracks, per linked program,
// whether any of its attached shaders' source enabled AL/AT, purely to
// correlate against gl_diag3's periodic program=%d sample and the
// distinct-texture list during real monster combat -- log-only, changes
// nothing about what's actually compiled/linked/bound.
#define MAX_TRACKED_SHADERS 64
#define MAX_TRACKED_PROGRAMS 32
typedef struct { GLuint shader; int alpha_map; } TrackedShader;
static TrackedShader s_tracked_shaders[MAX_TRACKED_SHADERS];
static int s_tracked_shader_count = 0;
typedef struct { GLuint program; int alpha_map; int logged; } TrackedProgram;
static TrackedProgram s_tracked_programs[MAX_TRACKED_PROGRAMS];
static int s_tracked_program_count = 0;

// True if "#define AL" or "#define AT" appears active (not behind a "//"
// comment) anywhere in the source -- the shared template itself keeps these
// same tokens permanently commented out (e.g. "//#define AL") as
// documentation of its own #ifdef surface, so a naive substring search would
// false-positive on every single shader compiled from it. The engine injects
// the REAL, active define (as its own uncommented line, typically combined
// like "AL_LM") ahead of the template body when compiling a specific
// material permutation.
static int source_enables_alpha_map(const char *s) {
    static const char *needles[] = { "#define AL", "#define AT" };
    for (int n = 0; n < 2; n++) {
        const char *p = s;
        while ((p = strstr(p, needles[n])) != NULL) {
            int commented = (p - s >= 2) && p[-1] == '/' && p[-2] == '/';
            if (!commented) return 1;
            p += 1;
        }
    }
    return 0;
}

static void record_shader_variant(GLuint shader, GLsizei count, const GLchar *const *string) {
    if (s_tracked_shader_count >= MAX_TRACKED_SHADERS) return;
    int alpha_map = 0;
    for (GLsizei i = 0; i < count; i++) {
        if (string[i] && source_enables_alpha_map(string[i])) {
            alpha_map = 1;
            break;
        }
    }
    s_tracked_shaders[s_tracked_shader_count].shader = shader;
    s_tracked_shaders[s_tracked_shader_count].alpha_map = alpha_map;
    s_tracked_shader_count++;
}

static int shader_has_alpha_map(GLuint shader) {
    for (int i = 0; i < s_tracked_shader_count; i++) {
        if (s_tracked_shaders[i].shader == shader) {
            return s_tracked_shaders[i].alpha_map;
        }
    }
    return -1; // unknown -- not a shader we saw glShaderSource for
}

static TrackedProgram *find_or_track_program(GLuint program) {
    for (int i = 0; i < s_tracked_program_count; i++) {
        if (s_tracked_programs[i].program == program) {
            return &s_tracked_programs[i];
        }
    }
    if (s_tracked_program_count >= MAX_TRACKED_PROGRAMS) return NULL;
    TrackedProgram *p = &s_tracked_programs[s_tracked_program_count++];
    p->program = program;
    p->alpha_map = 0;
    p->logged = 0;
    return p;
}

// Real physical Vita screen -- shared by glViewport_soloader's letterbox
// math and (when DOWNSAMPLE_RENDER is on) the final upscale blit's target
// rect, so both always agree on where the letterboxed content actually is.
#define REAL_SCREEN_W 960
#define REAL_SCREEN_H 544

// Native PS Vita logical screen resolution (960x544)
#define LOGICAL_W 960
#define LOGICAL_H 640

static void compute_letterbox_rect(int *out_x, int *out_y, int *out_w, int *out_h) {
    *out_x = 0;
    *out_y = 0;
    *out_w = REAL_SCREEN_W;
    *out_h = REAL_SCREEN_H;
}

void glutil_get_render_target_size(int *out_w, int *out_h) {
#ifdef DOWNSAMPLE_RENDER
    if (out_w) *out_w = REAL_SCREEN_W * DS_NUM / DS_DEN;
    if (out_h) *out_h = REAL_SCREEN_H * DS_NUM / DS_DEN;
#else
    if (out_w) *out_w = REAL_SCREEN_W;
    if (out_h) *out_h = REAL_SCREEN_H;
#endif
}

int glutil_screen_touch_to_logical(int screen_x, int screen_y, int *out_x, int *out_y) {
    extern int g_aspect_original;
    if (screen_x < 0 || screen_x >= REAL_SCREEN_W || screen_y < 0 || screen_y >= REAL_SCREEN_H) {
        return 0;
    }
    if (g_aspect_original) {
        if (screen_x < 72 || screen_x >= 72 + 816) return 0;
        *out_x = (screen_x - 72) * LOGICAL_W / 816;
    } else {
        *out_x = screen_x * LOGICAL_W / REAL_SCREEN_W;
    }
    *out_y = screen_y * LOGICAL_H / REAL_SCREEN_H;
    return 1;
}

// NOTA: aca vivia todo el andamiaje del FBO offscreen + blit de upscale que
// implementaba DOWNSAMPLE_RENDER. Se elimino a favor de bajar directamente
// DISPLAY_WIDTH/HEIGHT en vglInitWithCustomThreshold() (ver gl_init()), que es
// el enfoque de Asphalt-5-Vita: el escalado lo hace el hardware de display de
// la Vita, y el framebuffer por defecto conserva su depth y su stencil, que es
// justo lo que le faltaba al FBO y dejaba a toda la UI de GameSWF sin dibujar.

void gl_preload() {
    // Nothing required for PVR_PSP2
}

void gl_init() {
    // gl_init() and eglInitialize() call each other unconditionally (eglInitialize's
    // body just does gl_init(); gl_init() itself calls eglInitialize(display,...) to
    // finish EGL setup). That mutual recursion was harmless under the old PVR_PSP2
    // path (PVRSRVInitializeAppHint/CreateVirtualAppHint are cheap/idempotent), but
    // vglInitExtended() is NOT safe to call more than once -- calling it again while
    // the first sceGxm context/display queue is still alive is exactly what produced
    // a build that never got past the spinning vitaGL splash logo.
    static unsigned char vgl_initialized = 0;
    if (vgl_initialized) return;
    vgl_initialized = 1;

    // vglInitExtended() (what this used to call) hardcodes cdram_threshold=0 and
    // phycont_threshold=0 -- see lib/vitagl/source/vgl.c:562-580 -- which means it
    // reserves 100% of whatever CDRAM/PHYCONT is free at boot for its own internal
    // pool, leaving NONE for anything allocated afterwards. That's exactly why the
    // intro video's texture allocator failed on both CDRAM and PHYCONT (log_158/159/
    // 160.txt: "texture memblock alloc FAILED on both CDRAM ... and PHYCONT ..."),
    // and very likely why the engine's own subsequent allocations were stalling for
    // several seconds at a time right after (log_160.txt: nativeRender() taking 4-9s
    // per call around iter=40/46, watched by the [watchdog] thread below) -- fighting
    // over an already fully-exhausted pool. PVR_PSP2 never had this problem since it
    // managed CDRAM/PHYCONT itself, independently of the game/video's own allocations.
    // Reserve explicit headroom instead (tune these if a future video/texture still
    // fails to allocate, or reduce them if profiling shows vitaGL itself is starved).
    //
    // log_161.txt: even with 16MB/8MB reserved, the intro video's own allocator still
    // failed -- but this time it asked for 17MB (1MB-aligned) instead of the ~2.75MB
    // (128B-aligned) it asked for in log_158/159/160.txt. SceAvPlayer apparently sizes
    // its decode buffer request based on how much free CDRAM it sees available, not a
    // fixed size -- so raising the threshold just makes it ask for more, not less. Log
    // the real free sizes so the actual budget is known instead of guessed at.
    {
        SceKernelFreeMemorySizeInfo mem_info;
        mem_info.size = sizeof(mem_info);
        if (sceKernelGetFreeMemorySize(&mem_info) >= 0) {
            l_success("[mem_diag] free before vitaGL init: user=%d cdram=%d phycont=%d bytes",
                      mem_info.size_user, mem_info.size_cdram, mem_info.size_phycont);
        }
    }
    // DOWNSAMPLE_RENDER: reduccion de resolucion REAL, no un FBO offscreen.
    // vitaGL pasa estos width/height tal cual a sceDisplaySetFrameBuf()
    // (lib/vitagl/source/gxm.c:249-250) y el controlador de display de la Vita
    // escala por hardware hasta los 960x544 fisicos del panel -- gratis, sin
    // blit, sin shader de upscale, sin FBO propio. Es el enfoque de
    // Asphalt-5-Vita y el que pidio el usuario.
    //
    // Por que se abandono el FBO+blit que estaba antes aca: metia tres modos de
    // fallar que este no tiene (el FBO nunca quedaba bindeado, el blit pisaba
    // estado GL del motor, y al FBO le faltaba el buffer de stencil que GameSWF
    // necesita para las mascaras de toda la UI -> pantalla negra). Bajar
    // DISPLAY_WIDTH/HEIGHT no tiene ninguno de esos problemas porque el
    // framebuffer por defecto sigue siendo el framebuffer por defecto, con su
    // depth y su stencil normales -- solo que mas chico.
    {
        int init_w = REAL_SCREEN_W, init_h = REAL_SCREEN_H;
        glutil_get_render_target_size(&init_w, &init_h);
        vglInitWithCustomThreshold(0, init_w, init_h, 24 * 1024 * 1024,
                                    40 * 1024 * 1024 /* cdram_threshold */,
                                    20 * 1024 * 1024 /* phycont_threshold */,
                                    VGL_CDLG_THRESHOLD, vita_menu_msaa_mode());
        l_success("vitaGL initialized at %dx%d (panel fisico %dx%d, escalado por hardware)",
                  init_w, init_h, REAL_SCREEN_W, REAL_SCREEN_H);
    }
    display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    l_success("eglGetDisplay -> %p (err 0x%x)", (void *)display, eglGetError());
    if (display == EGL_NO_DISPLAY) {
        l_error("eglGetDisplay failed with error 0x%x", eglGetError());
        sceKernelExitProcess(0);
    }

    if (eglInitialize(display, NULL, NULL) != EGL_TRUE) { l_error("eglInitialize failed"); sceKernelExitProcess(0); }

    EGLConfig config;
    EGLint num_config = 0;
    // Request 8-bit Stencil buffer for GameSWF Flash masks (HUD clipping)
    EGLint attrib_list[] = {
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24,
        EGL_STENCIL_SIZE, 8,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE
    };

    if (eglChooseConfig(display, attrib_list, &config, 1, &num_config) != EGL_TRUE || num_config == 0) {
        EGLint attrib_list_fallback[] = {
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 16,
            EGL_STENCIL_SIZE, 8,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_NONE
        };
        if (eglChooseConfig(display, attrib_list_fallback, &config, 1, &num_config) != EGL_TRUE || num_config == 0) {
            EGLint attrib_list_basic[] = {
                EGL_DEPTH_SIZE, 16,
                EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                EGL_NONE
            };
            if (eglChooseConfig(display, attrib_list_basic, &config, 1, &num_config) != EGL_TRUE || num_config == 0) {
                l_error("eglChooseConfig failed with error 0x%x", eglGetError());
                sceKernelExitProcess(0);
            }
        }
    }

    {
        EGLint depth_bits = -1, stencil_bits = -1;
        eglGetConfigAttrib(display, config, EGL_DEPTH_SIZE, &depth_bits);
        eglGetConfigAttrib(display, config, EGL_STENCIL_SIZE, &stencil_bits);
        l_success("EGL config: depth=%d stencil=%d (requested stencil=8)", depth_bits, stencil_bits);
    }

    EGLint ctx_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attribs);
    if (context == EGL_NO_CONTEXT) { l_error("eglCreateContext failed with error 0x%x", eglGetError()); sceKernelExitProcess(0); }

    surface = eglCreateWindowSurface(display, config, (EGLNativeWindowType)0, NULL);
    if (surface == EGL_NO_SURFACE) { l_error("eglCreateWindowSurface failed with error 0x%x", eglGetError()); sceKernelExitProcess(0); }

    if (eglMakeCurrent(display, surface, surface, context) != EGL_TRUE) {
        l_error("eglMakeCurrent failed with error 0x%x", eglGetError());
        sceKernelExitProcess(0);
    }

    // Initialize all generic vertex attributes to (1.0, 1.0, 1.0, 1.0) so unbound attributes do not multiply color by zero
    for (GLuint i = 0; i < 16; i++) {
        glVertexAttrib4f(i, 1.0f, 1.0f, 1.0f, 1.0f);
    }
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    l_success("PVR_PSP2 EGL context created.");

#ifdef DUMP_COMPILED_SHADERS
    shader_cache_init();
#endif

#ifdef DISABLE_VSYNC
    // Diagnostic only (causes tearing): answers "is our measured FPS
    // artificially capped by vsync, or genuinely below the refresh rate
    // already" before investing in DOWNSAMPLE_RENDER below.
    if (eglSwapInterval(display, 0) == EGL_TRUE) {
        l_success("DISABLE_VSYNC: eglSwapInterval(0) applied");
    } else {
        l_error("DISABLE_VSYNC: eglSwapInterval(0) failed with error 0x%x", eglGetError());
    }
#endif

#ifdef DOWNSAMPLE_RENDER
    // Nada que crear: la reduccion ya se aplico en vglInitWithCustomThreshold()
    // mas arriba. Se deja el log para poder confirmar en el log de hardware que
    // la variante realmente es la reducida.
    {
        int rw = 0, rh = 0;
        glutil_get_render_target_size(&rw, &rh);
        l_success("DOWNSAMPLE_RENDER activo: render a %dx%d, escalado por hardware a %dx%d",
                  rw, rh, REAL_SCREEN_W, REAL_SCREEN_H);
    }
#endif
}

#ifdef PROFILE_FRAME_TIME
#define PROFILE_FRAME_WINDOW 60
static uint64_t s_last_swap_end_time = 0;
static uint64_t s_cpu_us_total = 0;
static uint64_t s_swap_us_total = 0;
static int s_profile_frame_count = 0;
#endif

void gl_swap() {
#ifdef PROFILE_FRAME_TIME
    uint64_t now = sceKernelGetProcessTimeWide();
    if (s_last_swap_end_time != 0) {
        s_cpu_us_total += now - s_last_swap_end_time;
    }
#endif

#ifdef PROFILE_FRAME_TIME
    uint64_t swap_start = sceKernelGetProcessTimeWide();
#endif
    eglSwapBuffers(display, surface);
    s_frame_counter++;


#ifdef PROFILE_FRAME_TIME
    uint64_t swap_end = sceKernelGetProcessTimeWide();
    s_swap_us_total += swap_end - swap_start;
    s_last_swap_end_time = swap_end;
    s_profile_frame_count++;
    if (s_profile_frame_count >= PROFILE_FRAME_WINDOW) {
        double avg_cpu_ms = (double) s_cpu_us_total / s_profile_frame_count / 1000.0;
        double avg_swap_ms = (double) s_swap_us_total / s_profile_frame_count / 1000.0;
        // l_error, not l_info: l_info/debug/warn/success are ALL no-ops
        // outside DEBUG_SOLOADER (see logger.h) -- this needs to survive in
        // a Release build the same way the existing [fps] counter does
        // (which is why that one is also tagged "error", not "info").
        l_error("[frame_profile] over %d frames: avg CPU-submission=%.2fms avg eglSwapBuffers=%.2fms "
               "(swap = GPU flush/present%s)",
               s_profile_frame_count, avg_cpu_ms, avg_swap_ms,
#ifdef DISABLE_VSYNC
               ", no vblank wait -- DISABLE_VSYNC is on"
#else
               " + vblank wait"
#endif
        );
#ifdef PROFILE_SKINNING
        extern unsigned long long g_skin_us;
        extern unsigned int g_skin_calls;
        l_error("[skin_profile] avg CPU skinning=%.2fms/frame (%u skin() calls/frame)",
                (double) g_skin_us / s_profile_frame_count / 1000.0, g_skin_calls / s_profile_frame_count);
        g_skin_us = 0;
        g_skin_calls = 0;
#endif
        s_cpu_us_total = 0;
        s_swap_us_total = 0;
        s_profile_frame_count = 0;
    }
#endif
}

#ifdef DUMP_COMPILED_SHADERS
// Shader binary disk cache -- this CMake option previously did something
// completely different (dumped raw GLSL/CG SOURCE TEXT to disk for offline
// analysis, e.g. the glsl_dump/*.glsl files already in this repo) and had NO
// consuming code left anywhere in source/ (verified by grep) by the time
// this was re-examined (2026-08-09) -- flipping it "on" alone did nothing.
// Repurposed for its CMake description's actual promise ("cache compiled
// shaders on disk"): caches whole LINKED PROGRAM BINARIES via the
// GL_OES_get_program_binary extension, keyed by a hash of the attached
// shaders' source text, so a program seen in an earlier run can skip real
// glLinkProgram (and, on the PowerVR SGX driver this project targets, very
// likely most of the GLSL front-end compile cost too) entirely.
//
// This engine only has a handful of distinct shader program permutations in
// total (glsl_dump/ has 7 files from a past capture session) -- the ceiling
// on how much this can help is real but modest; it exists to remove a
// startup/loading-screen cost, not a per-frame one. GL_OES_get_program_binary
// support on this specific PVR_PSP2 build is UNCONFIRMED -- every entry point
// below checks for it at runtime (extension string + eglGetProcAddress) and
// falls back to the exact original compile/link path with zero behavior
// change if it's missing, so this is safe to ship even if the extension
// turns out to be unsupported. Gated behind this same opt-in flag (default
// OFF in the normal build, see CMakeLists.txt/build.sh) until hardware-
// tested, same convention as DISABLE_VSYNC/DOWNSAMPLE_RENDER/PROFILE_FRAME_TIME.
typedef void (GL_APIENTRY *PFNGLGETPROGRAMBINARYOESN)(GLuint program, GLsizei bufSize, GLsizei *length, GLenum *binaryFormat, void *binary);
typedef void (GL_APIENTRY *PFNGLPROGRAMBINARYOESN)(GLuint program, GLenum binaryFormat, const void *binary, GLsizei length);
#ifndef GL_PROGRAM_BINARY_LENGTH_OES
#define GL_PROGRAM_BINARY_LENGTH_OES 0x8741
#endif

static PFNGLGETPROGRAMBINARYOESN p_glGetProgramBinaryOES = NULL;
static PFNGLPROGRAMBINARYOESN p_glProgramBinaryOES = NULL;
static int s_shader_cache_supported = 0;
#define SHADER_CACHE_MAX_BINARY (64 * 1024)
static unsigned char s_shader_cache_buf[SHADER_CACHE_MAX_BINARY];

static void shader_cache_init(void) {
    const char *ext = (const char *) glGetString(GL_EXTENSIONS);
    if (!ext || !strstr(ext, "GL_OES_get_program_binary")) {
        l_error("[shader_cache] GL_OES_get_program_binary not advertised by this driver -- "
                "disabled, every shader compiles/links normally (no behavior change)");
        return;
    }
    p_glGetProgramBinaryOES = (PFNGLGETPROGRAMBINARYOESN) eglGetProcAddress("glGetProgramBinaryOES");
    p_glProgramBinaryOES = (PFNGLPROGRAMBINARYOESN) eglGetProcAddress("glProgramBinaryOES");
    if (!p_glGetProgramBinaryOES || !p_glProgramBinaryOES) {
        l_error("[shader_cache] extension string present but eglGetProcAddress returned NULL -- disabled");
        return;
    }
    sceIoMkdir(DATA_PATH "shader_cache", 0777);
    s_shader_cache_supported = 1;
    l_success("[shader_cache] GL_OES_get_program_binary available -- disk cache enabled at "
              DATA_PATH "shader_cache/");
}

// FNV-1a -- a collision here would only ever cause a stale-looking binary to
// be tried against glProgramBinaryOES, which still gets independently
// verified via GL_LINK_STATUS below before being trusted, so it can't
// silently corrupt anything; not worth a stronger hash for ~7 distinct
// shaders total in this engine.
static uint32_t fnv1a(uint32_t hash, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *) data;
    for (size_t i = 0; i < len; i++) {
        hash ^= p[i];
        hash *= 16777619u;
    }
    return hash;
}

#define MAX_SHADER_CACHE_SHADERS 64
#define MAX_SHADER_CACHE_PROGRAMS 32
typedef struct { GLuint shader; uint32_t hash; } CachedShaderHash;
static CachedShaderHash s_shader_hashes[MAX_SHADER_CACHE_SHADERS];
static int s_shader_hash_count = 0;

typedef struct { GLuint program; uint32_t combined_hash; int shader_count; } CachedProgramShaders;
static CachedProgramShaders s_program_shaders[MAX_SHADER_CACHE_PROGRAMS];
static int s_program_shaders_count = 0;

static void shader_cache_record_source(GLuint shader, GLsizei count, const GLchar *const *string) {
    uint32_t hash = 2166136261u;
    for (GLsizei i = 0; i < count; i++) {
        if (string[i]) hash = fnv1a(hash, string[i], strlen(string[i]));
    }
    for (int i = 0; i < s_shader_hash_count; i++) {
        if (s_shader_hashes[i].shader == shader) {
            s_shader_hashes[i].hash = hash; // re-glShaderSource on the same object
            return;
        }
    }
    if (s_shader_hash_count >= MAX_SHADER_CACHE_SHADERS) return;
    s_shader_hashes[s_shader_hash_count].shader = shader;
    s_shader_hashes[s_shader_hash_count].hash = hash;
    s_shader_hash_count++;
}

static CachedProgramShaders *shader_cache_find_or_track_program(GLuint program) {
    for (int i = 0; i < s_program_shaders_count; i++) {
        if (s_program_shaders[i].program == program) return &s_program_shaders[i];
    }
    if (s_program_shaders_count >= MAX_SHADER_CACHE_PROGRAMS) return NULL;
    CachedProgramShaders *p = &s_program_shaders[s_program_shaders_count++];
    p->program = program;
    p->combined_hash = 2166136261u;
    p->shader_count = 0;
    return p;
}

static void shader_cache_record_attach(GLuint program, GLuint shader) {
    CachedProgramShaders *p = shader_cache_find_or_track_program(program);
    if (!p) return;
    uint32_t shash = 0;
    for (int i = 0; i < s_shader_hash_count; i++) {
        if (s_shader_hashes[i].shader == shader) { shash = s_shader_hashes[i].hash; break; }
    }
    // Order-independent combine -- vertex/fragment can attach in either
    // order, the cache key must land the same regardless.
    p->combined_hash ^= (shash + 0x9e3779b9u + (p->shader_count << 6) + (p->shader_count >> 2));
    p->shader_count++;
}

static void shader_cache_path(uint32_t hash, char *out, size_t outsz) {
    snprintf(out, outsz, DATA_PATH "shader_cache/%08x.bin", hash);
}

// Returns 1 only if a cached binary existed AND the driver's own
// GL_LINK_STATUS confirms it linked successfully -- any other outcome (file
// missing, read error, driver rejects the binary as stale/incompatible) is
// treated as a plain cache miss and the caller falls through to a real,
// normal glLinkProgram with zero side effects from this attempt.
static int shader_cache_try_load(GLuint program, uint32_t hash) {
    char path[160];
    shader_cache_path(hash, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    GLenum format = 0;
    size_t got = fread(&format, sizeof(format), 1, f);
    size_t len = got == 1 ? fread(s_shader_cache_buf, 1, sizeof(s_shader_cache_buf), f) : 0;
    fclose(f);
    if (got != 1 || len == 0) return 0;

    p_glProgramBinaryOES(program, format, s_shader_cache_buf, (GLsizei) len);
    GLint status = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &status);
    if (status == GL_TRUE) {
        l_success("[shader_cache] program=%u loaded from %s (%zu bytes) -- real glLinkProgram skipped",
                  program, path, len);
        return 1;
    }
    l_error("[shader_cache] program=%u cached binary REJECTED by driver (format=0x%x, %zu bytes) -- "
            "falling back to a normal link", program, format, len);
    return 0;
}

static void shader_cache_store(GLuint program, uint32_t hash) {
    GLint binLen = 0;
    glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH_OES, &binLen);
    if (binLen <= 0 || binLen > SHADER_CACHE_MAX_BINARY) return;
    GLenum format = 0;
    GLsizei outLen = 0;
    p_glGetProgramBinaryOES(program, binLen, &outLen, &format, s_shader_cache_buf);
    if (outLen <= 0) return;
    char path[160];
    shader_cache_path(hash, path, sizeof(path));
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(&format, sizeof(format), 1, f);
    fwrite(s_shader_cache_buf, 1, (size_t) outLen, f);
    fclose(f);
    l_success("[shader_cache] program=%u saved to %s (%d bytes, format=0x%x)", program, path, outLen, format);
}
#endif // DUMP_COMPILED_SHADERS

void glCompileShader_soloader(GLuint shader) {
    glCompileShader(shader);

    GLint status = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (status == GL_FALSE) {
        GLchar log[1024];
        GLsizei len = 0;
        glGetShaderInfoLog(shader, sizeof(log), &len, log);
        l_error("glCompileShader(%u) FAILED: %s", shader, log);
    }
}

void glLinkProgram_soloader(GLuint program) {
#ifdef DUMP_COMPILED_SHADERS
    if (s_shader_cache_supported) {
        CachedProgramShaders *p = shader_cache_find_or_track_program(program);
        if (p && shader_cache_try_load(program, p->combined_hash)) {
            return; // cache hit, driver-verified -- real glLinkProgram intentionally skipped
        }
    }
#endif
    glLinkProgram(program);

    GLint status = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &status);
    if (status == GL_FALSE) {
        GLchar log[1024];
        GLsizei len = 0;
        glGetProgramInfoLog(program, sizeof(log), &len, log);
        l_error("glLinkProgram(%u) FAILED: %s", program, log);
    }
#ifdef DUMP_COMPILED_SHADERS
    else if (s_shader_cache_supported) {
        CachedProgramShaders *p = shader_cache_find_or_track_program(program);
        if (p) shader_cache_store(program, p->combined_hash);
    }
#endif
}

void glShaderSource_soloader(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
    record_shader_variant(shader, count, string);
#ifdef DUMP_COMPILED_SHADERS
    if (s_shader_cache_supported) shader_cache_record_source(shader, count, string);
#endif
    glShaderSource(shader, count, (const GLchar **) string, length);
}

void glAttachShader_soloader(GLuint program, GLuint shader) {
    int alpha_map = shader_has_alpha_map(shader);
    if (alpha_map == 1) {
        TrackedProgram *p = find_or_track_program(program);
        if (p) p->alpha_map = 1;
    }
#ifdef DUMP_COMPILED_SHADERS
    if (s_shader_cache_supported) shader_cache_record_attach(program, shader);
#endif
    glAttachShader(program, shader);
}

void glUseProgram_soloader(GLuint program) {
#ifdef DEBUG_SOLOADER
    // Diagnostic only: linear scan per glUseProgram, and l_info is a no-op in Release anyway.
    TrackedProgram *p = find_or_track_program(program);
    if (p && !p->logged) {
        p->logged = 1;
        l_info("[gl_shader_variant] program=%u alpha_map(AL/AT)=%d", program, p->alpha_map);
    }
#endif
    glUseProgram(program);
}

void glClearColor_soloader(GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha) {
    l_debug("glClearColor requested (%.2f, %.2f, %.2f, %.2f), forcing black",
            red, green, blue, alpha);
    glClearColor(0.0f, 0.0f, 0.0f, alpha);
}

void glClearColorx_soloader(GLclampx red, GLclampx green, GLclampx blue, GLclampx alpha) {
    l_debug("glClearColorx requested (%d, %d, %d, %d), forcing black",
            (int)red, (int)green, (int)blue, (int)alpha);
    glClearColor(0.0f, 0.0f, 0.0f, (float)alpha / 65536.0f);
}

void gl_log_render_diag(int frame) {
    s_seen_textures_count = 0;
    s_seen_textures_overflowed = 0;
    s_draw_calls_since_diag = 0;
#ifndef DEBUG_SOLOADER
    (void) frame;
    return;
#else
    GLint depth_bits = -1;
    glGetIntegerv(GL_DEPTH_BITS, &depth_bits);
    GLboolean depth_test = glIsEnabled(GL_DEPTH_TEST);

    // log_075 caught GL_DEPTH_RANGE collapsed to (1.0, 1.0) from frame 121
    // onward, right when the 3D character preview starts drawing -- with
    // near==far, every fragment's window-space depth becomes a constant 1.0
    // regardless of its actual clip-space Z. Combined with GL_DEPTH_FUNC ==
    // GL_LESS (the GLES2 default) and a depth buffer cleared to the default
    // 1.0, that constant-1.0 fragment depth can never be "less than" the
    // cleared 1.0 already sitting in the buffer -- the depth test would fail
    // for every single fragment of that draw, discarding all of its color
    // output with zero GL error. GL_DEPTH_FUNC/GL_DEPTH_CLEAR_VALUE weren't
    // captured before, so this confirms or kills that theory directly.
    GLint depth_func = -1;
    glGetIntegerv(GL_DEPTH_FUNC, &depth_func);
    GLfloat depth_clear_value = -1.0f;
    glGetFloatv(GL_DEPTH_CLEAR_VALUE, &depth_clear_value);

    GLint bound_fbo = -1;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &bound_fbo);

    // Draw-call count accumulated since the previous call to this function --
    // settles whether the engine is even issuing 3D draw calls (vs. depth_test
    // staying disabled just because nothing is being drawn at all) without
    // logging every single glDrawArrays/glDrawElements call, which would be
    // way too noisy across a full scene.
    unsigned int draw_calls = s_draw_calls_since_diag;
    s_draw_calls_since_diag = 0;

    // Culling/winding state: draw_calls being non-zero with depth_test toggling
    // correctly around them still leaves "every 3D triangle gets backface-culled
    // due to inverted winding" on the table as an explanation for "draws happen,
    // nothing appears" -- a real risk given the Y-axis handling differences
    // between what the engine assumes and how PVR_PSP2/EGL present the surface.
    GLboolean cull_enabled = glIsEnabled(GL_CULL_FACE);
    GLint cull_mode = -1, front_face = -1;
    glGetIntegerv(GL_CULL_FACE_MODE, &cull_mode);
    glGetIntegerv(GL_FRONT_FACE, &front_face);

    if (bound_fbo != 0) {
        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        l_info("[gl_diag] frame %d: depth_bits=%d depth_test=%d depth_func=0x%04x depth_clear=%.2f bound_fbo=%d status=0x%04x draw_calls=%u cull=%d cull_mode=0x%04x front_face=0x%04x",
               frame, depth_bits, depth_test, depth_func, depth_clear_value, bound_fbo, status, draw_calls, cull_enabled, cull_mode, front_face);
    } else {
        l_info("[gl_diag] frame %d: depth_bits=%d depth_test=%d depth_func=0x%04x depth_clear=%.2f bound_fbo=default draw_calls=%u cull=%d cull_mode=0x%04x front_face=0x%04x",
               frame, depth_bits, depth_test, depth_func, depth_clear_value, draw_calls, cull_enabled, cull_mode, front_face);
    }

    // Scissor/blend/writemask/stencil: each of these can independently produce
    // "draws happen, GL reports no error, nothing appears on screen" --
    // a degenerate scissor box clips every fragment, a blend factor that
    // resolves to zero alpha/color makes the draw fully transparent, a
    // disabled color writemask draws to depth only, and a stencil test with
    // a mismatching ref discards every fragment. None of these are covered by
    // the depth/cull/matrix checks above, so covering them here closes off
    // the other common "invisible with zero errors" causes at once.
    GLboolean scissor_enabled = glIsEnabled(GL_SCISSOR_TEST);
    GLint scissor_box[4] = {-1, -1, -1, -1};
    glGetIntegerv(GL_SCISSOR_BOX, scissor_box);

    GLboolean blend_enabled = glIsEnabled(GL_BLEND);
    GLint blend_src_rgb = -1, blend_dst_rgb = -1, blend_src_a = -1, blend_dst_a = -1, blend_eq_rgb = -1;
    glGetIntegerv(GL_BLEND_SRC_RGB, &blend_src_rgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &blend_dst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blend_src_a);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &blend_dst_a);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &blend_eq_rgb);

    GLboolean color_mask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
    GLboolean depth_mask = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);

    GLboolean stencil_enabled = glIsEnabled(GL_STENCIL_TEST);
    GLint stencil_func = -1, stencil_ref = -1, stencil_mask = -1;
    glGetIntegerv(GL_STENCIL_FUNC, &stencil_func);
    glGetIntegerv(GL_STENCIL_REF, &stencil_ref);
    glGetIntegerv(GL_STENCIL_VALUE_MASK, &stencil_mask);

    l_info("[gl_diag2] frame %d: scissor=%d box=(%d,%d,%d,%d) blend=%d src_rgb=0x%04x dst_rgb=0x%04x src_a=0x%04x dst_a=0x%04x eq_rgb=0x%04x color_mask=%d%d%d%d depth_mask=%d stencil=%d func=0x%04x ref=%d mask=0x%x",
           frame, scissor_enabled, scissor_box[0], scissor_box[1], scissor_box[2], scissor_box[3],
           blend_enabled, blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a, blend_eq_rgb,
           color_mask[0], color_mask[1], color_mask[2], color_mask[3], depth_mask,
           stencil_enabled, stencil_func, stencil_ref, stencil_mask);

    // Viewport/depth-range/program/texture snapshot: catches a degenerate
    // (zero-area or off-screen) viewport specifically for whichever pass ran
    // most recently, a depth range collapsed to a single value, no shader
    // program bound at all (glUseProgram(0) left active), or -- the single
    // most likely silent culprit for "draws, but solid black" -- no texture
    // bound on the active unit while the fragment shader still samples one
    // (implementation-defined, but returning black is extremely common).
    GLint viewport[4] = {-1, -1, -1, -1};
    glGetIntegerv(GL_VIEWPORT, viewport);
    GLfloat depth_range[2] = {-1.0f, -1.0f};
    glGetFloatv(GL_DEPTH_RANGE, depth_range);
    GLint current_program = -1;
    glGetIntegerv(GL_CURRENT_PROGRAM, &current_program);
    GLint active_texture = -1;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active_texture);
    GLint tex_binding_2d = -1;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex_binding_2d);

    l_info("[gl_diag3] frame %d: viewport=(%d,%d,%d,%d) depth_range=(%.2f,%.2f) program=%d active_texture=0x%04x tex_binding_2d=%d",
           frame, viewport[0], viewport[1], viewport[2], viewport[3],
           depth_range[0], depth_range[1], current_program, active_texture, tex_binding_2d);

    // "Enemigos invisibles": every DISTINCT texture bound across draw calls
    // since the last diag window (see track_seen_texture()), not just this
    // one instant -- if a third/fourth ID never shows up here across many
    // consecutive windows during actual combat, enemy draws are either not
    // happening or are reusing the player/UI textures, which would explain
    // the reported invisibility far better than a one-point-in-time sample
    // that could just be unlucky.
    {
        char buf[512];
        int off = 0;
        for (int i = 0; i < s_seen_textures_count && off < (int) sizeof(buf) - 16; i++) {
            off += snprintf(buf + off, sizeof(buf) - off, "%s%u:p%d", i ? "," : "",
                             s_seen_textures[i], s_seen_texture_programs[i]);
        }
        l_info("[gl_diag_textures] frame %d: distinct_textures_used=%d%s [%s]",
               frame, s_seen_textures_count,
               s_seen_textures_overflowed ? "+ (cap hit, some IDs dropped)" : "",
               s_seen_textures_count ? buf : "");
        s_seen_textures_count = 0;
        s_seen_textures_overflowed = 0;
    }
#endif
}

// One-shot state dump taken on the first glDrawArrays/glDrawElements call
// after each diagnostic window resets (i.e. roughly once per ~60 frames,
// same cadence as gl_log_render_diag, but captured at the exact moment a 3D
// draw call actually executes rather than at an arbitrary point in the
// frame) -- catches the case where the periodic snapshot above lands between
// draws and misses a program/texture-binding state that only holds during
// the draw itself.
static void log_first_draw_state(const char *call) {
#ifndef DEBUG_SOLOADER
    (void) call;
    return;
#else
    GLint current_program = -1;
    glGetIntegerv(GL_CURRENT_PROGRAM, &current_program);
    GLint active_texture = -1;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active_texture);
    GLint tex_binding_2d = -1;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex_binding_2d);
    GLint viewport[4] = {-1, -1, -1, -1};
    glGetIntegerv(GL_VIEWPORT, viewport);

    l_info("[gl_diag_firstdraw] frame %d: %s program=%d active_texture=0x%04x tex_binding_2d=%d viewport=(%d,%d,%d,%d)",
           s_frame_counter, call, current_program, active_texture, tex_binding_2d,
           viewport[0], viewport[1], viewport[2], viewport[3]);
#endif
}

void glEnable_soloader(GLenum cap) {
    glEnable(cap);
}

void glDisable_soloader(GLenum cap) {
    glDisable(cap);
}

static void track_seen_texture(void) {
#ifndef DEBUG_SOLOADER
    // Instrumentacion de diagnostico SOLO de builds Debug. Estaba corriendo
    // tambien en Release: ~10 glGet*/glIsEnabled POR CADA DRAW CALL, mas un
    // barrido lineal. Es una regresion del fix documentado del 2026-07-24
    // ("wrapping the actual work bodies in #ifdef DEBUG_SOLOADER, not just the
    // log call"), que se perdio en un refactor posterior.
    (void) 0;
#else
    GLint tex = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    for (int i = 0; i < s_seen_textures_count; i++) {
        if (s_seen_textures[i] == (GLuint) tex) {
            return;
        }
    }
    if (s_seen_textures_count >= MAX_TRACKED_TEXTURES) {
        // Don't silently drop this ID -- flag the window as truncated so
        // gl_log_render_diag reports "N+, some dropped" instead of a flat
        // number indistinguishable from "this really is every texture".
        s_seen_textures_overflowed = 1;
        return;
    }
    GLint program = -1;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    s_seen_texture_programs[s_seen_textures_count] = program;
    s_seen_textures[s_seen_textures_count++] = (GLuint) tex;

    TrackedProgram *tp = find_or_track_program((GLuint) program);
    if (tp && tp->alpha_map == 1) {
        GLint prev_active = -1;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
        GLint unit0_tex = -1, unit1_tex = -1;
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &unit0_tex);
        glActiveTexture(GL_TEXTURE1);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &unit1_tex);
        glActiveTexture((GLenum) prev_active);
        l_info("[gl_diag_alphamap] texture=%u program=%u unit0_tex=%d unit1_tex=%d",
               (GLuint) tex, (GLuint) program, unit0_tex, unit1_tex);
    }
#endif
}

// Per-render-call geometry/texture attribution for the invisible-enemy
// investigation -- see glutil.h's gl_diag_reset_render_track() comment.
// Updated by every real draw call unconditionally (cheap: one branch, one
// glGetIntegerv only when a draw actually happens), read by patch.c's
// SkinnedMeshSceneNode/CModularSkinnedMeshSceneNode/XrayModularSkinnedMeshSceneNode
// render() hooks immediately after their SO_CONTINUE returns.
static GLNodeDrawState s_node_state;

void gl_diag_reset_render_track(void) {
    memset(&s_node_state, 0, sizeof(s_node_state));
    s_node_state.last_texture = -1;
    s_node_state.last_vertex_count = -1;
    s_node_state.last_blend_src_rgb = -1;
    s_node_state.last_blend_dst_rgb = -1;
    s_node_state.last_blend_src_alpha = -1;
    s_node_state.last_blend_dst_alpha = -1;
}

void gl_diag_get_render_track(GLNodeDrawState *out) {
    if (out) *out = s_node_state;
}

static void track_render_call(GLsizei count) {
#ifndef DEBUG_SOLOADER
    // Instrumentacion de diagnostico SOLO de builds Debug. Estaba corriendo
    // tambien en Release: ~10 glGet*/glIsEnabled POR CADA DRAW CALL, mas un
    // barrido lineal. Es una regresion del fix documentado del 2026-07-24
    // ("wrapping the actual work bodies in #ifdef DEBUG_SOLOADER, not just the
    // log call"), que se perdio en un refactor posterior.
    (void) count;
#else
    s_node_state.draw_calls++;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &s_node_state.last_texture);
    s_node_state.last_vertex_count = count;

    s_node_state.last_blend_enabled = glIsEnabled(GL_BLEND);
    glGetIntegerv(GL_BLEND_SRC_RGB, &s_node_state.last_blend_src_rgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &s_node_state.last_blend_dst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &s_node_state.last_blend_src_alpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &s_node_state.last_blend_dst_alpha);

    s_node_state.last_depth_test_enabled = glIsEnabled(GL_DEPTH_TEST);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &s_node_state.last_depth_write_mask);
#endif
}

void glDrawArrays_soloader(GLenum mode, GLint first, GLsizei count) {
    if (s_draw_calls_since_diag == 0) {
        log_first_draw_state("glDrawArrays");
    }
    s_draw_calls_since_diag++;
    track_seen_texture();
    track_render_call(count);
    glDrawArrays(mode, first, count);
}

void glDrawElements_soloader(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    if (s_draw_calls_since_diag == 0) {
        log_first_draw_state("glDrawElements");
    }
    s_draw_calls_since_diag++;
    track_seen_texture();
    track_render_call(count);
    glDrawElements(mode, count, type, indices);
}

void glDepthRangef_soloader(GLclampf n, GLclampf f) {
    // log_075 caught GL_DEPTH_RANGE stuck at (1.0, 1.0) from the moment the 3D
    // character preview starts drawing onward -- logging every real call
    // (args + frame) pins down whether the engine itself asks for this
    // degenerate range (and how often/from where in its own render loop) vs.
    // it being some leftover/uninitialized state we're misreading.
    l_debug("glDepthRangef(%.4f, %.4f) at frame %d", n, f, s_frame_counter);
    glDepthRangef(n, f);
}

void glUniformMatrix4fv_soloader(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) {
    // Instrumentacion de diagnostico SOLO de builds Debug (mismo patron/misma
    // regresion que track_seen_texture()/track_render_call() mas arriba: el
    // fix del 2026-07-24 de envolver el CUERPO de trabajo en #ifdef
    // DEBUG_SOLOADER, no solo el log, nunca se aplico aca). Esta corria en
    // TODOS los builds: un loop de 16 isnan/isinf por matriz, en la llamada
    // GL mas caliente del motor -- se sube una matriz de hueso por hueso por
    // mesh esqueletal cada frame, o sea potencialmente cientos de veces por
    // frame en combate con varios personajes en pantalla.
#ifdef DEBUG_SOLOADER
    for (GLsizei i = 0; i < count; i++) {
        const GLfloat *m = value + (size_t) i * 16;
        int all_zero = 1;
        int has_nan_or_inf = 0;
        for (int j = 0; j < 16; j++) {
            if (m[j] != 0.0f) all_zero = 0;
            if (isnan(m[j]) || isinf(m[j])) has_nan_or_inf = 1;
        }
        if (all_zero || has_nan_or_inf) {
            l_warn("glUniformMatrix4fv(location=%d, matrix %d/%d) DEGENERATE at frame %d: all_zero=%d has_nan_or_inf=%d",
                   location, i + 1, count, s_frame_counter, all_zero, has_nan_or_inf);
        }
    }
#endif
    glUniformMatrix4fv(location, count, transpose, value);
}

#define MAX_TRACKED_UNIFORM4_LOCATIONS 64
#define MAX_LOGS_PER_UNIFORM4_LOCATION 3

void glUniform4fv_soloader(GLint location, GLsizei count, const GLfloat *value) {
    // Mismo problema que arriba: este loop (chequeo NaN/Inf + heuristica de
    // "parece un color con alfa casi 0" + estado estatico de logging) corria
    // sin gatear en TODOS los builds, en la segunda llamada GL mas frecuente
    // del motor despues de glUniformMatrix4fv (colores de material, tints,
    // uniforms de shader en general).
#ifndef DEBUG_SOLOADER
    (void) location;
    (void) count;
    (void) value;
#else
    for (GLsizei i = 0; i < count; i++) {
        const GLfloat *v = value + (size_t) i * 4;
        int has_nan_or_inf = 0;
        for (int j = 0; j < 4; j++) {
            if (isnan(v[j]) || isinf(v[j])) has_nan_or_inf = 1;
        }
        int looks_like_color = v[0] >= 0.0f && v[0] <= 1.0f && v[1] >= 0.0f && v[1] <= 1.0f &&
                                v[2] >= 0.0f && v[2] <= 1.0f && v[3] >= 0.0f && v[3] <= 1.0f;
        int near_zero_alpha = looks_like_color && v[3] < 0.05f;
        if (!has_nan_or_inf && !near_zero_alpha) {
            continue;
        }

        static struct { GLint location; int log_count; } s_seen[MAX_TRACKED_UNIFORM4_LOCATIONS];
        static int s_distinct_count;
        static int s_overflowed;

        int slot = -1;
        for (int k = 0; k < s_distinct_count; k++) {
            if (s_seen[k].location == location) {
                slot = k;
                break;
            }
        }
        if (slot < 0) {
            if (s_distinct_count < MAX_TRACKED_UNIFORM4_LOCATIONS) {
                slot = s_distinct_count++;
                s_seen[slot].location = location;
                s_seen[slot].log_count = 0;
            } else if (!s_overflowed) {
                s_overflowed = 1;
                l_warn("[gl_diag_uniform4] MAX_TRACKED_UNIFORM4_LOCATIONS (%d) hit -- further distinct "
                       "locations not logged", MAX_TRACKED_UNIFORM4_LOCATIONS);
                continue;
            } else {
                continue;
            }
        }
        if (s_seen[slot].log_count < MAX_LOGS_PER_UNIFORM4_LOCATION) {
            s_seen[slot].log_count++;
            GLint program = -1;
            glGetIntegerv(GL_CURRENT_PROGRAM, &program);
            l_warn("[gl_diag_uniform4] glUniform4fv(location=%d, vec %d/%d)=(%.3f,%.3f,%.3f,%.3f) program=%u "
                   "frame=%d%s%s (logged %d/%d for this location)",
                   location, i + 1, count, v[0], v[1], v[2], v[3], (GLuint) program, s_frame_counter,
                   has_nan_or_inf ? " NAN_OR_INF" : "", near_zero_alpha ? " NEAR_ZERO_ALPHA" : "",
                   s_seen[slot].log_count, MAX_LOGS_PER_UNIFORM4_LOCATION);
        }
    }
#endif
    glUniform4fv(location, count, value);
}

#define MAX_TRACKED_VERTEX_ATTRIBS 16
#define MAX_LOGS_PER_VERTEX_ATTRIB 3

static void check_vertex_attrib4(GLuint index, const GLfloat *v) {
    // Mismo gateo que glUniformMatrix4fv_soloader/glUniform4fv_soloader arriba
    // -- este chequeo tambien corria sin ifdef en todos los builds. Llamada
    // menos caliente que las de arriba (glVertexAttrib4f fija un valor
    // CONSTANTE para un atributo deshabilitado, tipicamente unas pocas veces
    // por setup de draw call, no por vertice), pero mismo patron y mismo
    // costo cero en Debug de no arreglarlo tambien.
#ifndef DEBUG_SOLOADER
    (void) index;
    (void) v;
    return;
#else
    int has_nan_or_inf = 0;
    for (int j = 0; j < 4; j++) {
        if (isnan(v[j]) || isinf(v[j])) has_nan_or_inf = 1;
    }
    int looks_like_color = v[0] >= 0.0f && v[0] <= 1.0f && v[1] >= 0.0f && v[1] <= 1.0f &&
                            v[2] >= 0.0f && v[2] <= 1.0f && v[3] >= 0.0f && v[3] <= 1.0f;
    int near_zero_alpha = looks_like_color && v[3] < 0.05f;
    if (!has_nan_or_inf && !near_zero_alpha) {
        return;
    }

    static struct { GLuint index; int log_count; } s_seen[MAX_TRACKED_VERTEX_ATTRIBS];
    static int s_distinct_count;
    static int s_overflowed;

    int slot = -1;
    for (int k = 0; k < s_distinct_count; k++) {
        if (s_seen[k].index == index) {
            slot = k;
            break;
        }
    }
    if (slot < 0) {
        if (s_distinct_count < MAX_TRACKED_VERTEX_ATTRIBS) {
            slot = s_distinct_count++;
            s_seen[slot].index = index;
            s_seen[slot].log_count = 0;
        } else if (!s_overflowed) {
            s_overflowed = 1;
            l_warn("[gl_diag_vattrib4] MAX_TRACKED_VERTEX_ATTRIBS (%d) hit -- further distinct "
                   "attribute indices not logged", MAX_TRACKED_VERTEX_ATTRIBS);
            return;
        } else {
            return;
        }
    }
    if (s_seen[slot].log_count < MAX_LOGS_PER_VERTEX_ATTRIB) {
        s_seen[slot].log_count++;
        GLint program = -1;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        l_warn("[gl_diag_vattrib4] glVertexAttrib4f(index=%u)=(%.3f,%.3f,%.3f,%.3f) program=%u frame=%d%s%s "
               "(logged %d/%d for this index)",
               index, v[0], v[1], v[2], v[3], (GLuint) program, s_frame_counter,
               has_nan_or_inf ? " NAN_OR_INF" : "", near_zero_alpha ? " NEAR_ZERO_ALPHA" : "",
               s_seen[slot].log_count, MAX_LOGS_PER_VERTEX_ATTRIB);
    }
#endif
}

void glVertexAttrib4f_soloader(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    const GLfloat v[4] = {x, y, z, w};
    check_vertex_attrib4(index, v);
    // If all components are zero or if w==0 on white RGB, fallback to opaque white
    if ((x == 0.0f && y == 0.0f && z == 0.0f && w == 0.0f) ||
        (x == 1.0f && y == 1.0f && z == 1.0f && w == 0.0f)) {
        x = 1.0f;
        y = 1.0f;
        z = 1.0f;
        w = 1.0f;
    }
    glVertexAttrib4f(index, x, y, z, w);
}

void glVertexAttrib4fv_soloader(GLuint index, const GLfloat *v) {
    if (v) {
        check_vertex_attrib4(index, v);
        if ((v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f && v[3] == 0.0f) ||
            (v[0] == 1.0f && v[1] == 1.0f && v[2] == 1.0f && v[3] == 0.0f)) {
            const GLfloat white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
            glVertexAttrib4fv(index, white);
            return;
        }
    }
    glVertexAttrib4fv(index, v);
}

unsigned long long g_tex_upload_us = 0;

void glTexImage2D_soloader(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height,
                           GLint border, GLenum format, GLenum type, const void *data) {
    uint64_t t0 = sceKernelGetProcessTimeWide();
    glTexImage2D(target, level, internalformat, width, height, border, format, type, data);
    g_tex_upload_us += sceKernelGetProcessTimeWide() - t0;
}

void glTexSubImage2D_soloader(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width,
                              GLsizei height, GLenum format, GLenum type, const void *data) {
    uint64_t t0 = sceKernelGetProcessTimeWide();
    glTexSubImage2D(target, level, xoffset, yoffset, width, height, format, type, data);
    g_tex_upload_us += sceKernelGetProcessTimeWide() - t0;
}

void glCompressedTexImage2D_soloader(GLenum target, GLint level, GLenum internalformat,
                                      GLsizei width, GLsizei height, GLint border,
                                      GLsizei imageSize, const void *data) {
#ifdef DEBUG_SOLOADER
    // Diagnostic only: glGet + byte scan per upload, feeding an l_debug that is a no-op in Release.
    GLint tex = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);

    const char *fmt_name = "unknown";
    int has_alpha = -1;
    switch (internalformat) {
        case GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG:  fmt_name = "PVRTC_RGB_4BPP";  has_alpha = 0; break;
        case GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG:  fmt_name = "PVRTC_RGB_2BPP";  has_alpha = 0; break;
        case GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG: fmt_name = "PVRTC_RGBA_4BPP"; has_alpha = 1; break;
        case GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG: fmt_name = "PVRTC_RGBA_2BPP"; has_alpha = 1; break;
        default: break;
    }

    int degenerate = 0;
    if (data && imageSize > 1) {
        const unsigned char *bytes = (const unsigned char *) data;
        unsigned char first = bytes[0];
        degenerate = 1;
        for (GLsizei i = 1; i < imageSize; i++) {
            if (bytes[i] != first) { degenerate = 0; break; }
        }
    }

    l_debug("[gl_diag_pvrtc] upload tex=%d fmt=%s (0x%04x has_alpha=%d) %dx%d size=%d frame=%d%s",
            tex, fmt_name, internalformat, has_alpha, width, height, imageSize, s_frame_counter,
            degenerate ? " DEGENERATE_ALL_BYTES_EQUAL" : "");
#endif
    uint64_t t0 = sceKernelGetProcessTimeWide();
    glCompressedTexImage2D(target, level, internalformat, width, height, border, imageSize, data);
    g_tex_upload_us += sceKernelGetProcessTimeWide() - t0;
}

void glViewport_soloader(GLint x, GLint y, GLsizei width, GLsizei height) {
#ifdef DOWNSAMPLE_RENDER
    const int REAL_W = REAL_SCREEN_W * DS_NUM / DS_DEN;
    const int REAL_H = REAL_SCREEN_H * DS_NUM / DS_DEN;
#else
    const int REAL_W = REAL_SCREEN_W;
    const int REAL_H = REAL_SCREEN_H;
#endif

    const float scale_x = (float) REAL_W / (float) LOGICAL_W;
    const float scale_y = (float) REAL_H / (float) LOGICAL_H;

    glViewport((int) (x * scale_x + 0.5f),
               (int) (y * scale_y + 0.5f),
               (int) (width * scale_x + 0.5f),
               (int) (height * scale_y + 0.5f));
}

void glScissor_soloader(GLint x, GLint y, GLsizei width, GLsizei height) {
#ifdef DOWNSAMPLE_RENDER
    const int REAL_W = REAL_SCREEN_W * DS_NUM / DS_DEN;
    const int REAL_H = REAL_SCREEN_H * DS_NUM / DS_DEN;
#else
    const int REAL_W = REAL_SCREEN_W;
    const int REAL_H = REAL_SCREEN_H;
#endif

    const float scale_x = (float) REAL_W / (float) LOGICAL_W;
    const float scale_y = (float) REAL_H / (float) LOGICAL_H;

    int out_x = (int) (x * scale_x + 0.5f);
    int out_y = (int) (y * scale_y + 0.5f);
    int out_w = (int) (width * scale_x + 0.5f);
    int out_h = (int) (height * scale_y + 0.5f);

    if (width <= 0 || height <= 0) {
        out_x = 0;
        out_y = 0;
        out_w = 0;
        out_h = 0;
    } else {
        if (out_x < 0) { out_w += out_x; out_x = 0; }
        if (out_x + out_w > REAL_W) { out_w = REAL_W - out_x; }
        if (out_y < 0) { out_h += out_y; out_y = 0; }
        if (out_y + out_h > REAL_H) { out_h = REAL_H - out_y; }
        if (out_w < 0) out_w = 0;
        if (out_h < 0) out_h = 0;
    }

    l_debug("glScissor logical=(%d,%d,%d,%d) -> physical=(%d,%d,%d,%d) at frame %d",
            x, y, width, height, out_x, out_y, out_w, out_h, s_frame_counter);

    glScissor(out_x, out_y, out_w, out_h);
}

static GLuint s_bound_fbo = 0;
static GLuint s_game_fbo = 0, s_game_tex = 0, s_game_rb = 0;
static GLuint s_blit_prog = 0, s_sharp_prog = 0;
static int s_game_fbo_active = 0;
static int s_game_fbo_w = 0, s_game_fbo_h = 0;

void glBindFramebuffer_soloader(GLenum target, GLuint framebuffer) {
    s_bound_fbo = framebuffer;
    if (s_game_fbo_active && s_game_fbo) {
        glBindFramebuffer(target, framebuffer ? framebuffer : s_game_fbo);
    } else {
        glBindFramebuffer(target, framebuffer);
    }
}

static GLuint compile_blit_prog(const char *fs_src) {
    static const char *vs_src =
        "attribute vec2 aPos;\n"
        "attribute vec2 aUV;\n"
        "varying vec2 vUV;\n"
        "void main() { gl_Position = vec4(aPos, 0.0, 1.0); vUV = aUV; }\n";
    GLuint v = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(v, 1, &vs_src, NULL);
    glCompileShader_soloader(v);
    GLuint f = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(f, 1, &fs_src, NULL);
    glCompileShader_soloader(f);
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos");
    glBindAttribLocation(p, 1, "aUV");
    glLinkProgram_soloader(p);
    glDeleteShader(v);
    glDeleteShader(f);
    return p;
}

int gl_game_fbo_is_active(void) {
    return s_game_fbo_active;
}

int gl_game_fbo_set_active(int enable, int w, int h) {
    if (!enable) {
        if (s_game_fbo_active) {
            s_game_fbo_active = 0;
            glBindFramebuffer(GL_FRAMEBUFFER, s_bound_fbo);
        }
        return 0;
    }
    if (s_game_fbo && s_game_fbo_w == w && s_game_fbo_h == h) {
        if (!s_game_fbo_active) {
            s_game_fbo_active = 1;
            if (s_bound_fbo == 0)
                glBindFramebuffer(GL_FRAMEBUFFER, s_game_fbo);
        }
        return 1;
    }

    GLint tex = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    if (!s_game_tex) glGenTextures(1, &s_game_tex);
    glBindTexture(GL_TEXTURE_2D, s_game_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, (GLuint)tex);

#ifndef GL_DEPTH24_STENCIL8
#define GL_DEPTH24_STENCIL8 0x88F0
#endif
#ifndef GL_DEPTH_STENCIL_ATTACHMENT
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#endif

    if (!s_game_rb) glGenRenderbuffers(1, &s_game_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, s_game_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);

    if (!s_game_fbo) glGenFramebuffers(1, &s_game_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s_game_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_game_tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, s_game_rb);

    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        l_error("game FBO %dx%d incomplete (0x%x): back to direct rendering", w, h, st);
        glBindFramebuffer(GL_FRAMEBUFFER, s_bound_fbo);
        s_game_fbo_active = 0;
        return 0;
    }

    if (!s_blit_prog) {
        static const char *fs_blit =
            "precision mediump float;\n"
            "varying vec2 vUV;\n"
            "uniform sampler2D uTex;\n"
            "void main() { gl_FragColor = vec4(texture2D(uTex, vUV).rgb, 1.0); }\n";
        s_blit_prog = compile_blit_prog(fs_blit);
    }
    if (!s_sharp_prog) {
        static const char *fs_sharp =
            "precision mediump float;\n"
            "varying vec2 vUV;\n"
            "uniform sampler2D uTex;\n"
            "uniform vec2 uTexel;\n"
            "void main() {\n"
            "  vec3 c = texture2D(uTex, vUV).rgb;\n"
            "  vec3 b = texture2D(uTex, vUV + vec2(uTexel.x, 0.0)).rgb\n"
            "         + texture2D(uTex, vUV - vec2(uTexel.x, 0.0)).rgb\n"
            "         + texture2D(uTex, vUV + vec2(0.0, uTexel.y)).rgb\n"
            "         + texture2D(uTex, vUV - vec2(0.0, uTexel.y)).rgb;\n"
            "  gl_FragColor = vec4(clamp(c + 0.7 * (c - b * 0.25), 0.0, 1.0), 1.0);\n"
            "}\n";
        s_sharp_prog = compile_blit_prog(fs_sharp);
    }

    s_game_fbo_w = w;
    s_game_fbo_h = h;
    s_game_fbo_active = 1;
    if (s_bound_fbo)
        glBindFramebuffer(GL_FRAMEBUFFER, s_bound_fbo);
    l_info("[glutil] game FBO %dx%d ready (depth24+stencil8)", w, h);
    return 1;
}

void gl_game_present(int x, int y, int w, int h, int filter_mode) {
    if (!s_game_fbo_active || !s_game_fbo)
        return;

    GLint prog = 0, active = 0, tex = 0, abuf = 0, vp[4] = {0}, en[2] = {0};
    GLboolean blend = glIsEnabled(GL_BLEND), depth = glIsEnabled(GL_DEPTH_TEST),
              sc = glIsEnabled(GL_SCISSOR_TEST), cull = glIsEnabled(GL_CULL_FACE),
              sten = glIsEnabled(GL_STENCIL_TEST);
    GLfloat cc[4] = {0};
    glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &abuf);
    glGetIntegerv(GL_VIEWPORT, vp);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
    for (int i = 0; i < 2; i++)
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &en[i]);

    int rt_w = REAL_SCREEN_W, rt_h = REAL_SCREEN_H;
    glutil_get_render_target_size(&rt_w, &rt_h);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glViewport(0, 0, rt_w, rt_h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    float x0 = (float)x / ((float)REAL_SCREEN_W * 0.5f) - 1.0f;
    float x1 = (float)(x + w) / ((float)REAL_SCREEN_W * 0.5f) - 1.0f;
    float y0 = 1.0f - (float)y / ((float)REAL_SCREEN_H * 0.5f);
    float y1 = 1.0f - (float)(y + h) / ((float)REAL_SCREEN_H * 0.5f);
    const GLfloat pos[8] = { x0, y0, x1, y0, x0, y1, x1, y1 };
    const GLfloat uv[8]  = { 0.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f };

    GLuint use_prog = (filter_mode == 2 && s_sharp_prog) ? s_sharp_prog : s_blit_prog;
    glUseProgram(use_prog);
    glBindTexture(GL_TEXTURE_2D, s_game_tex);
    GLint filt = (filter_mode == 0) ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
    glUniform1i(glGetUniformLocation(use_prog, "uTex"), 0);
    if (use_prog == s_sharp_prog && s_game_fbo_w > 0 && s_game_fbo_h > 0) {
        glUniform2f(glGetUniformLocation(use_prog, "uTexel"),
                    1.0f / (float)s_game_fbo_w, 1.0f / (float)s_game_fbo_h);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, uv);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    for (int i = 0; i < 2; i++)
        if (!en[i]) glDisableVertexAttribArray(i);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)abuf);
    glBindTexture(GL_TEXTURE_2D, (GLuint)tex);
    glActiveTexture((GLenum)active);
    glUseProgram((GLuint)prog);
    glViewport(vp[0], vp[1], vp[2], vp[3]);
    glClearColor(cc[0], cc[1], cc[2], cc[3]);
    if (blend) glEnable(GL_BLEND);
    if (depth) glEnable(GL_DEPTH_TEST);
    if (sc) glEnable(GL_SCISSOR_TEST);
    if (cull) glEnable(GL_CULL_FACE);
    if (sten) glEnable(GL_STENCIL_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, s_bound_fbo ? s_bound_fbo : s_game_fbo);
}

// Missing GL functions from vitaGL
extern void *glMapBuffer(GLenum target, GLenum access);
extern GLboolean glUnmapBuffer(GLenum target);

void glBlendColor(GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha) {}
void glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const void *data) {}
void glDetachShader(GLuint program, GLuint shader) {}
void *glMapBufferOES(GLenum target, GLenum access) { return glMapBuffer(target, access); }
GLboolean glUnmapBufferOES(GLenum target) { return glUnmapBuffer(target); }
void glValidateProgram(GLuint program) {}
