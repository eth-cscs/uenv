// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <climits>
#include <string>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <uenv/mount_point.h>

using uenv::mount_point;

namespace {
mount_point mp(const std::string& text) {
    return mount_point::parse(text).value();
}
} // namespace

TEST_CASE("mount_point parse accepts an absolute path", "[mount_point]") {
    for (const std::string text :
         {"/", "/user-environment", "/user-tools", "/a/b/c", "/a.b/c-d/_e",
          "/a/.b", "/a/..b", "/..."}) {
        auto m = mount_point::parse(text);
        REQUIRE(m);
        REQUIRE(m->string() == text);
        REQUIRE(m->path() == std::filesystem::path(text));
        REQUIRE(fmt::format("{}", *m) == text);
    }
}

TEST_CASE("mount_point parse refuses other text", "[mount_point]") {
    struct bad {
        std::string text;
        std::string detail;
        unsigned loc;
        unsigned width;
    };
    const std::string relative =
        "a mount point must be an absolute path, starting with '/'";
    const std::string empty = "a mount point can not have an empty component";
    for (const auto& [text, detail, loc, width] : std::vector<bad>{
             {"", relative, 0, 1},
             {"user-environment", relative, 0, 1},
             {"./a", relative, 0, 1},
             {"//a", empty, 1, 1},
             {"/a/", empty, 3, 1},
             {"/a//b", empty, 3, 1},
             {"/.", "a mount point can not have a '.' component", 1, 1},
             {"/a/./b", "a mount point can not have a '.' component", 3, 1},
             {"/a/..", "a mount point can not have a '..' component", 3, 2},
             {"/../a", "a mount point can not have a '..' component", 1, 2},
             {"/a b", "unexpected symbol ' '", 2, 1},
             {"/a:b", "unexpected symbol ':'", 2, 1},
             {"/a,b", "unexpected symbol ','", 2, 1},
         }) {
        auto m = mount_point::parse(text);
        REQUIRE_FALSE(m);
        CHECK(m.error().input == text);
        CHECK(m.error().detail == detail);
        CHECK(m.error().loc == loc);
        CHECK(m.error().width == width);
    }
}

TEST_CASE("mount_point parse has the limits of parse_path", "[mount_point]") {
    // a component of NAME_MAX characters, and one more
    REQUIRE(mount_point::parse("/" + std::string(NAME_MAX, 'a')));
    REQUIRE_FALSE(mount_point::parse("/" + std::string(NAME_MAX + 1, 'a')));
    // a path of PATH_MAX characters
    std::string path;
    while (path.size() < PATH_MAX) {
        path += "/" + std::string(100, 'a');
    }
    REQUIRE_FALSE(mount_point::parse(path));
}

TEST_CASE("mount_point is_inside and relative_to", "[mount_point]") {
    const auto root = mp("/");
    const auto ue = mp("/user-environment");

    REQUIRE(mp("/user-environment/tools").is_inside(ue));
    REQUIRE(mp("/user-environment/a/b").is_inside(ue));
    REQUIRE(mp("/user-environment/tools").relative_to(ue) == "tools");
    REQUIRE(mp("/user-environment/a/b").relative_to(ue) == "a/b");

    // not inside itself, or a path that only starts with the same text
    REQUIRE_FALSE(ue.is_inside(ue));
    REQUIRE_FALSE(mp("/user-environment-2").is_inside(ue));
    REQUIRE_FALSE(mp("/user").is_inside(ue));

    // everything but the root is inside the root
    REQUIRE(ue.is_inside(root));
    REQUIRE_FALSE(root.is_inside(root));
    REQUIRE(ue.relative_to(root) == "user-environment");
    REQUIRE(mp("/a/b").relative_to(root) == "a/b");
}

TEST_CASE("mount_point compares by its text", "[mount_point]") {
    REQUIRE(mp("/a") == mp("/a"));
    REQUIRE(mp("/a") != mp("/b"));
    REQUIRE(mp("/a") < mp("/a/b"));
    // the byte order of the text: '-' (0x2d) is before '/' (0x2f)
    REQUIRE(mp("/a-b") < mp("/a/b"));
}
