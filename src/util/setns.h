// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <sys/types.h>

#include <string>

#include <util/expected.h>

namespace util {

// The process's start time (field 22 of /proc/pid/stat, clock ticks since
// boot). Paired with a pid, this is the kernel's own notion of a stable
// process identity: a pid on its own gets recycled, but a (pid, start_time)
// pair does not, since a newly created process is always given a start_time
// no earlier than "now".
util::expected<unsigned long long, std::string> process_start_time(pid_t pid);

// Join the user and mount namespaces of the process pid, which must be the
// process that started at start_time (see process_start_time()). A process
// that has exited, or a pid that now belongs to another process, is refused.
//
// The caller must be single-threaded: the kernel refuses to move a
// multithreaded process into another user namespace. No descriptor is left
// open.
util::expected<void, std::string>
join_namespaces(pid_t pid, unsigned long long start_time);

} // namespace util
