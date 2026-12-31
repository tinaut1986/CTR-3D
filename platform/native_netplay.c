#include "platform/native_netplay.h"
#include "platform/native_netsock.h"

#include <common.h>

/*
 * Multiplayer between consoles: one player each, all of them running the whole
 * game from the same pads (lockstep). See docs/MULTIPLAYER.md.
 *
 *  - Room: one console hosts, the others find it by broadcast and join. The
 *    host gives out the player numbers and starts the round.
 *  - Round: every console goes back to the main menu with the host's settings
 *    and seed. From there on the game's own menus are used: each console is a
 *    pad, so choosing characters, track or battle rules needs no network code.
 *  - Frames: a frame that runs game logic is numbered. The pad read in frame f
 *    is used in frame f + delay, and frame f runs once the pads of every player
 *    for it are here. Frames spent loading are not numbered (each console takes
 *    its own time); the first numbered frames after a load wait for the rest.
 *  - Packets are UDP: each one repeats all the pads the other side has not
 *    confirmed, so a lost one costs nothing but time.
 *  - Every NETPLAY_HASH_FRAMES the consoles compare a sum of the game's state.
 *    If they differ the host starts a new round (back to the menu, connected).
 */

#define NETPLAY_PORT        17427
#define NETPLAY_MAGIC       0x4e525443u /* "CTRN" */
#define NETPLAY_PROTOCOL    2
#define NETPLAY_BUILD_SIZE  32
#define NETPLAY_RING        128 /* numbered frames kept per player */
#define NETPLAY_SEND_MAX    32  /* pads in one packet */
#define NETPLAY_HASH_FRAMES 32
#define NETPLAY_HASH_KEEP   8
#define NETPLAY_MAX_DELAY   8
#define NETPLAY_TIMEOUT_MS  12000 /* a console says nothing while a file loads */
#define NETPLAY_RESEND_MS   15
#define NETPLAY_MAX_RESTART 2
/* The round's pace (g_lockstep60), see NetPlay_HostPace. */
#define NETPLAY_LOAD_FRAMES 64
/* Average work of a frame, skipped pictures included, that is too much for 60. A console
 * that just keeps up by skipping has no idle time left: 16.7 ms. */
#define NETPLAY_LOAD_US     17300u
#define NETPLAY_SLOW_FRAMES 300    /* frames at 30 before 60 is tried again: 10 s, doubled each time */
#define NETPLAY_SLOW_MAX    2400
#define NETPLAY_FAST_FRAMES 3600   /* 60 held for a minute: the next fall is a first one */

enum
{
	NETMSG_FIND = 1,
	NETMSG_ROOM,
	NETMSG_JOIN,
	NETMSG_REFUSE,
	NETMSG_LOBBY,
	NETMSG_START,
	NETMSG_GAME,
	NETMSG_BYE
};

struct NetMsgHeader
{
	u32 magic;
	u8 protocol;
	u8 type;
	u8 round;
	u8 arg; /* ROOM: players. REFUSE: reason. LOBBY, START: the receiver's number */
};

struct NetMsgHello /* FIND, ROOM, JOIN */
{
	struct NetMsgHeader h;
	char name[NETPLAY_NAME_SIZE];
	char build[NETPLAY_BUILD_SIZE];
};

struct NetMsgLobby
{
	struct NetMsgHeader h;
	u8 count;
	u8 playing;
	u8 pad[2];
	char name[NETPLAY_MAX_PLAYERS][NETPLAY_NAME_SIZE];
};

/* What the menus and the race read that a console may have changed before. */
struct NetPlaySettings
{
	u32 unlocks[2];
	u32 cheats;
	s32 battleLifeLimit;
	s32 originalEventTime;
	s32 arcadeDifficulty;
	s32 numLaps;
	s16 characterIDs[8];
	u8 battleSetup[sizeof(((struct GameTracker *)0)->battleSetup)];
};

struct NetMsgStart
{
	struct NetMsgHeader h;
	u32 seed;
	u8 count;
	u8 pad[3];
	struct NetSockAddr addr[NETPLAY_MAX_PLAYERS]; /* [0], the host, is empty */
	struct NetPlaySettings settings;
};

#define NETPAD_SIXTY 1 /* the host's pad: this frame is at the 60 Hz pace */
#define NETPAD_SLOW  2 /* its console does not keep up with 60 */

struct NetPad
{
	u8 id;
	u8 pace;
	u8 buttons[2];
	u8 analog[4];
};

struct NetMsgGame
{
	struct NetMsgHeader h;
	u32 need;  /* first of the receiver's frames that has not arrived */
	u32 first; /* frame of pads[0] */
	u32 hashFrame;
	u32 hash;
	u32 time;
	u32 echo; /* the receiver's last `time`, plus how long we had it */
	u8 count;
	u8 pad[3];
	struct NetPad pads[NETPLAY_SEND_MAX];
};

struct NetPeer
{
	struct NetSockAddr addr;
	u32 heard; /* ms of the last packet */
	u32 have;  /* its pads are here up to this frame, not included */
	u32 acked; /* and ours are there up to this one */
	u32 time;  /* its clock in the last packet, and ours then */
	u32 timeHere;
	int inRound; /* it has started the round */
	u32 hashFrame;
	u32 hash;
	int hashPending;
};

struct NetPlay
{
	struct NetPlayStatus status;
	unsigned revision;
	char build[NETPLAY_BUILD_SIZE];
	struct NetPeer peer[NETPLAY_MAX_PLAYERS];
	struct NetSockAddr room[NETPLAY_MAX_ROOMS];
	u32 roomHeard[NETPLAY_MAX_ROOMS];
	struct NetSockAddr host;
	u32 lastTimer;

	u8 round;
	int restarts;
	int entering; /* on the way to the menu where the round starts */
	int menuRequested;
	int settingsReady;
	int running; /* frames are being numbered */
	int leaving; /* the round is over: back to the menu, alone */
	u32 seed;
	u32 levels; /* levels started in this round */
	struct NetPlaySettings settings;
	struct NetPlaySettings own;
	int ownSaved;

	u32 frame;
	int delay;
	struct NetPad pads[NETPLAY_MAX_PLAYERS][NETPLAY_RING];
	u32 hashFrame[NETPLAY_HASH_KEEP];
	u32 hash[NETPLAY_HASH_KEEP];
	u32 lastHashFrame;
	u32 lastSend;
	u32 pingMin;
	u32 pingSamples;

	u32 loadUs; /* this console's work since loadFrames was 0, at 60 */
	u32 loadFrames;
	int loadHigh;
	int slow;
	int sixty; /* host: the pace of the pads being made */
	u32 paceFrame; /* host: the frame it last changed in */
	u32 slowFrames;
};

global_variable struct NetPlay s_net;
global_variable int s_netPort = NETPLAY_PORT;

#if defined(CTR_INTERNAL) && !defined(__3DS__)
#define NETPLAY_SIM 1
#else
#define NETPLAY_SIM 0
#endif

