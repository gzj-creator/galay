#pragma once

// Set the Asio backend before the first Asio header, only in these two programs.
#if defined(USE_IOURING)
#define BOOST_ASIO_HAS_IO_URING 1
#define BOOST_ASIO_DISABLE_EPOLL 1
#endif
#include <boost/asio/detail/config.hpp>

namespace galay::benchmark {

#if defined(BOOST_ASIO_HAS_IO_URING_AS_DEFAULT)
inline constexpr char kAsioBackend[] = "io_uring";
#elif defined(USE_IOURING)
#error "Boost.Asio did not select io_uring for socket operations"
#elif defined(BOOST_ASIO_HAS_EPOLL)
inline constexpr char kAsioBackend[] = "epoll";
#elif defined(USE_EPOLL)
#error "Boost.Asio did not select epoll for socket operations"
#elif defined(BOOST_ASIO_HAS_KQUEUE)
inline constexpr char kAsioBackend[] = "kqueue";
#else
inline constexpr char kAsioBackend[] = "select";
#endif

} // namespace galay::benchmark
