// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <chrono>
#include <cmath>
#include <random>
#include <thread>

#include <util/backoff.h>

namespace util {

backoff::backoff(backoff_options o) : options_(o) {
}

backoff::operator bool() const {
    return waits_ < options_.tries;
}

backoff::duration backoff::next() {
    thread_local std::mt19937_64 gen{std::random_device{}()};
    const double r = std::uniform_real_distribution<double>{0, 1}(gen);
    const double base = static_cast<double>(options_.first_wait.count()) *
                        std::pow(options_.factor, waits_);
    // r in [0, 1) gives a factor in [1 - jitter, 1 + jitter)
    const double scale = 1 - options_.jitter + 2 * options_.jitter * r;
    const duration d{std::llround(base * scale)};
    ++waits_;
    return d;
}

void backoff::wait() {
    std::this_thread::sleep_for(next());
}

} // namespace util
