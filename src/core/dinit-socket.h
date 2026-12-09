/*
 * dinit socket helpers - C23 conversion.
 * Linux-only: accept4 / SOCK_NONBLOCK / SOCK_CLOEXEC are always available.
 */
#ifndef _DINIT_SOCKET_H_INCLUDED
#define _DINIT_SOCKET_H_INCLUDED

#include <sys/socket.h>
#include <fcntl.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline int dinit_accept4(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int flags)
{
    return accept4(sockfd, addr, addrlen, flags);
}

static inline int dinit_socket(int domain, int type, int protocol, int flags)
{
    return socket(domain, type | flags, protocol);
}

static inline int dinit_socketpair(int domain, int type, int protocol, int socket_vector[2], int flags)
{
    return socketpair(domain, type | flags, protocol, socket_vector);
}

#ifdef __cplusplus
}
#endif

#endif
