/**
 * @file menu_nav.c
 * @brief Title screen skip (CROSS/START) + D-Pad/CROSS Flash menu navigation
 *        with Carnivores-style minimalist white corner-bracket highlight.
 */

#include "menu_nav.h"
#include "utils/logger.h"
#include "utils/glutil.h"

#include <falso_jni/FalsoJNI.h>
#include <so_util/so_util.h>
#include <psp2/kernel/processmgr.h>
#include <GLES2/gl2.h>

#include <math.h>
#include <stdint.h>
#include <string.h>

extern so_module so_mod;

#define LOGICAL_TOUCH_W 960.0f
#define LOGICAL_TOUCH_H 640.0f

#define NAV_REPEAT_DELAY 400000ULL
#define NAV_REPEAT_RATE  130000ULL
#define MAX_NAV_BUTTONS  96

typedef struct {
    float x_min, x_max, y_min, y_max;
} gameswf_rect;

typedef struct {
    float x, y;
} gameswf_point;

typedef struct {
    void *ch;
    float x0, y0, x1, y1; // viewport-pixel coordinates (0..vw, 0..vh)
    float cx, cy;
} NavButton;

enum { DIR_UP, DIR_DOWN, DIR_LEFT, DIR_RIGHT };

// Engine / GameSWF symbols
static void *(* s_MenuManager_GetInstance)(void);
static int   (* s_MenuBase_IsVisible)(void *menu);
static void  (* s_nativeOnTouch)(JNIEnv *env, jobject clazz, int type, int x, int y,
                                 long long pointer_id, int unused1, int unused2);

static void *(* s_gameswf_root_get_root_movie)(void *root);
static void *(* s_gameswf_char_get_world_matrix)(void *ch);
static void  (* s_gameswf_matrix_transform)(const void *mat, gameswf_rect *r);
static void  (* s_gameswf_root_logical_to_screen)(void *root, gameswf_point *pt);

static uintptr_t s_vptr_sprite = 0;
static uintptr_t s_vptr_button = 0;

static so_hook s_hook_root_display;
static void *s_gameswf_root = NULL;

// Navigation state
static NavButton s_buttons[MAX_NAV_BUTTONS];
static int s_button_count = 0;
static int s_sel = -1;
static int s_touch_active = 0;
static int s_touch_lx = 0;
static int s_touch_ly = 0;
static int s_splash_touch_active = 0;
static uint32_t s_prev_dirs = 0;
static uint64_t s_repeat_at = 0;

// GLES2 overlay state (white + borders only, Carnivores style)
static GLuint s_prog = 0;
static GLint s_pos_loc = 0;
static GLint s_col_loc = -1;

static int hook_gameswf_root_display(void *this_) {
    s_gameswf_root = this_;
    return SO_CONTINUE(int, s_hook_root_display, this_);
}

static const char *tu_string_cstr(const void *tu_ptr) {
    if (!tu_ptr) return NULL;
    const signed char *p = (const signed char *)tu_ptr;
    if (*p == -1) {
        return *(const char *const *)((const char *)tu_ptr + 0xc);
    }
    return (const char *)tu_ptr + 1;
}

static const char *char_name(void *ch) {
    if (!ch) return NULL;
    void *name_obj = *(void **)((char *)ch + 0x44);
    return tu_string_cstr(name_obj);
}

static int is_hud_menu_name(const char *name) {
    if (!name || !*name) return 0;
    return strcmp(name, "menu_HUD_0") == 0 ||
           strcmp(name, "menu_miniMap") == 0 ||
           strcmp(name, "menu_DebugHUD") == 0 ||
           strcmp(name, "menu_bg") == 0 ||
           strncmp(name, "menu_Fade", 9) == 0;
}

static int is_tap_to_continue_menu_visible(void) {
    if (!s_MenuManager_GetInstance || !s_MenuBase_IsVisible) return 0;
    void *mm = s_MenuManager_GetInstance();
    if (!mm) return 0;
    void **begin = *(void ***)((char *)mm + 0x64);
    void **end   = *(void ***)((char *)mm + 0x68);
    if (!begin || !end || end <= begin) return 0;
    for (void **it = begin; it < end; it++) {
        void *m = *it;
        if (!m || !s_MenuBase_IsVisible(m)) continue;
        const char *name = (const char *)m + 8;
        if (strcmp(name, "menu_splash") == 0 || strcmp(name, "menu_Loading") == 0)
            return 1;
    }
    return 0;
}

