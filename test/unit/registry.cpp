// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <catch2/catch_all.hpp>
#include <toml++/toml.hpp>

#include <uenv/registry.h>
#include <uenv/settings.h>

namespace uenv::impl::v2 {
util::expected<config_base, uenv::config_error>
parse_config_toml(const toml::table& input, const envvars::state& calling_env);
} // namespace uenv::impl::v2

namespace {

// the registries of the examples in the design of addresses
uenv::configuration example_config(std::string_view extra = "") {
    const std::string text = R"(
default_registry = 'deploy'
system_name = 'daint'

[[registries]]
name      = 'deploy'
url       = 'jfrog.svc.cscs.ch/uenv'
namespace = 'deploy'

[[registries]]
name      = 'build'
url       = 'jfrog.svc.cscs.ch/uenv'
namespace = 'build'

[[registries]]
name      = 'cscs'
url       = 'jfrog.svc.cscs.ch/uenv'

[[registries]]
name      = 'community'
url       = 'ghcr.io/biology'
namespace = 'production/deploy'

[[registries]]
name      = 'local'
url       = 'localhost:5000'
)" + std::string(extra);
    auto base = uenv::impl::v2::parse_config_toml(toml::parse(text), {});
    REQUIRE(base);
    return uenv::generate_configuration(*base);
}

// the repository of the image foo at an address, or of the exact object
std::string repo_of(const uenv::registry::address& a) {
    if (auto* obj = std::get_if<uenv::registry::exact_object>(&a.what)) {
        REQUIRE(!a.where.prefix);
        return obj->repository.string();
    }
    auto r = a.where.repository(*uenv::name::parse("foo"));
    REQUIRE(r);
    return r->string();
}

// the prefix of a target, "" if it has none
std::string prefix_of(const uenv::registry::target& t) {
    return t.prefix ? t.prefix->string() : std::string{};
}

uenv::registry::address
parse(std::string_view text,
      const std::optional<std::string>& option = std::nullopt) {
    const auto cfg = example_config();
    auto a = uenv::registry::parse_address(text, cfg, option);
    INFO(text);
    if (!a) {
        FAIL(a.error());
    }
    return *a;
}

} // namespace

TEST_CASE("registry: parse_registry_url", "[address]") {
    using uenv::registry::parse_registry_url;
    auto url = [](std::string_view text) {
        auto u = parse_registry_url(text);
        INFO(text);
        REQUIRE(u);
        return u->string();
    };
    REQUIRE(url("jfrog.svc.cscs.ch/uenv") == "https://jfrog.svc.cscs.ch/uenv");
    REQUIRE(url("ghcr.io") == "https://ghcr.io");
    // a loopback host is http, unless the scheme is given
    REQUIRE(url("localhost:5000") == "http://localhost:5000");
    REQUIRE(url("localhost") == "http://localhost");
    REQUIRE(url("127.0.0.1:5000/uenv") == "http://127.0.0.1:5000/uenv");
    REQUIRE(url("[::1]:5000") == "http://[::1]:5000");
    REQUIRE(url("https://localhost:5000") == "https://localhost:5000");
    REQUIRE(url("http://ghcr.io") == "http://ghcr.io");
    for (auto bad : {"file://x/uenv", "bad host/uenv", ""}) {
        INFO(bad);
        REQUIRE(!parse_registry_url(bad));
    }
}

