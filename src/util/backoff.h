// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <chrono>

namespace util {

// The count of tries, and the waits, of a backoff.
struct backoff_options {
    int tries = 5;
    std::chrono::milliseconds first_wait{500};
    double factor = 2;
    double jitter = 0.5;
};

// A count of tries, and the waits before them. The wait k (from 1) is
// first_wait * factor^(k-1), times a random number from 1 - jitter to
// 1 + jitter.
//
//   while (policy) {
//       policy.wait();
//       // try again
//   }
class backoff {
  public:
    using duration = std::chrono::milliseconds;

    explicit backoff(backoff_options o = {});

    // true while there are tries left
    explicit operator bool() const;

    // the next wait, which uses one try
    duration next();

    // wait for next()
    void wait();

  private:
    backoff_options options_;
    int waits_ = 0;
};

} // namespace util
