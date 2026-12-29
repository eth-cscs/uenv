// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <catch2/catch_all.hpp>

#include <uenv/listing.h>
#include <uenv/record_db.h>
#include <uenv/record_print.h>

#include "listing_fixtures.h"
#include "model_fixtures.h"

using fixtures::digest;
using fixtures::mock_listing;
using fixtures::n;
using uenv::listing;
using uenv::listing_result;
using uenv::object_record;

namespace {

object_record record(char c, const char* name, const char* version,
                     const char* system) {
    return object_record{.digest = digest(c),
                         .label = {.name = n(name),
                                   .version = n(version),
                                   .release = n("v1"),
                                   .meta = {{n("system"), system}}},
                         .repository =
                             fmt::format("deploy/{}/{}", name, version),
                         .tag = "v1"};
}

// a listing with no state, which ignores each write
struct empty_listing {
    listing_result<std::vector<object_record>> find(const uenv::record_query&) {
        return std::vector<object_record>{};
    }
    listing_result<void> refresh() {
        return {};
    }
    listing_result<void> prepare(const uenv::name&) {
        return {};
    }
    listing_result<void> added(const object_record&) {
        return {};
    }
    listing_result<void> deleted(const object_record&) {
        return {};
    }
};

// each of these lacks one function, or has one with a wrong type
struct no_deleted {
    listing_result<std::vector<object_record>> find(const uenv::record_query&);
    listing_result<void> refresh();
    listing_result<void> prepare(const uenv::name&);
    listing_result<void> added(const object_record&);
};
struct wrong_find {
    std::vector<object_record> find(const uenv::record_query&);
    listing_result<void> refresh();
    listing_result<void> prepare(const uenv::name&);
    listing_result<void> added(const object_record&);
    listing_result<void> deleted(const object_record&);
};
struct wrong_prepare {
    listing_result<std::vector<object_record>> find(const uenv::record_query&);
    listing_result<void> refresh();
    listing_result<void> prepare(const std::string&, int);
    listing_result<void> added(const object_record&);
    listing_result<void> deleted(const object_record&);
};
// a type that can not be moved
struct pinned : empty_listing {
    pinned() = default;
    pinned(pinned&&) = delete;
};

// an implementation that can be moved, and not copied
struct move_only : empty_listing {
    std::unique_ptr<int> handle = std::make_unique<int>(42);
};

} // namespace

// the requirements are checked when the program is compiled
static_assert(uenv::listing_implementation<empty_listing>);
static_assert(uenv::listing_implementation<mock_listing>);
static_assert(!uenv::listing_implementation<no_deleted>);
static_assert(!uenv::listing_implementation<wrong_find>);
static_assert(!uenv::listing_implementation<wrong_prepare>);
static_assert(!uenv::listing_implementation<pinned>);
static_assert(std::is_constructible_v<listing, empty_listing>);
static_assert(!std::is_constructible_v<listing, no_deleted>);
static_assert(!std::is_constructible_v<listing, int>);
static_assert(std::is_constructible_v<listing, move_only>);
static_assert(!std::is_constructible_v<listing, move_only&>);
// a listing is moved, and never copied
static_assert(std::is_nothrow_move_constructible_v<listing>);
static_assert(std::is_nothrow_move_assignable_v<listing>);
static_assert(!std::is_copy_constructible_v<listing>);
static_assert(!std::is_copy_assignable_v<listing>);
// a listing is not an implementation that another listing holds
static_assert(!std::is_constructible_v<listing, listing&>);

TEST_CASE("listing: each call goes to the implementation", "[listing]") {
    mock_listing mock;
    auto state = mock.state;
    state->records = {record('a', "prgenv-gnu", "24.11", "daint"),
                      record('b', "prgenv-gnu", "25.6", "daint"),
                      record('c', "netcdf", "4.9", "eiger")};
    listing l{std::move(mock)};

    auto all = l.find({});
    REQUIRE(all);
    REQUIRE(all->size() == 3u);
    auto gnu = l.find({.name = n("prgenv-gnu")});
    REQUIRE(gnu);
    REQUIRE(gnu->size() == 2u);
    auto one = l.find({.name = n("prgenv-gnu"), .version = n("25.6")});
    REQUIRE(one);
    REQUIRE(one->size() == 1u);
    REQUIRE(one->front().digest == digest('b'));
    REQUIRE(one->front().repository == "deploy/prgenv-gnu/25.6");
    auto eiger = l.find({.meta = {{n("system"), "eiger"}}});
    REQUIRE(eiger);
    REQUIRE(eiger->size() == 1u);
    REQUIRE(eiger->front().label.name == n("netcdf"));

    REQUIRE(l.refresh());
    REQUIRE(l.prepare(n("tools")));
    const auto tools = record('d', "tools", "1.0", "daint");
    REQUIRE(l.added(tools));
    REQUIRE(l.find({.name = n("tools")}).value().size() == 1u);
    REQUIRE(l.deleted(tools));
    REQUIRE(l.find({.name = n("tools")}).value().empty());

    REQUIRE(state->calls ==
            std::vector<std::string>{
                "find", "find", "find", "find", "refresh", "prepare:tools",
                fmt::format("added:{}", digest('d')), "find",
                fmt::format("deleted:{}", digest('d')), "find"});
}

TEST_CASE("listing: errors of the implementation", "[listing]") {
    mock_listing mock;
    auto state = mock.state;
    state->refused = {"secret"};
    state->refresh_fails = true;
    listing l{std::move(mock)};

    auto p = l.prepare(n("secret"));
    REQUIRE_FALSE(p);
    REQUIRE(p.error() == "no right to write the name secret");
    REQUIRE(l.prepare(n("public")));
    auto r = l.refresh();
    REQUIRE_FALSE(r);
    REQUIRE(r.error() == "the registry is down");
}

TEST_CASE("listing: a move keeps the implementation", "[listing]") {
    mock_listing mock;
    auto state = mock.state;
    state->records = {record('a', "prgenv-gnu", "24.11", "daint")};

    listing first{std::move(mock)};
    listing second{std::move(first)};
    REQUIRE(second.find({}).value().size() == 1u);

    // assignment replaces the implementation
    listing third{empty_listing{}};
    REQUIRE(third.find({}).value().empty());
    third = std::move(second);
    REQUIRE(third.find({}).value().size() == 1u);
    REQUIRE(state->calls == std::vector<std::string>{"find", "find"});

    // an implementation given as an lvalue is copied into the listing
    mock_listing other;
    other.state->records = state->records;
    listing fourth{other};
    REQUIRE(fourth.find({}).value().size() == 1u);
}

TEST_CASE("listing: an implementation that can not be copied", "[listing]") {
    listing l{move_only{}};
    REQUIRE(l.find({}).value().empty());
    REQUIRE(l.refresh());
    listing m{std::move(l)};
    REQUIRE(m.prepare(n("x")));
}
