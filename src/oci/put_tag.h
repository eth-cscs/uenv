// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// The one function that creates a tag. Each tag that uenv writes, of an image,
// of a layer on its own, or of an object of a listing, is written by put_tag.

#include <algorithm>
#include <chrono>
#include <concepts>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include <oci/client.h>
#include <oci/digest.h>
#include <oci/reference.h>
#include <oci/tag.h>
#include <oci/types.h>
#include <util/expected.h>

namespace oci {

// How put_tag waits for the list of tags to show a tag: it reads the list at
// most tries times, and waits before each read after the first. The wait k
// (from 1) is first_wait * factor^(k-1), times a random number from
// 1 - jitter to 1 + jitter. When no list shows the tag, the defaults wait 8 to
// 23 seconds in total.
struct tag_policy {
    int tries = 6;
    std::chrono::milliseconds first_wait{500};
    double factor = 2;
    double jitter = 0.5;
};

// What put_tag found:
//  listed:   a list of the tags shows the tag
//  unlisted: the registry has the tag, but no list showed it
//  gone:     the registry does not have the tag: a different client deleted it
//            after the first put
enum class tag_state { listed, unlisted, gone };

// The operations of a repository that put_tag uses. oci::client has them: the
// tests use a repository in memory.
template <typename C>
concept tag_repository = requires(C& c, const reference& r,
                                  const std::string& body,
                                  std::string_view media_type) {
    {
        c.put_manifest(r, body, media_type)
    } -> std::same_as<util::expected<void, client_error>>;
    {
        c.get_manifest(r)
    } -> std::same_as<util::expected<manifest_response, client_error>>;
    {
        c.list_tags()
    } -> std::same_as<util::expected<std::vector<std::string>, client_error>>;
};

namespace detail {
// the wait k (from 1), with the random number r, which is in [0, 1)
std::chrono::milliseconds tag_wait(const tag_policy& p, int k, double r);
// a random number in [0, 1)
double tag_random();
} // namespace detail

// Put the manifest body, with its media type, under the tag t, and check that
// the list of tags shows it. If the list does not show it, wait, and put the
// same bytes again. Before each new put, get the tag: if it is gone, a
// different client deleted it, and put_tag does not put it again, so that it
// does not bring back an image that was deleted.
//
// An error is a request that failed, or a tag that points at a different
// manifest before a new put. The caller decides what each tag_state means:
// put_tag does not print a message.
//
// sleep is the wait: the tests give a function that does not wait.
template <tag_repository C>
util::expected<tag_state, client_error>
put_tag(C& c, const tag& t, const std::string& body,
        std::string_view media_type, const tag_policy& policy = {},
        const std::function<void(std::chrono::milliseconds)>& sleep = {}) {
    const auto ref = reference::tag(t);
    const auto d = blob::make(body).digest();
    auto listed = [&]() -> util::expected<bool, client_error> {
        auto tags = c.list_tags();
        if (!tags) {
            return util::unexpected{std::move(tags.error())};
        }
        return std::ranges::find(*tags, t.string()) != tags->end();
    };
    if (auto r = c.put_manifest(ref, body, media_type); !r) {
        return util::unexpected{std::move(r.error())};
    }
    for (int read = 1; read <= policy.tries; ++read) {
        if (read > 1) {
            const auto wait =
                detail::tag_wait(policy, read - 1, detail::tag_random());
            if (sleep) {
                sleep(wait);
            } else {
                std::this_thread::sleep_for(wait);
            }
            auto current = c.get_manifest(ref);
            if (!current) {
                if (current.error().http_status == 404) {
                    return tag_state::gone;
                }
                return util::unexpected{std::move(current.error())};
            }
            if (current->digest != d) {
                return util::unexpected{client_error{fmt::format(
                    "the tag {} points at {}, not at {}: a different client "
                    "changed it",
                    t, current->digest, d)}};
            }
            if (auto r = c.put_manifest(ref, body, media_type); !r) {
                return util::unexpected{std::move(r.error())};
            }
        }
        auto shown = listed();
        if (!shown) {
            return util::unexpected{std::move(shown.error())};
        }
        if (*shown) {
            return tag_state::listed;
        }
    }
    return tag_state::unlisted;
}

} // namespace oci
