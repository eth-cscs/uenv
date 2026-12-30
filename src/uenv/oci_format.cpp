// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include <oci/manifest.h>
#include <oci/types.h>
#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/oci_format.h>
#include <uenv/parse.h>
#include <uenv/view.h>
#include <util/envvars.h>
#include <util/expected.h>
#include <util/jcs.h>
#include <util/lex.h>
#include <util/parse.h>

namespace uenv::oci_format {

using json = nlohmann::json;

namespace {

//
// media types
//

// a media type of uenv: application/vnd.uenv.<type>.v<N>[+json]
struct uenv_media_type {
    // the parts of the type, joined by '.', for example "layer-config"
    std::string type;
    unsigned version;
};

std::optional<uenv_media_type> parse_uenv_media_type(std::string_view text) {
    lex::lexer L(text);
    // consume the token of kind k, with the spelling s if s is not empty
    auto accept = [&L](lex::tok k, std::string_view s = {}) {
        const auto t = L.peek();
        if (t != k || (!s.empty() && t.spelling != s)) {
            return false;
        }
        L.next();
        return true;
    };
    if (!(accept(lex::tok::symbol, "application") && accept(lex::tok::slash) &&
          accept(lex::tok::symbol, "vnd") && accept(lex::tok::dot) &&
          accept(lex::tok::symbol, "uenv") && accept(lex::tok::dot))) {
        return std::nullopt;
    }

    // the parts that follow, separated by '.': the last is the version, v<N>
    std::vector<std::vector<lex::token>> parts;
    do {
        std::vector<lex::token> part;
        while (L == lex::tok::symbol || L == lex::tok::integer ||
               L == lex::tok::dash) {
            part.push_back(L.next());
        }
        if (part.empty()) {
            return std::nullopt;
        }
        parts.push_back(std::move(part));
    } while (accept(lex::tok::dot));
    if (accept(lex::tok::plus) && !accept(lex::tok::symbol, "json")) {
        return std::nullopt;
    }
    if (L != lex::tok::end || parts.size() < 2u) {
        return std::nullopt;
    }

    const auto& v = parts.back();
    if (v.size() != 2u || v[0] != lex::tok::symbol || v[0].spelling != "v" ||
        v[1] != lex::tok::integer) {
        return std::nullopt;
    }
    auto version = util::parse_unsigned(v[1].spelling);
    if (!version) {
        return std::nullopt;
    }
    parts.pop_back();

    std::string type;
    for (const auto& part : parts) {
        if (!type.empty()) {
            type += '.';
        }
        for (const auto& t : part) {
            type += t.spelling;
        }
    }
    return uenv_media_type{.type = std::move(type), .version = *version};
}

//
// strict reading of the fields of a JSON object
//

util::expected<json, std::string> parse_json_object(std::string_view body,
                                                    std::string_view what) {
    auto j = json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) {
        return util::unexpected{fmt::format("{}: invalid JSON", what)};
    }
    if (!j.is_object()) {
        return util::unexpected{fmt::format("{}: must be a JSON object", what)};
    }
    return j;
}

// the field key of the object j, or nullptr if j has no such field
const json* find_field(const json& j, const char* key) {
    auto it = j.find(key);
    return it == j.end() ? nullptr : &*it;
}

util::expected<std::string, std::string>
required_string(const json& j, const char* key, std::string_view what) {
    const auto* v = find_field(j, key);
    if (!v) {
        return util::unexpected{
            fmt::format("{}: the required field '{}' is missing", what, key)};
    }
    if (!v->is_string()) {
        return util::unexpected{
            fmt::format("{}: the field '{}' must be a string", what, key)};
    }
    return v->get<std::string>();
}

util::expected<std::optional<std::string>, std::string>
optional_string(const json& j, const char* key, std::string_view what) {
    const auto* v = find_field(j, key);
    if (!v) {
        return std::optional<std::string>{};
    }
    if (!v->is_string()) {
        return util::unexpected{
            fmt::format("{}: the field '{}' must be a string", what, key)};
    }
    return std::optional<std::string>{v->get<std::string>()};
}

util::expected<bool, std::string> required_bool(const json& j, const char* key,
                                                std::string_view what) {
    const auto* v = find_field(j, key);
    if (!v) {
        return util::unexpected{
            fmt::format("{}: the required field '{}' is missing", what, key)};
    }
    if (!v->is_boolean()) {
        return util::unexpected{
            fmt::format("{}: the field '{}' must be true or false", what, key)};
    }
    return v->get<bool>();
}

// text as a name: what says what the text is, for the message
util::expected<uenv::name, std::string> to_name(const std::string& text,
                                                std::string_view what) {
    auto n = uenv::name::parse(text);
    if (!n) {
        return util::unexpected{
            fmt::format("{} is not a name: {}", what, n.error().message())};
    }
    return *n;
}

util::expected<uenv::name, std::string>
required_name(const json& j, const char* key, std::string_view what) {
    auto s = required_string(j, key, what);
    if (!s) {
        return util::unexpected{std::move(s.error())};
    }
    return to_name(*s, fmt::format("{}: the field '{}'", what, key));
}

//
// the fields of the label, which both configs have at the top level
//

util::expected<label_config, std::string> parse_label(const json& j,
                                                      std::string_view what) {
    auto n = required_name(j, "name", what);
    if (!n) {
        return util::unexpected{std::move(n.error())};
    }
    auto version = required_name(j, "version", what);
    if (!version) {
        return util::unexpected{std::move(version.error())};
    }
    auto release = required_name(j, "release", what);
    if (!release) {
        return util::unexpected{std::move(release.error())};
    }
    label_config c{.name = std::move(*n),
                   .version = std::move(*version),
                   .release = std::move(*release)};

    const auto* meta = find_field(j, "meta");
    if (!meta) {
        return util::unexpected{
            fmt::format("{}: the required field 'meta' is missing", what)};
    }
    if (!meta->is_object()) {
        return util::unexpected{
            fmt::format("{}: the field 'meta' must be an object", what)};
    }
    for (const auto& [key, value] : meta->items()) {
        auto k = to_name(key, fmt::format("{}: the meta key '{}'", what, key));
        if (!k) {
            return util::unexpected{std::move(k.error())};
        }
        if (!value.is_string()) {
            return util::unexpected{fmt::format(
                "{}: the value of the meta key '{}' must be a string", what,
                key)};
        }
        c.meta[std::move(*k)] = value.get<std::string>();
    }
    return c;
}

// the description of a config: empty means absent, and the stored form omits it
void set_description(json& j, const std::string& description) {
    if (!description.empty()) {
        j["description"] = description;
    }
}

util::expected<json, std::string> label_json(const label_config& c,
                                             std::string_view what) {
    if (!c.version || !c.release) {
        return util::unexpected{fmt::format(
            "the {} of {} can not be stored: a stored config has a version "
            "and a release",
            what, c.name)};
    }
    json j = json::object();
    j["name"] = c.name.string();
    j["version"] = c.version->string();
    j["release"] = c.release->string();
    json meta = json::object();
    for (const auto& [key, value] : c.meta) {
        meta[key.string()] = value;
    }
    j["meta"] = std::move(meta);
    return j;
}

// the views field of a config, an object: f reads each view
template <typename View, typename F>
util::expected<std::map<uenv::name, View>, std::string>
parse_views(const json& j, std::string_view what, F&& f) {
    const auto* views = find_field(j, "views");
    if (!views) {
        return util::unexpected{
            fmt::format("{}: the required field 'views' is missing", what)};
    }
    if (!views->is_object()) {
        return util::unexpected{
            fmt::format("{}: the field 'views' must be an object", what)};
    }
    std::map<uenv::name, View> out;
    for (const auto& [key, value] : views->items()) {
        auto n = to_name(key, fmt::format("{}: the view '{}'", what, key));
        if (!n) {
            return util::unexpected{std::move(n.error())};
        }
        const auto view_what = fmt::format("{}: the view '{}'", what, key);
        if (!value.is_object()) {
            return util::unexpected{
                fmt::format("{}: must be an object", view_what)};
        }
        auto v = f(value, std::string_view{view_what});
        if (!v) {
            return util::unexpected{std::move(v.error())};
        }
        out.emplace(std::move(*n), std::move(*v));
    }
    return out;
}

// the env field of a view: an empty patch if there is none
util::expected<envvars::patch, std::string> view_env(const json& v,
                                                     std::string_view what) {
    const auto* env = find_field(v, "env");
    if (!env) {
        return envvars::patch{};
    }
    auto p = env_from_json(*env);
    if (!p) {
        return util::unexpected{fmt::format("{}: {}", what, p.error())};
    }
    return std::move(*p);
}

util::expected<std::optional<uenv::name>, std::string>
parse_default_view(const json& j, std::string_view what) {
    auto d = optional_string(j, "default_view", what);
    if (!d) {
        return util::unexpected{std::move(d.error())};
    }
    if (!*d) {
        return std::optional<uenv::name>{};
    }
    auto n = to_name(**d, fmt::format("{}: the default view", what));
    if (!n) {
        return util::unexpected{std::move(n.error())};
    }
    return std::optional<uenv::name>{std::move(*n)};
}

} // namespace

