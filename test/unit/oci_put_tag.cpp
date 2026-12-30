// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_all.hpp>

#include <oci/client.h>
#include <oci/put_tag.h>
#include <oci/reference.h>
#include <oci/tag.h>
#include <oci/types.h>
#include <util/expected.h>

namespace {

using namespace std::chrono_literals;

// A repository in memory that can hide a tag from the list, as JFrog does,
// and lose a tag, as when a different client deletes it.
struct fake_repository {
    std::map<std::string, std::string> tags;
    // the number of lists that do not show a new tag
    int hidden_lists = 0;
    // the get of the tag with this number (from 1) finds no tag
    std::optional<int> gone_at_get;
    // the body that a get of a tag gives, in place of the stored body
    std::optional<std::string> changed_body;
    // a list fails
    bool list_fails = false;

    int puts = 0;
    int gets = 0;
    int lists = 0;

    static oci::client_error not_found() {
        return {.message = "not found", .http_status = 404};
    }

    util::expected<void, oci::client_error>
    put_manifest(const oci::reference& r, const std::string& body,
                 std::string_view) {
        ++puts;
        tags[r.string()] = body;
        return {};
    }
    util::expected<oci::manifest_response, oci::client_error>
    get_manifest(const oci::reference& r) {
        ++gets;
        if (gone_at_get && *gone_at_get == gets) {
            tags.erase(r.string());
        }
        auto it = tags.find(r.string());
        if (it == tags.end()) {
            return util::unexpected{not_found()};
        }
        const auto body = changed_body.value_or(it->second);
        return oci::manifest_response{.body = body,
                                      .digest = oci::blob::make(body).digest()};
    }
    util::expected<std::vector<std::string>, oci::client_error> list_tags() {
        ++lists;
        if (list_fails) {
            return util::unexpected{
                oci::client_error{.message = "the registry is down"}};
        }
        std::vector<std::string> out;
        if (lists > hidden_lists) {
            for (const auto& [t, _] : tags) {
                out.push_back(t);
            }
        }
        return out;
    }
};

static_assert(oci::tag_repository<fake_repository>);
static_assert(oci::tag_repository<oci::client>);

oci::tag tag_of(std::string_view text) {
    auto t = oci::tag::parse(text);
    REQUIRE(t);
    return *t;
}

const std::string body = R"({"schemaVersion":2})";

} // namespace

TEST_CASE("put_tag: a list that shows the tag", "[oci][put_tag]") {
    fake_repository repo;
    std::vector<std::chrono::milliseconds> waits;
    auto r = oci::put_tag(repo, tag_of("v1"), body, oci::media_type_manifest,
                          {}, [&](auto w) { waits.push_back(w); });
    REQUIRE(r);
    REQUIRE(*r == oci::tag_state::listed);
    // one put and one list, and no wait
    REQUIRE(repo.puts == 1);
    REQUIRE(repo.lists == 1);
    REQUIRE(repo.gets == 0);
    REQUIRE(waits.empty());
    REQUIRE(repo.tags.at("v1") == body);
}

TEST_CASE("put_tag: the tag is put again until a list shows it",
          "[oci][put_tag]") {
    fake_repository repo{.hidden_lists = 2};
    std::vector<std::chrono::milliseconds> waits;
    auto r = oci::put_tag(repo, tag_of("v1"), body, oci::media_type_manifest,
                          {}, [&](auto w) { waits.push_back(w); });
    REQUIRE(r);
    REQUIRE(*r == oci::tag_state::listed);
    REQUIRE(repo.lists == 3);
    // a get and a put before each new list
    REQUIRE(repo.gets == 2);
    REQUIRE(repo.puts == 3);
    REQUIRE(waits.size() == 2u);
}

TEST_CASE("put_tag: no list shows the tag", "[oci][put_tag]") {
    fake_repository repo{.hidden_lists = 100};
    std::vector<std::chrono::milliseconds> waits;
    const oci::tag_policy policy{.tries = 4};
    auto r = oci::put_tag(repo, tag_of("v1"), body, oci::media_type_manifest,
                          policy, [&](auto w) { waits.push_back(w); });
    REQUIRE(r);
    REQUIRE(*r == oci::tag_state::unlisted);
    REQUIRE(repo.lists == 4);
    REQUIRE(repo.puts == 4);
    REQUIRE(waits.size() == 3u);
    // the registry still has the tag
    REQUIRE(repo.tags.contains("v1"));
}

TEST_CASE("put_tag: a tag that is gone is not put again", "[oci][put_tag]") {
    // the second get finds no tag
    fake_repository repo{.hidden_lists = 100, .gone_at_get = 2};
    auto r = oci::put_tag(repo, tag_of("v1"), body, oci::media_type_manifest,
                          {}, [](auto) {});
    REQUIRE(r);
    REQUIRE(*r == oci::tag_state::gone);
    REQUIRE(repo.gets == 2);
    // the first put, and the put after the first get
    REQUIRE(repo.puts == 2);
    REQUIRE_FALSE(repo.tags.contains("v1"));
}

TEST_CASE("put_tag: a tag that a different client changed is an error",
          "[oci][put_tag]") {
    fake_repository repo{.hidden_lists = 100,
                         .changed_body = R"({"schemaVersion":3})"};
    auto r = oci::put_tag(repo, tag_of("v1"), body, oci::media_type_manifest,
                          {}, [](auto) {});
    REQUIRE_FALSE(r);
    REQUIRE_THAT(r.error().message,
                 Catch::Matchers::ContainsSubstring("a different client"));
    // no put after the get
    REQUIRE(repo.puts == 1);
}

TEST_CASE("put_tag: a list that fails is an error", "[oci][put_tag]") {
    fake_repository repo{.list_fails = true};
    auto r = oci::put_tag(repo, tag_of("v1"), body, oci::media_type_manifest,
                          {}, [](auto) {});
    REQUIRE_FALSE(r);
    REQUIRE(r.error().message == "the registry is down");
}

TEST_CASE("put_tag: the waits", "[oci][put_tag]") {
    using oci::detail::tag_wait;
    const oci::tag_policy p{};
    // with no random part (r = 0.5 gives a factor of 1)
    REQUIRE(tag_wait(p, 1, 0.5) == 500ms);
    REQUIRE(tag_wait(p, 2, 0.5) == 1000ms);
    REQUIRE(tag_wait(p, 5, 0.5) == 8000ms);
    // the limits of the random part: 50% and 150%
    REQUIRE(tag_wait(p, 1, 0) == 250ms);
    REQUIRE(tag_wait(p, 2, 0.999999) == 1500ms);
    // the five waits of the defaults: 7.75 to 23.25 seconds
    std::chrono::milliseconds low{0};
    std::chrono::milliseconds high{0};
    for (int k = 1; k < p.tries; ++k) {
        low += tag_wait(p, k, 0);
        high += tag_wait(p, k, 1);
    }
    REQUIRE(low == 7750ms);
    REQUIRE(high == 23250ms);
    for (int i = 0; i < 100; ++i) {
        const auto r = oci::detail::tag_random();
        REQUIRE(r >= 0);
        REQUIRE(r < 1);
    }
}
