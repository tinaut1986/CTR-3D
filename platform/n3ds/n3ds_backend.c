/*
 * libctru side of the backend boundary. This file is its own translation unit
 * and must never include game headers -- see n3ds_backend.h for why.
 */

#include <3ds.h>
#include <citro3d.h>
#include <malloc.h>
#include <netinet/in.h> /* full struct in_addr for __3dslink_host (3dslink.h only forward-declares it) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h> /* mkdir -- the app data dir */
#include <unistd.h> /* fsync -- the SD log's timed durability commit */

#include "n3ds_backend.h"
#include "n3ds_beat.h"
#include "n3ds_bottomui.h"
#include "n3ds_debuglink.h"
#include "n3ds_ftp.h"
#include "updater.h"
#include "n3ds_render_thread.h" /* N3DS_RenderWorkerIsSelf -- which thread the frame-begin guard is running on */
#include "ctr_shbin.h"
#ifdef CTR_NATIVE_TRACK_RENDERER
/* Rung 3a step 2's sibling shader, built by the exact same picasso -> bin2s
 * pipeline as ctr_shbin.h above (CMakeLists.txt, guarded by the same
 * CTR_NATIVE_TRACK_RENDERER option) -- see platform/n3ds/shaders/ctr_track.v.pica. */
#include "ctr_track_shbin.h"
#endif
#ifdef CTR_NATIVE_MODEL_RENDERER
/* Rung 2's model shader, same picasso -> bin2s pipeline, guarded by the same
 * CTR_NATIVE_MODEL_RENDERER option -- see platform/n3ds/shaders/ctr_model.v.pica. */
#include "ctr_model_shbin.h"
#endif

/*
 * Diagnostics go to two places because neither alone is sufficient:
 *   - svcOutputDebugString, which Luma surfaces on hardware, but which Azahar's
 *     release build compiles out (its LOG_DEBUG is stripped).
 *   - an absolute-path file on the SD card, which survives on both and can be
 *     read back from the host without a screenshot. The path is absolute
 *     because the working directory is not dependable this early.
 */
#define N3DS_LOG_PATH "sdmc:/ctr3ds.log"
#define N3DS_LOG_PREV_PATH "sdmc:/ctr3ds-prev.log"

static FILE *s_logFile = NULL;

/*
 * Guards N3DS_DebugLog's buffered-sink append + throttled-flush block
 * (stderr and s_logFile's fputs/fputc, the shared flush-gate timestamp, and
 * the [LOGFLUSH] accumulators N3DS_LogFlushStats drains). svcOutputDebugString
 * needs no lock -- it is a syscall, not buffered stdio.
 *
 * N3DS_DebugLog has three legitimate callers -- the game thread, the render
 * worker (N3DS_GuardedFrameBegin's stall logging), and the audio thread (the
 * [BEAT] watchdog) -- so two threads can genuinely append to the SAME FILE*
 * at once. devkitARM's newlib does not lock stdio's internal buffer state
 * across threads, so an unguarded concurrent fputs/fflush pair here would
 * race on that buffer's write pointer. Initialized in N3DS_EarlyInit, before
 * any other thread exists.
 */
static LightLock s_logBufferLock;
/* The SD FILE itself under the async writer (see N3DS_LogDrainFileLocked):
 * taken before s_logBufferLock, never after it. */
static LightLock s_logFileLock;
/* Rosalina-freeze bisect: 1 = stop emitting svcOutputDebugString (the SD and
 * netload sinks are unaffected). dumpreq `dbgoff`. */
static int s_logSvcOff = 0;

/*
 * 3dslink netload stderr streaming: when sent over Wi-Fi via 3dslink, HBL
 * records the sender's IP in __3dslink_host; connect a TCP stream back to it
 * (3dslink must run with -s) and point stderr at it so every log line
 * mirrors to the PC live. stdout stays the bottom-screen console; SD-card /
 * Azahar launches have s_addr == 0 and skip this.
 */
#define N3DS_SOC_ALIGN       0x1000
#define N3DS_SOC_BUFFER_SIZE 0x100000

static u32 *s_socBuffer = NULL;
static int s_netloadStreamActive = 0;

int N3DS_NetloadStreamActive(void)
{
	return s_netloadStreamActive;
}

int N3DS_SdLogEnabled(void)
{
	extern int g_dbg_sdLog;

	return g_dbg_sdLog;
}

void N3DS_SetSdLogEnabled(int enabled)
{
	extern int g_dbg_sdLog;

	g_dbg_sdLog = (enabled != 0);
}

/* GPU state shared with the exit path; see N3DS_GpuAptHook. */
static volatile int s_frameOpen; /* defined with its users below */
static volatile int s_gpuHold;   /* suspended: no new frame */
static volatile int s_gpuGone;   /* the system closed the app: the GPU is not ours */
static volatile int s_beginActive;

static void N3DS_NetloadStreamExit(void)
{
	/* Not after the system closed the app (HOME -> Close): socExit never
	 * returned there with a client connected in the owner's other ports; the
	 * kernel closes the session with the process. */
	if ((s_socBuffer != NULL) && !N3DS_FtpActive() && !Updater_Active() && !s_gpuGone)
	{
		socExit();
	}
}

/*
 * The one socInit of the process, shared by the 3dslink stream and the FTP
 * server (n3ds_ftp.c). Call from the main thread before the worker threads
 * exist; later calls are a no-op. Returns nonzero when the socket service is up.
 */
int N3DS_NetEnsureSoc(void)
{
	if (s_socBuffer != NULL)
	{
		return 1;
	}

	s_socBuffer = (u32 *)memalign(N3DS_SOC_ALIGN, N3DS_SOC_BUFFER_SIZE);
	if (s_socBuffer == NULL)
	{
		return 0;
	}

	if (R_FAILED(socInit(s_socBuffer, N3DS_SOC_BUFFER_SIZE)))
	{
		free(s_socBuffer);
		s_socBuffer = NULL;
		return 0;
	}

	atexit(N3DS_NetloadStreamExit);
	return 1;
}

static void N3DS_NetloadStreamInit(void)
{
	if (__3dslink_host.s_addr == 0)
	{
		return;
	}

	if (!N3DS_NetEnsureSoc())
	{
		return;
	}

	/* stderr only: stdout must stay the bottom-screen console. If the host
	 * isn't listening (3dslink without -s) this fails fast and boot proceeds
	 * with the socket service up but no stream -- harmless. */
	if (link3dsConnectToHost(false, true) < 0)
	{
		return;
	}

	/* Batch the stream: newlib's stderr is unbuffered, so every log line is a
	 * synchronous soc:u send, and each send is a chance for a transient WiFi
	 * failure to kill the whole stream. Buffer + the shared 2s timed flush in
	 * N3DS_DebugLog turns that into one send per window batch; must precede
	 * the first stderr write, hence before the active flag flips (every
	 * stream write is gated on it). svcOutputDebugString stays the per-line
	 * instant trail for crash forensics. */
	setvbuf(stderr, NULL, _IOFBF, 8192);

	s_netloadStreamActive = 1;
}

/* One failed open, not one per line: an unwritable card would otherwise cost
 * an SD round trip for every message. Matches the single attempt the eager
 * open used to make. */
static int s_logOpenFailed = 0;

/*
 * Opens the SD log on the first message that is actually going to be written,
 * so a build with logging off leaves no ctr3ds.log on the card at all. Callers
 * must hold s_logBufferLock: every other s_logFile touch in this file does,
 * and two threads log concurrently.
 */
static void N3DS_LogOpenFileLocked(void)
{
	if ((s_logFile != NULL) || s_logOpenFailed)
	{
		return;
	}

	/* One-deep rotation BEFORE the truncating open: "w" wipes the previous
	 * run's log, so a crash -> relaunch sequence would otherwise truncate
	 * the crashed run's log before it can be read. Keeps exactly the last
	 * two, never grows unbounded. */
	remove(N3DS_LOG_PREV_PATH);
	rename(N3DS_LOG_PATH, N3DS_LOG_PREV_PATH);

	s_logFile = fopen(N3DS_LOG_PATH, "w");
	if (s_logFile != NULL)
	{
		/* 16KB stdio buffer: at the stats block's ~2-3KB/s the default ~1KB
		 * buffer would auto-flush (an SD stall) mid-window anyway, defeating
		 * the timed flush in N3DS_DebugLog. */
		setvbuf(s_logFile, NULL, _IOFBF, 16384);
	}
	else
	{
		s_logOpenFailed = 1;
	}
}

/*
 * The port's small settings file, sdmc:/3ds/ctr_native/ctr3d.cfg: "key=value"
 * lines (ftp, btmmap, stereo, cpu804), written by the bottom UI's toggles and
 * read once at boot. Same directory as the saves and assets, so the app's data
 * lives in one fixed place whether it was started as a .3dsx or an installed
 * CIA. Missing file or key = the built-in default.
 */
/* Room for every key the port uses (22 today) and more: past this, Load drops
 * the file's later lines and Set refuses new keys, so options silently stop
 * being saved. It was 8 until v0.3.4, which lost every option set after the
 * eighth (crisptext, stereo, the bottom-HUD keys...). */
#define N3DS_CFG_MAX 48
static struct
{
	char key[12];
	int value;
} s_cfg[N3DS_CFG_MAX];
static int s_cfgCount = 0;

static void N3DS_ConfigLoad(void)
{
	FILE *f = fopen(N3DS_APP_DIR "/ctr3d.cfg", "rb");
	char line[48];

	if (f == NULL)
	{
		return;
	}
	while ((fgets(line, sizeof(line), f) != NULL) && (s_cfgCount < N3DS_CFG_MAX))
	{
		char *eq = strchr(line, '=');

		if (eq == NULL)
		{
			continue;
		}
		*eq = '\0';
		snprintf(s_cfg[s_cfgCount].key, sizeof(s_cfg[0].key), "%.11s", line);
		s_cfg[s_cfgCount].value = atoi(eq + 1);
		s_cfgCount++;
	}
	fclose(f);
}

int N3DS_ConfigGet(const char *key, int def)
{
	int i;

	for (i = 0; i < s_cfgCount; i++)
	{
		if (strcmp(s_cfg[i].key, key) == 0)
		{
			return s_cfg[i].value;
		}
	}
	return def;
}

static void N3DS_ConfigWrite(void)
{
	FILE *f = fopen(N3DS_APP_DIR "/ctr3d.cfg", "wb");
	int i;

	if (f != NULL)
	{
		for (i = 0; i < s_cfgCount; i++)
		{
			fprintf(f, "%s=%d\n", s_cfg[i].key, s_cfg[i].value);
		}
		fclose(f);
	}
}

/* Before a relaunch/exit: the settings file is current even if a Set was lost. */
void N3DS_ConfigFlush(void)
{
	if (s_cfgCount > 0)
	{
		N3DS_ConfigWrite();
	}
}

void N3DS_ConfigSet(const char *key, int value)
{
	int i;

	for (i = 0; i < s_cfgCount; i++)
	{
		if (strcmp(s_cfg[i].key, key) == 0)
		{
			break;
		}
	}
	if (i == s_cfgCount)
	{
		if (s_cfgCount >= N3DS_CFG_MAX)
		{
			return;
		}
		snprintf(s_cfg[i].key, sizeof(s_cfg[0].key), "%.11s", key);
		s_cfgCount++;
	}
	s_cfg[i].value = value;
	N3DS_ConfigWrite();
}

/*
 * Old-3DS simulation on a New 3DS (see docs/3DS_PORT.md, "Old 3DS").
 *
 * Switched on by an `o3ds-sim.txt` in the app dir (DEBUG > ACTIONS toggles it)
 * or automatically when a New 3DS runs a legacy-mode CIA (package-cia.sh
 * O3DS_SIM=1: SystemModeExt Legacy, app region <= 96 MiB). It then
 *   - turns the 804 MHz clock-up (and with it the L2 cache) off at start,
 *   - makes the render worker and the audio worker unavailable, exactly as
 *     the `!isNew3DS` branches do on a real Old 3DS (cores 2/3 do not exist),
 *   - with the file only: parks ballast so heap + linear match a legacy app
 *     region of `mem=NN` MiB (default 80; a legacy-mode CIA already is one).
 * The FTP server and the updater run where a real Old 3DS puts them: core 0,
 * lowest priority, behind the game (n3ds_ftp.c); `ftp=0` in the file turns the
 * server off.
 * File contents: optional words `mem=NN` and `ftp=0`.
 * Memory and threads need a restart; the clock applies at once.
 */
#define N3DS_O3DS_SIM_FILE N3DS_APP_DIR "/o3ds-sim.txt"
#define N3DS_O3DS_SIM_DEFAULT_MIB 80
static int s_o3dsSim = 0;     /* 0 off, 1 flag file, 2 legacy-mode CIA */
static int s_o3dsSimMem = 0;  /* MiB cap to emulate, 0 = none */
static int s_o3dsSimFtp = 1;

void N3DS_O3dsSimInit(void)
{
	bool isNew3DS = false;
	FILE *f;

	APT_CheckNew3DS(&isNew3DS);
	if (!isNew3DS)
	{
		return; /* a real Old 3DS needs no simulation */
	}
	f = fopen(N3DS_O3DS_SIM_FILE, "rb");
	if (f != NULL)
	{
		char buf[128];
		const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
		const char *p;

		fclose(f);
		buf[n] = '\0';
		s_o3dsSim = 1;
		s_o3dsSimMem = N3DS_O3DS_SIM_DEFAULT_MIB;
		p = strstr(buf, "mem=");
		if ((p != NULL) && (atoi(p + 4) >= 40))
		{
			s_o3dsSimMem = atoi(p + 4);
		}
		p = strstr(buf, "ftp=0");
		s_o3dsSimFtp = (p == NULL);
	}
	else if (osGetMemRegionSize(MEMREGION_APPLICATION) <= (96u << 20))
	{
		s_o3dsSim = 2; /* legacy-mode CIA: the region itself is the cap */
	}
	if (s_o3dsSim)
	{
		char msg[160];

		snprintf(msg, sizeof(msg), "[O3DS-SIM] ACTIVE (%s): clock-up off, no core-2/3 workers, ftp %s, memory cap %d MiB%s",
		         (s_o3dsSim == 1) ? "o3ds-sim.txt" : "legacy-mode CIA", s_o3dsSimFtp ? "on" : "off", s_o3dsSimMem,
		         (s_o3dsSim == 2) ? " (real region)" : "");
		N3DS_DebugLog(msg);
	}
}

int N3DS_O3dsSimActive(void)
{
	return s_o3dsSim;
}

int N3DS_O3dsSimFtpAllowed(void)
{
	return !s_o3dsSim || s_o3dsSimFtp;
}

/* Cores 2 and 3 usable: a real New 3DS that is not pretending to be an old one. */
/* CPU -> GPU visibility of a range the CPU wrote: the kernel's own cache
 * maintenance on the calling core (svcFlushProcessDataCache), not
 * GSPGPU_FlushDataCache, which is an IPC request that GSP serves on core 1 --
 * on an Old 3DS the core the render worker shares with the system, where every
 * such request waited behind it. Same operation (GSP makes this very call for
 * us); GSP's path stays the fallback should the kernel refuse it. */
void N3DS_FlushDcache(const void *addr, unsigned size)
{
	if ((addr == NULL) || (size == 0))
	{
		return;
	}
	if (R_FAILED(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)(uintptr_t)addr, (u32)size)))
	{
		GSPGPU_FlushDataCache(addr, (u32)size);
	}
}

int N3DS_ExtraCoresUsable(void)
{
	bool isNew3DS = false;

	APT_CheckNew3DS(&isNew3DS);
	return isNew3DS && !s_o3dsSim;
}

/* cfg `core1`: the share of core 1 the Old-3DS render worker reserves
 * (n3ds_render_thread.c), 0 = no worker (everything on core 0, the old way).
 * The exheader's MaxCpu (ctr3d.rsf) is the ceiling; a refused value falls back
 * to the next lower step there. */
int N3DS_Core1Percent(void)
{
	int pct = N3DS_ConfigGet("core1", 0);
	FILE *f = fopen(N3DS_APP_DIR "/core1.txt", "rb");

	/* Test override: a core1.txt holding the percentage wins over the cfg
	 * (the cfg is rewritten from memory at every relaunch). */
	if (f != NULL)
	{
		int v = 0;

		if (fscanf(f, "%d", &v) == 1)
		{
			pct = v;
		}
		fclose(f);
	}
	if (pct < 0)
	{
		pct = 0;
	}
	if (pct > 80)
	{
		pct = 80;
	}
	return pct;
}

/* DEBUG > ACTIONS: create/remove the flag file. Takes effect at the next start
 * (the clock part is applied here at once). Returns the new state. */
int N3DS_O3dsSimToggleFile(void)
{
	int now = (s_o3dsSim == 1);

	if (s_o3dsSim == 2)
	{
		return 2; /* a legacy-mode CIA is always simulating */
	}
	if (now)
	{
		remove(N3DS_O3DS_SIM_FILE);
		s_o3dsSim = 0;
		N3DS_SetSpeedup(N3DS_ConfigGet("cpu804", 1));
	}
	else
	{
		FILE *f = fopen(N3DS_O3DS_SIM_FILE, "wb");

		if (f != NULL)
		{
			fputs("mem=80\n", f);
			fclose(f);
		}
		s_o3dsSim = 1;
		s_o3dsSimMem = N3DS_O3DS_SIM_DEFAULT_MIB;
		N3DS_SetSpeedup(0);
	}
	return s_o3dsSim;
}

void N3DS_EarlyInit(void)
{
	/* Before anything can call N3DS_DebugLog (the netload-stream connect
	 * message a few lines down does exactly that) and long before any worker
	 * thread exists to contend for it. */
	LightLock_Init(&s_logBufferLock);
	LightLock_Init(&s_logFileLock);

	consoleDebugInit(debugDevice_SVC);

	N3DS_NetloadStreamInit();
	if (s_netloadStreamActive)
	{
		N3DS_DebugLog("[CTR-3DS] netload stderr stream connected");
	}

	/* Saved UI options (the app dir is created on first use: a CIA install has
	 * no folder until something puts one there). */
	mkdir("sdmc:/3ds", 0777);
	mkdir(N3DS_APP_DIR, 0777);
	N3DS_ConfigLoad();
	N3DS_O3dsSimInit();
	{
		extern int g_dbg_stereo;
		extern int g_dbg_hudAutoHide;
		extern int g_dbg_showFps;
		extern int g_cfg_crispText;

		g_dbg_hudAutoHide = N3DS_ConfigGet("hudhide", g_dbg_hudAutoHide);
		g_dbg_showFps = N3DS_ConfigGet("showfps", g_dbg_showFps);
		g_cfg_crispText = (N3DS_ConfigGet("crisptext", g_cfg_crispText) != 0) ? 1 : 0;
		/* 800px wide mode: no menu entry yet (prototype), ctr3d.cfg or dumpreq `wide800 N`. */
		g_cfg_wide800 = N3DS_ConfigGet("wide800", g_cfg_wide800);
		g_cfg_wide800 = ((g_cfg_wide800 >= 0) && (g_cfg_wide800 <= 2)) ? g_cfg_wide800 : 0;
		/* AUTO 3D by default on an Old 3DS / 2DS (and in the simulation): the
		 * right eye yields when it alone costs the frame its cap. A saved
		 * choice wins either way. */
		if (N3DS_FramePaceOldClass())
		{
			extern int g_dbg_c3dFlush;

			g_dbg_stereo = 2;
			/* Frame-end flush of the frame's vertex range only: the whole-heap
			 * flush is a GSP request, and GSP runs on core 1 beside the render
			 * worker, where it cost the worker ~7 ms a frame ([ENDPROF] fend). */
			g_dbg_c3dFlush = 1;
			{
				extern int g_dbg_kartLod;

				/* Rival karts one LOD rung coarser while many are near the camera
				 * (RenderBucket_SelectModelHeader): the race start. */
				g_dbg_kartLod = 1;
			}
		}
		g_dbg_stereo = N3DS_ConfigGet("stereo", g_dbg_stereo);
		/* FRAME SKIP (cfg `fpsmode`: 0 AUTO, 1 30, 2 OFF) replaced FRAME CAP
		 * (`fpscap`: 0 AUTO, 1 30, 2 20): AUTO -> AUTO, 30 -> 30, 20 -> AUTO. */
		{
			const int oldCap = N3DS_ConfigGet("fpscap", 0);

			g_dbg_frameCap = N3DS_ConfigGet("fpsmode", (oldCap == 1) ? 1 : 0);
			if ((g_dbg_frameCap < 0) || (g_dbg_frameCap > 2))
			{
				g_dbg_frameCap = 0;
			}
		}
	}

	/* FTP: debug builds on by default, production only with dev-ftp.txt (see
	 * n3ds_ftp.h). */
	N3DS_FtpBoot();
	/* The in-game updater: loads its channel; nothing starts until the player asks
	 * (or AUTO CHECK on the first frame). */
	Updater_Init();
}

/* Last SD-log flush, in system ticks. Per-LINE fflush stalls gameplay
 * visibly on hardware: each flush pays FAT + card latency (tens of ms), and
 * the stats window emits ~15 lines back-to-back, so every window freezes the
 * frame for a beat. Invisible in Azahar, whose sdmc is a host folder with
 * free flushes. */
static u64 s_logLastFlushTick = 0;

/*
 * SD-card logging master switch, default off: the 3DS SD stack is slow at
 * file work, and N3DS_DebugLog's throttled fflush+fsync runs on the game
 * thread every ~2s, costing one stalled frame per window -- enough to erase
 * the margin to a solid 30fps.
 *
 * Off still leaves svcOutputDebugString per line (free with no debugger
 * attached, and Azahar still captures it) and the whole bottom-screen
 * readout, which is CPU-only. Turn back on when a log is actually wanted --
 * SELECT+R on hardware, dumpreq `sdlog`.
 */
int g_dbg_sdLog = 0;

/* [LOGFLUSH] accumulators -- see the timing block inside N3DS_DebugLog. */
static unsigned s_logFlushWorstUs = 0;
static unsigned s_logFlushTotalUs = 0;
static unsigned s_logFlushCount = 0;

/*
 * Asynchronous SD log (g_dbg_logAsync, dumpreq `logasync`, default on).
 * [LOGFLUSH] worstUs tracked [PACE] maxWorkUs window for window on the Old 3DS
 * (menu: 146 ms flush -> 188 ms frame, 129 -> 171, 127 -> 169; race: up to
 * 285 ms): the 2 s fflush+fsync ran on whichever thread logged, the game
 * thread almost always, and SD latency there is high and variable. Now a
 * logging thread only appends the line to a RAM buffer (s_logBufferLock, a
 * memcpy); a low-priority writer thread swaps the buffer out every ~2 s (or
 * when half full) and does the fwrite + fflush + fsync under s_logFileLock,
 * which no logging thread takes. On core 0 at 0x3E it runs while the game
 * waits for the vblank or the GPU. A full buffer (the writer starved during a
 * load) drains synchronously on the logging thread, the old cost, counted as
 * sync=. Lock order: s_logFileLock before s_logBufferLock, never the reverse.
 * N3DS_LogFlushNow / N3DS_LogCloseFile drain synchronously.
 * [LOGFLUSH] then times the writer's flushes (off the game thread) and adds
 * async=, sync= (game-thread drains) and syncWorstUs=.
 */
#define N3DS_LOG_ABUF_SIZE (64 * 1024)
int g_dbg_logAsync = 1;
static char s_logABuf[2][N3DS_LOG_ABUF_SIZE];
static int s_logABufCur = 0;     /* buffer the logging threads append to */
static size_t s_logABufUsed = 0; /* bytes in s_logABuf[s_logABufCur] */
static Thread s_logWriterThread = NULL;
static int s_logWriterFailed = 0;
static unsigned s_logSyncDrains = 0;
static unsigned s_logSyncWorstUs = 0;
static u64 s_logWriterLastTick = 0;

/* Caller holds s_logFileLock and NOT s_logBufferLock. Swaps the append buffer
 * out and writes it; flushes (fflush + fsync) when `commit`. Returns the
 * microseconds it took. */
static unsigned N3DS_LogDrainFileLocked(int commit)
{
	const u64 t0 = svcGetSystemTick();
	const char *data;
	size_t bytes;
	FILE *f;

	LightLock_Lock(&s_logBufferLock);
	data = s_logABuf[s_logABufCur];
	bytes = s_logABufUsed;
	s_logABufCur ^= 1;
	s_logABufUsed = 0;
	f = s_logFile;
	LightLock_Unlock(&s_logBufferLock);

	if (f != NULL)
	{
		if (bytes != 0)
		{
			fwrite(data, 1, bytes, f);
		}
		if (commit)
		{
			fflush(f);
			fsync(fileno(f));
		}
	}
	return (unsigned)(((svcGetSystemTick() - t0) * 1000000ull) / (u64)SYSCLOCK_ARM11);
}

static void N3DS_LogWriterMain(void *arg)
{
	(void)arg;
	for (;;)
	{
		u64 now;
		int due;

		svcSleepThread(50ll * 1000ll * 1000ll);
		now = svcGetSystemTick();
		LightLock_Lock(&s_logBufferLock);
		due = g_dbg_logAsync && (s_logFile != NULL) && (s_logABufUsed != 0) &&
		      (((now - s_logWriterLastTick) > (SYSCLOCK_ARM11 * 2ull)) || (s_logABufUsed >= (N3DS_LOG_ABUF_SIZE / 2)));
		LightLock_Unlock(&s_logBufferLock);
		if (!due)
		{
			continue;
		}

		LightLock_Lock(&s_logFileLock);
		{
			const unsigned tookUs = N3DS_LogDrainFileLocked(1);

			LightLock_Lock(&s_logBufferLock);
			s_logFlushTotalUs += tookUs;
			if (tookUs > s_logFlushWorstUs)
			{
				s_logFlushWorstUs = tookUs;
			}
			s_logFlushCount++;
			LightLock_Unlock(&s_logBufferLock);
		}
		LightLock_Unlock(&s_logFileLock);
		s_logWriterLastTick = now;
	}
}

/* Caller holds s_logBufferLock. Whether lines go through the writer. */
static int N3DS_LogAsyncActiveLocked(void)
{
	if (!g_dbg_logAsync || s_logWriterFailed)
	{
		return 0;
	}
	if (s_logWriterThread == NULL)
	{
		s_logWriterLastTick = svcGetSystemTick();
		s_logWriterThread = threadCreate(N3DS_LogWriterMain, NULL, 16 * 1024, 0x3E, -2, true);
		if (s_logWriterThread == NULL)
		{
			s_logWriterFailed = 1;
			return 0;
		}
	}
	return 1;
}

void N3DS_DebugLog(const char *msg)
{
	if (msg == NULL)
	{
		return;
	}

	N3DS_BottomUi_LogLine(msg); /* the Debug tab's log view (lock-free ring) */

	if (!s_logSvcOff)
	{
		svcOutputDebugString(msg, (int)strlen(msg));
	}

	/* The render worker logs from the OT walk; if it is ever seen parked
	 * here by the watchdog, the SD flush on another thread is what the
	 * game thread is really waiting for. */
	if (N3DS_RenderWorkerIsSelf())
	{
		N3DS_BeatMark(N3DS_BEAT_THREAD_RENDERWORKER, N3DS_BEAT_WHERE_LOGWAIT);
	}
	LightLock_Lock(&s_logBufferLock);
	if (N3DS_RenderWorkerIsSelf())
	{
		N3DS_BeatMark(N3DS_BEAT_THREAD_RENDERWORKER, N3DS_BEAT_WHERE_OK);
	}

	if (s_netloadStreamActive)
	{
		fputs(msg, stderr);
		fputc('\n', stderr);
	}

	/* g_dbg_sdLog off: no fputs either, not just no flush, and no file. A
	 * buffered write is only free until the 16KB buffer fills, and then stdio
	 * flushes it wherever it happens to be -- mid-corner, unthrottled, exactly
	 * the stall this switch exists to remove. */
	if (g_dbg_sdLog)
	{
		N3DS_LogOpenFileLocked();
	}

	if ((s_logFile != NULL) && g_dbg_sdLog && N3DS_LogAsyncActiveLocked())
	{
		const size_t len = strlen(msg);

		if (s_logABufUsed + len + 1u > (size_t)N3DS_LOG_ABUF_SIZE)
		{
			/* Full: the writer is starved (a load keeps the game thread
			 * busy). Drain here, outside the buffer lock (lock order). */
			unsigned tookUs;

			LightLock_Unlock(&s_logBufferLock);
			LightLock_Lock(&s_logFileLock);
			tookUs = N3DS_LogDrainFileLocked(0);
			LightLock_Unlock(&s_logFileLock);
			LightLock_Lock(&s_logBufferLock);
			s_logSyncDrains++;
			if (tookUs > s_logSyncWorstUs)
			{
				s_logSyncWorstUs = tookUs;
			}
		}
		if (s_logABufUsed + len + 1u <= (size_t)N3DS_LOG_ABUF_SIZE)
		{
			char *dst = &s_logABuf[s_logABufCur][s_logABufUsed];

			memcpy(dst, msg, len);
			dst[len] = '\n';
			s_logABufUsed += len + 1u;
		}
	}
	else if ((s_logFile != NULL) && g_dbg_sdLog)
	{
		fputs(msg, s_logFile);
		fputc('\n', s_logFile);
	}

	/* Flush BOTH buffered sinks at most every ~2s (SD file and the netload
	 * stderr stream -- see the setvbuf in N3DS_NetloadStreamInit). Both are
	 * post-hoc trails that tolerate a bounded tail loss on a hard crash;
	 * svcOutputDebugString above is the per-line instant trail. With the
	 * async writer the SD file is its job; only the stream flushes here. */
	if (((s_logFile != NULL) && g_dbg_sdLog && (s_logWriterThread == NULL || !g_dbg_logAsync)) || s_netloadStreamActive)
	{
		const u64 now = svcGetSystemTick();

		if ((now - s_logLastFlushTick) > (SYSCLOCK_ARM11 * 2ull))
		{
			/* Time the flush itself. Every 64-frame window in the Tubes log
			 * carries exactly ONE frame of 76-176ms, and this 2s-throttled SD
			 * write is the only thing in the build whose cadence matches. One
			 * hitch per window costs ~1.8ms of the window AVERAGE, which is
			 * the whole remaining gap to a solid 30 -- so if this is it,
			 * every perf number we have is carrying our own instrument on
			 * its back. Reported as [LOGFLUSH]. */
			const u64 flushStart = svcGetSystemTick();

			if ((s_logFile != NULL) && g_dbg_sdLog && (s_logWriterThread == NULL || !g_dbg_logAsync))
			{
				fflush(s_logFile);
				/* fflush alone moves bytes into the FS session; the FAT
				 * size/allocation metadata only commits on an fs-level
				 * flush. Without fsync, a hard freeze loses everything
				 * written after the first flush, since the file's
				 * metadata never committed. */
				fsync(fileno(s_logFile));
			}
			if (s_netloadStreamActive)
			{
				fflush(stderr);
			}
			s_logLastFlushTick = now;

			{
				const u64 took = svcGetSystemTick() - flushStart;
				const unsigned tookUs = (unsigned)((took * 1000000ull) / (u64)SYSCLOCK_ARM11);

				s_logFlushTotalUs += tookUs;
				if (tookUs > s_logFlushWorstUs)
				{
					s_logFlushWorstUs = tookUs;
				}
				s_logFlushCount++;
			}
		}
	}

	LightLock_Unlock(&s_logBufferLock);
}

/* Immediate SD commit of everything buffered so far, bypassing the timed
 * flush gate: used the instant a freeze/thaw is detected, because the
 * evidence that the process is still alive afterwards is worthless if it
 * only ever sits in a buffer the next power-cycle discards. */
void N3DS_LogFlushNow(void)
{
	/* File lock first (lock order): the drain writes the async buffer, then
	 * commits; with no async lines it is the old fflush + fsync. */
	LightLock_Lock(&s_logFileLock);
	(void)N3DS_LogDrainFileLocked(1);
	LightLock_Unlock(&s_logFileLock);
}

void N3DS_LogCloseFile(void)
{
	LightLock_Lock(&s_logFileLock);
	(void)N3DS_LogDrainFileLocked(0);
	LightLock_Lock(&s_logBufferLock);
	if (s_logFile != NULL)
	{
		fflush(s_logFile);
		fclose(s_logFile);
		s_logFile = NULL;
	}
	LightLock_Unlock(&s_logFileLock);
	g_dbg_sdLog = 0;
	LightLock_Unlock(&s_logBufferLock);
}

/* Game-side drains of a full async buffer since the last call, and the worst. */
void N3DS_LogAsyncStats(int *async, unsigned *syncDrains, unsigned *syncWorstUs)
{
	LightLock_Lock(&s_logBufferLock);
	*async = (g_dbg_logAsync && (s_logWriterThread != NULL)) ? 1 : 0;
	*syncDrains = s_logSyncDrains;
	*syncWorstUs = s_logSyncWorstUs;
	s_logSyncDrains = 0;
	s_logSyncWorstUs = 0;
	LightLock_Unlock(&s_logBufferLock);
}

void N3DS_LogFlushStats(unsigned *worstUs, unsigned *totalUs, unsigned *count)
{
	LightLock_Lock(&s_logBufferLock);
	*worstUs = s_logFlushWorstUs;
	*totalUs = s_logFlushTotalUs;
	*count = s_logFlushCount;
	s_logFlushWorstUs = 0;
	s_logFlushTotalUs = 0;
	s_logFlushCount = 0;
	LightLock_Unlock(&s_logBufferLock);
}

/*
 * VRAM debug capture (CTR_INTERNAL, texture-corruption diagnostic; part of
 * the dumpreq `capture` set). The renderer TU owns vram[] but the trigger
 * plumbing lives in this TU, which can't see vram[]. So the renderer
 * registers the buffer pointer once and the trigger + fwrite happen here.
 */
static const void *s_dumpVramPtr = NULL;
static unsigned int s_dumpVramBytes = 0;
static const unsigned int *s_dumpFrameCounterPtr = NULL;

void N3DS_DebugSetVRAMForDump(const void *vram, unsigned int bytes, const unsigned int *frameCounter)
{
	s_dumpVramPtr = vram;
	s_dumpVramBytes = bytes;
	s_dumpFrameCounterPtr = frameCounter;
}

#ifdef CTR_INTERNAL
/* Frame number stamped into every capture filename. Fixed names already cost
 * one race capture (overwritten by a later menu capture); the
 * shared stamp also groups the vramdump/atlas/cachemeta files of one capture
 * instant into a self-identifying set. */
static unsigned int N3DS_DebugCaptureFrame(void)
{
	return (s_dumpFrameCounterPtr != NULL) ? *s_dumpFrameCounterPtr : 0u;
}
#endif

#ifdef CTR_INTERNAL
static void N3DS_DebugWriteVRAMDump(void)
{
	FILE *f;
	char path[64];
	char msg[96];

	if ((s_dumpVramPtr == NULL) || (s_dumpVramBytes == 0))
	{
		N3DS_DebugLog("[CTR-3DS] VRAM dump skipped: buffer not registered");
		return;
	}

	snprintf(path, sizeof(path), "sdmc:/vramdump_%u.bin", N3DS_DebugCaptureFrame());
	f = fopen(path, "wb");
	if (f == NULL)
	{
		snprintf(msg, sizeof(msg), "[CTR-3DS] VRAM dump FAILED: fopen %s", path);
		N3DS_DebugLog(msg);
		return;
	}

	fwrite(s_dumpVramPtr, 1, s_dumpVramBytes, f);
	fclose(f);

	snprintf(msg, sizeof(msg), "[CTR-3DS] VRAM dumped to %s (%u bytes)", path, s_dumpVramBytes);
	N3DS_DebugLog(msg);
}
#endif

#ifdef CTR_INTERNAL
/* The CAPTURE button's VRAM file (n3ds_debuglink.c): the same bytes as the dumpreq set's vramdump. */
int N3DS_DebugWriteVramTo(const char *path)
{
	FILE *f;
	size_t n;

	if ((s_dumpVramPtr == NULL) || (s_dumpVramBytes == 0) || ((f = fopen(path, "wb")) == NULL))
	{
		return 0;
	}
	n = fwrite(s_dumpVramPtr, 1, s_dumpVramBytes, f);
	return (fclose(f) == 0) && (n == s_dumpVramBytes);
}
#endif

unsigned long long N3DS_GetTickCount(void)
{
	return (unsigned long long)svcGetSystemTick();
}

unsigned long long N3DS_GetTickFrequency(void)
{
	return (unsigned long long)SYSCLOCK_ARM11;
}

void N3DS_SleepMs(unsigned int ms)
{
	svcSleepThread((s64)ms * 1000000LL);
}

/* 60 seconds of vblanks. The panel is the last thing the process does, so a
 * console left on a shelf still powers down rather than sitting lit. */
#define N3DS_FATAL_SCREEN_VBLANKS 3600

void N3DS_ShowFatalAssetScreen(const char *assetDir)
{
	unsigned int vblanks = 0;

	/*
	 * Owns the whole gfx lifecycle: this runs before Platform_Init, so no
	 * screen exists yet and the process exits as soon as the panel is
	 * dismissed. The failure messages themselves go to stderr, which
	 * N3DS_EarlyInit pointed at svcOutputDebugString -- invisible on a console
	 * with no debugger attached, which is why the panel exists at all.
	 */
	gfxInitDefault();
	consoleInit(GFX_TOP, NULL);

	printf("\n  CTR 3D\n\n");
	printf("  Could not find the game's disc image.\n\n");
	printf("  This port ships no game data. Copy your\n");
	printf("  own NTSC-U Crash Team Racing disc dump to\n");
	printf("  the SD card as:\n\n");
	printf("    /3ds/ctr_native/assets/ctr-u.bin\n\n");
	printf("  It must be a raw MODE2/2352 .bin dump. A\n");
	printf("  2048-byte .iso will not work: it drops the\n");
	printf("  sectors the music and FMV are stored in.\n\n");
	if (assetDir != NULL)
	{
		printf("  Looked in: %s\n\n", assetDir);
	}
	printf("  Press START to exit.\n");

	while (aptMainLoop() && (vblanks < N3DS_FATAL_SCREEN_VBLANKS))
	{
		hidScanInput();
		if (hidKeysDown() != 0)
		{
			break;
		}

		gfxFlushBuffers();
		gfxSwapBuffers();
		gspWaitForVBlank();
		vblanks++;
	}

	gfxExit();
}

/* New3DS 804MHz clock-up state as this process last set it (init: on; the
 * dumpreq speedoff/speedon words and the debug UI's Old-3DS toggle change it).
 * libctru has no getter. */
int g_n3dsSpeedup = 1;

static void N3DS_LogSpeedupAccess(int on);
void N3DS_HeapDescribe(char *out, unsigned cap); /* n3ds_heap.c */
unsigned long N3DS_LinearHeapSize(void);

/*
 * citro3d could not start (almost always: not enough linear memory for the
 * atlases). The game cannot render, so say so with the numbers on the top
 * screen and wait for START instead of running blind. Called with gfx up
 * (N3DS_GfxInit done); exits the process afterwards.
 */
void N3DS_ShowFatalGfxScreen(const char *what)
{
	char heap[200];

	N3DS_HeapDescribe(heap, sizeof(heap));
	N3DS_DebugLog(heap);
	N3DS_LogFlushNow();
	N3DS_BottomUi_SetStatus("GRAPHICS INIT FAILED");
	consoleInit(GFX_TOP, NULL);
	printf("\n  CTR 3D\n\n  Graphics could not start:\n  %s\n\n", what);
	printf("  Linear memory free: %lu KiB\n", (unsigned long)(linearSpaceFree() / 1024));
	printf("  Linear heap:        %lu KiB\n", N3DS_LinearHeapSize() / 1024);
	printf("  Heap free:          %lu KiB\n", N3DS_HeapFreeBytes() / 1024);
	printf("  App memory region:  %lu KiB\n\n", (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) / 1024));
	printf("  The decode atlases alone need %d x 2 MiB\n  of linear memory, plus ~%lu MiB for the rest.\n\n", N3DS_ATLAS_MIN_COUNT,
	       (N3DS_LinearAfterAtlases() + (4ul << 20)) >> 20);
	printf("  Press START to exit.\n");
	while (aptMainLoop())
	{
		hidScanInput();
		if (hidKeysDown() & KEY_START)
		{
			break;
		}
		gfxFlushBuffers();
		gfxSwapBuffers();
		gspWaitForVBlank();
	}
	exit(1);
}

/*
 * Linear memory N3DS_C3DInit keeps free when it sizes the decode atlases: what
 * is allocated after them, measured from the code (sizes in bytes):
 *   VRAM display textures   N3DS_VRAM_DISPLAY_TEX_COUNT x 256^2 x 2 =   512 KiB (right after the atlases)
 *   bottom UI texture       512 x 256 x 2                           =   256 KiB (first GPU frame)
 *   ndsp PCM blocks         6 x 5880 frames x 4 B                   =   138 KiB (first sound)
 *   hw-voice sample store   N3DS_HwVoiceStoreBytes()                = 3 MiB, 2 MiB on a small linear heap
 *   track atlas             N3DS_TRACK_ATLAS_MAX_UNITS x 512^2 x 2  =  4096 KiB (per level)
 *   track geometry          one linearAlloc per level               ~ 4 MiB (largest level, New 3DS log)
 *   margin (linear allocator alignment / fragmentation)                1 MiB
 */
#define N3DS_LINEAR_TRACK_GEOM_MAX (4ul << 20)
#define N3DS_LINEAR_MARGIN         (1ul << 20)
unsigned long N3DS_LinearAfterAtlases(void)
{
	return ((unsigned long)N3DS_VRAM_DISPLAY_TEX_COUNT * N3DS_VRAM_DISPLAY_TEX_DIM * N3DS_VRAM_DISPLAY_TEX_DIM * 2ul) +
	       ((unsigned long)N3DS_BOTTOM_UI_TEX_W * N3DS_BOTTOM_UI_TEX_H * 2ul) + (140ul << 10) + N3DS_HwVoiceStoreBytes() +
	       ((unsigned long)N3DS_TRACK_ATLAS_MAX_UNITS * N3DS_TRACK_ATLAS_DIM * N3DS_TRACK_ATLAS_DIM * 2ul) + N3DS_LINEAR_TRACK_GEOM_MAX +
	       N3DS_LINEAR_MARGIN;
}

/* CFG model has a parallax panel (not an Old 2DS / New 2DS XL). Set in N3DS_GfxInit. */
static int s_has3dPanel = 1;
/* CFG model is an Old 2DS: the one model without the 800px wide mode (libctru gfxSetWide). */
static int s_isOld2ds = 0;

void N3DS_GfxInit(void)
{
	/*
	 * New3DS 804MHz clock + the extra L2 cache. Nothing in this build asked
	 * for them before: the only osSetSpeedupEnable in the tree is inside
	 * SDL's 3DS main shim, and the 3DS build does not link SDL at all. The
	 * owner's CFW (Luma/Rosalina) forces both on regardless, so this is not
	 * expected to move the frame rate on THIS console -- it is here so the
	 * build does not silently depend on someone else's CFW configuration.
	 * Harmless on an Old3DS, where libctru makes it a no-op.
	 */
	g_n3dsSpeedup = N3DS_ConfigGet("cpu804", 1) ? 1 : 0;
	if (s_o3dsSim)
	{
		g_n3dsSpeedup = 0; /* Old-3DS simulation: 268 MHz, no L2 (cpu804 in the cfg is left alone) */
	}
	osSetSpeedupEnable(g_n3dsSpeedup != 0);
	N3DS_LogSpeedupAccess(g_n3dsSpeedup);
	if (s_o3dsSim == 1)
	{
		/* Before anything takes linear memory: gfxInit follows. */
		N3DS_HeapSimCap((unsigned)s_o3dsSimMem);
	}
	N3DS_MemLog("gfxinit");

	gfxInitDefault();

	/*
	 * Stereoscopic 3D. With the physical slider at zero the parallax barrier is
	 * off, the right buffer is never presented, and the render path draws one
	 * eye exactly as before (N3DS_StereoLatchFrame). Costs no linear memory:
	 * this libctru's gfxInit always allocates the top buffers at the stereo
	 * width (800x240, checked in gfx.o) and gfxSet3D only sets the mode. A 2DS
	 * / New 2DS XL has no 3D panel: 3D stays off there, and N3DS_C3DInit
	 * skips the right-eye render target (768 KiB of VRAM).
	 */
	{
		u8 model = CFG_MODEL_3DS;

		if (R_SUCCEEDED(cfguInit()))
		{
			if (R_SUCCEEDED(CFGU_GetSystemModel(&model)))
			{
				s_has3dPanel = (model != CFG_MODEL_2DS) && (model != CFG_MODEL_N2DSXL);
				s_isOld2ds = (model == CFG_MODEL_2DS);
			}
			cfguExit();
		}
		{
			char msg[96];

			snprintf(msg, sizeof(msg), "[CTR-3DS] console model %u: %s", (unsigned)model, s_has3dPanel ? "3D panel, stereo available" : "no 3D panel (2DS), stereo off");
			N3DS_DebugLog(msg);
		}
	}
	gfxSet3D(s_has3dPanel != 0);

	/*
	 * The bottom screen is the UI's (n3ds_bottomui.c): graphics mode from the
	 * first frame, BGR8 + double buffered set explicitly there, no libctru
	 * console on it (consoleInit would flip it to RGB565 single buffer and let
	 * a second writer in -- the "mixed" bottom screen). Log text goes to the SD
	 * log, the 3dslink stream and the UI's log view instead.
	 */
	N3DS_BottomUi_Init();

	{
		char heap[200];

		N3DS_HeapDescribe(heap, sizeof(heap));
		N3DS_DebugLog(heap);
	}
}

static void N3DS_GfxExitThread(void *arg)
{
	(void)arg;
	gfxExit();
}

void N3DS_GfxExit(void)
{
	Thread t;

	if (!s_gpuGone)
	{
		gfxExit();
		N3DS_ExitLog("gfx released");
		return;
	}

	/* After HOME -> Close: on a thread with a timeout, as the citro3d teardown. */
	t = threadCreate(N3DS_GfxExitThread, NULL, 16 * 1024, 0x30, -2, false);
	if (t == NULL)
	{
		N3DS_ExitLog("gfx exit thread failed, left as is");
		return;
	}
	if (threadJoin(t, 1000000000ULL) == 0)
	{
		threadFree(t);
		N3DS_ExitLog("gfx released");
	}
	else
	{
		N3DS_ExitLog("gfx exit timed out, left as is");
	}
}

/* Obsolete since the bottom screen stopped being CPU-drawn every frame (the old
 * per-frame bottom flush this chose is gone); kept only so the dumpreq word
 * `fastpresent` still parses. */
int g_dbg_fastPresent = 1;

/*
 * Present hook, once per frame from NativeRenderer_SwapWindow. The top screen
 * is presented by citro3d (C3D_FrameEnd) and so is the bottom one from the
 * first GPU frame on (N3DS_BottomPass_*): there is nothing left to flush or
 * swap by hand, and nothing may -- a second presenter on the bottom framebuffer
 * is exactly the bug this replaced. Kept as the single place the call site
 * documents that.
 */
void N3DS_GfxPresent(void)
{
}

/* The pre-game "label NN%" status row (NativeLog_BootStatus): shown on the
 * Status tab now, no console row to claim. */
void N3DS_ConsoleStatusLine(const char *text)
{
	N3DS_BottomUi_SetStatus(text);
}

void N3DS_ConsoleStatusClear(void)
{
	N3DS_BottomUi_SetStatus("");
}

/*
 * Copies the top screen's last completed gfx framebuffer into dstRGB as
 * row-major RGB triplets, nearest-resampled from the pillarboxed CONTENT
 * region (N3DS_TOP_CONTENT_*, header) to dstW x dstH.
 * The source costs nothing
 * to produce: citro3d's C3D_FrameEnd already display-transfers every frame
 * into the linear-heap gfx framebuffers (GSP_BGR8_OES via gfxInitDefault;
 * the transfer's OUT_FORMAT is RGB8, which is what fills that byte layout),
 * so this is a plain CPU read of memory the present path maintains anyway --
 * no GX call, no GPU sync.
 *
 * gfxGetFramebuffer returns the BACK buffer (the one drawn into next), whose
 * content is the frame presented one swap before the current front -- so the
 * copy can be one presentation old. Acceptable by design for the freeze-
 * frame use: the consumer is a paused/transitioning scene.
 *
 * Rotation: the 3DS top framebuffer is stored rotated -- fbW(=240) is the
 * panel's SHORT axis and consecutive bytes walk UP a screen column, so the
 * pixel at screen (sx, sy), y-down, lives at ((sx * 240) + (239 - sy)) * 3,
 * bytes B,G,R.
 */
/*
 * REAL-widescreen content fills the whole 400px panel; the 4:3 modes render
 * into the pillarboxed N3DS_TOP_CONTENT region. The copy below must sample
 * whichever region the game actually drew, or wide-mode consumers (pause
 * background, fb-capture) re-ingest a crop of the picture and the draw side
 * stretches it back out -- the reported crop-then-stretch pause background.
 * Published by the renderer (NativeRenderer_StoreFrameBuffer, every
 * EndScene); a plain int across the TU boundary like every other flag here.
 */
static int s_topContentFullWidth = 0;

/* This frame's UI pop-out in whole panel pixels (+ in the left eye, - in the right), 0 when the UI does not
 * pop out: set beside s_uiShiftPsx every frame. The copy below undoes it, see there. */
static int s_uiPopPxFrame = 0;

void N3DS_SetTopContentFullWidth(int fullWidth)
{
	s_topContentFullWidth = fullWidth;
}

/* 800px wide mode (n3ds_backend.h). s_topPanelScale is what the current frame
 * renders at: set by N3DS_WideApply at frame begin, never mid-frame. */
int g_cfg_wide800 = 0;
static int s_topPanelScale = 1;

int N3DS_TopPanelScale(void)
{
	return s_topPanelScale;
}

int N3DS_TopPanelW(void)
{
	return 400 * s_topPanelScale;
}

int N3DS_WideActive(void)
{
	return s_topPanelScale > 1;
}

int N3DS_CopyDisplayedTopFrame(unsigned char *dstRGB, int dstW, int dstH)
{
	u16 fbW = 0, fbH = 0;
	u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fbW, &fbH);
	/* The framebuffer's long axis says how it was presented (400 or 800), whatever
	 * the next frame will render at. */
	const int fbScale = (fbH >= 800) ? 2 : 1;
	const int contentX = s_topContentFullWidth ? 0 : (N3DS_TOP_CONTENT_X * fbScale);
	const int contentW = (s_topContentFullWidth ? 400 : N3DS_TOP_CONTENT_W) * fbScale;
	/*
	 * Undo the UI pop-out. The left eye drew the HUD s_uiPopPxFrame pixels right of its place, and the
	 * consumer (the pause background) draws this copy as one flat picture at screen depth: copied as is,
	 * the frozen HUD sat that far right of the live one in both eyes and the speedometer ran off the
	 * right edge. Sample the left eye that far to the right instead; the last columns, which the left eye
	 * pushed off the panel, come from the right eye, whose HUD sits the same distance to the LEFT of its
	 * place. Only the HUD lands exactly where it was (the world is one eye's view either way).
	 */
	const int popPx = (s_uiPopPxFrame > 0) ? s_uiPopPxFrame : 0;
	u16 fbRW = 0, fbRH = 0;
	u8 *fbR = (popPx > 0) ? gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, &fbRW, &fbRH) : NULL;
	int x, y;

	if ((fb == NULL) || (dstRGB == NULL) || (dstW <= 0) || (dstH <= 0))
	{
		return 0;
	}

	/* This buffer is written by the GPU (C3D_FrameEnd's display transfer) and
	 * read here by the CPU, so the CPU's cached view of it may be stale. This
	 * used to be covered by accident -- N3DS_GfxPresent's whole-system
	 * gfxFlushBuffers cleaned and invalidated all three framebuffers every
	 * frame. g_dbg_fastPresent stops paying that 3.3ms, so the one reader that
	 * actually needed it asks for it directly, on pause entry rather than
	 * 30 times a second. */
	GSPGPU_InvalidateDataCache(fb, (u32)fbW * (u32)fbH * 3U);
	if (fbR != NULL)
	{
		GSPGPU_InvalidateDataCache(fbR, (u32)fbRW * (u32)fbRH * 3U);
	}

	for (y = 0; y < dstH; y++)
	{
		const int sy = (y * 240) / dstH;
		unsigned char *dstRow = dstRGB + ((size_t)y * (size_t)dstW * 3);

		for (x = 0; x < dstW; x++)
		{
			/* Sample only the region the game drew (see s_topContentFullWidth
			 * above): the pillarboxed content region in 4:3 modes -- the
			 * full-panel form re-ingested the black side bars, so the pause
			 * background showed them squeezed inside the picture
			 * (user-reported on hardware) -- or the whole panel in REAL wide. */
			const int sx = contentX + ((x * contentW) / dstW);
			const u8 *p;

			if (popPx == 0)
			{
				p = fb + (((sx * 240) + (239 - sy)) * 3);
			}
			else if (((sx + popPx) < (contentX + contentW)) || (fbR == NULL))
			{
				const int lx = ((sx + popPx) < (contentX + contentW)) ? (sx + popPx) : (contentX + contentW - 1);

				p = fb + (((lx * 240) + (239 - sy)) * 3);
			}
			else
			{
				p = fbR + ((((sx - popPx) * 240) + (239 - sy)) * 3);
			}

			dstRow[(x * 3) + 0] = p[2]; /* R */
			dstRow[(x * 3) + 1] = p[1]; /* G */
			dstRow[(x * 3) + 2] = p[0]; /* B */
		}
	}

	return 1;
}

/* ------------------------------------------------------------- render --- */

#define N3DS_DISPLAY_TRANSFER_FLAGS                                                                         \
	(GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |                        \
	 GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |          \
	 GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

static DVLB_s *s_shaderDvlb = NULL;
static shaderProgram_s s_shaderProgram;
static int s_uLocProjection = -1;
static int s_uLocStereo = -1;
static int s_uLocStereoUi = -1;
static int s_uLocTint = -1;
static int s_trackULocTint = -1;
static int s_modelULocTint = -1;
/*
 * UI pop-out: how far the HUD and every menu piece come out of the screen, in WHOLE PANEL PIXELS per
 * eye at the full 3D slider (so the left/right disparity is twice that). Whole pixels on purpose: a
 * fractional shift lands each glyph on different sub-pixel phases in the two eyes and the text stops
 * fusing; the shift is rounded to an integer after the slider scales it and only then converted to
 * the game's own units (s_uiPsxPerPx, see N3DS_C3DSetProjection). It is also the nearest thing on
 * screen: the world's pop-out is clamped half a pixel below it (N3DS_StereoEyeVec). 0 when the
 * slider is down, mono safe by construction.
 *
 * Runtime-tunable (dumpreq 'uipop N', pixels) because this is a comfort value judged by eye.
 */
int g_dbg_uiPopPx = 4;
static float s_uiPsxPerPx = 1.6f; /* game units per panel pixel across the top screen, from the projection */
static float s_uiShiftPsx = 0.0f; /* this frame's UI shift per eye, game units (0 in mono) */
static float s_uiWinL = 0.0f, s_uiWinR = 512.0f; /* the top screen's X window in game units (N3DS_C3DSetProjection) */
/* The projection's bottom edge and its unextended right edge (the display width). */
static float s_projWinB = 216.0f, s_projDispW = 512.0f;

/* A UI quad that reaches the edge of the window (letterbox bars, full-width backdrops) would show a gap
 * the width of the eye's parallax on one side; push its edge vertices out by the shift (plus a margin) so
 * both eyes see it fill the panel. Identity in mono. */
int N3DS_UiEdgeExtend(int x)
{
	const int pad = (s_uiShiftPsx > 0.0f) ? ((int)s_uiShiftPsx + 2) : 0;

	if (pad == 0)
	{
		return x;
	}
	if ((float)x <= (s_uiWinL + 1.0f))
	{
		return x - pad;
	}
	if ((float)x >= (s_uiWinR - 1.0f))
	{
		return x + pad;
	}
	return x;
}
/* What N3DS_UiEdgeExtend's answers depend on. */
void N3DS_UiEdgeState(float state[3])
{
	state[0] = s_uiShiftPsx;
	state[1] = s_uiWinL;
	state[2] = s_uiWinR;
}
/* Debug view (DEBUG > ACTIONS > DEPTH TINT, dumpreq 'depthtint', not saved): the vertex shaders colour
 * every vertex by its distance, one blue tone, bright near and dark far (K over the stereo depth, so planes the 3D merges share a tone), so the layers
 * the 3D effect separates can be seen. Independent of the slider. */
int g_dbg_depthTint = 0;
static int s_depthTintBottom = 0; /* inside the bottom pass: that screen has no depth, never tinted */
static float s_depthTintK = 0.0f; /* convergence / (1 + pop-out): the mono fallback tint is K / depth, clamped to 1 */

static int N3DS_DepthTintOn(void)
{
	return g_dbg_depthTint && !s_depthTintBottom;
}

/* Stage 0 RGB of a textured draw: texel * vertex colour, or under the depth tint the vertex colour alone (the
 * shaders put the tint there), so brown and green textures read the same blue. Alpha is set by the caller. */
static void N3DS_TexEnvTexturedRGB(C3D_TexEnv *env)
{
	if (N3DS_DepthTintOn())
	{
		C3D_TexEnvSrc(env, C3D_RGB, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, 0);
		C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
	}
	else
	{
		C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
		C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
	}
}
static float s_stereoVecUi[2][4];
static C3D_RenderTarget *s_renderTarget = NULL;
/* s_renderTarget is one of these two: the 240x400 one (stereo's left eye too)
 * or the 240x800 one of wide mode, made on first use (N3DS_WideApply). */
static C3D_RenderTarget *s_renderTargetNarrow = NULL;
static C3D_RenderTarget *s_renderTargetWide = NULL;
static int s_wideRefused = 0; /* Old 2DS, or no VRAM for the wide target: never again this session */

static C3D_Mtx s_projection;
static void *s_vertexBufferMem = NULL;
static int s_vertexCursor = 0;
static int s_vertexHighWater = 0;
static C3D_Tex s_atlasTextures[N3DS_ATLAS_COUNT];
/* How many of s_atlasTextures were allocated (N3DS_C3DInit; see N3DS_ATLAS_MIN_COUNT). */
static int s_atlasCount = 0;

int N3DS_C3DAtlasCount(void)
{
	return s_atlasCount;
}
static C3D_Tex s_vramDisplayTex[N3DS_VRAM_DISPLAY_TEX_COUNT];

/* Native track renderer's dedicated atlas pool (rung 2b) -- see the header
 * comment on N3DS_TrackAtlas_Alloc. N3DS_TRACK_ATLAS_DIM/MAX_UNITS live in
 * n3ds_backend.h, not here -- native_track_mesh.c's
 * packer checks its own constants against those exact macros at compile
 * time. Sized to the pool's own max unit count, NOT allocated up front;
 * s_trackAtlasUnitsAllocated tracks how many of these are actually live
 * textures right now (0 until the first level load calls
 * N3DS_TrackAtlas_Alloc). */
static C3D_Tex s_trackAtlasTextures[N3DS_TRACK_ATLAS_MAX_UNITS];
static int s_trackAtlasUnitsAllocated = 0;

/* Nearest-filtered VIEWS of the same texels, for the bilinear cutout split
 * (smooth colour + crisp alpha, docs approach #2). Each is a struct copy of
 * the matching s_trackAtlasTextures[i] -- SAME .data pointer, so it shares the
 * uploaded texels and costs no extra memory -- with the filter forced to
 * GPU_NEAREST. Bound to texture unit 1 alongside the (bilinear) unit 0 so the
 * combiner can take RGB from the smooth sample and ALPHA from the sharp one,
 * giving a clean cutout with no bilinear rim. Re-copied whenever the pool is
 * (re)allocated, since a level reload changes the underlying .data. */
static C3D_Tex s_trackAtlasTexturesNearest[N3DS_TRACK_ATLAS_MAX_UNITS];

#ifdef CTR_NATIVE_MODEL_RENDERER
/*
 * Rung 2 model program. Only the program
 * and its uniform locations live here -- no attribute layout and no buffer
 * info, because model draws deliberately reuse the packet path's. See
 * n3ds_backend.h's N3DS_ModelDraw_* comment for why that is safe and what it
 * costs in field reinterpretation.
 *
 * Kept OUTSIDE the CTR_NATIVE_TRACK_RENDERER block below on purpose: the two
 * options are independent, and a model-renderer build with the track renderer
 * off is a configuration this campaign will actually want (it isolates the
 * model path's fps contribution from the track's).
 */
static DVLB_s *s_modelShaderDvlb = NULL;
static shaderProgram_s s_modelShaderProgram;
static int s_modelULocQx = -1, s_modelULocQy = -1, s_modelULocQw = -1;
static int s_modelULocProjection = -1, s_modelULocH = -1, s_modelULocStereo = -1;
/* Texenv memo, same idea and lifetime rule as s_trackTexturedState: reset by
 * N3DS_ModelDraw_Begin because the packet path owns texenv 0 between model
 * frames. -1 = unknown, so the first Run after a Begin always emits. */
static int s_modelTexturedState = -1;
/* Last atlas a model Run bound. Only trusted between Begin and End -- the
 * packet path binds atlases too -- so Begin resets it. */
static int s_modelBoundAtlas = -1;
/* Depth-write memo for the model blend pass, same contract as the track's
 * s_trackDepthWriteState: -1 = not asserted in this bracket. */
static int s_modelDepthWriteState = -1;
static int s_modelDrawActive = 0;
static int s_modelULocFade = -1;
/* Resident meshes (N3DS_ModelDraw_Resident): which vertex layout and cull side the
 * bracket has set, and the last buffers bound. */
static int s_modelResLayout = 0;
static int s_modelResSide = 0;
static int s_modelClipOn = 0;
static const void *s_modelResPositions = NULL;
static const void *s_modelResConsts = NULL;
#define N3DS_MODEL_ATLAS_UNITS 2
#define N3DS_MODEL_ATLAS_DIM   512
static C3D_Tex s_modelAtlas[N3DS_MODEL_ATLAS_UNITS];
static signed char s_modelAtlasState[N3DS_MODEL_ATLAS_UNITS]; /* 0 = not asked for, 1 = there, -1 = no memory */
/* s_modelBoundAtlas of a model atlas unit; decode-cache atlases are 0 and up. */
#define N3DS_MODEL_ATLAS_BOUND(unit) (-2 - (unit))
#endif

#ifdef CTR_NATIVE_TRACK_RENDERER
/*
 * Rung 3a step 2: the resident-mesh draw path's own program/attribute
 * layout/vertex+index buffer -- a second, independent set of the SAME kind
 * of state N3DS_C3DInit builds for the packet path above, since track draws
 * use a completely different vertex format (model-space N3DS_TrackVertex,
 * not screen-space N3DS_Vertex) and shader (ctr_track.v.pica's perspective
 * projection, not ctr.v.pica's orthographic passthrough).
 */
static DVLB_s *s_trackShaderDvlb = NULL;
static shaderProgram_s s_trackShaderProgram;
static int s_trackULocQx = -1, s_trackULocQy = -1, s_trackULocQw = -1;
static int s_trackULocProjection = -1, s_trackULocH = -1, s_trackULocDepthRange = -1;

/*
 * The track's drawOrder tie-break weight, in view.z units per drawOrder step,
 * uploaded as hParam.w.
 *
 * 1.0 is the shipped scale. Raising it globally cannot separate a coplanar
 * overlay pair whose authored draw_order_high bytes are EQUAL (the weight only
 * multiplies the authored gap) and shoves every other face harder in the
 * bargain -- the missing gap is baked instead (native_track_mesh.c pulls
 * turbo-pad faces 8 drawOrder steps nearer). That baked delta scales by THIS
 * value, so it must stay >= 1 to keep outranking the base quad's centre-vertex
 * relief (~5 world units).
 *
 * The shove is per-face and global -- weight * that face's signed drawOrder
 * byte -- so the ceiling below, not this number, is what keeps an extreme
 * drawOrder from pulling a road face in front of the karts standing on it.
 * File-scope rather than a shared g_dbg_* because both readers (this uniform
 * write and the dumpreq token) live in this TU, which is its own TU so the
 * unity-build tentative-definition collision hazard does not apply here.
 */
#define N3DS_TRACK_DRAWORDER_WEIGHT_DEFAULT 1.0f
static float s_trackDrawOrderWeight = N3DS_TRACK_DRAWORDER_WEIGHT_DEFAULT;
static int s_trackULocUvOffset = -1, s_trackULocStereo = -1;
/* Memo for the blend pass's depth-write state, so a frame with no semi-
 * transparent content pays nothing and a frame with some flips the pair exactly
 * twice. -1 = unknown/not set this bracket, forcing the first draw to assert. */
static int s_trackDepthWriteState = -1;
/* Rung 3b texenv memo -- see N3DS_TrackDraw_SetTextured. Declared up here with
 * the other track statics because N3DS_TrackDraw_Begin resets it and sits above
 * the function that uses it. */
static int s_trackTexturedState = -1;
/* Track-atlas units bound to texture units 0 and 1 inside the current track
 * bracket (-1 = unknown; Begin resets both, since the packet path rebinds
 * unit 0 between brackets). C3D_TexBind marks the unit dirty even when the
 * texture is the same, which re-emits its configuration on the next draw --
 * per leaf, and again per leaf in the right eye's replay. */
static int s_trackBoundUnit0 = -1;
/* Direct leaf draws (N3DS_TrackDraw_RawElements). */
int g_dbg_trackRawDraw = 1;
static int s_trackRawReady;
static int s_trackRawKey;
static int s_trackRawUvDx;
static int s_trackRawUvDy;
static int s_trackBoundUnit1 = -1;
static C3D_AttrInfo s_trackAttrInfo;
static C3D_BufInfo s_trackBufInfo;

/* One linearAlloc block per level (N3DS_TrackGeom_Upload's header comment):
 * verts at offset 0, indices at an 8-byte-aligned offset after them.
 * s_trackGeomReady is false until a successful upload, and N3DS_TrackDraw_Begin
 * checks it so a level whose upload failed (or hasn't happened yet, e.g. the
 * toggle flipped on before any level finished loading) draws nothing instead
 * of binding a stale/absent buffer. */
static void *s_trackGeomMem = NULL;
static const void *s_trackIndexPtr = NULL;
static int s_trackGeomReady = 0;
/* Recorded by the upload so N3DS_TrackGeom_PatchUV can bound-check a vertex
 * index against the block it is actually writing into, rather than against a
 * count the caller believes is current. The staging array the upload copied
 * from is freed immediately, so this block is the ONLY surviving copy of the
 * resident geometry -- a bad index here corrupts the level's mesh with nothing
 * to restore it from short of a full rebuild. */
static int s_trackGeomVertCount = 0;
static int s_trackGeomVertStride = 0;

/* Deferred flush range for the per-frame animated-vertex patch. The patch
 * touches thousands of scattered vertices; flushing each chunk's own
 * min..max span re-flushed nearly the whole vertex block a dozen-plus times a
 * frame (the animated verts scatter across the buffer, so every chunk's span
 * covers most of it). The patch functions now only WIDEN this byte range;
 * N3DS_TrackGeom_FlushPatched issues one GSPGPU_FlushDataCache over the union
 * at the end of the frame's patch. Bytes, into s_trackGeomMem. */
static size_t s_trackPatchLoByte = 0;
static size_t s_trackPatchHiByte = 0;
static int s_trackPatchTouched = 0;

static void N3DS_TrackGeom_MarkPatched(int lo, int hi)
{
	const size_t first = (size_t)lo * (size_t)s_trackGeomVertStride;
	const size_t last = ((size_t)hi + 1u) * (size_t)s_trackGeomVertStride;

	if (!s_trackPatchTouched)
	{
		s_trackPatchLoByte = first;
		s_trackPatchHiByte = last;
		s_trackPatchTouched = 1;
		return;
	}

	if (first < s_trackPatchLoByte)
	{
		s_trackPatchLoByte = first;
	}
	if (last > s_trackPatchHiByte)
	{
		s_trackPatchHiByte = last;
	}
}

void N3DS_TrackGeom_FlushPatched(void)
{
	if (!s_trackGeomReady || (s_trackGeomMem == NULL) || !s_trackPatchTouched)
	{
		return;
	}

	N3DS_FlushDcache((u8 *)s_trackGeomMem + s_trackPatchLoByte, (u32)(s_trackPatchHiByte - s_trackPatchLoByte));
	s_trackPatchTouched = 0;
}
/* Set by Begin only when geometry is actually ready; End always clears it
 * and always restores packet state regardless (cheap, and foolproof against
 * any Begin/Leaf/End call-order mistake upstream). */
static int s_trackDrawActive = 0;
#endif /* CTR_NATIVE_TRACK_RENDERER */

/* ------------------------------------------------------------- stereo 3D --- */
/*
 * See n3ds_backend.h's stereo block for the design. State here, in the order
 * it is used: master toggle and tuning (dumpreq `stereo`/`stereosep`/
 * `stereoconv`/`stereopop`), the per-frame latch, the per-eye parallax
 * vectors, and the draw journal the right eye replays.
 *
 * The parallax model is p = k * (1 - convergence/depth) in PSX screen pixels,
 * on the shared view.z axis all three geometry sources sit on. Content AT the
 * convergence depth has zero disparity (screen plane), farther
 * content goes into the screen (up to k px per eye at infinity), nearer
 * content pops out (clamped, see N3DS_StereoEyeVec). The physical slider
 * scales k continuously, so the slider IS the runtime control -- the dumpreq
 * tokens only tune the endpoints.
 *
 * Sign derivation (not a guess): an object behind the screen plane, viewed
 * from the right eye at +e/2, projects onto the screen at +x -- far content
 * shifts RIGHT in the right eye. p = k*(1 - C/d) with k > 0 for the right
 * eye gives exactly that. If hardware disagrees, `stereosep -12` is the A/B.
 */
int g_dbg_stereo = 1; /* master enable: 0 off, 1 on, 2 AUTO (Old-3DS default, frame-pace block); the slider still gates frame by frame */
/*
 * WINDOW MODE (world scenes): with pop-out allowed, the
 * clamp band turns the near ground into a constant-disparity sheet -- a
 * horizontal crease where graded road meets clamped road, which the owner
 * perceived as the ground "folding down" as it passes the kart. Window mode
 * forbids crossed disparity entirely: the clamp band's pop-out side becomes
 * 0, so the world starts AT the screen surface and only recedes. The flat
 * zone still exists but now coincides with the physical screen, which the
 * eye accepts as "the window frame" -- the standard comfortable-3DS
 * convention.
 *
 * Was OFF by default (owner ruling: "it's less cool"); ON since 2026-10-31,
 * owner ruling again after living with it: the nearest part of the race
 * "sticking out" of the screen looked wrong, and a track cut by the screen
 * edge cannot pop out convincingly anyway. So it now applies to WORLD
 * scenes only (a frame after the track renderer drew: races, the hub, the
 * intro's sets), with its own nearer convergence (s_stereoConvWorld) so the
 * flat zone is only the ground right under the camera. Scenes without a
 * track (the main menu's logo, character select) keep the pop-out: there a
 * whole object fits inside the screen and can float in front of it. The UI
 * band keeps its own fixed pop-out everywhere. dumpreq `stereowindow` A/Bs.
 */
int g_dbg_stereoWindow = 1;
static float s_stereoConvWorld = 180.0f; /* window-mode screen plane: the player kart (chase camera: Crash + kart at 129..215) */
static int s_stereoTrackSeen = 0;       /* the track renderer drew since the last latch */
static int s_stereoWorldScene = 0;      /* latched per frame from s_stereoTrackSeen */
static C3D_RenderTarget *s_renderTargetRight = NULL;
static float s_stereoSep = 12.0f;    /* k*2 at full slider: total left/right disparity at infinite depth, PSX px */
static float s_stereoConv = 1200.0f; /* view.z units at screen depth (just beyond the player kart's ~256..2278 band) */
/* Pop-out clamp, as a multiple of the at-infinity shift k. 65536 means
 * uncapped: |p|/k = conv/d - 1 can never exceed it (conv's dumpreq clamp
 * tops out at 60000 and the shader floors d at 1), and 65536 * kMax still
 * fits PICA float24. dumpreq `stereopop N`; SELECT+D-LEFT toggles this
 * value capped <-> uncapped mid-race. */
#define N3DS_STEREO_POP_UNCAPPED 65536.0f
static float s_stereoPopMul = 2.0f;
static int s_stereoFrameActive = 0;  /* latched once per frame in N3DS_C3DBeginFrame */
static int s_stereoRecording = 0;    /* journal writes enabled: active frame, and cleared for
                                      * the replay so re-entered functions cannot re-record */
static int s_stereoEye = 0; /* 0 = left (and mono), 1 = right */
static float s_stereoVecWorld[2][4]; /* [eye][k, k*conv, clampLo, clampHi] -- track/model programs */
/* Depth tint per program and eye: x = on, y = K when the eye has no parallax (the tint is K / depth then),
 * z = 1 / (k * (1 + pop-out)) when it has (the tint is (k - p) * z: the shift the shader really applies, so it
 * agrees with the 3D whatever path put the vertex there), w unused. */
static float s_tintVecPkt[2][4];
static float s_tintVecWorld[2][4];
static float s_stereoVecPkt[2][4];   /* packet program: zeroed unless packet depth stamping is live */

/*
 * The journal: one entry per draw-affecting call of the left-eye frame, in
 * call order. Replay re-invokes the same public functions (track/model), or
 * re-issues the resolved state + draw inline (packet/VRAM quads), against the
 * right target with the right eye's parallax uniform. Sized for the observed
 * shape of a frame (post-merge packet emits ~20-40, track leaf draws ~50-200,
 * model instances+runs ~100) with generous slack; overflow drops the tail of
 * the RIGHT eye only, loudly, never the left.
 */
enum
{
	N3DS_STEREO_OP_PKT = 0,
	N3DS_STEREO_OP_VRAM,
	N3DS_STEREO_OP_TRACK_BEGIN,
	N3DS_STEREO_OP_TRACK_LEAF,
	N3DS_STEREO_OP_TRACK_END,
	N3DS_STEREO_OP_MODEL_BEGIN,
	N3DS_STEREO_OP_MODEL_INSTANCE,
	N3DS_STEREO_OP_MODEL_CLIP,
	N3DS_STEREO_OP_MODEL_RUN,
	N3DS_STEREO_OP_MODEL_RESIDENT,
	N3DS_STEREO_OP_MODEL_END
};

typedef struct N3DS_StereoOp
{
	u8 kind;
	union
	{
		struct
		{
			u8 blend, doubling, depthWrite, atlas;
			s32 baseVertex, vertCount;
		} pkt; /* PKT; VRAM reuses atlas=slot, baseVertex */
		struct
		{
			float qx[4], qy[4], qw[4], h;
			float fade[4]; /* MODEL_INSTANCE */
		} mtx; /* TRACK_BEGIN, MODEL_INSTANCE */
		struct
		{
			s32 firstIndex, indexCount;
			float otIndexLo, ordinalLo, ordinalSpan, invIndexSpan;
			s32 atlasBin, blend, uvDx, uvDy;
		} leaf; /* TRACK_LEAF */
		struct
		{
			s32 startVertex, triCount, atlas, textured, blend;
		} mrun; /* MODEL_RUN */
		struct
		{
			const void *positions, *consts, *indices;
			s32 indexCount;
			s8 unit;
			u8 blend, side;
		} mres; /* MODEL_RESIDENT */
		struct
		{
			float plane[4], h;
		} mclip; /* MODEL_CLIP */
	} u;
} N3DS_StereoOp;

#define N3DS_STEREO_MAX_OPS 1536
static N3DS_StereoOp s_stereoOps[N3DS_STEREO_MAX_OPS];
static int s_stereoOpCount = 0;
static int s_stereoOverflow = 0;

static N3DS_StereoOp *N3DS_StereoRecord(int kind)
{
	N3DS_StereoOp *op;

	if (!s_stereoRecording)
	{
		return NULL;
	}
	if (s_stereoOpCount >= N3DS_STEREO_MAX_OPS)
	{
		s_stereoOverflow = 1;
		return NULL;
	}
	op = &s_stereoOps[s_stereoOpCount++];
	op->kind = (u8)kind;
	return op;
}

/* Whether packet depth stamps currently carry real view.z (packet-depth
 * model) rather than emit ordinals. Same compile/runtime pair
 * N3DS_TrackDraw_Begin keys its own axis selector off, deliberately: parallax
 * from an ordinal stamp would be depth-shaped noise, so ordinal-stamped
 * builds/frames get a zero packet vector (flat packets at screen depth)
 * while track/model content -- whose depth is computed, not read from a
 * stamp -- still gets real parallax. */
static int N3DS_StereoPacketDepthActive(void)
{
#if defined(CTR_NATIVE_GTE_CAPTURE) && CTR_NATIVE_GTE_CAPTURE
	extern int g_dbg_packetDepth;

	return (g_dbg_packetDepth != 0);
#else
	return 0;
#endif
}

/* Fills one eye's (k, k*conv, clampLo, clampHi). The clamp band is
 * asymmetric on purpose: pop-out (disparity crossed in front of the screen)
 * is allowed up to s_stereoPopMul times the at-infinity shift (default 2x),
 * then stops -- unbounded pop-out from very-near content (behind-eye track
 * clamped to depth 256, exhaust in the camera) is the classic eye-stabbing
 * failure of layered stereo. The into-screen bound stays at absK because
 * p = k*(1 - C/d) approaches k from below: that side is the curve's own
 * asymptote and never engages. */
/* This frame's 3D in window mode (a world scene, see g_dbg_stereoWindow). */
static int N3DS_StereoWindowNow(void)
{
	return g_dbg_stereoWindow && s_stereoWorldScene;
}

static float N3DS_StereoConvNow(void)
{
	return N3DS_StereoWindowNow() ? s_stereoConvWorld : s_stereoConv;
}

/* The parallax stamp of the screen plane: world parallax p = k - kC/d is 0 at d = C, and a stamp s
 * reads as d = 65535 - s in the shaders (ctr.v.pica). For flat content that must sit at screen depth
 * in both eyes, outside the UI band's pop-out (the pause background, NativeGpu_StampEmitOrdinal). */
unsigned short N3DS_StereoScreenParallaxStamp(void)
{
	int d = (int)(N3DS_StereoConvNow() + 0.5f);

	if (d < 64)
	{
		d = 64;
	}
	if (d > 65534)
	{
		d = 65534;
	}
	return (unsigned short)(65535 - d);
}

static float N3DS_StereoPopNow(void)
{
	return N3DS_StereoWindowNow() ? 0.0f : s_stereoPopMul;
}

static void N3DS_StereoEyeVec(float k, float *out4)
{
	const float absK = (k < 0.0f) ? -k : k;
	/* Window mode zeroes the crossed-disparity (pop-out) side of the clamp
	 * band; content nearer than the convergence depth pins to the screen
	 * plane instead of popping out and folding (see g_dbg_stereoWindow). */
	float popOut = N3DS_StereoPopNow() * absK;

	/* The UI is the nearest thing on screen: the world never pops out past half a pixel short of it. */
	if (popOut > (s_uiShiftPsx - (0.5f * s_uiPsxPerPx)))
	{
		popOut = s_uiShiftPsx - (0.5f * s_uiPsxPerPx);
		if (popOut < 0.0f)
		{
			popOut = 0.0f;
		}
	}

	out4[0] = k;
	out4[1] = k * N3DS_StereoConvNow();
	if (k >= 0.0f)
	{
		out4[2] = -popOut; /* right eye: near content shifts left */
		out4[3] = absK;
	}
	else
	{
		out4[2] = -absK;
		out4[3] = popOut;
	}
}

void N3DS_StereoDescribe(char *out, unsigned cap)
{
	snprintf(out, cap, "3d: active=%d slider=%d%% sep=%d conv=%d (menu %d, world %d) pop=%dx window=%d worldScene=%d tint=%d", s_stereoFrameActive,
	         (int)(osGet3DSliderState() * 100.0f), (int)s_stereoSep, (int)N3DS_StereoConvNow(), (int)s_stereoConv, (int)s_stereoConvWorld,
	         (int)N3DS_StereoPopNow(), g_dbg_stereoWindow, s_stereoWorldScene, g_dbg_depthTint);
}

/* One eye's depth tint vector from its parallax k (see s_tintVecPkt). */
static void N3DS_TintEyeVec(float k, float *out4)
{
	const float pop = N3DS_StereoPopNow();

	out4[0] = g_dbg_depthTint ? 1.0f : 0.0f;
	out4[1] = (k != 0.0f) ? 0.0f : s_depthTintK;
	out4[2] = (k != 0.0f) ? 1.0f / (k * (1.0f + pop)) : 0.0f;
	out4[3] = 0.0f;
}

/* Widest horizontal shift stereo can apply to far-pinned content, in PSX
 * screen px, rounded up: p = k*(1 - conv/depth) tends to k at infinite depth,
 * and k = sep/2 at full slider. Flat sky content that must reach the screen
 * edges (backdrop fill, horizon glow) overscans X by this so neither eye's
 * shift can pull an edge on-screen; mono clips the overshoot at the window
 * edge. Deliberately constant while stereo is enabled -- NOT slider-tracking,
 * so the geometry never breathes with the slider. */
int N3DS_StereoSkyPadX(void)
{
	if (!g_dbg_stereo)
	{
		return 0;
	}
	return (int)(s_stereoSep * 0.5f) + 1;
}

/* Once per frame, from N3DS_C3DBeginFrame: read the physical slider, decide
 * whether this frame is stereo, reset the journal, compute both eyes'
 * vectors. Logs only on the active/inactive TRANSITION -- the slider is an
 * analog input and per-frame logging would grind the SD card. */
static void N3DS_StereoLatchFrame(void)
{
	static int s_wasActive = -1;
	float slider = 0.0f;

	s_stereoOpCount = 0;
	s_stereoOverflow = 0;
	s_stereoEye = 0;
	/* The tint follows the stereo response, not the raw distance: p = k - kC/d is clamped at the pop-out bound,
	 * so everything nearer than that sits on one plane and must read as one tone. K/d reaches 1 exactly there. */
	s_stereoWorldScene = s_stereoTrackSeen;
	s_stereoTrackSeen = 0;
	s_depthTintK = N3DS_StereoConvNow() / (1.0f + N3DS_StereoPopNow());
	s_stereoFrameActive = 0;

	if (g_dbg_stereo && (s_renderTargetRight != NULL) && (s_topPanelScale == 1) && !N3DS_FramePaceStereoSuppressed())
	{
		slider = osGet3DSliderState();
		if (slider > 0.01f)
		{
			s_stereoFrameActive = 1;
		}
	}
	s_stereoRecording = s_stereoFrameActive;

	{
		const float mag = s_stereoFrameActive ? (slider * s_stereoSep * 0.5f) : 0.0f;
		const int uiPx = s_stereoFrameActive ? (int)((slider * (float)g_dbg_uiPopPx) + 0.5f) : 0;
		const int pktLive = s_stereoFrameActive && N3DS_StereoPacketDepthActive();
		int eye;

		s_uiShiftPsx = (float)uiPx * s_uiPsxPerPx; /* before the eye vectors: they clamp the world to it */
		s_uiPopPxFrame = pktLive ? uiPx : 0;
		for (eye = 0; eye < 2; eye++)
		{
			const float k = (eye == 1) ? mag : -mag;

			N3DS_StereoEyeVec(k, s_stereoVecWorld[eye]);
			N3DS_StereoEyeVec(pktLive ? k : 0.0f, s_stereoVecPkt[eye]);
			N3DS_TintEyeVec(s_stereoVecWorld[eye][0], s_tintVecWorld[eye]);
			N3DS_TintEyeVec(s_stereoVecPkt[eye][0], s_tintVecPkt[eye]);

			/*
			 * UI pop-out. NEGATIVE k: pop-out is CROSSED disparity, i.e. the
			 * opposite sign to the at-infinity shift (p = k - kC/d goes below k as
			 * content comes nearer, and reaches 0 at the convergence depth). One
			 * expression covers both eyes because k already carries the per-eye
			 * sign. Rides the packet vector's liveness so UI never pops out on a
			 * frame where packet depth is off and the band test is meaningless.
			 */
			s_stereoVecUi[eye][0] = pktLive ? ((eye == 1) ? -s_uiShiftPsx : s_uiShiftPsx) : 0.0f;
			s_stereoVecUi[eye][1] = 0.0f;
			s_stereoVecUi[eye][2] = 0.0f;
			s_stereoVecUi[eye][3] = 0.0f;
		}
	}

	if (s_stereoFrameActive != s_wasActive)
	{
		char msg[96];

		snprintf(msg, sizeof(msg),
		         s_stereoFrameActive                ? "[CTR-3DS] stereo: ACTIVE (slider=%d%% sep=%d conv=%d pktdepth=%d)"
		         : N3DS_FramePaceStereoSuppressed() ? "[CTR-3DS] stereo: inactive (AUTO 3D: right eye off, frame over its cap)"
		                                            : "[CTR-3DS] stereo: inactive (slider down)",
		         (int)(slider * 100.0f), (int)s_stereoSep, (int)N3DS_StereoConvNow(), N3DS_StereoPacketDepthActive());
		N3DS_DebugLog(msg);
		s_wasActive = s_stereoFrameActive;
	}
}

/* Upload the current eye's parallax vector to one program's `stereo`
 * uniform. Guarded on the location like every other upload: -1 means the
 * lookup failed at init and writing would land on register 0. */
static void N3DS_StereoUploadUniform(int uLoc, const float (*table)[4])
{
	if (uLoc >= 0)
	{
		const float *v = table[s_stereoEye];

		C3D_FVUnifSet(GPU_VERTEX_SHADER, uLoc, v[0], v[1], v[2], v[3]);
	}
}

/* The depth tint uniform of one program; never on inside the bottom pass. */
static void N3DS_TintUploadUniform(int uLoc, const float (*table)[4])
{
	if (uLoc >= 0)
	{
		const float *v = table[s_stereoEye];

		C3D_FVUnifSet(GPU_VERTEX_SHADER, uLoc, N3DS_DepthTintOn() ? v[0] : 0.0f, v[1], v[2], v[3]);
	}
}

void N3DS_StereoRecordPacket(int blendMode, int doubling, int depthWrite, int atlas, int baseVertex, int vertCount)
{
	N3DS_StereoOp *op = N3DS_StereoRecord(N3DS_STEREO_OP_PKT);

	if (op != NULL)
	{
		op->u.pkt.blend = (u8)blendMode;
		op->u.pkt.doubling = (u8)doubling;
		op->u.pkt.depthWrite = (u8)depthWrite;
		op->u.pkt.atlas = (u8)atlas;
		op->u.pkt.baseVertex = baseVertex;
		op->u.pkt.vertCount = vertCount;
	}
}

void N3DS_StereoRecordVram(int slot, int baseVertex)
{
	N3DS_StereoOp *op = N3DS_StereoRecord(N3DS_STEREO_OP_VRAM);

	if (op != NULL)
	{
		op->u.pkt.atlas = (u8)slot;
		op->u.pkt.baseVertex = baseVertex;
		op->u.pkt.vertCount = 6;
	}
}

/* ------------------------------------------------ end-of-scene profile --- */
/* See n3ds_backend.h. Window accumulators in system ticks, folded and reset by
 * N3DS_EndProfFormat from the [PERF] window report (same thread as every
 * mark: the no-worker path is the one this exists for; with the render worker
 * the EndScene marks land on core 2 and a torn read costs one frame of 64). */
static unsigned long long s_rightEyeLastTicks; /* every build: the stereo policy reads it */

unsigned long long N3DS_StereoLastRightEyeTicks(void)
{
	return s_rightEyeLastTicks;
}

/* ----------------------------------------------------------- frame pace --- */
/* The policy lives in n3ds_framepace.c (host-tested); the console bits here. */
static int s_paceOldClass = -1; /* lazily: APT_CheckNew3DS and the simulation */

unsigned int N3DS_SysMs(void)
{
	return (unsigned int)((svcGetSystemTick() * 1000ull) / SYSCLOCK_ARM11);
}

int N3DS_FramePaceOldClass(void)
{
	if (s_paceOldClass < 0)
	{
		bool isNew3DS = false;

		APT_CheckNew3DS(&isNew3DS);
		s_paceOldClass = isNew3DS ? 0 : 1;
	}
	/* The simulation can be switched on from the DEBUG tab mid-run, so it is
	 * read live; the console model cannot change. */
	return s_paceOldClass || (s_o3dsSim != 0);
}

unsigned N3DS_FramePaceRightEyeUs(int *stereo)
{
	*stereo = (s_rightEyeLastTicks != 0);
	return (unsigned)((s_rightEyeLastTicks * 1000000ull) / (unsigned long long)SYSCLOCK_ARM11);
}

#include "n3ds_framepace.c"

#ifdef CTR_INTERNAL
static unsigned long long s_endProfTicks[N3DS_ENDPROF_PHASES];
static unsigned s_endProfFrames;
static unsigned s_endProfStereoFrames;
/* Journal shape, summed over the window's stereo frames: what the right eye
 * replays per frame, by op kind (index = N3DS_STEREO_OP_*). */
static unsigned s_endProfOps[N3DS_STEREO_OP_MODEL_END + 1];
static unsigned s_endProfOverflows;
#endif

unsigned long long N3DS_EndProfNow(void)
{
#ifdef CTR_INTERNAL
	return (unsigned long long)svcGetSystemTick();
#else
	return 0;
#endif
}

unsigned long long N3DS_EndProfMark(int phase, unsigned long long since)
{
#ifdef CTR_INTERNAL
	const unsigned long long now = (unsigned long long)svcGetSystemTick();

	if ((phase >= 0) && (phase < N3DS_ENDPROF_PHASES))
	{
		s_endProfTicks[phase] += now - since;
	}
	if (phase == N3DS_ENDPROF_FRAMEEND)
	{
		s_endProfFrames++; /* the chain's last mark: one per EndScene */
	}
	return now;
#else
	(void)phase;
	(void)since;
	return 0;
#endif
}

void N3DS_EndProfFormat(char *out, int outSize)
{
#ifdef CTR_INTERNAL
	const unsigned n = (s_endProfFrames != 0) ? s_endProfFrames : 1;
	const unsigned st = (s_endProfStereoFrames != 0) ? s_endProfStereoFrames : 1;
	unsigned us[N3DS_ENDPROF_PHASES];
	unsigned sum = 0;
	int i;

	for (i = 0; i < N3DS_ENDPROF_PHASES; i++)
	{
		us[i] = (unsigned)((s_endProfTicks[i] * 1000000ull) / ((unsigned long long)SYSCLOCK_ARM11 * n));
		if ((i != N3DS_ENDPROF_BEGIN) && (i != N3DS_ENDPROF_FLUSH))
		{
			sum += us[i];
		}
	}
	/* avg us per frame; rEyeSt = per STEREO frame; ops per stereo frame. */
	snprintf(out, (size_t)outSize,
	         "[ENDPROF] frames=%u st=%u sum=%u sky=%u trk=%u mrg=%u ui=%u mdl=%u smk=%u oth=%u rEye=%u btm=%u fend=%u flush=%u | begin=%u | "
	         "rEyeSt=%u ops/f pkt=%u vram=%u leaf=%u run=%u inst=%u brk=%u ovf=%u",
	         s_endProfFrames, s_endProfStereoFrames, sum, us[N3DS_ENDPROF_SKY], us[N3DS_ENDPROF_TRACK], us[N3DS_ENDPROF_MERGE], us[N3DS_ENDPROF_UI],
	         us[N3DS_ENDPROF_MODEL], us[N3DS_ENDPROF_SMOKE], us[N3DS_ENDPROF_OTHER], us[N3DS_ENDPROF_RIGHT], us[N3DS_ENDPROF_BOTTOM],
	         us[N3DS_ENDPROF_FRAMEEND], us[N3DS_ENDPROF_FLUSH], us[N3DS_ENDPROF_BEGIN],
	         (unsigned)((s_endProfTicks[N3DS_ENDPROF_RIGHT] * 1000000ull) / ((unsigned long long)SYSCLOCK_ARM11 * st)),
	         s_endProfOps[N3DS_STEREO_OP_PKT] / st, s_endProfOps[N3DS_STEREO_OP_VRAM] / st, s_endProfOps[N3DS_STEREO_OP_TRACK_LEAF] / st,
	         s_endProfOps[N3DS_STEREO_OP_MODEL_RUN] / st, s_endProfOps[N3DS_STEREO_OP_MODEL_INSTANCE] / st,
	         (s_endProfOps[N3DS_STEREO_OP_TRACK_BEGIN] + s_endProfOps[N3DS_STEREO_OP_MODEL_BEGIN]) / st, s_endProfOverflows);
	memset(s_endProfTicks, 0, sizeof(s_endProfTicks));
	memset(s_endProfOps, 0, sizeof(s_endProfOps));
	s_endProfFrames = 0;
	s_endProfStereoFrames = 0;
	s_endProfOverflows = 0;
#else
	if (outSize > 0)
	{
		out[0] = '\0';
	}
#endif
}

/* Top-screen widescreen mode. 0 = off (4:3 pillarbox crop).
 * 1 = STRETCH: lift the viewport crop only -- the ortho still maps the same
 *     window, so the same picture shows at wider pixels (anamorphic; kept as
 *     a dumpreq curiosity).
 * 2 = REAL: lift the crop AND extend the ortho window sideways by the same
 *     320->400 ratio (below), keeping PSX-units-per-panel-pixel IDENTICAL to
 *     4:3 mode. Perspective projection is planar, so content past the old
 *     window edges already projects to x<0 / x>dispW -- widening the window
 *     IS widening the FOV. The resident track/model renderers project on the
 *     GPU with no screen clamp, so their content genuinely fills the extra
 *     40 panel columns per side; anything CPU/retail-projected at 4:3
 *     (packets, UI) just lands centered at correct aspect. The wall is
 *     game-side 4:3 PVS/frustum culling: margins can show missing geometry.
 * Non-static: the renderer TU's stats screen and projection-rebuild check
 * read it across the plain-scalar TU boundary.
 *
 * Default 2 (REAL widescreen): the port boots widescreen by default.
 * The SELECT+START master flips it with the rest of the renderer config;
 * dumpreq `wide`/`wide 1` reaches all three states including the anamorphic
 * stretch. The known-open margin
 * classes (game-side 4:3 PVS/frustum culling holes, kart pop-in at the
 * margin edges, full-screen fades not covering the margins) are unchanged by
 * this -- promoting the default does not close them, it just stops hiding
 * them behind a chord nobody presses. */
int g_dbg_widescreen = 2;

/* Punch-through alpha-test reference (0-255), applied by the single
 * C3D_AlphaTest below. Default 1 = "any non-zero", the established behaviour.
 * Raising it discards the partially-covered edge pixels bilinear invents at a
 * cutout boundary -- the dark rim over bright backgrounds (Labs grate over its
 * green floor, fences over the orange track). ONLY affects bilinear content:
 * nearest textures carry alpha exactly 0 or 255, which any reference in [1,255]
 * classifies identically, so models/UI/packets are untouched. Tunable live via
 * dumpreq `alpharef N` because the sweet spot (rim gone, thin grid lines not
 * yet eroded) is a look call, not a derivable constant. */
int g_dbg_trackAlphaRef = 1;

/*
 * Bounded C3D_FrameBegin with stall recovery (Rosalina-freeze hardening).
 * Rosalina's kernel extension freezes ALL app
 * threads AND the GSP sysmodule's own threads together (svcKernelSetState
 * 0x10000, mask 2|1), thawing both on menu close; HOME/lid suspend only
 * freeze the app side and thaw cleanly. The one place this port can wait
 * forever is inside C3D_FrameBegin itself -- C3Di_WaitAndClearQueue calls
 * gxCmdQueueWait(-1) unconditionally (SYNCDRAW only adds an extra untimed
 * C3D_FrameSync() ahead of it), which blocks in gspWaitForAnyEvent until the
 * GX queue's bound completion counters advance. A P3D/PPF completion event
 * lost across the freeze/thaw wedges that wait permanently.
 *
 * 1 (default): route every C3D_FrameBegin through N3DS_GuardedFrameBegin
 * below -- a bounded C3D_FRAME_NONBLOCK retry loop woken by a gsp event
 * callback, logging escalating stall lines instead of hanging silently. 0:
 * the exact unguarded call, for A/B against a suspected regression.
 * Runtime: dumpreq `gxguard [N]`.
 */
int g_dbg_gxGuard = 1;
/*
 * Rosalina-freeze display recovery experiment (default OFF, dumpreq
 * `rosafix`): after a thaw longer than 2s, the game thread provably keeps
 * running while both LCDs stay on their last frame, so re-run the GPU-right
 * handshake APT performs on HOME-menu resume (release + acquire), clear the
 * LCD force-black state, and present both screens again.
 */
int g_dbg_rosaFix = 0;

void N3DS_C3DSetProjection(float left, float right, float bottom)
{
	s_projWinB = bottom;
	s_projDispW = right;
	if (g_dbg_widescreen == 2)
	{
		/* REAL widescreen: grow the window by exactly the viewport's
		 * 320->400 growth, split evenly, so 4:3 content keeps its position
		 * and scale and the margins become new world. At dispW=512 this is
		 * [-64, 576] -- 640 PSX columns across 400 panel px, the same 1.6
		 * units/px the 4:3 crop shows. */
		const float extra = (right - left) * ((400.0f - (float)N3DS_TOP_CONTENT_W) / (2.0f * (float)N3DS_TOP_CONTENT_W));

		left -= extra;
		right += extra;
	}
	/*
	 * PSX screen space -> clip space. There is no camera: the GTE already
	 * projected to 2D on the CPU, so this is a pure orthographic remap, and
	 * bottom/top are inverted (bottom > top) to reproduce PSX/PC's Y-down
	 * convention where Y=0 is the top of the image.
	 *
	 * This used to be hardcoded to the 3DS panel's own 400x240, which silently
	 * assumed PSX coordinates were already screen pixels. They are not: CTR
	 * runs a 512x216 DISPENV (SetDefDispEnv(..., 0x200, 0xd8) in MainMain.c),
	 * so a 1:1 passthrough cropped 112 columns -- 22% of the picture -- off the
	 * right edge and left a dead strip along the bottom. The extents now come
	 * from the game's live DISPENV instead; see NativeRenderer_BeginScene.
	 */
	/*
	 * Depth range covers the biased emit-ordinal in vertex z (s16, so
	 * [-32768, 32767] -- see N3DS_Vertex in n3ds_backend.h). Must span the
	 * full range: real z values outside near/far would be CLIPPED, so a
	 * narrow range plus stamped z would erase geometry, not just mis-layer
	 * it.
	 */
	Mtx_OrthoTilt(&s_projection, left, right, bottom, 0.0f, -32769.0f, 32769.0f, true);
	s_uiPsxPerPx = (right - left) / ((g_dbg_widescreen ? 400.0f : (float)N3DS_TOP_CONTENT_W) * (float)s_topPanelScale);
	s_uiWinL = left;
	s_uiWinR = right;
}

/*
 * Rebinds the packet path's program + attribute layout + vertex buffer +
 * texture-modulate combiner. Split out of N3DS_C3DInit (which calls it once,
 * right after the one-time DVLB parse/shader-program-init/linear-vertex-
 * buffer-allocation steps below) so N3DS_TrackDraw_End (rung 3a step 2) can
 * call the SAME code to restore this state after the track draw bracket
 * switches program/attrInfo/bufInfo/env0 away from it for its own untextured
 * draws -- see that function's comment for why every piece of this has to
 * come back before the packet path's merge-bin flush runs. Redundant to call
 * during N3DS_C3DInit's own one-time setup (nothing has changed yet); cheap
 * either way, and having exactly one place that knows the packet path's full
 * GPU-state shape is worth the one extra call at boot.
 */
static void N3DS_BindPacketDrawState(void)
{
	C3D_AttrInfo *attrInfo;
	C3D_BufInfo *bufInfo;
	C3D_TexEnv *env;

	C3D_BindProgram(&s_shaderProgram);

	attrInfo = C3D_GetAttrInfo();
	AttrInfo_Init(attrInfo);
	/* v0 count is 4, not 3: x, y, z=occlusion depth, w=parallax depth (the
	 * vertex channel split -- n3ds_backend.h's N3DS_Vertex comment). Must track
	 * the struct's field count exactly; a mismatch is a hardware freeze class,
	 * not a visual bug. */
	AttrInfo_AddLoader(attrInfo, 0, GPU_SHORT, 4);         /* v0 = position (x, y, z=occlusion depth, w=parallax depth) */
	AttrInfo_AddLoader(attrInfo, 1, GPU_SHORT, 2);         /* v1 = texcoord (u, v) */
	AttrInfo_AddLoader(attrInfo, 2, GPU_UNSIGNED_BYTE, 3); /* v2 = color (r, g, b) -- alpha is a shader constant now, not fetched */

	bufInfo = C3D_GetBufInfo();
	BufInfo_Init(bufInfo);
	BufInfo_Add(bufInfo, s_vertexBufferMem, sizeof(N3DS_Vertex), 3, 0x210);

	/*
	 * Texture0 modulated by vertex color -- the CPU decode cache (design doc
	 * section 1) resolves page/CLUT/palette on the CPU, so by the time a
	 * texture reaches the GPU it is an ordinary RGBA8 image; the vertex color
	 * multiply reproduces the PC shader's v_color * texel behaviour (bright
	 * baked into vertex color CPU-side -- see native_renderer_3ds.c).
	 */
	env = C3D_GetTexEnv(0);
	C3D_TexEnvInit(env);
	C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
	C3D_TexEnvFunc(env, C3D_Alpha, GPU_MODULATE);
	N3DS_TexEnvTexturedRGB(env);
	C3D_DirtyTexEnv(env);

	/*
	 * PICA200 vertex-shader float uniforms are physical registers shared by
	 * every bound program, not per-program handles: ctr.v.pica's
	 * projection[4] and ctr_track.v.pica's qx/qy/qw/projection/hParam/
	 * depthRange land on overlapping register indices. Re-assert packet
	 * projection/stereo uniforms here on every return to packet drawing, or
	 * a track draw's uniform writes silently corrupt subsequent packet draws.
	 *
	 * Re-asserting it HERE rather than in N3DS_TrackDraw_End on purpose: this
	 * function is the single definition of "packet draw state", it is already
	 * called from every path that returns to packet drawing, and the
	 * projection is as much packet state as the program or the buffer layout.
	 * Guarded because C3D_C3DInit calls this before the location is resolved.
	 */
	if (s_uLocProjection >= 0)
	{
		C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_uLocProjection, &s_projection);
	}

	/* The stereo vector rides f4, which BOTH sibling programs also use
	 * (ctr_model's qx, ctr_track's projection row 1) -- so it is packet
	 * state exactly like the projection rows above, re-asserted on every
	 * return to packet drawing for the identical reason. */
	N3DS_StereoUploadUniform(s_uLocStereo, (const float(*)[4])s_stereoVecPkt);
	/* UI pop-out rides the same re-upload -- it sits on f5, which the model
	 * program uses for qy, so it must be re-asserted on every return to packet
	 * state exactly as the stereo vector is. */
	N3DS_StereoUploadUniform(s_uLocStereoUi, (const float(*)[4])s_stereoVecUi);
	N3DS_TintUploadUniform(s_uLocTint, (const float(*)[4])s_tintVecPkt);
}

/*
 * HOME and the GPU. HOME takes the GPU away from a suspended application; a
 * frame still in flight is then never acknowledged and every wait on
 * citro3d's queue (C3D_FrameBegin, C3D_FrameSync, C3D_RenderTargetDelete,
 * C3D_Fini) never returns -- "Closing software" forever after HOME -> Close.
 * Same cure as the owner's sm-3ds port (9aaf03c, b968eb4):
 *  - an APT suspend hook drains the queue with an empty frame while the app
 *    still has the GPU (APT calls hooks before libctru's own), and holds new
 *    frames back until the app is restored (s_gpuHold);
 *  - when the app is then closed (aptMainLoop false) s_gpuGone makes every
 *    later frame begin give up, so no thread waits on a dead GPU and the
 *    citro3d teardown runs on a thread with a timeout (N3DS_C3DExit).
 */
static int s_c3dUp;
static aptHookCookie s_aptCookie;

static void N3DS_GpuDrainThread(void *arg)
{
	(void)arg;
	if (C3D_FrameBegin(0))
	{
		C3D_FrameEnd(0);
	}
}

static void N3DS_GpuAptHook(APT_HookType type, void *param)
{
	Thread t;
	int waited;

	(void)param;
	N3DS_FtpAptEvent((int)type);
	if (!s_c3dUp)
	{
		return;
	}
	if ((type == APTHOOK_ONRESTORE) || (type == APTHOOK_ONWAKEUP))
	{
		s_gpuHold = 0;
		return;
	}
	if ((type != APTHOOK_ONSUSPEND) && (type != APTHOOK_ONSLEEP))
	{
		return;
	}

	N3DS_ExitLog("hook: suspend, draining the GPU queue");
	s_gpuHold = 1;
	__sync_synchronize();
	/* A frame being built (render worker) finishes: the GPU is still ours. */
	for (waited = 0; (s_frameOpen || s_beginActive) && (waited < 500); waited++)
	{
		svcSleepThread(1000 * 1000LL);
	}
	if (s_frameOpen || s_beginActive)
	{
		N3DS_ExitLog("hook: a frame stayed open, queue not drained");
		return;
	}
	t = threadCreate(N3DS_GpuDrainThread, NULL, 16 * 1024, 0x30, -2, false);
	if (t == NULL)
	{
		N3DS_ExitLog("hook: drain thread failed");
		return;
	}
	if (threadJoin(t, 500000000ULL) == 0)
	{
		threadFree(t);
		N3DS_ExitLog("hook: GPU queue drained");
	}
	else
	{
		N3DS_ExitLog("hook: drain timed out");
	}
}

/* Pulsed by N3DS_GxPulseCallback whenever GSP reports a P3D (command list
 * done) or PPF (display transfer done) completion -- the two events that
 * advance citro3d's bound GX queue. RESET_STICKY: a pulse that lands between
 * a waiter's last check and its next wait is not lost. Purely a wake-up
 * optimisation, not the correctness mechanism -- N3DS_GuardedFrameBegin
 * re-checks the real queue state (C3D_FrameBegin itself) on every timeout
 * regardless of whether this fired, so a missed or coalesced pulse costs at
 * most one poll period, never a hang. */
static LightEvent s_gxPulseEvent;

static void N3DS_GxPulseCallback(void *user)
{
	(void)user;
	LightEvent_Signal(&s_gxPulseEvent);
}

/* threadId for N3DS_BeatMark calls made from code that can legitimately run
 * on either the game thread or the render worker, depending on whether
 * NativeRenderQueue routing is active for this frame (CtrGpu_ExecDrawOTag
 * runs Platform_BeginScene -> ... -> N3DS_C3DBeginFrame on whichever thread
 * executes the frame's first DrawOTag/DrawPrim job). */
static int N3DS_BeatCurrentThreadId(void)
{
	return N3DS_RenderWorkerIsSelf() ? N3DS_BEAT_THREAD_RENDERWORKER : N3DS_BEAT_THREAD_MAIN;
}

/*
 * The port's only C3D_FrameBegin entry point (see g_dbg_gxGuard's comment
 * for why it is guarded). wantSyncDraw non-zero emulates
 * C3D_FRAME_SYNCDRAW's own frame-to-frame alignment boundedly (50ms cap, then
 * proceeds regardless) instead of calling the library's untimed
 * C3D_FrameSync(); the actual frame-begin always goes through
 * C3D_FRAME_NONBLOCK so this function owns the only wait, timed against the
 * pulse event with a short poll period so a lost pulse costs milliseconds,
 * not a hang.
 *
 * Marks THIS thread's heartbeat FRAMEBEGIN for the span and back to OK on
 * return -- see n3ds_beat.h for why that has to be a single set/clear pair,
 * not a mark per retry.
 */
static int N3DS_GuardedFrameBegin(u8 wantSyncDraw)
{
	int beatThread;
	u64 startTick;
	u64 nextGateMs;
	unsigned int recoverN;

	/* No frame once the system took the GPU (HOME's close) and none while the
	 * app is suspended (the APT hook is draining the queue): see
	 * N3DS_GpuAptHook. s_beginActive/s_gpuHold are a handshake with the hook
	 * -- either it sees a begin in progress and waits, or this sees the hold. */
	for (;;)
	{
		s_beginActive = 1;
		__sync_synchronize();
		if (s_gpuGone)
		{
			s_beginActive = 0;
			return 0;
		}
		if (!s_gpuHold)
		{
			break;
		}
		s_beginActive = 0;
		svcSleepThread(5 * 1000 * 1000LL);
	}

	if (!g_dbg_gxGuard)
	{
		C3D_FrameBegin(wantSyncDraw ? C3D_FRAME_SYNCDRAW : 0);
		s_beginActive = 0;
		return 1;
	}

	beatThread = N3DS_BeatCurrentThreadId();
	N3DS_BeatMark(beatThread, N3DS_BEAT_WHERE_FRAMEBEGIN);
	startTick = svcGetSystemTick();

	if (wantSyncDraw)
	{
		const u32 c0 = C3D_FrameCounter(0);
		const u32 c1 = C3D_FrameCounter(1);

		for (;;)
		{
			const u64 waitedMs = ((svcGetSystemTick() - startTick) * 1000ull) / SYSCLOCK_ARM11;

			if ((C3D_FrameCounter(0) != c0) && (C3D_FrameCounter(1) != c1))
			{
				break;
			}
			if (waitedMs >= 50)
			{
				break;
			}
			LightEvent_Clear(&s_gxPulseEvent);
			LightEvent_WaitTimeout(&s_gxPulseEvent, 4 * 1000 * 1000);
		}
	}

	nextGateMs = 1000;
	recoverN = 0;
	for (;;)
	{
		u64 waitedMs;

		if (C3D_FrameBegin(C3D_FRAME_NONBLOCK))
		{
			break;
		}
		if (s_gpuGone)
		{
			/* HOME's close: the queue will never finish. Give up the frame. */
			s_beginActive = 0;
			N3DS_BeatMark(beatThread, N3DS_BEAT_WHERE_OK);
			return 0;
		}

		waitedMs = ((svcGetSystemTick() - startTick) * 1000ull) / SYSCLOCK_ARM11;
		if (waitedMs >= nextGateMs)
		{
			char msg[96];

			recoverN++;
			/* vb0/vb1 moving across successive lines = GSP's event relay is
			 * alive and only this queue's completion was lost; both frozen =
			 * the relay itself is dead and nothing is recoverable from
			 * application code. */
			snprintf(msg, sizeof(msg), "[BEAT] GXRECOVER n=%u waitedMs=%u vb0=%lu vb1=%lu", recoverN, (unsigned)waitedMs,
			         (unsigned long)C3D_FrameCounter(0), (unsigned long)C3D_FrameCounter(1));
			N3DS_DebugLog(msg);
			N3DS_LogFlushNow();
			/*
			 * The documented recovery kick past this point would be
			 * gxCmdQueueInterrupt(GSPGPU_EVENT_P3D/PPF), faking the lost
			 * completion so the bound queue advances -- but it is not a
			 * public libctru symbol in the installed headers (no
			 * 3ds/gpu/gxqueue.h; gx.h declares only
			 * Clear/Add/Run/Stop/Wait/SetCallback + GX_BindQueue), so there
			 * is no supported way to call it. Recovery beyond logging is not
			 * possible from application code with this libctru; the wait
			 * keeps polling and self-heals if the completion was merely
			 * delayed rather than lost.
			 */
			nextGateMs = (recoverN < 3) ? (1000 + (u64)recoverN * 500) : (nextGateMs + 2000);
		}

		LightEvent_Clear(&s_gxPulseEvent);
		LightEvent_WaitTimeout(&s_gxPulseEvent, 4 * 1000 * 1000);
	}

	s_beginActive = 0;
	N3DS_BeatMark(beatThread, N3DS_BEAT_WHERE_OK);
	return 1;
}

int N3DS_C3DInit(void)
{
	/* 4x citro3d's 256KB default. Both hardware crashes to date
	 * (crash_dump_00000007; crash_dump_00000008) were
	 * the SAME deliberate panic: prefetch abort, IFSR=debug event, svcBreak
	 * from GPUCMD_AddInternal's overflow check (libctru gpu.c:33) under
	 * C3D_DrawArrays <- N3DS_FlushRun -- a real race's draw volume (multiple
	 * karts + effects; attract demos are lighter and never hit it) overflows
	 * the default command list mid-frame. 1MB of linear heap is cheap here
	 * (~6MB spare after the atlases) vs a hardware crash per overflow. */
	if (!C3D_Init(4 * C3D_DEFAULT_CMDBUF_SIZE))
	{
		return 0;
	}
	s_c3dUp = 1;
	aptHook(&s_aptCookie, N3DS_GpuAptHook, NULL);

	/*
	 * Arm the gxguard wake source (see g_dbg_gxGuard's comment) before
	 * anything can call N3DS_C3DBeginFrame. Slots are free -- citro3d itself
	 * only registers VBlank0/VBlank1 -- and oneShot=false since every frame
	 * needs the same callback. Runs on the gsp event thread, so it must do
	 * nothing but signal.
	 */
	LightEvent_Init(&s_gxPulseEvent, RESET_STICKY);
	gspSetEventCallback(GSPGPU_EVENT_P3D, N3DS_GxPulseCallback, NULL, false);
	gspSetEventCallback(GSPGPU_EVENT_PPF, N3DS_GxPulseCallback, NULL, false);
	{
		char msg[48];

		snprintf(msg, sizeof(msg), "[BEAT] armed gxguard=%d", g_dbg_gxGuard);
		N3DS_DebugLog(msg);
	}

	s_renderTarget = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
	if (s_renderTarget == NULL)
	{
		return 0;
	}
	s_renderTargetNarrow = s_renderTarget;
	C3D_RenderTargetSetOutput(s_renderTarget, GFX_TOP, GFX_LEFT, N3DS_DISPLAY_TRANSFER_FLAGS);

	/*
	 * Right-eye target, same shape as the left (another ~768KB of VRAM; the
	 * decode-cache atlases live in linear memory, so VRAM holds only these
	 * two targets and has room to spare). DELIBERATELY non-fatal on failure:
	 * a console that cannot allocate it boots mono with 3D permanently off
	 * and says so once, rather than refusing to boot over an optional
	 * feature. Every stereo path is gated on this pointer being non-NULL.
	 */
	s_renderTargetRight = s_has3dPanel ? C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8) : NULL;
	if (s_renderTargetRight != NULL)
	{
		C3D_RenderTargetSetOutput(s_renderTargetRight, GFX_TOP, GFX_RIGHT, N3DS_DISPLAY_TRANSFER_FLAGS);
	}
	else
	{
		N3DS_DebugLog(s_has3dPanel ? "[CTR-3DS] stereo: right-eye render target FAILED to allocate, 3D disabled"
		                           : "[CTR-3DS] stereo: no 3D panel, no right-eye render target");
	}

	s_shaderDvlb = DVLB_ParseFile((u32 *)ctr_shbin, ctr_shbin_size);
	if (s_shaderDvlb == NULL)
	{
		return 0;
	}
	shaderProgramInit(&s_shaderProgram);
	shaderProgramSetVsh(&s_shaderProgram, &s_shaderDvlb->DVLE[0]);
	C3D_BindProgram(&s_shaderProgram);
	s_uLocProjection = shaderInstanceGetUniformLocation(s_shaderProgram.vertexShader, "projection");
	s_uLocStereo = shaderInstanceGetUniformLocation(s_shaderProgram.vertexShader, "stereo");
	s_uLocStereoUi = shaderInstanceGetUniformLocation(s_shaderProgram.vertexShader, "stereoUi");
	s_uLocTint = shaderInstanceGetUniformLocation(s_shaderProgram.vertexShader, "tint");

	/*
	 * Placeholder until the first N3DS_C3DSetProjection call, which derives
	 * the real extents from the game's own DISPENV. See that function for why
	 * hardcoding screen pixels here was wrong.
	 */
	N3DS_C3DSetProjection(0.0f, 400.0f, 240.0f);

	s_vertexBufferMem = linearAlloc((size_t)N3DS_MAX_FRAME_VERTICES * sizeof(N3DS_Vertex));
	if (s_vertexBufferMem == NULL)
	{
		return 0;
	}

	/* Program + attribute layout + vertex buffer + texture-modulate combiner
	 * -- see N3DS_BindPacketDrawState's own comment for why this is a
	 * reusable function rather than inlined here (rung 3a step 2 needs to
	 * restore this exact state after the track draw bracket). */
	N3DS_BindPacketDrawState();

	/*
	 * Visibility sentinel. The decode cache encodes alpha as a single bit,
	 * with WHICH texels carry it decided per-cell at decode time (the
	 * N3DS_TexView per-texel STP views: punch-through for
	 * opaque cells, the STP split for semi-trans pass-1/pass-2 cells). One
	 * GEQUAL-1 test therefore serves every pass unchanged -- the pass
	 * distinction lives in the sampled cell, not in GPU state. Set once
	 * here rather than per-draw since no draw ever needs a different test.
	 * Reference is g_dbg_trackAlphaRef (default 1) -- see its comment; raising
	 * it trims bilinear's cutout fringe and is a no-op for nearest content.
	 */
	C3D_AlphaTest(true, GPU_GEQUAL, (int)g_dbg_trackAlphaRef);

	/*
	 * Fixed blend color shared by BM_AVERAGE (reads the alpha, 0.5) and
	 * BM_ADD_QUATER_SOURCE (reads the RGB, 0.25) -- the same dual-use
	 * constant PC sets with glBlendColor(0.25, 0.25, 0.25, 0.5).
	 * GPUREG_BLEND_COLOR is R in bits 0-7 through A in bits 24-31.
	 * Set once: no mode ever needs a different constant, so
	 * N3DS_C3DSetBlendMode only ever touches equation/factors.
	 */
	C3D_BlendingColor(0x80404040u);
	N3DS_C3DSetBlendMode(0);

	C3D_CullFace(GPU_CULL_NONE);

	/*
	 * No depth testing, matching the PC renderer's explicit
	 * glDisable(GL_DEPTH_TEST) (native_renderer.c ~1880). This renderer is
	 * pure painter's algorithm: the PS1 ordering table sorts whole polygons
	 * on the CPU and draw order alone decides layering, which is why
	 * DrawTriangles is careful never to reorder triangles.
	 *
	 * Setting this explicitly is load-bearing, not tidiness. Every vertex
	 * leaves the shader at the SAME depth (ctr.v.pica forces z=0), so if
	 * citro3d's default happened to enable testing with GPU_GREATER, every
	 * fragment after the first at a given pixel would compare equal, fail,
	 * and be discarded -- silently inverting layering so that whatever drew
	 * FIRST wins instead of last. Relying on an unverified library default
	 * for that is not worth it when PC states the intent outright.
	 */
	C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);

	{
		int i;
		char msg[128];

		/* Atlases are the single largest linear-memory consumer here
		 * (N3DS_ATLAS_DIM^2 * 2 bytes each, GPU_RGBA5551). Log the budget
		 * before and after so cache capacity can be sized from the real
		 * ceiling instead of guessed -- see N3DS_ATLAS_COUNT's own comment
		 * in n3ds_backend.h for the current count and why; a stale version
		 * of this comment used to claim a specific count "failed outright",
		 * which was true only for the twice-as-large RGBA8 format this no
		 * longer uses. If allocation ever fails now, the log line below
		 * states exactly which atlas index and how much free KiB remained --
		 * trust that over any comment. */
		/* As many atlases as the linear heap holds once everything allocated
		 * after them has room (N3DS_LinearAfterAtlases): the maximum on a
		 * New 3DS, fewer in a legacy Old 3DS region (N3DS_ATLAS_MIN_COUNT's
		 * comment). Below the minimum is fatal, never a blind run. */
		const unsigned long atlasBytes = (unsigned long)N3DS_ATLAS_DIM * N3DS_ATLAS_DIM * 2ul;
		const unsigned long freeLin = (unsigned long)linearSpaceFree();
		const unsigned long after = N3DS_LinearAfterAtlases();
		int want = (int)((freeLin > after) ? ((freeLin - after) / atlasBytes) : 0ul);

		if (want > N3DS_ATLAS_COUNT)
		{
			want = N3DS_ATLAS_COUNT;
		}
		/* Lean (legacy-region) linear heap: atlases past the minimum only grow
		 * the sub-page tier (already ~2.4x its measured peak at 7), while the
		 * per-level track geometry has no fallback -- keep the room for it. */
		if ((N3DS_LinearHeapSize() < (48ul << 20)) && (want > N3DS_ATLAS_MIN_COUNT))
		{
			want = N3DS_ATLAS_MIN_COUNT;
		}
		if (want < N3DS_ATLAS_MIN_COUNT)
		{
			want = N3DS_ATLAS_MIN_COUNT;
		}
		snprintf(msg, sizeof(msg), "[CTR-3DS] linear free before atlases: %lu KiB; %d x %lu KiB atlases (min %d, max %d), %lu KiB kept for later",
		         freeLin / 1024ul, want, atlasBytes / 1024ul, N3DS_ATLAS_MIN_COUNT, N3DS_ATLAS_COUNT, after / 1024ul);
		N3DS_DebugLog(msg);

		s_atlasCount = 0;
		for (i = 0; i < want; i++)
		{
			if (!C3D_TexInit(&s_atlasTextures[i], N3DS_ATLAS_DIM, N3DS_ATLAS_DIM, GPU_RGBA5551))
			{
				snprintf(msg, sizeof(msg), "[CTR-3DS] atlas %d of %d FAILED to allocate; linear free %lu KiB", i, want,
				         (unsigned long)(linearSpaceFree() / 1024));
				N3DS_DebugLog(msg);
				if (i < N3DS_ATLAS_MIN_COUNT)
				{
					return 0;
				}
				break; /* contiguous space ran out above the minimum: keep what we have */
			}
			C3D_TexSetFilter(&s_atlasTextures[i], GPU_NEAREST, GPU_NEAREST);
			C3D_TexSetWrap(&s_atlasTextures[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
			s_atlasCount = i + 1;
		}
		N3DS_MemLog("atlases");
	}

	/* Boot-splash present texture pool -- see the header comment on
	 * N3DS_C3DUploadVramDisplayChunk for why this is a small pool, not one
	 * shared texture like this loop might suggest. */
	{
		int slot;

		for (slot = 0; slot < N3DS_VRAM_DISPLAY_TEX_COUNT; slot++)
		{
			if (!C3D_TexInit(&s_vramDisplayTex[slot], N3DS_VRAM_DISPLAY_TEX_DIM, N3DS_VRAM_DISPLAY_TEX_DIM, GPU_RGBA5551))
			{
				N3DS_DebugLog("[CTR-3DS] VRAM display texture FAILED to allocate");
				return 0;
			}
			C3D_TexSetFilter(&s_vramDisplayTex[slot], GPU_NEAREST, GPU_NEAREST);
			C3D_TexSetWrap(&s_vramDisplayTex[slot], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
		}
	}

#ifdef CTR_NATIVE_TRACK_RENDERER
	/* Rung 3a step 2's sibling shader/program -- a SECOND program object, not
	 * a second vertex shader in the same one, since the packet and track
	 * paths need to switch attribute layout and uniform sets independently
	 * (N3DS_TrackDraw_Begin/End bind whichever one is active). Failure here
	 * is fatal to init, same as the packet shader above: a track-renderer
	 * build with no track shader would silently draw nothing once the
	 * toggle is flipped on, which is worse than failing loudly at boot. */
	s_trackShaderDvlb = DVLB_ParseFile((u32 *)ctr_track_shbin, ctr_track_shbin_size);
	if (s_trackShaderDvlb == NULL)
	{
		return 0;
	}
	shaderProgramInit(&s_trackShaderProgram);
	shaderProgramSetVsh(&s_trackShaderProgram, &s_trackShaderDvlb->DVLE[0]);
	s_trackULocQx = shaderInstanceGetUniformLocation(s_trackShaderProgram.vertexShader, "qx");
	s_trackULocQy = shaderInstanceGetUniformLocation(s_trackShaderProgram.vertexShader, "qy");
	s_trackULocQw = shaderInstanceGetUniformLocation(s_trackShaderProgram.vertexShader, "qw");
	s_trackULocProjection = shaderInstanceGetUniformLocation(s_trackShaderProgram.vertexShader, "projection");
	s_trackULocH = shaderInstanceGetUniformLocation(s_trackShaderProgram.vertexShader, "hParam");
	s_trackULocDepthRange = shaderInstanceGetUniformLocation(s_trackShaderProgram.vertexShader, "depthRange");
	s_trackULocUvOffset = shaderInstanceGetUniformLocation(s_trackShaderProgram.vertexShader, "uvOffset");
	s_trackULocStereo = shaderInstanceGetUniformLocation(s_trackShaderProgram.vertexShader, "stereo");
	s_trackULocTint = shaderInstanceGetUniformLocation(s_trackShaderProgram.vertexShader, "tint");

	/* Fixed attribute layout for N3DS_TrackVertex -- does not depend on any
	 * per-level allocation (unlike s_trackBufInfo, built in
	 * N3DS_TrackGeom_Upload once a level's vertex buffer address is known),
	 * so it is safe to build once here. v2's count is 4, not 3 like the
	 * packet path's color loader -- drawOrder rides as the 4th fetched byte
	 * (see N3DS_TrackVertex's own comment for why it can't be a signed
	 * GPU_BYTE group instead). */
	AttrInfo_Init(&s_trackAttrInfo);
	AttrInfo_AddLoader(&s_trackAttrInfo, 0, GPU_SHORT, 3);         /* v0 = position (x, y, z) */
	AttrInfo_AddLoader(&s_trackAttrInfo, 1, GPU_SHORT, 2);         /* v1 = texcoord (u, v) -- unused in 3a */
	AttrInfo_AddLoader(&s_trackAttrInfo, 2, GPU_UNSIGNED_BYTE, 4); /* v2 = color + biased drawOrder */
#endif /* CTR_NATIVE_TRACK_RENDERER */

#ifdef CTR_NATIVE_MODEL_RENDERER
	/* Rung 2's program. Fatal on failure for the same reason the other two
	 * are: a model-renderer build with no model shader would draw nothing the
	 * moment the toggle is flipped, and "nothing appeared" is a far more
	 * expensive thing to debug than a loud boot failure.
	 *
	 * NO AttrInfo built here. Model draws reuse the packet layout, which
	 * N3DS_BindPacketDrawState installs; building a second identical one would
	 * be a copy that can silently drift from the layout the vertices are
	 * actually written in. */
	s_modelShaderDvlb = DVLB_ParseFile((u32 *)ctr_model_shbin, ctr_model_shbin_size);
	if (s_modelShaderDvlb == NULL)
	{
		return 0;
	}
	shaderProgramInit(&s_modelShaderProgram);
	shaderProgramSetVsh(&s_modelShaderProgram, &s_modelShaderDvlb->DVLE[0]);
	s_modelULocProjection = shaderInstanceGetUniformLocation(s_modelShaderProgram.vertexShader, "projection");
	s_modelULocQx = shaderInstanceGetUniformLocation(s_modelShaderProgram.vertexShader, "qx");
	s_modelULocQy = shaderInstanceGetUniformLocation(s_modelShaderProgram.vertexShader, "qy");
	s_modelULocQw = shaderInstanceGetUniformLocation(s_modelShaderProgram.vertexShader, "qw");
	s_modelULocH = shaderInstanceGetUniformLocation(s_modelShaderProgram.vertexShader, "hParam");
	s_modelULocStereo = shaderInstanceGetUniformLocation(s_modelShaderProgram.vertexShader, "stereo");
	s_modelULocTint = shaderInstanceGetUniformLocation(s_modelShaderProgram.vertexShader, "tint");
	s_modelULocFade = shaderInstanceGetUniformLocation(s_modelShaderProgram.vertexShader, "fade");
#endif /* CTR_NATIVE_MODEL_RENDERER */

	return 1;
}

/* Defined with their users further down; N3DS_C3DExit frees them. */
static volatile int s_frameOpen;
static C3D_RenderTarget *s_renderTargetBottom;
static C3D_Tex s_bottomUiTex;
static int s_bottomUiTexReady;

/* One logged, flushed step of the exit sequence. The flush is the point: a
 * crash during exit must leave the last step on the card (kept across the next
 * boot as ctr3ds-prev.log). */
void N3DS_ExitLog(const char *step)
{
	char msg[96];

	snprintf(msg, sizeof(msg), "[CTR-3DS] exit: %s", step);
	N3DS_DebugLog(msg);
	N3DS_LogFlushNow();
}

/* First thing of the exit sequence (Platform_Shutdown): settings to disk, the
 * FTP and updater threads joined and its sockets closed, so nothing network-side outlives
 * the services under it. The relaunch after SITE INSTALL and a normal quit
 * both come through here. */
void N3DS_ExitBegin(void)
{
	N3DS_ExitLog("begin");
	N3DS_ConfigFlush();
	N3DS_ExitLog("settings saved");
	N3DS_FtpShutdown();
	N3DS_ExitLog("ftp stopped");
	Updater_Shutdown();
	N3DS_ExitLog("updater stopped");
}

static void N3DS_C3DTeardown(void)
{
	int i;

#ifdef CTR_NATIVE_TRACK_RENDERER
	N3DS_TrackGeom_Free();
	shaderProgramFree(&s_trackShaderProgram);
	if (s_trackShaderDvlb != NULL)
	{
		DVLB_Free(s_trackShaderDvlb);
		s_trackShaderDvlb = NULL;
	}
#endif

	for (i = 0; i < N3DS_VRAM_DISPLAY_TEX_COUNT; i++)
	{
		C3D_TexDelete(&s_vramDisplayTex[i]);
	}

	for (i = 0; i < s_atlasCount; i++)
	{
		C3D_TexDelete(&s_atlasTextures[i]);
	}
	s_atlasCount = 0;

	if (s_vertexBufferMem != NULL)
	{
		linearFree(s_vertexBufferMem);
		s_vertexBufferMem = NULL;
	}

	if (s_bottomUiTexReady)
	{
		C3D_TexDelete(&s_bottomUiTex);
		s_bottomUiTexReady = 0;
	}
	if (s_renderTargetBottom != NULL)
	{
		C3D_RenderTargetDelete(s_renderTargetBottom);
		s_renderTargetBottom = NULL;
	}
	if (s_renderTargetRight != NULL)
	{
		C3D_RenderTargetDelete(s_renderTargetRight);
		s_renderTargetRight = NULL;
	}
	if (s_renderTargetWide != NULL)
	{
		C3D_RenderTargetDelete(s_renderTargetWide);
		s_renderTargetWide = NULL;
	}
	if (s_renderTargetNarrow != NULL)
	{
		C3D_RenderTargetDelete(s_renderTargetNarrow);
		s_renderTargetNarrow = NULL;
	}
	s_renderTarget = NULL;

	shaderProgramFree(&s_shaderProgram);
	if (s_shaderDvlb != NULL)
	{
		DVLB_Free(s_shaderDvlb);
		s_shaderDvlb = NULL;
	}

	N3DS_ExitLog("gpu resources freed");
	C3D_Fini();
	N3DS_ExitLog("citro3d finalised");
}

static void N3DS_C3DTeardownThread(void *arg)
{
	(void)arg;
	N3DS_C3DTeardown();
}

/*
 * Two sequences, by exit reason:
 *  - our own exit (in-game quit, the FTP relaunch): the GPU is ours, so a frame
 *    left open is closed, the queue is synced and everything is freed in place
 *    (unchanged; the relaunch after SITE INSTALL depends on it).
 *  - the system closed the app (HOME -> Close, s_gpuGone): the queue was drained
 *    by the suspend hook while the GPU was ours, no frame has run since; the
 *    teardown runs on a thread with a 1 s timeout (sm-3ds 9aaf03c), never
 *    FrameSync (it waits for a GPU that is gone). If the render worker is still
 *    stuck citro3d is left as is: freeing its memory under it would crash.
 */
void N3DS_C3DExit(void)
{
	Thread t;

	s_c3dUp = 0;
	aptUnhook(&s_aptCookie);

	if (!s_gpuGone)
	{
		/* Nothing may still be queued on the GPU when its textures, targets and
		 * the command buffer go: close a frame left open (a quit mid-walk), then
		 * wait for the queue to drain. C3D_FrameSync also covers the display
		 * transfers of both screens. */
		if (s_frameOpen)
		{
			s_frameOpen = 0;
			C3D_FrameEnd(0);
			N3DS_ExitLog("open frame closed");
		}
		C3D_FrameSync();
		N3DS_ExitLog("gpu idle");
		N3DS_C3DTeardown();
		return;
	}

	if (N3DS_RenderWorkerStuck())
	{
		N3DS_ExitLog("citro3d left as is (render worker stuck)");
		return;
	}
	s_frameOpen = 0;
	t = threadCreate(N3DS_C3DTeardownThread, NULL, 32 * 1024, 0x30, -2, false);
	if (t == NULL)
	{
		N3DS_ExitLog("citro3d teardown thread failed, left as is");
		return;
	}
	/* A timeout comes back as a positive code: only 0 is the thread ended. */
	if (threadJoin(t, 1000000000ULL) == 0)
	{
		threadFree(t);
		N3DS_ExitLog("citro3d teardown thread joined");
	}
	else
	{
		N3DS_ExitLog("citro3d teardown timed out, left as is");
	}
}

/*
 * DIAGNOSTIC: real hardware can freeze inside the first boot-splash present
 * with no further output. The two blocking candidates are C3D_FrameBegin's
 * SYNCDRAW wait (previous command list never completed) and C3D_FrameEnd's
 * queue handoff. Trace the first few frame brackets so the stream names the
 * exact call that never returns; bounded so steady-state runs don't flood
 * sdmc:/ctr3ds.log.
 */
static int s_frameTraceBudget = 48;

static void N3DS_FrameTrace(const char *msg)
{
	if (s_frameTraceBudget > 0)
	{
		s_frameTraceBudget--;
		N3DS_DebugLog(msg);
	}
}

/*
 * g_dbg_depthTest isolates whether the depth test (state 1) or the track's
 * own depth writes (state 2) hide non-track content. Every state is a VISUAL
 * binary a human settles in one glance -- deliberately not a counter, for the
 * reason PORT_FEASIBILITY_3DS.md's "How to measure" section exists:
 *
 *   0 NORMAL  -- LEQUAL + depth writes. Today's behaviour, the baseline.
 *   1 NOTEST  -- GPU_ALWAYS + depth writes: pure submission (painter's) order.
 *                Content reappears  => the depth TEST is what hides it, so
 *                                      this is a depth-VALUE bug.
 *                Content still gone  => depth is irrelevant and the content is
 *                                      never drawn at all -- look at what
 *                                      skipping DrawLevelOvr1P took with it
 *                                      (MainFrame_RenderFrame.c's
 *                                      skipRetailTrackDraw), starting with the
 *                                      skybox, which that call does NOT draw
 *                                      and which is missing anyway.
 *   2 TRACKRO -- normal test, but the TRACK draws read-only against depth
 *                (GPU_WRITE_COLOR, applied in N3DS_TrackDraw_Begin). Isolates
 *                the track's own depth WRITES from every other variable: if
 *                only this state restores the karts, the track is stamping
 *                depth that outranks them, and the packet side is fine.
 *
 * State 1 vs 2 is the whole point -- 1 asks "is it depth at all", 2 asks "is it
 * OUR depth". Runtime, because the answer is worth more than a rebuild cycle:
 * dumpreq `depthtest [N]`.
 */
int g_dbg_depthTest = 0;

/*
 * s32 near-band polarity (ctr_track.v.pica's NEAR-BAND POLARITY block). 0 is
 * the pre-s32 build bit-for-bit; 1 sends track vertices at or behind the eye
 * to the FAR end of the depth axis instead of the near end.
 *
 * Lives in THIS translation unit like g_dbg_depthTest, because both of its
 * readers (the hParam uniform write and the dumpreq handler) are here.
 *
 * dumpreq `nearfar` only -- deliberately NOT a button. Unlike a perf A/B,
 * this one does not need a mid-race flip: the
 * sink is visible in a still frame, so booting once each way settles it, and a
 * dumpreq IS placeable before launch even on hardware.
 *
 * DEFAULT 0, INCLUDING in demo builds. It briefly rode
 * CTR_NATIVE_RENDERER_DEFAULT_ON so a watch-only sitting would see it armed;
 * the owner then watched that build and reported racers still sunk **on
 * sweeping aerial shots**, which falsifies the theory outright -- from a
 * camera high above the track there is no geometry at or behind the eye for
 * this to touch, so it cannot be what buries anything. A sink that is
 * unchanged by camera distance and angle is a CONSTANT OFFSET, a different
 * failure entirely. Kept (it is still strictly more correct than clamping
 * behind-eye vertices to maximally-near) but off, and no longer allowed to
 * ride along in a build where something else is being judged.
 */
/*
 * Preset ladder for the packet depth bias (see g_dbg_pktDepthBias, native_gpu.c).
 * Values are view.z units pulled toward the camera. Deliberately coarse and
 * short: this is dialled BY EYE mid-race on hardware, where a fine-grained
 * control the owner has to press twenty times is useless. 256 is the top rung
 * because it equals the track's own near-band clamp -- past that, packet
 * content starts winning against track surfaces it is genuinely behind, which
 * is the "racers through walls" failure the owner explicitly ruled out.
 * Shared by the hardware chord and the dumpreq token so the two agree.
 */
static int N3DS_NextPktBias(int cur)
{
	static const int ladder[5] = {0, 32, 64, 128, 256};
	int i;

	for (i = 0; i < 5; i++)
	{
		if (ladder[i] == cur)
		{
			return ladder[(i + 1) % 5];
		}
	}
	return 0; /* off-ladder (set via 'pktbias N') rejoins at the bottom */
}

/*
 * C3D_FrameBegin(SYNCDRAW) aligns the start of every frame build to the
 * hardware vblank; that alignment is native-only overhead, not pacing, since
 * the 30fps cap is enforced by the game itself (ReadyToFlip counts the
 * emulated 60Hz clock, not phase-locked to the panel) and presentation is
 * vblank-latched by GSP regardless, so nothing tears without it. 1 = align,
 * 0 = begin the moment the GPU is free. Runtime A/B: dumpreq `framesync`.
 *
 * Default 0: hardware-measured, Tubes mono 41->34.7ms, stereo 49->36.2ms --
 * most of stereo's extra frame cost was this wait rounding frames up to the
 * next vblank multiple, not render cost.
 */
int g_dbg_frameSync = 0;

/*
 * What C3D_FrameEnd flushes from the CPU's data cache before the GPU reads the
 * frame. 0 (default): C3D_FrameEnd(0), i.e. citro3d's GSPGPU_FlushDataCache
 * over the WHOLE linear heap (32 MiB on an Old 3DS, 88 MiB on a New 3DS) every
 * frame. 1: only what the CPU wrote for this frame and nobody flushed yet --
 * the vertex range [0, s_vertexCursor) -- plus GX_CMDLIST_FLUSH, which has
 * GSP flush the command list itself. Every other CPU write the GPU reads
 * flushes at its own site: decoded cells and track-atlas rects
 * (N3DS_C3DUploadTileBlock), the track geometry block and its per-frame
 * patches, the VRAM-display chunks, the bottom-UI texture. dumpreq
 * `c3dflush [N]`; [ENDPROF] `fend` is the whole FrameEnd and `flush` the
 * range flush of mode 1. Off by default until hardware says the range flush
 * is the cheaper one (the kernel may well clean the whole L1 for a range that
 * large, which would make mode 0 the cheap one).
 */
int g_dbg_c3dFlush = 0;

/* Nonzero between a successful C3D_FrameBegin and C3D_FrameEnd. citro3d
 * points libctru's GPU command buffer at NULL once a frame ends, so ANY draw
 * or state change issued outside the bracket is a svcBreak (GPUCMD_Add's
 * "no buffer" panic, gpu.c) -- a hard crash instead of a skipped draw. */
static volatile int s_frameOpen = 0;
static unsigned s_outsideFrameDraws = 0;

int N3DS_C3DFrameOpen(void)
{
	return s_frameOpen;
}

/* Called by a draw site that found no open frame: counted, logged (first and
 * every 256th) so the offender is identifiable from the log, never fatal. */
void N3DS_C3DNoteDrawOutsideFrame(const char *site)
{
	char msg[96];

	if ((s_outsideFrameDraws++ & 255u) == 0)
	{
		snprintf(msg, sizeof(msg), "[CTR-3DS] draw outside a frame skipped at %s (n=%u)", site, s_outsideFrameDraws);
		N3DS_DebugLog(msg);
	}
}

/* ------------------------------------------------ feedback blur (clock) --- */
/*
 * The clock item's screen blur (game/Display.c DISPLAY_Blur_Main) draws the
 * previous presented frame back over the new one, slightly zoomed and at 50%,
 * every frame the effect is live; the intro flybys drive the same call. On PS1
 * that is a VRAM-to-VRAM textured quad. Here the previous frame still sits in
 * the render target's colour buffer when the next frame begins, so
 * N3DS_FBBlurCopyPrevious queues one GPU texture copy of it (VRAM to VRAM, 375
 * KB) ahead of the clear, and N3DS_C3DFeedbackBlurDraw draws the game's tiles
 * from that copy. No CPU readback, no decode, nothing at all on the frames the
 * effect is off. The walk marks the effect as wanted (N3DS_FBBlurNoteWanted);
 * the copy follows at the next frame begin, so the effect's first frame draws
 * nothing, which is what retail does too (blurCameraMask).
 *
 * Layout: the colour buffer is 240x400 RGBA8 in PICA tiles, rotated (its rows
 * are screen columns). The copy keeps the bytes and pads each 8-row tile row
 * from 240 to 256 texels, so the texture (256x512, same format) holds memory
 * row a = screen x, column c = 239 - screen y. PICA's T axis is bottom-up
 * (see the atlas V flip in native_renderer_3ds.c), so t = 1 - a/512 and
 * s = c/256. dumpreq `fbblurflip N` mirrors either axis if hardware disagrees
 * (bit 0: rows, bit 1: columns); `fbblur 0` drops the effect (the old build).
 */
#define N3DS_FBBLUR_TEX_W 256
#define N3DS_FBBLUR_TEX_H 512
#define N3DS_FBBLUR_MAX_TILES 16

int g_dbg_fbBlur = 1;
/* Debug ITEMS page / dumpreq giveitem, hititem (include/platform/debug_items.h). */
int g_dbg_giveItem = -1;
int g_dbg_hitItem = -1;
int g_dbg_fbBlurFlip = 0;
static C3D_Tex s_fbBlurTex[2];
/* Wide mode (800 rows, so a 256x1024 texture, 1 MiB of VRAM): made the first
 * time the effect runs wide; there is no right eye in wide mode. */
#define N3DS_FBBLUR_WIDE_TEX_H 1024
static C3D_Tex s_fbBlurTexWide;
static int s_fbBlurWideState = 0; /* 0 not allocated yet, 1 ready, -1 refused */
static int s_fbBlurLastScale = 1; /* panel scale of the frame the colour buffer holds */
static int s_fbBlurUseWide = 0;   /* this frame's copy went to s_fbBlurTexWide */
static int s_fbBlurTexState = 0; /* 0 not allocated yet, 1 ready, -1 refused */
static int s_fbBlurHasRight = 0;
static int s_fbBlurWant = 0;     /* frames left to copy at frame begin */
static int s_fbBlurCopied = 0;   /* bit 0: left copy queued this frame, bit 1: right */
static int s_fbBlurLastStereo = 0;
static int s_fbBlurBase = -1;    /* this frame's tile vertices, for the right eye */
static int s_fbBlurVerts = 0;
static unsigned s_fbBlurFrames = 0;

void N3DS_FBBlurNoteWanted(void)
{
	s_fbBlurWant = 2;
}

static int N3DS_FBBlurAlloc(void)
{
	int i;

	if (s_fbBlurTexState != 0)
	{
		return s_fbBlurTexState > 0;
	}
	s_fbBlurTexState = -1;
	s_fbBlurHasRight = (s_renderTargetRight != NULL) ? 1 : 0;
	for (i = 0; i < (1 + s_fbBlurHasRight); i++)
	{
		if (!C3D_TexInitVRAM(&s_fbBlurTex[i], N3DS_FBBLUR_TEX_W, N3DS_FBBLUR_TEX_H, GPU_RGBA8))
		{
			if (i == 0)
			{
				N3DS_DebugLog("[CTR-3DS] fbblur: no VRAM for the copy, effect off");
				return 0;
			}
			s_fbBlurHasRight = 0; /* the right eye then reuses the left copy */
			break;
		}
		C3D_TexSetFilter(&s_fbBlurTex[i], GPU_LINEAR, GPU_LINEAR);
		C3D_TexSetWrap(&s_fbBlurTex[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	}
	s_fbBlurTexState = 1;
	N3DS_DebugLog(s_fbBlurHasRight ? "[CTR-3DS] fbblur: copy textures ready (2 x 512 KB VRAM)" : "[CTR-3DS] fbblur: copy texture ready (512 KB VRAM)");
	return 1;
}

static int N3DS_FBBlurAllocWide(void)
{
	if (s_fbBlurWideState != 0)
	{
		return s_fbBlurWideState > 0;
	}
	s_fbBlurWideState = -1;
	if (!C3D_TexInitVRAM(&s_fbBlurTexWide, N3DS_FBBLUR_TEX_W, N3DS_FBBLUR_WIDE_TEX_H, GPU_RGBA8))
	{
		N3DS_DebugLog("[CTR-3DS] fbblur: no VRAM for the wide copy, effect off in wide mode");
		return 0;
	}
	C3D_TexSetFilter(&s_fbBlurTexWide, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetWrap(&s_fbBlurTexWide, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	s_fbBlurWideState = 1;
	N3DS_DebugLog("[CTR-3DS] fbblur: wide copy texture ready (1 MB VRAM)");
	return 1;
}

static void N3DS_FBBlurCopyTarget(C3D_RenderTarget *target, C3D_Tex *tex)
{
	/* One tile row: 240/8 tiles x 256 bytes in, the same plus a 2-tile gap
	 * out. GX_BUFFER_DIM takes 16-byte units for TextureCopy. Queued on
	 * citro3d's GX queue like the clears that follow it, so it runs after the
	 * previous frame's transfer and before this frame's clear. */
	const u32 lineBytes = (240u / 8u) * 256u;
	const u32 gapBytes = ((N3DS_FBBLUR_TEX_W - 240u) / 8u) * 256u;

	GX_TextureCopy((u32 *)target->frameBuf.colorBuf, GX_BUFFER_DIM(lineBytes >> 4, 0), (u32 *)tex->data, GX_BUFFER_DIM(lineBytes >> 4, gapBytes >> 4),
	               lineBytes * ((u32)target->frameBuf.height / 8u), GX_TRANSFER_RAW_COPY(1));
}

/* Frame begin, before the clears (N3DS_C3DBeginFrame). */
static void N3DS_BottomCacheCopy(void); /* #17, with the bottom pass below */

static void N3DS_FBBlurCopyPrevious(void)
{
	const int lastStereo = s_fbBlurLastStereo;

	s_fbBlurCopied = 0;
	s_fbBlurBase = -1;
	s_fbBlurVerts = 0;
	s_fbBlurLastStereo = s_stereoFrameActive;
	{
		/* The colour buffer holds the last frame only if it was drawn at this
		 * frame's panel width (the target is a different one otherwise). */
		const int lastScale = s_fbBlurLastScale;

		s_fbBlurLastScale = s_topPanelScale;
		if (lastScale != s_topPanelScale)
		{
			return;
		}
	}
	if ((s_fbBlurWant <= 0) || !g_dbg_fbBlur)
	{
		return;
	}
	s_fbBlurWant--;
	s_fbBlurUseWide = 0;
	if (s_topPanelScale > 1)
	{
		if (!N3DS_FBBlurAllocWide())
		{
			return;
		}
		N3DS_FBBlurCopyTarget(s_renderTarget, &s_fbBlurTexWide);
		s_fbBlurUseWide = 1;
		s_fbBlurCopied = 1;
		return;
	}
	if (!N3DS_FBBlurAlloc())
	{
		return;
	}
	N3DS_FBBlurCopyTarget(s_renderTarget, &s_fbBlurTex[0]);
	s_fbBlurCopied = 1;
	/* The right target holds last frame's right eye only if last frame was
	 * stereo too; otherwise that eye samples the left copy. */
	if (s_stereoFrameActive && lastStereo && s_fbBlurHasRight && (s_renderTargetRight != NULL))
	{
		N3DS_FBBlurCopyTarget(s_renderTargetRight, &s_fbBlurTex[1]);
		s_fbBlurCopied |= 2;
	}
}

/* PSX display coordinates -> texture numerators (the shader divides by 2048).
 * The window is the projection's (N3DS_C3DSetProjection keeps it). */
static void N3DS_FBBlurTexcoord(float px, float py, s16 *u, s16 *v)
{
	const float sc = (float)s_topPanelScale;
	const float texH = s_fbBlurUseWide ? (float)N3DS_FBBLUR_WIDE_TEX_H : (float)N3DS_FBBLUR_TEX_H;
	const float vpX = g_dbg_widescreen ? 0.0f : (float)N3DS_TOP_CONTENT_X * sc;
	const float vpW = (g_dbg_widescreen ? 400.0f : (float)N3DS_TOP_CONTENT_W) * sc;
	float a = vpX + (((px - s_uiWinL) * vpW) / (s_uiWinR - s_uiWinL)); /* panel x = colour-buffer row */
	float c = 240.0f - ((py * 240.0f) / s_projWinB);                   /* 240 - panel y = column */

	if (g_dbg_fbBlurFlip & 1)
	{
		a = (400.0f * sc) - a;
	}
	if (g_dbg_fbBlurFlip & 2)
	{
		c = 240.0f - c;
	}
	*u = (s16)(c * (2048.0f / (float)N3DS_FBBLUR_TEX_W));
	*v = (s16)(2048.0f - (a * (2048.0f / texH)));
}

static void N3DS_FBBlurBindDraw(int eye)
{
	/* Packet program, layout and combiner: the right eye's replay can end
	 * inside a track/model bracket. */
	N3DS_BindPacketDrawState();
	C3D_TexBind(0, s_fbBlurUseWide ? &s_fbBlurTexWide : &s_fbBlurTex[((eye == 1) && (s_fbBlurCopied & 2)) ? 1 : 0]);
	N3DS_C3DSetColorDoubling(0);
	N3DS_C3DSetBlendMode(1); /* 0.5 * dst + 0.5 * src, PS1 TRANS_50 */
	/* Zero parallax: each eye samples its own previous picture at the same
	 * panel position, so the ghost keeps that eye's parallax by itself. */
	if (s_uLocStereo >= 0)
	{
		C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uLocStereo, 0.0f, 0.0f, 0.0f, 0.0f);
	}
	if (s_uLocStereoUi >= 0)
	{
		C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uLocStereoUi, 0.0f, 0.0f, 0.0f, 0.0f);
	}
	C3D_DrawArrays(GPU_TRIANGLES, s_fbBlurBase, s_fbBlurVerts);
	N3DS_StereoUploadUniform(s_uLocStereo, (const float(*)[4])s_stereoVecPkt);
	N3DS_StereoUploadUniform(s_uLocStereoUi, (const float(*)[4])s_stereoVecUi);
}

/* tiles: count x {dstX0, dstY0, dstX1, dstY1, srcX0, srcY0, srcX1, srcY1},
 * all in display-relative PSX coordinates. Left eye; the right eye redraws
 * the same vertices at the end of N3DS_StereoRenderRightEye. */
void N3DS_C3DFeedbackBlurDraw(const float *tiles, int count)
{
	N3DS_Vertex verts[N3DS_FBBLUR_MAX_TILES * 6];
	int t, n = 0;

	if (!s_frameOpen || !(s_fbBlurCopied & 1) || (count <= 0))
	{
		return;
	}
	if (count > N3DS_FBBLUR_MAX_TILES)
	{
		count = N3DS_FBBLUR_MAX_TILES;
	}

	for (t = 0; t < count; t++)
	{
		const float *tile = tiles + (t * 8);
		float dx0 = tile[0], dy0 = tile[1], dx1 = tile[2], dy1 = tile[3];
		float sx0 = tile[4], sy0 = tile[5], sx1 = tile[6], sy1 = tile[7];
		s16 u0, v0, u1, v1;
		int i;

		if ((dx1 <= dx0) || (dy1 <= dy0))
		{
			continue;
		}
		/* REAL widescreen: a tile on the display's edge reaches the panel's
		 * edge (the game knows only the 4:3 rect), its source following at
		 * the tile's own scale. */
		if (s_uiWinL < 0.0f)
		{
			const float k = (sx1 - sx0) / (dx1 - dx0);

			if (dx0 <= 0.5f)
			{
				sx0 -= (dx0 - s_uiWinL) * k;
				dx0 = s_uiWinL;
			}
			if (dx1 >= (s_projDispW - 0.5f))
			{
				sx1 += (s_uiWinR - dx1) * k;
				dx1 = s_uiWinR;
			}
		}
		N3DS_FBBlurTexcoord(sx0, sy0, &u0, &v0);
		N3DS_FBBlurTexcoord(sx1, sy1, &u1, &v1);

		/* Two triangles; each corner's texcoord is mapped on its own, which
		 * swaps the axes for the rotated buffer: screen x moves v, y moves u. */
		verts[n + 0].x = (s16)dx0; verts[n + 0].y = (s16)dy0; verts[n + 0].u = u0; verts[n + 0].v = v0;
		verts[n + 1].x = (s16)dx0; verts[n + 1].y = (s16)dy1; verts[n + 1].u = u1; verts[n + 1].v = v0;
		verts[n + 2].x = (s16)dx1; verts[n + 2].y = (s16)dy1; verts[n + 2].u = u1; verts[n + 2].v = v1;
		verts[n + 3] = verts[n + 0];
		verts[n + 4] = verts[n + 2];
		verts[n + 5].x = (s16)dx1; verts[n + 5].y = (s16)dy0; verts[n + 5].u = u0; verts[n + 5].v = v1;
		for (i = 0; i < 6; i++)
		{
			verts[n + i].z = N3DS_DEPTH_TOPMOST;
			verts[n + i].w = N3DS_DEPTH_TOPMOST;
			verts[n + i].r = 255;
			verts[n + i].g = 255;
			verts[n + i].b = 255;
			verts[n + i]._pad = 0;
		}
		n += 6;
	}
	if (n == 0)
	{
		return;
	}

	s_fbBlurBase = N3DS_C3DAppendVertices(verts, n);
	if (s_fbBlurBase < 0)
	{
		return;
	}
	s_fbBlurVerts = n;
	N3DS_FBBlurBindDraw(0);

	if ((s_fbBlurFrames++ & 255u) == 0u)
	{
		char msg[112];

		snprintf(msg, sizeof(msg), "[CTR-3DS] fbblur: frame %u tiles=%d src0=%d,%d..%d,%d stereoCopy=%d", s_fbBlurFrames, count, (int)tiles[4], (int)tiles[5],
		         (int)tiles[6], (int)tiles[7], (s_fbBlurCopied & 2) ? 1 : 0);
		N3DS_DebugLog(msg);
	}
}

/* Right eye, after the journal replay (N3DS_StereoRenderRightEye). */
static void N3DS_FBBlurDrawRightEye(void)
{
	if ((s_fbBlurBase >= 0) && (s_fbBlurVerts > 0))
	{
		N3DS_FBBlurBindDraw(1);
	}
}

/*
 * 800px wide mode (g_cfg_wide800, n3ds_backend.h). The top panel then takes
 * 800 columns instead of 400: the same picture with twice the horizontal
 * detail -- the game's 512/640-unit display gets 1.25 panel px per unit
 * instead of 0.625, so HUD, text and textures stop losing columns. The ortho
 * window (N3DS_C3DSetProjection) is unchanged; only the viewport and every
 * panel-pixel quantity scale by 2. Wide and stereo exclude each other in
 * hardware: ON turns 3D off, AUTO is wide while the slider is down and the
 * normal 400px stereo target as soon as it goes up. Swapped here, before the
 * frame opens, so a frame never mixes the two.
 */
int N3DS_WideSupported(void)
{
	return !s_isOld2ds && !s_wideRefused;
}

static void N3DS_WideApply(void)
{
	int want = 0;

	if ((g_cfg_wide800 != 0) && !s_wideRefused)
	{
		want = 1;
		if ((g_cfg_wide800 == 2) && g_dbg_stereo && (s_renderTargetRight != NULL) && (osGet3DSliderState() > 0.01f))
		{
			want = 0; /* AUTO: the slider is up, 3D wins */
		}
	}
	if (want == (s_topPanelScale > 1))
	{
		return;
	}
	if (want)
	{
		if (s_isOld2ds)
		{
			s_wideRefused = 1;
			N3DS_DebugLog("[CTR-3DS] wide800: Old 2DS has no 800px mode, staying at 400");
			return;
		}
		if (s_renderTargetWide == NULL)
		{
			s_renderTargetWide = C3D_RenderTargetCreate(240, 800, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
			if (s_renderTargetWide == NULL)
			{
				char msg[80];

				s_wideRefused = 1;
				snprintf(msg, sizeof(msg), "[CTR-3DS] wide800: no VRAM for the 240x800 target (%lu KB free)", (unsigned long)(vramSpaceFree() >> 10));
				N3DS_DebugLog(msg);
				return;
			}
		}
		C3D_RenderTargetSetOutput(s_renderTargetWide, GFX_TOP, GFX_LEFT, N3DS_DISPLAY_TRANSFER_FLAGS);
		gfxSet3D(false);
		gfxSetWide(true);
		s_renderTarget = s_renderTargetWide;
		s_topPanelScale = 2;
	}
	else
	{
		C3D_RenderTargetSetOutput(s_renderTargetNarrow, GFX_TOP, GFX_LEFT, N3DS_DISPLAY_TRANSFER_FLAGS);
		gfxSetWide(false);
		gfxSet3D(s_has3dPanel != 0);
		s_renderTarget = s_renderTargetNarrow;
		s_topPanelScale = 1;
	}
	/* The window is the same; the pixels across it are not. */
	s_uiPsxPerPx = (s_uiWinR - s_uiWinL) / ((g_dbg_widescreen ? 400.0f : (float)N3DS_TOP_CONTENT_W) * (float)s_topPanelScale);
	{
		char msg[96];

		snprintf(msg, sizeof(msg), "[CTR-3DS] wide800: top panel %d px (cfg %d), VRAM free %lu KB", N3DS_TopPanelW(), g_cfg_wide800,
		         (unsigned long)(vramSpaceFree() >> 10));
		N3DS_DebugLog(msg);
	}
}

void N3DS_C3DBeginFrame(void)
{
	/* Latch the physical 3D slider for the whole frame BEFORE anything is
	 * cleared or uploaded: the latch decides whether the right target gets
	 * cleared, which parallax the left eye's own uniforms carry, and whether
	 * the draw journal records. Pure CPU, so it sits ahead of the SYNCDRAW
	 * wait rather than inside the frame bracket. */
	const unsigned long long endProfT = N3DS_EndProfNow();

	N3DS_WideApply();
	N3DS_StereoLatchFrame();

	N3DS_FrameTrace("[CTR-3DS] FrameBegin: enter (SYNCDRAW wait)");
	if (!N3DS_GuardedFrameBegin(g_dbg_frameSync ? 1 : 0))
	{
		/* The GPU is gone (closing from HOME): this frame is skipped; every
		 * draw site checks s_frameOpen, and EndFrame passes. */
		return;
	}
	N3DS_FrameTrace("[CTR-3DS] FrameBegin: returned");
	s_frameOpen = 1;
	/* Before the clears: the colour buffer still holds the frame just
	 * presented, which the clock blur draws back (see above). */
	N3DS_FBBlurCopyPrevious();
	N3DS_BottomCacheCopy();
	/* Depth clears to FAR. Mtx_OrthoTilt maps LARGER vertex z to SMALLER
	 * stored depth (verified empirically, see below), so far = max. */
	C3D_RenderTargetClear(s_renderTarget, C3D_CLEAR_ALL, 0x000000FF, 0x00FFFFFF);
	if (s_stereoFrameActive)
	{
		/* Only on stereo frames: a cleared-but-never-drawn right target
		 * would still cost the clear, and with the barrier off nothing
		 * presents it anyway. */
		C3D_RenderTargetClear(s_renderTargetRight, C3D_CLEAR_ALL, 0x000000FF, 0x00FFFFFF);
	}
	C3D_FrameDrawOn(s_renderTarget);

	/*
	 * Depth substrate: every prim carries its OT-emission ordinal as z, so
	 * later-submitted always wins the depth test -- painter's order in the
	 * depth buffer, making submission REORDER legal for the cross-bucket
	 * merge. Polarity was settled EMPIRICALLY and the first guess (GEQUAL +
	 * clear 0) was wrong in an instructive way: inverted layering does NOT
	 * look broken in back-to-front world scenes (far-wins camouflages as
	 * plausible occlusion) -- it announces itself by ERASING late-drawn
	 * content: the loading flag's LOADING letters, the DEMO MODE banner,
	 * the karts. Mtx_OrthoTilt maps larger vertex z to smaller stored
	 * depth, so the correct pair is LEQUAL + clear-to-max. If this ever
	 * needs re-deriving, use the loading screen's letters as the canary,
	 * not world layering.
	 */
	/* State 2 (TRACKRO) leaves this at the normal pair -- it only narrows the
	 * write mask for the track's own draws, inside N3DS_TrackDraw_Begin. */
	if (g_dbg_depthTest == 1)
	{
		C3D_DepthTest(true, GPU_ALWAYS, GPU_WRITE_ALL);
	}
	else
	{
		C3D_DepthTest(true, GPU_LEQUAL, GPU_WRITE_ALL);
	}

	/*
	 * Pillarbox the top screen to the bottom screen's 4:3-equivalent width.
	 * Top panel is 400 wide, bottom is 320 -- PSX content is
	 * meant for 4:3, and letting it fill the full 400 (what the ortho range
	 * alone can't prevent, see NativeRenderer_BeginScene) shows ~40 extra PSX
	 * columns of world per edge that were never meant to be on screen.
	 *
	 * The render target is stored sideways, 240x400 (see
	 * C3D_RenderTargetCreate above), for the 3DS's rotated panel, so
	 * screen-X is this buffer's Y axis, not X. A *centred* crop is symmetric
	 * either way that rotation runs, so which physical edge is which doesn't
	 * matter here: (400-320)/2 = 40px margin, full 240 untouched on the
	 * buffer's other axis (both screens are 240 tall, no vertical crop).
	 * Fixed hardware constants, not DISPENV-dependent, so set once a frame
	 * here rather than threaded through as a parameter.
	 *
	 * N3DS_TOP_CONTENT_* (n3ds_backend.h) mirror this crop for anything that
	 * reads the presented frame back -- keep them in lockstep with this call
	 * (N3DS_CopyDisplayedTopFrame samples only the content region, else the
	 * pause background re-ingests the black bars and shows them squeezed
	 * inside the picture -- user-reported on hardware).
	 *
	 * Any nonzero g_dbg_widescreen lifts the crop. Mode 1 alone is an
	 * anamorphic STRETCH; mode 2 (REAL) pairs the lift with the extended
	 * ortho window in N3DS_C3DSetProjection -- see the flag's definition.
	 * KNOWN while wide: the pause-background readback still samples the
	 * 320-wide CONTENT region, so the paused backdrop is center-cropped;
	 * and full-screen packet quads (fades, pause dim) cover only the
	 * centered 4:3 band, leaving the margins undimmed.
	 */
	C3D_SetViewport(0, (g_dbg_widescreen ? 0 : N3DS_TOP_CONTENT_X) * s_topPanelScale, 240,
	                (g_dbg_widescreen ? 400 : N3DS_TOP_CONTENT_W) * s_topPanelScale);

	C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_uLocProjection, &s_projection);
	/* Left eye's parallax (zero in mono) -- rides beside the projection for
	 * the same reason it does in N3DS_BindPacketDrawState. */
	N3DS_StereoUploadUniform(s_uLocStereo, (const float(*)[4])s_stereoVecPkt);
	/* UI pop-out rides the same re-upload -- it sits on f5, which the model
	 * program uses for qy, so it must be re-asserted on every return to packet
	 * state exactly as the stereo vector is. */
	N3DS_StereoUploadUniform(s_uLocStereoUi, (const float(*)[4])s_stereoVecUi);
	N3DS_TintUploadUniform(s_uLocTint, (const float(*)[4])s_tintVecPkt);

	/* Every draw this frame appends into the SAME persistent buffer at a
	 * fresh offset (see the header comment on N3DS_C3DAppendVertices) --
	 * reset the write cursor once per frame, not per draw. */
	s_vertexCursor = 0;
	(void)N3DS_EndProfMark(N3DS_ENDPROF_BEGIN, endProfT);
}

/* GPU-time window accumulator (see n3ds_backend.h). Written on whichever
 * thread ends frames (the render worker when the queue is live), fetched from
 * the game thread once per [PERF] window -- a torn read costs one frame of a
 * 64-frame average, so no lock. */
static float s_gtCpuMs;
static float s_gtGpuMs;
static unsigned s_gtFrames;

void N3DS_C3DEndFrame(void)
{
	/* C3D_FrameEnd only submits the command list -- it does not itself wait
	 * for the GPU (that wait is deferred to the NEXT frame's
	 * N3DS_GuardedFrameBegin) -- but it is bracketed the same way so a future
	 * libctru version that blocks here is not a silent hole in the coverage. */
	const int beatThread = N3DS_BeatCurrentThreadId();

	if (!s_frameOpen)
	{
		return;
	}
	N3DS_FrameTrace("[CTR-3DS] FrameEnd: enter (submit)");
	N3DS_BeatMark(beatThread, N3DS_BEAT_WHERE_FRAMEEND);
	s_frameOpen = 0;
	if (g_dbg_c3dFlush && (s_vertexBufferMem != NULL))
	{
		const unsigned long long flushT = N3DS_EndProfNow();

		if (s_vertexCursor > 0)
		{
			N3DS_FlushDcache(s_vertexBufferMem, (u32)((size_t)s_vertexCursor * sizeof(N3DS_Vertex)));
		}
		(void)N3DS_EndProfMark(N3DS_ENDPROF_FLUSH, flushT);
		C3D_FrameEnd(GX_CMDLIST_FLUSH);
	}
	else
	{
		C3D_FrameEnd(0);
	}
	N3DS_BeatMark(beatThread, N3DS_BEAT_WHERE_OK);
	N3DS_FrameTrace("[CTR-3DS] FrameEnd: returned");

	/* Read here rather than in BeginFrame so the pair is sampled once per
	 * real rendered frame. cpuTime is stamped inside C3D_FrameEnd for the
	 * frame just submitted; gpuTime is stamped by the GX queue-finish
	 * callback, so it belongs to the PREVIOUS completed frame -- a one-frame
	 * skew that vanishes in a windowed average. */
	s_gtCpuMs += C3D_GetProcessingTime();
	s_gtGpuMs += C3D_GetDrawingTime();
	s_gtFrames++;
}

void N3DS_C3DGpuTimeWindow(int *cpuUs, int *gpuUs, unsigned *frames)
{
	unsigned n = s_gtFrames;

	*cpuUs = (n != 0) ? (int)((s_gtCpuMs * 1000.0f) / (float)n) : 0;
	*gpuUs = (n != 0) ? (int)((s_gtGpuMs * 1000.0f) / (float)n) : 0;
	*frames = n;
	s_gtCpuMs = 0.0f;
	s_gtGpuMs = 0.0f;
	s_gtFrames = 0;
}

int N3DS_C3DAppendVertices(const N3DS_Vertex *vertices, int count)
{
	int base;
	N3DS_Vertex *dst;

	if ((count <= 0) || ((s_vertexCursor + count) > N3DS_MAX_FRAME_VERTICES))
	{
		return -1;
	}

	base = s_vertexCursor;
	dst = (N3DS_Vertex *)s_vertexBufferMem + base;
	memcpy(dst, vertices, (size_t)count * sizeof(N3DS_Vertex));
	s_vertexCursor += count;

	if (s_vertexHighWater < s_vertexCursor)
	{
		s_vertexHighWater = s_vertexCursor;
	}

	return base;
}

N3DS_Vertex *N3DS_C3DReserveVertices(int count, int *baseOut)
{
	int base;

	if ((count <= 0) || ((s_vertexCursor + count) > N3DS_MAX_FRAME_VERTICES))
	{
		*baseOut = -1;
		return NULL;
	}

	base = s_vertexCursor;
	s_vertexCursor += count;
	if (s_vertexHighWater < s_vertexCursor)
	{
		s_vertexHighWater = s_vertexCursor;
	}

	*baseOut = base;
	return (N3DS_Vertex *)s_vertexBufferMem + base;
}

int N3DS_C3DFrameVertexHighWater(void)
{
	return s_vertexHighWater;
}

void N3DS_C3DDrawTriangles(int startVertex, int triangleCount)
{
	if (!s_frameOpen)
	{
		N3DS_C3DNoteDrawOutsideFrame("N3DS_C3DDrawTriangles");
		return;
	}
	C3D_DrawArrays(GPU_TRIANGLES, startVertex, triangleCount * 3);
}

/*
 * 8x8 texels * 2 bytes/texel (RGBA5551) -- one PICA200 tile, tiled
 * contiguously.
 *
 * Previously RGBA8. The decode cache encoded a three-level alpha
 * (0 punch-through / 128 opaque / 255 STP-on) but NOTHING ever read the
 * 128-vs-255 distinction: the only alpha test in this file is a single
 * C3D_AlphaTest(true, GPU_GEQUAL, 1), i.e. zero-vs-nonzero. So half of
 * every cell's memory was carrying a distinction no code consumed.
 *
 * Halving the texel doubles the number of cache cells the same linear memory
 * buys, and cell COUNT was the measured bottleneck: playing the menu showed
 * 1441 capacity misses per 32-frame window (~45/frame) against a saturated
 * 63/63 working set, plus 2052 evictions of cells a queued draw still
 * referenced -- which is the visible texture corruption. The STP two-pass
 * blend recovered the STP bit exactly as predicted here: from
 * VRAM at decode time, baked into per-view cells (N3DS_TexView), keeping
 * this format one bit of alpha.
 */
#define N3DS_TILE_BYTES (64 * 2)

/*
 * Manual sub-rect write -- see the header comment for why C3D_TexUpload
 * can't be used here. PICA200 tiling addresses 8x8-texel tiles in simple
 * row-major order across a texture's FULL width (verified against
 * tex3ds's reference swizzle, see native_renderer_3ds.c). A tile block is a
 * tilesWide x tilesHigh square positioned at tile offset (baseTileCol,
 * baseTileRow) within the destination texture's own tile grid
 * (tilesPerRow x tilesPerRow); each of its tile-rows is tilesWide
 * CONSECUTIVE tiles, which -- because tile-column is the fastest-varying
 * index in row-major order -- are contiguous in the texture's memory too,
 * so one memcpy per tile-row is exact and correct, not an approximation.
 *
 * Shared by the whole-cell (32x32-tile) and sub-cell (8x8-tile) decode-cache
 * upload wrappers below, AND by the
 * native track renderer's dedicated atlas pool (N3DS_TrackAtlas_UploadRect,
 * rung 2b) -- generalized from a hardcoded s_atlasTextures[]/
 * N3DS_ATLAS_DIM to an explicit destination texture + tiles-per-row so both
 * pools can share one blit implementation rather than duplicating it.
 * tilesWide/tilesHigh must be used for ALL FOUR of the base-tile calc (the
 * caller's job here, via baseTileCol/baseTileRow), the loop bound, the
 * srcRow stride, and the memcpy width -- getting only the loop bound right
 * and leaving srcRow/memcpy at a stale hardcoded stride was caught in review
 * before this shipped (correct only for a 32-wide caller, silently wrong for
 * an 8-wide one).
 */
static void N3DS_C3DUploadTileBlock(C3D_Tex *tex, int tilesPerRow, int baseTileCol, int baseTileRow, int tilesWide,
                                     int tilesHigh, const void *tiled)
{
	const u8 *src = (const u8 *)tiled;
	u8 *texData;
	int localTileRow;

	if (tex == NULL)
	{
		return;
	}

	texData = (u8 *)tex->data;

	for (localTileRow = 0; localTileRow < tilesHigh; localTileRow++)
	{
		const int dstTileRow = baseTileRow + localTileRow;
		u8 *dstRow = texData + (size_t)((dstTileRow * tilesPerRow) + baseTileCol) * N3DS_TILE_BYTES;
		const u8 *srcRow = src + (size_t)localTileRow * tilesWide * N3DS_TILE_BYTES;

		memcpy(dstRow, srcRow, (size_t)tilesWide * N3DS_TILE_BYTES);
	}

	/*
	 * Flush the just-written region to physical RAM. Without this the GPU (and,
	 * critically, Azahar's/Citra's host-side texture cache) never learns the
	 * texture's content changed: after a cell is evicted and re-decoded for a
	 * new texture, the emulator keeps serving the cell's PREVIOUS occupant, which
	 * is exactly the "recognizable textures showing up in the wrong places on the
	 * track" corruption. This is the missing counterpart to a C3D_TexUpload that
	 * the raw-memcpy upload path above never had. Flush the bounding range of
	 * the rows written (over-flushing the inter-row gaps is harmless -- the data
	 * there is already correct, and a slightly larger invalidation just re-reads
	 * a little more of the texture). GSPGPU_FlushDataCache rounds to cache lines
	 * internally, so an unaligned start/size is fine. */
	{
		u8 *flushStart = texData + (size_t)((baseTileRow * tilesPerRow) + baseTileCol) * N3DS_TILE_BYTES;
		size_t flushBytes = (size_t)(((tilesHigh - 1) * tilesPerRow) + tilesWide) * N3DS_TILE_BYTES;

		N3DS_FlushDcache(flushStart, (u32)flushBytes);
	}
}

void N3DS_C3DUploadDecodedCell(int atlasIndex, int cellX, int cellY, const void *tiled256)
{
	if ((atlasIndex < 0) || (atlasIndex >= s_atlasCount))
	{
		return;
	}
	N3DS_C3DUploadTileBlock(&s_atlasTextures[atlasIndex], N3DS_ATLAS_DIM / 8, cellX * 32, cellY * 32, 32, 32, tiled256); /* unchanged behavior */
}

void N3DS_C3DUploadDecodedTiles(int atlasIndex, int cellX, int cellY, int tileCol, int tileRow, int tilesWide, int tilesHigh, const void *tiled)
{
	if ((atlasIndex < 0) || (atlasIndex >= s_atlasCount))
	{
		return;
	}
	N3DS_C3DUploadTileBlock(&s_atlasTextures[atlasIndex], N3DS_ATLAS_DIM / 8, (cellX * 32) + tileCol, (cellY * 32) + tileRow, tilesWide, tilesHigh, tiled);
}

void N3DS_C3DUploadDecodedSubCell(int atlasIndex, int physCellX, int physCellY, int subX, int subY, const void *tiled64)
{
	if ((atlasIndex < 0) || (atlasIndex >= s_atlasCount))
	{
		return;
	}
	N3DS_C3DUploadTileBlock(&s_atlasTextures[atlasIndex], N3DS_ATLAS_DIM / 8, (physCellX * 32) + (subX * 8), (physCellY * 32) + (subY * 8), 8, 8,
	                         tiled64);
}

#ifdef CTR_INTERNAL
/* Dumps every atlas texture's raw (8x8-Morton-tiled RGBA5551) linear storage to
 * sdmc:/atlas_<i>.bin for the texture-corruption investigation.
 * Un-swizzled + rendered on the host. Runs inside the dumpreq `capture` set
 * alongside the VRAM dump so both capture the same frame. s_atlasTextures[].data is CPU-written by
 * the decode (N3DS_C3DUploadTileBlock), so it is CPU-readable here. */
static void N3DS_DebugWriteAtlasDump(void)
{
	const size_t bytes = (size_t)N3DS_ATLAS_DIM * (size_t)N3DS_ATLAS_DIM * 2;
	char path[64];
	char msg[96];
	int i, written = 0;

	for (i = 0; i < s_atlasCount; i++)
	{
		FILE *f;

		if (s_atlasTextures[i].data == NULL)
		{
			continue;
		}

		snprintf(path, sizeof(path), "sdmc:/atlas_%u_%d.bin", N3DS_DebugCaptureFrame(), i);
		f = fopen(path, "wb");
		if (f == NULL)
		{
			continue;
		}

		fwrite(s_atlasTextures[i].data, 1, bytes, f);
		fclose(f);
		written++;
	}

	snprintf(msg, sizeof(msg), "[CTR-3DS] dumped %d/%d atlas textures (%u bytes each)", written, s_atlasCount, (unsigned)bytes);
	N3DS_DebugLog(msg);
}
#endif

void N3DS_C3DSetColorDoubling(int enable)
{
	/*
	 * PC's "bright" multiplier, done the way PC does it. Its vertex shader
	 * computes v_color.xyz = (color/255) * bright with NO clamp, and the
	 * fragment shader clamps only at the final write, AFTER multiplying by
	 * the texel (native_renderer.c: "v_color.xyz *= a_texcoord.z", then
	 * "fragColor = dither(color * v_color)").
	 *
	 * Baking bright into the vertex colour CPU-side cannot reproduce that:
	 * a vertex colour is clamped to 1.0 before it ever reaches the multiply,
	 * so all the headroom above 1.0 is lost and every lit textured surface
	 * comes out darker than on PC. The TEV output scale is applied AFTER the
	 * modulate, which restores PC's exact ordering.
	 *
	 * RGB only -- deliberately NOT C3D_Both. PC scales only .xyz; doubling
	 * alpha as well would push the punch-through-vs-opaque bit from 1 to 2,
	 * i.e. out of range for the 1-bit alpha channel (see N3DS_TILE_BYTES),
	 * corrupting the punch-through alpha test in n3ds_backend.c's C3D_AlphaTest.
	 */
	C3D_TexEnv *env = C3D_GetTexEnv(0);

	/* Under the depth tint the stage outputs the tint itself, not texel * vertex colour: doubling it
	 * would paint every textured face twice as near as an untextured one at the same depth. */
	if (N3DS_DepthTintOn())
	{
		enable = 0;
	}
	C3D_TexEnvScale(env, C3D_RGB, enable ? GPU_TEVSCALE_2 : GPU_TEVSCALE_1);
	/* Explicit, not redundant-by-inspection: C3D_TexEnvScale is a plain
	 * inline struct write, and citro3d exposes C3D_DirtyTexEnv precisely
	 * because a modified env is not always flagged for re-emission. Without
	 * a dirty flag the change never reaches the GPU and this whole function
	 * is a silent no-op. Cheap to state outright rather than depend on
	 * C3D_GetTexEnv's internals, which aren't visible from the headers. */
	C3D_DirtyTexEnv(env);
}

static C3D_Tex s_glyphTex;
static int s_glyphTexState = 0; /* 0 = not tried, 1 = live, -1 = allocation failed */

u16 *N3DS_GlyphTex_Storage(void)
{
	if (s_glyphTexState == 0)
	{
		char msg[96];

		if (C3D_TexInit(&s_glyphTex, N3DS_GLYPH_TEX_DIM, N3DS_GLYPH_TEX_DIM, GPU_RGBA4))
		{
			/* Sampled 1:1 by construction: nearest keeps every texel exact. */
			C3D_TexSetFilter(&s_glyphTex, GPU_NEAREST, GPU_NEAREST);
			C3D_TexSetWrap(&s_glyphTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
			memset(s_glyphTex.data, 0, s_glyphTex.size);
			s_glyphTexState = 1;
		}
		else
		{
			s_glyphTexState = -1;
		}
		snprintf(msg, sizeof(msg), "[GLYPH] texture %s (linear free %lu KiB)", (s_glyphTexState > 0) ? "allocated" : "FAILED",
		         (unsigned long)(linearSpaceFree() / 1024));
		N3DS_DebugLog(msg);
	}
	return (s_glyphTexState > 0) ? (u16 *)s_glyphTex.data : NULL;
}

void N3DS_GlyphTex_Flush(void)
{
	if (s_glyphTexState > 0)
	{
		N3DS_FlushDcache(s_glyphTex.data, s_glyphTex.size);
	}
}

float N3DS_UiPsxPerPx(void)
{
	return s_uiPsxPerPx;
}

float N3DS_UiWinLeft(void)
{
	return s_uiWinL;
}

void N3DS_C3DBindAtlas(int atlasIndex)
{
	if (atlasIndex == N3DS_GLYPH_ATLAS)
	{
		if (s_glyphTexState > 0)
		{
			C3D_TexBind(0, &s_glyphTex);
		}
		return;
	}
	if ((atlasIndex < 0) || (atlasIndex >= s_atlasCount))
	{
		return;
	}

	C3D_TexBind(0, &s_atlasTextures[atlasIndex]);
}

/* ------------------------------------------------ native track atlas --- */
/* See the header comment (n3ds_backend.h) for the pool's rationale. */

void N3DS_TrackAtlas_Free(void)
{
	int i;

	for (i = 0; i < s_trackAtlasUnitsAllocated; i++)
	{
		C3D_TexDelete(&s_trackAtlasTextures[i]);
	}
	s_trackAtlasUnitsAllocated = 0;
}

/* Track-atlas sampler A/B (SELECT+D-RIGHT / dumpreq `bilinear`). Default 0 =
 * GPU_NEAREST, the established point-sampled look. 1 = GPU_LINEAR (bilinear).
 * Applied at alloc and live-reapplied by N3DS_TrackAtlas_ApplyFilter -- the
 * filter lives in the C3D_Tex object and is read at bind, so the flip is a
 * field write with no re-upload, safe mid-race. */
int g_dbg_trackBilinear = 0;

int N3DS_TrackAtlas_Alloc(int unitCount)
{
	char msg[128];
	int i;

	if (unitCount > N3DS_TRACK_ATLAS_MAX_UNITS)
	{
		unitCount = N3DS_TRACK_ATLAS_MAX_UNITS;
	}
	if (unitCount < 0)
	{
		unitCount = 0;
	}

	/* Level reload: free any previous pool before allocating the new one --
	 * same idiom as NativeTrackMesh_Free on the game side. */
	N3DS_TrackAtlas_Free();

	snprintf(msg, sizeof(msg), "[CTR-3DS] linear free before track atlas: %lu KiB (want %d x %d KiB)",
	         (unsigned long)(linearSpaceFree() / 1024), unitCount, (N3DS_TRACK_ATLAS_DIM * N3DS_TRACK_ATLAS_DIM * 2) / 1024);
	N3DS_DebugLog(msg);

	for (i = 0; i < unitCount; i++)
	{
		if (!C3D_TexInit(&s_trackAtlasTextures[i], N3DS_TRACK_ATLAS_DIM, N3DS_TRACK_ATLAS_DIM, GPU_RGBA5551))
		{
			snprintf(msg, sizeof(msg), "[CTR-3DS] track atlas unit %d of %d FAILED to allocate; linear free %lu KiB", i, unitCount,
			         (unsigned long)(linearSpaceFree() / 1024));
			N3DS_DebugLog(msg);
			/* Units [0, i) allocated fine -- keep them live and usable rather
			 * than tearing the whole pool down over a partial failure. */
			s_trackAtlasUnitsAllocated = i;
			return i;
		}
		/* Filter per g_dbg_trackBilinear (above). Bilinear softens near-variant
		 * magnification up close; safe against hard seam bleed because every
		 * packed rect carries >=2 texels of right/bottom pad
		 * (NativeTrackAtlas_Pack), so a 1-texel kernel never reaches a
		 * neighbour's CONTENT; left/top edges fringe one texel toward neighbour
		 * pad, accepted. UVs already address texel centres. */
		{
			GPU_TEXTURE_FILTER_PARAM f = g_dbg_trackBilinear ? GPU_LINEAR : GPU_NEAREST;
			C3D_TexSetFilter(&s_trackAtlasTextures[i], f, f);
		}
		C3D_TexSetWrap(&s_trackAtlasTextures[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);

		/* Nearest VIEW of the same texels for the cutout split (see the array
		 * comment). Struct copy shares .data; force its filter to nearest. */
		s_trackAtlasTexturesNearest[i] = s_trackAtlasTextures[i];
		C3D_TexSetFilter(&s_trackAtlasTexturesNearest[i], GPU_NEAREST, GPU_NEAREST);
	}

	s_trackAtlasUnitsAllocated = unitCount;
	return unitCount;
}

/* Re-apply g_dbg_trackBilinear to every live unit. No re-upload -- just the
 * filter field on each C3D_Tex, read at bind -- so this is a valid mid-race
 * A/B flip. No-op when no pool is allocated. */
void N3DS_TrackAtlas_ApplyFilter(void)
{
	GPU_TEXTURE_FILTER_PARAM f = g_dbg_trackBilinear ? GPU_LINEAR : GPU_NEAREST;
	int i;

	for (i = 0; i < s_trackAtlasUnitsAllocated; i++)
	{
		C3D_TexSetFilter(&s_trackAtlasTextures[i], f, f);
	}
}

void N3DS_TrackAtlas_UploadRect(int unit, int dstX, int dstY, int wTexels, int hTexels, const void *tiledRGBA5551)
{
	if ((unit < 0) || (unit >= s_trackAtlasUnitsAllocated))
	{
		return;
	}

	/* Preconditions (see the header comment): dstX/dstY/wTexels/hTexels are
	 * all multiples of 8, and the rect must fit inside the unit's own
	 * N3DS_TRACK_ATLAS_DIM bounds. A violation here is a caller bug, not
	 * routine content variation (the packer's own invariants guarantee this
	 * in practice) -- reject and log it instead of silently writing into the
	 * wrong tile or past the texture's backing memory. */
	if (((dstX & 7) != 0) || ((dstY & 7) != 0) || ((wTexels & 7) != 0) || ((hTexels & 7) != 0) || ((dstX + wTexels) > N3DS_TRACK_ATLAS_DIM) ||
	    ((dstY + hTexels) > N3DS_TRACK_ATLAS_DIM))
	{
		char msg[128];

		snprintf(msg, sizeof(msg), "[CTR-3DS] track atlas upload REJECTED: unit=%d dst=(%d,%d) size=%dx%d (unaligned or out of bounds)", unit, dstX,
		         dstY, wTexels, hTexels);
		N3DS_DebugLog(msg);
		return;
	}

	/* Dividing by 8 here converts to the tile-space units
	 * N3DS_C3DUploadTileBlock actually addresses in. */
	N3DS_C3DUploadTileBlock(&s_trackAtlasTextures[unit], N3DS_TRACK_ATLAS_DIM / 8, dstX / 8, dstY / 8, wTexels / 8, hTexels / 8, tiledRGBA5551);
}

void N3DS_TrackAtlas_Bind(int unit)
{
	if ((unit < 0) || (unit >= s_trackAtlasUnitsAllocated))
	{
		return;
	}

	C3D_TexBind(0, &s_trackAtlasTextures[unit]);
}

/* Bind the same unit's NEAREST view to texture unit 1, for the cutout split.
 * Caller has already validated the unit via N3DS_TrackAtlas_Bind. */
static void N3DS_TrackAtlas_BindNearestView(int unit)
{
	if ((unit < 0) || (unit >= s_trackAtlasUnitsAllocated))
	{
		return;
	}

	C3D_TexBind(1, &s_trackAtlasTexturesNearest[unit]);
}

/* ------------------------------------------------ native track draw --- */
/* Rung 3a step 2. See the header comment (n3ds_backend.h) for the bracket
 * contract. #else below provides no-op/failing stubs so the unconditional
 * declarations in n3ds_backend.h always link, the same promise
 * native_track_mesh.h makes for ITS accessors -- these functions have a real
 * compile-time dependency the atlas pool above does not (the generated
 * ctr_track_shbin.h only exists when CTR_NATIVE_TRACK_RENDERER is on), so
 * unlike N3DS_TrackAtlas_*, the real bodies have to be gated. */
#ifdef CTR_NATIVE_TRACK_RENDERER

int N3DS_TrackGeom_Upload(const void *verts, int vertCount, int vertStride, const void *indices, int indexCount)
{
	size_t vertBytes;
	size_t indexOffset;
	size_t totalBytes;
	u8 *block;

	N3DS_TrackGeom_Free();

	if ((verts == NULL) || (vertCount <= 0) || (vertStride <= 0) || (indices == NULL) || (indexCount <= 0))
	{
		return 0;
	}

	vertBytes = (size_t)vertCount * (size_t)vertStride;
	indexOffset = (vertBytes + 7u) & ~(size_t)7u; /* 8-byte align, see the header comment */
	totalBytes = indexOffset + ((size_t)indexCount * sizeof(u16));

	block = (u8 *)linearAlloc(totalBytes);
	if (block == NULL)
	{
		char msg[128];

		snprintf(msg, sizeof(msg), "[CTR-3DS] track geom upload FAILED: %u bytes, linear free %lu KiB", (unsigned)totalBytes,
		         (unsigned long)(linearSpaceFree() / 1024));
		N3DS_DebugLog(msg);
		return 0;
	}

	memcpy(block, verts, vertBytes);
	memcpy(block + indexOffset, indices, (size_t)indexCount * sizeof(u16));
	/* Once per level load. Covered by C3D_FrameEnd(0)'s whole-heap flush
	 * anyway; required under `c3dflush 1`, which flushes only the frame's
	 * vertex range. */
	N3DS_FlushDcache(block, (u32)totalBytes);

	s_trackGeomMem = block;
	s_trackIndexPtr = block + indexOffset;
	s_trackGeomVertCount = vertCount;
	s_trackGeomVertStride = vertStride;

	/* Rebuilt every upload (not just once): base_paddr depends on THIS
	 * level's linearAlloc address, which N3DS_TrackAtlas_Alloc-style level
	 * reloads change every time. s_trackAttrInfo is NOT rebuilt here -- its
	 * layout is fixed and already built once in N3DS_C3DInit. */
	BufInfo_Init(&s_trackBufInfo);
	BufInfo_Add(&s_trackBufInfo, s_trackGeomMem, vertStride, 3, 0x210);

	s_trackGeomReady = 1;
	{
		char tag[48];

		snprintf(tag, sizeof(tag), "trackgeom +%uKiB", (unsigned)(totalBytes / 1024u));
		N3DS_MemLog(tag);
	}
	return 1;
}

void N3DS_TrackGeom_Free(void)
{
	if (s_trackGeomMem != NULL)
	{
		linearFree(s_trackGeomMem);
		s_trackGeomMem = NULL;
	}
	s_trackIndexPtr = NULL;
	s_trackGeomReady = 0;
	s_trackGeomVertCount = 0;
	s_trackGeomVertStride = 0;
}

/*
 * Rewrite the UV pair of `count` already-uploaded vertices in place.
 *
 * This is how animated track textures (turbo-pad arrows, waterfalls, lava)
 * move at all under the resident renderer -- everything else about a resident
 * vertex is fixed at load, but which frame of a texture chain it samples is
 * not, and the chain advances every vblank.
 *
 * Two things this must get right, both learned the hard way elsewhere in this
 * file:
 *   - The GPU reads PHYSICAL memory and the CPU wrote through the data cache,
 *     so the touched range has to be flushed before the next draw or the GPU
 *     samples the previous frame's UVs (or worse, a mix). Flushed as ONE range
 *     spanning min..max of the batch rather than per vertex: a cache-clean
 *     call has fixed overhead that swamps 4 bytes of payload.
 *   - Every index is bounds-checked against the block's OWN recorded vertex
 *     count. The staging buffer the upload copied from is freed, so this block
 *     is the only copy of the level's geometry that exists.
 *
 * THREAD: called on the walk thread at the head of a walk (see
 * NativeTrackAnim_PatchFrame's comment), never concurrently with a draw out of
 * this same block.
 */
void N3DS_TrackGeom_PatchUV(const unsigned short *vertIndices, const short *uvPairs, int count)
{
	u8 *base;
	int i;
	int lo = 0, hi = 0, touched = 0;

	if (!s_trackGeomReady || (s_trackGeomMem == NULL) || (vertIndices == NULL) || (uvPairs == NULL) || (count <= 0))
	{
		return;
	}

	base = (u8 *)s_trackGeomMem;

	for (i = 0; i < count; i++)
	{
		int vi = (int)vertIndices[i];
		s16 *uv;

		if ((vi < 0) || (vi >= s_trackGeomVertCount))
		{
			continue;
		}

		/* Offset 6 in N3DS_TrackVertex -- see the struct's field comments in
		 * n3ds_backend.h, which pin every s16 to an even offset for exactly
		 * this kind of direct write. */
		uv = (s16 *)(void *)(base + ((size_t)vi * (size_t)s_trackGeomVertStride) + 6);
		uv[0] = uvPairs[i * 2 + 0];
		uv[1] = uvPairs[i * 2 + 1];

		if (!touched)
		{
			lo = vi;
			hi = vi;
			touched = 1;
		}
		else
		{
			if (vi < lo)
			{
				lo = vi;
			}
			if (vi > hi)
			{
				hi = vi;
			}
		}
	}

	if (touched)
	{
		/* No flush here: widen the frame's patched range and let
		 * N3DS_TrackGeom_FlushPatched issue one flush over the union. */
		N3DS_TrackGeom_MarkPatched(lo, hi);
	}
}

/*
 * The same in-place batched rewrite, for POSITION and COLOR rather than
 * UV -- the animated-vertex case (water surfaces that physically rise and
 * fall, AnimateWater.c writing LevVertex.pos/.color_hi every frame).
 *
 * Separate from PatchUV rather than one call with optional arguments because
 * the two have completely different populations and cadences: UVs change only
 * when a texture chain steps to its next frame (often several vblanks apart,
 * a handful of vertices), positions change every single frame for every
 * animated vertex on the track. Fusing them would make the cheap case pay the
 * expensive case's flush range.
 *
 * xyz is three shorts per entry (offset 0), rgb three bytes (offset 10) -- see
 * N3DS_TrackVertex. Same bounds check and same single range flush as PatchUV,
 * same thread rule.
 */
void N3DS_TrackGeom_PatchPosColor(const unsigned short *vertIndices, const short *xyz, const unsigned char *rgb, int count)
{
	u8 *base;
	int i;
	int lo = 0, hi = 0, touched = 0;

	if (!s_trackGeomReady || (s_trackGeomMem == NULL) || (vertIndices == NULL) || (xyz == NULL) || (rgb == NULL) || (count <= 0))
	{
		return;
	}

	base = (u8 *)s_trackGeomMem;

	for (i = 0; i < count; i++)
	{
		int vi = (int)vertIndices[i];
		u8 *vert;
		s16 *pos;

		if ((vi < 0) || (vi >= s_trackGeomVertCount))
		{
			continue;
		}

		vert = base + ((size_t)vi * (size_t)s_trackGeomVertStride);
		pos = (s16 *)(void *)vert;
		pos[0] = xyz[i * 3 + 0];
		pos[1] = xyz[i * 3 + 1];
		pos[2] = xyz[i * 3 + 2];
		vert[10] = rgb[i * 3 + 0];
		vert[11] = rgb[i * 3 + 1];
		vert[12] = rgb[i * 3 + 2];

		if (!touched)
		{
			lo = vi;
			hi = vi;
			touched = 1;
		}
		else
		{
			if (vi < lo)
			{
				lo = vi;
			}
			if (vi > hi)
			{
				hi = vi;
			}
		}
	}

	if (touched)
	{
		/* No flush here: widen the frame's patched range and let
		 * N3DS_TrackGeom_FlushPatched issue one flush over the union. */
		N3DS_TrackGeom_MarkPatched(lo, hi);
	}
}

/* Backface culling for the track (dumpreq 'bfcull'): 0 = off
 * (draw every face), 1 = cull GPU back-faces, 2 = cull front-faces. Applied
 * per-frame in N3DS_TrackDraw_Begin, undone in _End. Default 1: culling
 * matches retail, is near-free, and removes erroneous back-facing geometry
 * (the Crash Cove second waterfall and the like). Safe because the bake gives
 * triangles and double-sided faces a reverse-wound copy (native_track_mesh.c)
 * so only single-sided quads are actually culled. */
int g_dbg_bfCull = 1;

void N3DS_TrackDraw_Begin(const float *qx, const float *qy, const float *qw, float h)
{
	C3D_TexEnv *env;

	s_stereoTrackSeen = 1; /* a world scene: next frame's 3D is a window (g_dbg_stereoWindow) */

	/* Stereo journal: recorded at the TOP, mirroring the call itself rather
	 * than its effect -- the replay re-invokes this function, whose own
	 * guards and global reads (geomReady, selTrueDepth, depthTest state)
	 * re-evaluate identically within the same frame. Same pattern for every
	 * recorded call below. */
	{
		N3DS_StereoOp *op = N3DS_StereoRecord(N3DS_STEREO_OP_TRACK_BEGIN);

		if (op != NULL)
		{
			memcpy(op->u.mtx.qx, qx, sizeof(op->u.mtx.qx));
			memcpy(op->u.mtx.qy, qy, sizeof(op->u.mtx.qy));
			memcpy(op->u.mtx.qw, qw, sizeof(op->u.mtx.qw));
			op->u.mtx.h = h;
		}
	}

	s_trackDrawActive = 0;

	if (!s_trackGeomReady)
	{
		return;
	}

	C3D_BindProgram(&s_trackShaderProgram);
	C3D_SetAttrInfo(&s_trackAttrInfo);
	C3D_SetBufInfo(&s_trackBufInfo);

	/*
	 * Backface-cull A/B (dumpreq 'bfcull'), scoped to the TRACK only.
	 *
	 * Retail rejects back-facing SINGLE-SIDED faces per-face (GTE NCLIP winding
	 * test gated by the DOUBLE_SIDED bit, game/226 DrawLevelOvr); our bake emits
	 * every face regardless of winding and the GPU runs GPU_CULL_NONE globally
	 * (:1128), so we draw backfaces retail drops -- e.g. Crash Cove's second
	 * waterfall. This tries PICA hardware culling as the stand-in, restored to
	 * NONE in N3DS_TrackDraw_End so the packet/UI/model draws after the track are
	 * never affected. 1 vs 2 exists because the bake's winding convention is
	 * unverified: if 1 (cull back) punches holes, the bake winds the other way
	 * and 2 (cull front) is the correct one; if BOTH hole, winding is mixed and
	 * culling is unsafe without a bake normalization pass. Judge on: holes in the
	 * track (unsafe) vs the second waterfall vanishing cleanly + fps rising.
	 */
	if (g_dbg_bfCull == 1)
	{
		C3D_CullFace(GPU_CULL_BACK_CCW);
	}
	else if (g_dbg_bfCull == 2)
	{
		C3D_CullFace(GPU_CULL_FRONT_CCW);
	}

	/* State 2 (TRACKRO, see g_dbg_depthTest): the track still TESTS against
	 * depth -- so it can still be hidden by nearer packet content, which is
	 * what makes this a fair test rather than a "draw the track first" hack --
	 * but stops WRITING depth, so nothing the track draws can outrank a kart.
	 * Restored in N3DS_TrackDraw_End rather than left set: the merge flush
	 * immediately after assumes the frame-wide pair from N3DS_C3DBeginFrame. */
	if (g_dbg_depthTest == 2)
	{
		C3D_DepthTest(true, GPU_LEQUAL, GPU_WRITE_COLOR);
	}

	/*
	 * Assert opaque blending explicitly rather than
	 * inheriting whatever the LAST packet draw left set. N3DS_C3DSetBlendMode
	 * memoizes through a static `lastMode` (below in this file) and this
	 * function never called it before, so track draws silently picked up
	 * additive/subtractive blend state on any frame containing sparks,
	 * shadows, or transparency, and plain opaque on frames without -- an
	 * intermittent, content-dependent bug that is exactly the worst kind for
	 * an A/B fps measurement (same toggle setting, different blend state,
	 * different-looking or differently-costed frame depending on what else
	 * was on screen a moment ago). Mode 0 is BM_NONE/opaque, matching this
	 * pass's actual content (untextured vertex-lit track geometry, rung 3a --
	 * see N3DS_TrackDraw_Begin's own header comment; rung 3b's textured
	 * draws stay opaque too, design 4.4's exclusions keep semi-trans faces on
	 * the packet path). No restore in N3DS_TrackDraw_End is needed for this:
	 * every packet emit re-asserts its OWN mode through this same memoized
	 * setter before it draws anything, so whatever N3DS_TrackDraw_Begin set
	 * here is always overwritten before it could affect packet content --
	 * don't "fix" this by adding a redundant restore.
	 */
	N3DS_C3DSetBlendMode(0);

	/* Depth writes are ON entering the bracket (N3DS_C3DBeginFrame's frame-wide
	 * pair, or state 2's read-only variant just above). The blend pass turns
	 * them off for its own draws and this memo tracks that; -1 rather than 1 so
	 * the first draw of the frame asserts explicitly instead of trusting an
	 * inherited state that a future change to BeginFrame could alter. */
	s_trackDepthWriteState = -1;

	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_trackULocQx, qx[0], qx[1], qx[2], qx[3]);
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_trackULocQy, qy[0], qy[1], qy[2], qy[3]);
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_trackULocQw, qw[0], qw[1], qw[2], qw[3]);
	{
		/* hParam.y/z select the track's depth axis, and they are driven by the
		 * SAME toggle that makes packets stamp sz3 (g_dbg_packetDepth,
		 * native_gpu.c). One switch on purpose: with only one side flipped the
		 * two geometry sources sit on different axes and the result is worse
		 * than either alone, which is exactly the sort of half-state that
		 * costs an owner hardware sitting to diagnose.
		 *
		 * z is supplied as 1-y so the shader needs no subtraction (PICA200 has
		 * no SUB opcode). Capture-off builds pin this to the ordinal path, so
		 * they behave exactly as they do today. */
		float selTrueDepth = 0.0f;

#if defined(CTR_NATIVE_GTE_CAPTURE) && CTR_NATIVE_GTE_CAPTURE
		{
			extern int g_dbg_packetDepth;

			selTrueDepth = (g_dbg_packetDepth != 0) ? 1.0f : 0.0f;
		}
#endif

		/* hParam.w: drawOrder tie-break weight, in view.z units per drawOrder
		 * step. Was the
		 * `bucketToDepth` shader constant at 1.0; moved onto the uniform so
		 * the sweep is dumpreq `dorder N` instead of a rebuild per leg, for
		 * the same reason the depth-axis selector above is a uniform: this
		 * has to be judged by eye on the content that shows it, and a rebuild
		 * between legs is how a confounded comparison happens.
		 *
		 * 1.0 restores the shipped behaviour exactly. 0.0 removes the term,
		 * which is the phase-0 measurement: the weight is added to TRACK
		 * faces only, so ground faces (negative drawOrder) are pulled toward
		 * the camera while packet decals riding that same surface -- kart
		 * shadows, skid marks, tires -- carry no drawOrder and no equivalent
		 * term, and sit that far behind the road. If they reappear at 0, that
		 * mechanism is confirmed and the fix is a decal-side offset, NOT
		 * shipping 0 here (baked road markings may shimmer without it).
		 *
		 * That ablation RAN and came back negative: the
		 * decals stayed buried at 0, so this term is not the cause and the
		 * default is back at the shipped 1.0. See GROUND_DECAL_PASS_DESIGN.md
		 * 3 for what replaced it (the unbracketed ×4 regime axis). */
		C3D_FVUnifSet(GPU_VERTEX_SHADER, s_trackULocH, h, selTrueDepth, 1.0f - selTrueDepth, s_trackDrawOrderWeight);

		/* Prove the selector actually REACHES the shader. Every depth number
		 * logged so far is CPU-side arithmetic showing what the value would be,
		 * which is not evidence the GPU used it -- and "the fix changed almost
		 * nothing visible" is exactly what an unbound uniform looks like. uLoc
		 * is included because -1 means shaderInstanceGetUniformLocation never
		 * found it, in which case every C3D_FVUnifSet above has been writing
		 * into nowhere. */
		{
			static float s_lastSel = -1.0f;

			if (s_lastSel != selTrueDepth)
			{
				char msg[96];

				snprintf(msg, sizeof(msg), "[CTR-3DS] track depth sel=%d uLocH=%d uLocDepth=%d", (int)selTrueDepth, s_trackULocH, s_trackULocDepthRange);
				N3DS_DebugLog(msg);
				s_lastSel = selTrueDepth;
			}
		}
	}
	/* SAME ortho matrix the packet path uses (n3ds_backend.c's s_projection,
	 * computed by N3DS_C3DSetProjection) -- this is what puts track content
	 * and packet content on one shared depth axis (see the shader's own
	 * header comment for the row3/outpos.w reasoning this depends on). */
	C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_trackULocProjection, &s_projection);

	/* Current eye's parallax (zero in mono). Per bracket, not per frame:
	 * the right-eye replay re-enters this function with s_stereoEye = 1. */
	N3DS_StereoUploadUniform(s_trackULocStereo, (const float(*)[4])s_stereoVecWorld);
	N3DS_TintUploadUniform(s_trackULocTint, (const float(*)[4])s_tintVecWorld);

	/*
	 * Vertex-color-only output: 3a is untextured (color_hi is already baked
	 * per vertex -- the familiar "textureless mode" look). Deliberately NOT
	 * a rebind of the packet path's own reserved white decode-cache cell
	 * (N3DS_MERGE_UNTEX_BIN/N3DS_WHITE_ATLAS, native_renderer_3ds.c) even
	 * though that is this renderer's existing precedent for "untextured":
	 * that cell is addressed by a plain atlas-index constant defined in a
	 * DIFFERENT translation unit (the unity build), and hardcoding the same
	 * index here would be an unenforced cross-TU coupling this project's own
	 * TU/ABI boundary rule argues against -- if that index ever changed on
	 * the unity side, this file would silently sample the wrong atlas with
	 * no compile-time signal. GPU_REPLACE from GPU_PRIMARY_COLOR reaches the
	 * identical pixel result (texture0 is never sampled at all) without that
	 * coupling. N3DS_TrackDraw_End restores GPU_MODULATE.
	 */
	env = C3D_GetTexEnv(0);
	C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, 0);
	C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
	C3D_DirtyTexEnv(env);

	/* No PS1 2x "bright" modulate for untextured Gouraud content -- matches
	 * N3DS_MERGE_UNTEX_BIN's own choice of doubling=0 for the packet path's
	 * untextured bin. Rung 3b's textured draws are where the PS1 2x texel*
	 * color modulate belongs (design 12b), not here. */
	N3DS_C3DSetColorDoubling(0);

	/* The packet path owns texenv 0 between track frames, so whatever
	 * N3DS_TrackDraw_SetTextured last recorded is stale by now. */
	s_trackTexturedState = 0;
	s_trackBoundUnit0 = -1;
	s_trackRawReady = 0;
	s_trackBoundUnit1 = -1;

	s_trackDrawActive = 1;
}

/*
 * Rung 3b: flip the track program's combiner between textured and untextured.
 * Memoized -- a track frame issues one draw per (leaf x atlas unit) and most
 * consecutive draws share a state, so re-emitting the env every draw would be
 * pure command-buffer traffic on the platform this campaign exists to speed up.
 * The memo is reset by N3DS_TrackDraw_Begin, since the packet path owns texenv
 * 0 between frames and will have changed it.
 *
 * Colour doubling is part of the state, not incidental: PS1 texel*colour
 * modulate is 2x (design 12b), which is exactly why rung 3a deliberately left
 * doubling off for its untextured draws. Textured track content needs it back
 * or every texture reads half-brightness against retail.
 */
/*
 * mode: 0 = untextured (flat Gouraud), 1 = textured single-sample (one unit
 * feeds both channels), 2 = textured CUTOUT SPLIT (colour from the smooth
 * bilinear unit 0, alpha from the sharp nearest unit 1 -- crisp cutout, no
 * bilinear rim, smooth texels; docs approach #2). Mode 2 is used only for
 * opaque draws while bilinear is on; the blend pass stays mode 1 so its soft
 * alpha edges (the Labs glow, waterfalls) are untouched.
 */
static void N3DS_TrackDraw_SetTextured(int mode)
{
	C3D_TexEnv *env;

	if (s_trackTexturedState == mode)
	{
		return;
	}

	env = C3D_GetTexEnv(0);
	if (mode == 0)
	{
		C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, 0);
		C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
	}
	else if (mode == 2)
	{
		/* RGB keeps the PS1 2x texel*colour modulate (unit 0, bilinear). Alpha
		 * takes the crisp mask from unit 1 (nearest), still modulated by the
		 * vertex alpha exactly as the single path did. C3D_RGB and C3D_Alpha are
		 * independent env slots, so these four calls fully define the stage. */
		N3DS_TexEnvTexturedRGB(env);
		C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE1, GPU_PRIMARY_COLOR, 0);
		C3D_TexEnvFunc(env, C3D_Alpha, GPU_MODULATE);
	}
	else
	{
		C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
		C3D_TexEnvFunc(env, C3D_Alpha, GPU_MODULATE);
		N3DS_TexEnvTexturedRGB(env);
	}
	C3D_DirtyTexEnv(env);
	N3DS_C3DSetColorDoubling((mode != 0) ? 1 : 0);
	s_trackTexturedState = mode;
}

/*
 * Direct leaf draws (dumpreq `trkraw`, default on). A track pass is ~100 leaf
 * draws whose GPU state is identical from one to the next except the
 * depth-range uniform; C3D_DrawElements still runs C3Di_UpdateContext (every
 * dirty flag, a scan of all 96 float uniforms per shader stage) for each, ~16
 * us a draw on an Old 3DS ([SAMPLE] trk.leafc3d). After one draw through
 * citro3d has flushed the state, a leaf with the same state key and UV offset
 * uploads its one uniform and issues the draw with C3D_DrawElements' own
 * command sequence (libcitro3d drawElements.o: PRIMITIVE_CONFIG,
 * RESTART_PRIMITIVE, INDEXBUFFER_CONFIG, NUMVERTICES, VERTEX_OFFSET, the
 * GEOSTAGE / START_DRAW_FUNC0 / DRAWELEMENTS bracket, VTX_FUNC). citro3d's
 * uniform mirror gets the same value, not dirty, so it still matches the GPU.
 * Reset at every pass boundary (Begin/End) and by any state change.
 */

static void N3DS_TrackDraw_RawElements(const u16 *indexBase, int indexCount, float otIndexLo, float ordinalLo, float ordinalSpan, float invIndexSpan)
{
	C3D_FVec *mirror = &C3D_FVUnif[GPU_VERTEX_SHADER][s_trackULocDepthRange];
	const u32 pa = osConvertVirtToPhys(indexBase);
	const u32 base = C3D_GetBufInfo()->base_paddr;

	if (pa < base)
	{
		return; /* C3D_DrawElements' own guard */
	}
	mirror->x = -otIndexLo;
	mirror->y = ordinalLo;
	mirror->z = ordinalSpan;
	mirror->w = invIndexSpan;

	/* Straight into the command buffer, in GPUCMD_Add's own layout (param,
	 * header, extra params, a pad word after an odd extra count): 38 words,
	 * one bounds check instead of 17 calls. */
	if ((gpuCmdBuf == NULL) || (gpuCmdBufOffset + 38u > gpuCmdBufSize))
	{
		return;
	}
	{
		u32 *b = gpuCmdBuf + gpuCmdBufOffset;
		const u32 *m = (const u32 *)mirror;
#define N3DS_CMD1(mask, reg, val) do { *b++ = (u32)(val); *b++ = GPUCMD_HEADER(0, (mask), (reg)); } while (0)

		N3DS_CMD1(0xF, GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | (u32)s_trackULocDepthRange);
		*b++ = m[0];
		*b++ = GPUCMD_HEADER(0, 0xF, GPUREG_VSH_FLOATUNIFORM_DATA) | (3u << 20);
		*b++ = m[1];
		*b++ = m[2];
		*b++ = m[3];
		*b++ = 0; /* alignment */
		N3DS_CMD1(0x2, GPUREG_PRIMITIVE_CONFIG, GPU_GEOMETRY_PRIM);
		N3DS_CMD1(0xF, GPUREG_RESTART_PRIMITIVE, 1);
		N3DS_CMD1(0xF, GPUREG_INDEXBUFFER_CONFIG, (pa - base) | ((u32)C3D_UNSIGNED_SHORT << 31));
		N3DS_CMD1(0xF, GPUREG_NUMVERTICES, (u32)indexCount);
		N3DS_CMD1(0xF, GPUREG_VERTEX_OFFSET, 0);
		N3DS_CMD1(0x2, GPUREG_GEOSTAGE_CONFIG, 0x100);
		N3DS_CMD1(0x2, GPUREG_GEOSTAGE_CONFIG2, 0x100);
		N3DS_CMD1(0x1, GPUREG_START_DRAW_FUNC0, 0);
		N3DS_CMD1(0xF, GPUREG_DRAWELEMENTS, 1);
		N3DS_CMD1(0x1, GPUREG_START_DRAW_FUNC0, 1);
		N3DS_CMD1(0x2, GPUREG_GEOSTAGE_CONFIG, 0);
		N3DS_CMD1(0x2, GPUREG_GEOSTAGE_CONFIG2, 0);
		N3DS_CMD1(0xF, GPUREG_VTX_FUNC, 1);
		N3DS_CMD1(0x8, GPUREG_PRIMITIVE_CONFIG, 0);
		N3DS_CMD1(0x8, GPUREG_PRIMITIVE_CONFIG, 0);
#undef N3DS_CMD1
		gpuCmdBufOffset = (u32)(b - gpuCmdBuf);
	}
}

void N3DS_TrackDraw_Leaf(int firstIndex, int indexCount, float otIndexLo, float ordinalLo, float ordinalSpan, float invIndexSpan, int atlasBin, int blend, int uvDx, int uvDy)
{
	const u16 *indexBase;
	/* Everything the state block below can change, in one word. */
	const int rawKey = (((atlasBin >= 0) && (atlasBin < s_trackAtlasUnitsAllocated)) ? (atlasBin & 0xfff) : 0xfff) | ((blend & 0xf) << 12) |
	                   ((g_dbg_trackBilinear ? 1 : 0) << 16) | ((N3DS_DepthTintOn() ? 1 : 0) << 17);

	{
		N3DS_StereoOp *op = N3DS_StereoRecord(N3DS_STEREO_OP_TRACK_LEAF);

		if (op != NULL)
		{
			op->u.leaf.firstIndex = firstIndex;
			op->u.leaf.indexCount = indexCount;
			op->u.leaf.otIndexLo = otIndexLo;
			op->u.leaf.ordinalLo = ordinalLo;
			op->u.leaf.ordinalSpan = ordinalSpan;
			op->u.leaf.invIndexSpan = invIndexSpan;
			op->u.leaf.atlasBin = atlasBin;
			op->u.leaf.blend = blend;
			op->u.leaf.uvDx = uvDx;
			op->u.leaf.uvDy = uvDy;
		}
	}

	if (!s_trackDrawActive || (indexCount <= 0) || (firstIndex < 0))
	{
		return;
	}

	/*
	 * Rung 3b: one draw binds one texture, which is the entire reason the mesh
	 * builder splits a leaf's indices per atlas unit. A bin at or past the
	 * allocated unit count means "no placed texture for these faces" -- draw
	 * them untextured rather than binding a stale unit and sampling another
	 * rect's texels, which would look like garbage welded onto the track.
	 *
	 * Texture enable is a TEXTURE-COMBINER decision, not a vertex-shader one:
	 * the vertex program cannot branch cheaply, so it always computes the atlas
	 * UV and N3DS_TrackDraw_SetTextured picks the combiner setup that either
	 * samples it or ignores it.
	 *
	 * This used to say the selector "rides hParam.w". It does not: hParam.w is
	 * now the drawOrder tie-break weight (dumpreq `dorder` -- it named the
	 * long-removed `trkbias` lever until then, the same stale-comment failure
	 * twice over). Anyone trusting the old wording would have gone looking for
	 * a texture flag in a depth uniform -- and on a part whose uniform names
	 * are offsets into ONE shared physical register file, a wrong belief about
	 * who owns a component is exactly how a past projection collision
	 * happened. Caught by the parallel transparency work, whose own uvOffset
	 * was added as a NEW uniform rather than parked on a spare component for
	 * the same reason.
	 */
	if ((atlasBin >= 0) && (atlasBin < s_trackAtlasUnitsAllocated))
	{
		/* Cutout split (smooth colour, crisp alpha) only for OPAQUE draws while
		 * bilinear is on. blend != 3 is the blend pass -- its soft alpha edges
		 * are the look we want to keep, so it stays single-sample (mode 1). With
		 * bilinear off, mode 1 is the nearest single-sample path unchanged. */
		int split = g_dbg_trackBilinear && (blend == 3);

		if (s_trackBoundUnit0 != atlasBin)
		{
			N3DS_TrackAtlas_Bind(atlasBin);
			s_trackBoundUnit0 = atlasBin;
		}
		if (split && (s_trackBoundUnit1 != atlasBin))
		{
			N3DS_TrackAtlas_BindNearestView(atlasBin);
			s_trackBoundUnit1 = atlasBin;
		}
		N3DS_TrackDraw_SetTextured(split ? 2 : 1);
	}
	else
	{
		N3DS_TrackDraw_SetTextured(0);
	}

	/*
	 * Negate otIndexLo here, not on the caller's side: PICA200 has no SUB
	 * opcode (verified against picasso's own mnemonic list -- see the
	 * shader's header comment), so the shader computes "otIndex_v -
	 * otIndexLo" as an ADD against a pre-negated constant. Keeping that
	 * encoding choice inside this GPU-facing function, rather than pushing a
	 * pre-negated otIndexLo out through the plain-scalar API, is what keeps
	 * platform/native_track_frame.c's math a direct, literal reading of the
	 * design doc's formulas.
	 */
	if (g_dbg_trackRawDraw && s_trackRawReady && (rawKey == s_trackRawKey) && (uvDx == s_trackRawUvDx) && (uvDy == s_trackRawUvDy) && s_frameOpen &&
	    (g_dbg_depthTest != 2))
	{
		N3DS_TrackDraw_RawElements((const u16 *)s_trackIndexPtr + firstIndex, indexCount, otIndexLo, ordinalLo, ordinalSpan, invIndexSpan);
		return;
	}

	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_trackULocDepthRange, -otIndexLo, ordinalLo, ordinalSpan, invIndexSpan);

	/*
	 * SEMI-TRANSPARENCY.
	 *
	 * blend is the rect's PSX ABR mode for a range the blend pass owns, or 3
	 * (TRACK_ABR_OPAQUE) for ordinary content. uvDx/uvDy are the TEXEL delta to
	 * the rect's PASS2 placement; the shader wants them in its own encoded units,
	 * which are 2x fixed point, so the doubling happens here -- next to the
	 * comment that says why -- rather than in the mesh builder, which thinks in
	 * texels throughout. V is negated because the baked UV encodes V flipped for
	 * PICA's bottom-up T axis (NativeTrackAtlas_EncodeUV: outV = (2*DIM-1) -
	 * (atlasV<<1)), so a downward atlas shift must SUBTRACT in encoded space --
	 * the shader adds uvOffset to the flipped UV, so the sign has to invert here.
	 * Silent whenever PASS2 packs on the primary's shelf row (uvDy == 0).
	 *
	 * Written on EVERY draw including opaque ones. An unset uniform component
	 * holds whatever the last program to use that physical register left there,
	 * and PICA uniforms are shared physical registers across programs, not
	 * per-program handles -- a past projection collision was exactly that
	 * mistake and it destroyed every packet drawn after a track draw.
	 */
	/* .z/.w unused (was the behind-eye depth-kick lever, removed); written
	 * every draw to avoid the stale-register issue the paragraph above
	 * describes. */
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_trackULocUvOffset, (float)(uvDx * 2), (float)(-uvDy * 2), 0.0f, 0.0f);

	/*
	 * Blended ranges draw with their own PS1 blend mode and, critically, with
	 * depth WRITES OFF. Test stays on, so blended geometry is still correctly
	 * hidden by opaque things in front of it; but it must not write, or two
	 * blended surfaces would occlude each other by depth instead of compositing,
	 * and a waterfall would punch a hole in whatever is behind it.
	 *
	 * The caller guarantees every opaque range is issued before any blended one
	 * (platform/native_track_frame.c runs two passes), so this pair of state
	 * changes happens at most twice per frame, not per draw. Memoized anyway
	 * because "at most twice" is a property of the caller, and a future caller
	 * that interleaved would otherwise pay a GPU state change per draw silently.
	 */
	{
		const int wantDepthWrite = (blend == 3) ? 1 : 0;

		if (s_trackDepthWriteState != wantDepthWrite)
		{
			s_trackDepthWriteState = wantDepthWrite;
			/* Leave state 2 (TRACKRO) alone -- it already means "test but never
			 * write" for the whole track, which is a superset of what the blend
			 * pass needs, and stomping it here would silently disable the
			 * isolation diagnostic. */
			if (g_dbg_depthTest != 2)
			{
				C3D_DepthTest(true, GPU_LEQUAL, wantDepthWrite ? GPU_WRITE_ALL : GPU_WRITE_COLOR);
			}
		}

		/* ABR -> BlendMode is +1, and that is not a guess: native_gpu.c:49 spells
		 * the packet path's own conversion as
		 *   #define GET_TPAGE_BLEND(tpage) ((BlendMode)(((tpage >> 5) & 3) + 1))
		 * -- the same field, the same arithmetic. The enum
		 * (include/platform/native_renderer_types.h) lines up term for term:
		 * BM_NONE=0, BM_AVERAGE=1 (ABR0, B/2+F/2), BM_ADD=2 (ABR1, B+F),
		 * BM_SUBTRACT=3 (ABR2, B-F), BM_ADD_QUATER_SOURCE=4 (ABR3). Track
		 * content and packet content therefore reach identical GPU blend state
		 * from identical source data, which is the only way the two can agree on
		 * a waterfall drawn half by each. */
		N3DS_C3DSetBlendMode((blend == 3) ? 0 : (blend + 1));
	}

	indexBase = (const u16 *)s_trackIndexPtr + firstIndex;
	if (!s_frameOpen)
	{
		return;
	}
	C3D_DrawElements(GPU_TRIANGLES, indexCount, C3D_UNSIGNED_SHORT, indexBase);
	s_trackRawReady = 1;
	s_trackRawKey = rawKey;
	s_trackRawUvDx = uvDx;
	s_trackRawUvDy = uvDy;
}

void N3DS_TrackDraw_End(void)
{
	s_trackRawReady = 0;
	N3DS_StereoRecord(N3DS_STEREO_OP_TRACK_END);

	/* Program + attribute layout + vertex buffer + texture-modulate combiner
	 * -- N3DS_BindPacketDrawState's own body covers all four (it is the same
	 * function N3DS_C3DInit uses to build this state the first time), which
	 * is the full list of GPU state N3DS_TrackDraw_Begin changed away from
	 * the packet path's own shape. Unconditional: even if Begin no-op'd
	 * (geometry not ready, s_trackDrawActive never went true), restoring
	 * packet state here is always safe and cheap, and guarantees the packet
	 * path's merge-bin flush right after this call is never left pointed at
	 * track state by a call-order mistake upstream. */
	N3DS_BindPacketDrawState();

	/* Undo any track-scoped backface cull so the packet/UI/model/sky draws
	 * after the track are never culled (their winding is not guaranteed). Only
	 * when the toggle is live, so the default leg issues no redundant state
	 * change. Matches the global GPU_CULL_NONE set once in N3DS_C3DInit. */
	if (g_dbg_bfCull != 0)
	{
		C3D_CullFace(GPU_CULL_NONE);
	}

	/* Undo state 2's read-only depth mask. Unconditional on the state rather
	 * than mirrored off a flag set in Begin: Begin can return early (geometry
	 * not ready) having changed nothing, and re-asserting the frame-wide pair
	 * is idempotent, so this cannot desync the way a paired flag could. */
	if (g_dbg_depthTest == 2)
	{
		C3D_DepthTest(true, GPU_LEQUAL, GPU_WRITE_ALL);
	}
	else if (s_trackDepthWriteState == 0)
	{
		/* The blend pass turned depth writes off for its own draws. Restore the
		 * frame-wide pair before the packet path's merge flush runs, or every
		 * packet drawn after the track this frame would silently stop writing
		 * depth -- karts would then fail to occlude each other, on exactly the
		 * frames that happened to contain a waterfall. Conditioned on the memo
		 * rather than run unconditionally so a frame with no blended content
		 * issues no redundant state change at all. */
		C3D_DepthTest(true, GPU_LEQUAL, GPU_WRITE_ALL);
	}

	s_trackDepthWriteState = -1;
	s_trackDrawActive = 0;
}

#else /* !CTR_NATIVE_TRACK_RENDERER */

int N3DS_TrackGeom_Upload(const void *verts, int vertCount, int vertStride, const void *indices, int indexCount)
{
	(void)verts;
	(void)vertCount;
	(void)vertStride;
	(void)indices;
	(void)indexCount;
	return 0;
}

void N3DS_TrackGeom_Free(void)
{
}

void N3DS_TrackGeom_PatchUV(const unsigned short *vertIndices, const short *uvPairs, int count)
{
	(void)vertIndices;
	(void)uvPairs;
	(void)count;
}

void N3DS_TrackGeom_PatchPosColor(const unsigned short *vertIndices, const short *xyz, const unsigned char *rgb, int count)
{
	(void)vertIndices;
	(void)xyz;
	(void)rgb;
	(void)count;
}

void N3DS_TrackDraw_Begin(const float *qx, const float *qy, const float *qw, float h)
{
	(void)qx;
	(void)qy;
	(void)qw;
	(void)h;
}

void N3DS_TrackDraw_Leaf(int firstIndex, int indexCount, float otIndexLo, float ordinalLo, float ordinalSpan, float invIndexSpan, int atlasBin, int blend, int uvDx, int uvDy)
{
	(void)firstIndex;
	(void)indexCount;
	(void)otIndexLo;
	(void)ordinalLo;
	(void)ordinalSpan;
	(void)invIndexSpan;
	(void)atlasBin;
	(void)blend;
	(void)uvDx;
	(void)uvDy;
}

void N3DS_TrackDraw_End(void)
{
}

#endif /* CTR_NATIVE_TRACK_RENDERER */

#ifdef CTR_NATIVE_MODEL_RENDERER
/*
 * Rung 2 model draw bracket. Mirrors N3DS_TrackDraw_* in shape; the differences
 * are all consequences of models being per-frame dynamic rather than resident.
 */
void N3DS_ModelDraw_Begin(void)
{
	/*
	 * Start from the packet path's own state, then swap only the program.
	 * BindPacketDrawState installs the attribute layout AND the buffer binding
	 * model vertices were appended into (N3DS_C3DAppendVertices writes the
	 * shared per-frame buffer), so this is not a lazy shortcut -- it is the
	 * only way to be sure the layout matches what wrote the data.
	 */
	N3DS_StereoRecord(N3DS_STEREO_OP_MODEL_BEGIN);

	N3DS_BindPacketDrawState();
	C3D_BindProgram(&s_modelShaderProgram);

	/*
	 * The SAME ortho matrix the packet path uses. The model shader declares
	 * projection[4] first precisely so it occupies the registers ctr.v.pica
	 * expects, but "the registers hold the right value" is a separate claim
	 * from "the registers are where we think" -- upload it explicitly rather
	 * than inheriting whatever the last bound program left, which is the class
	 * of assumption that produced a past uniform-collision bug.
	 */
	C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_modelULocProjection, &s_projection);

	/* Current eye's parallax (zero in mono). The model program's `stereo`
	 * register (f8) is ctr_track's depthRange, clobbered every track leaf --
	 * this bracket always opens after the track bracket closed, so this
	 * per-bracket upload is exactly what makes that safe. */
	N3DS_StereoUploadUniform(s_modelULocStereo, (const float(*)[4])s_stereoVecWorld);
	N3DS_TintUploadUniform(s_modelULocTint, (const float(*)[4])s_tintVecWorld);

	/*
	 * Assert opaque blending, for the reason spelled out at length in
	 * N3DS_TrackDraw_Begin: N3DS_C3DSetBlendMode memoizes, so without this the
	 * model pass silently inherits additive or subtractive state from whatever
	 * packet content happened to draw last -- an intermittent, content-
	 * dependent difference, which is the worst kind to meet during an fps A/B.
	 */
	N3DS_C3DSetBlendMode(0);

	/* The packet path owns texenv 0 and the atlas binding between model
	 * frames, so both memos are stale by now. */
	s_modelTexturedState = -1;
	s_modelBoundAtlas = -1;
	s_modelDepthWriteState = -1;
	s_modelResLayout = 0;
	s_modelResSide = 0;
	s_modelDrawActive = 1;
}

static void N3DS_ModelDraw_Unclip(void)
{
	if (s_modelClipOn)
	{
		GPUCMD_AddWrite(GPUREG_FRAGOP_CLIP, 0);
		s_modelClipOn = 0;
	}
}

void N3DS_ModelDraw_Instance(const float *qx, const float *qy, const float *qw, float h, const float *fade)
{
	{
		N3DS_StereoOp *op = N3DS_StereoRecord(N3DS_STEREO_OP_MODEL_INSTANCE);

		if (op != NULL)
		{
			memcpy(op->u.mtx.qx, qx, sizeof(op->u.mtx.qx));
			memcpy(op->u.mtx.qy, qy, sizeof(op->u.mtx.qy));
			memcpy(op->u.mtx.qw, qw, sizeof(op->u.mtx.qw));
			op->u.mtx.h = h;
			memcpy(op->u.mtx.fade, fade, sizeof(op->u.mtx.fade));
		}
	}

	if (!s_modelDrawActive)
	{
		return;
	}

	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_modelULocQx, qx[0], qx[1], qx[2], qx[3]);
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_modelULocQy, qy[0], qy[1], qy[2], qy[3]);
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_modelULocQw, qw[0], qw[1], qw[2], qw[3]);

	/* Only .x is read by the shader; the other three are written because
	 * leaving uniform components unset means "whatever the last program that
	 * used this register put there". */
	/* .y/.z/.w unused (was the instance depth-bias lever, removed); written
	 * every draw to avoid the stale-register issue noted above. */
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_modelULocH, h, 0.0f, 0.0f, 0.0f);
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_modelULocFade, fade[0], fade[1], fade[2], fade[3]);
	N3DS_ModelDraw_Unclip();
}

/*
 * The PICA's user clip plane: it keeps what has dot(plane, outpos) >= 0, and cuts
 * the triangles that cross it exactly, UVs and colours included. The plane arrives
 * over (a, b, w, 1), a = w * screenX; the 1 comes back out of the shader's own
 * S.z = B / h + w * pdFar, and its parallax a += w * k - kC / h is undone here. Both
 * hold while the depth is not clamped (nearer than 64 units).
 */
void N3DS_ModelDraw_Clip(const float plane[4], float h)
{
	const float *stereo = s_stereoVecWorld[s_stereoEye];
	const float invScale = 1.0f / 2095040.0f; /* ctr_model.v.pica: pdScale, pdFar */
	const float pdFar = -31.968f;
	float s[4], out[4], one, scale = 0.0f;
	u32 words[5];
	int i;

	{
		N3DS_StereoOp *op = N3DS_StereoRecord(N3DS_STEREO_OP_MODEL_CLIP);

		if (op != NULL)
		{
			memcpy(op->u.mclip.plane, plane, sizeof(op->u.mclip.plane));
			op->u.mclip.h = h;
		}
	}
	if (!s_modelDrawActive)
	{
		return;
	}
	if (h < 1.0f)
	{
		h = 1.0f; /* as the shader */
	}

	one = plane[3] + (plane[0] * stereo[1] / h);
	s[0] = plane[0];
	s[1] = plane[1];
	s[2] = one * h * invScale;
	s[3] = plane[2] - (plane[0] * stereo[0]) - (s[2] * pdFar);

	/* outpos = projection * S: solve out * projection = s. By hand, because the
	 * determinant is too small for Mtx_Inverse. Mtx_OrthoTilt only mixes x and y,
	 * scales z and translates. */
	{
		const C3D_FVec *p = s_projection.r;
		const float det = (p[0].x * p[1].y) - (p[0].y * p[1].x);

		out[0] = ((s[0] * p[1].y) - (s[1] * p[1].x)) / det;
		out[1] = ((s[1] * p[0].x) - (s[0] * p[0].y)) / det;
		out[2] = s[2] / p[2].z;
		out[3] = s[3] - (out[0] * p[0].w) - (out[1] * p[1].w) - (out[2] * p[2].w);
	}
	for (i = 0; i < 4; i++)
	{
		scale = fmaxf(scale, fabsf(out[i]));
	}
	scale = (scale > 0.0f) ? (1.0f / scale) : 1.0f;
	words[0] = 1;
	for (i = 0; i < 4; i++)
	{
		words[1 + i] = f32tof24(out[i] * scale);
	}
	GPUCMD_AddIncrementalWrites(GPUREG_FRAGOP_CLIP, words, 5);
	s_modelClipOn = 1;
}

/*
 * Textured/untextured combiner, memoized. 35% of a real frame's model triangles
 * are untextured (measured, design section 7), so both states are hot and the
 * memo earns its keep.
 *
 * Colour doubling is part of the state: PS1 texel*colour modulate is 2x, which
 * is why the untextured leg turns it off -- the same pairing N3DS_TrackDraw_
 * SetTextured makes, and for the same reason (without it every model texture
 * reads half-brightness against retail).
 */
static void N3DS_ModelDraw_SetTextured(int textured)
{
	C3D_TexEnv *env;

	if (s_modelTexturedState == textured)
	{
		return;
	}

	env = C3D_GetTexEnv(0);
	if (textured)
	{
		C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
		C3D_TexEnvFunc(env, C3D_Alpha, GPU_MODULATE);
		N3DS_TexEnvTexturedRGB(env);
	}
	else
	{
		C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, 0);
		C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
	}
	C3D_DirtyTexEnv(env);
	N3DS_C3DSetColorDoubling(textured ? 1 : 0);
	s_modelTexturedState = textured;
}

/* Depth writes and blending of one draw. A blended run is the PASS2 half of a
 * semi-transparent face and must not WRITE depth -- its PASS1 half already wrote it
 * in pass 0, and writing again would make two overlapping translucent surfaces
 * occlude rather than composite. The caller issues every opaque draw before any
 * blended one, so the depth pair changes at most twice per frame; memoized anyway. */
static void N3DS_ModelDraw_SetBlend(int blend)
{
	const int wantDepthWrite = (blend == 0) ? 1 : 0;

	if (s_modelDepthWriteState != wantDepthWrite)
	{
		s_modelDepthWriteState = wantDepthWrite;
		C3D_DepthTest(true, GPU_LEQUAL, wantDepthWrite ? GPU_WRITE_ALL : GPU_WRITE_COLOR);
	}

	N3DS_C3DSetBlendMode(blend);
}

static void N3DS_ModelDraw_SetSide(int side)
{
	if (s_modelResSide != side)
	{
		s_modelResSide = side;
		/* NCLIP > 0 is clockwise on the screen. */
		C3D_CullFace((side == 0) ? GPU_CULL_NONE : (side == 1) ? GPU_CULL_FRONT_CCW : GPU_CULL_BACK_CCW);
	}
}

/* The captured triangles' layout and buffer (N3DS_BindPacketDrawState's), or a
 * resident mesh's two streams. */
static void N3DS_ModelDraw_BindStreams(const void *positions, const void *consts)
{
	const int layout = (positions != NULL) ? 1 : 0;
	C3D_BufInfo *bufInfo;

	if (s_modelResLayout != layout)
	{
		C3D_AttrInfo *attrInfo = C3D_GetAttrInfo();

		AttrInfo_Init(attrInfo);
		AttrInfo_AddLoader(attrInfo, 0, GPU_SHORT, 4);
		AttrInfo_AddLoader(attrInfo, 1, GPU_SHORT, 2);
		/* The resident colour is fetched with its pad byte, so that stream is 8
		 * bytes of attributes in an 8-byte stride. */
		AttrInfo_AddLoader(attrInfo, 2, GPU_UNSIGNED_BYTE, layout ? 4 : 3);
	}
	else if (!layout || ((positions == s_modelResPositions) && (consts == s_modelResConsts)))
	{
		return;
	}
	s_modelResLayout = layout;
	s_modelResPositions = positions;
	s_modelResConsts = consts;

	bufInfo = C3D_GetBufInfo();
	BufInfo_Init(bufInfo);
	if (layout)
	{
		BufInfo_Add(bufInfo, positions, 8, 1, 0x0);
		BufInfo_Add(bufInfo, consts, 8, 2, 0x21);
	}
	else
	{
		BufInfo_Add(bufInfo, s_vertexBufferMem, sizeof(N3DS_Vertex), 3, 0x210);
	}
}

void N3DS_ModelDraw_Resident(const void *positions, const void *consts, const void *indices, int indexCount, int unit, int blend, int side)
{
	{
		N3DS_StereoOp *op = N3DS_StereoRecord(N3DS_STEREO_OP_MODEL_RESIDENT);

		if (op != NULL)
		{
			op->u.mres.positions = positions;
			op->u.mres.consts = consts;
			op->u.mres.indices = indices;
			op->u.mres.indexCount = indexCount;
			op->u.mres.unit = (s8)unit;
			op->u.mres.blend = (u8)blend;
			op->u.mres.side = (u8)side;
		}
	}

	if (!s_modelDrawActive || !s_frameOpen || (indexCount <= 0))
	{
		return;
	}

	N3DS_ModelDraw_SetBlend(blend);
	N3DS_ModelDraw_SetSide(side);
	N3DS_ModelDraw_BindStreams(positions, consts);
	if ((unit >= 0) && (unit < N3DS_MODEL_ATLAS_UNITS) && (s_modelAtlasState[unit] > 0))
	{
		if (s_modelBoundAtlas != N3DS_MODEL_ATLAS_BOUND(unit))
		{
			C3D_TexBind(0, &s_modelAtlas[unit]);
			s_modelBoundAtlas = N3DS_MODEL_ATLAS_BOUND(unit);
		}
		N3DS_ModelDraw_SetTextured(1);
	}
	else
	{
		N3DS_ModelDraw_SetTextured(0);
	}
	C3D_DrawElements(GPU_TRIANGLES, indexCount, C3D_UNSIGNED_SHORT, indices);
}

void *N3DS_ModelRes_Alloc(unsigned bytes)
{
	return linearAlloc(bytes);
}

void N3DS_ModelRes_Free(void *block)
{
	linearFree(block);
}

int N3DS_ModelAtlas_Ensure(int unit)
{
	if ((unit < 0) || (unit >= N3DS_MODEL_ATLAS_UNITS))
	{
		return 0;
	}
	if (s_modelAtlasState[unit] == 0)
	{
		if (C3D_TexInit(&s_modelAtlas[unit], N3DS_MODEL_ATLAS_DIM, N3DS_MODEL_ATLAS_DIM, GPU_RGBA5551))
		{
			C3D_TexSetFilter(&s_modelAtlas[unit], GPU_NEAREST, GPU_NEAREST);
			C3D_TexSetWrap(&s_modelAtlas[unit], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
			s_modelAtlasState[unit] = 1;
		}
		else
		{
			s_modelAtlasState[unit] = -1;
		}
		N3DS_MemLog((s_modelAtlasState[unit] > 0) ? "modelatlas" : "modelatlas FAILED");
	}
	return s_modelAtlasState[unit] > 0;
}

void N3DS_ModelAtlas_UploadRect(int unit, int dstX, int dstY, int wTexels, int hTexels, const void *tiledRGBA5551)
{
	if ((unit < 0) || (unit >= N3DS_MODEL_ATLAS_UNITS) || (s_modelAtlasState[unit] <= 0) || (((dstX | dstY | wTexels | hTexels) & 7) != 0) ||
	    ((dstX + wTexels) > N3DS_MODEL_ATLAS_DIM) || ((dstY + hTexels) > N3DS_MODEL_ATLAS_DIM))
	{
		return;
	}
	N3DS_C3DUploadTileBlock(&s_modelAtlas[unit], N3DS_MODEL_ATLAS_DIM / 8, dstX / 8, dstY / 8, wTexels / 8, hTexels / 8, tiledRGBA5551);
}

void N3DS_ModelDraw_Run(int startVertex, int triangleCount, int atlasIndex, int textured, int blend)
{
	{
		N3DS_StereoOp *op = N3DS_StereoRecord(N3DS_STEREO_OP_MODEL_RUN);

		if (op != NULL)
		{
			op->u.mrun.startVertex = startVertex;
			op->u.mrun.triCount = triangleCount;
			op->u.mrun.atlas = atlasIndex;
			op->u.mrun.textured = textured;
			op->u.mrun.blend = blend;
		}
	}

	if (!s_modelDrawActive || (triangleCount <= 0) || (startVertex < 0))
	{
		return;
	}

	/* blend is a BlendMode: 0 = opaque, 1..4 the PSX modes. */
	N3DS_ModelDraw_SetBlend(blend);
	N3DS_ModelDraw_SetSide(0);
	N3DS_ModelDraw_BindStreams(NULL, NULL);

	if (textured && (atlasIndex >= 0) && (atlasIndex < s_atlasCount))
	{
		/* Bind only on change. The caller sorts a frame's triangles into
		 * texture-homogeneous runs, so consecutive runs frequently share an
		 * atlas across instances and this skips most of the binds. */
		if (s_modelBoundAtlas != atlasIndex)
		{
			N3DS_C3DBindAtlas(atlasIndex);
			s_modelBoundAtlas = atlasIndex;
		}
		N3DS_ModelDraw_SetTextured(1);
	}
	else
	{
		/* Out-of-range atlas draws untextured rather than binding a stale unit
		 * and sampling another texture's texels, which would read as garbage
		 * welded onto a kart. Same rule N3DS_TrackDraw_Leaf applies. */
		N3DS_ModelDraw_SetTextured(0);
	}

	if (!s_frameOpen)
	{
		return;
	}
	C3D_DrawArrays(GPU_TRIANGLES, startVertex, triangleCount * 3);
}

void N3DS_ModelDraw_End(void)
{
	N3DS_StereoRecord(N3DS_STEREO_OP_MODEL_END);

	N3DS_ModelDraw_Unclip();
	N3DS_ModelDraw_SetSide(0);
	s_modelResLayout = 0;

	/* Restores program, attribute layout, buffer binding and the modulate
	 * combiner -- the full set this bracket touched. Unconditional for the
	 * same reason N3DS_TrackDraw_End is: cheap, idempotent, and it cannot
	 * desync if Begin returned early. */
	N3DS_BindPacketDrawState();

	/* The blend pass turned depth writes off. Restore the frame-wide pair before
	 * anything else draws, or every packet issued after the models this frame
	 * would silently stop writing depth -- and only on frames that happened to
	 * contain a particle or a shadow, which is the intermittent, content-
	 * dependent kind of bug that costs a hardware sitting to find. */
	if (s_modelDepthWriteState == 0)
	{
		C3D_DepthTest(true, GPU_LEQUAL, GPU_WRITE_ALL);
	}

	s_modelDrawActive = 0;
	s_modelTexturedState = -1;
	s_modelBoundAtlas = -1;
	s_modelDepthWriteState = -1;
}
#else
void N3DS_ModelDraw_Resident(const void *positions, const void *consts, const void *indices, int indexCount, int unit, int blend, int side)
{
	(void)positions;
	(void)consts;
	(void)indices;
	(void)indexCount;
	(void)unit;
	(void)blend;
	(void)side;
}

void N3DS_ModelDraw_Begin(void)
{
}

void N3DS_ModelDraw_Instance(const float *qx, const float *qy, const float *qw, float h, const float *fade)
{
	(void)fade;
	(void)qx;
	(void)qy;
	(void)qw;
	(void)h;
}

void N3DS_ModelDraw_Clip(const float plane[4], float h)
{
	(void)plane;
	(void)h;
}

void N3DS_ModelDraw_Run(int startVertex, int triangleCount, int atlasIndex, int textured, int blend)
{
	(void)startVertex;
	(void)triangleCount;
	(void)atlasIndex;
	(void)textured;
	(void)blend;
}

void N3DS_ModelDraw_End(void)
{
}
#endif /* CTR_NATIVE_MODEL_RENDERER */

/*
 * PS1 semi-transparency (the four ABR modes) via PICA's fixed-function blend
 * unit -- the same equation/factor mapping PC uses in GL
 * (NativeRenderer_SetBlendMode, native_renderer.c), including its constant-
 * color trick: one blend color of RGB=0.25 / A=0.5 (set once in N3DS_C3DInit)
 * serves both AVERAGE (constant ALPHA carries the 1/2) and ADD_QUARTER
 * (constant COLOR carries the 1/4).
 *
 * BM_NONE is blending "enabled" with ONE/ZERO rather than a switch to
 * GPU logic-op mode: numerically identical to opaque, and it keeps the
 * fragment pipeline in one mode instead of toggling GPUREG_COLOR_OPERATION
 * per split.
 *
 * Deduped against the last-applied mode: C3D state persists across frames,
 * so a redundant call would only dirty state for nothing. citro3d records a
 * state change into the command list at the NEXT draw, and the whole frame
 * is one deferred command list, so calling this between draws mid-frame
 * takes effect exactly at the following draw -- same ordering contract as
 * every other state setter here.
 *
 * Alpha channel stays ONE/ZERO in every mode (PC does the same via
 * glBlendFuncSeparate): the framebuffer alpha carries nothing this renderer
 * reads, and blending it with the RGB factors could only corrupt it.
 */
/* ----------------------------------------------- bottom screen (the pass) --- */
/*
 * The bottom screen's ONE presenter from the first GPU frame on: a citro3d
 * render target whose display transfer fills the BGR8 framebuffer that
 * N3DS_BottomUi_Init fixed (explicitly, below -- never queried from whatever
 * a console left behind, which is how the old map and console fought over a
 * 16-bit/24-bit mismatch: "the map interlaced with itself in vertical
 * stripes"). A bottom frame is drawn only when something changed (a new UI
 * picture) or a live minimap needs it; otherwise the target is not touched and
 * the panel simply keeps its last frame -- no transfer, no GPU work.
 *
 * Inside a bottom frame: clear, then the UI picture as one textured quad over
 * the whole panel (tab bar included), then -- MAPA tab only -- the minimap
 * segments in the content area under the tab bar (a viewport of the content
 * rows; the window is widened to keep the map's proportions).
 */
static C3D_RenderTarget *s_renderTargetBottom = NULL;
static int s_bottomTargetFailed = 0;
static C3D_Mtx s_bottomSavedProjection;
static C3D_Tex s_bottomUiTex;
static int s_bottomUiTexReady = 0;

/*
 * Low-rate race HUD (#17). Drawing the whole bottom pass (the UI picture, the
 * map and every HUD group, ~20-30 draws) cost ~0.3 ms of CPU a frame on a New
 * 3DS and ~1 ms on an Old one, for content that only needs ~15 Hz -- except the
 * race clock. Between full frames the pass draws the previous bottom frame back
 * from a GPU copy (VRAM to VRAM, like the clock blur's), covers where the clock
 * was with the UI picture, and draws the clock alone.
 *
 * The copy is taken at frame begin, before any bottom clear, from the bottom
 * target's colour buffer -- which holds the last bottom frame drawn, whether or
 * not the previous frame drew one (an untouched target is not cleared). It is
 * only queued on frames that will use it: N3DS_BottomCacheCopy predicts the
 * cadence the same way Begin decides it. Layout of the copy: as the blur's
 * (240x320 RGBA8 tiles, rotated; memory row a = panel x, column c = 239 -
 * panel y), into a 256x512 texture.
 */
#define N3DS_BTMCACHE_TEX_W 256
#define N3DS_BTMCACHE_TEX_H 512
#define N3DS_BTMCACHE_FULL_VBLANKS 4 /* a full bottom frame at least every 4 vblanks: 15 Hz */
int g_dbg_btmLowRate = 1; /* dumpreq `btmrate 0|1` */
static C3D_Tex s_btmCacheTex;
static int s_btmCacheState = 0;   /* 0 not allocated, 1 ready, -1 refused */
static int s_btmCacheCopied = 0;  /* this frame's begin queued the copy */
static int s_btmEverDrawn = 0;    /* the bottom target holds a frame of ours */
static int s_btmSinceFull = 1000; /* bottom frames since the last full one */
static u32 s_btmStats[6];         /* full, cached, then why full: not allowed, no copy, new picture, due: [BTMRATE] log */

/* Whether the next bottom frame has to be a full one, `framesSinceFull` bottom frames after the last. */
int N3DS_BottomFrameDue(int framesSinceFull)
{
	const int vb = N3DS_FramePaceFlipVBlanks();

	return ((framesSinceFull + 1) * ((vb > 0) ? vb : 1)) >= N3DS_BTMCACHE_FULL_VBLANKS;
}

/* Will this frame's bottom pass, if it is a cached one, be allowed? Same test as Begin's. */
static int N3DS_BottomCacheDue(void)
{
	return !N3DS_BottomFrameDue(s_btmSinceFull);
}

/* Lean HUD frames (NativeUiHud_PlanFrame, native_gpu.c): the game decides the
 * cadence while it builds the frame, so a cached bottom frame costs it no HUD.
 * Possible once a race HUD has been drawn below through the cache, and only
 * while nothing else needs it: no copy of it on the top screen, no new UI
 * picture waiting. s_btmHudLive: the last full pass drew the map and the HUD. */
static volatile int s_btmHudLive = 0;

void N3DS_BottomHudSetLive(int live)
{
	s_btmHudLive = live;
}

int N3DS_BottomHudLeanOk(void)
{
	return g_dbg_btmLowRate && (s_btmCacheState > 0) && s_btmEverDrawn && s_btmHudLive && N3DS_BottomUi_HudBelowWanted() && !N3DS_BottomUi_NeedsPaint();
}

/* This frame's begin took the copy a cached bottom frame draws back. */
int N3DS_BottomCacheReady(void)
{
	return s_btmCacheCopied;
}

/* Frame begin, beside the blur copy and before every clear. */
static void N3DS_BottomCacheCopy(void)
{
	extern int NativeUiHud_PlanLive(void);
	const int plan = NativeUiHud_PlanLive();

	s_btmCacheCopied = 0;
	if (!g_dbg_btmLowRate || !s_btmEverDrawn || (s_renderTargetBottom == NULL) || ((plan == 0) ? !N3DS_BottomCacheDue() : (plan == 1)))
	{
		return;
	}
	if (s_btmCacheState == 0)
	{
		s_btmCacheState = -1;
		if (C3D_TexInitVRAM(&s_btmCacheTex, N3DS_BTMCACHE_TEX_W, N3DS_BTMCACHE_TEX_H, GPU_RGBA8))
		{
			C3D_TexSetFilter(&s_btmCacheTex, GPU_NEAREST, GPU_NEAREST);
			C3D_TexSetWrap(&s_btmCacheTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
			s_btmCacheState = 1;
		}
		N3DS_DebugLog((s_btmCacheState > 0) ? "[BTMRATE] copy texture ready (512 KB VRAM)" : "[BTMRATE] no VRAM for the copy: bottom screen stays full rate");
	}
	if (s_btmCacheState <= 0)
	{
		return;
	}
	{
		/* One tile row: 240/8 tiles x 256 bytes in, the same plus a 2-tile gap out (see the blur's copy). */
		const u32 lineBytes = (240u / 8u) * 256u;
		const u32 gapBytes = ((N3DS_BTMCACHE_TEX_W - 240u) / 8u) * 256u;

		GX_TextureCopy((u32 *)s_renderTargetBottom->frameBuf.colorBuf, GX_BUFFER_DIM(lineBytes >> 4, 0), (u32 *)s_btmCacheTex.data,
		               GX_BUFFER_DIM(lineBytes >> 4, gapBytes >> 4), lineBytes * (320u / 8u), GX_TRANSFER_RAW_COPY(1));
	}
	s_btmCacheCopied = 1;
}

/* One quad over panel rect (x0, y0)-(x1, y1) (panel px, window 0..320 x 0..240),
 * far depth, plain opaque copy of the bound texture's (u0, v0)-(u1, v1)
 * numerators (/2048). The four corners take their u and v separately because
 * the cache texture is rotated: there u follows panel y and v panel x. */
static void N3DS_BottomQuad(s16 x0, s16 y0, s16 x1, s16 y1, const s16 u[4], const s16 v[4])
{
	/* Corners: 0 = (x0, y0), 1 = (x0, y1), 2 = (x1, y1), 3 = (x1, y0). */
	N3DS_Vertex q[6];
	int i, base;

	q[0].x = x0; q[0].y = y0; q[0].u = u[0]; q[0].v = v[0];
	q[1].x = x0; q[1].y = y1; q[1].u = u[1]; q[1].v = v[1];
	q[2].x = x1; q[2].y = y1; q[2].u = u[2]; q[2].v = v[2];
	q[3] = q[0];
	q[4] = q[2];
	q[5].x = x1; q[5].y = y0; q[5].u = u[3]; q[5].v = v[3];
	for (i = 0; i < 6; i++)
	{
		q[i].z = -32768;
		q[i].w = N3DS_DEPTH_TOPMOST;
		q[i].r = q[i].g = q[i].b = 255;
		q[i]._pad = 0;
	}
	base = N3DS_C3DAppendVertices(q, 6);
	if (base >= 0)
	{
		N3DS_C3DDrawTriangles(base, 2);
	}
}

static u32 N3DS_BottomTransferFlags(void)
{
	/* BGR8 panel (N3DS_BottomUi_Init) <- RGBA8 target. GX_TRANSFER_FMT_RGB8 is
	 * the BGR8 byte order the LCD scans (the same pairing the top screen uses). */
	return GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
	       GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);
}

static void N3DS_BottomWindow(float left, float right, float top, float bottom)
{
	Mtx_OrthoTilt(&s_projection, left, right, bottom, top, -32769.0f, 32769.0f, true);
	if (s_uLocProjection >= 0)
	{
		C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_uLocProjection, &s_projection);
	}
}

/* Nonzero when a bottom frame is due: a new UI picture, or the minimap has
 * segments to draw (the caller passes that). */
int N3DS_BottomPass_Wanted(int mapDrawing)
{
	/* One more frame after the map/HUD stop (end of a race): it draws the UI picture alone,
	 * so the panel does not keep the race's last frame -- a half-animated position number
	 * included -- until the map is declared gone 90 frames later. */
	static int s_lastMapDrawing = 0;
	const int wasDrawing = s_lastMapDrawing;

	s_lastMapDrawing = mapDrawing;
	return mapDrawing || wasDrawing || N3DS_BottomUi_NeedsPaint() || N3DS_BottomUi_BatteryMoved();
}

/*
 * Starts the bottom frame and draws the UI picture. Returns 0 (nothing was
 * drawn, no target is in use) if the target or the texture is unavailable --
 * the UI then stays on the last picture the CPU blit put up at boot.
 */
int N3DS_BottomPass_Begin(int allowCache, const float *patch)
{
	const unsigned short *tiled;
	int firstUpload = 0;
	int cached;
	static const float zeroVec[2][4] = {{0, 0, 0, 0}, {0, 0, 0, 0}};

	if (s_bottomTargetFailed || !s_frameOpen)
	{
		return 0;
	}
	if (!s_bottomUiTexReady)
	{
		if (!C3D_TexInit(&s_bottomUiTex, N3DS_BOTTOM_UI_TEX_W, N3DS_BOTTOM_UI_TEX_H, GPU_RGBA5551))
		{
			s_bottomTargetFailed = 1;
			N3DS_DebugLog("[CTR-3DS] bottom UI: texture FAILED to allocate, the bottom screen keeps its boot picture");
			return 0;
		}
		C3D_TexSetFilter(&s_bottomUiTex, GPU_NEAREST, GPU_NEAREST);
		C3D_TexSetWrap(&s_bottomUiTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
		s_bottomUiTexReady = 1;
		tiled = N3DS_BottomUi_Paint(1); /* first picture: always upload */
		firstUpload = 1;
	}
	else
	{
		/* A lean frame has no HUD to put over a new picture: it waits for the next full one. */
		tiled = (allowCache == N3DS_BOTTOM_ALLOW_LEAN) ? NULL : N3DS_BottomUi_Paint(0);
	}
	if (s_renderTargetBottom == NULL)
	{
		s_renderTargetBottom = C3D_RenderTargetCreate(240, 320, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
		if (s_renderTargetBottom == NULL)
		{
			s_bottomTargetFailed = 1;
			N3DS_DebugLog("[CTR-3DS] bottom UI: render target FAILED to allocate, the bottom screen keeps its boot picture");
			return 0;
		}
		C3D_RenderTargetSetOutput(s_renderTargetBottom, GFX_BOTTOM, GFX_LEFT, N3DS_BottomTransferFlags());
	}
	if (tiled != NULL)
	{
		/* After the first upload, the picture's 30 tile rows (240 lines) only:
		 * the last 16 lines are never painted and keep the first upload's
		 * zeros. */
		const size_t bytes = (size_t)N3DS_BOTTOM_UI_TEX_W * (firstUpload ? (size_t)N3DS_BOTTOM_UI_TEX_H : 240U) * 2U;

		memcpy(s_bottomUiTex.data, tiled, bytes);
		N3DS_FlushDcache(s_bottomUiTex.data, (u32)bytes);
	}

	/* Queued clear before any bottom draw; every draw this frame executes at
	 * FrameEnd's command list, after this fill -- the same ordering
	 * N3DS_C3DBeginFrame's own clears rely on. Depth clears to far
	 * (LEQUAL + clear-to-max polarity, see BeginFrame). */
	s_depthTintBottom = 1;
	C3D_RenderTargetClear(s_renderTargetBottom, C3D_CLEAR_ALL, 0x000000FF, 0x00FFFFFF);
	C3D_FrameDrawOn(s_renderTargetBottom);
	/* Viewport does not follow the framebuffer binding (same note as the right
	 * eye); full 320x240 panel, stored sideways like every 3DS target. */
	C3D_SetViewport(0, 0, 240, 320);
	if (g_dbg_depthTest == 1)
	{
		C3D_DepthTest(true, GPU_ALWAYS, GPU_WRITE_ALL);
	}
	else
	{
		C3D_DepthTest(true, GPU_LEQUAL, GPU_WRITE_ALL);
	}
	N3DS_BindPacketDrawState();
	/* No parallax on the bottom screen: whichever eye ran last must not shift
	 * the UI picture (the pop-out vector would, in the UI depth band). Both
	 * are re-uploaded by the next frame's BeginFrame. */
	N3DS_StereoUploadUniform(s_uLocStereo, zeroVec);
	N3DS_StereoUploadUniform(s_uLocStereoUi, zeroVec);
	N3DS_StereoUploadUniform(s_uLocTint, zeroVec);

	/* The window is saved/restored around the pass because BeginFrame
	 * re-uploads the STORED matrix every frame while SetProjection only
	 * rebuilds it on a display-mode change. */
	Mtx_Copy(&s_bottomSavedProjection, &s_projection);
	N3DS_BottomWindow(0.0f, 320.0f, 0.0f, 240.0f);

	/* Low-rate race HUD: the last bottom frame back, unless the picture changed,
	 * no copy was taken, or a full frame is due (N3DS_BottomCacheDue, the test the
	 * copy was queued on). */
	cached = (allowCache == N3DS_BOTTOM_ALLOW_LEAN) || (allowCache && g_dbg_btmLowRate && s_btmCacheCopied && (tiled == NULL) && N3DS_BottomCacheDue());
	s_btmEverDrawn = 1;
	if (!cached)
	{
		/* Why this one is full (first reason that applies). */
		const int why = !(allowCache && g_dbg_btmLowRate) ? 2 : !s_btmCacheCopied ? 3 : (tiled != NULL) ? 4 : 5;

		s_btmStats[why]++;
	}
	if (((s_btmStats[0] + s_btmStats[1]) % 1024u) == 1023u)
	{
		char line[128];

		snprintf(line, sizeof(line), "[BTMRATE] full=%lu cached=%lu | full because: off/not race=%lu no copy=%lu new picture=%lu due=%lu",
		         (unsigned long)s_btmStats[0], (unsigned long)s_btmStats[1], (unsigned long)s_btmStats[2], (unsigned long)s_btmStats[3],
		         (unsigned long)s_btmStats[4], (unsigned long)s_btmStats[5]);
		N3DS_DebugLog(line);
		memset(s_btmStats, 0, sizeof(s_btmStats));
	}
	if (cached)
	{
		/* Corner order (x0,y0), (x0,y1), (x1,y1), (x1,y0); panel (x, y) samples
		 * c = 240 - y (u = 8c) and a = x (v = 2048 - 4a). */
		static const s16 cu[4] = {1920, 0, 0, 1920};
		static const s16 cv[4] = {2048, 2048, 768, 768};

		s_btmSinceFull++;
		s_btmStats[1]++;
		N3DS_C3DSetColorDoubling(0);
		N3DS_C3DSetBlendMode(0);
		N3DS_C3DSetDepthWrite(1);
		C3D_TexBind(0, &s_btmCacheTex);
		N3DS_BottomQuad(0, 0, 320, 240, cu, cv);
		if ((patch != NULL) && (patch[2] > 0.0f) && (patch[3] > 0.0f))
		{
			/* Where the last frame's clock was: the UI picture again, one pixel wider all round. */
			int x0 = (int)patch[0] - 1, y0 = (int)patch[1] - 1;
			int x1 = (int)(patch[0] + patch[2]) + 2, y1 = (int)(patch[1] + patch[3]) + 2;
			s16 pu[4], pv[4];

			x0 = (x0 < 0) ? 0 : x0;
			y0 = (y0 < 0) ? 0 : y0;
			x1 = (x1 > 320) ? 320 : x1;
			y1 = (y1 > 240) ? 240 : y1;
			if ((x1 > x0) && (y1 > y0))
			{
				/* The UI texture is unrotated, 512x256: u = 4x, v = 2048 - 8y. */
				pu[0] = pu[1] = (s16)(4 * x0);
				pu[2] = pu[3] = (s16)(4 * x1);
				pv[0] = pv[3] = (s16)(2048 - (8 * y0));
				pv[1] = pv[2] = (s16)(2048 - (8 * y1));
				C3D_TexBind(0, &s_bottomUiTex);
				N3DS_BottomQuad((s16)x0, (s16)y0, (s16)x1, (s16)y1, pu, pv);
			}
		}
		N3DS_BottomUi_NoteGpuOwned();
		return N3DS_BOTTOM_CACHED;
	}
	s_btmSinceFull = 0;
	s_btmStats[0]++;

	/* The charging battery moves only in the full frames that come anyway (a cached
	 * one keeps its copy); outside a race it asks for a frame of its own. */
	{
		int rows = 0;
		const unsigned short *battery = N3DS_BottomUi_PaintBattery(&rows);

		if (battery != NULL)
		{
			const size_t bytes = (size_t)N3DS_BOTTOM_UI_TEX_W * (size_t)rows * 2U;

			memcpy(s_bottomUiTex.data, battery, bytes);
			N3DS_FlushDcache(s_bottomUiTex.data, (u32)bytes);
		}
	}

	/* The UI picture: one quad over the texture's full 512x256 (the picture is
	 * its top-left 320x240; the rest is off-panel). V FLIP as everywhere in
	 * this renderer: the image's top row (memory row 0) is V = 2048 (see the
	 * V FLIP record in native_renderer_3ds.c's DrawTriangles), U is not
	 * flipped. Untextured-flag, doubling and blend are set explicitly: this
	 * quad must be a plain opaque copy of the texel. Depth is the far pin
	 * (-32768, so the minimap's UI-band stamps win over it); w is the UI band
	 * so the stereo mask treats it as flat (the vectors are zero anyway). */
	{
		N3DS_Vertex v[6];
		int i, base;
		const s16 x1 = N3DS_BOTTOM_UI_TEX_W, y1 = N3DS_BOTTOM_UI_TEX_H;
		const s16 u1 = 2048, v1 = 2048;

		v[0].x = 0;  v[0].y = 0;  v[0].u = 0;  v[0].v = v1;
		v[1].x = 0;  v[1].y = y1; v[1].u = 0;  v[1].v = 0;
		v[2].x = x1; v[2].y = y1; v[2].u = u1; v[2].v = 0;
		v[3] = v[0];
		v[4] = v[2];
		v[5].x = x1; v[5].y = 0;  v[5].u = u1; v[5].v = v1;
		for (i = 0; i < 6; i++)
		{
			v[i].z = -32768;
			v[i].w = N3DS_DEPTH_TOPMOST;
			v[i].r = v[i].g = v[i].b = 255;
			v[i]._pad = 0;
		}
		N3DS_C3DSetColorDoubling(0);
		N3DS_C3DSetBlendMode(0);
		N3DS_C3DSetDepthWrite(1);
		C3D_TexBind(0, &s_bottomUiTex);
		base = N3DS_C3DAppendVertices(v, 6);
		if (base >= 0)
		{
			N3DS_C3DDrawTriangles(base, 2);
		}
	}
	N3DS_BottomUi_NoteGpuOwned();
	return N3DS_BOTTOM_FULL;
}

/* The minimap's pass: the content area only (under the tab bar). `left..bottom`
 * is the window the caller fitted to the map for the whole 320x240 panel; the
 * content viewport is 212 of 240 rows, so the window is widened by 240/212
 * about its centre -- the vertical scale is then 212/h and the horizontal one
 * 320/(w*240/212), equal, so the map keeps its proportions. */
void N3DS_BottomMapDraw_Begin(float left, float right, float top, float bottom)
{
	const float cx = (left + right) * 0.5f;
	const float hw = (right - left) * 0.5f * (240.0f / (float)N3DS_BOTTOM_CONTENT_H);

	/* Content rows are target x 0..211 (the panel's bottom edge is x = 0). */
	C3D_SetViewport(0, 0, N3DS_BOTTOM_CONTENT_H, 320);
	/* No N3DS_BindPacketDrawState here: Pass_Begin bound it and zeroed the
	 * parallax vectors, which a rebind would put back. */
	N3DS_BottomWindow(cx - hw, cx + hw, top, bottom);
}

/* Re-aim the ortho window mid-pass (the FPS overlay draws through a smaller,
 * non-magnifying window after the map's). Only valid between Begin and End;
 * the caller already scaled its window height for the content viewport. */
void N3DS_BottomMapDraw_SetWindow(float left, float right, float top, float bottom)
{
	N3DS_BottomWindow(left, right, top, bottom);
}

/* Ends the bottom frame: restores the stored top-screen projection. */
void N3DS_BottomPass_End(void)
{
	s_depthTintBottom = 0;
	Mtx_Copy(&s_projection, &s_bottomSavedProjection);
	if (s_uLocProjection >= 0)
	{
		C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_uLocProjection, &s_projection);
	}
}

/*
 * The right eye: replay the frame's journal against the right target with the
 * right eye's parallax vectors. Called by NativeRenderer_EndScene after every
 * left-eye draw (including the debug atlas inspector, which deliberately
 * stays left-eye-only) and immediately before N3DS_C3DEndFrame submits the
 * whole two-eye command list. No-op in mono.
 *
 * Track/model ops re-enter the same public functions, whose own guards,
 * memos and global reads re-evaluate identically within the frame -- the
 * only thing that differs is s_stereoEye, which their Begin uploads read.
 * Packet/VRAM ops re-issue resolved state inline: doubling and depth-write
 * were resolved at record time (policy ran once, on the left eye), so the
 * replay is policy-free. Both are draws from (baseVertex, count) into the
 * SAME persistent frame VBO the left eye drew from -- nothing is
 * re-appended, so the vertex budget is untouched.
 *
 * On journal overflow the tail is dropped from the RIGHT eye only, loudly;
 * the defensive re-assert at the bottom covers a prefix that ends inside a
 * track/model bracket.
 */
void N3DS_StereoRenderRightEye(void)
{
	int i;
	int lastDoubling = -1;
	int lastDepthWrite = 1;
	/* Atlas bound to texture unit 0 by the previous packet op; -1 after
	 * anything else binds it (VRAM quads, track/model brackets). Consecutive
	 * merge emits often share an atlas, and C3D_TexBind dirties the unit even
	 * for the same texture. */
	int lastAtlas = -1;
	unsigned long long rightT0;

	s_rightEyeLastTicks = 0;
	if (!s_stereoFrameActive || (s_renderTargetRight == NULL) || !s_frameOpen)
	{
		return;
	}
	rightT0 = (unsigned long long)svcGetSystemTick();

	s_stereoRecording = 0;
	s_stereoEye = 1;

	C3D_FrameDrawOn(s_renderTargetRight);
	/* Same pillarbox crop (or widescreen lift) as N3DS_C3DBeginFrame --
	 * viewport state does not automatically follow the framebuffer binding. */
	C3D_SetViewport(0, (g_dbg_widescreen ? 0 : N3DS_TOP_CONTENT_X) * s_topPanelScale, 240,
	                (g_dbg_widescreen ? 400 : N3DS_TOP_CONTENT_W) * s_topPanelScale);
	/* Frame-wide depth pair, mirroring BeginFrame's policy exactly --
	 * whatever state the left eye's last draw left behind is not it. */
	if (g_dbg_depthTest == 1)
	{
		C3D_DepthTest(true, GPU_ALWAYS, GPU_WRITE_ALL);
	}
	else
	{
		C3D_DepthTest(true, GPU_LEQUAL, GPU_WRITE_ALL);
	}
	/* Packet program + layout + buffer + combiner + projection + the RIGHT
	 * eye's packet parallax (s_stereoEye is 1 now, so the upload inside
	 * picks the right vector). */
	N3DS_BindPacketDrawState();

	if (s_stereoOverflow)
	{
		static int s_overflowLogged = 0;

		if (!s_overflowLogged)
		{
			s_overflowLogged = 1;
			N3DS_DebugLog("[CTR-3DS] stereo: journal OVERFLOW, right eye truncated (raise N3DS_STEREO_MAX_OPS)");
		}
	}

#ifdef CTR_INTERNAL
	s_endProfStereoFrames++;
	s_endProfOverflows += (unsigned)s_stereoOverflow;
#endif
	for (i = 0; i < s_stereoOpCount; i++)
	{
		const N3DS_StereoOp *op = &s_stereoOps[i];

#ifdef CTR_INTERNAL
		if (op->kind <= N3DS_STEREO_OP_MODEL_END)
		{
			s_endProfOps[op->kind]++;
		}
#endif
		switch (op->kind)
		{
		case N3DS_STEREO_OP_PKT:
		{
			if ((int)op->u.pkt.doubling != lastDoubling)
			{
				N3DS_C3DSetColorDoubling((int)op->u.pkt.doubling);
				lastDoubling = (int)op->u.pkt.doubling;
			}
			if ((int)op->u.pkt.depthWrite != lastDepthWrite)
			{
				N3DS_C3DSetDepthWrite((int)op->u.pkt.depthWrite);
				lastDepthWrite = (int)op->u.pkt.depthWrite;
			}
			N3DS_C3DSetBlendMode((int)op->u.pkt.blend);
			if ((int)op->u.pkt.atlas != lastAtlas)
			{
				N3DS_C3DBindAtlas((int)op->u.pkt.atlas);
				lastAtlas = (int)op->u.pkt.atlas;
			}
			C3D_DrawArrays(GPU_TRIANGLES, op->u.pkt.baseVertex, op->u.pkt.vertCount);
			break;
		}
		case N3DS_STEREO_OP_VRAM:
		{
			/* Mirrors PresentVRAMRect's own draw: doubling off, dedicated
			 * texture, quad at N3DS_DEPTH_TOPMOST (zero parallax via the
			 * shader's UI-band mask, so both eyes see it at screen depth).
			 * The slot's texels persist to frame end -- see the header. */
			if (lastDoubling != 0)
			{
				N3DS_C3DSetColorDoubling(0);
				lastDoubling = 0;
			}
			N3DS_C3DBindVramDisplayTex((int)op->u.pkt.atlas);
			lastAtlas = -1;
			C3D_DrawArrays(GPU_TRIANGLES, op->u.pkt.baseVertex, op->u.pkt.vertCount);
			break;
		}
		case N3DS_STEREO_OP_TRACK_BEGIN:
		{
			N3DS_TrackDraw_Begin(op->u.mtx.qx, op->u.mtx.qy, op->u.mtx.qw, op->u.mtx.h);
			lastDoubling = -1; /* the bracket owns doubling/blend/depth-write */
			lastAtlas = -1;    /* ... and texture unit 0 */
			break;
		}
		case N3DS_STEREO_OP_TRACK_LEAF:
		{
			N3DS_TrackDraw_Leaf(op->u.leaf.firstIndex, op->u.leaf.indexCount, op->u.leaf.otIndexLo, op->u.leaf.ordinalLo, op->u.leaf.ordinalSpan,
			                    op->u.leaf.invIndexSpan, op->u.leaf.atlasBin, op->u.leaf.blend, op->u.leaf.uvDx, op->u.leaf.uvDy);
			break;
		}
		case N3DS_STEREO_OP_TRACK_END:
		{
			N3DS_TrackDraw_End();
			lastDoubling = -1;
			lastDepthWrite = 1; /* End restores the frame-wide WRITE_ALL pair */
			break;
		}
		case N3DS_STEREO_OP_MODEL_BEGIN:
		{
			N3DS_ModelDraw_Begin();
			lastDoubling = -1;
			lastAtlas = -1;
			break;
		}
		case N3DS_STEREO_OP_MODEL_INSTANCE:
		{
			N3DS_ModelDraw_Instance(op->u.mtx.qx, op->u.mtx.qy, op->u.mtx.qw, op->u.mtx.h, op->u.mtx.fade);
			break;
		}
		case N3DS_STEREO_OP_MODEL_CLIP:
		{
			N3DS_ModelDraw_Clip(op->u.mclip.plane, op->u.mclip.h);
			break;
		}
		case N3DS_STEREO_OP_MODEL_RUN:
		{
			N3DS_ModelDraw_Run(op->u.mrun.startVertex, op->u.mrun.triCount, op->u.mrun.atlas, op->u.mrun.textured, op->u.mrun.blend);
			break;
		}
		case N3DS_STEREO_OP_MODEL_RESIDENT:
		{
			N3DS_ModelDraw_Resident(op->u.mres.positions, op->u.mres.consts, op->u.mres.indices, op->u.mres.indexCount, op->u.mres.unit, op->u.mres.blend,
			                        op->u.mres.side);
			break;
		}
		case N3DS_STEREO_OP_MODEL_END:
		{
			N3DS_ModelDraw_End();
			lastDoubling = -1;
			lastDepthWrite = 1;
			break;
		}
		default:
		{
			break;
		}
		}
	}

	/* Defensive: a truncated journal can end inside a bracket, leaving the
	 * track/model program bound. Cheap, idempotent, and the next BeginFrame
	 * re-asserts the rest of the frame-wide state regardless. */
	if (s_stereoOverflow)
	{
		N3DS_BindPacketDrawState();
		if (g_dbg_depthTest != 1)
		{
			C3D_DepthTest(true, GPU_LEQUAL, GPU_WRITE_ALL);
		}
	}

	/* The clock blur over the right eye too (not journaled: it is drawn
	 * after the left eye's UI pass, outside the merge). */
	N3DS_FBBlurDrawRightEye();

	/* s_stereoEye stays 1 until the next frame's latch resets it -- nothing
	 * else draws between here and N3DS_C3DEndFrame. */
	s_rightEyeLastTicks = (unsigned long long)svcGetSystemTick() - rightT0;
}

/* Depth-WRITE only; the test itself stays LEQUAL so translucent content is
 * still correctly hidden by anything in front of it. Callers memoize (see
 * N3DS_MergeEmit), so this is not gated again here. Under a build without
 * OT_DEPTH there is no depth buffer to mask and this is a no-op. */
void N3DS_C3DSetDepthWrite(int enable)
{
	C3D_DepthTest(true, GPU_LEQUAL, enable ? GPU_WRITE_ALL : GPU_WRITE_COLOR);
}

void N3DS_C3DSetBlendMode(int blendMode)
{
	static int lastMode = -1;

	/* Depth tint: a blended face shows its own depth tone like any other, not a shadow subtracted to
	 * black or smoke added to white. Its texels' alpha still cuts its shape. */
	if (N3DS_DepthTintOn())
	{
		blendMode = 0;
	}
	if (blendMode == lastMode)
	{
		return;
	}
	lastMode = blendMode;

	switch (blendMode)
	{
	default:
	case 0:
	{ /* BM_NONE: opaque */
		C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
		break;
	}
	case 1:
	{ /* BM_AVERAGE: 0.5*dst + 0.5*src, via constant alpha = 0.5 */
		C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_CONSTANT_ALPHA, GPU_ONE_MINUS_CONSTANT_ALPHA, GPU_ONE, GPU_ZERO);
		break;
	}
	case 2:
	{ /* BM_ADD: dst + src */
		C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ZERO);
		break;
	}
	case 3:
	{ /* BM_SUBTRACT: dst - src (reverse-subtract, same as PC's GL_FUNC_REVERSE_SUBTRACT) */
		C3D_AlphaBlend(GPU_BLEND_REVERSE_SUBTRACT, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ZERO);
		break;
	}
	case 4:
	{ /* BM_ADD_QUATER_SOURCE: dst + 0.25*src, via constant color = 0.25 */
		C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_CONSTANT_COLOR, GPU_ONE, GPU_ONE, GPU_ZERO);
		break;
	}
	case N3DS_BLEND_GLYPH_ALPHA:
	{ /* sharp-text glyphs: straight alpha over */
		C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ZERO);
		break;
	}
	}
}

void N3DS_C3DUploadVramDisplayChunk(int slotIndex, const void *tiled256)
{
	if ((slotIndex < 0) || (slotIndex >= N3DS_VRAM_DISPLAY_TEX_COUNT))
	{
		return;
	}

	C3D_TexUpload(&s_vramDisplayTex[slotIndex], tiled256);
	/* C3D_TexUpload is a plain memcpy into linear memory. Covered by
	 * C3D_FrameEnd(0)'s whole-heap flush anyway; required under
	 * `c3dflush 1` (see g_dbg_c3dFlush). */
	N3DS_FlushDcache(s_vramDisplayTex[slotIndex].data, s_vramDisplayTex[slotIndex].size);
}

void N3DS_C3DBindVramDisplayTex(int slotIndex)
{
	if ((slotIndex < 0) || (slotIndex >= N3DS_VRAM_DISPLAY_TEX_COUNT))
	{
		return;
	}

	C3D_TexBind(0, &s_vramDisplayTex[slotIndex]);
}

#ifdef CTR_INTERNAL
extern int g_dbg_texturelessMode;
/* Defined in the unity TU (native_renderer_3ds.c) -- the cache arrays live
 * there and this TU can't see them (deliberate TU split, see the file
 * header). void(void), so no ABI hazard across the enum-width boundary. */
void NativeRenderer3DS_DebugDumpCacheMeta(void);

void NativeRenderer3DS_DebugArmTriangleDump(void);

/* Runs the full debug capture set (dumpreq `capture`): emulated VRAM, every atlas's raw
 * storage, and both decode-cache tiers' metadata, all describing the same
 * instant, plus arms a per-triangle dump of the NEXT frame (page/clut/UV/
 * position/atlas-resolution per triangle -- the addressing-side complement
 * to the content-side dumps; content was proven byte-correct while
 * the screen quilts, so the divergence must be visible here). One entry
 * point so the button gesture and the host-side file trigger below can
 * never drift apart in what they capture. */
static void N3DS_DebugCaptureAll(void)
{
	N3DS_DebugWriteVRAMDump();
	N3DS_DebugWriteAtlasDump();
	NativeRenderer3DS_DebugDumpCacheMeta();
	NativeRenderer3DS_DebugArmTriangleDump();
}

/* One dumpreq word queued by the bottom-screen debug UI (main thread only;
 * consumed by the dumpreq block in N3DS_ReadButtons, which is the same thread). */
static char s_uiReqWord[24];

void N3DS_QueueDumpReq(const char *word)
{
	if (word != NULL)
	{
		snprintf(s_uiReqWord, sizeof(s_uiReqWord), "%s", word);
		/* The literal "dumpreq" in the binary is what package-3ds.sh and
		 * pre-release-audit.sh look for to tell an internal build from a
		 * production one. */
		N3DS_DebugLog("[CTR-3DS] dumpreq queued");
	}
}
#endif

#ifdef CTR_INTERNAL
void NativePerf_AddPollUs(int which, unsigned us);
#else
/* The perf counters only exist in debug builds. */
#define NativePerf_AddPollUs(which, us) ((void)(which), (void)(us))
#endif

unsigned int N3DS_ReadButtons(void)
{
	unsigned int out = 0;
	u32 held;

	const u64 hidT0 = svcGetSystemTick();
	hidScanInput();
	held = hidKeysHeld();
	NativePerf_AddPollUs(1, (unsigned)(((svcGetSystemTick() - hidT0) * 1000000ull) / SYSCLOCK_ARM11));
#ifdef CTR_INTERNAL
	held |= N3DS_DebugLinkKeys();
#endif

	/* Bottom-screen UI touch poll (tabs, options, updater, debug). */
	{
		const u64 touchT0 = svcGetSystemTick();

		N3DS_BottomUi_Touch();
		NativePerf_AddPollUs(2, (unsigned)(((svcGetSystemTick() - touchT0) * 1000000ull) / SYSCLOCK_ARM11));
	}

#ifdef CTR_INTERNAL
	/* SELECT+R freed (the VRAM/debug capture set). Still reachable as dumpreq `capture`. */

	/* Diagnostic requests: a word queued with N3DS_QueueDumpReq (the bottom-screen
	 * debug UI, or `SITE DUMPREQ <word>` over FTP -- see n3ds_debuglink.c) runs
	 * here on the main thread. The word selects the action (the A/B toggles need
	 * to be reachable without a gamepad). There is no file channel: opening a file
	 * on the SD card from here stalled the frame for up to 230 ms when the card
	 * was busy:
	 *   capture (or anything else) -- the full SELECT+R capture set
	 *   subpage     -- toggle g_dbg_disableSubPage (route all to full-page tier)
	 *   single      -- toggle g_dbg_forceSingleTexture
	 *   textureless -- toggle g_dbg_texturelessMode
	 *   triscopes   -- toggle g_dbg_perfTriScopes (per-triangle perf split; taxed)
 *   g4fast      -- toggle g_dbg_g4Fast (DEFAULT ON): the flag quads of a G4 run
 *                  skip the depth resolve and float vertex conversion
 *   g4check     -- toggle g_dbg_g4Check: emit every 8th flag quad both ways
 *                  and compare ([G4CHECK] checked/bad)
 *   g4run       -- toggle g_dbg_g4Run (the walk's POLY_G4 run fast path, the
 *                  menu flag; A/B for [PARSEPROF] / draw_otag_parse_ms)
 *   flaglean    -- toggle g_dbg_flagLean (DEFAULT ON): the menu flag's 360 RTPT
 *                  through the lean projection, same SXY and Stores; A/B for
 *                  mainframe_ui_ms
 *   flagpar     -- toggle g_dbg_flagPar (DEFAULT ON, needs flaglean): the flag's
 *                  stereo depth per quad straight to the walk, no capture
 *                  Stores or lookups; A/B for mainframe_ui_ms / [PARSEPROF]
 *   mdlgate     -- toggle g_dbg_modelGate (DEFAULT ON): native-model triangles
 *                  pass the flag/NCLIP/screen gate without the software GTE
 *                  (same triangles); A/B for [INSTPROF] proj
	 *   drawmerge   -- toggle g_dbg_drawMerge: 0 falls back to immediate
	 *                  per-run submission instead of the state-sorted bins
	 *   flagstyle [N] -- menu/loading flag: 0 = retail grey checkers (default),
	 *                  1 = pride stripes, 2 = purple/white (Spyro). Bare token
	 *                  cycles. Also reachable in-game by cheat: WONDER, SOAR.
	 *   pentapal [N] -- opt-in: give Penta his PAL/Japan max-stats (5/5/5) class
	 *                  instead of the NTSC-U Turn class. Bare token toggles, N sets
	 *                  0/1. Off = retail NTSC-U. Applied at kart birth.
	 *   reserves [N] -- boost-reserves HUD meter by the retail slide bar
	 *                  (DEFAULT ON). Bare token toggles, N sets 0/1.
	 *   tirefix [N] -- fix retail's mirrored-tire delay-slot bug so ice
	 *                  reflections show wheels at the corners (DEFAULT ON).
	 *                  OFF = the shipped PS1 centerline tires. Bare token
	 *                  toggles, N sets 0/1.
	 *   renderthread -- toggle g_dbg_renderThread (core-2 render worker routing;
	 *                  OFF falls back to synchronous main-thread rendering)
	 *   lodgeo [N]  -- track LOD distance, percent of retail (CTR_NATIVE_LOD_BIAS)
	 *   lodtex [N]  -- texture LOD distance, percent of retail (same gate)
	 *   fbtest      -- toggle g_dbg_skipFbTriTest (skip resolve's
	 *                  per-triangle fb-mirror test; freeze frames stale while ON)
	 *   otz         -- toggle g_dbg_otzWiden (widened depth stamps, track-
	 *                  renderer rung 1; [OTZ] occupancy line while on)
	 *   trackrender [N] -- native track renderer state (CTR_NATIVE_TRACK_RENDERER
	 *                  builds only): 0=off(retail) 1=on(resident replaces retail)
	 *                  2=both(diagnostic overlay). Bare token cycles 0->1->2->0;
	 *                  'trackrender N' sets a specific state. The SELECT+START
	 *                  master flips it with the rest of the renderer config.
	 *   weld        -- toggle g_dbg_trackWeld, the track mesh's T-junction weld
	 *                  (DEFAULT OFF; it bends plank and trestle geometry rather
	 *                  than repairing cracks). Read during the mesh build, so
	 *                  set it before loading the level to compare against, and
	 *                  load a DIFFERENT track first -- the mesh is cached per
	 *                  level and reloading the same one rebuilds nothing.
	 *                  [TRKWELD] reports count and displacement histogram.
	 *   packetdepth -- toggle g_dbg_packetDepth (depth model): packets stamp
	 *                  GTE sz3 and the track shader switches to the same
	 *                  true-depth axis, both at once. Button: folded into the
	 *                  SELECT+START master.
	 *   gtecapture [N] -- g_dbg_gteCapture (CTR_NATIVE_GTE_CAPTURE builds):
	 *                  1=full 2=store-only(no matrix note) 0=ablated, to price
	 *                  the capture subsystem and its matrix probe separately.
	 *                  Bare token cycles 1->2->0.
	 *   strictmtx   -- toggle g_dbg_pktDepthStrictMtx: a primitive whose
	 *                  vertices resolve to two different matrix states is
	 *                  treated as a miss instead of trusting a foreign depth.
	 *   missordinal -- toggle g_dbg_pktDepthMissOrdinal: on a capture
	 *                  miss keep the emit ordinal instead of deriving depth
	 *                  from the OT bucket. Expect animated water over the HUD.
	 *   noevict     -- toggle g_dbg_gteNoEvict: a capture store may not
	 *                  overwrite a live entry owned by a different matrix.
	 *   stereo      -- toggle g_dbg_stereo (master 3D enable; the physical slider
 *                  still gates frame by frame, this just forces mono)
 *   stereowindow -- toggle window mode (default OFF per owner: pop-out is
 *                  cooler; ON = no pop-out, world starts at the screen)
 *   stereosep [N] -- full-slider disparity at infinite depth, PSX px
 *                  (default 12; negative swaps the eyes; bare resets)
 *   stereoconv [N] -- screen-plane depth, view.z units (default 1200;
 *                  bare resets)
 *   stereopop [N] -- pop-out clamp as a multiple of the at-infinity shift
 *                  (default 2; 0 pins near content to the screen, 65536 =
 *                  uncapped; bare resets). Button: SELECT+D-LEFT toggles
 *                  capped <-> uncapped.
 *   depthtest [N] -- g_dbg_depthTest, the occlusion split: 0=normal
	 *                  1=no depth test (painter's order) 2=track tests but
	 *                  does not write depth. Bare token cycles 0->1->2->0.
	 *   wide [N]    -- g_dbg_widescreen: bare toggles off<->REAL (mode 2,
	 *                  wide FOV window at 4:3 pixel scale); `wide 1` is the
	 *                  rejected anamorphic stretch. Button: folded into the
	 *                  SELECT+START master.
	 *   hudshine [N] -- g_dbg_hudShine: the juiced-wumpa HUD shine takes the
	 *                  UI band (widescreen ramp, stereo flatten, seam inset)
	 *                  although retail links it into the player's OT. Bare
	 *                  toggles, N sets 0/1. Default ON.
	 *   bilinear    -- toggle g_dbg_trackBilinear (default OFF): track-atlas
	 *                  sampler bilinear <-> nearest. Live, no rebuild.
	 *                  Button: SELECT+D-RIGHT.
	 *   alpharef N  -- punch-through cutoff 0-255 (g_dbg_trackAlphaRef, default
	 *                  1). Raising it trims bilinear's dark cutout rim; too high
	 *                  erodes thin cutout detail. No-op under nearest. Bare = 1.
	 *   padmux [N]  -- virtual multitap (default OFF -- renderer can't do
	 *                  split-screen, and off keeps VS/battle behind retail's
	 *                  own controller gate): `padmux N` drives pad N with the
	 *                  3DS buttons, 0 = off (retail single-pad bus), bare =
	 *                  cycle the driven pad.
	 *   netauto 1   -- multiplayer: this console's player presses X by itself.
	 *   ownview N   -- one player per console (include/ctr_own_view.h): draw
	 *                  only player N (1-4), full screen; 0 = split screen.
	 *                  Set it in the menus, with padmux on: the layout is
	 *                  chosen when the race loads.
	 *   vol [N]     -- output-stage gain, percent of SPU-faithful amplitude
	 *                  (retail's 0x3fff master is half digital scale, so 200
	 *                  = full scale and the default). Bare resets to default.
	 *   c3dflush [N] -- frame-end cache flush (default 0): 0 = citro3d's
	 *                  flush of the whole linear heap, 1 = only this frame's
	 *                  vertex range plus GX_CMDLIST_FLUSH. Bare token toggles.
	 *                  [ENDPROF] fend/flush price the two.
	 *   gxguard [N] -- bounded C3D_FrameBegin with stall-recovery logging
	 *                  (Rosalina-freeze hardening, default ON). Bare token
	 *                  toggles, N sets 0/1. OFF calls libctru's C3D_FrameBegin
	 *                  directly, for A/B against a suspected regression.
	 *   texwarm [N] -- load-screen texture pre-warm (default OFF): decodes every
	 *                  loaded model's textures at the level-load boundary
	 *                  instead of on the crate-intro's kart-spawn frame. Bare
	 *                  token toggles, N sets 0/1. [TEXWARM] reports pages/
	 *                  subpages/us once per level.
	 *   audiothread -- Rosalina-freeze bisect: stop and join the core-1 audio
	 *                  worker thread at runtime (one-way, no restart). The
	 *                  ndsp sink stays up; NativeAudio_StepVBlank's
	 *                  main-thread fallback keeps audio audible.
	 *   cpulimit N  -- Rosalina-freeze bisect: calls APT_SetAppCpuTimeLimit(N)
	 *                  at runtime, independent of the audio worker's own
	 *                  claim. Bare token = 0.
	 *   rosabisect  -- both of the above in order: stop the audio worker,
	 *                  then APT_SetAppCpuTimeLimit(0). One word per boot-run
	 *                  is what the dumpreq channel actually supports.
	 *   ndspoff     -- Rosalina-freeze bisect round 2: stop the audio worker
	 *                  (if running) and tear down the ndsp sink permanently
	 *                  (N3DS_NdspForceOff) -- audio stays silent for the rest
	 *                  of the run, every ndspChn.../ndspWaveBuf/ndspSetOutputMode
	 *                  call site is gated on the sink-up flag already, and a
	 *                  later XA play request cannot bring it back.
	 *   dbgoff      -- Rosalina-freeze bisect: stop emitting svcOutputDebugString.
	 *   rosafix [N] -- Rosalina-freeze display recovery experiment (default OFF).
	 *   no3d        -- Rosalina-freeze bisect: gfxSet3D(false) at runtime.
	 *   logclose    -- Rosalina-freeze bisect: fclose the SD log file (sdlog off).
	 *   speedoff    -- Rosalina-freeze bisect round 2: osSetSpeedupEnable(false)
	 *                  -- drops the New3DS 804 MHz clock-up back to O3DS speed.
	 *   rosabisect2 -- both of the above (ndspoff + speedoff). Checked BEFORE
	 *                  rosabisect above -- same "rosabisect" prefix, and
	 *                  strncmp would otherwise match the shorter word first.
	 */
	{
		const int uiReq = (s_uiReqWord[0] != '\0');

		if (uiReq)
		{
			{
				extern int g_dbg_disableSubPage;
				extern int g_dbg_forceSingleTexture;
				/* One request at a time. A word is at most 23 chars
				 * ("stereoconv 12000" is 16). */
				char word[24];
				char file[256];
				size_t got = 0;
				size_t lineLen = 0;
				const char *rest;
				int consumed = 1;

				snprintf(file, sizeof(file), "%s", s_uiReqWord);
				s_uiReqWord[0] = '\0';
				got = strlen(file);
				file[got] = '\0';

				while ((file[lineLen] != '\0') && (file[lineLen] != '\n') && (file[lineLen] != '\r'))
				{
					lineLen++;
				}
				if (lineLen > sizeof(word) - 1)
				{
					lineLen = sizeof(word) - 1;
				}
				memcpy(word, file, lineLen);
				word[lineLen] = '\0';

				rest = file + lineLen;
				while ((*rest == '\n') || (*rest == '\r') || (*rest == ' '))
				{
					rest++;
				}

				(void)rest;

				if (!consumed)
				{
					/* not consumed -- retried next poll */
				}
				else if (strncmp(word, "wide800", 7) == 0)
				{
					/* 800px wide mode: `wide800 N` sets 0 off / 1 on / 2 AUTO; bare
					 * toggles off <-> AUTO. Applied at the next frame begin. MUST be
					 * matched before the `wide` token -- shared prefix. */
					char msg[64];

					if ((word[7] == ' ') && (word[8] >= '0') && (word[8] <= '2'))
					{
						g_cfg_wide800 = word[8] - '0';
					}
					else
					{
						g_cfg_wide800 = (g_cfg_wide800 != 0) ? 0 : 2;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] wide800 request: %s", (g_cfg_wide800 == 1) ? "ON" : (g_cfg_wide800 == 2) ? "AUTO" : "off");
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "widemask", 8) == 0)
				{
					/* Strips-hunt kill switches: bit 1 = instance bbox
					 * margin, 2 = per-tri margin, 4 = sky face margin,
					 * 8 = sky extra sectors, 16 = BSP frustum corner X.
					 * `widemask N` (decimal 0-31) sets; bare resets to
					 * all-on. MUST be matched before the `wide` token --
					 * shared prefix. */
					extern int g_dbg_wideMarginMask;
					char msg[48];

					g_dbg_wideMarginMask = (word[8] == ' ') ? (atoi(&word[9]) & 0x1F) : 0x1F;
					snprintf(msg, sizeof(msg), "[CTR-3DS] wide margin mask: 0x%X", (unsigned)g_dbg_wideMarginMask);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "wide", 4) == 0)
				{
					/* Bare token toggles off<->REAL. `wide N` (0/1/2) sets a
					 * mode directly -- 1 is the rejected anamorphic stretch,
					 * kept reachable only this explicit way. */
					if (word[4] == ' ' && word[5] >= '0' && word[5] <= '2')
					{
						g_dbg_widescreen = word[5] - '0';
					}
					else
					{
						g_dbg_widescreen = (g_dbg_widescreen != 0) ? 0 : 2;
					}
					N3DS_DebugLog((g_dbg_widescreen == 2)   ? "[CTR-3DS] widescreen: REAL (wide FOV window, 4:3 pixel scale)"
					              : (g_dbg_widescreen == 1) ? "[CTR-3DS] widescreen: STRETCH (anamorphic)"
					                                        : "[CTR-3DS] widescreen: off (4:3 crop)");
				}
				else if (strncmp(word, "framesync", 9) == 0)
				{
					g_dbg_frameSync ^= 1;
					N3DS_DebugLog(g_dbg_frameSync ? "[CTR-3DS] framesync: ON (FrameBegin waits for hw vblank)"
					                              : "[CTR-3DS] framesync: OFF (begin immediately)");
				}
				else if (strncmp(word, "c3dflush", 8) == 0)
				{
					if (word[8] == ' ')
					{
						g_dbg_c3dFlush = (atoi(&word[9]) != 0) ? 1 : 0;
					}
					else
					{
						g_dbg_c3dFlush = !g_dbg_c3dFlush;
					}
					N3DS_DebugLog(g_dbg_c3dFlush ? "[CTR-3DS] c3dflush: 1 (frame vertex range + command list only)"
					                             : "[CTR-3DS] c3dflush: 0 (citro3d flushes the whole linear heap)");
				}
				else if (strncmp(word, "gxguard", 7) == 0)
				{
					/* Bounded C3D_FrameBegin + stall logging (default ON). Bare
					 * token toggles; 'gxguard N' sets 0/1. */
					if (word[7] == ' ')
					{
						g_dbg_gxGuard = (atoi(&word[8]) != 0) ? 1 : 0;
					}
					else
					{
						g_dbg_gxGuard = !g_dbg_gxGuard;
					}
					N3DS_DebugLog(g_dbg_gxGuard ? "[CTR-3DS] gxguard: ON (bounded FrameBegin + stall recovery logging)"
					                            : "[CTR-3DS] gxguard: off (raw C3D_FrameBegin, no bound)");
				}
				else if (strncmp(word, "texwarm", 7) == 0)
				{
					extern int g_dbg_texWarm;

					/* Bare token toggles; 'texwarm N' sets 0/1. State lives
					 * renderer-side (platform/native_model_texwarm.c); this
					 * file only flips the plain-scalar flag it shares. */
					if (word[7] == ' ')
					{
						g_dbg_texWarm = (atoi(&word[8]) != 0) ? 1 : 0;
					}
					else
					{
						g_dbg_texWarm = !g_dbg_texWarm;
					}
					N3DS_DebugLog(g_dbg_texWarm ? "[CTR-3DS] texwarm: ON (load-screen texture pre-warm)"
					                            : "[CTR-3DS] texwarm: off (first draw decodes cold)");
				}
				else if (strncmp(word, "audiothread", 11) == 0)
				{
					/* Rosalina-freeze bisect: stop and join the core-1 audio
					 * worker at runtime, leaving the ndsp sink up so
					 * NativeAudio_StepVBlank's main-thread fallback keeps
					 * audio audible. One-way -- the worker does not restart. */
					extern void N3DS_AudioThreadStopAndJoin(void);

					N3DS_AudioThreadStopAndJoin();
					N3DS_DebugLog("[CTR-3DS] audiothread: STOPPED (main-thread fallback)");
				}
				else if (strcmp(word, "trkraw") == 0)
				{
					extern int g_dbg_trackRawDraw;

					g_dbg_trackRawDraw = !g_dbg_trackRawDraw;
					N3DS_DebugLog(g_dbg_trackRawDraw ? "[CTR-3DS] trkraw: ON (same-state track leaves drawn directly)" : "[CTR-3DS] trkraw: OFF (every leaf through C3D_DrawElements)");
				}
				else if (strcmp(word, "kartlod") == 0)
				{
					extern int g_dbg_kartLod;
					char msg[80];

					g_dbg_kartLod = (g_dbg_kartLod + 1) % 3;
					snprintf(msg, sizeof(msg), "[CTR-3DS] kartlod: %d (0 off, 1 dynamic, 2 always)", g_dbg_kartLod);
					N3DS_DebugLog(msg);
				}
				else if (strcmp(word, "skyfast") == 0)
				{
					extern int g_dbg_skyFast;

					g_dbg_skyFast = !g_dbg_skyFast;
					N3DS_DebugLog(g_dbg_skyFast ? "[CTR-3DS] skyfast: ON (sky faces through the gate RTPT)" : "[CTR-3DS] skyfast: OFF (software GTE RTPT)");
				}
				else if (strcmp(word, "sampler") == 0)
				{
					extern int N3DS_SamplerToggle(void);

					N3DS_DebugLog(N3DS_SamplerToggle() ? "[CTR-3DS] sampler: ON ([SAMPLE] every [PERF] window)" : "[CTR-3DS] sampler: OFF");
				}
				else if (strncmp(word, "skyres", 6) == 0)
				{
					extern int g_dbg_skyResident;

					g_dbg_skyResident = (word[6] == ' ') ? (atoi(&word[7]) != 0) : !g_dbg_skyResident;
					N3DS_DebugLog(g_dbg_skyResident ? "[CTR-3DS] skyres: ON (sky dome drawn from a resident mesh)" : "[CTR-3DS] skyres: OFF (packets)");
				}
				else if (strncmp(word, "mdlres", 6) == 0)
				{
					extern int g_dbg_modelResident;

					/* Bare token toggles; 'mdlres N' sets 0/1. */
					g_dbg_modelResident = (word[6] == ' ') ? (atoi(&word[7]) != 0) : !g_dbg_modelResident;
					N3DS_DebugLog(g_dbg_modelResident ? "[CTR-3DS] mdlres: ON (models drawn from resident meshes)" : "[CTR-3DS] mdlres: OFF (captured every frame)");
				}
				else if (strncmp(word, "mdlsplit", 8) == 0)
				{
					extern int g_dbg_modelSplit;

					/* Bare token toggles; 'mdlsplit N' sets 0/1. */
					g_dbg_modelSplit = (word[8] == ' ') ? (atoi(&word[9]) != 0) : !g_dbg_modelSplit;
					N3DS_DebugLog(g_dbg_modelSplit ? "[CTR-3DS] mdlsplit: ON (karts in water and on ice from resident meshes)" : "[CTR-3DS] mdlsplit: OFF (walked)");
				}
				else if (strcmp(word, "mdlfast") == 0)
				{
					extern int g_dbg_modelFast;

					g_dbg_modelFast = !g_dbg_modelFast;
					N3DS_DebugLog(g_dbg_modelFast ? "[CTR-3DS] mdlfast: ON (gated models: camera-space accept, no projection)" : "[CTR-3DS] mdlfast: OFF (projected gate)");
				}
				else if (strcmp(word, "deepprof") == 0)
				{
					extern int g_dbg_deepProf;

					g_dbg_deepProf = !g_dbg_deepProf;
					N3DS_DebugLog(g_dbg_deepProf ? "[CTR-3DS] deepprof: ON ([INSTPROF] [GTEPROF] [PARSEPROF] sampling)" : "[CTR-3DS] deepprof: OFF");
				}
				else if (strcmp(word, "xaprefetch") == 0)
				{
					extern int g_dbg_xaPrefetch;

					g_dbg_xaPrefetch = !g_dbg_xaPrefetch;
					N3DS_DebugLog(g_dbg_xaPrefetch ? "[CTR-3DS] xaprefetch: ON (XA spans read ahead on the io thread)" : "[CTR-3DS] xaprefetch: OFF");
				}
				else if (strncmp(word, "cpulimit", 8) == 0)
				{
					/* Rosalina-freeze bisect: reassert APT_SetAppCpuTimeLimit at
					 * runtime, independent of the audio worker's own core-1
					 * claim. Bare token = 0 (release the syscore reservation). */
					const char *arg = word + 8;
					int pct = 0;
					char msg[64];
					Result rc;

					while ((*arg == ' ') || (*arg == '\t'))
					{
						arg++;
					}
					if ((*arg >= '0') && (*arg <= '9'))
					{
						pct = atoi(arg);
					}
					rc = APT_SetAppCpuTimeLimit((u32)pct);
					snprintf(msg, sizeof(msg), "[CTR-3DS] cpulimit %d: rc=0x%08lx", pct, (unsigned long)rc);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "ndspoff", 7) == 0)
				{
					/* Rosalina-freeze bisect round 2: permanently release the
					 * DSP -- N3DS_NdspForceOff stops the audio worker (if
					 * running), tears the sink down, and latches it so a
					 * later XA play request cannot reinitialize ndsp. */
					extern void N3DS_NdspForceOff(void);

					N3DS_NdspForceOff();
					N3DS_DebugLog("[CTR-3DS] ndspoff: DSP released");
				}
				else if (strncmp(word, "rosafix", 7) == 0)
				{
					g_dbg_rosaFix = (word[7] == ' ') ? ((atoi(&word[8]) != 0) ? 1 : 0) : !g_dbg_rosaFix;
					N3DS_DebugLog(g_dbg_rosaFix ? "[CTR-3DS] rosafix: ON (GPU-right re-acquire after a >2s thaw)" : "[CTR-3DS] rosafix: off");
				}
				else if (strncmp(word, "no3d", 4) == 0)
				{
					/* Rosalina-freeze bisect: drop the top screen to 2D at the
					 * gfx level (the port's stereo rendering keeps emitting both
					 * eyes; only the left is displayed). */
					gfxSet3D(false);
					N3DS_DebugLog("[CTR-3DS] no3d: gfxSet3D(false)");
				}
				else if (strncmp(word, "logclose", 8) == 0)
				{
					/* Rosalina-freeze bisect: release the SD log file this
					 * process otherwise holds open for its whole lifetime. */
					N3DS_DebugLog("[CTR-3DS] logclose: closing sdmc:/ctr3ds.log");
					N3DS_LogCloseFile();
				}
				else if (strncmp(word, "dbgoff", 6) == 0)
				{
					s_logSvcOff = 1;
					N3DS_DebugLog("[CTR-3DS] dbgoff: svcOutputDebugString silenced");
				}
				else if (strncmp(word, "speedoff", 8) == 0)
				{
					/* Rosalina-freeze bisect round 2: drop the New3DS
					 * 804MHz clock-up back to O3DS speed. */
					osSetSpeedupEnable(false);
					g_n3dsSpeedup = 0;
					N3DS_DebugLog("[CTR-3DS] speedoff: New3DS clock-up disabled");
				}
				else if (strncmp(word, "speedon", 7) == 0)
				{
					/* Undo of speedoff (debug UI "Old 3DS mode" toggle). */
					osSetSpeedupEnable(true);
					g_n3dsSpeedup = 1;
					N3DS_DebugLog("[CTR-3DS] speedon: New3DS clock-up enabled");
				}
				else if (strncmp(word, "rosabisect2", 11) == 0)
				{
					/* Both round-2 bisect legs at once: release the DSP, then
					 * drop the clock-up. Checked before the shorter
					 * "rosabisect" token above -- same prefix. */
					extern void N3DS_NdspForceOff(void);

					N3DS_NdspForceOff();
					osSetSpeedupEnable(false);
					g_n3dsSpeedup = 0;
					N3DS_DebugLog("[CTR-3DS] rosabisect2: DSP released, New3DS clock-up disabled");
				}
				else if (strncmp(word, "rosabisect", 10) == 0)
				{
					/* Both bisect legs at once, in the order that matters:
					 * release the audio worker's core-1 claim, then reassert
					 * the app CPU time limit to 0. */
					extern void N3DS_AudioThreadStopAndJoin(void);
					char msg[80];
					Result rc;

					N3DS_AudioThreadStopAndJoin();
					rc = APT_SetAppCpuTimeLimit(0);
					snprintf(msg, sizeof(msg), "[CTR-3DS] rosabisect: audiothread STOPPED, cpulimit 0 rc=0x%08lx", (unsigned long)rc);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "sdlog", 5) == 0)
				{
					g_dbg_sdLog ^= 1;
					N3DS_DebugLog(g_dbg_sdLog ? "[CTR-3DS] sdlog: ON (writing ctr3ds.log -- costs a ~2s hitch)"
					                          : "[CTR-3DS] sdlog: off (no SD writes; bottom screen still live)");
				}
				else if (strncmp(word, "syncdecode", 10) == 0)
				{
					extern int g_dbg_hwSyncDecode;

					g_dbg_hwSyncDecode ^= 1;
					N3DS_DebugLog(g_dbg_hwSyncDecode ? "[CTR-3DS] syncdecode: ON (full decode at key-on, pre-chunking behavior)"
					                                 : "[CTR-3DS] syncdecode: off (head chunk at key-on, audio thread pumps the rest)");
				}
				else if (strncmp(word, "fastpresent", 11) == 0)
				{
					g_dbg_fastPresent ^= 1;
					N3DS_DebugLog(g_dbg_fastPresent ? "[CTR-3DS] fastpresent: ON (flush bottom framebuffer only)"
					                                : "[CTR-3DS] fastpresent: off (whole-system gfxFlushBuffers)");
				}
				else if ((strncmp(word, "giveitem", 8) == 0) || (strncmp(word, "hititem", 7) == 0))
				{
					/* Player 1 gets item option N, or is hit by option N, on the
					 * next race frame (lists: include/platform/debug_items.h). */
					const int give = (word[0] == 'g');
					const char *arg = word + (give ? 8 : 7);
					char msg[64];
					int n = (*arg == ' ') ? atoi(arg + 1) : 0;

					if (give)
					{
						g_dbg_giveItem = n;
					}
					else
					{
						g_dbg_hitItem = n;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] %s %d", give ? "giveitem" : "hititem", n);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "fbblurflip", 10) == 0)
				{
					/* Clock blur texture mapping: bit 0 mirrors the copy's rows
					 * (panel x), bit 1 its columns (panel y). 'fbblurflip N'. */
					char msg[64];

					g_dbg_fbBlurFlip = (word[10] == ' ') ? (atoi(&word[11]) & 3) : 0;
					snprintf(msg, sizeof(msg), "[CTR-3DS] fbblurflip: %d", g_dbg_fbBlurFlip);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "hudlean", 7) == 0)
				{
					/* HUD left out of the frames whose bottom screen is a cached one (default ON). */
					extern int g_dbg_hudLean;

					g_dbg_hudLean = (word[7] == ' ') ? ((atoi(&word[8]) != 0) ? 1 : 0) : !g_dbg_hudLean;
					N3DS_DebugLog(g_dbg_hudLean ? "[HUDLEAN] ON (no HUD built or walked for a cached bottom frame)" : "[HUDLEAN] off");
				}
				else if (strncmp(word, "btmrate", 7) == 0)
				{
					/* #17 low-rate race HUD on the bottom screen (default ON): 'btmrate 0' draws every frame in full. */
					g_dbg_btmLowRate = (word[7] == ' ') ? ((atoi(&word[8]) != 0) ? 1 : 0) : !g_dbg_btmLowRate;
					N3DS_DebugLog(g_dbg_btmLowRate ? "[BTMRATE] ON (full bottom frame at 15 Hz, the clock every frame)" : "[BTMRATE] off (every bottom frame in full)");
				}
				else if (strncmp(word, "fbblur", 6) == 0)
				{
					/* Clock-item feedback blur from a GPU copy of the previous
					 * frame (default ON); off drops the effect as before. */
					if (word[6] == ' ')
					{
						g_dbg_fbBlur = (atoi(&word[7]) != 0) ? 1 : 0;
					}
					else
					{
						g_dbg_fbBlur = !g_dbg_fbBlur;
					}
					N3DS_DebugLog(g_dbg_fbBlur ? "[CTR-3DS] fbblur: ON (clock blur from a GPU copy of the last frame)" : "[CTR-3DS] fbblur: off (no clock blur)");
				}
				else if (strncmp(word, "fbcap", 5) == 0)
				{
					extern int g_dbg_fbCapture;

					g_dbg_fbCapture ^= 1;
					N3DS_DebugLog(g_dbg_fbCapture ? "[CTR-3DS] fbcap: ON (display-region draws sample the capture region)"
					                              : "[CTR-3DS] fbcap: off (mirror+decode path)");
				}
				else if (strncmp(word, "subpage", 7) == 0)
				{
					void NativeRenderer3DS_DebugInvalidateCaches(void);

					g_dbg_disableSubPage ^= 1;
					/* Both tiers share physical cells while the diagnostic
					 * bound is widened -- drop all cached decodes so neither
					 * regime serves the other's overwrites. */
					NativeRenderer3DS_DebugInvalidateCaches();
					N3DS_DebugLog(g_dbg_disableSubPage ? "[CTR-3DS] sub-page tier: DISABLED (full-page only)" : "[CTR-3DS] sub-page tier: enabled");
				}
				else if (strncmp(word, "single", 6) == 0)
				{
					g_dbg_forceSingleTexture ^= 1;
					N3DS_DebugLog(g_dbg_forceSingleTexture ? "[CTR-3DS] force single texture: ON" : "[CTR-3DS] force single texture: off");
				}
				else if (strncmp(word, "textureless", 11) == 0)
				{
					g_dbg_texturelessMode ^= 1;
					N3DS_DebugLog(g_dbg_texturelessMode ? "[CTR-3DS] textureless mode: 1" : "[CTR-3DS] textureless mode: 0");
				}
				else if (strncmp(word, "triscopes", 9) == 0)
				{
					extern int g_dbg_perfTriScopes;

					g_dbg_perfTriScopes ^= 1;
					N3DS_DebugLog(g_dbg_perfTriScopes ? "[CTR-3DS] per-tri perf scopes: ON (syscall tax ~10k/frame)"
					                                  : "[CTR-3DS] per-tri perf scopes: off");
				}
				else if (strncmp(word, "drawmerge", 9) == 0)
				{
					extern int g_dbg_drawMerge;

					/* Latched at BeginScene, so the flip lands on the next
					 * frame boundary -- never mid-frame. */
					g_dbg_drawMerge ^= 1;
					N3DS_DebugLog(g_dbg_drawMerge ? "[CTR-3DS] draw merge: ON (deferred bins + segment replay)"
					                              : "[CTR-3DS] draw merge: off (immediate runs)");
				}
#if defined(CTR_NATIVE_LOD_BIAS) && CTR_NATIVE_LOD_BIAS
				else if (strncmp(word, "lodgeo", 6) == 0 || strncmp(word, "lodtex", 6) == 0)
				{
					/* Track detail ('lodgeo') and texture detail ('lodtex') as a
					 * percentage of retail switch distance -- lower means detail
					 * drops nearer the camera and the OT walk is handed fewer
					 * prims. 'lodgeo 50' sets a value; bare 'lodgeo' steps the
					 * A/B ladder. Read once per frame when RenderAllLevelGeometry
					 * seeds its thresholds, so a change lands on a frame boundary
					 * and never mid-walk. */
					extern int g_ctrLodGeoScale;
					extern int g_ctrLodTexScale;
					extern int CTR_LodBias_Clamp(int percent);
					extern int CTR_LodBias_Step(int percent);
					int isGeo = (word[3] == 'g');
					int *scale = isGeo ? &g_ctrLodGeoScale : &g_ctrLodTexScale;
					char msg[48];

					*scale = (word[6] == ' ') ? CTR_LodBias_Clamp(atoi(&word[7])) : CTR_LodBias_Step(*scale);
					snprintf(msg, sizeof(msg), "[CTR-3DS] %s LOD scale: %d%%", isGeo ? "level" : "texture", *scale);
					N3DS_DebugLog(msg);
				}
#endif
				else if (strncmp(word, "renderthread", 12) == 0)
				{
					extern int g_dbg_renderThread;

					/* Checked at post time on the game thread; the OFF
					 * transition fences the worker before the first direct
					 * call (NativeRenderQueue_Route), so the flip is safe
					 * mid-race. This is the feature's A/B instrument. */
					g_dbg_renderThread ^= 1;
					N3DS_DebugLog(g_dbg_renderThread ? "[CTR-3DS] render worker routing: ON"
					                                 : "[CTR-3DS] render worker routing: OFF (sync on main thread)");
				}
#if defined(CTR_NATIVE_TRACK_RENDERER) && CTR_NATIVE_TRACK_RENDERER
				else if (strncmp(word, "bilinear", 8) == 0)
				{
					/* Same live filter flip as the SELECT+D-RIGHT chord. */
					g_dbg_trackBilinear ^= 1;
					N3DS_TrackAtlas_ApplyFilter();
					N3DS_DebugLog(g_dbg_trackBilinear ? "[CTR-3DS] track filter: BILINEAR" : "[CTR-3DS] track filter: nearest");
				}
				else if (strncmp(word, "alpharef", 8) == 0)
				{
					/* Punch-through cutoff (0-255), the bilinear-rim dial. Set
					 * once at init, so re-assert C3D_AlphaTest here to make the
					 * new reference land live. Bare token resets to 1. */
					const char *arg = word + 8;
					int ref = 1;

					while ((*arg == ' ') || (*arg == '\t'))
					{
						arg++;
					}
					if ((*arg >= '0') && (*arg <= '9'))
					{
						ref = atoi(arg);
						if (ref < 0)
						{
							ref = 0;
						}
						if (ref > 255)
						{
							ref = 255;
						}
					}
					g_dbg_trackAlphaRef = ref;
					C3D_AlphaTest(true, GPU_GEQUAL, g_dbg_trackAlphaRef);
					{
						char msg[64];
						snprintf(msg, sizeof(msg), "[CTR-3DS] alpha cutoff: %d/255 (1 = retail; higher trims bilinear rim)", g_dbg_trackAlphaRef);
						N3DS_DebugLog(msg);
					}
				}
#endif
#ifdef CTR_NATIVE_DIRECT_EMIT
				else if (strncmp(word, "directemit", 10) == 0)
				{
					extern int g_dbg_directEmit;

					/* Both legs produce byte-identical bins, so unlike
					 * 'drawmerge' this needs no BeginScene latch -- see
					 * native_direct_emit.c. */
					g_dbg_directEmit ^= 1;
					N3DS_DebugLog(g_dbg_directEmit ? "[CTR-3DS] direct emit: ON" : "[CTR-3DS] direct emit: OFF");
				}
				else if (strncmp(word, "g4fast", 6) == 0)
				{
					extern int g_dbg_g4Fast;

					/* Same bins as the generic walker (native_direct_emit.c). */
					g_dbg_g4Fast ^= 1;
					N3DS_DebugLog(g_dbg_g4Fast ? "[CTR-3DS] flag quad fast path: ON" : "[CTR-3DS] flag quad fast path: off");
				}
				else if (strncmp(word, "g4check", 7) == 0)
				{
					extern int g_dbg_g4Check;

					/* Emits every 8th flag quad both ways and compares ([G4CHECK]). */
					g_dbg_g4Check ^= 1;
					N3DS_DebugLog(g_dbg_g4Check ? "[CTR-3DS] flag quad check: ON" : "[CTR-3DS] flag quad check: off");
				}
				else if (strncmp(word, "starfast", 8) == 0)
				{
					/* The kept star table and the walk's star run (RenderStars.c). */
					extern int g_dbg_starFast;

					g_dbg_starFast ^= 1;
					N3DS_DebugLog(g_dbg_starFast ? "[CTR-3DS] fast stars: ON" : "[CTR-3DS] fast stars: off");
				}
				else if (strncmp(word, "linerun", 7) == 0)
				{
					/* The walk's LINE_G2 run and the renderer's blended
					 * untextured loop (NativeGpu_LineRun, native_gpu.c). */
					extern int g_dbg_lineRun;

					g_dbg_lineRun ^= 1;
					N3DS_DebugLog(g_dbg_lineRun ? "[CTR-3DS] line runs: ON" : "[CTR-3DS] line runs: off");
				}
				else if (strncmp(word, "g4run", 5) == 0)
				{
					extern int g_dbg_g4Run;

					/* Both legs emit the same bins (native_direct_emit.c). */
					g_dbg_g4Run ^= 1;
					N3DS_DebugLog(g_dbg_g4Run ? "[CTR-3DS] POLY_G4 run fast path: ON" : "[CTR-3DS] POLY_G4 run fast path: off (one node per walk iteration)");
				}
#endif
				else if (strncmp(word, "resolvememo", 11) == 0)
				{
					extern int g_dbg_resolveMemo;

					g_dbg_resolveMemo ^= 1;
					N3DS_DebugLog(g_dbg_resolveMemo ? "[CTR-3DS] resolve memo: ON" : "[CTR-3DS] resolve memo: OFF");
				}
				else if (strncmp(word, "hudlanes", 8) == 0)
				{
					extern int g_dbg_hudLanes;

					/* "hudlanes [0|1]": HUD pieces that do not touch share draws (N3DS_LaneAdd). */
					g_dbg_hudLanes = (word[8] == ' ') ? (atoi(&word[9]) != 0) : !g_dbg_hudLanes;
					N3DS_DebugLog(g_dbg_hudLanes ? "[CTR-3DS] hudlanes: ON (HUD pieces that do not touch share draws)" : "[CTR-3DS] hudlanes: OFF");
				}
				else if (strncmp(word, "hudmdl", 6) == 0)
				{
					extern int g_dbg_hudMdl, g_dbg_hudMdlHits, g_dbg_hudMdlStores, g_dbg_hudMdlWrong;
					char hudLine[128];

					/* "hudmdl [0|1|2]": the packets of the HUD's fruit and rank number kept per picture; 2 = and check them. */
					if (word[6] == ' ')
					{
						g_dbg_hudMdl = atoi(&word[7]);
					}
					snprintf(hudLine, sizeof(hudLine), "[CTR-3DS] hudmdl: %d hits=%d stores=%d wrong=%d", g_dbg_hudMdl, g_dbg_hudMdlHits, g_dbg_hudMdlStores, g_dbg_hudMdlWrong);
					N3DS_DebugLog(hudLine);
					g_dbg_hudMdlHits = g_dbg_hudMdlStores = g_dbg_hudMdlWrong = 0;
				}
				else if (strncmp(word, "hudmemo", 7) == 0)
				{
					extern int g_dbg_hudMemo;

					/* "hudmemo [0|1|2]": HUD nodes that did not change reuse last frame's vertices; 2 = and check them. */
					g_dbg_hudMemo = (word[7] == ' ') ? atoi(&word[8]) : !g_dbg_hudMemo;
					N3DS_DebugLog(g_dbg_hudMemo ? "[CTR-3DS] hudmemo: ON (unchanged HUD nodes reuse their vertices)" : "[CTR-3DS] hudmemo: OFF");
				}
				else if (strncmp(word, "huddirect", 9) == 0)
				{
					extern int g_dbg_hudDirect;

					g_dbg_hudDirect = (word[9] == ' ') ? (atoi(&word[10]) != 0) : !g_dbg_hudDirect;
					N3DS_DebugLog(g_dbg_hudDirect ? "[CTR-3DS] huddirect: ON (bottom HUD and map straight to their vertex lists)" : "[CTR-3DS] huddirect: OFF");
				}
				else if (strncmp(word, "fxdirect", 8) == 0)
				{
					extern int g_dbg_fxDirect;

					g_dbg_fxDirect = (word[8] == ' ') ? (atoi(&word[9]) != 0) : !g_dbg_fxDirect;
					N3DS_DebugLog(g_dbg_fxDirect ? "[CTR-3DS] fxdirect: ON (the 3D view's effects straight to their vertex lists)" : "[CTR-3DS] fxdirect: OFF");
				}
				else if (strncmp(word, "skippass", 8) == 0)
				{
					extern int g_dbg_skipEmptyPass;

					g_dbg_skipEmptyPass = (word[8] == ' ') ? (atoi(&word[9]) != 0) : !g_dbg_skipEmptyPass;
					N3DS_DebugLog(g_dbg_skipEmptyPass ? "[CTR-3DS] skippass: ON (no triangles for an empty semi-transparency pass)" : "[CTR-3DS] skippass: OFF");
				}
				else if (strncmp(word, "smokedefer", 10) == 0)
				{
					extern int g_dbg_smokeDefer;

					/* Driver-local exhaust smoke redrawn after the model
					 * pass (over its own kart, retail's painter's order) vs the old
					 * in-merge draw where the body paints over it. */
					g_dbg_smokeDefer ^= 1;
					N3DS_DebugLog(g_dbg_smokeDefer ? "[CTR-3DS] deferred smoke: ON (over own kart)"
					                               : "[CTR-3DS] deferred smoke: off (in-merge, old look)");
				}
				else if (strncmp(word, "stpass1", 7) == 0)
				{
					extern int g_dbg_stPass1;

					/* Minimap-box probe, native_gpu.c DrawSplit: skip the
					 * blending-off opaque-body pass of two-pass semi-trans draws. */
					g_dbg_stPass1 ^= 1;
					N3DS_DebugLog(g_dbg_stPass1 ? "[CTR-3DS] semi-trans pass 1: ON" : "[CTR-3DS] semi-trans pass 1: SKIPPED");
				}
				else if (strncmp(word, "stpass2", 7) == 0)
				{
					extern int g_dbg_stPass2;

					/* Minimap-box probe: skip the blended STP-texel pass. */
					g_dbg_stPass2 ^= 1;
					N3DS_DebugLog(g_dbg_stPass2 ? "[CTR-3DS] semi-trans pass 2: ON" : "[CTR-3DS] semi-trans pass 2: SKIPPED");
				}
#ifdef CTR_NATIVE_TRACK_RENDERER
				else if (strncmp(word, "weld", 4) == 0)
				{
					extern int g_dbg_trackWeld;

					/* Track-mesh T-junction weld. Read only during a level mesh
					 * build, so this has to be set before the level loads. */
					g_dbg_trackWeld ^= 1;
					N3DS_DebugLog(g_dbg_trackWeld ? "[CTR-3DS] track weld: ON (next level load)" : "[CTR-3DS] track weld: OFF (next level load)");
				}
#endif
				else if (strncmp(word, "skyfar", 6) == 0)
				{
					extern int g_dbg_skyFar;

					/* Pin the skybox to the far depth plane so translucent
					 * track geometry (the waterfalls) wins the depth test against it,
					 * vs the old OT-bucket fallback the sky punched through with. */
					g_dbg_skyFar ^= 1;
					N3DS_DebugLog(g_dbg_skyFar ? "[CTR-3DS] sky far-pin: ON (waterfalls over sky)"
					                           : "[CTR-3DS] sky far-pin: off (old bucket depth)");
				}
				else if (strncmp(word, "skyfirst", 8) == 0)
				{
					extern int g_dbg_skyFirst;

					/* Draw the skybox BEFORE the track pass (its own vertex
					 * accumulator) so the depth-less translucent waterfall paints
					 * over it. OFF routes the sky back into the opaque merge bins,
					 * which flush after the track = the punch-through. */
					g_dbg_skyFirst ^= 1;
					N3DS_DebugLog(g_dbg_skyFirst ? "[CTR-3DS] sky-first: ON (sky under waterfalls)"
					                             : "[CTR-3DS] sky-first: off (sky in merge, punches through)");
				}
				else if (strncmp(word, "backdropdbg", 11) == 0)
				{
					extern int g_dbg_backdropDump;

					g_dbg_backdropDump = 1;
					N3DS_DebugLog("[CTR-3DS] backdrop: one-shot drain dump armed");
				}
				else if (strncmp(word, "backdrop", 8) == 0)
				{
					extern int g_dbg_backdrop;

					/* s46 clearColor backdrop fill A/B (native_renderer_3ds.c). */
					g_dbg_backdrop ^= 1;
					N3DS_DebugLog(g_dbg_backdrop ? "[CTR-3DS] backdrop: ON (clearColor fill under the sky pass)"
					                             : "[CTR-3DS] backdrop: off (pre-s46 frame, fills ignored)");
				}
				else if (strncmp(word, "padmux", 6) == 0)
				{
					/* Virtual multitap (native_input.c): all four pads report
					 * connected so VS/battle player counts open up; the 3DS
					 * buttons drive one selectable pad. `padmux 0` = off
					 * (retail single-pad bus), `padmux N` = drive pad N, bare
					 * = cycle the driven pad. */
					extern int Platform_InputDebugPadMux(int op);
					const char *arg = word + 6;
					int op = -1;
					int state;
					char msg[80];

					while ((*arg == ' ') || (*arg == '\t'))
					{
						arg++;
					}
					if ((*arg >= '0') && (*arg <= '9'))
					{
						op = atoi(arg);
					}
					state = Platform_InputDebugPadMux(op);
					if (state == 0)
					{
						N3DS_DebugLog("[CTR-3DS] padmux: OFF (retail single-pad bus)");
					}
					else
					{
						snprintf(msg, sizeof(msg), "[CTR-3DS] padmux: 4 pads connected, driving pad %d", state);
						N3DS_DebugLog(msg);
					}
				}
				else if (strncmp(word, "netauto", 7) == 0)
				{
					/* Multiplayer: this console's player drives itself. */
					extern int g_netAutoPad;

					g_netAutoPad = atoi(word + 7);
				}
				else if (strncmp(word, "ownview", 7) == 0)
				{
					/* One player per console: which player this one draws. */
					extern int g_ownView;
					const char *arg = word + 7;
					char msg[80];
					int player;

					while ((*arg == ' ') || (*arg == '\t'))
					{
						arg++;
					}
					player = atoi(arg);
					g_ownView = ((player >= 1) && (player <= 4)) ? (player - 1) : -1;
					snprintf(msg, sizeof(msg), "[CTR-3DS] ownview: %d (0 = split screen)", g_ownView + 1);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "vol", 3) == 0)
				{
					/* Output-stage gain (n3ds_audio_thread.c): applied at the
					 * ndsp mix pokes only, so the mixer -- and PC byte-identity
					 * -- is untouched. 'vol N' sets percent of SPU-faithful
					 * amplitude; bare resets to the 200 default. */
					extern int N3DS_AudioSetOutputGainPercent(int percent);
					const char *arg = word + 3;
					int pct = -1;
					char msg[64];

					while ((*arg == ' ') || (*arg == '\t'))
					{
						arg++;
					}
					if ((*arg >= '0') && (*arg <= '9'))
					{
						pct = atoi(arg);
					}
					pct = N3DS_AudioSetOutputGainPercent(pct);
					snprintf(msg, sizeof(msg), "[CTR-3DS] output gain: %d%% (100 = SPU-faithful)", pct);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "aggsize", 7) == 0)
				{
					/* XA sink aggregate handoff target (n3ds_audio_thread.c): the
					 * A/B lever for the XA-pop hunt. 'aggsize 1' hands every parcel
					 * to the DSP immediately (no gaps, max resampler seams);
					 * 'aggsize 8' is the aggregating default (fewest seams, but the
					 * DSP can run dry between handoffs). Bare resets to default. */
					extern int N3DS_AudioSetAggTarget(int parcels);
					const char *arg = word + 7;
					int n = -1;
					char msg[80];

					while ((*arg == ' ') || (*arg == '\t'))
					{
						arg++;
					}
					if ((*arg >= '0') && (*arg <= '9'))
					{
						n = atoi(arg);
					}
					n = N3DS_AudioSetAggTarget(n);
					snprintf(msg, sizeof(msg), "[CTR-3DS] xa sink aggsize: %d parcel(s) per handoff", n);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "uiorder", 7) == 0)
				{
					extern int g_dbg_uiOrder;

					/* UI off the depth test. ON routes every UI-band prim out
					 * of the state bins into one ordered list drawn last, in
					 * submission order, with all UI pinned to a single depth stamp
					 * -- painter's order, which is what retail does. OFF restores
					 * the per-ordinal band stamps and leaves UI in the bins, i.e.
					 * the old behaviour (256-prim budget, glyph/panel ties resolved
					 * by whichever state bin each landed in). Both halves move
					 * together; they are only correct as a pair. */
					g_dbg_uiOrder ^= 1;
					N3DS_DebugLog(g_dbg_uiOrder ? "[CTR-3DS] ui-order: ON (UI in submission order, off the depth test)"
					                            : "[CTR-3DS] ui-order: off (UI in merge bins, depth-ordered)");
				}
				else if (strncmp(word, "uipin", 5) == 0)
				{
					extern int g_dbg_uiPin;

					/* BISECT (temporary): splits the pin half off the routing
					 * half so a defect can be attributed to one of them. OFF keeps
					 * the ordered pass but restores per-ordinal UI stamps. Not a
					 * supported configuration -- diagnostic only. */
					g_dbg_uiPin ^= 1;
					N3DS_DebugLog(g_dbg_uiPin ? "[CTR-3DS] ui-pin: ON (all UI at one stamp)"
					                          : "[CTR-3DS] ui-pin: off (per-ordinal UI stamps, ordered pass still on)");
				}
				else if (strncmp(word, "uilast", 6) == 0)
				{
					extern int g_dbg_uiLast;

					/* BISECT (temporary): WHERE the ordered UI pass runs. OFF
					 * moves it back to the old post-merge slot, which separates
					 * "content never drawn" from "content painted over by UI drawn
					 * last". Diagnostic only. */
					g_dbg_uiLast ^= 1;
					N3DS_DebugLog(g_dbg_uiLast ? "[CTR-3DS] ui-last: ON (UI pass draws last of all)"
					                           : "[CTR-3DS] ui-last: off (UI pass draws right after the merge barrier)");
				}
				else if (strncmp(word, "stats", 5) == 0)
				{
					extern int g_dbg_statsConsole;

					/* Bottom-console visibility (release default OFF): the
					 * stats drip and Platform_Log's stdout echo both paint
					 * again while ON. Log/SD/netload sinks are unaffected
					 * either way. */
					g_dbg_statsConsole ^= 1;
					N3DS_DebugLog(g_dbg_statsConsole ? "[CTR-3DS] stats console: ON (bottom panel shows stats + log echo)"
					                                 : "[CTR-3DS] stats console: off (bottom panel quiet outside the map)");
				}
				else if (strncmp(word, "mdldump", 7) == 0)
				{
					extern int g_dbg_mdlDump;

					g_dbg_mdlDump = 1; /* next model draw: [MDLDUMP] lines, every instance and triangle */
					N3DS_DebugLog("[CTR-3DS] mdldump: armed (next frame's model path)");
				}
				else if (strncmp(word, "depthtint", 9) == 0)
				{
					g_dbg_depthTint ^= 1;
					N3DS_DebugLog(g_dbg_depthTint ? "[CTR-3DS] depthtint: ON (bright blue near, dark far)" : "[CTR-3DS] depthtint: off");
				}
				else if (strncmp(word, "btmmap", 6) == 0)
				{
					extern int g_dbg_btmMap;

					/* Bottom-screen minimap. ON restamps the in-race map block
					 * one below the UI pin and replays it on the bottom render
					 * target, magnified; the debug console yields the panel
					 * while the map is live. OFF leaves every stamp at the pin
					 * and the map draws on the top screen exactly as before --
					 * and the console (stats block) gets the panel back. */
					g_dbg_btmMap ^= 1;
					N3DS_DebugLog(g_dbg_btmMap ? "[CTR-3DS] btmmap: ON (minimap on the bottom screen)"
					                           : "[CTR-3DS] btmmap: off (minimap on the top screen, console restored)");
				}
				else if (strncmp(word, "mapboth", 7) == 0)
				{
					extern int g_dbg_mapBoth;
					const char *arg = word + 7;

					/* Map-mode top copy: with the speedo toggled off (or in
					 * 3P), the map draws on BOTH screens -- retail position on
					 * top, magnified on the bottom. OFF = move-only routing
					 * (bottom screen only), today's behaviour. Speedo mode is
					 * never affected: its map block only exists because of
					 * the route override and stays off the top screen.
					 * 'mapboth 0/1' sets, bare 'mapboth' toggles. */
					while ((*arg == ' ') || (*arg == '\t'))
					{
						arg++;
					}
					if ((*arg >= '0') && (*arg <= '9'))
					{
						/* 2 = diagnostic: copy WITHOUT the retailTop mode
						 * signal (also copies in speedo mode). */
						g_dbg_mapBoth = atoi(arg);
					}
					else
					{
						g_dbg_mapBoth = !g_dbg_mapBoth;
					}
					{
						char msg[96];

						snprintf(msg, sizeof(msg), "[CTR-3DS] mapboth: %d %s", g_dbg_mapBoth,
						         g_dbg_mapBoth ? "(map mode draws the map on both screens)" : "(map mode leaves the map bottom-only)");
						N3DS_DebugLog(msg);
					}
				}
				else if (strncmp(word, "amnesia", 7) == 0)
				{
#ifdef CTR_NATIVE_OTWALK_PROFILE
					extern int g_dbg_amnesia;

					/* Cache-collapse probe: arms the [AMNESIA] episode logger
					 * in the OT-walk fold (profile builds only). */
					g_dbg_amnesia ^= 1;
					N3DS_DebugLog(g_dbg_amnesia ? "[CTR-3DS] amnesia probe: ON ([AMNESIA] episodes to the instrument log)"
					                            : "[CTR-3DS] amnesia probe: off");
#else
					N3DS_DebugLog("[CTR-3DS] amnesia probe: not in this build (needs CTR_NATIVE_OTWALK_PROFILE)");
#endif
				}
				else if (strncmp(word, "uipop", 5) == 0)
				{
					/* How far UI pops out of the screen, in whole panel pixels per
					 * eye at the full slider. 0 = the old flat-at-screen-plane
					 * behaviour. 'uipop N' sets it directly -- a comfort value only
					 * its owner's eyes can judge, so it is dialled at runtime on
					 * hardware rather than rebuilt. Only visible with the 3D slider
					 * up; identically 0 in mono by construction. */
					const char *arg = word + 5;

					while ((*arg == ' ') || (*arg == '\t'))
					{
						arg++;
					}
					if ((*arg >= '0') && (*arg <= '9'))
					{
						g_dbg_uiPopPx = atoi(arg);
						if (g_dbg_uiPopPx > 12)
						{
							g_dbg_uiPopPx = 12;
						}
					}
					{
						char msg[96];

						snprintf(msg, sizeof(msg), "[CTR-3DS] ui pop-out: %d px per eye at full slider", g_dbg_uiPopPx);
						N3DS_DebugLog(msg);
					}
				}
				else if (strncmp(word, "uidump", 6) == 0)
				{
					extern int g_dbg_uiDump;

					/* Bisect instrument: one-shot dump of the ordered UI list's
					 * contents on the next frame. Needs the SD log on. */
					g_dbg_uiDump = 1;
					N3DS_DebugLog("[CTR-3DS] ui-dump: armed (next frame)");
				}
				else if (strncmp(word, "rainscale", 9) == 0)
				{
					/* Rain-density dial (RenderWeather): 'rainscale N' scales the
					 * per-frame rain particle count to N percent of full retail
					 * density; bare or out-of-range resets to 100. A confirmation
					 * instrument for the Tiger-Temple rain cost -- 'rainscale 0'
					 * is rain OFF, so a pre-launch A/B proves whether the rain is
					 * the shortfall. Thinning the rain is NOT the intended fix; a
					 * batched native rain path that keeps full density is. */
					extern int N3DS_WeatherSetRainScale(int pct);
					const char *arg = word + 9;
					int pct = -1;
					char msg[80];

					while ((*arg == ' ') || (*arg == '\t'))
					{
						arg++;
					}
					if ((*arg >= '0') && (*arg <= '9'))
					{
						pct = atoi(arg);
					}
					pct = N3DS_WeatherSetRainScale(pct);
					snprintf(msg, sizeof(msg), "[CTR-3DS] rain density: %d%% (0 = rain off, 100 = full)", pct);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "spikes", 6) == 0)
				{
					/* Spike catcher (native_perf.c): flush the buffered
					 * dropped-frame records to sdmc:/ctr_spikes.log now. The ring
					 * also auto-flushes on every level change, so a race's spikes
					 * land when you return to the menu -- this is just the manual
					 * grab (e.g. from a pause) with the SD log OFF. */
					extern void NativePerf_DumpSpikesNow(void);

					NativePerf_DumpSpikesNow();
					N3DS_DebugLog("[CTR-3DS] spike catcher: buffer flushed to sdmc:/ctr_spikes.log");
				}
#ifdef CTR_NATIVE_TRACK_RENDERER
				else if (strncmp(word, "bfcull", 6) == 0)
				{
					extern int g_dbg_bfCull;

					/* Perf/parity experiment: track-scoped backface culling.
					 * 'bfcull N' sets 0=off / 1=cull-back / 2=cull-front directly
					 * -- deterministic for a PRE-LAUNCH dumpreq on hardware, where
					 * the SD can't be written mid-race; bare 'bfcull' cycles for a
					 * quick Azahar A/B. Watch for holes in the track (winding
					 * inconsistent = unsafe) vs the second waterfall vanishing
					 * cleanly + fps rising. Rationale in N3DS_TrackDraw_Begin. */
					if ((word[6] == ' ') && (word[7] >= '0') && (word[7] <= '2'))
					{
						g_dbg_bfCull = word[7] - '0';
					}
					else
					{
						g_dbg_bfCull = (g_dbg_bfCull + 1) % 3;
					}
					N3DS_DebugLog(g_dbg_bfCull == 0   ? "[CTR-3DS] backface cull (track): OFF (draw all faces)"
					              : g_dbg_bfCull == 1 ? "[CTR-3DS] backface cull (track): BACK faces culled"
					                                  : "[CTR-3DS] backface cull (track): FRONT faces culled");
				}
#endif
				else if (strncmp(word, "fbtest", 6) == 0)
				{
					extern int g_dbg_skipFbTriTest;

					/* Ablate resolve's per-triangle fb-mirror
					 * overlap test. ON = pause/wipe freeze frames may be
					 * stale; instrument only, see the declaration comment. */
					g_dbg_skipFbTriTest ^= 1;
					N3DS_DebugLog(g_dbg_skipFbTriTest ? "[CTR-3DS] fb tri test: SKIPPED (freeze frames may be stale)" : "[CTR-3DS] fb tri test: on");
				}
				else if (strncmp(word, "otz", 3) == 0)
				{
					extern int g_dbg_otzWiden;

					/* Track-renderer rung 1 v2: RECORD-ONLY bucket->ordinal
					 * table (stamps untouched; v1's restamp was falsified by
					 * its own [OTZ] line). [OTZ2] validation line while on. */
					g_dbg_otzWiden ^= 1;
					N3DS_DebugLog(g_dbg_otzWiden ? "[CTR-3DS] otz table: RECORDING (stamps unchanged)" : "[CTR-3DS] otz table: off");
				}
				else if (strncmp(word, "atlasview", 9) == 0)
				{
					extern int g_dbg_atlasView;
					char msg[48];

					/* 'atlasview N' selects atlas N directly; bare
					 * 'atlasview' cycles off -> 0 -> 1 -> ... -> off. */
					if (word[9] == ' ')
					{
						g_dbg_atlasView = atoi(&word[10]) + 1;
					}
					else
					{
						g_dbg_atlasView = (g_dbg_atlasView + 1) % (s_atlasCount + 1);
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] atlas view: %d", g_dbg_atlasView - 1);
					N3DS_DebugLog(g_dbg_atlasView ? msg : "[CTR-3DS] atlas view: off");
				}
				else if (strncmp(word, "verbose", 7) == 0)
				{
					extern int g_dbg_statsVerbose;

					g_dbg_statsVerbose ^= 1;
					N3DS_DebugLog(g_dbg_statsVerbose ? "[CTR-3DS] stats: VERBOSE" : "[CTR-3DS] stats: quiet");
				}
				else if (strncmp(word, "pktbias", 7) == 0)
				{
					extern int g_dbg_pktDepthBias;
					char msg[64];

					/* 'pktbias N' sets an exact value (view.z units nearer);
					 * bare 'pktbias' steps the same preset ladder the hardware
					 * chord uses, so the two controls can't disagree. */
					if (word[7] == ' ')
					{
						g_dbg_pktDepthBias = atoi(&word[8]);
					}
					else
					{
						g_dbg_pktDepthBias = N3DS_NextPktBias(g_dbg_pktDepthBias);
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] packet depth bias: %d (units nearer)", g_dbg_pktDepthBias);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "decalbias", 9) == 0)
				{
					extern int g_dbg_decalNearBias;
					char msg[80];

					/* 'decalbias N': ground-decal (shadow/skid/tire/particle)
					 * nearer bias in view.z units, applied at the capture store
					 * inside the fixed-shift bracket (native_gte_capture.c). Bare
					 * 'decalbias' toggles 0 <-> 32 for a one-token A/B. */
					if (word[9] == ' ')
					{
						g_dbg_decalNearBias = atoi(&word[10]);
					}
					else
					{
						g_dbg_decalNearBias = g_dbg_decalNearBias ? 0 : 32;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] ground-decal nearer bias: %d view.z units", g_dbg_decalNearBias);
					N3DS_DebugLog(msg);
				}
#ifdef CTR_NATIVE_TRACK_RENDERER
				else if (strncmp(word, "trkchk", 6) == 0)
				{
					/* s32: runs BOTH depth formulas -- the integer one this
					 * project has been validating, and the composed-row float24
					 * one the GPU actually runs -- against retail's GTE for the
					 * same vertex. Taxed (three calls per retail track triangle),
					 * so it is a toggle, not a default. Read [TRKDEPTHCHK] and
					 * [TRKDEPTHSH] together; the gap between them is the point. */
					extern int g_dbg_trackDepthCheck;

					g_dbg_trackDepthCheck ^= 1;
					N3DS_DebugLog(g_dbg_trackDepthCheck ? "[CTR-3DS] track depth check: ON (integer + shader arms)"
					                                    : "[CTR-3DS] track depth check: off");
				}
#endif
				else if (strncmp(word, "nofx", 4) == 0)
				{
					extern int g_dbg_noFx;

					g_dbg_noFx ^= 1;
					N3DS_DebugLog(g_dbg_noFx ? "[CTR-3DS] blended packet effects: DROPPED (judging aid)"
					                         : "[CTR-3DS] blended packet effects: drawn");
				}
				else if (strncmp(word, "fxdepth", 7) == 0)
				{
					extern int g_dbg_fxNoDepthWrite;

					g_dbg_fxNoDepthWrite ^= 1;
					N3DS_DebugLog(g_dbg_fxNoDepthWrite ? "[CTR-3DS] blended packets: depth TEST only (default, matches model/track)"
					                                   : "[CTR-3DS] blended packets: also WRITE depth (old behaviour)");
				}
#ifdef CTR_NATIVE_TRACK_RENDERER
				else if (strncmp(word, "trknear", 7) == 0)
				{
					/* s32: [TRKNEAR] walks OUR OWN resident mesh and reports its
					 * viewZ range. [TRKDEPTHCHK] cannot answer this -- it only
					 * ever sees vertices RETAIL projects, which is a different
					 * (and possibly much farther) set than the mesh the track
					 * shader actually draws. Read [TRKNEAR] viewZ against
					 * [PKTDEPTHSZ] mdlSz: that pair is the kart's distance and
					 * the road's distance, from the two things that really draw. */
					extern int g_dbg_trackNearCensus;

					g_dbg_trackNearCensus ^= 1;
					N3DS_DebugLog(g_dbg_trackNearCensus ? "[CTR-3DS] track near census: ON" : "[CTR-3DS] track near census: off");
				}
#endif
				else if (strncmp(word, "trackafter", 10) == 0)
				{
					extern int g_dbg_trackAfterMerge;

					g_dbg_trackAfterMerge ^= 1;
					N3DS_DebugLog(g_dbg_trackAfterMerge ? "[CTR-3DS] track draw: AFTER merge flush" : "[CTR-3DS] track draw: before merge flush (default)");
				}
				/* Stereo tokens. ORDER MATTERS within this family: "stereo" is
				 * a prefix of all the others, so the longer tokens must be
				 * tested first or `stereosep 8` would just flip the master
				 * toggle. */
				else if (strncmp(word, "stereowindow", 12) == 0)
				{
					g_dbg_stereoWindow ^= 1;
					N3DS_DebugLog(g_dbg_stereoWindow ? "[CTR-3DS] stereo window mode: ON (world scenes start at the screen, no pop-out)"
					                                 : "[CTR-3DS] stereo window mode: off (world scenes pop out too, clamped)");
				}
				else if (strncmp(word, "stereoworldconv", 15) == 0)
				{
					char msg[72];

					/* 'stereoworldconv N': the screen-plane depth of world scenes in
					 * window mode; nearer content pins to the screen. Bare token resets. */
					if (word[15] == ' ')
					{
						int n = atoi(&word[16]);

						s_stereoConvWorld = (float)((n < 64) ? 64 : (n > 60000) ? 60000 : n);
					}
					else
					{
						s_stereoConvWorld = 180.0f;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] stereo world convergence: %d view.z units", (int)s_stereoConvWorld);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "stereopop", 9) == 0)
				{
					char msg[64];

					/* 'stereopop N' sets the pop-out clamp as a multiple of
					 * the at-infinity shift (0 pins near content to the
					 * screen, 65536 = uncapped). Bare token resets the
					 * default. SELECT+D-LEFT toggles this same value between
					 * capped and uncapped mid-race. */
					if (word[9] == ' ')
					{
						int n = atoi(&word[10]);

						s_stereoPopMul = (float)((n < 0) ? 0 : (n > 65536) ? 65536 : n);
					}
					else
					{
						s_stereoPopMul = 2.0f;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] stereo pop-out cap: %dx at-infinity shift", (int)s_stereoPopMul);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "stereosep", 9) == 0)
				{
					char msg[64];

					/* 'stereosep N' sets the full-slider disparity at infinity
					 * (PSX px). Negative flips the eyes -- the cheap A/B if the
					 * depth sense ever reads inverted on hardware. Bare token
					 * resets the default. */
					if (word[9] == ' ')
					{
						int n = atoi(&word[10]);

						s_stereoSep = (float)((n < -64) ? -64 : (n > 64) ? 64 : n);
					}
					else
					{
						s_stereoSep = 12.0f;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] stereo separation: %d px @ full slider", (int)s_stereoSep);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "stereoconv", 10) == 0)
				{
					char msg[64];

					/* 'stereoconv N' sets the screen-plane depth in view.z
					 * units; nearer content pops out, farther recedes. Bare
					 * token resets the default. */
					if (word[10] == ' ')
					{
						int n = atoi(&word[11]);

						s_stereoConv = (float)((n < 64) ? 64 : (n > 60000) ? 60000 : n);
					}
					else
					{
						s_stereoConv = 1200.0f;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] stereo convergence: %d view.z units", (int)s_stereoConv);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "stereo", 6) == 0)
				{
					/* Not ^= 1: 2 is AUTO (the Old-3DS default), see the frame-pace block. */
					g_dbg_stereo = g_dbg_stereo ? 0 : 1;
					N3DS_DebugLog(g_dbg_stereo ? "[CTR-3DS] stereo: enabled (slider gates per frame)" : "[CTR-3DS] stereo: FORCED OFF");
				}
				else if (strncmp(word, "depthtest", 9) == 0)
				{
					/* No extern: g_dbg_depthTest lives in THIS translation
					 * unit (see its comment above N3DS_C3DBeginFrame), unlike
					 * the g_dbg_* below that live in the main.c unity TU. */
					static const char *const names[3] = {"NORMAL (LEQUAL + writes)", "NOTEST (painter's order)",
					                                     "TRACKRO (track tests but does not write depth)"};
					char msg[80];

					if (word[9] == ' ')
					{
						int n = atoi(&word[10]);

						g_dbg_depthTest = (n < 0) ? 0 : (n > 2) ? 2 : n;
					}
					else
					{
						g_dbg_depthTest = (g_dbg_depthTest + 1) % 3;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] depth test: %s", names[g_dbg_depthTest]);
					N3DS_DebugLog(msg);
				}
#ifdef CTR_NATIVE_TRACK_RENDERER
				else if (strncmp(word, "trackrender", 11) == 0)
				{
					extern int g_dbg_trackRender;
					static const char *const names[3] = {"OFF (retail)", "ON (resident replaces retail)", "BOTH (resident + retail overlay)"};
					char msg[64];

					/* 'trackrender N' sets a specific state (clamped 0-2);
					 * bare 'trackrender' cycles 0->1->2->0 -- same idiom as
					 * 'atlasview' above. */
					if (word[11] == ' ')
					{
						int n = atoi(&word[12]);

						g_dbg_trackRender = (n < 0) ? 0 : (n > 2) ? 2 : n;
					}
					else
					{
						g_dbg_trackRender = (g_dbg_trackRender + 1) % 3;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] track render: %s", names[g_dbg_trackRender]);
					N3DS_DebugLog(msg);
				}
#if defined(CTR_NATIVE_GTE_CAPTURE) && CTR_NATIVE_GTE_CAPTURE
				else if (strncmp(word, "decalaxis", 9) == 0)
				{
					extern int g_dbg_decalAxisFix;

					/* Ground-decal 4x depth-axis unscale (shadows, skid
					 * marks, tires). Bare token toggles; this is the A/B the
					 * fix gets judged on, so 0 must reproduce the pre-fix behaviour
					 * exactly. */
					g_dbg_decalAxisFix ^= 1;
					N3DS_DebugLog(g_dbg_decalAxisFix ? "[CTR-3DS] decal depth axis: FIXED (4x unscaled)"
					                                : "[CTR-3DS] decal depth axis: off (pre-s41 behaviour)");
				}
#endif
				else if (strncmp(word, "dorder", 6) == 0)
				{
					char msg[80];

					/* The drawOrder tie-break sweep. 'dorder N'
					 * sets the weight in view.z units per drawOrder step (N is
					 * an integer: 0 removes the term, 1 is the shipped value
					 * this replaced); bare 'dorder' toggles 0 <-> 1 so the A/B
					 * leg is one token. Integer-only on purpose: atoi is what
					 * every sibling token here uses, and sub-unit weights are
					 * not what this measurement is asking about.
					 */
					if (word[6] == ' ')
					{
						int n = atoi(&word[7]);

						s_trackDrawOrderWeight = (float)((n < 0) ? 0 : (n > 64) ? 64 : n);
					}
					else
					{
						s_trackDrawOrderWeight = (s_trackDrawOrderWeight != 0.0f) ? 0.0f : N3DS_TRACK_DRAWORDER_WEIGHT_DEFAULT;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] track drawOrder weight: %d view.z units/step%s", (int)s_trackDrawOrderWeight,
					         (s_trackDrawOrderWeight == 0.0f) ? " (term REMOVED -- phase 0 diagnostic)" : "");
					N3DS_DebugLog(msg);
				}
#endif
#ifdef CTR_NATIVE_MODEL_RENDERER
				else if (strncmp(word, "modelrender", 11) == 0)
				{
					extern int g_dbg_modelRender;
					static const char *const names[3] = {"OFF (packets only)", "ON (PICA-native models)", "BOTH (native + packet overlay)"};
					char msg[64];

					/* Same idiom as 'trackrender' directly above: 'modelrender N'
					 * sets a state, bare 'modelrender' cycles. State 1 REPLACES
					 * the packet models (RenderBucket_DrawFunc_Normal's
					 * mdlReplaces skips the packet write); state 2 draws both,
					 * as an overlay A/B. A previous version of this comment said
					 * suppression wasn't in yet -- it is, and that stale text
					 * misdiagnosed a bug. */
					if (word[11] == ' ')
					{
						int n = atoi(&word[12]);

						g_dbg_modelRender = (n < 0) ? 0 : (n > 2) ? 2 : n;
					}
					else
					{
						g_dbg_modelRender = (g_dbg_modelRender + 1) % 3;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] model render: %s", names[g_dbg_modelRender]);
					N3DS_DebugLog(msg);
				}
				else if (strncmp(word, "mdlgate", 7) == 0)
				{
					extern int g_dbg_modelGate;

					/* Native-model projection gate (platform/native_model_gate.c):
					 * a replaced instance's triangles are accepted on the CPU
					 * without the software GTE. Both legs accept the same
					 * triangles; A/B for [INSTPROF] proj and
					 * mainframe_execute_instances_ms. Latched per instance. */
					g_dbg_modelGate ^= 1;
					N3DS_DebugLog(g_dbg_modelGate ? "[CTR-3DS] model gate: ON (no software GTE for native-model triangles)"
					                              : "[CTR-3DS] model gate: off (software GTE per triangle)");
				}
				else if (strncmp(word, "logasync", 8) == 0)
				{
					/* SD log through the writer thread (default) or the old
					 * fflush + fsync on the logging thread every ~2 s. Drained
					 * first so the two paths never share the FILE. A/B for
					 * [LOGFLUSH] and [PACE] maxWorkUs. */
					N3DS_LogFlushNow();
					g_dbg_logAsync ^= 1;
					N3DS_DebugLog(g_dbg_logAsync ? "[CTR-3DS] sd log: async writer" : "[CTR-3DS] sd log: flush on the logging thread");
				}
				else if (strncmp(word, "trkanimvis", 10) == 0)
				{
					extern int g_dbg_trackAnimVisible;

					/* Animated track vertices (water) patched only in the
					 * leaves the walk draws (native_track_mesh.c). Off: every
					 * animated vertex every walk. A/B for track_anim_ms and
					 * [TRKANIM] animPatched/f. */
					g_dbg_trackAnimVisible ^= 1;
					N3DS_DebugLog(g_dbg_trackAnimVisible ? "[CTR-3DS] track anim: visible leaves only" : "[CTR-3DS] track anim: every animated vertex");
				}
				else if (strncmp(word, "vcstop", 6) == 0)
				{
					extern int g_dbg_voiceFillStopFull;

					/* Background voice-cache fill stops reading once the
					 * budget is full (native_audio.c). Off: every wanted file
					 * is still read, for the count memo only. A/B for
					 * voice_cache_fill_ms and disc_read_main_ms. */
					g_dbg_voiceFillStopFull ^= 1;
					N3DS_DebugLog(g_dbg_voiceFillStopFull ? "[CTR-3DS] voice fill: stops when the cache is full"
					                                      : "[CTR-3DS] voice fill: reads every file (count memo) after full");
				}
				else if (strncmp(word, "vcpace", 6) == 0)
				{
					extern int g_dbg_voiceFillPace;

					/* Old-3DS class: a fill step starts only when the measured
					 * worst step fits before the vblank target (native_platform.c).
					 * A/B for [VFILL] overruns and [PERF] avgTotalUs. */
					g_dbg_voiceFillPace ^= 1;
					N3DS_DebugLog(g_dbg_voiceFillPace ? "[CTR-3DS] voice fill pace: measured window" : "[CTR-3DS] voice fill pace: fixed 9 ms window");
				}
				else if (strncmp(word, "flagpar", 7) == 0)
				{
					extern int g_dbg_flagPar;

					/* The flag's stereo depth through its own per-quad table
					 * (no capture Stores, no walk-side lookups). Needs flaglean.
					 * A/B for mainframe_ui_ms and [PARSEPROF] g4run. */
					g_dbg_flagPar ^= 1;
					N3DS_DebugLog(g_dbg_flagPar ? "[CTR-3DS] flag parallax table: ON" : "[CTR-3DS] flag parallax table: off (capture Stores + lookups)");
				}
				else if (strncmp(word, "flaglean", 8) == 0)
				{
					extern int g_dbg_flagLean;

					/* Menu/loading flag projected through the lean projection
					 * (same SXY, same capture Stores) instead of 360 software
					 * RTPT ops. A/B for mainframe_ui_ms. */
					g_dbg_flagLean ^= 1;
					N3DS_DebugLog(g_dbg_flagLean ? "[CTR-3DS] flag lean projection: ON" : "[CTR-3DS] flag lean projection: off (software GTE)");
				}
				else if (strncmp(word, "hudui", 5) == 0)
				{
					extern int g_dbg_hudModelsAsUi;

					/* HUD models (place numeral, Wumpa counter, tokens...) take
					 * the retail packet path so the UI-band rules apply to them.
					 * OFF is the pop-out / "ST 1" / track-intersection state. */
					if (word[5] == ' ')
					{
						g_dbg_hudModelsAsUi = (atoi(&word[6]) != 0);
					}
					else
					{
						g_dbg_hudModelsAsUi ^= 1;
					}
					N3DS_DebugLog(g_dbg_hudModelsAsUi ? "[CTR-3DS] HUD models: drawn as UI (retail packet path)" : "[CTR-3DS] HUD models: native capture (pops out, ST 1)");
				}
				else if (strncmp(word, "flagstyle", 9) == 0)
				{
					extern int g_dbg_flagStyle;
					static const char *const flagStyleNames[3] = {"retail grey checkers", "PRIDE stripes", "PURPLE/WHITE checkers (Spyro)"};
					char styleMsg[80];

					/* Menu/loading flag style. 'flagstyle N' sets, bare token
					 * cycles 0->1->2->0. Both non-retail styles are also
					 * reachable in-game by their cheat codes (WONDER, SOAR). */
					if (word[9] == ' ')
					{
						const int n = atoi(&word[10]);

						g_dbg_flagStyle = ((n >= 0) && (n <= 2)) ? n : 0;
					}
					else
					{
						g_dbg_flagStyle = (g_dbg_flagStyle + 1) % 3;
					}
					snprintf(styleMsg, sizeof(styleMsg), "[CTR-3DS] race flag: %s", flagStyleNames[g_dbg_flagStyle]);
					N3DS_DebugLog(styleMsg);
				}
				else if (strncmp(word, "pentapal", 8) == 0)
				{
					extern int g_pentaPal;

					/* Opt-in: Penta Penguin's PAL/Japan max-stats (5/5/5) class instead
					 * of the NTSC-U Turn class. Bare token toggles; 'pentapal N' sets
					 * 0/1. Read at kart birth, so toggle before a race starts. */
					if (word[8] == ' ')
					{
						g_pentaPal = (atoi(&word[9]) != 0) ? 1 : 0;
					}
					else
					{
						g_pentaPal = !g_pentaPal;
					}
					N3DS_DebugLog(g_pentaPal ? "[CTR-3DS] Penta: PAL 5/5/5 max class ON" : "[CTR-3DS] Penta: OFF (retail NTSC-U Turn class)");
				}
				else if (strncmp(word, "reserves", 8) == 0)
				{
					extern int g_reservesMeter;

					/* Boost-reserves HUD meter by the retail slide bar (DEFAULT ON).
					 * Bare token toggles; 'reserves N' sets 0/1. */
					if (word[8] == ' ')
					{
						g_reservesMeter = (atoi(&word[9]) != 0) ? 1 : 0;
					}
					else
					{
						g_reservesMeter = !g_reservesMeter;
					}
					N3DS_DebugLog(g_reservesMeter ? "[CTR-3DS] reserves meter ON" : "[CTR-3DS] reserves meter OFF");
				}
				else if (strncmp(word, "pdfill", 6) == 0)
				{
					extern int g_dbg_pktDepthPartialFill;
					char pdMsg[96];

					/* Packet-depth partial-hit fill (invisible-tire fix,
					 * native_gpu.c PacketDepth_ResolveXY). Modes: 0 = off
					 * (the blink), 1 = any-hit (the gradient flicker),
					 * 2 = strict honest-partial (ship). Bare token toggles
					 * 2 <-> 0; 'pdfill N' sets a mode. */
					if (word[6] == ' ')
					{
						g_dbg_pktDepthPartialFill = atoi(&word[7]);
					}
					else
					{
						g_dbg_pktDepthPartialFill = (g_dbg_pktDepthPartialFill != 0) ? 0 : 2;
					}
					snprintf(pdMsg, sizeof(pdMsg), "[CTR-3DS] pdfill: mode %d (0=off 1=any-hit 2=strict)", g_dbg_pktDepthPartialFill);
					N3DS_DebugLog(pdMsg);
				}
				else if (strncmp(word, "menubdpar", 9) == 0)
				{
					extern int g_dbg_menuBdParZ;
					char mpMsg[112];

					/* STEREO plane for the character-select backdrop, in view.z
					 * units (screen plane = 1200). 0 = follow the occlusion
					 * stamp, which sits at effectively infinite parallax.
					 * Occlusion is untouched either way. */
					if (word[9] == ' ')
					{
						int z = atoi(&word[10]);

						if (z < 0)
						{
							z = 0;
						}
						if (z > 60000)
						{
							z = 60000;
						}
						g_dbg_menuBdParZ = z;
					}
					snprintf(mpMsg, sizeof(mpMsg), "[CTR-3DS] menubdpar: stereo plane view.z %d%s", g_dbg_menuBdParZ,
					         (g_dbg_menuBdParZ == 0) ? " (follow occlusion = infinity)" : "");
					N3DS_DebugLog(mpMsg);
				}
				else if (strncmp(word, "hudshine", 8) == 0)
				{
					extern int g_dbg_hudShine;

					/* Juiced-wumpa HUD shine in the UI band (DEFAULT ON,
					 * native_gpu.c PacketDepth_ResolveXY). OFF leaves it on the
					 * world-bucket fallback: no widescreen ramp, no stereo
					 * flatten, no far-edge inset. */
					if (word[8] == ' ')
					{
						g_dbg_hudShine = (atoi(&word[9]) != 0) ? 1 : 0;
					}
					else
					{
						g_dbg_hudShine = !g_dbg_hudShine;
					}
					N3DS_DebugLog(g_dbg_hudShine ? "[CTR-3DS] hudshine: ON (wumpa shine in the UI band)"
					                             : "[CTR-3DS] hudshine: off (shine on the world-bucket fallback)");
				}
				else if (strncmp(word, "menubd", 6) == 0)
				{
					extern int g_dbg_menuBackdrop;

					/* Character-select diorama backdrop stamp (DEFAULT ON,
					 * native_gpu.c PacketDepth_ResolveXY). OFF restores the
					 * raw emit ordinal, which the menu flag buries. */
					if (word[6] == ' ')
					{
						g_dbg_menuBackdrop = (atoi(&word[7]) != 0) ? 1 : 0;
					}
					else
					{
						g_dbg_menuBackdrop = !g_dbg_menuBackdrop;
					}
					N3DS_DebugLog(g_dbg_menuBackdrop ? "[CTR-3DS] menubd: ON (diorama backdrop behind preview model)"
					                                 : "[CTR-3DS] menubd: off (strips buried behind the flag)");
				}
				else if (strncmp(word, "tirefix", 7) == 0)
				{
					extern int g_tireReflectFix;

					/* Fix of retail's mirrored-tire delay-slot bug (DEFAULT ON) --
					 * OFF restores the shipped PS1 centerline tires for A/B.
					 * Bare token toggles; 'tirefix N' sets 0/1. */
					if (word[7] == ' ')
					{
						g_tireReflectFix = (atoi(&word[8]) != 0) ? 1 : 0;
					}
					else
					{
						g_tireReflectFix = !g_tireReflectFix;
					}
					N3DS_DebugLog(g_tireReflectFix ? "[CTR-3DS] tire reflection fix ON (wheels at corners)" : "[CTR-3DS] tire reflection fix OFF (retail centerline bug)");
				}
				else if (strncmp(word, "axisfix", 7) == 0)
				{
					extern int g_dbg_modelAxisFix;

					/* Near-regime instances' mvp depth is 4x the
					 * track's view.z axis (measured, [AXISCHK]); ON divides it back
					 * out per instance. 'axisfix N' sets, bare token flips. */
					if (word[7] == ' ')
					{
						g_dbg_modelAxisFix = (atoi(&word[8]) != 0);
					}
					else
					{
						g_dbg_modelAxisFix ^= 1;
					}
					N3DS_DebugLog(g_dbg_modelAxisFix ? "[CTR-3DS] instance depth axis fix: ON (regime unscale)" : "[CTR-3DS] instance depth axis fix: off (raw mvp axis = the sink)");
				}
				else if (strncmp(word, "modelfade", 9) == 0)
				{
					extern int g_dbg_modelFade;

					/* Rung 3: replay of the normal writer's gte_dpct (instance
					 * fade/tint) on captured colours. 'modelfade N' sets, bare
					 * token flips. OFF = fading instances draw full-bright. */
					if (word[9] == ' ')
					{
						g_dbg_modelFade = (atoi(&word[10]) != 0);
					}
					else
					{
						g_dbg_modelFade ^= 1;
					}
					N3DS_DebugLog(g_dbg_modelFade ? "[CTR-3DS] model fade replay: ON" : "[CTR-3DS] model fade replay: off (captured colours stay pre-dpct)");
				}
				else if (strncmp(word, "spec", 4) == 0)
				{
					extern int g_dbg_modelSpecular;

					/* Writer lighting for the specular model writers
					 * (KEY_TOKEN/LIT_TEXTURE): lit colours + additive lit
					 * front faces. 'spec N' sets, bare token flips. OFF = the
					 * raw flat-colour capture, the A/B baseline. */
					if (word[4] == ' ')
					{
						g_dbg_modelSpecular = (atoi(&word[5]) != 0);
					}
					else
					{
						g_dbg_modelSpecular ^= 1;
					}
					N3DS_DebugLog(g_dbg_modelSpecular ? "[CTR-3DS] model specular: ON" : "[CTR-3DS] model specular: off (raw flat colours)");
				}
#endif
#ifdef CTR_NATIVE_TRACK_RENDERER
				else if (strncmp(word, "leafkeep", 8) == 0)
				{
					extern int g_dbg_trackLeafKeep;
					char msg[64];

					/* Drift-holes fix: frames a leaf survives past its last
					 * visible-list appearance. 'leafkeep N' sets (0 = off,
					 * capped 255), bare token flips 0 <-> 15. */
					if (word[8] == ' ')
					{
						int n = atoi(&word[9]);

						g_dbg_trackLeafKeep = (n < 0) ? 0 : (n > 255) ? 255 : n;
					}
					else
					{
						g_dbg_trackLeafKeep = (g_dbg_trackLeafKeep != 0) ? 0 : 15;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] leaf keep-alive: %d frames%s", g_dbg_trackLeafKeep, g_dbg_trackLeafKeep ? "" : " (off)");
					N3DS_DebugLog(msg);
				}
#endif
#if defined(CTR_NATIVE_GTE_CAPTURE) && CTR_NATIVE_GTE_CAPTURE
				else if (strncmp(word, "packetdepth", 11) == 0)
				{
					extern int g_dbg_packetDepth;

					g_dbg_packetDepth ^= 1;
					N3DS_DebugLog(g_dbg_packetDepth ? "[CTR-3DS] packet depth: ON (sz3 true-depth axis)" : "[CTR-3DS] packet depth: off (emit ordinals)");
				}
				else if (strncmp(word, "gtecapture", 10) == 0)
				{
					extern int g_dbg_gteCapture;
					static const char *const names[3] = {"OFF (ablated)", "FULL (store + matrix note)", "STORE ONLY (no matrix note)"};
					char msg[64];

					/* 'gtecapture N' sets a state; bare token cycles 1->2->0. */
					if (word[10] == ' ')
					{
						int n = atoi(&word[11]);

						g_dbg_gteCapture = (n < 0) ? 0 : (n > 2) ? 2 : n;
					}
					else
					{
						g_dbg_gteCapture = (g_dbg_gteCapture + 1) % 3;
					}
					snprintf(msg, sizeof(msg), "[CTR-3DS] gte capture: %s", names[g_dbg_gteCapture]);
					N3DS_DebugLog(msg);
				}
				/* s32 sinking-racers A/B trio. All three default off, so the
				 * first thing on screen is today's behaviour, and each removes
				 * exactly one suspect -- see their definitions in native_gpu.c
				 * and native_gte_capture.c. Read [PKTDEPTH2] alongside. */
				else if (strncmp(word, "strictmtx", 9) == 0)
				{
					extern int g_dbg_pktDepthStrictMtx;

					g_dbg_pktDepthStrictMtx ^= 1;
					N3DS_DebugLog(g_dbg_pktDepthStrictMtx ? "[CTR-3DS] strict matrix: ON (mixed-provenance prim = miss)"
					                                     : "[CTR-3DS] strict matrix: off");
				}
				else if (strncmp(word, "missordinal", 11) == 0)
				{
					extern int g_dbg_pktDepthMissOrdinal;

					g_dbg_pktDepthMissOrdinal ^= 1;
					/* The waterfall/HUD artefact this reintroduces is expected
					 * and is not the thing being judged -- said here so the log
					 * carries the caveat next to the toggle that caused it. */
					N3DS_DebugLog(g_dbg_pktDepthMissOrdinal ? "[CTR-3DS] miss->ordinal: ON (expect animated water over everything)"
					                                        : "[CTR-3DS] miss->ordinal: off (bucket-derived depth)");
				}
				else if (strncmp(word, "noevict", 7) == 0)
				{
					extern int g_dbg_gteNoEvict;

					g_dbg_gteNoEvict ^= 1;
					N3DS_DebugLog(g_dbg_gteNoEvict ? "[CTR-3DS] capture evict: REFUSED across matrix states"
					                               : "[CTR-3DS] capture evict: normal (last writer wins)");
				}
				else if (strncmp(word, "pktaxisfix", 10) == 0)
				{
					extern int g_dbg_pktAxisFix;

					/* Was advertised but never wired -- the
					 * packet-side unscale had NO runtime switch until now.
					 * OFF is the ice-pond kart vanish (Blizzard Bluff), which
					 * doubles as this toggle's positive control. 'pktaxisfix N'
					 * sets, bare token flips, same idiom as 'axisfix'. */
					if (word[10] == ' ')
					{
						g_dbg_pktAxisFix = (atoi(&word[11]) != 0);
					}
					else
					{
						g_dbg_pktAxisFix ^= 1;
					}
					N3DS_DebugLog(g_dbg_pktAxisFix ? "[CTR-3DS] packet depth axis fix: ON (regime unscale at the store)"
					                               : "[CTR-3DS] packet depth axis fix: off (raw regime axis = ice-pond vanish)");
				}
				else if (strncmp(word, "bboxdepth", 9) == 0)
				{
					extern int g_dbg_bboxDepthStores;

					/* Warp-pad prize hunt: 0 removes the queue-phase bbox
					 * corner stores -- the one unbracketed regime-axis producer
					 * left in the capture table (native_gte_capture.c has the
					 * story). If the prize burial vanishes at 0, that leak is
					 * the bug. 'bboxdepth N' sets, bare token flips. */
					if (word[9] == ' ')
					{
						g_dbg_bboxDepthStores = (atoi(&word[10]) != 0);
					}
					else
					{
						g_dbg_bboxDepthStores ^= 1;
					}
					N3DS_DebugLog(g_dbg_bboxDepthStores ? "[CTR-3DS] bbox corner stores: ON (today's behaviour, unbracketed)"
					                                    : "[CTR-3DS] bbox corner stores: SUPPRESSED (s45 A/B leg)");
				}
				else if (strncmp(word, "dcheck", 6) == 0)
				{
					extern int g_dbg_modelDepthCheck;

					/* The depth-axis self-verification both classifiers
					 * already carry -- [AXISCHK]/[MDLDEPTH] (native_model_emit)
					 * and the [PKTAXIS] per-func ratio/reclass stats
					 * (native_gte_capture), flushed every 256 frames while ON.
					 * Was PC-argv-only (--model-depth-check) until now; the 3DS
					 * build had no way to light it. Taxed per store, so a
					 * toggle, not a default. */
					g_dbg_modelDepthCheck ^= 1;
					N3DS_DebugLog(g_dbg_modelDepthCheck ? "[CTR-3DS] depth axis check: ON ([AXISCHK]/[PKTAXIS] every 256f)"
					                                    : "[CTR-3DS] depth axis check: off");
				}
				else if ((strncmp(word, "watch", 5) == 0) || (strncmp(word, "hide", 4) == 0))
				{
					extern char g_dbg_watchName[16];
					extern int g_dbg_watchHide;
					char msg[64];
					int hide = (word[0] == 'h');
					const char *arg = word + (hide ? 4 : 5);

					/* 'watch <name>' taps one named object (instance name
					 * OR model name, prefix match -- e.g. 'watch prize1',
					 * 'watch BOX'); [WATCH] lines report its store-side depth
					 * story while it draws. 'hide <name>' also skips its draw.
					 * Bare 'watch'/'hide' turns both off. */
					g_dbg_watchHide = hide;
					if (arg[0] == ' ')
					{
						int wi;

						for (wi = 0; (wi < 15) && (arg[1 + wi] != '\0') && (arg[1 + wi] != '\n') && (arg[1 + wi] != '\r') && (arg[1 + wi] != ' '); wi++)
						{
							g_dbg_watchName[wi] = arg[1 + wi];
						}
						g_dbg_watchName[wi] = '\0';
						snprintf(msg, sizeof(msg), "[CTR-3DS] watch: '%s' ([WATCH] while it draws)", g_dbg_watchName);
						N3DS_DebugLog(msg);
					}
					else
					{
						g_dbg_watchName[0] = '\0';
						N3DS_DebugLog("[CTR-3DS] watch: off");
					}
				}
				else if (strncmp(word, "ontop", 5) == 0)
				{
					extern int g_dbg_paintOnTop;

					/* Paint-on-top model class (talking-mask hint heads):
					 * occlusion pinned to the nearest world stamp, parallax
					 * honest -- retail parks them inside hub geometry and its
					 * draw order carries them; our depth test needs the
					 * explicit statement. Allowlist: native_gte_capture.c. */
					g_dbg_paintOnTop ^= 1;
					N3DS_DebugLog(g_dbg_paintOnTop ? "[CTR-3DS] paint-on-top models: ON (masks win the depth test)"
					                               : "[CTR-3DS] paint-on-top models: off (buried-in-ground A/B leg)");
				}
				else if (strncmp(word, "under", 5) == 0)
				{
					extern int g_dbg_paintUnder;

					/* Paint-under class (intro crate's BOX_02A shell): packet
					 * path, captured depth biased farther. Allowlist:
					 * native_gte_capture.c. */
					g_dbg_paintUnder ^= 1;
					N3DS_DebugLog(g_dbg_paintUnder ? "[CTR-3DS] paint-under members: ON (hidden inside their cover)"
					                               : "[CTR-3DS] paint-under members: off (flat-orange crate A/B leg)");
				}
#endif
				else
				{
					N3DS_DebugCaptureAll();
				}
			}
		}
	}

	/* SELECT held + R: SD logging on/off (g_dbg_sdLog, defined by the log
	 * statics near the top of this file). The toggle the owner reaches for
	 * most -- ON costs a ~100-170ms hitch every 2s, so it is the one switch
	 * whose state can invalidate a whole sitting. */
	if ((held & KEY_SELECT) && (hidKeysDown() & KEY_R))
	{
		g_dbg_sdLog ^= 1;
		/* Logged AFTER the flip so turning it back ON announces itself in the
		 * file; turning it off leaves its last word in the svc trail only. */
		N3DS_DebugLog(g_dbg_sdLog ? "[CTR-3DS] sdlog: ON (writing ctr3ds.log -- costs a ~2s hitch)"
		                          : "[CTR-3DS] sdlog: off (no SD writes; bottom screen still live)");
	}

	/* The chord map is deliberately this small -- owner's ruling, the chords
	 * below are the ones he actually reaches for. Everything else is a dumpreq
	 * token only: `framesync`, `verbose` (bottom-screen stats), `bfcull [N]`,
	 * `depthtest [N]`, `padmux [N]`, `gtecapture [N]`, `directemit`,
	 * `aggsize N`, `packetdepth`, `trackrender`, `modelrender`, `wide`.
	 * B / X / Y / ZL / ZR / D-UP / D-DOWN / A / L are all free. A control
	 * earns a chord only when it must flip mid-race (the game holds the SD
	 * card then, so dumpreq is unplaceable) AND the owner will use it;
	 * otherwise bind nothing and grep this file first -- a colliding chord
	 * once confounded two A/Bs at once. */

	/* SELECT+DRIGHT: track-atlas sampler A/B, nearest <-> bilinear. Pure
	 * mid-race flip -- rewrites each unit's filter field, no re-upload, no
	 * rebuild -- so it lands the same frame. dumpreq `bilinear` is the same
	 * path for Azahar. (Was the textureless debug view, now dumpreq-only.) */
#if defined(CTR_NATIVE_TRACK_RENDERER) && CTR_NATIVE_TRACK_RENDERER
	if ((held & KEY_SELECT) && (hidKeysDown() & KEY_DRIGHT))
	{
		g_dbg_trackBilinear ^= 1;
		N3DS_TrackAtlas_ApplyFilter();
		N3DS_DebugLog(g_dbg_trackBilinear ? "[CTR-3DS] track filter: BILINEAR" : "[CTR-3DS] track filter: nearest");
	}
#endif

	/* SELECT held + D-pad LEFT: stereo pop-out cap <-> uncapped. A button
	 * because the question is whether uncapped pop-out survives normal racing,
	 * which needs eyes on the 3D screen mid-race with the slider in hand --
	 * dumpreq is unplaceable while the game holds the SD card. Uncapping
	 * remembers the capped value it left, so a dumpreq-tuned cap (`stereopop
	 * N`) round-trips through the toggle. */
	if ((held & KEY_SELECT) && (hidKeysDown() & KEY_DLEFT))
	{
		static float s_popMulCapped = 2.0f;

		if (s_stereoPopMul < N3DS_STEREO_POP_UNCAPPED)
		{
			s_popMulCapped = s_stereoPopMul;
			s_stereoPopMul = N3DS_STEREO_POP_UNCAPPED;
			N3DS_DebugLog("[CTR-3DS] stereo pop-out: UNCAPPED");
		}
		else
		{
			char msg[64];

			s_stereoPopMul = s_popMulCapped;
			snprintf(msg, sizeof(msg), "[CTR-3DS] stereo pop-out cap: %dx at-infinity shift", (int)s_stereoPopMul);
			N3DS_DebugLog(msg);
		}
	}

	/* SELECT held + D-pad UP: cycle the character-select backdrop's STEREO
	 * plane -- infinity (follow the occlusion stamp) -> the flag's plane just
	 * behind the screen -> just past the far end of the kart band. Same reason
	 * as the pop-out chord above: the only way to judge this is eyes on the 3D
	 * screen with the slider in hand while character select is up, and dumpreq
	 * cannot be placed while the game holds the SD card. Occlusion is untouched
	 * by every step, so the strips stay in front of the flag and behind the
	 * preview model whichever plane is selected. */
	if ((held & KEY_SELECT) && (hidKeysDown() & KEY_DUP))
	{
		extern int g_dbg_menuBdParZ;
		char msg[96];

		if (g_dbg_menuBdParZ == 0)
		{
			g_dbg_menuBdParZ = 1232;
		}
		else if (g_dbg_menuBdParZ == 1232)
		{
			g_dbg_menuBdParZ = 2500;
		}
		else
		{
			g_dbg_menuBdParZ = 0;
		}
		snprintf(msg, sizeof(msg), "[CTR-3DS] menu backdrop stereo plane: %s", (g_dbg_menuBdParZ == 0)     ? "infinity"
		                                                                      : (g_dbg_menuBdParZ == 1232) ? "1232 (just behind screen)"
		                                                                                                   : "2500 (past kart band)");
		N3DS_DebugLog(msg);
	}

#if defined(CTR_NATIVE_TRACK_RENDERER) && defined(CTR_NATIVE_MODEL_RENDERER) && defined(CTR_NATIVE_GTE_CAPTURE) && CTR_NATIVE_GTE_CAPTURE
	/* SELECT held + START: the owner's "our config" combo --
	 * track renderer + native models + packet depth all flip together, because
	 * reaching the target config from a clean boot cost three chords every
	 * boot. Two states: everything native (1,1,1) or everything retail
	 * (0,0,0); a mixed state goes native first, so one press from clean boot
	 * lands on the config being targeted. START still reaches the game, so
	 * in-race this also opens the pause menu -- acceptable and documented.
	 *
	 * This is now the ONLY renderer chord. The individual track / models /
	 * packet-depth buttons (ZR / A / L) and the widescreen button (D-DOWN) are
	 * gone -- owner's call, "not much use in individual toggles, all in one, I
	 * don't wanna fiddle with toggles". Every one of them survives as a dumpreq
	 * token (`trackrender`, `modelrender`, `packetdepth`, `wide`) for the day a
	 * single variable genuinely needs isolating, and isolating one variable is
	 * a deliberate debugging act that can afford a relaunch. Widescreen joins
	 * the master because "ours" includes it: REAL (2) on, 4:3 crop (0) off; the
	 * rejected stretch (1) stays dumpreq-only. */
	if ((held & KEY_SELECT) && (hidKeysDown() & KEY_START))
	{
		extern int g_dbg_trackRender;
		extern int g_dbg_modelRender;
		extern int g_dbg_packetDepth;
		const int allOn =
		    (g_dbg_trackRender != 0) && (g_dbg_modelRender != 0) && (g_dbg_packetDepth != 0) && (g_dbg_widescreen != 0);
		const int target = allOn ? 0 : 1;

		g_dbg_trackRender = target;
		g_dbg_modelRender = target;
		g_dbg_packetDepth = target;
		g_dbg_widescreen = target ? 2 : 0; /* REAL, not stretch */
		N3DS_DebugLog(target ? "[CTR-3DS] OUR CONFIG: track+models+dmodel+widescreen all ON"
		                     : "[CTR-3DS] our config: all off (full retail, 4:3)");
	}
#endif

#endif

	if (held & KEY_A)
	{
		out |= N3DS_BTN_A;
	}
	if (held & KEY_B)
	{
		out |= N3DS_BTN_B;
	}
	if (held & KEY_X)
	{
		out |= N3DS_BTN_X;
	}
	if (held & KEY_Y)
	{
		out |= N3DS_BTN_Y;
	}
	if (held & KEY_L)
	{
		out |= N3DS_BTN_L;
	}
	if (held & KEY_R)
	{
		out |= N3DS_BTN_R;
	}
	if (held & KEY_ZL)
	{
		out |= N3DS_BTN_ZL;
	}
	if (held & KEY_ZR)
	{
		out |= N3DS_BTN_ZR;
	}
	if (held & KEY_START)
	{
		out |= N3DS_BTN_START;
	}
	if (held & KEY_SELECT)
	{
		out |= N3DS_BTN_SELECT;
	}
	if (held & (KEY_DUP | KEY_CPAD_UP))
	{
		out |= N3DS_BTN_UP;
	}
	if (held & (KEY_DDOWN | KEY_CPAD_DOWN))
	{
		out |= N3DS_BTN_DOWN;
	}
	if (held & (KEY_DLEFT | KEY_CPAD_LEFT))
	{
		out |= N3DS_BTN_LEFT;
	}
	if (held & (KEY_DRIGHT | KEY_CPAD_RIGHT))
	{
		out |= N3DS_BTN_RIGHT;
	}

	return out;
}

unsigned long N3DS_HeapUsedBytes(void)
{
	return N3DS_HeapGameUsedBytes(); /* simulation ballast excluded */
}

unsigned long N3DS_LinearFreeBytes(void)
{
	return (unsigned long)linearSpaceFree();
}

/* Read-only state for the debug UI (this TU owns the statics). */
int N3DS_StereoFrameActive(void)
{
	return s_stereoFrameActive;
}

float N3DS_StereoSliderState(void)
{
	return osGet3DSliderState();
}

/* Does this process hold ptm:sysm? osSetSpeedupEnable silently does nothing
 * without it (the CIA's exheader must list the service). Logged so a
 * non-working clock toggle is visible. */
static void N3DS_LogSpeedupAccess(int on)
{
	char msg[96];
	const Result rc = ptmSysmInit();

	if (R_SUCCEEDED(rc))
	{
		ptmSysmExit();
	}
	snprintf(msg, sizeof(msg), "[CTR-3DS] speedup %s: ptm:sysm %s (rc=0x%08lx)", on ? "on" : "off", R_SUCCEEDED(rc) ? "available" : "DENIED -- toggle has no effect",
	         (unsigned long)rc);
	N3DS_DebugLog(msg);
}

void N3DS_SetSpeedup(int on)
{
	osSetSpeedupEnable(on != 0);
	N3DS_LogSpeedupAccess(on);
	g_n3dsSpeedup = (on != 0);
	N3DS_DebugLog(on ? "[CTR-3DS] speedup: New3DS clock-up enabled" : "[CTR-3DS] speedup: New3DS clock-up disabled");
}

int N3DS_SpeedupEnabled(void)
{
	return g_n3dsSpeedup;
}

/*
 * Once-per-frame main-thread heartbeat, thaw detector, and light watchdog
 * (Rosalina-freeze hardening). Called exactly
 * once per frame regardless of render-thread routing, so it is the one place
 * guaranteed to run on the game thread every frame.
 */
static void N3DS_BeatMainTick(void)
{
	static u64 s_beatLastTick;
	static unsigned int s_beatFrameCount;
	static unsigned int s_beatPrevAudioCounter;
	static unsigned int s_beatPrevRwCounter;
	static u64 s_beatMainStallStartTick;
	static unsigned int s_beatPostThawFrames;
	const u64 now = svcGetSystemTick();

	/* No periodic N3DS_MemSample() here: linearSpaceFree() was seen stalling the main
	 * thread for 0.1-1.2 s every 512th call (the [BEAT] THAW gapMs lines). The water marks
	 * are still sampled when a level begins (N3DS_MemLevelBegin). */

	if (s_beatLastTick != 0)
	{
		const u64 gapMs = ((now - s_beatLastTick) * 1000ull) / SYSCLOCK_ARM11;

		/* A gap this large cannot be ordinary frame variance -- it is the
		 * signature of a Rosalina freeze/thaw (or HOME/lid suspend) that just
		 * released this thread. Re-arm the boot-time frame-bracket trace so
		 * the next few C3D_FrameBegin/End calls narrate themselves, the same
		 * way the first few frames of boot do. */
		if (gapMs > 500)
		{
			char msg[96];

			snprintf(msg, sizeof(msg), "[BEAT] THAW gapMs=%u vb0=%lu vb1=%lu", (unsigned)gapMs, (unsigned long)C3D_FrameCounter(0),
			         (unsigned long)C3D_FrameCounter(1));
			N3DS_DebugLog(msg);
			/* The freeze trail (frame trace, ALIVE lines, synchronous SD
			 * flushes) only for a real system freeze (Rosalina, HOME, lid).
			 * A level load's end or a slow frame passes 500 ms too, and on an
			 * Old 3DS each synchronous flush here was a 100-250 ms (up to
			 * 1.5 s) game-thread stall: one long frame became 10 s of hitches. */
			if (gapMs > 5000)
			{
				s_frameTraceBudget = 64;
				s_beatPostThawFrames = 600;
				N3DS_LogFlushNow();
			}
			if (g_dbg_rosaFix && (gapMs > 2000))
			{
				Result rc;

				GSPGPU_ReleaseRight();
				rc = GSPGPU_AcquireRight(0);
				GSPGPU_SetLcdForceBlack(0);
				gfxSwapBuffers();
				snprintf(msg, sizeof(msg), "[BEAT] ROSAFIX acquire rc=%08lx", (unsigned long)rc);
				N3DS_DebugLog(msg);
				N3DS_LogFlushNow();
			}
		}
	}
	s_beatLastTick = now;

	N3DS_BeatMark(N3DS_BEAT_THREAD_MAIN, N3DS_BEAT_WHERE_OK);
	s_beatFrameCount++;

	/* Post-thaw window: prove the game thread keeps turning after a freeze
	 * even when nothing reaches the screens -- one committed line every 64
	 * frames for ~10s, then back to the normal cadence. */
	if (s_beatPostThawFrames > 0)
	{
		s_beatPostThawFrames--;
		if ((s_beatPostThawFrames % 64) == 0)
		{
			char msg[96];

			snprintf(msg, sizeof(msg), "[BEAT] ALIVE post-thaw main=%u vb0=%lu vb1=%lu", s_beatFrameCount,
			         (unsigned long)C3D_FrameCounter(0), (unsigned long)C3D_FrameCounter(1));
			N3DS_DebugLog(msg);
			N3DS_LogFlushNow();
		}
	}

	if ((s_beatFrameCount % 256) == 0)
	{
		unsigned int audioCounter = 0;
		int audioWhere = N3DS_BEAT_WHERE_OK;
		unsigned int rwCounter = 0;
		int rwWhere = N3DS_BEAT_WHERE_OK;
		int audioStuck;
		int rwStuck;

		N3DS_BeatRead(N3DS_BEAT_THREAD_AUDIO, &audioCounter, &audioWhere);
		/* Either worker may legitimately not exist (Old3DS, spawn failure,
		 * or the 'renderthread' A/B switched off) -- its counter then sits
		 * at 0 forever, which must never itself read as a stall. */
		N3DS_BeatRead(N3DS_BEAT_THREAD_RENDERWORKER, &rwCounter, &rwWhere);

		audioStuck = (audioCounter != 0) && (audioCounter == s_beatPrevAudioCounter);
		rwStuck = (rwCounter != 0) && (rwCounter == s_beatPrevRwCounter);

		if (audioStuck || rwStuck)
		{
			char msg[128];
			unsigned int ageMs;

			if (s_beatMainStallStartTick == 0)
			{
				s_beatMainStallStartTick = now;
			}
			ageMs = (unsigned int)(((now - s_beatMainStallStartTick) * 1000ull) / SYSCLOCK_ARM11);

			snprintf(msg, sizeof(msg), "[BEAT] STALL aw=%u@%s rw=%u@%s main=%u ageMs=%u", audioCounter, N3DS_BeatWhereName(audioWhere),
			         rwCounter, N3DS_BeatWhereName(rwWhere), s_beatFrameCount, ageMs);
			N3DS_DebugLog(msg);
		}
		else
		{
			s_beatMainStallStartTick = 0;
		}

		{
			char msg[64];

			snprintf(msg, sizeof(msg), "[BEAT] main=%u aw=%u rw=%u", s_beatFrameCount, audioCounter, rwCounter);
			N3DS_DebugLog(msg);
		}

		s_beatPrevAudioCounter = audioCounter;
		s_beatPrevRwCounter = rwCounter;
	}
}

/* ------------------------------------------------ fatal out-of-memory --- */

static volatile int s_fatalMemPending = 0;
static const char *s_fatalMemWhat = NULL;
static unsigned long s_fatalMemBytes = 0;
static unsigned long s_fatalMemLinFree = 0;
static unsigned long s_fatalMemHeapFree = 0;

void N3DS_FatalMemRequest(const char *what, unsigned long bytes)
{
	char line[200];
	const unsigned long linFree = (unsigned long)linearSpaceFree();
	const unsigned long heapFree = N3DS_HeapFreeBytes();

	snprintf(line, sizeof(line), "[MEM] FATAL: %s needs %lu KiB; linear free %lu KiB of %lu KiB, heap free %lu KiB", (what != NULL) ? what : "?",
	         bytes / 1024ul, linFree / 1024ul, N3DS_LinearHeapSize() / 1024ul, heapFree / 1024ul);
	N3DS_DebugLog(line);
	if (__sync_bool_compare_and_swap(&s_fatalMemPending, 0, 1))
	{
		s_fatalMemWhat = what;
		s_fatalMemBytes = bytes;
		s_fatalMemLinFree = linFree;
		s_fatalMemHeapFree = heapFree;
		__sync_synchronize();
		s_fatalMemPending = 2; /* published */
	}
}

/*
 * The main loop's half of N3DS_FatalMemRequest: the GPU is let idle (the frame
 * the render worker may still be building ends, the queue drains), the top
 * screen becomes a text console with the numbers, and after START (or the
 * system closing the app) the game quits through the normal exit path.
 */
#if defined(CTR_NATIVE_RENDER_THREAD)
void NativeRenderQueue_Fence(void); /* native_render_queue.c: plain void, no game types */
#endif

static void N3DS_ShowFatalMemScreen(void)
{
	char heap[200];
	int waited;

	N3DS_MemLog("fatal");
	N3DS_HeapDescribe(heap, sizeof(heap));
	N3DS_DebugLog(heap);
	N3DS_LogFlushNow();
#if defined(CTR_NATIVE_RENDER_THREAD)
	/* Jobs this (the game) thread posted run to the end first: no worker frame
	 * may start after the console takes the top screen. */
	NativeRenderQueue_Fence();
#endif
	for (waited = 0; (s_frameOpen || s_beginActive) && (waited < 1000); waited++)
	{
		svcSleepThread(1000 * 1000LL);
	}
	if (s_c3dUp && !s_gpuGone && !s_frameOpen)
	{
		C3D_FrameSync();
	}
	N3DS_BottomUi_SetStatus("OUT OF MEMORY");
	gfxSetWide(false); /* the text console draws a 400px panel */
	consoleInit(GFX_TOP, NULL);
	printf("\n  CTR 3D\n\n  Out of memory:\n  %s\n\n", (s_fatalMemWhat != NULL) ? s_fatalMemWhat : "?");
	printf("  Needed:             %lu KiB\n", s_fatalMemBytes / 1024ul);
	printf("  Linear free:        %lu KiB\n", s_fatalMemLinFree / 1024ul);
	printf("  Linear heap:        %lu KiB\n", N3DS_LinearHeapSize() / 1024ul);
	printf("  Heap free:          %lu KiB\n", s_fatalMemHeapFree / 1024ul);
	printf("  App memory region:  %lu KiB\n", (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) / 1024));
	printf("  Decode atlases:     %d\n\n", N3DS_C3DAtlasCount());
	printf("  The log (sdmc:/ctr3ds.log with\n  enable-log.txt) has the [MEM] lines.\n\n");
	printf("  Press START to exit.\n");
	while (aptMainLoop())
	{
		hidScanInput();
		if (hidKeysDown() & KEY_START)
		{
			return;
		}
		gfxFlushBuffers();
		gfxSwapBuffers();
		gspWaitForVBlank();
	}
	if (!s_gpuGone)
	{
		s_gpuGone = 1;
		__sync_synchronize();
		N3DS_ExitLog("quit event from the system on the fatal screen (GPU gone)");
	}
}

int N3DS_MainLoopActive(void)
{
	{
		const u64 beatT0 = svcGetSystemTick();

		N3DS_BeatMainTick();
		NativePerf_AddPollUs(3, (unsigned)(((svcGetSystemTick() - beatT0) * 1000000ull) / SYSCLOCK_ARM11));
	}
	if (s_fatalMemPending == 2)
	{
		s_fatalMemPending = 3; /* shown once */
		N3DS_ShowFatalMemScreen();
		return 0;
	}
	if (s_fatalMemPending == 3)
	{
		return 0;
	}
	/* An FTP "SITE INSTALL" finished: leave through the normal quit path so
	 * aptExit() chainloads the freshly installed build. */
	if (N3DS_FtpRelaunchDue())
	{
		return 0;
	}
	const u64 aptT0 = svcGetSystemTick();
	const int aptAlive = aptMainLoop();
	NativePerf_AddPollUs(0, (unsigned)(((svcGetSystemTick() - aptT0) * 1000000ull) / SYSCLOCK_ARM11));
	if (!aptAlive)
	{
		/* The system is closing the app (HOME -> Close, power): the GPU is no
		 * longer ours. Not one more frame may wait for it (see s_gpuGone). */
		if (!s_gpuGone)
		{
			s_gpuGone = 1;
			__sync_synchronize();
			N3DS_ExitLog("quit event from the system (GPU gone)");
		}
		return 0;
	}
	return 1;
}