//
// media types
//

util::expected<void, std::string> check_media_type(std::string_view found,
                                                   std::string_view expected) {
    if (found == expected) {
        return {};
    }
    const auto f = parse_uenv_media_type(found);
    const auto e = parse_uenv_media_type(expected);
    if (f && e && f->type == e->type) {
        return util::unexpected{fmt::format(
            "the object has the media type {}, version {} of "
            "vnd.uenv.{}: this version of uenv reads only version {}{}",
            found, f->version, f->type, e->version,
            f->version > e->version ? ". Use a later version of uenv." : "")};
    }
    return util::unexpected{fmt::format(
        "the object has the media type '{}', not '{}'", found, expected)};
}

//
// the encoding
//

namespace {

template <typename Json>
util::expected<oci::blob, std::string> encode_json(const Json& j) {
    auto bytes = util::jcs(j);
    if (!bytes) {
        return util::unexpected{std::move(bytes.error())};
    }
    return oci::blob::make(*bytes);
}

} // namespace

util::expected<oci::blob, std::string> encode(const json& j) {
    return encode_json(j);
}

util::expected<oci::blob, std::string> encode(const oci::manifest& m) {
    return encode_json(oci::to_json(m));
}

util::expected<oci::blob, std::string> encode(const oci::image_index& i) {
    return encode_json(oci::to_json(i));
}

//
// the environment grammar
//

