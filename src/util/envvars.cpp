// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <unistd.h>

#include <cctype>

#include <set>
#include <string>
#include <string_view>

#include <fmt/core.h>
#include <spdlog/spdlog.h>

#include <util/envvars.h>
#include <util/strings.h>

namespace envvars {

// Environment variable names can contain any character from the portable
// character set:
//   https://pubs.opengroup.org/onlinepubs/009695099/basedefs/xbd_chap06.html
// except NUL and '=':
//   https://pubs.opengroup.org/onlinepubs/000095399/basedefs/xbd_chap08.html
// in practice, shells and utilities stick to [a-zA-Z_][a-zA-Z0-9_]*
//
// Provide two modes:
//  strict==true  : [a-zA-Z_][a-zA-Z0-9_]*
//  strict==false : no '='
bool validate_name(std::string_view name, bool strict) {
    if (name.empty()) {
        return false;
    }

    if (!strict) {
        return name.find('=') == std::string_view::npos;
    }

    // environment variable names can't start with a digit
    if (std::isdigit(name[0])) {
        return false;
    }

    // assert that characters are characters, digits or underscore
    for (unsigned char c : name) {
        if (!(std::isalnum(c) || c == '_')) {
            return false;
        }
    }

    return true;
}

state::state(char* environ[]) {
    if (environ == nullptr) {
        return;
    }
    for (char** env = environ; *env != nullptr; ++env) {
        const std::string entry(*env);
        if (const auto pos = entry.find('='); pos != std::string::npos) {
            const auto name = entry.substr(0, pos);
            const auto value = entry.substr(pos + 1);
            // Apply weak validation to variable names read from the global set
            // of environment variables in order to follow the directive
            // 'applications shall tolerate the presence of such names.' from
            // the standard:
            //   https://pubs.opengroup.org/onlinepubs/000095399/basedefs/xbd_chap08.html
            if (validate_name(name, false)) {
                variables_[name] = value;
                spdlog::trace("envvars::state init {}='{}'", name, value);
            } else {
                spdlog::warn("envvars::state skipping the invalid "
                             "environment variable name '{}'",
                             name);
            }
        }
    }
}

void state::set(const std::string_view name, std::string_view value) {
    if (validate_name(name)) {
        variables_[std::string(name)] = value;
    } else {
        spdlog::warn("envvars::state::set skipping the invalid "
                     "environment variable name '{}'",
                     name);
    }
}

// similar to set(), however loose validation is applied to the env. var. name,
// which is useful for forwarding all standard and non-standard env. var. names
// in contexts that require it (e.g. forwarding exported bash functions).
void state::forward(const std::string_view name, std::string_view value) {
    // we still have to check to ensure that the name is not empty or
    // contains '='
    if (validate_name(name, false)) {
        variables_[std::string(name)] = value;
    } else {
        spdlog::warn("envvars::state::forward skipping the invalid "
                     "environment variable name '{}'",
                     name);
    }
}

std::optional<std::string> state::get(std::string_view name) const {
    if (validate_name(name)) {
        auto it = variables_.find(std::string(name));
        if (it != variables_.end()) {
            return it->second;
        }
    } else {
        spdlog::warn("envvars::state::get invalid environment variable "
                     "name '{}'",
                     name);
    }
    return std::nullopt;
}

void state::unset(std::string_view name) {
    if (validate_name(name)) {
        // if name is not a key, unordered_map::erase is a noop.
        variables_.erase(std::string(name));
    } else {
        spdlog::warn("envvars::state::unset invalid environment variable "
                     "name '{}'",
                     name);
    }
}

const std::unordered_map<std::string, std::string> state::variables() const {
    return variables_;
}

char** state::c_env() const {
    const auto n = variables_.size();
    char** ev = reinterpret_cast<char**>(malloc((n + 1) * sizeof(char*)));
    spdlog::debug("envvars::state::c_env using {} bytes",
                  (n + 1) * sizeof(char*));
    ev[n] = nullptr;
    unsigned i = 0;
    spdlog::debug("envvars::state::c_env outputing {} variables", n);
    for (auto& p : variables_) {
        // generate a string: name=value
        // length is len(name)+len(value)+2 ('=' and '\0')
        const auto len = p.first.size() + p.second.size() + 2;
        ev[i] = (char*)malloc(len * sizeof(char));
        fmt::format_to_n(ev[i], len - 1, "{}={}", p.first, p.second);
        ev[i][len - 1] = 0;
        spdlog::trace("envvars::state::c_env forwarding {}", ev[i]);
        ++i;
    }

    return ev;
}

void state::clear() {
    variables_.clear();
}

void state::apply_patch(const patch& p, expand_delim mode) {
    for (const auto& [k, v] : p.scalars()) {
        // the value is an optional -> if the optional is null it implies that
        // the variable is to be uset
        if (v.value) {
            auto expanded_value = expand(*(v.value), mode);
            set(v.name, expanded_value);
        } else {
            unset(v.name);
        }
    }
    for (const auto& [k, v] : p.prefix_paths()) {
        auto result = v.get(get(k).value_or(""));
        if (result) {
            auto value = expand(*result, mode);
            set(k, value);
        } else {
            unset(k);
        }
    }
}

std::optional<std::string> user_name(const state& env) {
    for (const auto* name : {"USER", "LOGNAME"}) {
        if (auto value = env.get(name)) {
            if (const auto trimmed = util::trim(*value); !trimmed.empty()) {
                return std::string{trimmed};
            }
        }
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> xdg_dir(const state& env,
                                             std::string_view variable,
                                             std::string_view fallback) {
    if (auto xdg = env.get(variable); xdg && !xdg->empty()) {
        return std::filesystem::path(*xdg);
    }
    if (auto home = env.get("HOME"); home && !home->empty()) {
        return std::filesystem::path(*home) / fallback;
    }
    return std::nullopt;
}

void c_env_free(char** env) {
    if (env == nullptr) {
        return;
    }
    auto p = env;
    while (*p) {
        free(*p);
        ++p;
    }
    free(env);
}

namespace impl {
std::string expand(std::string_view in, expand_delim mode, const state& vars);
}

std::string state::expand(std::string_view src, expand_delim mode) const {
    const auto expanded = impl::expand(src, mode, *this);
    spdlog::trace("envvars::state::expand '{}' -> '{}'", src, expanded);
    return expanded;
}

namespace impl {

struct parser {
    using iterator = std::string_view::const_iterator;

    iterator b;
    iterator e;
    iterator current;
    expand_delim mode;

    parser() = delete;
    parser(const std::string_view str, expand_delim mode = expand_delim::curly)
        : b(std::begin(str)), e(std::end(str)), current(std::begin(str)),
          mode(mode) {
    }
    parser(const parser& other) = delete;
    // parser(const parser& other) = default;

    // process from the current string up to the next delimiter or end of
    // string, whichever is first.
    // return the text from the current position up to where we advanced.
    auto to_delim() {
        auto start = current;
        while (current != e && !start_delim()) {
            ++current;
        }
        return std::string_view{start, current};
    }

    std::optional<std::string_view> parse_name() {
        // eat the ${ or ${@
        current += (mode == expand_delim::curly) ? 2 : 3;

        // start is the first character of the name
        auto start = current;
        // advance until we hit the closing } or @}
        while (current != e && !end_delim()) {
            ++current;
        }

        // ignore the name if we ran off the end of the input without hitting
        // the closing delimiter
        if (current != e && end_delim()) {
            std::string_view result{start, current};
            // eat the } or @}
            current += (mode == expand_delim::curly) ? 1 : 2;
            return result;
        }

        // ran off the end of the input
        return std::nullopt;
    }

    // returns true if the delimiter that marks the start of an environment
    // variable expansion starts at the current position.
    // expansion is indicated by "${" or "${@" for simple and view modes
    // respectively.
    bool start_delim() const {
        if (*current == '$') {
            switch (mode) {
            case expand_delim::curly:
                if (peek() == '{') {
                    return true;
                }
                break;
            case expand_delim::view:
                if (peek() == '{' && peek(2) == '@') {
                    return true;
                }
                break;
            }
        }
        return false;
    }

    // returns true if the delimiter that marks the end of an environment
    // variable expansion starts at the current position.
    // expansion is indicated by "}" or "@}" for simple and view modes
    // respectively.
    bool end_delim() const {
        switch (mode) {
        case expand_delim::curly:
            if (*current == '}') {
                return true;
            }
            break;
        case expand_delim::view:
            if (*current == '@' && peek() == '}') {
                return true;
            }
            break;
        }
        return false;
    }

    char peek(unsigned n = 1) const {
        auto i = current;
        while (i != e && n) {
            ++i;
            --n;
        }
        // return "end of string" if peek ran off the end of the string
        return i == e ? 0 : *i;
    }

    operator bool() const {
        return current != e;
    }
};

// The names that apply_patches has warned about: one warning for each name.
struct view_expansion {
    apply_report report;
    std::set<std::string, std::less<>> invalid;
    std::set<std::string, std::less<>> unset;
};

// expand ${@NAME@} in in, with the values of before, by the rules of
// apply_patches
std::string expand_view(std::string_view in, const state& before,
                        view_expansion& x) {
    std::string result;
    result.reserve(in.size());
    auto P = parser{in, expand_delim::view};
    while (P) {
        auto s = P.to_delim();
        result.append(s.begin(), s.end());
        if (!P) {
            break;
        }
        const auto start = P.current;
        auto name = P.parse_name();
        if (!name) {
            x.report.errors.push_back(fmt::format(
                "the value '{}' has '${{@' with no closing '@}}': the text "
                "from '${{@' to the end is dropped",
                in));
            break;
        }
        if (!validate_name(*name, true)) {
            // keep the text, so that the user can find it in the environment
            result.append(start, P.current);
            if (x.invalid.emplace(*name).second) {
                x.report.warnings.push_back(fmt::format(
                    "'{}' in '${{@{}@}}' is not a valid variable name: the "
                    "text is kept as it is",
                    *name, *name));
            }
        } else if (auto value = before.get(*name)) {
            result += *value;
        } else if (x.unset.emplace(*name).second) {
            x.report.warnings.push_back(fmt::format(
                "the variable {} is not set: it is replaced with an empty "
                "string",
                *name));
        }
    }
    return result;
}

std::string expand(std::string_view in, expand_delim mode, const state& vars) {
    std::string result;
    result.reserve(in.size());

    auto P = parser{in, mode};

    while (P) {
        auto s = P.to_delim();
        result.insert(result.end(), s.begin(), s.end());
        if (P) {
            if (auto name = P.parse_name()) {
                // use strict name checking - don't use strange env.
                // var. names in substitutions
                if (!validate_name(*name, true)) {
                    spdlog::warn("envvars::state::expand: skipping "
                                 "invalid env var name {}",
                                 *name);
                } else {
                    if (auto value = vars.get(*name)) {
                        result += *value;
                    } else {
                        spdlog::warn("envvars::state::expand: env. "
                                     "variable {} does not exist",
                                     *name);
                    }
                }
            } else {
                spdlog::error("envvars::state::expand: unexpected end of "
                              "string while looking for matching '}}': '{}'",
                              in);
            }
        }
    }

    return result;
}

} // namespace impl

apply_report apply_patches(state& env, const std::vector<patch>& patches) {
    impl::view_expansion x;
    for (const auto& p : patches) {
        const state before = env;
        for (const auto& [name, s] : p.scalars()) {
            if (s.value) {
                env.set(name, impl::expand_view(*s.value, before, x));
            } else {
                env.unset(name);
            }
        }
        for (const auto& [name, path] : p.prefix_paths()) {
            // expand the values that the patch adds, not the current value
            prefix_path expanded{name};
            for (auto u : path.updates()) {
                for (auto& v : u.values) {
                    v = impl::expand_view(v, before, x);
                }
                expanded.update(std::move(u));
            }
            if (auto value = expanded.get(env.get(name).value_or(""))) {
                env.set(name, *value);
            } else {
                env.unset(name);
            }
        }
    }
    return std::move(x.report);
}

//
// scalar implementation
//

bool operator==(const scalar& lhs, const scalar& rhs) {
    return lhs.name == rhs.name && lhs.value == rhs.value;
}

//
// prefix_path implementation
//

void prefix_path_update::apply(std::vector<std::string>& in, bool& set) {
    if (op == update_kind::set) {
        in = values;
        set = true;
    } else if (op == update_kind::append) {
        in.insert(in.end(), values.begin(), values.end());
        set = true;
    } else if (op == update_kind::prepend) {
        in.insert(in.begin(), values.begin(), values.end());
        set = true;
    } else {
        in.clear();
        set = false;
    }
}

void prefix_path::update(prefix_path_update u) {
    updates_.push_back(std::move(u));
}

std::optional<std::string>
prefix_path::get(const std::string& initial_value) const {
    auto value = util::split(initial_value, ':', true);
    bool is_set = true;
    for (auto u : updates_) {
        u.apply(value, is_set);
    }
    // if the variable has been unset:
    if (!is_set) {
        return std::nullopt;
    }
    return util::join(":", simplify_prefix_path_list(value));
}

bool prefix_path::unset() const {
    return updates_.back().op == update_kind::unset;
}

///
// patch implementation
//

bool patch::update_scalar(const std::string& name,
                          std::optional<std::string> value) {
    bool conflict = false;
    if (prefix_paths_.count(name)) {
        prefix_paths_.erase(name);
        conflict = true;
    }
    scalars_[name] = {name, std::move(value)};
    return conflict;
}

bool patch::update_prefix_path(const std::string& name,
                               prefix_path_update update) {
    bool conflict = false;
    if (scalars_.count(name)) {
        scalars_.erase(name);
        conflict = true;
    }
    prefix_paths_.try_emplace(name, prefix_path{name});
    prefix_paths_.at(name).update(update);
    return conflict;
}

std::vector<scalar> patch::get_values(
    std::function<std::optional<std::string>(const std::string&)> getenv)
    const {
    std::vector<scalar> vars;
    vars.reserve(scalars_.size() + prefix_paths_.size());

    for (auto& v : scalars_) {
        vars.push_back(v.second);
    }

    for (auto& v : prefix_paths_) {
        if (auto current = getenv(v.first)) {
            if (auto value = v.second.get(*current)) {
                vars.push_back({v.first, *value});
            }
        } else {
            if (auto value = v.second.get()) {
                vars.push_back({v.first, *value});
            }
        }
    }

    return vars;
}

void patch::merge(const patch& other) {
    for (auto& [name, var] : other.scalars()) {
        scalars_[name] = var;
    }
    for (auto& [name, var] : other.prefix_paths()) {
        if (prefix_paths_.count(name) > 0u) {
            auto& pfx = prefix_paths_.at(name);
            for (auto& u : var.updates()) {
                pfx.update(u);
            }
        } else {
            prefix_paths_.try_emplace(name, var);
        }
    }
}

// remove duplicate paths, keeping the paths in the order that they are first
// encountered.
// effectively implements std::unique for an unsorted vector of
// strings, maintaining partial ordering.
std::vector<std::string>
simplify_prefix_path_list(const std::vector<std::string>& in) {
    std::set<std::string> s;
    std::vector<std::string> out;

    out.reserve(in.size());

    for (auto& p : in) {
        // drop all empty paths, which occur when there are two ::, e.g.
        // PATH=/usr/bin::/opt/cuda/bin
        if (p.size() == 0)
            continue;
        // if the path has not already been seen, add it to the output
        if (!s.count(p)) {
            out.push_back(p);
            s.insert(p);
        }
    }

    return out;
}

} // namespace envvars
