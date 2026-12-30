// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <charconv>
#include <climits>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <util/expected.h>
#include <util/strings.h>

#include <oci/digest.h>
#include <oci/reference.h>
#include <oci/repository.h>
#include <oci/tag.h>
#include <uenv/env.h>
#include <uenv/log.h>
#include <uenv/parse.h>
#include <uenv/repo_config.h>
#include <uenv/settings.h>
#include <util/lex.h>

namespace uenv {

// the PARSE macro and parse_string are defined in <util/parse.h>; bring the
// latter into scope so the unqualified calls below resolve.
using util::parse_string;

// tokens that can appear in names
// names are used for uenv names, versions, tags
bool is_name_tok(lex::tok t) {
    return t == lex::tok::symbol || t == lex::tok::dash || t == lex::tok::dot ||
           t == lex::tok::integer;
};

// tokens that can be the first token in a name
// don't allow leading dashes and periods
bool is_name_start_tok(lex::tok t) {
    return t == lex::tok::symbol || t == lex::tok::integer;
};

util::expected<std::string, parse_error> parse_name(lex::lexer& L) {
    if (!is_name_start_tok(L.current_kind())) {
        const auto t = L.peek();
        if (t == lex::tok::end) {
            return util::unexpected(
                parse_error{L.string(), "expected a name", t});
        }
        return util::unexpected(parse_error{
            L.string(), fmt::format("found unexpected '{}'", t.spelling), t});
    }
    return parse_string(L, "name", is_name_tok);
}

template <std::unsigned_integral T>
util::expected<T, parse_error> parse_int(lex::lexer& L) {
    const auto t = L.peek();
    if (t != lex::tok::integer) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("{} is not an integer", t.spelling), t});
    }

    auto s = t.spelling;
    T value;
    auto result = std::from_chars(s.data(), s.data() + s.size(), value);

    if (result.ec != std::errc{}) {
        return util::unexpected(
            parse_error{L.string(),
                        fmt::format("{} is not an integer '{}'", s,
                                    std::make_error_code(result.ec).message()),
                        t});
    }

    L.next();

    return value;
}

util::expected<std::uint32_t, parse_error> parse_uint32(lex::lexer& L) {
    return parse_int<std::uint32_t>(L);
}

util::expected<std::uint64_t, parse_error> parse_uint64(lex::lexer& L) {
    return parse_int<std::uint64_t>(L);
}

// all of the symbols that can occur in a path.
// this is a subset of the characters that posix allows (which is
// effectively every character). But it is a sane subset. If the user
// somehow has spaces or colons in their file names, we are doing them a
// favor.
bool is_path_tok(lex::tok t) {
    return t == lex::tok::slash || t == lex::tok::symbol ||
           t == lex::tok::dash || t == lex::tok::dot || t == lex::tok::integer;
};
// require that all paths start with a dot or /
bool is_path_start_tok(lex::tok t) {
    return t == lex::tok::slash || t == lex::tok::dot;
};

// sha256
bool is_sha(lex::tok t) {
    return t == lex::tok::integer || t == lex::tok::symbol;
}

util::expected<std::string, parse_error> parse_path(lex::lexer& L) {
    const auto start = L.peek();
    if (!is_path_start_tok(L.current_kind())) {
        return util::unexpected(parse_error{
            L.string(),
            fmt::format("expected a path which must start with a '/' or '.'"),
            start});
    }
    auto path = parse_string(L, "path", is_path_tok);
    if (!path) {
        return path;
    }

    // a path the operating system cannot represent is rejected here, at the
    // boundary: the std::filesystem calls that consume paths throw on
    // ENAMETOOLONG, and nothing downstream is prepared to catch that.
    if (path->size() >= PATH_MAX) {
        return util::unexpected(parse_error{
            L.string(),
            fmt::format("path is longer than the maximum of {} characters",
                        PATH_MAX - 1),
            start});
    }
    for (const auto& component : util::split(path.value(), '/')) {
        if (component.size() > NAME_MAX) {
            return util::unexpected(parse_error{
                L.string(),
                fmt::format("path component '{}...' is longer than the "
                            "maximum of {} characters",
                            component.substr(0, 16), NAME_MAX),
                start});
        }
    }
    return path;
}

util::expected<std::string, parse_error> parse_path(std::string_view in) {
    auto L = lex::lexer(in);
    auto result = parse_path(L);
    if (!result) {
        return result;
    }

    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return result;
}

util::expected<layer_view_ref, parse_error>
parse_layer_view_ref(std::string_view in) {
    auto L = lex::lexer(in);
    std::string alias;
    PARSE(L, name, alias);
    if (L != lex::tok::colon) {
        return util::unexpected(parse_error{
            L.string(), "expected ':' between the alias and the view",
            L.peek()});
    }
    L.next();
    std::string view;
    PARSE(L, name, view);
    if (auto e = util::expect_end(L, "a layer view"); !e) {
        return util::unexpected(std::move(e.error()));
    }
    // each part is a name: the parses can not fail
    return layer_view_ref{.alias = uenv::name::parse(alias).value(),
                          .view = uenv::name::parse(view).value()};
}

