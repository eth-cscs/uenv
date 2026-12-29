// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <oci/digest.h>
#include <oci/reference.h>
#include <oci/tag.h>
#include <oci/types.h>
#include <uenv/name.h>
#include <uenv/parse.h>
#include <uenv/registry.h>
#include <util/expected.h>
#include <util/url.h>

namespace uenv::registry {

using util::unexpected;

std::string target::repository(std::string_view name) const {
    if (prefix.empty()) {
        return std::string(name);
    }
    return fmt::format("{}/{}", prefix, name);
}

namespace {

bool is_loopback(const util::url& u) {
    const auto& h = u.host();
    return h == "localhost" || h.starts_with("127.") || h == "[::1]";
}

// The target of a url, with the parts of a namespace after its path.
target make_target(std::string name, const util::url& url,
                   const std::vector<std::string>& ns) {
    auto loc = oci::split_registry(url);
    std::vector<std::string> parts;
    if (!loc.prefix.empty()) {
        parts.push_back(std::move(loc.prefix));
    }
    parts.insert(parts.end(), ns.begin(), ns.end());
    return target{.name = std::move(name),
                  .base = std::move(loc.base),
                  .prefix = fmt::format("{}", fmt::join(parts, "/"))};
}

std::vector<std::string> strings_of(const std::vector<uenv::name>& names) {
    std::vector<std::string> out;
    for (const auto& n : names) {
        out.push_back(n.string());
    }
    return out;
}

// The registry with this name in the configuration. ns, if given, replaces
// its namespace.
util::expected<target, std::string>
named_target(const configuration& cfg, std::string_view name,
             const std::optional<std::vector<std::string>>& ns) {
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
                       ns ? *ns : strings_of(it->namespace_parts));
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
            return make_target(option, *url, {});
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
        std::optional<std::vector<std::string>> ns;
        if (!form->ns.empty()) {
            for (const auto& part : form->ns) {
                if (auto n = uenv::name::parse(part); !n) {
                    return unexpected{fmt::format(
                        "the namespace of '{}': '{}' is not a valid name", text,
                        part)};
                }
            }
            ns = form->ns;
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
    for (const auto& part : form->repository) {
        if (auto n = uenv::name::parse(part); !n) {
            return unexpected{
                fmt::format("the repository of '{}': '{}' is not a valid name",
                            text, part)};
        }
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
    return address{
        .where = make_target(form->host, *url, {}),
        .what = full_reference{
            .repository = fmt::format("{}", fmt::join(form->repository, "/")),
            .reference = std::move(*ref)}};
}

} // namespace uenv::registry
