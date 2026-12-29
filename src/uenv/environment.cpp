// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <optional>
#include <string>
#include <string_view>

#include <fmt/core.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <uenv/environment.h>
#include <util/envvars.h>
#include <util/expected.h>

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

} // namespace

std::string to_string(const session_request& r) {
    return nlohmann::json{
        {"uenv", r.uenv}, {"view", json_of(r.view)}, {"repo", json_of(r.repo)}}
        .dump();
}

util::expected<session_request, std::string>
parse_session_request(std::string_view json) {
    try {
        const auto j = nlohmann::json::parse(json);
        if (!j.is_object()) {
            return unexpected{std::string{"the request is not a JSON object"}};
        }
        return session_request{.uenv = j.at("uenv").get<std::string>(),
                               .view = optional_at(j, "view"),
                               .repo = optional_at(j, "repo")};
    } catch (const std::exception& e) {
        return unexpected{fmt::format("invalid request: {}", e.what())};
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

} // namespace uenv