static int is_ingame_only_menu(const char *name) {
    if (!name) return 0;
    return strcmp(name, "menu_Ingame") == 0 ||
           strcmp(name, "menu_CharacterMenu") == 0 ||
           strncmp(name, "menu_Inventory", 14) == 0 ||
           strncmp(name, "menu_CharacterSheet", 19) == 0 ||
           strcmp(name, "menu_SkillTreeSheetNew") == 0 ||
           strcmp(name, "menu_QuestLogSheetNEW") == 0 ||
           strcmp(name, "menu_MapSheet") == 0 ||
           strcmp(name, "menu_FaerySheet") == 0 ||
           strcmp(name, "menu_Merchant") == 0 ||
           strcmp(name, "menu_FastTravel") == 0;
}

int menu_nav_is_active(void) {
    if (!s_MenuManager_GetInstance || !s_MenuBase_IsVisible) return 0;
    void *mm = s_MenuManager_GetInstance();
    if (!mm) return 0;
    void **begin = *(void ***)((char *)mm + 0x64);
    void **end   = *(void ***)((char *)mm + 0x68);
    if (!begin || !end || end <= begin) return 0;
    for (void **it = begin; it < end; it++) {
        void *m = *it;
        if (!m || !s_MenuBase_IsVisible(m)) continue;
        const char *name = (const char *)m + 8;
        if (!is_hud_menu_name(name) && !is_ingame_only_menu(name)) {
            return 1;
        }
    }
    return 0;
}

static void get_root_viewport(int *out_w, int *out_h) {
    int vw = 960, vh = 544;
    if (s_gameswf_root) {
        int w = *(int *)((char *)s_gameswf_root + 0x1c);
        int h = *(int *)((char *)s_gameswf_root + 0x20);
        if (w > 0 && h > 0) {
            vw = w;
            vh = h;
        }
    }
    *out_w = vw;
    *out_h = vh;
}

static int char_can_handle_mouse(void *ch) {
    uintptr_t vptr = *(uintptr_t *)ch;
    typedef int (*can_handle_fn)(void *);
    can_handle_fn fn = *(can_handle_fn *)(vptr + 0x15c);
    return fn ? fn(ch) : 0;
}

static void char_get_bound(void *ch, gameswf_rect *r) {
    uintptr_t vptr = *(uintptr_t *)ch;
    typedef void (*get_bound_fn)(void *, gameswf_rect *);
    get_bound_fn fn = *(get_bound_fn *)(vptr + 0x12c);
    if (fn) fn(ch, r);
}

static int compute_screen_rect(void *ch, float *x0, float *y0, float *x1, float *y1) {
    if (!s_gameswf_root || !s_gameswf_char_get_world_matrix ||
        !s_gameswf_matrix_transform || !s_gameswf_root_logical_to_screen) {
        return 0;
    }

    gameswf_rect r = { 0.0f, 0.0f, 0.0f, 0.0f };
    char_get_bound(ch, &r);
    if (r.x_min >= r.x_max || r.y_min >= r.y_max) return 0;

    // m_parent is weak_ptr<character> at +0x3c (weak_proxy*) and +0x40 (character*).
    void *proxy  = *(void **)((char *)ch + 0x3c);
    void *parent = *(void **)((char *)ch + 0x40);
    if (parent && proxy && *(unsigned char *)((char *)proxy + 4) != 0) {
        void *mat = s_gameswf_char_get_world_matrix(parent);
        if (mat) {
            s_gameswf_matrix_transform(mat, &r);
        }
    }

    gameswf_point p0 = { r.x_min, r.y_min };
    gameswf_point p1 = { r.x_max, r.y_max };
    s_gameswf_root_logical_to_screen(s_gameswf_root, &p0);
    s_gameswf_root_logical_to_screen(s_gameswf_root, &p1);

    float sx0 = p0.x < p1.x ? p0.x : p1.x;
    float sx1 = p0.x > p1.x ? p0.x : p1.x;
    float sy0 = p0.y < p1.y ? p0.y : p1.y;
    float sy1 = p0.y > p1.y ? p0.y : p1.y;

    int vw, vh;
    get_root_viewport(&vw, &vh);
    float w = sx1 - sx0;
    float h = sy1 - sy0;
    if (w < 6.0f || h < 6.0f) return 0;
    if (w * h > 0.65f * (float)vw * (float)vh) return 0;

    float cx = (sx0 + sx1) * 0.5f;
    float cy = (sy0 + sy1) * 0.5f;
    if (cx < 0.0f || cx > (float)vw || cy < 0.0f || cy > (float)vh) return 0;

    *x0 = sx0;
    *y0 = sy0;
    *x1 = sx1;
    *y1 = sy1;
    return 1;
}

