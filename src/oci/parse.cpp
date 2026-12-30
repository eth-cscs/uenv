// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <oci/parse.h>
#include <util/lex.h>
#include <util/parse.h>
#include <util/sha.h>
#include <util/strings.h>
#include <util/url.h>

namespace oci {

// the parsing scaffolding lives in util; use the unqualified name here (as
// src/uenv/parse.cpp does) so the parse_error{...} constructions read cleanly.
using util::parse_error;

namespace {

//
// token predicates
//

// alphanumeric run: the lexer splits e.g. "sha256" into symbol("sha") +
// integer("256") and a hex string into alternating symbol/integer tokens, so
// both a digest algorithm and its hex value are runs of these two kinds.
bool is_alnum_tok(lex::tok t) {
    return t == lex::tok::symbol || t == lex::tok::integer;
}

// The tokens of a restricted name of RFC 6838, of which a media type is made:
// letters, digits and "!#$&-^_.+". The lexer has no token for '^', so a media
// type with '^' is not accepted: no artifact type uses it.
bool is_media_name_tok(lex::tok t) {
    switch (t) {
    case lex::tok::symbol:
    case lex::tok::integer:
    case lex::tok::bang:
    case lex::tok::hash:
    case lex::tok::dollar:
    case lex::tok::amp:
    case lex::tok::dash:
    case lex::tok::dot:
    case lex::tok::plus:
        return true;
    default:
        return false;
    }
}

// OCI tag grammar body: [a-zA-Z0-9_][a-zA-Z0-9._-]{0,127}. underscore is part
// of a symbol token.
bool is_tag_tok(lex::tok t) {
    return t == lex::tok::symbol || t == lex::tok::integer ||
           t == lex::tok::dot || t == lex::tok::dash;
}

// an unquoted auth-parameter value: everything up to a ',', whitespace or the
// end. an invalid byte (anything outside the lexer's ascii alphabet) ends the
// value too, and is then rejected by the separator check that follows it.
bool is_unquoted_value_tok(lex::tok t) {
    switch (t) {
    case lex::tok::comma:
    case lex::tok::whitespace:
    case lex::tok::dquote:
    case lex::tok::end:
    case lex::tok::error:
        return false;
    default:
        return true;
    }
}

// the hex length expected for a recognised algorithm, or 0 if unrecognised.
std::size_t hex_length(std::string_view algorithm) {
    if (algorithm == "sha256") {
        return 64;
    }
    if (algorithm == "sha512") {
        return 128;
    }
    return 0;
}

bool is_lower_hex(std::string_view s) {
    for (char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) {
            return false;
        }
    }
    return true;
}

} // namespace

util::expected<digest, util::parse_error> parse_digest(std::string_view text) {
    const auto s = util::trim(text);
    lex::lexer L(s);

    const auto algo_tok = L.peek();
    auto algorithm = util::parse_string(L, "digest algorithm", is_alnum_tok);
    if (!algorithm) {
        return util::unexpected(algorithm.error());
    }
    if (L != lex::tok::colon) {
        const auto t = L.peek();
        return util::unexpected(parse_error{
            L.string(), "expected ':' separating the algorithm and value", t});
    }
    L.next(); // consume ':'

    const auto hex_tok = L.peek();
    auto hex = util::parse_string(L, "digest value", is_alnum_tok);
    if (!hex) {
        return util::unexpected(hex.error());
    }
    if (auto e = util::expect_end(L, "digest"); !e) {
        return util::unexpected(e.error());
    }

    const auto want = hex_length(*algorithm);
    if (want == 0) {
        return util::unexpected(parse_error{
            L.string(),
            fmt::format("unsupported digest algorithm '{}'", *algorithm),
            algo_tok});
    }
    if (hex->size() != want) {
        return util::unexpected(
            parse_error{L.string(),
                        fmt::format("expected {} hex characters, got {}", want,
                                    hex->size()),
                        hex_tok});
    }
    if (!is_lower_hex(*hex)) {
        return util::unexpected(parse_error{
            L.string(), "the digest value is not lowercase hex", hex_tok});
    }

    // parse_digest is a friend of digest, so it can use the private
    // constructor.
    return digest{std::move(*algorithm), std::move(*hex)};
}

util::expected<tag, util::parse_error> parse_tag(std::string_view text) {
    const auto s = util::trim(text);
    lex::lexer L(s);

    const auto start = L.peek();
    // the OCI tag grammar forbids a leading '.' or '-'.
    if (L != lex::tok::symbol && L != lex::tok::integer) {
        return util::unexpected(parse_error{
            L.string(), fmt::format("'{}' is not a valid tag", s), start});
    }
    auto value = util::parse_string(L, "tag", is_tag_tok);
    if (!value) {
        return util::unexpected(value.error());
    }
    if (auto e = util::expect_end(L, "tag"); !e) {
        return util::unexpected(e.error());
    }
    if (value->size() > 128) {
        return util::unexpected(parse_error{
            L.string(), "a tag may be at most 128 characters", start});
    }
    // parse_tag is a friend of tag, so it can use the private constructor.
    return tag{std::move(*value)};
}

