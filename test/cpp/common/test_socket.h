#ifndef GALAY_TEST_SOCKET_H
#define GALAY_TEST_SOCKET_H

#include <cerrno>
#include <fcntl.h>
#include <initializer_list>
#include <sys/socket.h>
#include <unistd.h>

inline int test_socket_pair(int descriptors[2], bool close_on_exec = false)
{
#if defined(__linux__)
    return ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | (close_on_exec ? SOCK_CLOEXEC : 0), 0, descriptors);
#else
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, descriptors) != 0) {
        return -1;
    }
    for (int fd : {descriptors[0], descriptors[1]}) {
        const int flags = ::fcntl(fd, F_GETFL);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
            (close_on_exec && ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)) {
            const int saved_errno = errno;
            const int first_close = ::close(descriptors[0]);
            const int second_close = ::close(descriptors[1]);
            if (first_close != 0 || second_close != 0) {
                return -1;
            }
            errno = saved_errno;
            return -1;
        }
    }
    return 0;
#endif
}

#endif
