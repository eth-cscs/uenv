// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <util/detach.h>

namespace util {

expected<void, std::string> redirect_to_null(std::initializer_list<int> fds) {
    const int null = ::open("/dev/null", O_RDWR);
    if (null < 0) {
        return unexpected(
            fmt::format("opening /dev/null failed: {}", strerror(errno)));
    }
    // with a standard descriptor closed, open() can return one of `fds`
    bool keep = false;
    for (int fd : fds) {
        if (fd == null) {
            keep = true;
        } else if (::dup2(null, fd) < 0) {
            const auto msg = fmt::format("dup2(/dev/null, {}) failed: {}", fd,
                                         strerror(errno));
            ::close(null);
            return unexpected(msg);
        }
    }
    if (!keep) {
        ::close(null);
    }
    return {};
}

expected<void, std::string> reserve_standard_fds() {
    for (int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}) {
        if (::fcntl(fd, F_GETFD) >= 0) {
            continue;
        }
        // open returns the lowest descriptor that is free, which is `fd`
        if (::open("/dev/null", O_RDWR | O_CLOEXEC) != fd) {
            return unexpected(
                fmt::format("unable to open /dev/null as descriptor {}: {}", fd,
                            strerror(errno)));
        }
    }
    return {};
}

namespace {
// close the descriptors `first` to `last`, inclusive
void close_fd_range(int first, int last) {
    if (first > last) {
        return;
    }
    // close_range(2) is not wrapped by glibc before 2.34, and needs Linux 5.9
#ifdef SYS_close_range
    if (::syscall(SYS_close_range, static_cast<unsigned>(first),
                  static_cast<unsigned>(last), 0u) == 0) {
        return;
    }
#endif
    const long max = std::min<long>(last, ::sysconf(_SC_OPEN_MAX) - 1);
    for (long fd = first; fd <= max; ++fd) {
        ::close(static_cast<int>(fd));
    }
}
} // namespace

void close_fds_from(int first) {
    close_fd_range(first, std::numeric_limits<int>::max());
}

void close_fds_except(std::vector<int> keep) {
    std::ranges::sort(keep);
    int first = 0;
    for (int fd : keep) {
        close_fd_range(first, fd - 1);
        first = std::max(first, fd + 1);
    }
    close_fds_from(first);
}

void spawn_detached(const std::function<void()>& work,
                    std::chrono::milliseconds limit, detached_output output) {
    const pid_t child = ::fork();
    if (child < 0) {
        return;
    }
    if (child == 0) {
        // the intermediate child: a new session, then the grandchild, which is
        // reparented when this exits
        ::setsid();
        const pid_t grandchild = ::fork();
        if (grandchild != 0) {
            ::_exit(0);
        }
        // hold none of the caller's descriptors
        if (output == detached_output::keep) {
            if (!redirect_to_null({STDIN_FILENO})) {
                ::close(STDIN_FILENO);
            }
        } else if (!redirect_to_null(
                       {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO})) {
            ::close(STDIN_FILENO);
            ::close(STDOUT_FILENO);
            ::close(STDERR_FILENO);
        }
        close_fds_from(STDERR_FILENO + 1);
        // SIGALRM ends the grandchild, whatever the caller did with it
        ::signal(SIGALRM, SIG_DFL);
        sigset_t alarm_set;
        ::sigemptyset(&alarm_set);
        ::sigaddset(&alarm_set, SIGALRM);
        ::sigprocmask(SIG_UNBLOCK, &alarm_set, nullptr);
        // setitimer(2) rather than alarm(2), which only counts whole seconds;
        // both send SIGALRM, and a zero limit sets no timer
        struct itimerval timer{};
        timer.it_value.tv_sec = limit.count() / 1000;
        timer.it_value.tv_usec = (limit.count() % 1000) * 1000;
        ::setitimer(ITIMER_REAL, &timer, nullptr);
        try {
            work();
        } catch (...) {
        }
        ::_exit(0);
    }
    // the intermediate child exits at once
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
}

} // namespace util
