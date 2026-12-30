// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <oci/digest.h>
#include <oci/reference.h>
#include <oci/repository.h>
#include <oci/tag.h>
#include <oci/types.h>
#include <uenv/name.h>
#include <uenv/parse.h>
#include <uenv/registry.h>
#include <util/expected.h>
#include <util/url.h>

namespace uenv::registry {

using util::unexpected;

util::expected<oci::repository, util::parse_error>
target::repository(const uenv::name& image) const {
    if (prefix) {
        return prefix->append(image.string());
    }
    return oci::repository::parse(image.string());
}

namespace {

bool is_loopback(const util::url& u) {
    const auto& h = u.host();
    return h == "localhost" || h.starts_with("127.") || h == "[::1]";
}

// The target of a url, with a namespace after its path.
util::expected<target, std::string>
make_target(std::string name, const util::url& url,
            const std::optional<oci::repository>& ns) {
    auto loc = oci::split_registry(url);
    std::optional<oci::repository> prefix;
    if (!loc.prefix.empty()) {
        auto p = oci::repository::parse(loc.prefix);
        if (!p) {
            return unexpected{
                fmt::format("the path of the registry '{}' is not a valid "
                            "repository name: {}",
                            name, p.error().message())};
        }
        prefix = std::move(*p);
    }
    if (ns) {
        if (prefix) {
            // two valid names joined with '/' are a valid name, unless the
            // result is too long
            auto joined = prefix->append(ns->string());
            if (!joined) {
                return unexpected{
                    fmt::format("the repository of the registry '{}': {}", name,
                                joined.error().message())};
            }
            prefix = std::move(*joined);
        } else {
            prefix = ns;
        }
    }
    return target{.name = std::move(name),
                  .origin = std::move(loc.base),
                  .prefix = std::move(prefix)};
}

// The registry with this name in the configuration. ns, if given, replaces
// its namespace.
util::expected<target, std::string>
named_target(const configuration& cfg, std::string_view name,
             const std::optional<oci::repository>& ns) {
    auto it = std::ranges::find_if(
        cfg.registries, [&](const auto& r) { return r.name.string() == name; });
    if (it == cfg.registries.end()) {
        std::vector<std::string> names;
        for (const auto& r : cfg.registries) {
            names.push_back(r.name.string());
        }
        return unexpected{fmt::format(
            "there is no registry '{}': the registries are {}", name,
            names.empty() ? std::string{"(none)"}
                          : fmt::format("{}", fmt::join(names, ", ")))};
    }
    return make_target(it->name.string(), it->url,
                       ns ? ns : it->namespace_path);
}

} // namespace

util::expected<util::url, std::string>
parse_registry_url(std::string_view text) {
    auto u = util::parse_url(text);
    if (!u) {
        return unexpected{fmt::format("'{}' is not a valid url: {}", text,
                                      u.error().message())};
    }
    if (u->scheme() == util::url_scheme::none) {
        // the text parsed: adding a scheme can not make it fail
        u = util::parse_url(
            fmt::format("{}://{}", is_loopback(*u) ? "http" : "https", text));
    }
    if (u->scheme() != util::url_scheme::https &&
        u->scheme() != util::url_scheme::http) {
        return unexpected{
            fmt::format("'{}' must be an http or https url, but names '{}'",
                        text, u->scheme_text())};
    }
    return std::move(*u);
}

util::expected<target, std::string>
resolve_target(const configuration& cfg,
               const std::optional<std::string>& registry_option) {
    if (!registry_option) {
        if (!cfg.default_registry) {
            return unexpected{std::string{
                "there is no default registry: set default_registry in the "
                "configuration, or use --registry"}};
        }
        return named_target(cfg, cfg.default_registry->string(), std::nullopt);
    }
    const auto& option = *registry_option;
    if (auto u = util::parse_url(option)) {
        const bool is_host = u->scheme() != util::url_scheme::none ||
                             u->port() || u->host() == "localhost" ||
                             u->host().find('.') != std::string::npos;
        if (is_host) {
            auto url = parse_registry_url(option);
            if (!url) {
                return unexpected{std::move(url.error())};
            }
            return make_target(option, *url, std::nullopt);
        }
    }
    return named_target(cfg, option, std::nullopt);
}

util::expected<address, std::string>
parse_address(std::string_view text, const configuration& cfg,
              const std::optional<std::string>& registry_option) {
    auto form = parse_address_text(text);
    if (!form) {
        return unexpected{
            fmt::format("invalid address {}", form.error().message())};
    }
    auto with_label =
        [&](target where,
            const std::string& label) -> util::expected<address, std::string> {
        auto q = parse_label_query(label, cfg.label, cfg.system_name);
        if (!q) {
            return unexpected{std::move(q.error())};
        }
        return address{.where = std::move(where), .what = std::move(*q)};
    };

    switch (form->kind) {
    case address_text::form::label: {
        auto t = resolve_target(cfg, registry_option);
        if (!t) {
            return unexpected{std::move(t.error())};
        }
        return with_label(std::move(*t), form->label);
    }
    case address_text::form::named: {
        std::optional<oci::repository> ns;
        if (!form->ns.empty()) {
            auto r = oci::repository::parse(
                fmt::format("{}", fmt::join(form->ns, "/")));
            if (!r) {
                return unexpected{fmt::format("the namespace of '{}': {}", text,
                                              r.error().message())};
            }
            ns = std::move(*r);
        }
        auto t = named_target(cfg, form->registry, ns);
        if (!t) {
            return unexpected{std::move(t.error())};
        }
        return with_label(std::move(*t), form->label);
    }
    case address_text::form::reference:
        break;
    }

    // a full reference
    auto repository = oci::repository::parse(
        fmt::format("{}", fmt::join(form->repository, "/")));
    if (!repository) {
        return unexpected{fmt::format("the repository of '{}': {}", text,
                                      repository.error().message())};
    }
    std::optional<oci::reference> ref;
    if (form->by_digest) {
        auto d = oci::digest::parse(form->reference);
        if (!d) {
            return unexpected{
                fmt::format("'{}' is not a valid digest", form->reference)};
        }
        ref = oci::reference::digest(std::move(*d));
    } else {
        auto t = oci::tag::parse(form->reference);
        if (!t) {
            return unexpected{
                fmt::format("'{}' is not a valid tag", form->reference)};
        }
        ref = oci::reference::tag(std::move(*t));
    }
    auto url = parse_registry_url(form->host);
    if (!url) {
        return unexpected{std::move(url.error())};
    }
    // the url is only a host, so the target has no prefix
    auto where = make_target(form->host, *url, std::nullopt);
    if (!where) {
        return unexpected{std::move(where.error())};
    }
    return address{.where = std::move(*where),
                   .what = exact_object{.repository = std::move(*repository),
                                        .reference = std::move(*ref)}};
}

} // namespace uenv::registry
