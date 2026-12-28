// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <string>

#include <catch2/catch_session.hpp>

#include <uenv/log.h>

#include "stress.h"

namespace {

unsigned stress_scale_value = 1;

// disable all logging so that tests that check erroneous inputs don't spam
// error and warning messages
// The following will turn on warning and error logs:
// export UENV_LOG_LEVEL=0
void init_log() {
    auto log_level = spdlog::level::off;
    bool invalid_env = false;

    // check the environment variable UENV_LOG_LEVEL
    auto log_level_str = std::getenv("UENV_LOG_LEVEL");
    if (log_level_str != nullptr) {
        int lvl;
        auto [ptr, ec] = std::from_chars(
            log_level_str, log_level_str + std::strlen(log_level_str), lvl);

        if (ec == std::errc()) {
            if (lvl == 0) {
                log_level = spdlog::level::warn;
            } else if (lvl == 1) {
                log_level = spdlog::level::info;
            } else if (lvl == 2) {
                log_level = spdlog::level::debug;
            } else if (lvl > 2) {
                log_level = spdlog::level::trace;
            }
        } else {
            invalid_env = true;
        }
    }
    uenv::init_log(log_level);
    if (invalid_env) {
        spdlog::warn(fmt::format("UENV_LOG_LEVEL invalid value '{}' -- "
                                 "expected a value between 0 and 3",
                                 log_level_str));
    }
}

// parse the value of --stress-scale: a whole number of at least 1
Catch::Clara::ParserResult parse_stress_scale(const std::string& arg) {
    using Catch::Clara::ParserResult;
    unsigned value = 0;
    const auto* end = arg.data() + arg.size();
    const auto [ptr, ec] = std::from_chars(arg.data(), end, value);
    if (ec != std::errc() || ptr != end || value == 0) {
        return ParserResult::runtimeError(
            "--stress-scale expects a whole number of at least 1, not '" + arg +
            "'");
    }
    stress_scale_value = value;
    return ParserResult::ok(Catch::Clara::ParseResultType::Matched);
}

} // namespace

unsigned test::stress_scale() {
    return stress_scale_value;
}

int main(int argc, char** argv) {
    init_log();

    Catch::Session session;
    auto cli =
        session.cli() |
        Catch::Clara::Opt(
            [](const std::string& arg) { return parse_stress_scale(arg); },
            "factor")["--stress-scale"](
            "multiply the repetitions of the [.stress] tests by this "
            "factor (default 1)");
    session.cli(cli);

    if (const int rc = session.applyCommandLine(argc, argv); rc != 0) {
        return rc;
    }
    return session.run();
}
