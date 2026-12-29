// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <optional>
#include <string>

#include <catch2/catch_all.hpp>

#include <uenv/environment.h>
#include <util/envvars.h>

using uenv::session_request;

TEST_CASE("environment: the request of a session", "[uenv_environment]") {
    SECTION("to and from JSON") {
        const session_request r{
            .uenv = "solver-viz,+gdb", .view = "viz", .repo = std::nullopt};
        REQUIRE(uenv::to_string(r) ==
                R"({"repo":null,"uenv":"solver-viz,+gdb","view":"viz"})");
        REQUIRE(uenv::parse_session_request(uenv::to_string(r)) == r);
        const session_request all{.uenv = "a", .view = "b", .repo = "/r"};
        REQUIRE(uenv::parse_session_request(uenv::to_string(all)) == all);
    }
    SECTION("an option that is absent is null") {
        auto r = uenv::parse_session_request(R"({"uenv": "app"})");
        REQUIRE(r);
        REQUIRE(*r == session_request{.uenv = "app"});
    }
    SECTION("errors") {
        for (const auto* text :
             {"", "[]", "{}", R"({"uenv": 1})", R"({"uenv": "a", "view": 2})",
              R"({"uenv": "a")"}) {
            CAPTURE(text);
            auto r = uenv::parse_session_request(text);
            REQUIRE_FALSE(r);
            REQUIRE((r.error().starts_with("invalid request: ") ||
                     r.error() == "the request is not a JSON object"));
        }
    }
    SECTION("from the environment") {
        envvars::state env{};
        REQUIRE_FALSE(uenv::request_from_env(env));
        env.set("UENV_REQUEST", R"({"uenv": "app", "view": null})");
        REQUIRE(uenv::request_from_env(env) == session_request{.uenv = "app"});
        // not valid: ignored
        env.set("UENV_REQUEST", "app");
        REQUIRE_FALSE(uenv::request_from_env(env));
    }
}