util::expected<std::string, parse_error> parse_name(std::string_view in) {
    auto L = lex::lexer(in);
    auto result = parse_name(L);
    if (!result) {
        return result;
    }

    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return result;
}

util::expected<std::string, parse_error>
parse_referrer_name(std::string_view in) {
    auto L = lex::lexer(in);
    std::string part;
    PARSE(L, name, part);
    while (L.current_kind() == lex::tok::slash) {
        L.next();
        PARSE(L, name, part);
    }
    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return std::string{in};
}

util::expected<view_description, parse_error>
parse_view_description(lex::lexer& L) {
    // there are two valid inputs to parse
    // name1            ->  uenv=none,  name=name1
    // name1:name2      ->  uenv=name1, name=name2
    std::string name1;
    PARSE(L, name, name1);
    if (L.current_kind() == lex::tok::colon) {
        // flush the :
        L.next();
        std::string name2;
        PARSE(L, name, name2);
        return view_description{name1, name2};
    }

    return view_description{{}, name1};
}

// env_view_description is parsed from the UENV_VIEW environemnt variable
// which has the form:
// mount:uenv-name:view-name
util::expected<env_view_description, parse_error>
parse_env_view_description(lex::lexer& L) {
    env_view_description result;
    PARSE(L, path, result.mount);
    if (L != lex::tok::colon) {
        return util::unexpected(
            parse_error{L.string(), "expected ':'", L.peek()});
    }
    // eat colon
    L.next();
    PARSE(L, name, result.uenv);
    if (L != lex::tok::colon) {
        return util::unexpected(
            parse_error{L.string(), "expected ':'", L.peek()});
    }
    // eat colon
    L.next();
    PARSE(L, name, result.name);

    return result;
}

util::expected<uenv_label, parse_error> parse_uenv_label(lex::lexer& L) {
    uenv_label result;

    // labels are of the form:
    // name[/version][:tag][@system][%uarch]
    // - name is required
    // - the other fields are optional
    // - version and tag are required to be in order (tag after version and
    // before uarch or system)
    // - uarch and system come after tag, and can be in any order

    if (is_name_tok(L.current_kind())) {
        PARSE(L, name, result.name);
    }
    // process version and tag in order, if they are present
    if (L.current_kind() == lex::tok::slash) {
        L.next();
        PARSE(L, name, result.version);
    }
    if (L.current_kind() == lex::tok::colon) {
        // the ':' character is also used to set the mount point.
        // do not continue parsing if a path follows the ':'.
        if (is_path_start_tok(L.peek(1).kind)) {
            return result;
        }

        L.next();
        PARSE(L, name, result.tag);
    }
    // process version and system in any order
    bool system = false;
    bool uarch = false;
    while ((L.current_kind() == lex::tok::at && !system) ||
           (L.current_kind() == lex::tok::percent && !uarch)) {
        if (L.current_kind() == lex::tok::at) {
            L.next();
            if (L.current_kind() == lex::tok::star) {
                result.system = std::string("*");
                L.next();
            } else {
                PARSE(L, name, result.system);
            }
            system = true;
        } else if (L.current_kind() == lex::tok::percent) {
            L.next();
            PARSE(L, name, result.uarch);
            uarch = true;
        }
    }

    return result;
}

util::expected<uenv_label, parse_error> parse_uenv_label(std::string_view in) {
    auto L = lex::lexer(in);
    auto result = parse_uenv_label(L);
    if (!result) {
        return result;
    }

    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return result;
}

util::expected<uenv_nslabel, parse_error>
parse_uenv_nslabel(std::string_view in) {
    auto L = lex::lexer(in);
    std::optional<std::string> nspace;

    // check whether in begins with 'name::'. the name is consumed to find
    // out, and the lexer rewound if it is not followed by '::'. peeking ahead
    // one token further on each iteration instead would re-lex from the
    // current position every time, which is quadratic in the length of the
    // name.
    if (is_name_start_tok(L.peek().kind)) {
        const auto start = L.peek().loc;
        while (is_name_tok(L.current_kind())) {
            L.next();
        }
        const bool has_nspace =
            L == lex::tok::colon && L.peek(1) == lex::tok::colon;
        L.seek(start);
        if (has_nspace) {
            // parse the namespace name
            PARSE(L, name, nspace);
            // gobble the ::
            L.next();
            L.next();
        }
    }

    // now parse the label
    auto label = parse_uenv_label(L);
    if (!label) {
        return util::unexpected(label.error());
    }

    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return uenv_nslabel{.nspace = nspace, .label = *label};
}