util::expected<repository, util::parse_error>
parse_repository(std::string_view text) {
    // The grammar is on characters, and the lexer joins '.', '_' and '-' with
    // the letters around them: so this parser reads characters.
    const auto n = text.size();
    auto fail = [&](std::string why, std::size_t at) {
        return util::unexpected(parse_error{
            text, std::move(why), static_cast<unsigned>(at), at < n ? 1u : 0u});
    };
    auto alnum = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    auto is_separator = [](char c) { return c == '.' || c == '_' || c == '-'; };

    // Each pass of the loop reads a run of letters and digits, then a '/', a
    // separator or the end. after_separator: the run follows a separator.
    std::size_t i = 0;
    bool after_separator = false;
    while (true) {
        if (i == n || text[i] == '/') {
            if (after_separator) {
                return fail("a separator must be followed by a letter or a "
                            "digit",
                            i);
            }
            return fail(n == 0 ? "a repository name can not be empty"
                               : "a component of a repository name is empty",
                        i);
        }
        if (!alnum(text[i])) {
            const char c = text[i];
            if (c >= 'A' && c <= 'Z') {
                return fail("a repository name must be lowercase", i);
            }
            if (is_separator(c)) {
                return fail(after_separator
                                ? "a separator must be followed by a letter "
                                  "or a digit"
                                : fmt::format("a component can not start "
                                              "with '{}'",
                                              c),
                            i);
            }
            return fail(
                fmt::format("'{}' is not allowed in a repository name", c), i);
        }
        while (i < n && alnum(text[i])) {
            ++i;
        }
        after_separator = false;
        if (i == n) {
            break;
        }
        if (text[i] == '/') {
            ++i;
        } else if (text[i] == '.') {
            ++i;
            after_separator = true;
        } else if (text[i] == '_') {
            ++i;
            if (i < n && text[i] == '_') {
                ++i;
            }
            after_separator = true;
        } else if (text[i] == '-') {
            while (i < n && text[i] == '-') {
                ++i;
            }
            after_separator = true;
        }
        // else: the next pass reports the character
    }
    if (n > 255) {
        return fail("a repository name can have at most 255 characters", 255);
    }
    // parse_repository is a friend of repository, so it can use the private
    // constructor.
    return repository{std::string(text)};
}

util::expected<std::string, util::parse_error>
parse_media_type(std::string_view text) {
    lex::lexer L(text);
    for (const auto* part : {"type", "subtype"}) {
        const auto start = L.peek();
        // a restricted name starts with a letter or a digit: '_' is a part of
        // a symbol token
        if ((L != lex::tok::symbol && L != lex::tok::integer) ||
            start.spelling.front() == '_') {
            if (L == lex::tok::end || L == lex::tok::slash) {
                return util::unexpected(parse_error{
                    L.string(),
                    fmt::format("the {} of a media type is empty", part),
                    start});
            }
            return util::unexpected(parse_error{
                L.string(),
                fmt::format("the {} of a media type must start with a letter "
                            "or a digit",
                            part),
                start});
        }
        auto name = util::parse_string(L, part, is_media_name_tok);
        if (!name) {
            return util::unexpected(name.error());
        }
        if (name->size() > 127) {
            return util::unexpected(parse_error{
                L.string(),
                fmt::format("the {} of a media type has more than 127 "
                            "characters",
                            part),
                start});
        }
        if (part == std::string_view{"type"}) {
            if (L == lex::tok::end) {
                return util::unexpected(parse_error{
                    L.string(), "a media type has the form type/subtype",
                    L.peek()});
            }
            if (L != lex::tok::slash) {
                const auto t = L.peek();
                return util::unexpected(parse_error{
                    L.string(),
                    fmt::format("'{}' is not allowed in a media type",
                                t.spelling),
                    t});
            }
            L.next(); // consume '/'
        }
    }
    if (L != lex::tok::end) {
        const auto t = L.peek();
        return util::unexpected(parse_error{
            L.string(),
            fmt::format("'{}' is not allowed in a media type", t.spelling), t});
    }
    return std::string{text};
}

util::expected<reference, util::parse_error>
parse_reference(std::string_view text) {
    // a digest is unambiguous (it contains ':'); try it first.
    if (auto d = parse_digest(text)) {
        return reference::digest(*d);
    }

    auto t = parse_tag(text);
    if (!t) {
        return util::unexpected(t.error());
    }
    return reference::tag(std::move(*t));
}