static void collect_buttons_rec(void *ch, int depth) {
    if (!ch || depth > 16 || s_button_count >= MAX_NAV_BUTTONS) return;
    if (*(unsigned char *)((char *)ch + 0x9b) == 0) return; // m_visible == false

    const char *name = char_name(ch);
    if (is_hud_menu_name(name)) return;

    uintptr_t vptr = *(uintptr_t *)ch;
    int is_sprite = (s_vptr_sprite && vptr == s_vptr_sprite);
    int is_button = (s_vptr_button && vptr == s_vptr_button);

    if (is_button || (is_sprite && char_can_handle_mouse(ch))) {
        float x0, y0, x1, y1;
        if (compute_screen_rect(ch, &x0, &y0, &x1, &y1)) {
            NavButton *b = &s_buttons[s_button_count++];
            b->ch = ch;
            b->x0 = x0;
            b->y0 = y0;
            b->x1 = x1;
            b->y1 = y1;
            b->cx = (x0 + x1) * 0.5f;
            b->cy = (y0 + y1) * 0.5f;
            return;
        }
    }

    if (is_sprite) {
        int count = *(int *)((char *)ch + 0xac);
        void **list = *(void ***)((char *)ch + 0xa8);
        if (list && count > 0 && count < 512) {
            for (int i = 0; i < count; i++) {
                collect_buttons_rec(list[i], depth + 1);
            }
        }
    }
}

static void refresh_buttons(void) {
    int prev_count = s_button_count;
    s_button_count = 0;
    if (!s_gameswf_root || !s_gameswf_root_get_root_movie) return;
    void *movie = s_gameswf_root_get_root_movie(s_gameswf_root);
    if (!movie) return;

    int count = *(int *)((char *)movie + 0xac);
    void **list = *(void ***)((char *)movie + 0xa8);
    if (list && count > 0 && count < 512) {
        for (int i = 0; i < count; i++) {
            collect_buttons_rec(list[i], 0);
        }
    }
    if (s_button_count != prev_count) {
        l_warn("[menu_nav] detected %d clickable button(s) (root_movie=%p, children=%d)",
               s_button_count, movie, count);
        for (int i = 0; i < s_button_count && i < 8; i++) {
            const char *nm = char_name(s_buttons[i].ch);
            l_warn("[menu_nav]   btn[%d] '%s' rect=(%.1f,%.1f)-(%.1f,%.1f)",
                   i, nm ? nm : "?", s_buttons[i].x0, s_buttons[i].y0, s_buttons[i].x1, s_buttons[i].y1);
        }
    }
}

static int find_button_index(void *ch) {
    if (!ch) return -1;
    for (int i = 0; i < s_button_count; i++) {
        if (s_buttons[i].ch == ch) return i;
    }
    return -1;
}

static int nav_first_button(void) {
    int best = -1;
    for (int i = 0; i < s_button_count; i++) {
        if (best < 0 ||
            s_buttons[i].cy < s_buttons[best].cy - 4.0f ||
            (fabsf(s_buttons[i].cy - s_buttons[best].cy) <= 4.0f &&
             s_buttons[i].cx < s_buttons[best].cx)) {
            best = i;
        }
    }
    return best;
}