/* ---- sending ------------------------------------------------------------ */

#if NETPLAY_SIM
/* --net-sim: a bad network, for the tests on the PC. */
struct NetSimPacket
{
	u32 due;
	int size;
	struct NetSockAddr to;
	u8 data[1024];
};
global_variable struct NetSimPacket s_netSim[256];
global_variable int s_netSimDelay, s_netSimJitter, s_netSimLoss;
global_variable u32 s_netSimSeed = 12345;

internal u32 NetSim_Random(void)
{
	/* Not rand(): that one belongs to the game. */
	s_netSimSeed = (s_netSimSeed * 1664525u) + 1013904223u;
	return s_netSimSeed >> 8;
}

internal void NetSim_Flush(void)
{
	const u32 now = NetSock_Ms();

	for (int i = 0; i < 256; i++)
	{
		if ((s_netSim[i].size > 0) && ((s32)(now - s_netSim[i].due) >= 0))
		{
			NetSock_Send(&s_netSim[i].to, s_netSim[i].data, s_netSim[i].size);
			s_netSim[i].size = 0;
		}
	}
}
#endif

internal void NetPlay_Send(const struct NetSockAddr *to, const void *data, int size)
{
	if (to->port == 0)
	{
		return;
	}
#if NETPLAY_SIM
	if ((s_netSimDelay | s_netSimJitter | s_netSimLoss) != 0)
	{
		if ((int)(NetSim_Random() % 100u) < s_netSimLoss)
		{
			return;
		}
		for (int i = 0; i < 256; i++)
		{
			if ((s_netSim[i].size == 0) && (size <= (int)sizeof(s_netSim[i].data)))
			{
				s_netSim[i].due = NetSock_Ms() + (u32)s_netSimDelay + ((s_netSimJitter > 0) ? (NetSim_Random() % (u32)s_netSimJitter) : 0u);
				s_netSim[i].to = *to;
				s_netSim[i].size = size;
				memcpy(s_netSim[i].data, data, (size_t)size);
				break;
			}
		}
		return;
	}
#endif
	NetSock_Send(to, data, size);
}

internal struct NetMsgHeader NetPlay_Header(int type, int arg)
{
	struct NetMsgHeader h;

	h.magic = NETPLAY_MAGIC;
	h.protocol = NETPLAY_PROTOCOL;
	h.type = (u8)type;
	h.round = s_net.round;
	h.arg = (u8)arg;
	return h;
}

internal void NetPlay_MakeHello(struct NetMsgHello *m, int type, int arg)
{
	memset(m, 0, sizeof(*m));
	m->h = NetPlay_Header(type, arg);
	memcpy(m->name, s_net.status.name[s_net.status.self], sizeof(m->name));
	memcpy(m->build, s_net.build, sizeof(m->build));
}

internal void NetPlay_SendShort(const struct NetSockAddr *to, int type, int arg)
{
	struct NetMsgHeader h = NetPlay_Header(type, arg);

	NetPlay_Send(to, &h, sizeof(h));
}

internal void NetPlay_SendLobby(int player)
{
	struct NetMsgLobby m;

	memset(&m, 0, sizeof(m));
	m.h = NetPlay_Header(NETMSG_LOBBY, player);
	m.count = (u8)s_net.status.players;
	m.playing = s_net.status.state == NETPLAY_PLAYING;
	memcpy(m.name, s_net.status.name, sizeof(m.name));
	NetPlay_Send(&s_net.peer[player].addr, &m, sizeof(m));
}

internal void NetPlay_SendStart(int player)
{
	struct NetMsgStart m;

	memset(&m, 0, sizeof(m));
	m.h = NetPlay_Header(NETMSG_START, player);
	m.seed = s_net.seed;
	m.count = (u8)s_net.status.players;
	for (int i = 1; i < s_net.status.players; i++)
	{
		m.addr[i] = s_net.peer[i].addr;
	}
	m.settings = s_net.settings;
	NetPlay_Send(&s_net.peer[player].addr, &m, sizeof(m));
}

internal void NetPlay_SendGame(int player)
{
	struct NetPeer *peer = &s_net.peer[player];
	const u32 made = s_net.peer[s_net.status.self].have;
	const u32 now = NetSock_Ms();
	struct NetMsgGame m;
	u32 count = made - peer->acked;

	if (count > NETPLAY_SEND_MAX)
	{
		count = NETPLAY_SEND_MAX;
	}
	memset(&m, 0, sizeof(m));
	m.h = NetPlay_Header(NETMSG_GAME, s_net.status.self);
	m.need = peer->have;
	m.first = peer->acked;
	m.count = (u8)count;
	m.hashFrame = s_net.lastHashFrame;
	m.hash = s_net.hash[(s_net.lastHashFrame / NETPLAY_HASH_FRAMES) % NETPLAY_HASH_KEEP];
	m.time = now;
	m.echo = (peer->timeHere != 0) ? (peer->time + (now - peer->timeHere)) : 0;
	for (u32 i = 0; i < count; i++)
	{
		m.pads[i] = s_net.pads[s_net.status.self][(m.first + i) % NETPLAY_RING];
	}
	NetPlay_Send(&peer->addr, &m, (int)(offsetof(struct NetMsgGame, pads) + (count * sizeof(struct NetPad))));
}

internal void NetPlay_SendGameAll(void)
{
	for (int i = 0; i < s_net.status.players; i++)
	{
		if (i != s_net.status.self)
		{
			NetPlay_SendGame(i);
		}
	}
	s_net.lastSend = NetSock_Ms();
}

/* ---- the round ---------------------------------------------------------- */

internal void NetPlay_Changed(void)
{
	s_net.revision++;
}

internal void NetPlay_SetState(int state)
{
	s_net.status.state = state;
	NetPlay_Changed();
}

internal void NetPlay_ReadSettings(struct NetPlaySettings *s)
{
	struct GameTracker *gGT = sdata->gGT;

	memset(s, 0, sizeof(*s));
	s->unlocks[0] = sdata->gameProgress.unlocks[0];
	s->unlocks[1] = sdata->gameProgress.unlocks[1];
	s->cheats = gGT->gameMode2 & CHEAT_ALL;
	s->battleLifeLimit = gGT->battleLifeLimit;
	s->originalEventTime = gGT->originalEventTime;
	s->arcadeDifficulty = gGT->arcadeDifficulty;
	s->numLaps = gGT->numLaps;
	for (int i = 0; i < 8; i++)
	{
		s->characterIDs[i] = data.characterIDs[i];
	}
	memcpy(s->battleSetup, &gGT->battleSetup, sizeof(s->battleSetup));
}

