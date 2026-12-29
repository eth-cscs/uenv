// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <oci/digest.h>
#include <uenv/concretise.h>
#include <uenv/environment.h>
#include <uenv/label_config.h>
#include <uenv/lookup.h>
#include <uenv/mount.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/parse.h>
#include <uenv/session.h>
#include <uenv/telemetry.h>
#include <uenv/uenv_list.h>
#include <uenv/view.h>
#include <util/envvars.h>
#include <util/expected.h>
#include <util/fs.h>

namespace uenv {

using util::unexpected;

namespace {

nlohmann::json json_of(const std::optional<std::string>& s) {
    return s ? nlohmann::json(*s) : nlohmann::json(nullptr);
}

// the string at key, or nothing if the key is absent or null
std::optional<std::string> optional_at(const nlohmann::json& j,
                                       const char* key) {
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) {
        return std::nullopt;
    }
    return it->get<std::string>();
}

const char* kind_string(session_entry::kind_t k) {
    switch (k) {
    case session_entry::kind_t::layer:
        return "layer";
    case session_entry::kind_t::file:
        return "file";
    case session_entry::kind_t::image:
        break;
    }
    return "image";
}

// the value of a parse, or an exception that the parse of the JSON reports
template <typename T, typename E>
T value_of(util::expected<T, E> r, std::string_view what) {
    if (!r) {
        if constexpr (std::is_same_v<E, std::string>) {
            throw std::runtime_error(fmt::format("{}: {}", what, r.error()));
        } else {
            throw std::runtime_error(
                fmt::format("{}: {}", what, r.error().message()));
        }
    }
    return std::move(*r);
}

// list of environment variables that are ignored in setuid applications
// the full list is defined here:
//      https://sourceware.org/git/?p=glibc.git;a=blob;f=sysdeps/generic/unsecvars.h
std::set<std::string_view> unsecure_envvars__{
    "GCONV_PATH",
    "GETCONF_DIR",
    "GLIBC_TUNABLES",
    "HOSTALIASES",
    "LD_AUDIT",
    "LD_BIND_NOT",
    "LD_BIND_NOW",
    "LD_DEBUG",
    "LD_DEBUG_OUTPUT",
    "LD_DYNAMIC_WEAK",
    "LD_LIBRARY_PATH",
    "LD_ORIGIN_PATH",
    "LD_PRELOAD",
    "LD_PROFILE",
    "LD_PROFILE_OUTPUT",
    "LD_SHOW_AUXV",
    "LD_VERBOSE",
    "LD_WARN",
    "LOCALDOMAIN",
    "LOCPATH",
    "MALLOC_ARENA_MAX",
    "MALLOC_ARENA_TEST",
    "MALLOC_MMAP_MAX_",
    "MALLOC_MMAP_THRESHOLD_",
    "MALLOC_PERTURB_",
    "MALLOC_TOP_PAD_",
    "MALLOC_TRACE",
    "MALLOC_TRIM_THRESHOLD_",
    "NIS_PATH",
    "NLSPATH",
    "RESOLV_HOST_CONF",
    "RES_OPTIONS",
    "TMPDIR",
    "TZDIR",
};

uenv::name name_at(const nlohmann::json& j, const char* key) {
    return value_of(uenv::name::parse(j.at(key).get<std::string>()), key);
}

} // namespace

std::string to_string(const session_request& r) {
    return nlohmann::json{
        {"uenv", r.uenv}, {"view", json_of(r.view)}, {"repo", json_of(r.repo)}}
        .dump();
}

util::expected<session_request, std::string>
parse_session_request(std::string_view json) {
    session_request request;
    try {
        const auto j = nlohmann::json::parse(json);
        if (!j.is_object()) {
            return unexpected{std::string{"the request is not a JSON object"}};
        }
        request = session_request{.uenv = j.at("uenv").get<std::string>(),
                                  .view = optional_at(j, "view"),
                                  .repo = optional_at(j, "repo")};
    } catch (const std::exception& e) {
        return unexpected{fmt::format("invalid request: {}", e.what())};
    }
    // the text is kept as it is, but it must be text that the user could give
    if (auto r = parse_uenv_list_entries(request.uenv); !r) {
        return unexpected{fmt::format("invalid uenv list '{}': {}",
                                      request.uenv, r.error().message())};
    }
    if (request.view) {
        if (auto r = parse_view_requests(*request.view); !r) {
            return unexpected{fmt::format("invalid view '{}': {}",
                                          *request.view, r.error().message())};
        }
    }
    if (request.repo) {
        if (auto r = parse_repo_list(*request.repo); !r) {
            return unexpected{fmt::format("invalid repo '{}': {}",
                                          *request.repo, r.error().message())};
        }
    }
    return request;
}

