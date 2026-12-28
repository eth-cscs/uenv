// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <string>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/view.h>
#include <util/envvars.h>

namespace {
uenv::name n(const char* text) {
    return uenv::name::parse(text).value();
}
} // namespace

TEST_CASE("the text of a view reference", "[view]") {
    REQUIRE(fmt::format("{}", uenv::layer_view_ref{n("gnu"), n("default")}) ==
            "gnu:default");

    REQUIRE(fmt::format("{}", uenv::image_view_name{{}, n("default")}) ==
            "default");
    REQUIRE(fmt::format("{}", uenv::image_view_name{n("app"), n("default")}) ==
            "app:default");

    REQUIRE(fmt::format("{}", uenv::view_request{{}, n("modules")}) ==
            "modules");
    REQUIRE(fmt::format("{}", uenv::view_request{n("app"), n("modules")}) ==
            "app:modules");
}

TEST_CASE("view references compare by their parts", "[view]") {
    using uenv::view_request;
    REQUIRE(view_request{{}, n("a")} == view_request{{}, n("a")});
    REQUIRE(view_request{{}, n("a")} != view_request{n("x"), n("a")});
    // no prefix comes before a prefix, then the order of the prefix and the
    // name
    REQUIRE(view_request{{}, n("z")} < view_request{n("a"), n("a")});
    REQUIRE(view_request{n("a"), n("z")} < view_request{n("b"), n("a")});

    using uenv::layer_view_ref;
    REQUIRE(layer_view_ref{n("a"), n("z")} < layer_view_ref{n("b"), n("a")});
    REQUIRE(layer_view_ref{n("a"), n("a")} < layer_view_ref{n("a"), n("b")});
}

namespace {
uenv::mount_point mp(const char* text) {
    return uenv::mount_point::parse(text).value();
}
} // namespace

TEST_CASE("replace_root in the values of a scalar", "[view]") {
    envvars::patch p;
    p.update_scalar("ROOT", "@uenv-root@");
    p.update_scalar("FLAGS", "-I@uenv-root@/include -L@uenv-root@/lib");
    p.update_scalar("PLAIN", "/opt/tools");
    // not the placeholder: the text is kept as it is
    p.update_scalar("NEAR", "@uenv-root/bin:uenv-root@:@UENV-ROOT@");
    // ${@NAME@} is read from the environment later
    p.update_scalar("HOME_TOOLS", "${@HOME@}/@uenv-root@");
    p.update_scalar("GONE", std::nullopt);

    const auto r = uenv::replace_root(p, mp("/user-tools"));
    const auto& s = r.scalars();
    REQUIRE(s.size() == 6u);
    REQUIRE(s.at("ROOT").value == "/user-tools");
    REQUIRE(s.at("FLAGS").value == "-I/user-tools/include -L/user-tools/lib");
    REQUIRE(s.at("PLAIN").value == "/opt/tools");
    REQUIRE(s.at("NEAR").value == "@uenv-root/bin:uenv-root@:@UENV-ROOT@");
    REQUIRE(s.at("HOME_TOOLS").value == "${@HOME@}//user-tools");
    REQUIRE(s.at("GONE").value == std::nullopt);
    REQUIRE(r.prefix_paths().empty());
}

TEST_CASE("replace_root in the updates of a prefix path", "[view]") {
    using envvars::update_kind;
    envvars::patch p;
    p.update_prefix_path("PATH",
                         {update_kind::prepend, {"@uenv-root@/bin", "/a"}});
    p.update_prefix_path("PATH", {update_kind::append, {"@uenv-root@/sbin"}});
    p.update_prefix_path("MANPATH", {update_kind::set, {"@uenv-root@/man"}});
    p.update_prefix_path("PYTHONPATH", {update_kind::unset, {}});

    const auto r = uenv::replace_root(p, mp("/"));
    REQUIRE(r.scalars().empty());
    const auto& pp = r.prefix_paths();
    REQUIRE(pp.size() == 3u);

    // the updates are kept, in order, with the same operations
    const auto& path = pp.at("PATH").updates();
    REQUIRE(path.size() == 2u);
    REQUIRE(path[0].op == update_kind::prepend);
    REQUIRE(path[0].values == std::vector<std::string>{"//bin", "/a"});
    REQUIRE(path[1].op == update_kind::append);
    REQUIRE(path[1].values == std::vector<std::string>{"//sbin"});

    const auto& man = pp.at("MANPATH").updates();
    REQUIRE(man.size() == 1u);
    REQUIRE(man[0].op == update_kind::set);
    REQUIRE(man[0].values == std::vector<std::string>{"//man"});

    const auto& py = pp.at("PYTHONPATH").updates();
    REQUIRE(py.size() == 1u);
    REQUIRE(py[0].op == update_kind::unset);
    REQUIRE(py[0].values.empty());
}

TEST_CASE("replace_root does not change the patch it is given", "[view]") {
    envvars::patch p;
    p.update_scalar("ROOT", "@uenv-root@");
    const auto r = uenv::replace_root(p, mp("/user-tools"));
    REQUIRE(p.scalars().at("ROOT").value == "@uenv-root@");
    REQUIRE(r.scalars().at("ROOT").value == "/user-tools");
}