internal void NetPlay_WriteSettings(const struct NetPlaySettings *s)
{
	struct GameTracker *gGT = sdata->gGT;

	sdata->gameProgress.unlocks[0] = s->unlocks[0];
	sdata->gameProgress.unlocks[1] = s->unlocks[1];
	gGT->gameMode2 = (gGT->gameMode2 & ~CHEAT_ALL) | (s->cheats & CHEAT_ALL);
	gGT->battleLifeLimit = s->battleLifeLimit;
	gGT->originalEventTime = s->originalEventTime;
	gGT->arcadeDifficulty = s->arcadeDifficulty;
	gGT->numLaps = (s8)s->numLaps;
	for (int i = 0; i < 8; i++)
	{
		data.characterIDs[i] = s->characterIDs[i] & 0xf;
	}
	memcpy(&gGT->battleSetup, s->battleSetup, sizeof(s->battleSetup));
}

/* The way out of the pause menu ("quit"). */
internal void NetPlay_GoToMenu(void)
{
	struct GameTracker *gGT = sdata->gGT;

	sdata->Loading.OnBegin.AddBitsConfig0 |= MAIN_MENU;
	sdata->Loading.OnBegin.RemBitsConfig0 |= ADVENTURE_ARENA;
	sdata->mainMenuState = MAIN_MENU_TITLE;
	gGT->gameMode1 &= ~PAUSE_ALL;
	gGT->boolDemoMode = 0;
	gGT->numPlyrNextGame = 1;
	MainRaceTrack_RequestLoad(MAIN_MENU_LEVEL);
}

internal int NetPlay_CanLoad(void)
{
	return (sdata->Loading.stage == LOAD_IDLE) && (sdata->mainGameState == 3);
}

internal void NetPlay_InstallPads(const struct NetPad *pads)
{
	struct PlatformInputPadSnapshot out[PLATFORM_INPUT_PAD_COUNT];

	memset(out, 0, sizeof(out));
	for (int i = 0; i < PLATFORM_INPUT_PAD_COUNT; i++)
	{
		memset(out[i].buttons, 0xff, sizeof(out[i].buttons));
		memset(out[i].analog, 0x80, sizeof(out[i].analog));
		if (i >= s_net.status.players)
		{
			out[i].status = 0xff;
			out[i].id = 0xff;
			continue;
		}
		out[i].connected = 1;
		out[i].id = 0x41;
		if (pads != NULL)
		{
			out[i].id = (pads[i].id == 0x73) ? 0x73 : 0x41;
			memcpy(out[i].buttons, pads[i].buttons, sizeof(out[i].buttons));
			memcpy(out[i].analog, pads[i].analog, sizeof(out[i].analog));
		}
	}
	Platform_InputInstallPadSnapshots(out, PLATFORM_INPUT_PAD_COUNT);
}

internal void NetPlay_BeginRound(void)
{
	const u32 now = NetSock_Ms();

	if (!s_net.ownSaved)
	{
		NetPlay_ReadSettings(&s_net.own);
		s_net.ownSaved = 1;
	}
	s_net.entering = 1;
	s_net.menuRequested = 0;
	s_net.settingsReady = 0;
	s_net.running = 0;
	s_net.leaving = 0;
	s_net.levels = 0;
	s_net.frame = 0;
	s_net.delay = 2;
	s_net.pingMin = ~0u;
	s_net.pingSamples = 0;
	s_net.loadUs = 0;
	s_net.loadFrames = 0;
	s_net.loadHigh = 0;
	s_net.slow = 0;
	s_net.sixty = 1;
	s_net.paceFrame = 0;
	s_net.slowFrames = NETPLAY_SLOW_FRAMES;
	g_lockstep60 = 0;
	s_net.lastHashFrame = 0;
	memset(s_net.hashFrame, 0, sizeof(s_net.hashFrame));
	memset(s_net.hash, 0, sizeof(s_net.hash));
	for (int i = 0; i < NETPLAY_MAX_PLAYERS; i++)
	{
		struct NetPeer *peer = &s_net.peer[i];

		peer->heard = now;
		peer->have = 0;
		peer->acked = 0;
		peer->time = 0;
		peer->timeHere = 0;
		peer->inRound = 0;
		peer->hashFrame = 0;
		peer->hashPending = 0;
	}
	s_net.status.endReason = NETPLAY_END_NONE;
	NetPlay_SetState(NETPLAY_PLAYING);
	Platform_LogWarn("[CTR 3D] net: round %d, player %d of %d\n", s_net.round, s_net.status.self + 1, s_net.status.players);
}

/* The round is over for us; the game goes back to its menu when it can. */
internal void NetPlay_EndRound(int state, int reason)
{
	if (s_net.status.state == NETPLAY_PLAYING)
	{
		s_net.leaving = 1;
		s_net.menuRequested = 0;
		Platform_LogWarn("[CTR 3D] net: round over at frame %u (reason %d)\n", (unsigned)s_net.frame, reason);
	}
	s_net.entering = 0;
	s_net.running = 0;
	s_net.status.waiting = 0;
	s_net.status.endReason = reason;
	NetPlay_SetState(state);
}

internal void NetPlay_Close(int reason)
{
	NetPlay_EndRound(NETPLAY_OFF, reason);
	NetSock_Close();
}

/* Host: a new round, for the first time or after the games drifted apart. */
internal void NetPlay_HostRound(void)
{
	if (s_net.ownSaved)
	{
		s_net.settings = s_net.own;
	}
	else
	{
		NetPlay_ReadSettings(&s_net.settings);
	}
	s_net.round++;
	s_net.seed = (NetSock_Ms() * 2654435761u) ^ s_net.round;
	NetPlay_BeginRound();
	for (int i = 1; i < s_net.status.players; i++)
	{
		NetPlay_SendStart(i);
	}
}

internal void NetPlay_HostRemove(int player, int reason)
{
	for (int i = player; i < (s_net.status.players - 1); i++)
	{
		s_net.peer[i] = s_net.peer[i + 1];
		memcpy(s_net.status.name[i], s_net.status.name[i + 1], NETPLAY_NAME_SIZE);
	}
	s_net.status.players--;
	NetPlay_EndRound(NETPLAY_LOBBY, reason);
	for (int i = 1; i < s_net.status.players; i++)
	{
		NetPlay_SendLobby(i);
	}
}

/* ---- receiving ---------------------------------------------------------- */

internal int NetPlay_SameAddr(const struct NetSockAddr *a, const struct NetSockAddr *b)
{
	return (a->ip == b->ip) && (a->port == b->port);
}

internal int NetPlay_FindPeer(const struct NetSockAddr *from)
{
	for (int i = 0; i < s_net.status.players; i++)
	{
		if ((i != s_net.status.self) && NetPlay_SameAddr(from, &s_net.peer[i].addr))
		{
			return i;
		}
	}
	return -1;
}

internal void NetPlay_CopyName(char *dst, const char *src)
{
	int i;

	for (i = 0; (i < (NETPLAY_NAME_SIZE - 1)) && (src[i] != '\0'); i++)
	{
		dst[i] = ((src[i] >= 0x20) && (src[i] < 0x7f)) ? src[i] : '?';
	}
	memset(dst + i, 0, (size_t)(NETPLAY_NAME_SIZE - i));
}