json env_to_json(const envvars::patch& p) {
    json out = json::object();
    if (!p.prefix_paths().empty()) {
        json list = json::object();
        for (const auto& [name, path] : p.prefix_paths()) {
            json updates = json::array();
            for (const auto& u : path.updates()) {
                updates.push_back(
                    json{{"op", fmt::format("{}", u.op)}, {"value", u.values}});
            }
            list[name] = std::move(updates);
        }
        out["list"] = std::move(list);
    }
    if (!p.scalars().empty()) {
        json scalar = json::object();
        for (const auto& [name, s] : p.scalars()) {
            scalar[name] = s.value ? json(*s.value) : json(nullptr);
        }
        out["scalar"] = std::move(scalar);
    }
    return out;
}

util::expected<envvars::patch, std::string> env_from_json(const json& j) {
    if (!j.is_object()) {
        return util::unexpected{std::string{"env: must be an object"}};
    }
    auto check_name =
        [](const std::string& name) -> util::expected<void, std::string> {
        if (!envvars::validate_name(name)) {
            return util::unexpected{fmt::format(
                "env: '{}' is not a valid variable name: a name has the form "
                "[A-Za-z_][A-Za-z0-9_]*",
                name)};
        }
        return {};
    };

    envvars::patch p;
    if (const auto* scalar = find_field(j, "scalar")) {
        if (!scalar->is_object()) {
            return util::unexpected{
                std::string{"env: the field 'scalar' must be an object"}};
        }
        for (const auto& [name, value] : scalar->items()) {
            if (auto r = check_name(name); !r) {
                return util::unexpected{std::move(r.error())};
            }
            if (value.is_null()) {
                p.update_scalar(name, std::nullopt);
            } else if (value.is_string()) {
                p.update_scalar(name, value.get<std::string>());
            } else {
                return util::unexpected{fmt::format(
                    "env: the value of '{}' must be a string or null", name)};
            }
        }
    }
    if (const auto* list = find_field(j, "list")) {
        if (!list->is_object()) {
            return util::unexpected{
                std::string{"env: the field 'list' must be an object"}};
        }
        for (const auto& [name, updates] : list->items()) {
            if (auto r = check_name(name); !r) {
                return util::unexpected{std::move(r.error())};
            }
            if (!updates.is_array()) {
                return util::unexpected{fmt::format(
                    "env: the updates of '{}' must be a list", name)};
            }
            for (const auto& u : updates) {
                if (!u.is_object()) {
                    return util::unexpected{fmt::format(
                        "env: an update of '{}' must be an object", name)};
                }
                const auto what = fmt::format("env: an update of '{}'", name);
                auto op = required_string(u, "op", what);
                if (!op) {
                    return util::unexpected{std::move(op.error())};
                }
                envvars::update_kind kind;
                if (*op == "set") {
                    kind = envvars::update_kind::set;
                } else if (*op == "prepend") {
                    kind = envvars::update_kind::prepend;
                } else if (*op == "append") {
                    kind = envvars::update_kind::append;
                } else if (*op == "unset") {
                    kind = envvars::update_kind::unset;
                } else {
                    return util::unexpected{fmt::format(
                        "{}: the operation '{}' is not one of set, prepend, "
                        "append and unset",
                        what, *op)};
                }
                const auto* value = find_field(u, "value");
                if (!value) {
                    return util::unexpected{fmt::format(
                        "{}: the required field 'value' is missing", what)};
                }
                if (!value->is_array()) {
                    return util::unexpected{fmt::format(
                        "{}: the field 'value' must be a list of strings",
                        what)};
                }
                std::vector<std::string> values;
                for (const auto& x : *value) {
                    if (!x.is_string()) {
                        return util::unexpected{fmt::format(
                            "{}: the field 'value' must be a list of strings",
                            what)};
                    }
                    values.push_back(x.get<std::string>());
                }
                // update_prefix_path is true if the variable has a value
                if (p.update_prefix_path(name, {kind, std::move(values)})) {
                    return util::unexpected{fmt::format(
                        "env: '{}' is both in 'list' and in 'scalar'", name)};
                }
            }
        }
    }
    return p;
}

//
// the configs
//

util::expected<image_config, std::string>
image_config::make(label_config label, std::string description,
                   std::map<uenv::name, image_view> views,
                   std::optional<uenv::name> default_view) {
    if (default_view && !views.contains(*default_view)) {
        return util::unexpected{fmt::format(
            "the default view '{}' of the image {} is not one of its views",
            *default_view, label)};
    }
    return image_config{.label = std::move(label),
                        .description = std::move(description),
                        .views = std::move(views),
                        .default_view = std::move(default_view)};
}

util::expected<json, std::string> to_json(const layer_config& c) {
    auto j = label_json(c.label, "layer config");
    if (!j) {
        return j;
    }
    set_description(*j, c.description);
    (*j)["mount"] = c.mount.string();
    (*j)["relocatable"] = c.relocatable;
    (*j)["overlay"] = c.overlay;
    json views = json::object();
    for (const auto& [name, v] : c.views) {
        json jv = json::object();
        if (!v.description.empty()) {
            jv["description"] = v.description;
        }
        jv["env"] = env_to_json(v.env);
        views[name.string()] = std::move(jv);
    }
    (*j)["views"] = std::move(views);
    if (c.default_view) {
        (*j)["default_view"] = c.default_view->string();
    }
    return j;
}

