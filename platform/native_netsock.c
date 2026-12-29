/* The UDP socket of the multiplayer between consoles (native_netplay.c). */

#include "platform/native_netsock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef int socklen_t;
#define NETSOCK_BAD INVALID_SOCKET
static SOCKET s_sock = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#define NETSOCK_BAD (-1)
#define closesocket close
static int s_sock = -1;
#endif

#ifdef __vita__
#include "vita/vita_backend.h"
#endif

#ifdef __3DS__
#include <3ds.h>
int N3DS_NetEnsureSoc(void);
#endif

int NetSock_Open(int port)
{
	struct sockaddr_in addr;

	NetSock_Close();
#ifdef __3DS__
	if (!N3DS_NetEnsureSoc())
	{
		return 0;
	}
#elif defined(__vita__)
	if (!Vita_NetEnsure())
	{
		return 0;
	}
#elif defined(_WIN32)
	{
		static int started;
		WSADATA wsa;

		if (!started && (WSAStartup(MAKEWORD(2, 2), &wsa) != 0))
		{
			return 0;
		}
		started = 1;
	}
#endif

	s_sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (s_sock == NETSOCK_BAD)
	{
		return 0;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	{
		/* Any free port (0): the 3DS refuses that bind, so pick one here. */
		int tries = (port == 0) ? 16 : 1;
		int base = (port == 0) ? (49152 + (int)(NetSock_Ms() % 16000u)) : port;
		int bound = 0;

		for (int i = 0; (i < tries) && !bound; i++)
		{
			addr.sin_port = htons((unsigned short)(base + i));
			bound = bind(s_sock, (struct sockaddr *)&addr, sizeof(addr)) == 0;
		}
		if (!bound)
		{
			NetSock_Close();
			return 0;
		}
	}

#if defined(_WIN32)
	{
		u_long on = 1;

		ioctlsocket(s_sock, FIONBIO, &on);
	}
#else
	fcntl(s_sock, F_SETFL, fcntl(s_sock, F_GETFL, 0) | O_NONBLOCK);
#endif
#ifdef SO_BROADCAST
	{
		/* The 3DS has no such option and answers an error: it needs none. */
		int on = 1;

		setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, (const char *)&on, sizeof(on));
	}
#endif
	return 1;
}

void NetSock_Close(void)
{
	if (s_sock != NETSOCK_BAD)
	{
		closesocket(s_sock);
		s_sock = NETSOCK_BAD;
	}
}

int NetSock_Send(const struct NetSockAddr *to, const void *data, int size)
{
	struct sockaddr_in addr;

	if (s_sock == NETSOCK_BAD)
	{
		return 0;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(to->port);
	addr.sin_addr.s_addr = to->ip;
	return sendto(s_sock, (const char *)data, (size_t)size, 0, (struct sockaddr *)&addr, sizeof(addr)) == size;
}

void NetSock_Broadcast(int port, const void *data, int size)
{
	struct NetSockAddr to;

	to.port = (unsigned short)port;
	to.pad = 0;
	to.ip = 0xffffffffu;
	NetSock_Send(&to, data, size);
#ifdef __vita__
	to.ip = Vita_NetBroadcastIp();
	if (to.ip != 0)
	{
		NetSock_Send(&to, data, size);
	}
#endif
#ifdef __3DS__
	{
		/* Some routers drop 255.255.255.255: the network's own address too. */
		struct in_addr ip, mask, broadcast;

		if (SOCU_GetIPInfo(&ip, &mask, &broadcast) == 0)
		{
			to.ip = broadcast.s_addr;
			NetSock_Send(&to, data, size);
		}
	}
#endif
}

int NetSock_Receive(struct NetSockAddr *from, void *data, int size)
{
	struct sockaddr_in addr;
	socklen_t length = sizeof(addr);
	int got;

	if (s_sock == NETSOCK_BAD)
	{
		return 0;
	}
	memset(&addr, 0, sizeof(addr));
	got = (int)recvfrom(s_sock, (char *)data, (size_t)size, 0, (struct sockaddr *)&addr, &length);
	if (got <= 0)
	{
		return 0;
	}
	from->ip = addr.sin_addr.s_addr;
	from->port = ntohs(addr.sin_port);
	from->pad = 0;
	return got;
}

int NetSock_Parse(const char *text, int defaultPort, struct NetSockAddr *out)
{
	unsigned a, b, c, d, port = (unsigned)defaultPort;

	if ((sscanf(text, "%u.%u.%u.%u:%u", &a, &b, &c, &d, &port) < 4) || (a > 255) || (b > 255) || (c > 255) || (d > 255) || (port > 65535))
	{
		return 0;
	}
	out->ip = htonl((a << 24) | (b << 16) | (c << 8) | d);
	out->port = (unsigned short)port;
	out->pad = 0;
	return 1;
}

unsigned int NetSock_Ms(void)
{
#if defined(__3DS__)
	return (unsigned int)osGetTime();
#elif defined(_WIN32)
	return (unsigned int)GetTickCount64();
#else
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return ((unsigned int)now.tv_sec * 1000u) + (unsigned int)(now.tv_nsec / 1000000);
#endif
}

void NetSock_SleepMs(int ms)
{
#if defined(__3DS__)
	svcSleepThread((s64)ms * 1000000);
#elif defined(_WIN32)
	Sleep((DWORD)ms);
#else
	usleep((useconds_t)ms * 1000u);
#endif
}

void NetSock_HostName(char *out, int size)
{
	snprintf(out, (size_t)size, "PLAYER");
#ifdef __vita__
	{
		char name[11]; /* as many letters as the 3DS shows */

		if (Vita_UserName(name, sizeof(name)) > 0)
		{
			snprintf(out, (size_t)size, "%s", name);
		}
	}
#endif
#ifdef __3DS__
	{
		/* The console's user name; what the 5x7 font cannot draw is left out. */
		u16 name[0x1c / 2] = {0};
		int length = 0;

		if (R_SUCCEEDED(cfguInit()))
		{
			if (R_SUCCEEDED(CFGU_GetConfigInfoBlk2(sizeof(name), 0x000A0000, name)))
			{
				for (int i = 0; (i < 10) && (name[i] != 0) && (length < (size - 1)); i++)
				{
					if ((name[i] >= 0x20) && (name[i] < 0x7f))
					{
						out[length++] = (char)name[i];
					}
				}
				if (length > 0)
				{
					out[length] = '\0';
				}
				else
				{
					snprintf(out, (size_t)size, "PLAYER");
				}
			}
			cfguExit();
		}
	}
#endif
}