internal void NetPlay_OnRoom(const struct NetSockAddr *from, const struct NetMsgHello *m)
{
	int slot = -1;

	if (s_net.status.state != NETPLAY_SEARCHING)
	{
		return;
	}
	for (int i = 0; i < s_net.status.rooms; i++)
	{
		if (NetPlay_SameAddr(from, &s_net.room[i]))
		{
			slot = i;
		}
	}
	if (slot < 0)
	{
		if (s_net.status.rooms >= NETPLAY_MAX_ROOMS)
		{
			return;
		}
		slot = s_net.status.rooms++;
		s_net.room[slot] = *from;
		NetPlay_CopyName(s_net.status.roomName[slot], m->name);
		s_net.status.roomPlayers[slot] = -1;
	}
	s_net.roomHeard[slot] = NetSock_Ms();
	if (s_net.status.roomPlayers[slot] != m->h.arg)
	{
		s_net.status.roomPlayers[slot] = m->h.arg;
		NetPlay_Changed();
	}
}

internal void NetPlay_OnJoin(const struct NetSockAddr *from, const struct NetMsgHello *m)
{
	int player = NetPlay_FindPeer(from);

	if (!s_net.status.isHost)
	{
		return;
	}
	if (memcmp(m->build, s_net.build, sizeof(m->build)) != 0)
	{
		NetPlay_SendShort(from, NETMSG_REFUSE, NETPLAY_END_VERSION);
		return;
	}
	if (player < 0)
	{
		if ((s_net.status.state != NETPLAY_LOBBY) || (s_net.status.players >= NETPLAY_MAX_PLAYERS))
		{
			NetPlay_SendShort(from, NETMSG_REFUSE, NETPLAY_END_FULL);
			return;
		}
		player = s_net.status.players++;
		memset(&s_net.peer[player], 0, sizeof(s_net.peer[player]));
		s_net.peer[player].addr = *from;
		NetPlay_CopyName(s_net.status.name[player], m->name);
		s_net.status.endReason = NETPLAY_END_NONE;
		NetPlay_Changed();
	}
	s_net.peer[player].heard = NetSock_Ms();
	NetPlay_SendLobby(player);
}

internal void NetPlay_OnLobby(const struct NetSockAddr *from, const struct NetMsgLobby *m)
{
	const int state = s_net.status.state;

	if (s_net.status.isHost || (state < NETPLAY_JOINING) || !NetPlay_SameAddr(from, &s_net.host) || (m->count < 2) ||
	    (m->count > NETPLAY_MAX_PLAYERS) || (m->h.arg < 1) || (m->h.arg >= m->count))
	{
		return;
	}
	s_net.peer[0].heard = NetSock_Ms();
	if (state == NETPLAY_PLAYING)
	{
		/* The host closed this round; an old packet has another number. */
		if (m->playing || (m->h.round != s_net.round))
		{
			return;
		}
		NetPlay_EndRound(NETPLAY_LOBBY, NETPLAY_END_LEFT);
	}
	else if (state == NETPLAY_JOINING)
	{
		s_net.round = m->h.round;
		NetPlay_SetState(NETPLAY_LOBBY);
	}
	if ((s_net.status.players != m->count) || (s_net.status.self != m->h.arg) || (memcmp(s_net.status.name, m->name, sizeof(m->name)) != 0))
	{
		s_net.status.players = m->count;
		s_net.status.self = m->h.arg;
		for (int i = 0; i < NETPLAY_MAX_PLAYERS; i++)
		{
			NetPlay_CopyName(s_net.status.name[i], m->name[i]);
		}
		NetPlay_Changed();
	}
}

internal void NetPlay_OnStart(const struct NetSockAddr *from, const struct NetMsgStart *m)
{
	if (s_net.status.isHost || (s_net.status.state < NETPLAY_LOBBY) || !NetPlay_SameAddr(from, &s_net.host) || (m->h.round == s_net.round) ||
	    (m->count < 2) || (m->count > NETPLAY_MAX_PLAYERS) || (m->h.arg < 1) || (m->h.arg >= m->count))
	{
		return;
	}
	s_net.round = m->h.round;
	s_net.seed = m->seed;
	s_net.settings = m->settings;
	s_net.status.players = m->count;
	s_net.status.self = m->h.arg;
	for (int i = 1; i < m->count; i++)
	{
		s_net.peer[i].addr = m->addr[i];
	}
	s_net.peer[0].addr = *from;
	NetPlay_BeginRound();
}

internal void NetPlay_OnGame(const struct NetSockAddr *from, const struct NetMsgGame *m, int size)
{
	const int player = NetPlay_FindPeer(from);
	const u32 now = NetSock_Ms();
	struct NetPeer *peer;

	if ((player < 0) || (s_net.status.state != NETPLAY_PLAYING) || (m->h.round != s_net.round) || (m->count > NETPLAY_SEND_MAX) ||
	    (size < (int)(offsetof(struct NetMsgGame, pads) + (m->count * sizeof(struct NetPad)))))
	{
		return;
	}
	peer = &s_net.peer[player];
	peer->heard = now;
	peer->inRound = 1;

	/* Packets can arrive out of order: only news count. */
	if ((m->need > peer->acked) && (m->need <= s_net.peer[s_net.status.self].have))
	{
		peer->acked = m->need;
	}
	for (u32 i = 0; i < m->count; i++)
	{
		if (((m->first + i) == peer->have) && (peer->have < (s_net.frame + (NETPLAY_RING / 2))))
		{
			s_net.pads[player][peer->have % NETPLAY_RING] = m->pads[i];
			peer->have++;
		}
	}
	if ((peer->timeHere == 0) || ((s32)(m->time - peer->time) > 0))
	{
		peer->time = m->time;
		peer->timeHere = now;
	}
	if (m->echo != 0)
	{
		const u32 ping = now - m->echo;

		if (ping < s_net.pingMin)
		{
			s_net.pingMin = ping;
		}
		s_net.pingSamples++;
	}
	if (m->hashFrame > peer->hashFrame)
	{
		peer->hashFrame = m->hashFrame;
		peer->hash = m->hash;
		peer->hashPending = 1;
	}
}

internal void NetPlay_OnBye(const struct NetSockAddr *from, const struct NetMsgHeader *h)
{
	const int player = NetPlay_FindPeer(from);

	if (s_net.status.isHost)
	{
		if (player > 0)
		{
			NetPlay_HostRemove(player, NETPLAY_END_LEFT);
		}
	}
	else if ((s_net.status.state >= NETPLAY_JOINING) && NetPlay_SameAddr(from, &s_net.host))
	{
		NetPlay_Close((h->type == NETMSG_REFUSE) ? h->arg : NETPLAY_END_LEFT);
	}
}

