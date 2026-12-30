// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <chrono>
#include <cmath>
#include <random>

#include <oci/put_tag.h>

namespace oci::detail {

std::chrono::milliseconds tag_wait(const tag_policy& p, int k, double r) {
    const double base =
        static_cast<double>(p.first_wait.count()) * std::pow(p.factor, k - 1);
    // r in [0, 1) gives a factor in [1 - jitter, 1 + jitter)
    const double scale = 1 - p.jitter + 2 * p.jitter * r;
    return std::chrono::milliseconds{std::llround(base * scale)};
}

double tag_random() {
    thread_local std::mt19937_64 gen{std::random_device{}()};
    return std::uniform_real_distribution<double>{0, 1}(gen);
}

} // namespace oci::detail
