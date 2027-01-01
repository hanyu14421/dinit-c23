/*
 * dinit socket helpers.
 * Linux-only: accept4 / SOCK_NONBLOCK / SOCK_CLOEXEC are always available.
 */
#ifndef DINIT_SOCKET_H_INCLUDED
#define DINIT_SOCKET_H_INCLUDED

#include <sys/socket.h>
#include <fcntl.h>

static inline int dc23_accept4_wrap(int dc23_sockfd, struct sockaddr *addr, socklen_t *dc23_addrlen, int flags)
{
    return accept4(dc23_sockfd, addr, dc23_addrlen, flags);
}

static inline int dc23_sock_open(int dc23_domain, int type, int dc23_protocol, int flags)
{
    return socket(dc23_domain, type | flags, dc23_protocol);
}

static inline int dc23_sock_pair(int dc23_domain, int type, int dc23_protocol, int dc23_sock_vector[2], int flags)
{
    return socketpair(dc23_domain, type | flags, dc23_protocol, dc23_sock_vector);
}

#endif