internal void NetPlay_Receive(void)
{
	union
	{
		struct NetMsgHeader h;
		struct NetMsgHello hello;
		struct NetMsgLobby lobby;
		struct NetMsgStart start;
		struct NetMsgGame game;
		u8 bytes[1024];
	} m;
	struct NetSockAddr from;
	int size;

#if NETPLAY_SIM
	NetSim_Flush();
#endif
	/* The limit: a flood must not stop the game. */
	for (int i = 0; (i < 64) && ((size = NetSock_Receive(&from, &m, sizeof(m))) > 0); i++)
	{
		if ((size < (int)sizeof(m.h)) || (m.h.magic != NETPLAY_MAGIC))
		{
			continue;
		}
		if (m.h.protocol != NETPLAY_PROTOCOL)
		{
			if (m.h.type == NETMSG_JOIN)
			{
				NetPlay_SendShort(&from, NETMSG_REFUSE, NETPLAY_END_VERSION);
			}
			continue;
		}
		switch (m.h.type)
		{
		case NETMSG_FIND:
			if (s_net.status.isHost && (s_net.status.state == NETPLAY_LOBBY))
			{
				struct NetMsgHello room;

				NetPlay_MakeHello(&room, NETMSG_ROOM, s_net.status.players);
				NetPlay_Send(&from, &room, sizeof(room));
			}
			break;
		case NETMSG_ROOM:
			if (size >= (int)sizeof(m.hello))
			{
				NetPlay_OnRoom(&from, &m.hello);
			}
			break;
		case NETMSG_JOIN:
			if (size >= (int)sizeof(m.hello))
			{
				NetPlay_OnJoin(&from, &m.hello);
			}
			break;
		case NETMSG_LOBBY:
			if (size >= (int)sizeof(m.lobby))
			{
				NetPlay_OnLobby(&from, &m.lobby);
			}
			break;
		case NETMSG_START:
			if (size >= (int)sizeof(m.start))
			{
				NetPlay_OnStart(&from, &m.start);
			}
			break;
		case NETMSG_GAME:
			if (size >= (int)offsetof(struct NetMsgGame, pads))
			{
				NetPlay_OnGame(&from, &m.game, size);
			}
			break;
		case NETMSG_REFUSE:
		case NETMSG_BYE:
			NetPlay_OnBye(&from, &m.h);
			break;
		}
	}
}

/* Everything that goes by the clock. */
internal void NetPlay_Timers(void)
{
	const u32 now = NetSock_Ms();
	const int state = s_net.status.state;
	const int tick = (now - s_net.lastTimer) >= 250u;

	if (tick)
	{
		s_net.lastTimer = now;
	}

	if (state == NETPLAY_SEARCHING)
	{
		struct NetMsgHello m;

		if (!tick)
		{
			return;
		}
		NetPlay_MakeHello(&m, NETMSG_FIND, 0);
		NetSock_Broadcast(s_netPort, &m, sizeof(m));
		for (int i = 0; i < s_net.status.rooms; i++)
		{
			if ((now - s_net.roomHeard[i]) > 3000u)
			{
				const int last = --s_net.status.rooms;

				s_net.room[i] = s_net.room[last];
				s_net.roomHeard[i] = s_net.roomHeard[last];
				s_net.status.roomPlayers[i] = s_net.status.roomPlayers[last];
				memmove(s_net.status.roomName[i], s_net.status.roomName[last], NETPLAY_NAME_SIZE);
				NetPlay_Changed();
			}
		}
		return;
	}
	if (state < NETPLAY_JOINING)
	{
		return;
	}

	if (tick && !s_net.status.isHost && (state != NETPLAY_PLAYING))
	{
		struct NetMsgHello m;

		NetPlay_MakeHello(&m, NETMSG_JOIN, 0);
		NetPlay_Send(&s_net.host, &m, sizeof(m));
	}
	if (tick && s_net.status.isHost && (state == NETPLAY_PLAYING))
	{
		for (int i = 1; i < s_net.status.players; i++)
		{
			if (!s_net.peer[i].inRound)
			{
				NetPlay_SendStart(i);
			}
		}
	}
	for (int i = 0; i < s_net.status.players; i++)
	{
		if ((i == s_net.status.self) || ((now - s_net.peer[i].heard) <= NETPLAY_TIMEOUT_MS))
		{
			continue;
		}
		if (s_net.status.isHost)
		{
			NetPlay_SendShort(&s_net.peer[i].addr, NETMSG_BYE, 0);
			NetPlay_HostRemove(i, NETPLAY_END_TIMEOUT);
			return;
		}
		/* In the lobby a client only hears the host. */
		if ((i == 0) || (state == NETPLAY_PLAYING))
		{
			NetPlay_SendShort(&s_net.host, NETMSG_BYE, 0);
			NetPlay_Close(NETPLAY_END_TIMEOUT);
			return;
		}
	}
}

/* ---- each game frame ---------------------------------------------------- */

internal void NetPlay_CheckHashes(void)
{
	for (int i = 0; i < s_net.status.players; i++)
	{
		struct NetPeer *peer = &s_net.peer[i];
		const int slot = (int)((peer->hashFrame / NETPLAY_HASH_FRAMES) % NETPLAY_HASH_KEEP);

		if ((i == s_net.status.self) || !peer->hashPending || (peer->hashFrame > s_net.lastHashFrame))
		{
			continue;
		}
		peer->hashPending = 0;
		if ((s_net.hashFrame[slot] != peer->hashFrame) || (s_net.hash[slot] == peer->hash))
		{
			continue;
		}
		Platform_LogWarn("[CTR 3D] net: player %d differs at frame %u (%08x, ours %08x)\n", i + 1, (unsigned)peer->hashFrame, (unsigned)peer->hash,
		                 (unsigned)s_net.hash[slot]);
		if (!s_net.status.isHost)
		{
			continue; /* the host sees it too, and decides */
		}
		if (s_net.restarts++ < NETPLAY_MAX_RESTART)
		{
			NetPlay_HostRound();
			return;
		}
		NetPlay_EndRound(NETPLAY_LOBBY, NETPLAY_END_DESYNC);
		for (int p = 1; p < s_net.status.players; p++)
		{
			NetPlay_SendLobby(p);
		}
		return;
	}
}

#ifdef CTR_INTERNAL
/* The values behind the first sum, one line a frame at the start of a round. */
internal void NetPlay_TraceFrame(void)
{
	struct GameTracker *gGT = sdata->gGT;

	Platform_LogWarn("[NETTRACE] %u seed %08x rnd %x adv %x %x dead %08x t %d el %d tl %d gm %x %x pads %d %d\n", (unsigned)s_net.frame, (unsigned)PSX_BIOS_GetRandSeed(),
	                 (unsigned)sdata->randomNumber, (unsigned)sdata->advRng.state0, (unsigned)sdata->advRng.state1, *(unsigned *)&gGT->deadcoed_struct,
	                 (int)gGT->timer, (int)gGT->elapsedEventTime, (int)gGT->trafficLightsTimer, (unsigned)gGT->gameMode1, (unsigned)gGT->gameMode2, (int)sdata->gGamepads->gamepad[0].buttonsHeldCurrFrame,
	                 (int)sdata->gGamepads->gamepad[1].buttonsHeldCurrFrame);
}
#endif