std::vector<session_entry>
session_entries(const std::vector<resolved_uenv>& uenvs, const session& s,
                const concrete_image& c) {
    std::vector<session_entry> out;
    // make_session keeps the order of the list, one session_uenv for each uenv
    const auto& in_session = s.uenvs();
    for (std::size_t i = 0; i < in_session.size(); ++i) {
        const auto& u = uenvs.at(i);
        session_entry e{.name = in_session[i].name,
                        .label = fmt::format("{}", u.source.label()),
                        .repo = u.repo};
        if (!u.source.is_layer()) {
            e.digest = u.source.as_image().digest();
        } else if (auto d = u.source.as_layer().digest()) {
            e.kind = session_entry::kind_t::layer;
            e.digest = *d;
        } else {
            e.kind = session_entry::kind_t::file;
            if (const auto& f = u.source.as_layer().store.file) {
                e.label = f->string();
            }
        }
        for (const auto& alias : in_session[i].layers) {
            for (const auto& l : s.layers()) {
                if (l.alias == alias) {
                    e.layers.push_back(
                        {.alias = alias,
                         .label = fmt::format("{}", l.layer.label),
                         .mount = l.mount});
                }
            }
        }
        out.push_back(std::move(e));
    }
    for (const auto& v : c.views) {
        // concretise finds an image view first: with no image view of the
        // name, it is a layer view, alias:view
        const bool image_view = s.views().contains(
            image_view_name{.uenv = v.name.prefix, .name = v.name.name});
        for (auto& e : out) {
            if (e.name == v.uenv) {
                e.views.push_back(image_view ? view_request{.name = v.name.name}
                                             : v.name);
            }
        }
    }
    return out;
}

std::string to_string(const std::vector<session_entry>& entries) {
    auto j = nlohmann::json::array();
    for (const auto& e : entries) {
        auto layers = nlohmann::json::array();
        for (const auto& l : e.layers) {
            layers.push_back({{"alias", l.alias.string()},
                              {"label", l.label},
                              {"mount", l.mount.string()}});
        }
        auto views = nlohmann::json::array();
        for (const auto& v : e.views) {
            views.push_back(format_as(v));
        }
        j.push_back({{"name", e.name.string()},
                     {"kind", kind_string(e.kind)},
                     {"label", e.label},
                     {"digest",
                      e.digest ? nlohmann::json(e.digest->string()) : nullptr},
                     {"repo", json_of(e.repo)},
                     {"layers", layers},
                     {"views", views}});
    }
    return j.dump();
}

util::expected<std::vector<session_entry>, std::string>
parse_session_entries(std::string_view json) {
    try {
        const auto j = nlohmann::json::parse(json);
        if (!j.is_array()) {
            return unexpected{std::string{"the session is not a JSON array"}};
        }
        std::vector<session_entry> out;
        for (const auto& item : j) {
            session_entry e{.name = name_at(item, "name"),
                            .label = item.at("label").get<std::string>(),
                            .repo = optional_at(item, "repo")};
            const auto kind = item.at("kind").get<std::string>();
            if (kind == "layer") {
                e.kind = session_entry::kind_t::layer;
            } else if (kind == "file") {
                e.kind = session_entry::kind_t::file;
            } else if (kind != "image") {
                return unexpected{fmt::format(
                    "invalid session: the kind '{}' is not image, layer or "
                    "file",
                    kind)};
            }
            if (auto d = optional_at(item, "digest")) {
                e.digest = value_of(oci::digest::parse(*d), "digest");
            }
            for (const auto& l : item.at("layers")) {
                e.layers.push_back(
                    {.alias = name_at(l, "alias"),
                     .label = l.at("label").get<std::string>(),
                     .mount = value_of(
                         mount_point::parse(l.at("mount").get<std::string>()),
                         "mount")});
            }
            for (const auto& v : item.at("views")) {
                e.views.push_back(
                    value_of(parse_view_request(v.get<std::string>()), "view"));
            }
            out.push_back(std::move(e));
        }
        return out;
    } catch (const std::exception& e) {
        return unexpected{fmt::format("invalid session: {}", e.what())};
    }
}

std::vector<telemetry_data>
session_telemetry(const std::vector<session_entry>& entries, const session& s,
                  const concrete_image& c, const session_request& request) {
    std::vector<telemetry_data> out;
    const auto& in_session = s.uenvs();
    for (const auto& l : s.layers()) {
        telemetry_data T{.mount = l.mount.string(),
                         .label = fmt::format("{}", l.layer.label),
                         .name = l.alias.string(),
                         .request_uenv = request.uenv,
                         .request_view = request.view,
                         .request_repo = request.repo};
        if (const auto& f = l.layer.store.file) {
            T.sqfs = f->string();
        }
        // v1 records the sha256 of the squashfs file, as hex
        if (const auto& d = l.layer.store.digest;
            d && d->algorithm() == "sha256") {
            T.digest = d->hex();
        }
        // the layer views that the session loads, once each
        for (const auto& v : c.views) {
            for (const auto& lv : v.layer_views) {
                if (lv.alias == l.alias &&
                    std::find(T.views.begin(), T.views.end(),
                              lv.view.string()) == T.views.end()) {
                    T.views.push_back(lv.view.string());
                }
            }
        }
        for (std::size_t i = 0; i < in_session.size(); ++i) {
            const auto& aliases = in_session[i].layers;
            if (std::find(aliases.begin(), aliases.end(), l.alias) !=
                aliases.end()) {
                const auto& e = entries.at(i);
                T.item = e.name.string();
                T.item_kind = kind_string(e.kind);
                T.item_label = e.label;
                if (e.digest) {
                    T.item_digest = e.digest->string();
                }
                T.item_repo = e.repo;
                break;
            }
        }
        out.push_back(std::move(T));
    }
    return out;
}