static int nav_find_next(int from, int dir) {
    if (from < 0 || from >= s_button_count) return -1;
    float fx = s_buttons[from].cx;
    float fy = s_buttons[from].cy;
    int best = -1;
    float best_score = 0.0f;

    for (int i = 0; i < s_button_count; i++) {
        if (i == from) continue;
        float dx = s_buttons[i].cx - fx;
        float dy = s_buttons[i].cy - fy;
        float along, across;
        switch (dir) {
        case DIR_UP:    along = -dy; across = fabsf(dx); break;
        case DIR_DOWN:  along =  dy; across = fabsf(dx); break;
        case DIR_LEFT:  along = -dx; across = fabsf(dy); break;
        default:        along =  dx; across = fabsf(dy); break;
        }
        if (along < 4.0f) continue;
        float score = along + across * 2.5f;
        if (best < 0 || score < best_score) {
            best = i;
            best_score = score;
        }
    }
    return best;
}

static int pick_dir(uint32_t dirs) {
    if (dirs & SCE_CTRL_UP)    return DIR_UP;
    if (dirs & SCE_CTRL_DOWN)  return DIR_DOWN;
    if (dirs & SCE_CTRL_LEFT)  return DIR_LEFT;
    if (dirs & SCE_CTRL_RIGHT) return DIR_RIGHT;
    return -1;
}

static void end_nav_touch(void) {
    if (s_touch_active && s_nativeOnTouch) {
        s_nativeOnTouch(&jni, NULL, 0, s_touch_lx, s_touch_ly, 0, 0, 0);
        s_touch_active = 0;
    }
}

static void begin_nav_touch_on(const NavButton *b) {
    if (!b || !s_nativeOnTouch) return;
    int vw, vh;
    get_root_viewport(&vw, &vh);
    int lx = (int)(b->cx * LOGICAL_TOUCH_W / (float)vw + 0.5f);
    int ly = (int)(b->cy * LOGICAL_TOUCH_H / (float)vh + 0.5f);
    if (lx < 0) lx = 0;
    if (lx >= (int)LOGICAL_TOUCH_W) lx = (int)LOGICAL_TOUCH_W - 1;
    if (ly < 0) ly = 0;
    if (ly >= (int)LOGICAL_TOUCH_H) ly = (int)LOGICAL_TOUCH_H - 1;
    s_touch_lx = lx;
    s_touch_ly = ly;
    s_nativeOnTouch(&jni, NULL, 1, lx, ly, 0, 0, 0);
    s_touch_active = 1;
}

void menu_nav_init(void) {
    s_MenuManager_GetInstance = (void *)so_symbol(&so_mod, "_ZN11MenuManager11GetInstanceEv");
    s_MenuBase_IsVisible      = (void *)so_symbol(&so_mod, "_ZNK8MenuBase9IsVisibleEv");
    s_nativeOnTouch           = (void *)so_symbol(&so_mod, "Java_com_gameloft_android_GAND_GloftD2SS_GameGLSurfaceView_nativeOnTouch");

    s_gameswf_root_get_root_movie   = (void *)so_symbol(&so_mod, "_ZN7gameswf4root14get_root_movieEv");
    s_gameswf_char_get_world_matrix = (void *)so_symbol(&so_mod, "_ZN7gameswf9character16get_world_matrixEv");
    s_gameswf_matrix_transform      = (void *)so_symbol(&so_mod, "_ZNK7gameswf6matrix9transformEPNS_4rectE");
    s_gameswf_root_logical_to_screen = (void *)so_symbol(&so_mod, "_ZN7gameswf4root17logical_to_screenERNS_5pointE");

    uintptr_t tv_sprite = (uintptr_t)so_symbol(&so_mod, "_ZTVN7gameswf15sprite_instanceE");
    uintptr_t tv_button = (uintptr_t)so_symbol(&so_mod, "_ZTVN7gameswf25button_character_instanceE");
    if (tv_sprite) s_vptr_sprite = tv_sprite + 8;
    if (tv_button) s_vptr_button = tv_button + 8;

    uintptr_t fn_display = (uintptr_t)so_symbol(&so_mod, "_ZN7gameswf4root7displayEv");
    if (fn_display) {
        s_hook_root_display = hook_addr(fn_display, (uintptr_t)&hook_gameswf_root_display);
    }
    l_info("[menu_nav] initialized (sprite_vptr=0x%08X button_vptr=0x%08X root_display=%p)",
           (unsigned)s_vptr_sprite, (unsigned)s_vptr_button, (void *)fn_display);
}

