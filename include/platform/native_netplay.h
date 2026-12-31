#ifndef PLATFORM_NATIVE_NETPLAY_H
#define PLATFORM_NATIVE_NETPLAY_H

/*
 * Multiplayer between consoles of the same network, one player per console
 * (platform/native_netplay.c, docs/MULTIPLAYER.md). Plain types only: the 3DS
 * bottom screen (another translation unit) calls it, from the game thread.
 */

#define NETPLAY_MAX_PLAYERS 4
#define NETPLAY_MAX_ROOMS   4
#define NETPLAY_NAME_SIZE   16

enum
{
	NETPLAY_OFF = 0,
	NETPLAY_SEARCHING, /* looking for rooms */
	NETPLAY_JOINING,   /* asked a room to let us in */
	NETPLAY_LOBBY,     /* in a room, not playing */
	NETPLAY_PLAYING    /* the consoles run the same game */
};

/* Why the last connection ended. */
enum
{
	NETPLAY_END_NONE = 0,
	NETPLAY_END_LEFT,    /* a player left */
	NETPLAY_END_TIMEOUT, /* a console stopped answering */
	NETPLAY_END_FULL,    /* the room is full or already playing */
	NETPLAY_END_VERSION, /* the other console has another version */
	NETPLAY_END_NETWORK, /* no network */
	NETPLAY_END_DESYNC   /* the games kept drifting apart */
};

struct NetPlayStatus
{
	int state;
	int isHost;
	int self;    /* our player number, from 0 */
	int players; /* in the room */
	int rooms;   /* found while searching */
	int endReason;
	int pingMs;
	int waiting; /* stopped, waiting for another console */
	char name[NETPLAY_MAX_PLAYERS][NETPLAY_NAME_SIZE];
	char roomName[NETPLAY_MAX_ROOMS][NETPLAY_NAME_SIZE];
	int roomPlayers[NETPLAY_MAX_ROOMS];
};

void NetPlay_GetStatus(struct NetPlayStatus *out);
unsigned NetPlay_Revision(void); /* changes when the status does */

void NetPlay_Host(void);
void NetPlay_Search(void);
void NetPlay_Join(int room);
void NetPlay_Start(void); /* the host, with two players or more */
void NetPlay_Leave(void);

/* The game's side. */
int NetPlay_InRound(void);
/* Once per game frame, before the pads are read. Nonzero: a frame of the round. */
int NetPlay_BeginFrame(void);
void NetPlay_RaceStart(void); /* a level (or the menu) is about to start */
void NetPlay_NoteWork(unsigned workUs); /* what the last frame took, without its waits */
int NetPlay_VibratePad(int slot); /* the real pad for the rumble of a player, -1 = none */

struct MenuRow;
struct MenuRow *NetPlay_MainMenuRows(void);
int NetPlay_PlayerCount(int chosen);

/* PC tests (--net-host, --net-join, --net-sim). */
int NetPlay_ConfigureFromArgs(int argc, char **argv);
void NetPlay_AutoTest(void);

#endif
