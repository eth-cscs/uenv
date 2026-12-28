// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <chrono>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

#include <util/expected.h>

namespace util {

// Point each of the descriptors `fds` (e.g. STDIN_FILENO) at /dev/null. On
// error, the descriptors before the one that failed have been redirected.
expected<void, std::string> redirect_to_null(std::initializer_list<int> fds);

// Open /dev/null on each of the standard descriptors (0, 1 and 2) that is
// closed, so that no file that is opened later gets one of these numbers. They
// are close-on-exec: a command that is exec'd still finds them closed.
expected<void, std::string> reserve_standard_fds();

// close every descriptor from `first` up
void close_fds_from(int first);

// close every descriptor that is not in `keep`
void close_fds_except(std::vector<int> keep);

// Run `work` in a detached grandchild of this process, and return without
// waiting for it. Used to do slow work (a network request) on behalf of a
// process that must return at once (tab completion), which must never be held
// up by it:
//
// - the grandchild is in a new session, and is reparented once its parent,
//   an intermediate child that exits at once, has been reaped here;
// - its stdin, stdout and stderr are /dev/null and every other descriptor is
//   closed, so it holds none of the caller's pipes open: a shell reading the
//   caller's output with $(...) waits for EOF, which a grandchild that kept
//   stdout would delay until it finished. With detached_output::keep, stdout
//   and stderr are left alone, for debugging the work;
// - it is killed by SIGALRM after `limit`, whatever it is doing.
//
// Only call this from a single-threaded process: `work` runs after fork(2)
// without exec(2). Failure to fork is not reported: the work is not done.
enum class detached_output { null, keep };
void spawn_detached(const std::function<void()>& work,
                    std::chrono::milliseconds limit,
                    detached_output output = detached_output::null);

} // namespace util