int menu_nav_update(const SceCtrlData *pad, unsigned int pressed, unsigned int released) {
    // 1) Title screen (menu_splash) & loading screen (menu_Loading): CROSS or START taps to continue.
    if (is_tap_to_continue_menu_visible()) {
        end_nav_touch();
        s_sel = -1;
        s_button_count = 0;

        if ((pressed & (SCE_CTRL_CROSS | SCE_CTRL_START)) && !s_splash_touch_active) {
            if (s_nativeOnTouch) {
                s_nativeOnTouch(&jni, NULL, 1, 480, 320, 0, 0, 0);
                s_splash_touch_active = 1;
            }
        }
        if (s_splash_touch_active && !(pad->buttons & (SCE_CTRL_CROSS | SCE_CTRL_START))) {
            if (s_nativeOnTouch) {
                s_nativeOnTouch(&jni, NULL, 0, 480, 320, 0, 0, 0);
            }
            s_splash_touch_active = 0;
        }
        return 1;
    }

    if (s_splash_touch_active) {
        if (s_nativeOnTouch) {
            s_nativeOnTouch(&jni, NULL, 0, 480, 320, 0, 0, 0);
        }
        s_splash_touch_active = 0;
    }

    if (!menu_nav_is_active()) {
        end_nav_touch();
        s_sel = -1;
        s_button_count = 0;
        s_prev_dirs = 0;
        return 0;
    }

    void *prev_ch = (s_sel >= 0 && s_sel < s_button_count) ? s_buttons[s_sel].ch : NULL;
    refresh_buttons();

    if (s_button_count == 0) {
        end_nav_touch();
        s_sel = -1;
        return 1;
    }

    s_sel = find_button_index(prev_ch);
    if (s_sel < 0) {
        end_nav_touch();
        s_sel = nav_first_button();
    }

    uint32_t dirs = pad->buttons & (SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT);
    uint64_t now = sceKernelGetProcessTimeWide();
    uint32_t new_dirs = dirs & ~s_prev_dirs;
    s_prev_dirs = dirs;

    int dir = -1;
    if (new_dirs) {
        dir = pick_dir(new_dirs);
        s_repeat_at = now + NAV_REPEAT_DELAY;
    } else if (dirs && now >= s_repeat_at) {
        dir = pick_dir(dirs);
        s_repeat_at = now + NAV_REPEAT_RATE;
    }

    if (dir >= 0 && s_sel >= 0) {
        int next = nav_find_next(s_sel, dir);
        if (next >= 0) {
            end_nav_touch();
            s_sel = next;
        }
    }

    if ((pressed & SCE_CTRL_CROSS) && !s_touch_active && s_sel >= 0) {
        begin_nav_touch_on(&s_buttons[s_sel]);
    } else if ((released & SCE_CTRL_CROSS) || !(pad->buttons & SCE_CTRL_CROSS)) {
        end_nav_touch();
    }

    return 1;
}

static void ensure_overlay_program(void) {
    if (s_prog) return;
    static const char *kVS =
        "attribute vec2 aPos;\n"
        "void main() {\n"
        "    gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "}\n";
    static const char *kFS =
        "precision mediump float;\n"
        "uniform vec4 uColor;\n"
        "void main() {\n"
        "    gl_FragColor = uColor;\n"
        "}\n";

    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vs, 1, &kVS, NULL);
    glCompileShader_soloader(vs);

    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fs, 1, &kFS, NULL);
    glCompileShader_soloader(fs);

    s_prog = glCreateProgram();
    glAttachShader(s_prog, vs);
    glAttachShader(s_prog, fs);
    glBindAttribLocation(s_prog, 0, "aPos");
    glLinkProgram_soloader(s_prog);

    glDeleteShader(vs);
    glDeleteShader(fs);

    s_pos_loc = 0;
    s_col_loc = glGetUniformLocation(s_prog, "uColor");
}