#ifdef CTR_INTERNAL
int g_netAutoPad = 0; /* dumpreq netauto: this console plays by itself */

/* X through the menus, then a simple driver. */
internal void NetPlay_AutoPad(struct PlatformInputPadSnapshot *pad)
{
	const int menu = (sdata->gGT->gameMode1 & MAIN_MENU) != 0;

	if (!g_netAutoPad)
	{
		return;
	}
	if (!menu && (sdata->Loading.stage == LOAD_IDLE) && ((sdata->gGT->gameMode1 & (END_OF_RACE | PAUSE_ALL)) == 0))
	{
		NativeMpTest_Drive(sdata->gGT, s_net.status.self, (unsigned)sdata->frameCounter, pad);
	}
	else if ((s_net.frame > 520u) && ((s_net.frame % 20u) < 4u))
	{
		pad->buttons[1] &= (u8)~0x40;
	}
}

/* Speed and waits, one line every 128 frames: no need to ask the console. */
internal void NetPlay_TraceWait(u32 waited)
{
	static u32 s_start, s_total, s_worst;

	s_total += waited;
	s_worst = (waited > s_worst) ? waited : s_worst;
	if ((s_net.frame % 128u) != 0)
	{
		return;
	}
	Platform_LogWarn("[NETTRACE] %u level %d: 128 frames in %u ms, waited %u, worst %u, delay %d\n", (unsigned)s_net.frame, (int)sdata->gGT->levelID,
	                 (unsigned)(NetSock_Ms() - s_start), (unsigned)s_total, (unsigned)s_worst, (int)s_net.delay);
	s_start = NetSock_Ms();
	s_total = 0;
	s_worst = 0;
}
#endif

internal void NetPlay_MakeHash(void)
{
	const int slot = (int)((s_net.frame / NETPLAY_HASH_FRAMES) % NETPLAY_HASH_KEEP);
	u32 sums[LOCKSTEP_HASH_PARTS];

	Lockstep_Hash(sdata->gGT, sums);
	s_net.hashFrame[slot] = s_net.frame;
	s_net.hash[slot] = (sums[0] * 31u) ^ sums[1];
	s_net.lastHashFrame = s_net.frame;
}

internal int NetPlay_HavePads(void)
{
	for (int i = 0; i < s_net.status.players; i++)
	{
		if (s_net.peer[i].have <= s_net.frame)
		{
			return 0;
		}
	}
	return 1;
}

internal void NetPlay_ReadOwnPad(void)
{
	struct NetPeer *own = &s_net.peer[s_net.status.self];
	struct PlatformInputPadSnapshot pad;
	struct NetPad net;

	Platform_InputReadOwnPad(&pad);
#if !defined(__3DS__)
	NativeMenu_FilterPad(&pad);
#endif
#ifdef CTR_INTERNAL
	NetPlay_AutoPad(&pad);
#endif
#if NETPLAY_SIM
	NativeMpTest_NetPad(s_net.frame, s_net.status.self, &pad);
	s_net.slow = NativeMpTest_NetSlow(s_net.frame, s_net.slow);
#endif
	net.id = pad.id;
	net.pace = (u8)(((s_net.status.isHost && s_net.sixty) ? NETPAD_SIXTY : 0) | (s_net.slow ? NETPAD_SLOW : 0));
	memcpy(net.buttons, pad.buttons, sizeof(net.buttons));
	memcpy(net.analog, pad.analog, sizeof(net.analog));

	/* More delay repeats the pad, less delay drops one. */
	while (own->have <= (s_net.frame + (u32)s_net.delay))
	{
		s_net.pads[s_net.status.self][own->have % NETPLAY_RING] = net;
		own->have++;
	}
}

/*
 * The pace travels in the pads, so every console changes it in the same frame.
 * At 60 each console skips the pictures it has no time for, and the race keeps
 * its speed. Only when one cannot even do that (NetPlay_NoteWork) does the host
 * take the round down to 30, and tries 60 again later, each time later.
 */
extern int g_dbg_frameCap; /* n3ds_framepace.c: 1 = the player wants 30 */

internal void NetPlay_HostPace(const struct NetPad *pads)
{
	int slow = 0;

	for (int i = 0; i < s_net.status.players; i++)
	{
		slow |= (pads[i].pace & NETPAD_SLOW) != 0;
	}
	if (g_dbg_frameCap == 1)
	{
		s_net.sixty = 0; /* the host's own option: 30 */
		return;
	}
	if (s_net.sixty && slow && g_lockstep60)
	{
		if ((s_net.frame - s_net.paceFrame) > NETPLAY_FAST_FRAMES)
		{
			s_net.slowFrames = NETPLAY_SLOW_FRAMES;
		}
		s_net.sixty = 0;
		s_net.paceFrame = s_net.frame;
		Platform_LogWarn("[CTR 3D] net: 30 fps from frame %u\n", (unsigned)s_net.frame);
	}
	else if (!s_net.sixty && ((s_net.frame - s_net.paceFrame) >= s_net.slowFrames))
	{
		s_net.sixty = 1;
		s_net.paceFrame = s_net.frame;
		s_net.slowFrames = ((s_net.slowFrames * 2u) > NETPLAY_SLOW_MAX) ? NETPLAY_SLOW_MAX : (s_net.slowFrames * 2u);
		Platform_LogWarn("[CTR 3D] net: 60 fps from frame %u\n", (unsigned)s_net.frame);
	}
}

void NetPlay_NoteWork(unsigned workUs)
{
	if (!s_net.running || !g_fps60 || (workUs > 250000u))
	{
		s_net.loadUs = 0;
		s_net.loadFrames = 0;
		s_net.slow = 0;
		s_net.loadHigh = 0;
		return;
	}
	s_net.loadUs += workUs;
	s_net.loadFrames++;
	if (s_net.loadFrames >= NETPLAY_LOAD_FRAMES)
	{
		/* Two windows in a row: a passing peak is not worth 10 s at 30. */
		s_net.slow = s_net.loadHigh && ((s_net.loadUs / s_net.loadFrames) > NETPLAY_LOAD_US);
		s_net.loadHigh = (s_net.loadUs / s_net.loadFrames) > NETPLAY_LOAD_US;
#ifdef CTR_INTERNAL
		if ((s_net.frame % 512u) < NETPLAY_LOAD_FRAMES)
		{
			Platform_LogWarn("[NETTRACE] %u work %u us a frame at 60\n", (unsigned)s_net.frame, (unsigned)(s_net.loadUs / s_net.loadFrames));
		}
#endif
		s_net.loadUs = 0;
		s_net.loadFrames = 0;
	}
}