util::expected<json, std::string> to_json(const image_config& c) {
    auto j = label_json(c.label, "image config");
    if (!j) {
        return j;
    }
    set_description(*j, c.description);
    json views = json::object();
    for (const auto& [name, v] : c.views) {
        json jv = json::object();
        if (!v.description.empty()) {
            jv["description"] = v.description;
        }
        if (!v.include.empty()) {
            json include = json::array();
            for (const auto& r : v.include) {
                include.push_back(format_as(r));
            }
            jv["include"] = std::move(include);
        }
        if (auto env = env_to_json(v.env); !env.empty()) {
            jv["env"] = std::move(env);
        }
        views[name.string()] = std::move(jv);
    }
    (*j)["views"] = std::move(views);
    if (c.default_view) {
        (*j)["default_view"] = c.default_view->string();
    }
    return j;
}

util::expected<layer_config, std::string>
parse_layer_config(std::string_view body) {
    constexpr std::string_view what = "layer config";
    auto j = parse_json_object(body, what);
    if (!j) {
        return util::unexpected{std::move(j.error())};
    }
    auto label = parse_label(*j, what);
    if (!label) {
        return util::unexpected{std::move(label.error())};
    }
    auto description = optional_string(*j, "description", what);
    if (!description) {
        return util::unexpected{std::move(description.error())};
    }
    auto mount = required_string(*j, "mount", what);
    if (!mount) {
        return util::unexpected{std::move(mount.error())};
    }
    auto mp = mount_point::parse(*mount);
    if (!mp) {
        return util::unexpected{
            fmt::format("{}: the field 'mount' is not a mount point: {}", what,
                        mp.error().message())};
    }
    auto relocatable = required_bool(*j, "relocatable", what);
    if (!relocatable) {
        return util::unexpected{std::move(relocatable.error())};
    }
    auto overlay = required_bool(*j, "overlay", what);
    if (!overlay) {
        return util::unexpected{std::move(overlay.error())};
    }
    auto views = parse_views<layer_view>(
        *j, what,
        [](const json& v, std::string_view view_what)
            -> util::expected<layer_view, std::string> {
            auto description = optional_string(v, "description", view_what);
            if (!description) {
                return util::unexpected{std::move(description.error())};
            }
            auto env = view_env(v, view_what);
            if (!env) {
                return util::unexpected{std::move(env.error())};
            }
            return layer_view{.description = description->value_or(""),
                              .env = std::move(*env)};
        });
    if (!views) {
        return util::unexpected{std::move(views.error())};
    }
    auto default_view = parse_default_view(*j, what);
    if (!default_view) {
        return util::unexpected{std::move(default_view.error())};
    }
    return layer_config::make(std::move(*label), description->value_or(""),
                              std::move(*mp), *relocatable, *overlay,
                              std::move(*views), std::move(*default_view));
}

util::expected<image_config, std::string>
parse_image_config(std::string_view body) {
    constexpr std::string_view what = "image config";
    auto j = parse_json_object(body, what);
    if (!j) {
        return util::unexpected{std::move(j.error())};
    }
    auto label = parse_label(*j, what);
    if (!label) {
        return util::unexpected{std::move(label.error())};
    }
    auto description = optional_string(*j, "description", what);
    if (!description) {
        return util::unexpected{std::move(description.error())};
    }
    auto views = parse_views<image_view>(
        *j, what,
        [](const json& v, std::string_view view_what)
            -> util::expected<image_view, std::string> {
            auto description = optional_string(v, "description", view_what);
            if (!description) {
                return util::unexpected{std::move(description.error())};
            }
            image_view out{.description = description->value_or("")};
            if (const auto* include = find_field(v, "include")) {
                if (!include->is_array()) {
                    return util::unexpected{fmt::format(
                        "{}: the field 'include' must be a list of strings",
                        view_what)};
                }
                for (const auto& x : *include) {
                    if (!x.is_string()) {
                        return util::unexpected{fmt::format(
                            "{}: the field 'include' must be a list of "
                            "strings",
                            view_what)};
                    }
                    auto r = parse_layer_view_ref(x.get<std::string>());
                    if (!r) {
                        return util::unexpected{fmt::format(
                            "{}: the include '{}' is not alias:view: {}",
                            view_what, x.get<std::string>(),
                            r.error().message())};
                    }
                    out.include.push_back(std::move(*r));
                }
            }
            auto env = view_env(v, view_what);
            if (!env) {
                return util::unexpected{std::move(env.error())};
            }
            out.env = std::move(*env);
            return out;
        });
    if (!views) {
        return util::unexpected{std::move(views.error())};
    }
    auto default_view = parse_default_view(*j, what);
    if (!default_view) {
        return util::unexpected{std::move(default_view.error())};
    }
    return image_config::make(std::move(*label), description->value_or(""),
                              std::move(*views), std::move(*default_view));
}

//
// the manifests and the index
//

