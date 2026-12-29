#ifndef PLATFORM_NATIVE_MP_TEST_H
#define PLATFORM_NATIVE_MP_TEST_H

// --mp-test: a scripted multiplayer race without anybody at the pads (native_mp_test.c).
extern int g_nativeTurbo;

void NativeMpTest_ConfigureFromArgs(int argc, char **argv);
int NativeMpTest_BeginFrame(void);

#endif