internal void NetPlay_AdjustDelay(void)
{
	/* 66 ms of delay at 30 and 50 at 60, plus the network's. */
	const u32 frameMs = g_fps60 ? 17u : 33u;
	int delay;

	if (s_net.pingSamples < 64)
	{
		return;
	}
	delay = (g_fps60 ? 3 : 2) + (int)((s_net.pingMin / 2u) / frameMs);
	s_net.delay = (delay > NETPLAY_MAX_DELAY) ? NETPLAY_MAX_DELAY : delay;
	if (s_net.status.pingMs != (int)s_net.pingMin)
	{
		s_net.status.pingMs = (int)s_net.pingMin;
		NetPlay_Changed();
	}
	s_net.pingMin = ~0u;
	s_net.pingSamples = 0;
}

/* A numbered frame. 0 = the round ended meanwhile. */
internal int NetPlay_RunFrame(void)
{
	const u8 round = s_net.round;
	const u32 start = NetSock_Ms();
	u32 lastEvents = start;
	struct NetPad pads[NETPLAY_MAX_PLAYERS];

#ifdef CTR_INTERNAL
	if (s_net.frame < 40u)
	{
		NetPlay_TraceFrame();
	}
#endif
	if ((s_net.frame > 0) && ((s_net.frame % NETPLAY_HASH_FRAMES) == 0))
	{
		NetPlay_MakeHash();
	}
	NetPlay_ReadOwnPad();
	NetPlay_SendGameAll();
	NetPlay_CheckHashes();

	while (s_net.running && (s_net.round == round) && !NetPlay_HavePads())
	{
		const u32 now = NetSock_Ms();

		if ((now - s_net.lastSend) >= NETPLAY_RESEND_MS)
		{
			NetPlay_SendGameAll();
		}
		if ((now - lastEvents) >= 100u)
		{
			/* A long wait: keep the system happy, and the player informed. */
			lastEvents = now;
			Platform_PollHostEvents();
			if (!s_net.status.waiting && ((now - start) >= 500u))
			{
				s_net.status.waiting = 1;
				NetPlay_Changed();
			}
		}
		NetSock_SleepMs(1);
		NetPlay_Receive();
		NetPlay_Timers();
	}
	if (!s_net.running || (s_net.round != round))
	{
		return 0;
	}
	if (s_net.status.waiting)
	{
		s_net.status.waiting = 0;
		NetPlay_Changed();
	}
#ifdef CTR_INTERNAL
	NetPlay_TraceWait(NetSock_Ms() - start);
#endif

	for (int i = 0; i < s_net.status.players; i++)
	{
		pads[i] = s_net.pads[i][s_net.frame % NETPLAY_RING];
	}
	Platform_NoteIdleMs(NetSock_Ms() - start);
	NetPlay_InstallPads(pads);
	g_lockstep60 = (pads[0].pace & NETPAD_SIXTY) != 0;
	if (s_net.status.isHost)
	{
		NetPlay_HostPace(pads);
	}
#if NETPLAY_SIM
	NativeMpTest_NetFrame(s_net.frame);
#endif
	s_net.frame++;
	NetPlay_AdjustDelay();
	return 1;
}

int NetPlay_BeginFrame(void)
{
	const int stage = sdata->Loading.stage;

	if ((s_net.status.state == NETPLAY_OFF) && !s_net.leaving)
	{
		return 0;
	}

	NetPlay_Receive();
	NetPlay_Timers();

	if (s_net.running && (sdata->mainGameState == 3) && ((stage == LOAD_IDLE) || (stage == LOAD_REQUESTED) || (stage == LOAD_RESTART)))
	{
		if (NetPlay_RunFrame())
		{
			return 1;
		}
	}
	else if (s_net.running && ((NetSock_Ms() - s_net.lastSend) >= 30u))
	{
		NetPlay_SendGameAll();
	}

	if (s_net.entering && !s_net.menuRequested && NetPlay_CanLoad())
	{
		g_lockstep = 1;
		NetPlay_GoToMenu();
		s_net.menuRequested = 1;
	}
	else if (s_net.entering && s_net.menuRequested && !s_net.settingsReady && (sdata->Loading.stage >= 0))
	{
		/* The old menu is gone and the new one has not read them yet. */
		NetPlay_WriteSettings(&s_net.settings);
		s_net.settingsReady = 1;
	}
	else if (s_net.leaving && !s_net.menuRequested && NetPlay_CanLoad())
	{
		NetPlay_GoToMenu();
		s_net.menuRequested = 1;
	}

	if ((s_net.entering || s_net.leaving) && s_net.menuRequested && (sdata->Loading.stage >= 0) && (sdata->Loading.stage < 3))
	{
		/* From the menu to itself the game keeps the overlay's data, with its
		 * pointers to a title screen that is gone: have it start afresh. */
		sdata->gGT->overlayIndex_Threads = OVERLAY_INDEX_NONE;
	}

	if (s_net.entering || s_net.running || s_net.leaving)
	{
		/* Nobody drives while a console is loading or on its way. */
		NetPlay_InstallPads(NULL);
	}
	return 0;
}

/* Called by Lockstep_RaceStart, before the level's first init code. */
void NetPlay_RaceStart(void)
{
	const int menu = sdata->gGT->levelID == MAIN_MENU_LEVEL;

	if (s_net.entering && s_net.settingsReady && menu)
	{
		struct GameTracker *gGT = sdata->gGT;

		/* Whatever this console was doing (a demo, a cup) must not stay behind:
		 * the menu only clears it when a mode is chosen. */
		gGT->gameMode1 &= GAME_MODE_VIBRATION_MASK | MAIN_MENU | LOADING;
		gGT->gameMode2 &= CHEAT_ALL | LNG_CHANGE | LEV_SWAP | CREDITS | NO_LEV_INSTANCE;
		/* The title's cutscene asks for its next scene; here nobody loads it, and
		 * LOAD_Hub_SwapNow would wait for it forever. */
		gGT->bool_AdvHub_NeedToSwapLEV = 0;
		s_net.entering = 0;
		s_net.running = 1;
		g_ownView = s_net.status.self;
	}
	if (s_net.running)
	{
		g_lockstepSeed = (s_net.seed + (s_net.levels * 7919u)) | 2u;
		s_net.levels++;
	}
	if (s_net.leaving && s_net.menuRequested && menu)
	{
		/* What this console won in the round stays; the host's unlocks go. */
		const u32 won0 = sdata->gameProgress.unlocks[0] & ~s_net.settings.unlocks[0];
		const u32 won1 = sdata->gameProgress.unlocks[1] & ~s_net.settings.unlocks[1];

		s_net.leaving = 0;
		g_ownView = -1;
		g_lockstep = 0;
		g_lockstep60 = 0;
		Platform_InputClearInstalledPadSnapshots();
		if (s_net.settingsReady)
		{
			s_net.own.unlocks[0] |= won0;
			s_net.own.unlocks[1] |= won1;
		}
		if (s_net.ownSaved)
		{
			NetPlay_WriteSettings(&s_net.own);
			s_net.ownSaved = 0;
		}
	}
}

