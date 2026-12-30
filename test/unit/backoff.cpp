// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <chrono>
#include <set>
#include <vector>

#include <catch2/catch_all.hpp>

#include <util/backoff.h>

using ms = std::chrono::milliseconds;

namespace {
// the waits of a policy, until it has no tries left
std::vector<ms> waits_of(util::backoff_options o) {
    std::vector<ms> waits;
    util::backoff policy{o, [&](ms d) { waits.push_back(d); }};
    while (policy) {
        policy.wait();
    }
    return waits;
}
} // namespace

TEST_CASE("backoff: the count of tries", "[backoff]") {
    REQUIRE(waits_of({.tries = 3}).size() == 3);
    REQUIRE(waits_of({.tries = 1}).size() == 1);
    REQUIRE(waits_of({.tries = 0}).empty());
    REQUIRE(waits_of({}).size() == 5);
}

TEST_CASE("backoff: the waits", "[backoff]") {
    // with no jitter, the waits are exact
    REQUIRE(
        waits_of(
            {.tries = 4, .first_wait = ms{100}, .factor = 3, .jitter = 0}) ==
        std::vector<ms>{ms{100}, ms{300}, ms{900}, ms{2700}});

    // with jitter, each wait is in [1 - jitter, 1 + jitter] of its base
    for (int i = 0; i < 50; ++i) {
        const auto waits = waits_of({});
        REQUIRE(waits.size() == 5);
        ms total{0};
        int k = 0;
        for (const auto base : {500, 1000, 2000, 4000, 8000}) {
            REQUIRE(waits[k] >= ms{base / 2});
            REQUIRE(waits[k] <= ms{base + base / 2});
            total += waits[k];
            ++k;
        }
        REQUIRE(total >= ms{7750});
        REQUIRE(total <= ms{23250});
    }
}

TEST_CASE("backoff: the jitter is random", "[backoff]") {
    // the waits of fifty policies are spread over the whole range: some are
    // shorter than the base, some longer, and they are not all the same
    const util::backoff_options o{.tries = 1, .first_wait = ms{1000}};
    std::set<ms> waits;
    for (int i = 0; i < 50; ++i) {
        waits.insert(waits_of(o).front());
    }
    REQUIRE(waits.size() > 1u);
    REQUIRE(*waits.begin() < ms{900});
    REQUIRE(*waits.rbegin() > ms{1100});
}