namespace {

// the descriptor of a manifest, with an artifact type
oci::descriptor manifest_descriptor(const oci::blob& manifest,
                                    std::string_view artifact_type) {
    auto d = manifest.descriptor_of(std::string{oci::media_type_manifest});
    d.artifact_type = std::string{artifact_type};
    return d;
}

// check the media type of a descriptor, and that it has a size: OCI requires
// the size, and the parser of src/oci gives 0 when it is absent
util::expected<void, std::string> check_descriptor(const oci::descriptor& d,
                                                   std::string_view media_type,
                                                   std::string_view what) {
    if (auto r = check_media_type(d.media_type, media_type); !r) {
        return util::unexpected{fmt::format("{}: {}", what, r.error())};
    }
    if (d.size == 0) {
        return util::unexpected{fmt::format("{}: the size is 0", what)};
    }
    return {};
}

// parse a manifest, and check its media type and artifact type
util::expected<oci::manifest, std::string>
parse_uenv_manifest(std::string_view body, std::string_view artifact_type,
                    std::string_view what) {
    auto m = oci::parse_manifest(body);
    if (!m) {
        return util::unexpected{fmt::format("{}: {}", what, m.error())};
    }
    if (m->media_type != oci::media_type_manifest) {
        return util::unexpected{
            fmt::format("{}: the media type '{}' is not an OCI image manifest",
                        what, m->media_type)};
    }
    if (auto r = check_media_type(m->artifact_type, artifact_type); !r) {
        return util::unexpected{fmt::format("{}: {}", what, r.error())};
    }
    return m;
}

// the uenv type of an artifact type, for example "layer" for
// application/vnd.uenv.layer.v1, if it is a media type of uenv
std::optional<std::string> uenv_type_of(std::string_view artifact_type) {
    auto t = parse_uenv_media_type(artifact_type);
    if (!t) {
        return std::nullopt;
    }
    return t->type;
}

} // namespace

oci::descriptor layer_descriptor(const oci::blob& layer_manifest) {
    return manifest_descriptor(layer_manifest, artifact_type_layer);
}

oci::descriptor wrapper_descriptor(const oci::blob& wrapper_manifest) {
    return manifest_descriptor(wrapper_manifest, artifact_type_wrapper);
}

oci::manifest make_layer_manifest(const oci::blob& layer_config,
                                  const oci::digest& squashfs,
                                  std::uint64_t squashfs_size) {
    return oci::manifest{.artifact_type = std::string{artifact_type_layer},
                         .config = layer_config.descriptor_of(
                             std::string{media_type_layer_config}),
                         .layers = {oci::descriptor{
                             .media_type = std::string{media_type_squashfs},
                             .digest = squashfs,
                             .size = static_cast<std::size_t>(squashfs_size)}}};
}

oci::manifest make_wrapper_manifest(const oci::blob& image_config) {
    return oci::manifest{.artifact_type = std::string{artifact_type_wrapper},
                         .config = image_config.descriptor_of(
                             std::string{media_type_image_config}),
                         .layers = {oci::empty_config_descriptor()}};
}

util::expected<oci::image_index, std::string>
make_index(const oci::descriptor& wrapper, std::vector<index_entry> layers) {
    if (layers.empty()) {
        return util::unexpected{
            std::string{"the index of an image needs at least one layer"}};
    }
    std::stable_sort(layers.begin(), layers.end(),
                     [](const index_entry& a, const index_entry& b) {
                         return a.mount < b.mount;
                     });
    oci::image_index index{.artifact_type = std::string{artifact_type_image}};
    index.manifests.push_back(
        oci::descriptor{.media_type = std::string{oci::media_type_manifest},
                        .digest = wrapper.digest,
                        .size = wrapper.size,
                        .artifact_type = std::string{artifact_type_wrapper}});
    for (const auto& e : layers) {
        index.manifests.push_back(oci::descriptor{
            .media_type = std::string{oci::media_type_manifest},
            .digest = e.manifest.digest,
            .size = e.manifest.size,
            .artifact_type = std::string{artifact_type_layer},
            .annotations = {
                {std::string{annotation_alias}, e.alias.string()},
                {std::string{annotation_mount}, e.mount.string()}}});
    }
    return index;
}

util::expected<layer_manifest, std::string>
parse_layer_manifest(std::string_view body) {
    constexpr std::string_view what = "layer manifest";
    auto m = parse_uenv_manifest(body, artifact_type_layer, what);
    if (!m) {
        return util::unexpected{std::move(m.error())};
    }
    if (auto r = check_descriptor(m->config, media_type_layer_config,
                                  fmt::format("{}: the config", what));
        !r) {
        return util::unexpected{std::move(r.error())};
    }
    if (m->layers.size() != 1u) {
        return util::unexpected{
            fmt::format("{}: has {} layers, and a layer manifest has one", what,
                        m->layers.size())};
    }
    if (auto r = check_descriptor(m->layers[0], media_type_squashfs,
                                  fmt::format("{}: the squashfs", what));
        !r) {
        return util::unexpected{std::move(r.error())};
    }
    return layer_manifest{.config = std::move(m->config),
                          .squashfs = std::move(m->layers[0])};
}

util::expected<wrapper_manifest, std::string>
parse_wrapper_manifest(std::string_view body) {
    constexpr std::string_view what = "wrapper manifest";
    auto m = parse_uenv_manifest(body, artifact_type_wrapper, what);
    if (!m) {
        return util::unexpected{std::move(m.error())};
    }
    if (auto r = check_descriptor(m->config, media_type_image_config,
                                  fmt::format("{}: the config", what));
        !r) {
        return util::unexpected{std::move(r.error())};
    }
    return wrapper_manifest{.config = std::move(m->config)};
}

