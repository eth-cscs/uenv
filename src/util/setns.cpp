// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <sstream>
#include <string>

#include <fmt/core.h>
#include <spdlog/spdlog.h>

#include <util/expected.h>
#include <util/fs.h>
#include <util/setns.h>
#include <util/unique_fd.h>

namespace util {

// /proc/pid/stat's second field is "(comm)" -- the executable name, which can
// itself contain spaces and parentheses -- so the only safe way to find the
// start of the fields that follow it is to split after the *last* ')' on the
// line, per proc(5).
util::expected<unsigned long long, std::string> process_start_time(pid_t pid) {
    const auto path = fmt::format("/proc/{}/stat", pid);
    auto line = util::read_single_line_file(path);
    if (!line) {
        return util::unexpected(fmt::format("can't read {}", path));
    }

    const auto comm_end = line->rfind(')');
    if (comm_end == std::string::npos || comm_end + 2 > line->size()) {
        return util::unexpected(fmt::format("malformed {}", path));
    }

    // fields after comm, 1-indexed from proc(5): state(3) ppid(4) pgrp(5)
    // session(6) tty_nr(7) tpgid(8) flags(9) minflt(10) cminflt(11)
    // majflt(12) cmajflt(13) utime(14) stime(15) cutime(16) cstime(17)
    // priority(18) nice(19) num_threads(20) itrealvalue(21) starttime(22).
    std::istringstream rest(line->substr(comm_end + 2));
    std::string field;
    for (int n = 3; n < 22; ++n) {
        if (!(rest >> field)) {
            return util::unexpected(fmt::format("malformed {}", path));
        }
    }
    unsigned long long starttime;
    if (!(rest >> starttime)) {
        return util::unexpected(fmt::format("malformed {}", path));
    }
    return starttime;
}

util::expected<void, std::string>
join_namespaces(pid_t pid, unsigned long long start_time) {
    spdlog::trace("joining the user and mount namespaces of pid {}", pid);

    // A pidfd refers to one process for as long as it is open, whatever
    // process is given its pid later. So once the start time below matches,
    // the pidfd refers to the process to join, and if that process exits
    // before setns(), setns() fails with ESRCH. A pidfd is close-on-exec.
    // <sys/pidfd.h> can not be used from C++ with glibc 2.38 and 2.39 (SLES
    // 15.6, Ubuntu 24.04): it does not declare pidfd_open() extern "C".
    util::unique_fd pidfd{static_cast<int>(::syscall(SYS_pidfd_open, pid, 0))};
    if (!pidfd) {
        return util::unexpected(fmt::format("can't open process {}: {}", pid,
                                            std::strerror(errno)));
    }

    auto now = process_start_time(pid);
    if (!now) {
        return util::unexpected(fmt::format(
            "can't check the identity of process {}: {}", pid, now.error()));
    }
    if (now.value() != start_time) {
        return util::unexpected(fmt::format(
            "process {} is not the process to join: it started at {}, not {}",
            pid, now.value(), start_time));
    }

    // Both namespaces are joined in one call: the kernel joins the user
    // namespace first, and checks the permission to join the mount namespace
    // with the capabilities that gives. If either fails, neither is joined.
    if (::setns(pidfd.get(), CLONE_NEWUSER | CLONE_NEWNS) != 0) {
        return util::unexpected(
            fmt::format("can't join the user and mount namespaces of process "
                        "{}: {}",
                        pid, std::strerror(errno)));
    }
    return {};
}

} // namespace util
