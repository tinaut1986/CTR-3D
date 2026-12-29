#ifndef PLATFORM_NATIVE_NETMENU_H
#define PLATFORM_NATIVE_NETMENU_H

/* The multiplayer panel of the machines without a second screen
 * (platform/native_netmenu.c). */

#include <stdint.h>

struct PlatformInputPadSnapshot;

void NativeNetMenu_Update(void);
int NativeNetMenu_OwnsPad(void);
void NativeNetMenu_FilterPad(struct PlatformInputPadSnapshot *pad);
void NativeNetMenu_Draw(uint32_t *ot);

#endif