TEST_CASE("registry: the repository of an address", "[address]") {
    // the examples of the design
    REQUIRE(repo_of(parse("foo/26.3:v2")) == "uenv/deploy/foo");
    REQUIRE(repo_of(parse("build::foo/26.3:v2")) == "uenv/build/foo");
    REQUIRE(repo_of(parse("cscs/wombat/soup::foo/26.3:v2")) ==
            "uenv/wombat/soup/foo");
    REQUIRE(repo_of(parse("community::foo/26.3:v2")) ==
            "biology/production/deploy/foo");
    REQUIRE(repo_of(parse("foo/26.3:v2", "ghcr.io/lab")) == "lab/foo");
    REQUIRE(repo_of(parse("ghcr.io/wombat/soup/prgenv-gnu:26.6-v2-abc")) ==
            "wombat/soup/prgenv-gnu");
    // a namespace replaces the namespace of the registry, and is not added
    REQUIRE(repo_of(parse("deploy/other::foo/26.3:v2")) == "uenv/other/foo");
    // a registry with no path and no namespace
    REQUIRE(repo_of(parse("local::foo")) == "foo");

    // the base of each
    REQUIRE(parse("foo").where.origin.string() == "https://jfrog.svc.cscs.ch");
    REQUIRE(parse("foo").where.name == "deploy");
    REQUIRE(parse("community::foo").where.origin.string() == "https://ghcr.io");
    REQUIRE(parse("community::foo").where.name == "community");
    REQUIRE(parse("local::foo").where.origin.string() ==
            "http://localhost:5000");
    REQUIRE(parse("localhost:5000/foo:v1").where.origin.string() ==
            "http://localhost:5000");
}

TEST_CASE("registry: the label of an address", "[address]") {
    using uenv::label_query;
    auto query = [](std::string_view text) {
        auto a = parse(text);
        auto* q = std::get_if<label_query>(&a.what);
        REQUIRE(q);
        return *q;
    };
    {
        auto q = query("build::foo/26.3:v2");
        REQUIRE(!q.layer);
        REQUIRE(q.query.name->string() == "foo");
        REQUIRE(q.query.version->string() == "26.3");
        REQUIRE(q.query.release->string() == "v2");
        // the system of the configuration
        REQUIRE(q.query.meta.at(*uenv::name::parse("system")) == "daint");
    }
    {
        auto q = query("+netcdf/4.9:v1@eiger%zen2");
        REQUIRE(q.layer);
        REQUIRE(q.query.meta.at(*uenv::name::parse("system")) == "eiger");
        REQUIRE(q.query.meta.at(*uenv::name::parse("uarch")) == "zen2");
    }
    {
        // an empty label: each image. "+": each layer
        auto images = query("deploy::");
        REQUIRE(!images.layer);
        REQUIRE(!images.query.name);
        auto layers = query("deploy::+");
        REQUIRE(layers.layer);
        REQUIRE(!layers.query.name);
    }
    {
        // the label keys of the configuration
        const auto cfg = example_config("[label]\nat = 'cluster'\n");
        auto a = uenv::registry::parse_address("foo@eiger", cfg, std::nullopt);
        REQUIRE(a);
        const auto& q = std::get<label_query>(a->what);
        REQUIRE(q.query.meta.at(*uenv::name::parse("cluster")) == "eiger");
    }
}

TEST_CASE("registry: a full reference", "[address]") {
    using uenv::registry::exact_object;
    {
        auto a = parse("ghcr.io/lab/foo:26.3-v2");
        const auto& ref = std::get<exact_object>(a.what);
        REQUIRE(!a.where.prefix);
        REQUIRE(a.where.name == "ghcr.io");
        REQUIRE(ref.repository.string() == "lab/foo");
        REQUIRE(ref.reference.is_tag());
        REQUIRE(ref.reference.string() == "26.3-v2");
    }
    {
        const std::string digest = "sha256:" + std::string(64, 'b');
        auto a = parse("ghcr.io/lab/foo@" + digest);
        const auto& ref = std::get<exact_object>(a.what);
        REQUIRE(ref.reference.is_digest());
        REQUIRE(ref.reference.string() == digest);
    }
    {
        // --registry does not change a full reference
        auto a = parse("ghcr.io/lab/foo:v1", "build");
        REQUIRE(a.where.origin.string() == "https://ghcr.io");
    }
}