static void draw_rect_px(float x0, float y0, float x1, float y1, int vw, int vh,
                         float r, float g, float b, float a) {
    float nx0 = (x0 / (float)vw) * 2.0f - 1.0f;
    float nx1 = (x1 / (float)vw) * 2.0f - 1.0f;
    float ny0 = 1.0f - (y0 / (float)vh) * 2.0f;
    float ny1 = 1.0f - (y1 / (float)vh) * 2.0f;

    const GLfloat verts[8] = {
        nx0, ny0,  nx1, ny0,  nx0, ny1,  nx1, ny1
    };
    glUniform4f(s_col_loc, r, g, b, a);
    glVertexAttribPointer(s_pos_loc, 2, GL_FLOAT, GL_FALSE, 0, verts);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void menu_nav_draw(void) {
    if (s_sel < 0 || s_sel >= s_button_count) {
        return;
    }
    if (!menu_nav_is_active() || is_tap_to_continue_menu_visible()) {
        return;
    }

    ensure_overlay_program();
    if (!s_prog) return;

    const NavButton *b = &s_buttons[s_sel];
    int vw, vh;
    get_root_viewport(&vw, &vh);

    float x0 = b->x0 - 2.0f;
    float y0 = b->y0 - 2.0f;
    float x1 = b->x1 + 2.0f;
    float y1 = b->y1 + 2.0f;

    // Save GL state
    GLboolean savedBlend = glIsEnabled(GL_BLEND);
    GLboolean savedDepth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean savedScissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean savedCull = glIsEnabled(GL_CULL_FACE);
    GLint savedViewport[4];
    glGetIntegerv(GL_VIEWPORT, savedViewport);
    GLint savedProgram = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &savedProgram);
    GLint savedArrayBuffer = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &savedArrayBuffer);

    int rt_w = 960, rt_h = 544;
    glutil_get_render_target_size(&rt_w, &rt_h);
    glViewport(0, 0, rt_w, rt_h);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);

    glUseProgram(s_prog);
    glEnableVertexAttribArray(s_pos_loc);

    // Carnivores-style minimalist white highlight: faint fill while Cross is held + corner brackets
    if (s_touch_active) {
        draw_rect_px(x0, y0, x1, y1, vw, vh, 1.0f, 1.0f, 1.0f, 0.16f);
    }

    const float t = 2.0f;
    float lx = (x1 - x0) * 0.25f;
    float ly = (y1 - y0) * 0.25f;
    if (lx > 12.0f) lx = 12.0f;
    if (ly > 12.0f) ly = 12.0f;
    const float a = 0.78f;

    // Top-left
    draw_rect_px(x0 - t, y0 - t, x0 + lx, y0, vw, vh, 1.0f, 1.0f, 1.0f, a);
    draw_rect_px(x0 - t, y0,     x0,      y0 + ly, vw, vh, 1.0f, 1.0f, 1.0f, a);
    // Top-right
    draw_rect_px(x1 - lx, y0 - t, x1 + t, y0, vw, vh, 1.0f, 1.0f, 1.0f, a);
    draw_rect_px(x1,      y0,     x1 + t, y0 + ly, vw, vh, 1.0f, 1.0f, 1.0f, a);
    // Bottom-left
    draw_rect_px(x0 - t, y1,      x0 + lx, y1 + t, vw, vh, 1.0f, 1.0f, 1.0f, a);
    draw_rect_px(x0 - t, y1 - ly, x0,      y1,     vw, vh, 1.0f, 1.0f, 1.0f, a);
    // Bottom-right
    draw_rect_px(x1 - lx, y1,      x1 + t, y1 + t, vw, vh, 1.0f, 1.0f, 1.0f, a);
    draw_rect_px(x1,      y1 - ly, x1 + t, y1,     vw, vh, 1.0f, 1.0f, 1.0f, a);

    glDisableVertexAttribArray(s_pos_loc);

    // Restore GL state
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedArrayBuffer);
    glUseProgram((GLuint)savedProgram);
    if (savedBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (savedDepth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (savedScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (savedCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);
}
