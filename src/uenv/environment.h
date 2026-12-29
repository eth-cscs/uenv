// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <util/envvars.h>
#include <util/expected.h>

namespace uenv {

// UENV_REQUEST: the request of a session, as the user gave it. The text of the
// uenv list (of uenv run, uenv start or --uenv), of --view and of --repo. An
// option that the user does not give is absent, and null in the JSON:
//
//   {"uenv": "solver-viz,+gdb", "view": "viz", "repo": null}
struct session_request {
    std::string uenv;
    std::optional<std::string> view;
    std::optional<std::string> repo;
    friend bool operator==(const session_request&,
                           const session_request&) = default;
};

std::string to_string(const session_request&);

util::expected<session_request, std::string>
parse_session_request(std::string_view json);

// The request of the session in env: absent if UENV_REQUEST is not set, or is
// not valid, with a warning.
std::optional<session_request> request_from_env(const envvars::state& env);

} // namespace uenv