int NetPlay_InRound(void)
{
	return s_net.running || s_net.entering;
}

int NetPlay_VibratePad(int slot)
{
	if (!s_net.running)
	{
		return slot;
	}
	return (slot == s_net.status.self) ? 0 : -1;
}

/* The menus of a round: only what several consoles can play. */
struct MenuRow *NetPlay_MainMenuRows(void)
{
	static struct MenuRow rows2[] = {
	    {LNG_VS, 0, 1, 0, 0}, {LNG_BATTLE, 0, 2, 1, 1}, {LNG_ARCADE, 1, 2, 2, 2}, {RECTMENU_STRING_NONE, 0, 0, 0, 0}};
	static struct MenuRow rows[] = {{LNG_VS, 0, 1, 0, 0}, {LNG_BATTLE, 0, 1, 1, 1}, {RECTMENU_STRING_NONE, 0, 0, 0, 0}};

	return (s_net.status.players == 2) ? rows2 : rows;
}

/* One player per console: the only count to choose, already chosen (pressing
 * down and X at once reaches the locked rows in the original game). */
int NetPlay_PlayerCount(int chosen)
{
	return NetPlay_InRound() ? s_net.status.players : chosen;
}

/* ---- the room ----------------------------------------------------------- */

unsigned NetPlay_Revision(void)
{
	return s_net.revision;
}

void NetPlay_GetStatus(struct NetPlayStatus *out)
{
	*out = s_net.status;
}

internal int NetPlay_Open(int port)
{
	struct NetPlayStatus *status = &s_net.status;

	NetPlay_Leave();
	memset(status, 0, sizeof(*status));
	memset(s_net.peer, 0, sizeof(s_net.peer));
	s_net.round = 0;
	s_net.restarts = 0;
	memset(s_net.build, 0, sizeof(s_net.build));
	snprintf(s_net.build, sizeof(s_net.build), "%s %s", CTR_NATIVE_VERSION, CTR_NATIVE_BUILD_ID);
	if (!NetSock_Open(port))
	{
		status->endReason = NETPLAY_END_NETWORK;
		NetPlay_SetState(NETPLAY_OFF);
		return 0;
	}
	NetSock_HostName(status->name[0], NETPLAY_NAME_SIZE);
	return 1;
}

void NetPlay_Host(void)
{
	if (NetPlay_Open(s_netPort))
	{
		s_net.status.isHost = 1;
		s_net.status.players = 1;
		NetPlay_SetState(NETPLAY_LOBBY);
	}
}

void NetPlay_Search(void)
{
	if (NetPlay_Open(0))
	{
		NetPlay_SetState(NETPLAY_SEARCHING);
	}
}

internal void NetPlay_JoinAddr(const struct NetSockAddr *host)
{
	s_net.host = *host;
	s_net.peer[0].addr = *host;
	s_net.peer[0].heard = NetSock_Ms();
	s_net.status.rooms = 0;
	s_net.status.players = 2; /* the host and us, until it says more */
	s_net.status.self = 1;
	memcpy(s_net.status.name[1], s_net.status.name[0], NETPLAY_NAME_SIZE);
	NetPlay_SetState(NETPLAY_JOINING);
}

void NetPlay_Join(int room)
{
	if ((s_net.status.state == NETPLAY_SEARCHING) && (room >= 0) && (room < s_net.status.rooms))
	{
		const struct NetSockAddr host = s_net.room[room];

		NetPlay_JoinAddr(&host);
	}
}

void NetPlay_Start(void)
{
	if (s_net.status.isHost && (s_net.status.state == NETPLAY_LOBBY) && (s_net.status.players >= 2) && !s_net.leaving)
	{
		s_net.restarts = 0;
		NetPlay_HostRound();
	}
}

void NetPlay_Leave(void)
{
	if (s_net.status.state >= NETPLAY_JOINING)
	{
		for (int i = 0; i < s_net.status.players; i++)
		{
			/* Nobody answers a goodbye: say it more than once. */
			for (int n = 0; (n < 3) && (i != s_net.status.self); n++)
			{
				NetPlay_SendShort(&s_net.peer[i].addr, NETMSG_BYE, 0);
			}
		}
	}
	if (s_net.status.state != NETPLAY_OFF)
	{
		NetPlay_Close(NETPLAY_END_NONE);
	}
}

#if NETPLAY_SIM
/*
 * PC tests:
 *   --net-host N        open a room and start when N consoles are in it
 *   --net-join IP       join that room ("find" looks for one)
 *   --net-port N        another port, for several tests at the same time
 *   --net-sim D,J,L     delay, extra random delay (ms) and lost packets (%)
 */
global_variable int s_netAutoPlayers;
global_variable int s_netAutoFind;
global_variable const char *s_netAutoJoin;

int NetPlay_ConfigureFromArgs(int argc, char **argv)
{
	for (int i = 1; (i + 1) < argc; i++)
	{
		if (strcmp(argv[i], "--net-host") == 0)
		{
			s_netAutoPlayers = atoi(argv[i + 1]);
		}
		else if (strcmp(argv[i], "--net-join") == 0)
		{
			s_netAutoJoin = argv[i + 1];
			s_netAutoFind = strcmp(argv[i + 1], "find") == 0;
		}
		else if (strcmp(argv[i], "--net-port") == 0)
		{
			s_netPort = atoi(argv[i + 1]);
		}
		else if (strcmp(argv[i], "--net-sim") == 0)
		{
			sscanf(argv[i + 1], "%d,%d,%d", &s_netSimDelay, &s_netSimJitter, &s_netSimLoss);
			s_netSimSeed += (u32)(s_netAutoPlayers * 77);
		}
	}
	return (s_netAutoPlayers > 0) || (s_netAutoJoin != NULL);
}

/* Main menu up: do what the bottom screen's buttons do. */
void NetPlay_AutoTest(void)
{
	struct NetSockAddr host;
	const int state = s_net.status.state;

	if (s_netAutoPlayers > 0)
	{
		if (state == NETPLAY_OFF)
		{
			NetPlay_Host();
		}
		else if ((state == NETPLAY_LOBBY) && (s_net.status.players >= s_netAutoPlayers) && (s_net.round == 0))
		{
			NetPlay_Start();
		}
	}
	else if (s_netAutoFind)
	{
		if (state == NETPLAY_OFF)
		{
			NetPlay_Search();
		}
		else if ((state == NETPLAY_SEARCHING) && (s_net.status.rooms > 0))
		{
			NetPlay_Join(0);
		}
	}
	else if ((state == NETPLAY_OFF) && (s_netAutoJoin != NULL) && NetSock_Parse(s_netAutoJoin, s_netPort, &host) && NetPlay_Open(0))
	{
		NetPlay_JoinAddr(&host);
	}
}
#endif
