#ifndef MENU_NAV_H
#define MENU_NAV_H

#include <psp2/ctrl.h>

/**
 * @brief Resolves GameSWF / MenuManager symbols and installs the root::display hook.
 */
void menu_nav_init(void);

/**
 * @brief Returns 1 if a Flash menu (including title/splash) is currently visible,
 *        0 if gameplay (no non-HUD menu) is active.
 */
int menu_nav_is_active(void);

/**
 * @brief Processes D-Pad / Cross input while a menu or title screen is active.
 * @return 1 if menu_nav handled input this frame (caller should suppress gameplay
 *         D-Pad / action-button / stick handling), 0 otherwise.
 */
int menu_nav_update(const SceCtrlData *pad, unsigned int pressed, unsigned int released);

/**
 * @brief Draws Carnivores-style minimalist white corner brackets (and faint fill
 *        while Cross is held) over the selected Flash menu button.
 *        Call right after nativeRender() and before gl_swap().
 */
void menu_nav_draw(void);

#endif // MENU_NAV_H