util::expected<image_entries, std::string>
parse_image_index(std::string_view body) {
    constexpr std::string_view what = "image index";
    auto index = oci::parse_index(body);
    if (!index) {
        return util::unexpected{fmt::format("{}: {}", what, index.error())};
    }
    if (index->media_type != oci::media_type_index) {
        return util::unexpected{
            fmt::format("{}: the media type '{}' is not an OCI image index",
                        what, index->media_type)};
    }
    if (auto r = check_media_type(index->artifact_type, artifact_type_image);
        !r) {
        return util::unexpected{fmt::format("{}: {}", what, r.error())};
    }
    if (index->manifests.empty()) {
        return util::unexpected{fmt::format("{}: has no entries", what)};
    }

    std::optional<oci::descriptor> wrapper;
    std::vector<index_entry> layers;
    for (std::size_t i = 0; i < index->manifests.size(); ++i) {
        auto& d = index->manifests[i];
        const auto entry = fmt::format("{}: entry {}", what, i);
        if (d.media_type == oci::media_type_index) {
            return util::unexpected{fmt::format(
                "{} is an index: an index of an image refers only to "
                "manifests",
                entry)};
        }
        if (d.media_type != oci::media_type_manifest) {
            return util::unexpected{
                fmt::format("{} has the media type '{}', not '{}'", entry,
                            d.media_type, oci::media_type_manifest)};
        }
        if (!d.artifact_type) {
            return util::unexpected{
                fmt::format("{} has no artifact type", entry)};
        }
        if (d.size == 0) {
            return util::unexpected{fmt::format("{}: the size is 0", entry)};
        }

        // the wrapper is any version of the wrapper type, so that a later
        // version gets the message of check_media_type
        const auto type = uenv_type_of(*d.artifact_type);
        if (type && *type == *uenv_type_of(artifact_type_wrapper)) {
            if (auto r =
                    check_media_type(*d.artifact_type, artifact_type_wrapper);
                !r) {
                return util::unexpected{
                    fmt::format("{}: {}", entry, r.error())};
            }
            // a wrapper after the first entry: the first entry is the
            // wrapper, or the reader stopped at it
            if (wrapper) {
                return util::unexpected{
                    fmt::format("{}: has more than one wrapper", what)};
            }
            wrapper = std::move(d);
            continue;
        }
        if (i == 0) {
            return util::unexpected{
                fmt::format("{}: the first entry is not the wrapper", what)};
        }
        if (auto r = check_media_type(*d.artifact_type, artifact_type_layer);
            !r) {
            return util::unexpected{fmt::format("{}: {}", entry, r.error())};
        }

        auto annotation = [&](std::string_view key)
            -> util::expected<std::string, std::string> {
            auto it = d.annotations.find(std::string{key});
            if (it == d.annotations.end()) {
                return util::unexpected{
                    fmt::format("{} has no annotation '{}'", entry, key)};
            }
            return it->second;
        };
        auto alias_text = annotation(annotation_alias);
        if (!alias_text) {
            return util::unexpected{std::move(alias_text.error())};
        }
        auto alias = to_name(
            *alias_text, fmt::format("{}: the alias '{}'", entry, *alias_text));
        if (!alias) {
            return util::unexpected{std::move(alias.error())};
        }
        auto mount_text = annotation(annotation_mount);
        if (!mount_text) {
            return util::unexpected{std::move(mount_text.error())};
        }
        auto mount = mount_point::parse(*mount_text);
        if (!mount) {
            return util::unexpected{
                fmt::format("{}: the mount point '{}' is not valid: {}", entry,
                            *mount_text, mount.error().message())};
        }
        layers.push_back(index_entry{.manifest = std::move(d),
                                     .alias = std::move(*alias),
                                     .mount = std::move(*mount)});
    }
    if (layers.empty()) {
        return util::unexpected{fmt::format("{}: has no layers", what)};
    }
    return image_entries{.wrapper = std::move(*wrapper),
                         .layers = std::move(layers)};
}

//
// the objects of a layer or an image
//

util::expected<layer_objects, std::string>
make_layer_objects(const layer_config& cfg, const storage& store) {
    if (!store.digest) {
        return util::unexpected{fmt::format(
            "the layer {} has no objects: its file system image has no digest",
            cfg.label)};
    }
    auto j = to_json(cfg);
    if (!j) {
        return util::unexpected{std::move(j.error())};
    }
    auto config = encode(*j);
    if (!config) {
        return util::unexpected{std::move(config.error())};
    }
    auto manifest =
        encode(make_layer_manifest(*config, *store.digest, store.size));
    if (!manifest) {
        return util::unexpected{std::move(manifest.error())};
    }
    return layer_objects{.config = std::move(*config),
                         .manifest = std::move(*manifest)};
}

util::expected<image_objects, std::string>
make_image_objects(const composed_image& img) {
    if (img.digest()) {
        return util::unexpected{fmt::format(
            "the objects of the image {} can not be made again: it was read "
            "as the index {}, and its objects are the blobs that were read",
            img.label(), *img.digest())};
    }
    std::vector<index_entry> entries;
    for (const auto& l : img.layers()) {
        if (!l.layer.manifest) {
            return util::unexpected{fmt::format(
                "the image {} has no objects: its layer '{}' has no layer "
                "manifest",
                img.label(), l.alias)};
        }
        entries.push_back(index_entry{
            .manifest = *l.layer.manifest, .alias = l.alias, .mount = l.mount});
    }
    // the views of a composed_image are checked: the image config is valid
    auto j = to_json(image_config{.label = img.label(),
                                  .description = img.description(),
                                  .views = img.views(),
                                  .default_view = img.default_view()});
    if (!j) {
        return util::unexpected{std::move(j.error())};
    }
    auto config = encode(*j);
    if (!config) {
        return util::unexpected{std::move(config.error())};
    }
    auto wrapper = encode(make_wrapper_manifest(*config));
    if (!wrapper) {
        return util::unexpected{std::move(wrapper.error())};
    }
    auto index = make_index(wrapper_descriptor(*wrapper), std::move(entries));
    if (!index) {
        return util::unexpected{std::move(index.error())};
    }
    auto index_blob = encode(*index);
    if (!index_blob) {
        return util::unexpected{std::move(index_blob.error())};
    }
    return image_objects{.config = std::move(*config),
                         .wrapper = std::move(*wrapper),
                         .empty = oci::blob::make(oci::empty_config_body),
                         .index = std::move(*index_blob)};
}

