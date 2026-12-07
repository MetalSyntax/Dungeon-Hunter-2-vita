#ifndef PORT_MENU_H
#define PORT_MENU_H

#include <stdint.h>
#include <psp2/touch.h>

// Gameplay actions with remappable physical buttons (SELECT + START menu).
enum {
    A_ATTACK = 0,
    A_SKILL1,
    A_SKILL2,
    A_SKILL3,
    A_SKILL4,
    A_POTION,
    A_PAUSE,
    A_CHAR_MENU,
    A_COUNT
};

// Scaling filter modes (applied when FBO present is active).
enum {
    FILTER_NEAR = 0,
    FILTER_SMOOTH = 1,
    FILTER_SHARP = 2
};

extern uint32_t g_bind[A_COUNT];   // SCE_CTRL_* mask per action
extern int g_touch_hidden;         // 1 = virtual controls at 1% alpha, 0 = 100%
extern int g_vsync;                // 1 = V-Sync ON, 0 = OFF
extern int g_aspect_original;      // 0 = FULL SCREEN (960x544), 1 = ORIGINAL 3:2 (816x544)
extern int g_filter_mode;          // FILTER_NEAR / FILTER_SMOOTH / FILTER_SHARP

#define ORIG_X 72
#define ORIG_W 816

void port_config_load(void);
void port_config_save(void);
void port_menu_gl_ready(void);

int vita_menu_active(void);
int vita_menu_update(uint32_t held, uint32_t pressed, const SceTouchData *touch);
void vita_menu_render(void);
void vita_menu_mark_stable(void);

void menu_open(void);
int menu_active(void);
int menu_quit_requested(void);
// Runs one menu frame. Returns 1 if it drew (caller must gl_swap()).
int menu_frame(void);

#endif // PORT_MENU_H