// parse an individual uenv description
util::expected<uenv_description, parse_error>
parse_uenv_description(lex::lexer& L) {
    const auto k = L.current_kind();

    // try to parse a path
    if (is_path_start_tok(k)) {
        std::string path;
        PARSE(L, path, path);
        if (L.current_kind() == lex::tok::colon) {
            L.next();
            std::string mount;
            PARSE(L, path, mount);
            return uenv_description{path, mount};
        } else {
            return uenv_description{path};
        }
    }

    // try to parse a label
    if (is_name_tok(k)) {
        uenv_label label;
        PARSE(L, uenv_label, label);
        if (L.current_kind() == lex::tok::colon) {
            L.next();
            std::string mount;
            PARSE(L, path, mount);
            return uenv_description{label, mount};
        } else {
            return uenv_description{label};
        }
    }

    // neither path nor name label - oops
    const auto t = L.peek();
    return util::unexpected(parse_error{
        L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
}

util::expected<mount_description, parse_error>
parse_mount_description(lex::lexer& L) {
    mount_description result;

    PARSE(L, path, result.sqfs_path);
    if (L.current_kind() != lex::tok::colon) {
        const auto t = L.peek();
        return util::unexpected(parse_error(
            L.string(),
            fmt::format("expected a ':' separating the squashfs image and "
                        "mount path, found '{}'",
                        t.spelling),
            t));
    }
    // eat the colon
    L.next();
    PARSE(L, path, result.mount_path);

    return result;
}

util::expected<tmpfs_description, parse_error>
parse_tmpfs_description(lex::lexer& L) {
    tmpfs_description result;

    PARSE(L, path, result.mount);
    // size is optional
    if (L.current_kind() == lex::tok::colon) {
        // eat the colon
        L.next();

        PARSE(L, uint64, result.size);
    }
    return result;
}

util::expected<bindmount_description, parse_error>
parse_bindmount_description(lex::lexer& L) {
    bindmount_description result;
    PARSE(L, path, result.src);
    if (L.current_kind() != lex::tok::colon) {
        return util::unexpected{
            parse_error(L.string(),
                        fmt::format("expected a ':' separating the bind-mount "
                                    "src and dest, found '{}'",
                                    L.peek().spelling),
                        L.peek())};
    }
    L.next();
    PARSE(L, path, result.dst);
    return result;
}

/* Public interface.
 * These are the high level functions for parsing raw strings passed to the
 * command line.
 */

// generate a list of view descriptions from a CLI argument,
// e.g. prgenv-gnu:spack,modules
util::expected<std::vector<view_description>, parse_error>
parse_view_args(std::string_view arg) {
    spdlog::trace("parsing view args {}", arg);

    const auto sanitised = util::trim(arg);
    auto L = lex::lexer(sanitised);
    std::vector<view_description> views;

    while (true) {
        view_description v;
        PARSE(L, view_description, v);
        views.push_back(std::move(v));

        if (L.current_kind() != lex::tok::comma) {
            break;
        }
        // eat the comma
        L.next();

        // handle trailing comma elegantly
        if (L.peek() == lex::tok::end) {
            break;
        }
    }
    // if parsing finished and the string has not been
    // consumed, and invalid token was encountered
    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }

    return views;
}

// env_view_description is parsed from the UENV_VIEW environemnt variable
// which has the form:
// mount:uenv-name:view-name
util::expected<std::vector<env_view_description>, parse_error>
parse_env_view_description(std::string_view arg) {
    spdlog::trace("parsing env view description {}", arg);

    const auto sanitised = util::trim(arg);
    std::vector<env_view_description> views;

    // an empty string is valid input: it is possible to have zero views loaded.
    if (sanitised.empty()) {
        return views;
    }
    auto L = lex::lexer(sanitised);

    while (true) {
        env_view_description v;
        PARSE(L, env_view_description, v);
        views.push_back(std::move(v));

        if (L.current_kind() != lex::tok::comma) {
            break;
        }
        // eat the comma
        L.next();

        // handle trailing comma elegantly
        if (L.peek() == lex::tok::end) {
            break;
        }
    }

    // if parsing finished and the string has not been
    // consumed, and invalid token was encountered
    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }

    return views;
}

util::expected<marked_label, parse_error>
parse_marked_label(std::string_view in) {
    auto L = lex::lexer(in);
    marked_label result;
    // [+]: the layer marker
    if (L.current_kind() == lex::tok::plus) {
        L.next();
        result.layer = true;
    }
    PARSE(L, uenv_label, result.label);
    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return result;
}

// parse_view_description reads each part with parse_name, which is the parser
// of uenv::name, so each conversion succeeds
static view_request view_request_of(const view_description& v) {
    if (v.uenv) {
        return view_request{.prefix = uenv::name::parse(*v.uenv).value(),
                            .name = uenv::name::parse(v.name).value()};
    }
    return view_request{.name = uenv::name::parse(v.name).value()};
}

util::expected<view_request, parse_error>
parse_view_request(std::string_view in) {
    auto L = lex::lexer(in);
    view_description v;
    PARSE(L, view_description, v);
    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return view_request_of(v);
}

util::expected<std::vector<view_request>, parse_error>
parse_view_requests(std::string_view in) {
    auto views = parse_view_args(in);
    if (!views) {
        return util::unexpected(std::move(views.error()));
    }
    std::vector<view_request> out;
    for (const auto& v : *views) {
        out.push_back(view_request_of(v));
    }
    return out;
}