bool in_uenv_session(const envvars::state& e) {
    return e.get("UENV_MOUNT_LIST") && e.get("UENV_VIEW");
}

void forward_unsecure_variables(envvars::state& env, std::string_view prefix) {
    // two loops: a set in the first loop would invalidate its iterators
    std::vector<envvars::scalar> copies;
    for (const auto& [name, value] : env.variables()) {
        if (unsecure_envvars__.contains(name)) {
            copies.push_back({fmt::format("{}{}", prefix, name), value});
        }
    }
    for (const auto& var : copies) {
        env.set(var.name, *(var.value));
    }
}

std::optional<session_request> request_from_env(const envvars::state& env) {
    const auto text = env.get("UENV_REQUEST");
    if (!text) {
        return std::nullopt;
    }
    auto r = parse_session_request(*text);
    if (!r) {
        spdlog::warn("UENV_REQUEST is ignored: {}", r.error());
        return std::nullopt;
    }
    return *r;
}

util::expected<prepared_session, std::string>
prepare_session(const session_options& options, const repo_list& repos,
                const std::optional<std::string>& system_name,
                const envvars::state& calling_environment,
                std::optional<std::string_view> forward_prefix) {
    using util::unexpected;
    const auto& request = options.request;

    // 1. the session, and its concretisation
    auto list = parse_uenv_list(request.uenv, label_keys{}, system_name);
    if (!list) {
        return unexpected{std::move(list.error())};
    }
    std::vector<view_request> views;
    if (request.view) {
        auto v = parse_view_requests(*request.view);
        if (!v) {
            return unexpected{fmt::format("invalid --view '{}': {}",
                                          *request.view, v.error().message())};
        }
        views = std::move(*v);
    }
    std::vector<opened_store> stores;
    for (const auto& r : *list) {
        if (std::holds_alternative<label_query>(r.what)) {
            auto s = open_stores(repos);
            if (!s) {
                return unexpected{std::move(s.error())};
            }
            stores = std::move(*s);
            break;
        }
    }
    auto uenvs = resolve_uenvs(stores, *list);
    if (!uenvs) {
        return unexpected{std::move(uenvs.error())};
    }
    // make_session takes the list, and session_entries needs it after
    auto s = make_session(*uenvs, options.rules);
    if (!s) {
        return unexpected{std::move(s.error())};
    }
    auto c = concretise(*s, views, options.use_default_views);
    if (!c) {
        return unexpected{std::move(c.error())};
    }

    // 2. the squashfs files
    prepared_session out;
    for (const auto& l : s->layers()) {
        // concretise makes sure that each layer has a file
        const auto& file = *l.layer.store.file;
        if (auto r = util::check_file(file); !r) {
            return unexpected{fmt::format("the squashfs file {} of the layer "
                                          "'{}' {}",
                                          file.string(), l.alias, r.error())};
        }
        if (auto r = check_mount_list_path(file); !r) {
            return unexpected{
                fmt::format("the layer '{}': {}", l.alias, r.error())};
        }
        out.mounts.push_back(fmt::format("{}:{}", file.string(), l.mount));
    }

    // 3. the patches of the views
    out.environment = calling_environment;
    auto report = envvars::apply_patches(out.environment, c->patches);

    // 4. the variables of the session
    std::vector<std::string> loaded;
    for (const auto& v : c->views) {
        loaded.push_back(format_as(v.name));
    }
    const auto entries = session_entries(*uenvs, *s, *c);
    out.telemetry = session_telemetry(entries, *s, *c, request);
    auto& env = out.environment;
    env.set("UENV_MOUNT_LIST", fmt::format("{}", fmt::join(out.mounts, ",")));
    env.set("UENV_VIEW", fmt::format("{}", fmt::join(loaded, ",")));
    env.set("UENV_REQUEST", to_string(request));
    env.set("UENV_SESSION", to_string(entries));
    env.set("UENV_TELEMETRY", to_string(out.telemetry));
    env.unset("UENV_LABEL");
    env.unset("UENV_REPO");

    // 5. the variables that a setuid program does not get
    if (forward_prefix) {
        forward_unsecure_variables(env, *forward_prefix);
    }

    out.warnings = s->warnings();
    for (auto& w : report.warnings) {
        out.warnings.push_back(std::move(w));
    }
    out.errors = std::move(report.errors);
    return out;
}

} // namespace uenv
