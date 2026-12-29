#ifndef PLATFORM_NATIVE_NETSOCK_H
#define PLATFORM_NATIVE_NETSOCK_H

/* One non-blocking UDP socket. Its own translation unit (native_netsock.c), so
 * the system's network headers never meet the decomp's; plain types only. */

struct NetSockAddr
{
	unsigned int ip;     /* network byte order */
	unsigned short port; /* host byte order */
	unsigned short pad;
};

/* port 0 = any free one. Nonzero when the socket is open. */
int NetSock_Open(int port);
void NetSock_Close(void);
int NetSock_Send(const struct NetSockAddr *to, const void *data, int size);
/* To every console of the local network, on `port`. */
void NetSock_Broadcast(int port, const void *data, int size);
/* Bytes read, 0 when nothing is waiting. */
int NetSock_Receive(struct NetSockAddr *from, void *data, int size);
/* "192.168.1.20" or "192.168.1.20:1234" (else defaultPort). */
int NetSock_Parse(const char *text, int defaultPort, struct NetSockAddr *out);

unsigned int NetSock_Ms(void);
void NetSock_SleepMs(int ms);
/* The name other players see. */
void NetSock_HostName(char *out, int size);

#endif
