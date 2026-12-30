#ifndef VITA_BACKEND_H
#define VITA_BACKEND_H

/*
 * PS Vita system layer. Like the 3DS backend it is its own translation unit, so
 * the SDK's headers never meet the decompilation's. Only plain scalars and
 * pointers cross this file.
 */

/* Everything the game reads and writes lives here. */
#define VITA_DATA_DIR "ux0:data/ctr3d"
/* CTR: High Octane's folder; its disc image is read when ours is not there. */
#define VITA_SHARED_DIR "ux0:data/ctr"

#define VITA_SCREEN_W 960
#define VITA_SCREEN_H 544

/* The game's entry point (main.c); it runs on its own thread, with a big stack. */
int CTR_VitaMain(int argc, char *argv[]);

/* Clocks and the log's folder. */
void Vita_EarlyInit(void);
/* Starts vitaGL. 0 when it could not. */
int Vita_GlInit(void);
/* Whether the console has the shader compiler that vitaGL needs. */
int Vita_HasShaderCompiler(void);
void Vita_GlSwap(void);
/* Texture `to` becomes the memory of texture `from`, two bytes a texel, read as 5 bits a colour and 1 of alpha. Leaves
 * `to` bound. To repeat when `from` is given other memory. */
void Vita_GlShareAsColours(unsigned int from, unsigned int to);
/* The bound texture of two bytes a texel read so, in its own memory. 0 = it has none. */
int Vita_GlAsColours(void);
/* Texels into the bound texture, at once: the GPU may be reading it. */
void Vita_GlWriteTexels(int x, int y, int w, int h, const unsigned short *texels);
/* The log's file, written by a thread of its own. LogLine waits for the card only with `urgent`; 0 = no thread. */
int Vita_LogOpen(const char *path);
int Vita_LogLine(const char *text, int urgent);
void Vita_LogClose(void);
/* A line on the debug console, for what happens before the log exists. */
void Vita_DebugLog(const char *line);
/* A message on the screen, until the player closes it. For before the game starts. */
void Vita_ShowError(const char *text);
/* Starts the console's network once. Returns 0 when it is not available. */
int Vita_NetEnsure(void);
/* The Wi-Fi's broadcast address in network byte order, 0 without Wi-Fi. */
unsigned int Vita_NetBroadcastIp(void);
/* The console's user name, plain ASCII only. Returns its length. */
int Vita_UserName(char *out, int size);

#endif
