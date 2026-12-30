// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <fmt/core.h>
#include <fmt/std.h>

#include <uenv/lookup.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/parse.h>
#include <uenv/session.h>
#include <uenv/squashfs_layer.h>
#include <uenv/uenv.h>
#include <uenv/uenv_list.h>
#include <util/expected.h>
#include <util/fs.h>

namespace uenv {

using util::unexpected;

util::expected<std::vector<uenv_request>, std::string>
parse_uenv_list(std::string_view text, const label_keys& keys,
                const std::optional<std::string>& default_system) {
    auto entries = parse_uenv_list_entries(text);
    if (!entries) {
        return unexpected{fmt::format("invalid list of uenv '{}': {}", text,
                                      entries.error().message())};
    }
    std::vector<uenv_request> requests;
    for (const auto& e : *entries) {
        const auto label = e.what.label();
        const auto file = e.what.filename();
        // the uenv as the user wrote it, without the mount point
        const auto request_text = fmt::format(
            "{}{}{}", e.alias ? *e.alias + "=" : "", e.layer ? "+" : "",
            file ? *file : fmt::format("{}", *label));
        auto invalid = [&](const std::string& why) {
            return unexpected{
                fmt::format("invalid uenv '{}': {}", request_text, why)};
        };
        std::optional<uenv::name> alias;
        if (e.alias) {
            auto a = uenv::name::parse(*e.alias);
            if (!a) {
                return invalid(
                    fmt::format("the alias {}", a.error().message()));
            }
            alias = *a;
        }
        std::optional<mount_point> mount;
        if (auto m = e.what.mount()) {
            auto mp = mount_point::parse(*m);
            if (!mp) {
                return invalid(mp.error().message());
            }
            mount = *mp;
        }
        if (file) {
            if (e.layer) {
                return invalid("the layer marker is for a label, not a file");
            }
            auto abs = util::absolute_path(*file);
            if (!abs) {
                return invalid(abs.error());
            }
            requests.push_back({.text = request_text,
                                .alias = alias,
                                .what = abs->lexically_normal(),
                                .mount = mount});
            continue;
        }
        auto q =
            query_of_label(e.layer, *label, keys, default_system, request_text);
        if (!q) {
            return invalid(q.error());
        }
        requests.push_back({.text = request_text,
                            .alias = alias,
                            .what = std::move(*q),
                            .mount = mount});
    }
    return requests;
}

util::expected<resolved_uenv, std::string>
resolve_uenv(std::vector<opened_store>& stores, const uenv_request& request) {
    const auto& r = request;
    if (const auto* file = std::get_if<std::filesystem::path>(&r.what)) {
        auto l = layer_from_squashfs(*file, r.mount);
        if (!l) {
            return unexpected{std::move(l.error())};
        }
        // the mount point of the user is already the one of the layer
        return resolved_uenv{.alias = r.alias, .source = std::move(*l)};
    }
    const auto& q = std::get<label_query>(r.what);
    auto f = find_unique_object(stores, q);
    if (!f) {
        return unexpected{std::move(f.error())};
    }
    auto obj = stores[f->store_index].s.load(f->digest);
    if (!obj) {
        return unexpected{fmt::format("unable to load '{}' from {}: {}", r.text,
                                      stores[f->store_index].repo.path,
                                      obj.error())};
    }
    const auto& repo = stores[f->store_index].repo;
    return resolved_uenv{
        .alias = r.alias,
        .mount = r.mount,
        .source = std::move(obj->object),
        .repo = fmt::format("{}:{}", repo.name, repo.path.string())};
}

util::expected<std::vector<resolved_uenv>, std::string>
resolve_uenvs(std::vector<opened_store>& stores,
              const std::vector<uenv_request>& requests) {
    std::vector<resolved_uenv> out;
    for (const auto& r : requests) {
        auto u = resolve_uenv(stores, r);
        if (!u) {
            return unexpected{std::move(u.error())};
        }
        out.push_back(std::move(*u));
    }
    return out;
}

} // namespace uenv