TEST_CASE("registry: resolve_target", "[address]") {
    using uenv::registry::resolve_target;
    const auto cfg = example_config();
    auto target = [&](const std::optional<std::string>& option) {
        auto t = resolve_target(cfg, option);
        REQUIRE(t);
        return *t;
    };
    REQUIRE(target(std::nullopt).name == "deploy");
    REQUIRE(prefix_of(target(std::nullopt)) == "uenv/deploy");
    REQUIRE(prefix_of(target("build")) == "uenv/build");
    // a host or a url is a registry with no namespace
    REQUIRE(prefix_of(target("ghcr.io/lab")) == "lab");
    REQUIRE(target("ghcr.io/lab").origin.string() == "https://ghcr.io");
    REQUIRE(target("localhost:5000").origin.string() ==
            "http://localhost:5000");
    REQUIRE(target("localhost").origin.string() == "http://localhost");
    // a port makes a host, with no '.'
    REQUIRE(target("myhost:5000").origin.string() == "https://myhost:5000");
    REQUIRE(prefix_of(target("https://jfrog/uenv")) == "uenv");

    // a name that is not a registry lists the registries
    auto unknown = resolve_target(cfg, "wombat");
    REQUIRE(!unknown);
    REQUIRE(unknown.error().find("'wombat'") != std::string::npos);
    REQUIRE(unknown.error().find("deploy, build, cscs, community, local") !=
            std::string::npos);

    // no default registry
    auto none = uenv::generate_configuration(uenv::config_base{});
    auto no_default = resolve_target(none, std::nullopt);
    REQUIRE(!no_default);
    REQUIRE(no_default.error().find("default_registry") != std::string::npos);
    // the error of an unknown name with no registries
    auto empty = resolve_target(none, "deploy");
    REQUIRE(!empty);
    REQUIRE(empty.error().find("(none)") != std::string::npos);
}

TEST_CASE("registry: invalid addresses", "[address]") {
    const auto cfg = example_config();
    for (auto [text, why] :
         std::vector<std::pair<std::string_view, std::string_view>>{
             // X:: is a registry, never a namespace of the default registry
             {"wombat::foo", "there is no registry 'wombat'"},
             {"deploy/a b::foo", "the namespace"},
             {"::foo", "invalid address"},
             {"ghcr.io/lab/foo", "a tag or a digest"},
             {"ghcr.io/lab/foo@sha256:abc", "not a valid digest"},
             {"ghcr.io/lab/foo:-x", "not a valid tag"},
             {"ghcr.io/l b/foo:v1", "the repository"},
             // a repository name is lowercase
             {"ghcr.io/Lab/foo:v1", "lowercase"},
             {"ghcr.io/lab/foo-:v1", "followed by"},
             {"deploy/Wombat::foo", "the namespace"},
             {"deploy/wom-::foo", "the namespace"},
             {"deploy::foo/1.0:v1@@x", ""},
         }) {
        INFO(text);
        auto a = uenv::registry::parse_address(text, cfg, std::nullopt);
        REQUIRE(!a);
        REQUIRE(a.error().find(why) != std::string::npos);
    }
}

TEST_CASE("registry: the repository of an image", "[address]") {
    const auto cfg = example_config();
    auto t = uenv::registry::resolve_target(cfg, std::nullopt);
    REQUIRE(t);
    REQUIRE(t->repository(*uenv::name::parse("prgenv-gnu"))->string() ==
            "uenv/deploy/prgenv-gnu");
    // a uenv name can have uppercase letters and a leading '_', and a
    // repository name can not
    for (auto bad : {"Foo", "_foo", "foo.", "foo-"}) {
        INFO(bad);
        REQUIRE(!t->repository(*uenv::name::parse(bad)));
    }
    // with no prefix, the name is the repository
    auto local = uenv::registry::resolve_target(cfg, "local");
    REQUIRE(local);
    REQUIRE(!local->prefix);
    REQUIRE(local->repository(*uenv::name::parse("foo"))->string() == "foo");
    // --registry with a path that is not a repository name
    auto upper = uenv::registry::resolve_target(cfg, "ghcr.io/Lab");
    REQUIRE(!upper);
    REQUIRE(upper.error().find("ghcr.io/Lab") != std::string::npos);
}