util::expected<bearer_challenge, util::parse_error>
parse_bearer_challenge(std::string_view text) {
    const auto full = util::trim(text);
    lex::lexer L(full);

    // scheme: a case-insensitive "Bearer" token. "Bearerish" lexes as a single
    // symbol and so is rejected here; "Basic" likewise.
    const auto scheme_tok = L.peek();
    if (L != lex::tok::symbol ||
        util::to_lower(scheme_tok.spelling) != "bearer") {
        return util::unexpected(parse_error{
            full, "expected a 'Bearer' authentication scheme", scheme_tok});
    }
    L.next(); // consume the scheme
    if (L != lex::tok::whitespace && L != lex::tok::end) {
        const auto t = L.peek();
        return util::unexpected(parse_error{
            full, "expected whitespace after the 'Bearer' scheme", t});
    }
    if (L == lex::tok::whitespace) {
        L.next();
    }

    // the fields are collected into locals and the challenge is built at the
    // end, once the realm has parsed: a bearer_challenge holds a util::url,
    // which cannot be default-constructed - there is no "empty url" to stand in
    // for "not seen yet".
    std::optional<std::string> realm_text;
    std::string service;
    std::vector<std::string> scopes;
    while (L != lex::tok::end) {
        // parameter name.
        const auto key_tok = L.peek();
        if (L != lex::tok::symbol) {
            return util::unexpected(
                parse_error{full, "expected a parameter name", key_tok});
        }
        const std::string key = util::to_lower(L.next().spelling);

        if (L == lex::tok::whitespace) {
            L.next();
        }
        if (L != lex::tok::equals) {
            const auto t = L.peek();
            return util::unexpected(
                parse_error{full, "expected '=' after the parameter name", t});
        }
        L.next(); // consume '='
        if (L == lex::tok::whitespace) {
            L.next();
        }

        // parameter value: a quoted string (whose content may contain any byte,
        // so it is read raw rather than tokenised) or a bare token run.
        std::string value;
        if (L == lex::tok::dquote) {
            const unsigned q = L.peek().loc; // position of the opening '"'
            std::size_t i = static_cast<std::size_t>(q) + 1;
            std::string buf;
            bool closed = false;
            while (i < full.size()) {
                const char c = full[i];
                if (c == '\\' && i + 1 < full.size()) {
                    buf.push_back(full[i + 1]);
                    i += 2;
                    continue;
                }
                if (c == '"') {
                    closed = true;
                    break;
                }
                buf.push_back(c);
                ++i;
            }
            if (!closed) {
                return util::unexpected(parse_error{
                    full, "unterminated quoted parameter value", L.peek()});
            }
            L.seek(static_cast<unsigned>(i + 1)); // skip past the closing '"'
            value = std::move(buf);
        } else {
            auto raw = util::parse_string(L, "value", is_unquoted_value_tok);
            if (!raw) {
                return util::unexpected(raw.error());
            }
            value = std::string{util::trim(*raw)};
        }

        if (key == "realm") {
            realm_text = std::move(value);
        } else if (key == "service") {
            service = std::move(value);
        } else if (key == "scope") {
            auto parsed = parse_scopes(value);
            scopes.insert(scopes.end(), parsed.begin(), parsed.end());
        }
        // unknown parameters are ignored.

        // separator: a comma between parameters, or end.
        if (L == lex::tok::whitespace) {
            L.next();
        }
        if (L == lex::tok::comma) {
            L.next();
            if (L == lex::tok::whitespace) {
                L.next();
            }
        } else if (L != lex::tok::end) {
            const auto t = L.peek();
            return util::unexpected(
                parse_error{full, "expected ',' between parameters", t});
        }
    }

    if (!realm_text) {
        return util::unexpected(parse_error{
            full, "the Bearer challenge is missing the required 'realm'",
            scheme_tok});
    }
    // the realm is a url supplied by the registry: parse it here, at the
    // boundary, rather than letting a malformed one travel as a string.
    auto realm = util::parse_url(*realm_text);
    if (!realm) {
        return util::unexpected(parse_error{
            full,
            fmt::format("the Bearer challenge realm '{}' is not a valid url",
                        *realm_text),
            scheme_tok});
    }
    return bearer_challenge{.realm = std::move(*realm),
                            .service = std::move(service),
                            .scopes = std::move(scopes)};
}

std::vector<std::string> parse_scopes(std::string_view value) {
    std::vector<std::string> out;
    lex::lexer L(value);
    std::string current;
    auto flush = [&] {
        if (!current.empty()) {
            out.push_back(std::move(current));
            current.clear();
        }
    };
    while (L != lex::tok::end) {
        if (L == lex::tok::whitespace) {
            L.next();
            flush();
        } else {
            current += L.next().spelling;
        }
    }
    flush();
    return out;
}

} // namespace oci
