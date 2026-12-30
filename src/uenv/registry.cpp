// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <oci/reference.h>
#include <oci/repository.h>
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
named_target(const configuration& cfg, const uenv::name& name,
             const std::optional<oci::repository>& ns) {
    auto it = std::ranges::find_if(
        cfg.registries, [&](const auto& r) { return r.name == name; });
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

util::expected<target, std::string>
resolve_target(const configuration& cfg,
               const std::optional<registry_selector>& selector) {
    if (!selector) {
        if (!cfg.default_registry) {
            return unexpected{std::string{
                "there is no default registry: set default_registry in the "
                "configuration, or use --registry"}};
        }
        return named_target(cfg, *cfg.default_registry, std::nullopt);
    }
    if (auto* url = std::get_if<util::url>(&*selector)) {
        return make_target(url->string(), *url, std::nullopt);
    }
    return named_target(cfg, std::get<uenv::name>(*selector), std::nullopt);
}

util::expected<address, std::string>
parse_address(std::string_view text, const configuration& cfg,
              const std::optional<registry_selector>& selector) {
    auto parsed = parse_address_text(text);
    if (!parsed) {
        return unexpected{
            fmt::format("invalid address {}", parsed.error().message())};
    }
    auto with_label =
        [&](util::expected<target, std::string> where,
            const std::string& label) -> util::expected<address, std::string> {
        if (!where) {
            return unexpected{std::move(where.error())};
        }
        auto q = parse_label_query(label, cfg.label, cfg.system_name);
        if (!q) {
            return unexpected{std::move(q.error())};
        }
        return address{.where = std::move(*where), .what = std::move(*q)};
    };

    if (auto* l = std::get_if<address_text::label>(&parsed->form)) {
        return with_label(resolve_target(cfg, selector), l->text);
    }
    if (auto* n = std::get_if<address_text::named>(&parsed->form)) {
        return with_label(named_target(cfg, n->registry, n->ns), n->label);
    }
    auto& e = std::get<address_text::exact>(parsed->form);
    // the url is only a host, so the target has no prefix
    auto where = make_target(e.host.host_port(), e.host, std::nullopt);
    if (!where) {
        return unexpected{std::move(where.error())};
    }
    return address{.where = std::move(*where),
                   .what = exact_object{.repository = std::move(e.repository),
                                        .reference = std::move(e.reference)}};
}

} // namespace uenv::registry