util::expected<std::vector<uenv_list_entry>, parse_error>
parse_uenv_list_entries(std::string_view arg) {
    const auto sanitised = util::trim(arg);
    auto L = lex::lexer(sanitised);
    std::vector<uenv_list_entry> entries;

    while (true) {
        uenv_list_entry entry;
        // [alias=]: a name followed by '='. Else the name is the start of a
        // label, and the lexer goes back to it.
        if (is_name_start_tok(L.current_kind())) {
            const auto start = L.peek().loc;
            auto alias = parse_name(L);
            if (alias && L.current_kind() == lex::tok::equals) {
                L.next();
                entry.alias = *alias;
            } else {
                L.seek(start);
            }
        }
        // [+]: the layer marker
        if (L.current_kind() == lex::tok::plus) {
            L.next();
            entry.layer = true;
        }
        PARSE(L, uenv_description, entry.what);
        entries.push_back(std::move(entry));

        if (L.peek() != lex::tok::comma) {
            break;
        }
        // eat the comma
        L.next();

        // handle trailing comma elegantly
        if (L.peek() == lex::tok::end) {
            break;
        }
    }
    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return entries;
}

// parse a comma-separated list of uenv descriptions
util::expected<std::vector<uenv_description>, parse_error>
parse_uenv_args(std::string_view arg) {
    spdlog::trace("parsing uenv args {}", arg);

    const auto sanitised = util::trim(arg);
    auto L = lex::lexer(sanitised);
    std::vector<uenv_description> uenvs;

    while (true) {
        uenv_description desc;
        PARSE(L, uenv_description, desc);
        uenvs.push_back(std::move(desc));

        if (L.peek() != lex::tok::comma) {
            break;
        }
        // eat the comma
        L.next();

        // handle trailing comma elegantly
        if (L.peek() == lex::tok::end) {
            break;
        }
    }
    // if parsing finished and the string has not been consumed,
    // and invalid token was encountered
    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return uenvs;
}

util::expected<uenv_description, parse_error>
parse_uenv_description(std::string_view in) {
    spdlog::trace("parsing uenv description {}", in);

    const auto sanitised = util::trim(in);
    auto L = lex::lexer(sanitised);

    auto result = parse_uenv_description(L);
    if (!result) {
        return result;
    }

    // if parsing finished and the string has not been consumed,
    // and invalid token was encountered
    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }

    return result;
}

// shared by parse_mount_list, parse_tmpfs_list and parse_bindmount_list: a
// comma-separated list of at least one item, so that --sqfs, --tmpfs and
// --bind-mount accept the same list syntax.
template <typename T, typename ParseItem>
util::expected<std::vector<T>, parse_error>
parse_arg_list(std::string_view what, std::string_view arg,
               ParseItem&& parse_item) {
    std::vector<T> result;
    const auto sanitised = util::trim(arg);
    spdlog::trace("{} sanitized `{}`", what, sanitised);
    auto L = lex::lexer(sanitised);
    while (true) {
        auto item = parse_item(L);
        if (!item) {
            return util::unexpected(std::move(item.error()));
        }
        result.push_back(std::move(*item));

        if (L.peek() != lex::tok::comma) {
            break;
        }
        // eat the comma
        L.next();

        // handle trailing comma elegantly
        if (L.peek() == lex::tok::end) {
            break;
        }
    }
    // if parsing finished and the string has not been consumed,
    // and invalid token was encountered
    if (const auto t = L.peek(); t.kind != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol {}", t.spelling), t});
    }
    return result;
}

util::expected<std::vector<mount_description>, parse_error>
parse_mount_list(std::string_view arg) {
    return parse_arg_list<mount_description>("parse_mount_list", arg,
                                             parse_mount_description);
}

// The lists of --tmpfs and --bind-mount are only parsed as part of a
// mount_request, so they are not declared in parse.h (the unit tests declare
// them).

// <mount>[:<size>] items
util::expected<std::vector<tmpfs_description>, parse_error>
parse_tmpfs_list(std::string_view arg) {
    return parse_arg_list<tmpfs_description>("parse_tmpfs", arg,
                                             parse_tmpfs_description);
}

// <src>:<dst> items
util::expected<std::vector<bindmount_description>, parse_error>
parse_bindmount_list(std::string_view arg) {
    return parse_arg_list<bindmount_description>("parse_bindmounts", arg,
                                                 parse_bindmount_description);
}

util::expected<mount_request, std::string>
parse_mount_request(const std::optional<std::string>& sqfs,
                    const std::optional<std::string>& bind_mounts,
                    const std::optional<std::string>& tmpfs) {
    mount_request request;

    if (sqfs) {
        auto r = parse_mount_list(sqfs.value());
        if (!r) {
            return util::unexpected{r.error().message()};
        }
        request.sqfs = std::move(r.value());
    }

    if (bind_mounts) {
        auto r = parse_bindmount_list(bind_mounts.value());
        if (!r) {
            return util::unexpected{fmt::format(
                "failed to parse bind mounts: {}", r.error().message())};
        }
        request.bind_mounts = std::move(r.value());
    }

    if (tmpfs) {
        auto r = parse_tmpfs_list(tmpfs.value());
        if (!r) {
            return util::unexpected{
                fmt::format("failed to parse tmpfs: {}", r.error().message())};
        }
        request.tmpfs = std::move(r.value());
    }

    return request;
}