std::vector<oci::blob> layer_objects::blobs() const {
    return {config, manifest};
}

std::vector<oci::blob> image_objects::blobs() const {
    return {config, wrapper, empty, index};
}

util::expected<added_objects, std::string>
make_added_objects(const layer_config& cfg, const storage& store,
                   const std::map<uenv::name, std::string>& image_meta,
                   bool as_layer) {
    auto lo = make_layer_objects(cfg, store);
    if (!lo) {
        return util::unexpected{std::move(lo.error())};
    }
    if (as_layer) {
        auto d = lo->manifest.digest();
        return added_objects{.blobs = lo->blobs(), .digest = std::move(d)};
    }
    const auto l = layer::make(cfg, store, layer_descriptor(lo->manifest));
    if (!l) {
        return util::unexpected{l.error()};
    }
    auto img = promote(*l, image_meta);
    if (!img) {
        return util::unexpected{std::move(img.error())};
    }
    auto io = make_image_objects(*img);
    if (!io) {
        return util::unexpected{std::move(io.error())};
    }
    auto blobs = lo->blobs();
    for (auto& b : io->blobs()) {
        blobs.push_back(std::move(b));
    }
    return added_objects{.blobs = std::move(blobs),
                         .digest = io->index.digest()};
}

//
// loading
//

namespace {

// The state of one call to load_object, which is its only user.
//
// A load walks the objects from the top: from an index to its wrapper
// manifest, the image config and the layer manifests, and from each layer
// manifest to its layer config and its file system image. The loader holds
// what each step of the walk needs:
//
//  - read(): the only place where a blob enters the load. It reads the blob
//    with the blob_reader, and checks it against its digest and against the
//    size in the descriptor that refers to it.
//  - reached(): adds the descriptor of a blob to the list, once.
//  - load_layer() and load_image(): the steps of the walk, which parse each
//    object with the readers of this file.
//  - a cache of the layers that are loaded, by the digest of the layer
//    manifest, so that a layer that is in an image more than once is parsed
//    once.
//
// The blob_reader and the file_locator are functions because this file knows
// the form of the objects, but not where they are. The store reads a blob from
// blobs/sha256/<hex>, and its file system images are files in the store. A
// registry fetches a blob over HTTP, and a file system image that is not
// pulled has no local file. The tests read from a map in memory. Thus this
// file needs no file system or network code.
class loader {
  public:
    loader(const blob_reader& read, const file_locator& locate)
        : read_(read), locate_(locate) {
    }

    // the bytes of the blob with the digest d, checked against d and, if the
    // size is known, against the size
    util::expected<std::string, std::string>
    read(const oci::digest& d, std::optional<std::size_t> size,
         std::string_view what) {
        auto bytes = read_(d);
        if (!bytes) {
            return util::unexpected{fmt::format("unable to read the {} {}: {}",
                                                what, d, bytes.error())};
        }
        if (oci::blob::make(*bytes).digest() != d) {
            return util::unexpected{
                fmt::format("the {} {} does not have its digest", what, d)};
        }
        if (size && *size != bytes->size()) {
            return util::unexpected{fmt::format(
                "the {} {} has {} bytes, and the descriptor that refers to it "
                "says {}",
                what, d, bytes->size(), *size)};
        }
        return bytes;
    }

    // add a blob to the list, if it is not in it
    void reached(const oci::descriptor& d) {
        if (seen_.insert(d.digest).second) {
            descriptors_.push_back(oci::descriptor{.media_type = d.media_type,
                                                   .digest = d.digest,
                                                   .size = d.size});
        }
    }

    // add a blob of a layer to the list, and to the list of the layers
    void reached_in_layer(const oci::descriptor& d) {
        reached(d);
        if (layer_seen_.insert(d.digest).second) {
            layer_descriptors_.push_back(
                oci::descriptor{.media_type = d.media_type,
                                .digest = d.digest,
                                .size = d.size});
        }
    }

    // the layer whose layer manifest has the bytes body
    util::expected<layer, std::string> load_layer(const std::string& body) {
        const auto blob = oci::blob::make(body);
        const auto desc = layer_descriptor(blob);
        if (auto it = layers_.find(desc.digest); it != layers_.end()) {
            return it->second;
        }
        auto m = parse_layer_manifest(body);
        if (!m) {
            return util::unexpected{
                fmt::format("the layer {}: {}", desc.digest, m.error())};
        }
        reached_in_layer(desc);
        auto config = read(m->config.digest, m->config.size, "layer config");
        if (!config) {
            return util::unexpected{std::move(config.error())};
        }
        reached_in_layer(m->config);
        auto cfg = parse_layer_config(*config);
        if (!cfg) {
            return util::unexpected{
                fmt::format("the layer {}: {}", desc.digest, cfg.error())};
        }
        reached_in_layer(m->squashfs);
        storage store{.size = m->squashfs.size, .digest = m->squashfs.digest};
        if (locate_) {
            store.file = locate_(m->squashfs.digest);
        }
        auto l = layer::make(std::move(*cfg), std::move(store), desc);
        if (!l) {
            return util::unexpected{
                fmt::format("the layer {}: {}", desc.digest, l.error())};
        }
        layers_.emplace(desc.digest, *l);
        return l;
    }

