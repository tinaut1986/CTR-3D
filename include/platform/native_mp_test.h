#ifndef PLATFORM_NATIVE_MP_TEST_H
#define PLATFORM_NATIVE_MP_TEST_H

// --mp-test: a scripted multiplayer race without anybody at the pads (native_mp_test.c).
extern int g_nativeTurbo;

void NativeMpTest_ConfigureFromArgs(int argc, char **argv);
int NativeMpTest_BeginFrame(void);

// The same between processes (net=1): the pad of this one, and its log.
struct PlatformInputPadSnapshot;
struct GameTracker;
void NativeMpTest_NetPad(unsigned frame, int player, struct PlatformInputPadSnapshot *pad);
void NativeMpTest_Drive(struct GameTracker *gGT, int player, unsigned raceFrame, struct PlatformInputPadSnapshot *pad);
int NativeMpTest_NetSlow(unsigned frame, int slow);
void NativeMpTest_NetFrame(unsigned frame);

#endif
