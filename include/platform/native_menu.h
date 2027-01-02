#ifndef PLATFORM_NATIVE_MENU_H
#define PLATFORM_NATIVE_MENU_H

/* The port's own menu on the machines without a second screen
 * (platform/native_menu.c). */

#include <stdint.h>

struct PlatformInputPadSnapshot;

void NativeMenu_Update(void);
int NativeMenu_OwnsPad(void);
/* The game's own menu waits, neither moved nor drawn, while ours is open. */
int NativeMenu_HoldsGameMenu(void);
void NativeMenu_FilterPad(struct PlatformInputPadSnapshot *pad);
void NativeMenu_Draw(void);
/* The line at the bottom of the main menu that says how to open it. */
void NativeMenu_DrawHint(uint32_t *ot);
/* Every submitted frame: how long since the last one, how much of that was waiting, and whether it was drawn. */
void NativeMenu_NoteFrame(uint64_t periodUs, uint64_t idleUs, int drawn);
/* The frame rate's text. 0 = it is off, or nothing measured yet. */
int NativeMenu_FpsText(char *buf, int bufSize);

#endif