util::expected<uenv_registry_entry, parse_error>
parse_registry_entry(std::string_view in) {
    const auto sanitised = util::trim(in);
    auto L = lex::lexer(sanitised);

    spdlog::trace("parsing uenv registry entry {}", in);

    uenv_registry_entry r;

    PARSE(L, name, r.nspace);
    if (L.peek() != lex::tok::slash) {
        goto unexpected_symbol;
    }
    L.next();

    PARSE(L, name, r.system);
    if (L.peek() != lex::tok::slash) {
        goto unexpected_symbol;
    }
    L.next();

    PARSE(L, name, r.uarch);
    if (L.peek() != lex::tok::slash) {
        goto unexpected_symbol;
    }
    L.next();

    PARSE(L, name, r.name);
    if (L.peek() != lex::tok::slash) {
        goto unexpected_symbol;
    }
    L.next();

    PARSE(L, name, r.version);
    if (L.peek() != lex::tok::slash) {
        goto unexpected_symbol;
    }
    L.next();

    PARSE(L, name, r.tag);
    if (L.peek() != lex::tok::end) {
        goto unexpected_symbol;
    }
    L.next();

    return r;

unexpected_symbol:
    auto t = L.peek();
    return util::unexpected(parse_error{
        L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
}

// yyyy.mm.dd [hh:mm:ss]
// 2024.12.10
// 2025.1.24
// 2025.01.24
// 2023.07.16 21:13:06
// 2023.07.16T21:13:06
util::expected<uenv_date, parse_error> parse_uenv_date(std::string_view arg) {
    const auto sanitised = util::trim(arg);
    auto L = lex::lexer(sanitised);
    uenv_date date;

    PARSE(L, uint32, date.year);
    if (L.peek() != lex::tok::dash) {
        goto unexpected_symbol;
    }
    L.next();
    PARSE(L, uint32, date.month);
    if (L.peek() != lex::tok::dash) {
        goto unexpected_symbol;
    }
    L.next();
    PARSE(L, uint32, date.day);

    // time to finish - date was in 'yyyy-mm-dd' format
    if (L.peek() == lex::tok::end) {
        goto validate_and_return;
    }

    // continue processing on the assumption that the date is one of
    // 'yyyy-mm-dd hh:mm:ss.uuuuuu+hh:mm'
    // 'yyyy-mm-ddThh:mm:ss.uuuuuu+hh:mm'
    if (!(L.peek() == lex::tok::whitespace ||
          (L.peek() == lex::tok::symbol && L.peek().spelling == "T"))) {
        goto unexpected_symbol;
    }
    // eat whitespace
    L.next();

    PARSE(L, uint32, date.hour);
    if (L.peek() != lex::tok::colon) {
        goto unexpected_symbol;
    }
    L.next();
    PARSE(L, uint32, date.minute);
    if (L.peek() != lex::tok::colon) {
        goto unexpected_symbol;
    }
    L.next();
    PARSE(L, uint32, date.second);

    if (!(L.peek() == lex::tok::end || L.peek() == lex::tok::dot)) {
        goto unexpected_symbol;
    }

validate_and_return:
    if (!date.validate()) {
        auto t = L.peek();
        return util::unexpected(parse_error{
            L.string(), fmt::format("date {} is out of bounds", t.spelling),
            t});
    }
    return date;

unexpected_symbol:
    auto t = L.peek();
    return util::unexpected(parse_error{
        L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
}

// system/cluster names are parsed from different inputs.
// They come in two forms:
//      alps-name: from /etc/xhostname and $SLURM_CLUSTER_NAME
//                 e.g. alps-daint and alps-eiger
//      name     : from $CLUSTER_NAME
//                 e.g. daint and eiger

// tokens that can appear in cluster names
bool is_cluster_tok(lex::tok t) {
    return t == lex::tok::symbol || t == lex::tok::integer;
};

util::expected<std::optional<std::string>, parse_error>
parse_cluster_name(lex::lexer& L) {
    // special case the wild card *
    if (L == lex::tok::star) {
        L.next();
        return std::nullopt;
    }
    return parse_string(L, "cluster", is_cluster_tok);
}

util::expected<std::string, parse_error> parse_xthostname(lex::lexer& L) {
    auto name = parse_string(L, "cluster", is_cluster_tok);
    if (name && L == lex::tok::dash) {
        L.next();
        return parse_string(L, "cluster", is_cluster_tok);
    }
    return name;
}

util::expected<std::optional<std::string>, parse_error>
parse_cluster_name(std::string_view in) {
    const auto sanitised = util::trim(in);
    auto L = lex::lexer(sanitised);
    const auto result = parse_cluster_name(L);
    if (!result) {
        return result;
    }

    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return result;
}

util::expected<std::string, parse_error> parse_xthostname(std::string_view in) {
    const auto sanitised = util::trim(in);
    auto L = lex::lexer(sanitised);
    const auto result = parse_xthostname(L);
    if (!result) {
        return result;
    }

    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return result;
}

// tokens that can appear in repo names
bool is_repo_tok(lex::tok t) {
    return t == lex::tok::symbol || t == lex::tok::integer ||
           t == lex::tok::dash;
};

util::expected<std::string, parse_error> parse_repo_name(lex::lexer& L) {
    const auto start = L.peek().loc;
    if (L != lex::tok::symbol) {
        return util::unexpected(parse_error{
            L.string(), "name must start with letter or underscore", L.peek()});
    }
    while (is_repo_tok(L.peek().kind)) {
        L.next();
    }
    return std::string{L.string().data() + start,
                       L.string().data() + L.peek().loc};
}

util::expected<std::string, parse_error> parse_repo_name(std::string_view in) {
    const auto sanitised = util::trim(in);
    auto L = lex::lexer(sanitised);
    const auto result = parse_repo_name(L);
    if (!result) {
        return result;
    }

    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol '{}'", t.spelling), t});
    }
    return result;
}

// parse one of three ways to describe a repo:
// METHOD       EXAMPLE
// --------------------
// name:        myrepo
// name=path:   myrepo=/store/.uenv
// path:        ./store/.uenv
util::expected<repo_label, parse_error> parse_repo_label(lex::lexer& L) {
    // check whether the description starts with a name
    if (auto name = parse_repo_name(L)) {
        // check whether the label is of the form name=path
        if (L == lex::tok::equals) {
            // eat the leading '=' token
            L.next();
            if (auto path = parse_path(L)) {

                return repo_name_path{.name = name.value(),
                                      .path =
                                          std::filesystem::path(path.value())};
            } else {
                return util::unexpected{path.error()};
            }
        }
        return name.value();
    } else if (auto path = parse_path(L)) {
        return std::filesystem::path(path.value());
    }
    return util::unexpected{parse_error{
        L.string(),
        "expected a repo description (one of [name], [path] or [name,path])",
        L.peek()}};
}

// Parse an individual repo description
// For cli arguments that take one, and one only, descriptions.
util::expected<repo_label, parse_error> parse_repo_label(std::string_view in) {
    const auto sanitised = util::trim(in);
    auto L = lex::lexer(sanitised);
    auto label = parse_repo_label(L);
    if (!label) {
        return util::unexpected{label.error()};
    }

    // if parsing finished and the string has not been consumed,
    // and invalid token was encountered
    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol {}", t.spelling), t});
    }

    return label;
}

// Parse a comma-separated repo list
// /store/repo,scratch=/scratch/.uenv,
util::expected<std::vector<repo_label>, parse_error>
parse_repo_list(std::string_view in) {
    const auto sanitised = util::trim(in);
    auto L = lex::lexer(sanitised);

    std::vector<repo_label> labels;
    while (true) {
        if (auto label = parse_repo_label(L)) {
            labels.push_back(std::move(label.value()));
        } else {
            return util::unexpected{label.error()};
        }

        if (L.peek() != lex::tok::comma) {
            break;
        }
        L.next();

        // handle trailing comma elegantly
        if (L.peek() == lex::tok::end) {
            break;
        }
    }
    // if parsing finished and the string has not been consumed,
    // and invalid token was encountered
    if (const auto t = L.peek(); t != lex::tok::end) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected symbol {}", t.spelling), t});
    }

    return labels;
}

// tokens that can appear in configuration keys
bool is_key_tok(lex::tok t) {
    return t == lex::tok::symbol || t == lex::tok::dash ||
           t == lex::tok::integer;
};

// tokens that can be the first token in a key
// don't allow leading dashes or integers
bool is_key_start_tok(lex::tok t) {
    return t == lex::tok::symbol;
};

util::expected<std::string, parse_error> parse_key(lex::lexer& L) {
    if (!is_key_start_tok(L.current_kind())) {
        const auto t = L.peek();
        return util::unexpected(parse_error{
            L.string(), fmt::format("found unexpected '{}'", t.spelling), t});
    }
    return parse_string(L, "key", is_key_tok);
}

// TODO: deprecate as soon as the old config file format is dropped
util::expected<config_line, parse_error>
parse_config_line(std::string_view arg) {
    const auto line = util::trim(arg);
    spdlog::trace("parsing config line '{}'", arg);
    auto L = lex::lexer(line);

    auto skip_whitespace = [&L]() {
        while (L.peek() == lex::tok::whitespace) {
            L.next();
        }
    };

    config_line result;

    // empty lines or lines that start with '#' are skipped
    if (line.empty() || line[0] == '#') {
        return {};
    }

    // parse the key
    PARSE(L, key, result.key);

    skip_whitespace();

    // check for '='
    if (L.peek() != lex::tok::equals) {
        auto t = L.peek();
        return util::unexpected(parse_error{
            L.string(), fmt::format("expected '=', found '{}'", t.spelling),
            t});
    }
    // consume '='
    L.next();

    skip_whitespace();

    result.value = line.substr(L.peek().loc);

    return result;
}

// not super strict as per the semver standard.
// however - valid semvers are parsed, though it might also parse invalid
// semver.
util::expected<util::semver, parse_error> parse_semver(std::string_view arg) {
    const auto input = util::trim(arg);
    spdlog::trace("parsing semver '{}'", input);
    auto L = lex::lexer(input);

    util::semver result{};

    // major       (required)
    if (auto r = parse_uint32(L)) {
        result.major = *r;
    } else {
        return r;
    }

    // consume '.'
    if (L != lex::tok::dot) {
        return util::unexpected(
            parse_error{L.string(), "expected a .", L.peek()});
    }
    L.next();

    // .minor      (required)
    if (auto r = parse_uint32(L)) {
        result.minor = *r;
    } else {
        return r;
    }

    // .point      (optional)
    if (L == lex::tok::dot) {
        L.next();
        if (auto r = parse_uint32(L)) {
            result.patch = *r;
        } else {
            return r;
        }
    }

    auto parse_semver_blob =
        [&input, &L]() -> util::expected<std::string, parse_error> {
        using enum lex::tok;
        const auto b = L.peek().loc;
        while (L == symbol || L == dot || L == integer || L == dash) {
            L.next();
        }
        const auto e = L.peek().loc;
        if (b == e) {
            return util::unexpected(parse_error{
                L.string(), "empty prerelease after dash", L.peek()});
        }
        return std::string{input.data() + b, input.data() + e};
    };

    // -prerelease (optional)
    if (L == lex::tok::dash) {
        L.next(); // consume dash
        if (auto r = parse_semver_blob()) {
            result.prerelease = *r;
        } else {
            return util::unexpected{r.error()};
        }
    }

    // +build      (optional)
    if (L == lex::tok::plus) {
        L.next(); // consume plus
        if (auto r = parse_semver_blob()) {
            result.build = *r;
        } else {
            return util::unexpected{r.error()};
        }
    }

    if (L != lex::tok::end) {
        return util::unexpected(parse_error(
            L.string(), "unexpected symbol at end of version", L.peek()));
    }

    return result;
}

namespace {

// The error of a parser that read the part of in that starts at offset,
// moved to its place in in. what, if not empty, names the part.
parse_error error_in(std::string_view in, const parse_error& e,
                     std::size_t offset, std::string_view what = {}) {
    return parse_error{
        in, what.empty() ? e.detail : fmt::format("{}: {}", what, e.detail),
        static_cast<unsigned>(e.loc + offset), e.width};
}

// The rule of Docker: the text starts with a host if its first part, before
// the first '/', contains a '.' or a ':', or is localhost. A scheme ("https:")
// contains a ':'.
bool starts_with_host(std::string_view text) {
    auto L = lex::lexer(text);
    const auto first = L.peek();
    while (L != lex::tok::end && L != lex::tok::slash) {
        if (L == lex::tok::dot || L == lex::tok::colon) {
            return true;
        }
        L.next();
    }
    return first.kind == lex::tok::symbol && first.spelling == "localhost" &&
           L.peek().loc == first.spelling.size();
}

} // namespace

util::expected<registry_url, parse_error>
parse_registry_url(std::string_view text) {
    auto u = util::parse_url(text);
    if (!u) {
        return util::unexpected{std::move(u.error())};
    }
    if (u->scheme() == util::url_scheme::none) {
        // the text parsed: adding a scheme can not make it fail
        u = util::parse_url(
            fmt::format("{}://{}", u->is_loopback() ? "http" : "https", text));
    }
    if (u->scheme() != util::url_scheme::https &&
        u->scheme() != util::url_scheme::http) {
        return util::unexpected{parse_error{
            text,
            fmt::format("a registry url must be http or https, not '{}'",
                        u->scheme_text()),
            0, static_cast<unsigned>(u->scheme_text().size())}};
    }
    if (!u->query().empty() || !u->fragment().empty()) {
        return util::unexpected{
            parse_error{text, "a registry url has no query or fragment", 0,
                        static_cast<unsigned>(text.size())}};
    }
    // the path is the end of the text: remove the '/' before it, and the '/'
    // after it
    std::string_view path = u->path();
    auto offset = text.size() - path.size();
    if (path.starts_with('/')) {
        path.remove_prefix(1);
        ++offset;
    }
    while (path.ends_with('/')) {
        path.remove_suffix(1);
    }
    registry_url out{.origin = u->origin(), .path = std::nullopt};
    if (!path.empty()) {
        auto r = oci::repository::parse(path);
        if (!r) {
            return util::unexpected{
                error_in(text, r.error(), offset, "the path of the url")};
        }
        out.path = std::move(*r);
    }
    return out;
}

util::expected<registry_selector, parse_error>
parse_registry_selector(std::string_view text) {
    if (starts_with_host(text)) {
        auto url = parse_registry_url(text);
        if (!url) {
            return util::unexpected{std::move(url.error())};
        }
        return std::move(*url);
    }
    auto n = uenv::name::parse(text);
    if (!n) {
        return util::unexpected{error_in(
            text, n.error(), 0, "not the name of a registry or a url")};
    }
    return std::move(*n);
}

util::expected<address_text, parse_error>
parse_address_text(std::string_view in) {
    std::vector<lex::token> toks;
    {
        auto L = lex::lexer(in);
        while (L.current_kind() != lex::tok::end) {
            toks.push_back(L.next());
        }
    }
    const auto end_loc = static_cast<unsigned>(in.size());
    auto loc_of = [&](std::size_t i) {
        return i < toks.size() ? toks[i].loc : end_loc;
    };
    auto fail = [&](std::string why, std::size_t i) {
        return util::unexpected{parse_error{in, std::move(why), loc_of(i),
                                            i < toks.size() ? 1u : 0u}};
    };
    // the text between the locations [b, e) of in
    auto text_of = [&](unsigned b, unsigned e) { return in.substr(b, e - b); };

    // reg[/ns]::label
    for (std::size_t i = 0; i + 1 < toks.size(); ++i) {
        if (toks[i].kind == lex::tok::colon &&
            toks[i + 1].kind == lex::tok::colon) {
            const auto colons = loc_of(i);
            // the registry ends at the first '/', if it is before the colons
            std::size_t slash = 0;
            while (slash < i && toks[slash].kind != lex::tok::slash) {
                ++slash;
            }
            const auto reg_end = loc_of(slash);
            auto reg = uenv::name::parse(text_of(0, reg_end));
            if (!reg) {
                return util::unexpected{
                    error_in(in, reg.error(), 0, "the registry")};
            }
            std::optional<oci::repository> ns;
            if (reg_end < colons) {
                auto r = oci::repository::parse(text_of(reg_end + 1, colons));
                if (!r) {
                    return util::unexpected{
                        error_in(in, r.error(), reg_end + 1, "the namespace")};
                }
                ns = std::move(*r);
            }
            return address_text{
                .form = address_text::named{
                    .registry = std::move(*reg),
                    .ns = std::move(ns),
                    .label = std::string(in.substr(loc_of(i + 2)))}};
        }
    }

    // a full reference starts with a host: the part before the first '/'
    // contains '.' or ':', or is localhost. A text with no '/' is a label.
    std::size_t slash = 0;
    while (slash < toks.size() && toks[slash].kind != lex::tok::slash) {
        ++slash;
    }
    auto as_label = [&] {
        return address_text{.form =
                                address_text::label{.text = std::string(in)}};
    };
    if (slash == toks.size()) {
        return as_label();
    }
    const auto host_text = text_of(0, toks[slash].loc);
    if (!starts_with_host(in)) {
        return as_label();
    }
    if (slash == 0) {
        return fail("the host is empty", 0);
    }

    // the reference: '@' and a digest, else ':' and a tag after the last '/'
    std::size_t ref = toks.size();
    bool by_digest = false;
    for (std::size_t i = slash + 1; i < toks.size(); ++i) {
        if (toks[i].kind == lex::tok::at) {
            ref = i;
            by_digest = true;
            break;
        }
    }
    if (!by_digest) {
        for (std::size_t i = toks.size(); i-- > slash + 1;) {
            if (toks[i].kind == lex::tok::slash) {
                break;
            }
            if (toks[i].kind == lex::tok::colon) {
                ref = i;
                break;
            }
        }
    }
    if (ref == toks.size()) {
        return fail("a full reference must end with a tag or a digest",
                    toks.size());
    }
    if (ref + 1 == toks.size()) {
        return fail(by_digest ? "the digest is empty" : "the tag is empty",
                    toks.size());
    }

    // the text of the host has no '/', so the url has no path
    auto host = parse_registry_url(host_text);
    if (!host) {
        return util::unexpected{error_in(in, host.error(), 0, "the host")};
    }
    const auto repo_begin = loc_of(slash + 1);
    auto repository = oci::repository::parse(text_of(repo_begin, loc_of(ref)));
    if (!repository) {
        return util::unexpected{
            error_in(in, repository.error(), repo_begin, "the repository")};
    }
    const auto ref_begin = loc_of(ref + 1);
    const auto ref_text = in.substr(ref_begin);
    std::optional<oci::reference> reference;
    if (by_digest) {
        auto d = oci::digest::parse(ref_text);
        if (!d) {
            return util::unexpected{
                error_in(in, d.error(), ref_begin, "the digest")};
        }
        reference = oci::reference::digest(std::move(*d));
    } else {
        auto t = oci::tag::parse(ref_text);
        if (!t) {
            return util::unexpected{
                error_in(in, t.error(), ref_begin, "the tag")};
        }
        reference = oci::reference::tag(std::move(*t));
    }
    return address_text{
        .form = address_text::exact{.host = std::move(host->origin),
                                    .repository = std::move(*repository),
                                    .reference = std::move(*reference)}};
}

} // namespace uenv