    // the image whose index has the digest d and the bytes body
    util::expected<composed_image, std::string>
    load_image(const oci::digest& d, const std::string& body) {
        auto entries = parse_image_index(body);
        if (!entries) {
            return util::unexpected{
                fmt::format("the image {}: {}", d, entries.error())};
        }
        auto wrapper = read(entries->wrapper.digest, entries->wrapper.size,
                            "wrapper manifest");
        if (!wrapper) {
            return util::unexpected{std::move(wrapper.error())};
        }
        auto w = parse_wrapper_manifest(*wrapper);
        if (!w) {
            return util::unexpected{
                fmt::format("the image {}: {}", d, w.error())};
        }
        reached(entries->wrapper);
        auto config = read(w->config.digest, w->config.size, "image config");
        if (!config) {
            return util::unexpected{std::move(config.error())};
        }
        reached(w->config);
        // the one layer of the wrapper manifest, which OCI requires
        reached(oci::empty_config_descriptor());
        auto cfg = parse_image_config(*config);
        if (!cfg) {
            return util::unexpected{
                fmt::format("the image {}: {}", d, cfg.error())};
        }
        std::vector<named_layer> layers;
        for (const auto& e : entries->layers) {
            auto manifest =
                read(e.manifest.digest, e.manifest.size,
                     fmt::format("layer manifest of '{}'", e.alias));
            if (!manifest) {
                return util::unexpected{std::move(manifest.error())};
            }
            auto l = load_layer(*manifest);
            if (!l) {
                return util::unexpected{std::move(l.error())};
            }
            layers.push_back(named_layer{
                .alias = e.alias, .mount = e.mount, .layer = std::move(*l)});
        }
        auto img = make_composed_image(d, std::move(cfg->label),
                                       std::move(cfg->description),
                                       std::move(layers), std::move(cfg->views),
                                       std::move(cfg->default_view));
        if (!img) {
            return util::unexpected{
                fmt::format("the image {}: {}", d, img.error())};
        }
        return img;
    }

    // the object, with the blobs that were reached
    loaded_object take(image_or_layer object) && {
        return loaded_object{.object = std::move(object),
                             .descriptors = std::move(descriptors_),
                             .layer_descriptors =
                                 std::move(layer_descriptors_)};
    }

  private:
    const blob_reader& read_;
    const file_locator& locate_;
    std::set<oci::digest> seen_;
    std::vector<oci::descriptor> descriptors_;
    std::set<oci::digest> layer_seen_;
    std::vector<oci::descriptor> layer_descriptors_;
    // the layers that are loaded, by the digest of the layer manifest: a
    // layer can be in an image more than once
    std::map<oci::digest, layer> layers_;
};

// the media type of an OCI manifest or index, if body is a JSON object that
// has one
std::optional<std::string> media_type_of(std::string_view body) {
    auto j = nlohmann::json::parse(body, nullptr, false);
    if (!j.is_object()) {
        return std::nullopt;
    }
    auto it = j.find("mediaType");
    if (it == j.end() || !it->is_string()) {
        return std::nullopt;
    }
    return it->get<std::string>();
}

} // namespace

util::expected<loaded_object, std::string>
load_object(const oci::digest& d, const blob_reader& read,
            const file_locator& locate) {
    loader l{read, locate};
    auto body = l.read(d, std::nullopt, "object");
    if (!body) {
        return util::unexpected{std::move(body.error())};
    }
    const auto type = media_type_of(*body);
    if (type == oci::media_type_manifest) {
        auto layer = l.load_layer(*body);
        if (!layer) {
            return util::unexpected{std::move(layer.error())};
        }
        return std::move(l).take(std::move(*layer));
    }
    if (type == oci::media_type_index) {
        oci::descriptor index{.media_type = std::string{oci::media_type_index},
                              .digest = d,
                              .size = body->size()};
        l.reached(index);
        auto img = l.load_image(d, *body);
        if (!img) {
            return util::unexpected{std::move(img.error())};
        }
        return std::move(l).take(std::move(*img));
    }
    return util::unexpected{fmt::format(
        "the object {} is not a layer manifest or the index of an image", d)};
}

//
// tags
//

util::uenv_id id_of(const oci::digest& d) {
    // the hex of a digest is lowercase hex, longer than 16 characters
    return util::uenv_id::parse(std::string_view{d.hex()}.substr(0, 16))
        .value();
}

util::expected<oci::tag, std::string> make_tag(const label_config& c,
                                               const oci::digest& d) {
    if (!c.version || !c.release) {
        return util::unexpected{fmt::format(
            "{} has no tag: a tag needs a version and a release", c)};
    }
    // the tag is "<readable>-<id>": 1 + 16 characters after the readable part
    constexpr std::size_t max_readable = 128 - 1 - 16;
    auto readable = fmt::format("{}-{}", *c.version, *c.release);
    if (readable.size() > max_readable) {
        readable.resize(max_readable);
    }
    const auto text = fmt::format("{}-{}", readable, id_of(d).string());
    auto t = oci::tag::parse(text);
    if (!t) {
        return util::unexpected{fmt::format("'{}' is not a valid tag: {}", text,
                                            t.error().message())};
    }
    return *t;
}

} // namespace uenv::oci_format
