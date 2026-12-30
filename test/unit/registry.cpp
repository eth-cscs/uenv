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

// the selector of a --registry option
std::optional<uenv::registry_selector>
selector(const std::optional<std::string>& option) {
    if (!option) {
        return std::nullopt;
    }
    auto s = uenv::parse_registry_selector(*option);
    REQUIRE(s);
    return *s;
}

uenv::registry::address
parse(std::string_view text,
      const std::optional<std::string>& option = std::nullopt) {
    const auto cfg = example_config();
    auto a = uenv::registry::parse_address(text, cfg, selector(option));
    INFO(text);
    if (!a) {
        FAIL(a.error());
    }
    return *a;
}

} // namespace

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
        auto t = resolve_target(cfg, selector(option));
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
    auto unknown = resolve_target(cfg, selector("wombat"));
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
    auto empty = resolve_target(none, selector("deploy"));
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
             {"::foo", "the registry"},
             {"ghcr.io/lab/foo", "a tag or a digest"},
             {"ghcr.io/lab/foo@sha256:abc", "the digest"},
             {"ghcr.io/lab/foo:-x", "the tag"},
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
    auto local = uenv::registry::resolve_target(cfg, selector("local"));
    REQUIRE(local);
    REQUIRE(!local->prefix);
    REQUIRE(local->repository(*uenv::name::parse("foo"))->string() == "foo");
    // --registry with a path that is not a repository name: an error of the
    // parser, before a target is made
    auto upper = uenv::parse_registry_selector("ghcr.io/Lab");
    REQUIRE(!upper);
    REQUIRE(upper.error().detail.find("the path of the url") !=
            std::string::npos);
    REQUIRE(upper.error().loc == 8u);
}

TEST_CASE("registry: the destination of a copy", "[address]") {
    // the CSCS site uses the label keys system and uarch
    const auto cfg = example_config(R"(
[label]
at = 'cluster'
)");
    auto dest = [&](std::string_view text) {
        auto d = uenv::registry::parse_destination(text, cfg, std::nullopt);
        REQUIRE(d);
        return *d;
    };
    auto n = [](const char* text) { return *uenv::name::parse(text); };

    // only a registry: no change
    {
        auto d = dest("deploy::");
        REQUIRE(d.where.name == "deploy");
        REQUIRE(prefix_of(d.where) == "uenv/deploy");
        REQUIRE(d.relabel.empty());
    }
    // the examples of uenv 10: a new release, and a new system
    {
        auto d = dest("deploy:::v1");
        REQUIRE(d.relabel == uenv::label_fields{.release = n("v1")});
    }
    {
        auto d = dest("deploy:::v1@santis");
        REQUIRE(d.relabel ==
                uenv::label_fields{.release = n("v1"),
                                   .meta = {{n("cluster"), "santis"}}});
    }
    // each field of a label, and a namespace that replaces the namespace
    {
        auto d = dest("build/test::bar/24.1:v3@eiger%zen2");
        REQUIRE(prefix_of(d.where) == "uenv/test");
        REQUIRE(d.relabel ==
                uenv::label_fields{
                    .name = n("bar"),
                    .version = n("24.1"),
                    .release = n("v3"),
                    .meta = {{n("cluster"), "eiger"}, {n("uarch"), "zen2"}}});
    }
    // a label with no registry: the default registry, and no default system
    {
        auto d = dest("bar");
        REQUIRE(d.where.name == "deploy");
        REQUIRE(d.relabel == uenv::label_fields{.name = n("bar")});
        REQUIRE(dest("").relabel.empty());
    }
    // a registry selector
    {
        auto d =
            uenv::registry::parse_destination(":v2", cfg, selector("build"));
        REQUIRE(d);
        REQUIRE(d->where.name == "build");
        REQUIRE(d->relabel == uenv::label_fields{.release = n("v2")});
    }

    for (auto [text, error] :
         std::initializer_list<std::pair<std::string_view, std::string_view>>{
             {"ghcr.io/lab/foo:v1", "not a full reference"},
             {"nope::", "there is no registry 'nope'"},
             {"deploy:::v1@*", "the system '*'"},
             {"deploy::+foo", "invalid destination 'deploy::+foo'"},
             {"deploy::a b", "invalid destination"},
         }) {
        CAPTURE(text);
        auto d = uenv::registry::parse_destination(text, cfg, std::nullopt);
        REQUIRE(!d);
        REQUIRE_THAT(d.error(),
                     Catch::Matchers::ContainsSubstring(std::string{error}));
    }
}

TEST_CASE("registry: the referrers that travel", "[address]") {
    using uenv::referrer_op;
    using uenv::registry::travels;
    const std::vector<uenv::referrer_rule> rules{
        {.name = "uenv/sbom",
         .artifact_type = "application/spdx+json",
         .subjects = {uenv::referrer_subject::layer},
         .travel = {referrer_op::copy, referrer_op::compose}},
        {.name = "uenv/signature",
         .artifact_type = "application/vnd.dev.sigstore.bundle.v0.3+json",
         .subjects = {uenv::referrer_subject::image},
         .travel = {referrer_op::copy}},
        {.name = "uenv/status",
         .artifact_type = "application/vnd.uenv.status.v1+json",
         .subjects = {uenv::referrer_subject::image},
         .travel = {}},
    };
    const std::optional<std::string> sbom = "application/spdx+json";
    const std::optional<std::string> sig =
        "application/vnd.dev.sigstore.bundle.v0.3+json";
    const std::optional<std::string> status =
        "application/vnd.uenv.status.v1+json";
    REQUIRE(travels(rules, sbom, referrer_op::copy));
    REQUIRE(travels(rules, sbom, referrer_op::compose));
    REQUIRE(travels(rules, sig, referrer_op::copy));
    REQUIRE(!travels(rules, sig, referrer_op::compose));
    REQUIRE(!travels(rules, status, referrer_op::copy));
    REQUIRE(!travels(rules, status, referrer_op::compose));
    // a kind with no rule, or no artifact type, follows the defaults
    for (const auto& type : {std::optional<std::string>{"text/plain"},
                             std::optional<std::string>{}}) {
        REQUIRE(travels(rules, type, referrer_op::copy));
        REQUIRE(travels(rules, type, referrer_op::compose));
        REQUIRE(travels({}, type, referrer_op::copy));
    }
}
