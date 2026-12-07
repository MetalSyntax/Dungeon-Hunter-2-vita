/*
 * Port options / extras menu adapter (SELECT + START), delegating to
 * the shared menu-extras-vita module (vita_menu.h).
 *
 * Keeps all external symbols/APIs declared in port_menu.h intact for the
 * rest of the Dungeon Hunter 2 port.
 */
#include "port_menu.h"
#include "vita_menu.h"
#include "utils/logger.h"

#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <string.h>

extern void vglWaitVblankStart(GLboolean enable);

extern const unsigned char font8x8[256 * 8];
const struct {
    const unsigned char *glyphs;
} psvDebugScreenFont = { font8x8 };

#define BTN_L (SCE_CTRL_LTRIGGER | SCE_CTRL_L1)
#define BTN_R (SCE_CTRL_RTRIGGER | SCE_CTRL_R1)

static const vita_menu_action_t dh2_actions[A_COUNT] = {
    [A_ATTACK]    = { "Primary attack",     SCE_CTRL_CROSS,    A_ATTACK },
    [A_SKILL1]    = { "Skill 1 (cyan)",     SCE_CTRL_SQUARE,   A_SKILL1 },
    [A_SKILL2]    = { "Skill 2 (golden)",   SCE_CTRL_TRIANGLE, A_SKILL2 },
    [A_SKILL3]    = { "Skill 3 (blue)",     SCE_CTRL_CIRCLE,   A_SKILL3 },
    [A_SKILL4]    = { "Skill 4 (3rd active)", BTN_L,           A_SKILL4 },
    [A_POTION]    = { "Health potion",      BTN_R,             A_POTION },
    [A_PAUSE]     = { "Pause menu",         SCE_CTRL_START,    A_PAUSE },
    [A_CHAR_MENU] = { "Character menu",     SCE_CTRL_SELECT,   A_CHAR_MENU },
};

uint32_t g_bind[A_COUNT];
int g_touch_hidden = 1;
int g_vsync = 0;
int g_aspect_original = 0;
int g_filter_mode = FILTER_SMOOTH;

static int s_gl_ready = 0;
static uint32_t s_prev_buttons = 0;

static void sync_from_cfg(const vita_menu_config_t *cfg, void *user_ctx) {
    (void)user_ctx;
    if (!cfg) return;

    for (int i = 0; i < A_COUNT; i++) {
        g_bind[i] = cfg->bindings[i];
    }
    g_touch_hidden = !cfg->vbuttons_visible;
    g_aspect_original = cfg->aspect_original ? 1 : 0;
    g_filter_mode = cfg->filter_nearest ? FILTER_NEAR : FILTER_SMOOTH;

    if (g_vsync != (cfg->vsync ? 1 : 0)) {
        g_vsync = cfg->vsync ? 1 : 0;
        if (s_gl_ready) {
            vglWaitVblankStart(g_vsync ? GL_TRUE : GL_FALSE);
        }
    }
}

void port_config_save(void) {
    vita_menu_save();
}

void port_config_load(void) {
    vita_menu_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.game_title = "DUNGEON HUNTER 2";
    desc.data_slug = "dungeon-hunter-2";
    desc.app_version = "1.0.0";
    desc.github_repo = "MetalSyntax/Dungeon-Hunter-2-vita";
    desc.base_w = 0;
    desc.base_h = 0;
    desc.capabilities = VITA_CAP_VBUTTONS |
                        VITA_CAP_ASPECT |
                        VITA_CAP_FILTER |
                        VITA_CAP_MSAA |
                        VITA_CAP_SHADER |
                        VITA_CAP_VSYNC |
                        VITA_CAP_FPS_COUNTER |
                        VITA_CAP_POWER_PROFILE |
                        VITA_CAP_GITHUB_UPDATE |
                        VITA_CAP_GITHUB_ISSUE;
    desc.actions = dh2_actions;
    desc.num_actions = A_COUNT;
    desc.on_apply = sync_from_cfg;
    desc.user_ctx = NULL;

    vita_menu_init(&desc);
    const vita_menu_config_t *cfg = vita_menu_get_config();
    g_vsync = cfg->vsync ? 1 : 0;
    sync_from_cfg(cfg, NULL);

    l_info("[port_menu] config: touch=%s vsync=%d aspect=%d filter=%d msaa=%d",
           g_touch_hidden ? "hidden" : "shown", g_vsync, g_aspect_original,
           g_filter_mode, cfg->msaa);
}

void port_menu_gl_ready(void) {
    s_gl_ready = 1;
    vglWaitVblankStart(g_vsync ? GL_TRUE : GL_FALSE);
}

void menu_open(void) {
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    s_prev_buttons = pad.buttons;
    vita_menu_open();
}

int menu_active(void) {
    return vita_menu_active();
}

int menu_quit_requested(void) {
    return 0;
}

int menu_frame(void) {
    SceCtrlData pad;
    SceTouchData touch;
    memset(&pad, 0, sizeof(pad));
    memset(&touch, 0, sizeof(touch));
    if (sceCtrlPeekBufferPositiveExt2(0, &pad, 1) <= 0) {
        sceCtrlPeekBufferPositive(0, &pad, 1);
    }
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) < 1) {
        touch.reportNum = 0;
    }

    uint32_t pressed = pad.buttons & ~s_prev_buttons;
    s_prev_buttons = pad.buttons;

    vita_menu_update(pad.buttons, pressed, &touch);
    if (vita_menu_active()) {
        vita_menu_render();
        return 1;
    }
    return 0;
}
