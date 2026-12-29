// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <catch2/catch_all.hpp>
#include <fmt/format.h>

#include <uenv/telemetry.h>

TEST_CASE("tostring", "[telemetry]") {
    std::vector<uenv::telemetry_data> in{
        {
            .mount = "/uenv",
            .sqfs = "/images/store.squashfs",
            .digest = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                      "aaaaaaaa",
            .views = {"a", "b"},
            .label = "tools/25.6:v2@eiger%gh200",
            .name = "tools",
        },
        {
            .mount = "/user-environment",
            .sqfs = "/uenv/team/images/store.squashfs",
            .digest = std::nullopt,
            .views = {},
            .label = std::nullopt,
            .name = "tools",
        },
    };

    // do a round trip to string and back again
    auto out = uenv::parse_telemetry(to_string(in));

    REQUIRE(out);

    for (unsigned i = 0u; i < in.size(); ++i) {
        const auto& lhs = out.value()[i];
        const auto& rhs = in[i];
        REQUIRE(lhs.mount == rhs.mount);
        REQUIRE(lhs.sqfs == rhs.sqfs);
        REQUIRE(lhs.digest == rhs.digest);
        REQUIRE(lhs.views == rhs.views);
        REQUIRE(lhs.label == rhs.label);
        REQUIRE(lhs.name == rhs.name);
    }
}

TEST_CASE("telemetry of the item and the request", "[telemetry]") {
    const uenv::telemetry_data v1{
        .mount = "/uenv", .sqfs = "/i.squashfs", .views = {}, .name = "a"};
    // a field that is absent is not written, so a v1 entry does not change
    REQUIRE(uenv::to_string({v1}) ==
            R"([{"digest":null,"label":null,"mount":"/uenv","name":"a",)"
            R"("sqfs":"/i.squashfs","views":[]}])");
    auto in = v1;
    in.item = "solver-viz";
    in.item_kind = "image";
    in.item_label = "solver-viz/1.0:v1";
    in.item_digest = "sha256:" + std::string(64, 'b');
    in.item_repo = "default:/repo";
    in.request_uenv = "solver-viz,+gdb";
    in.request_view = "viz";
    in.request_repo = "/repo";
    auto out = uenv::parse_telemetry(uenv::to_string({in}));
    REQUIRE(out);
    const auto& T = out->at(0);
    REQUIRE(T.item == in.item);
    REQUIRE(T.item_kind == in.item_kind);
    REQUIRE(T.item_label == in.item_label);
    REQUIRE(T.item_digest == in.item_digest);
    REQUIRE(T.item_repo == in.item_repo);
    REQUIRE(T.request_uenv == in.request_uenv);
    REQUIRE(T.request_view == in.request_view);
    REQUIRE(T.request_repo == in.request_repo);
    // a v1 entry has none of them, and null is absent
    out = uenv::parse_telemetry(
        R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, )"
        R"("name": "n", "views": [], "item": null, "request_view": null}])");
    REQUIRE(out);
    REQUIRE_FALSE(out->at(0).item);
    REQUIRE_FALSE(out->at(0).request_view);
    REQUIRE_FALSE(out->at(0).item_kind);
}

// UENV_TELEMETRY is read from the environment of a slurm job or `uenv status`,
// so it is user input: anything that is not the exact shape written by
// to_string must be an error rather than an assertion failure.
TEST_CASE("parse_telemetry malformed", "[telemetry]") {
    for (
        const auto& body : {
            "",
            "not json",
            "{}",
            "42",
            "[1]",
            "[null]",
            "[[]]",
            "[{}]",
            R"([{"sqfs": "/y", "digest": null, "label": null, "name": "n", "views": []}])",
            R"([{"mount": "/x", "digest": null, "label": null, "name": "n", "views": []}])",
            R"([{"mount": "/x", "sqfs": "/y", "label": null, "name": "n", "views": []}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "name": "n", "views": []}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, "views": []}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, "name": "n"}])",
            R"([{"mount": 1, "sqfs": "/y", "digest": null, "label": null, "name": "n", "views": []}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": 1, "label": null, "name": "n", "views": []}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": "zz", "label": null, "name": "n", "views": []}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": "not a label", "name": "n", "views": []}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, "name": "", "views": []}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, "name": "n", "views": [1]}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, "name": "n", "views": [""]}])",
            R"([{"mount": "relative", "sqfs": "/y", "digest": null, "label": null, "name": "n", "views": []}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, "name": "n", "views": [], "item": "a b"}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, "name": "n", "views": [], "item": 1}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, "name": "n", "views": [], "item_kind": "other"}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, "name": "n", "views": [], "item_digest": "sha256:zz"}])",
            R"([{"mount": "/x", "sqfs": "/y", "digest": null, "label": null, "name": "n", "views": [], "request_uenv": []}])",
        }) {
        INFO(body);
        auto out = uenv::parse_telemetry(body);
        REQUIRE(!out);
        REQUIRE(!out.error().empty());
    }

    // an empty array is a valid, empty, result
    auto out = uenv::parse_telemetry("[]");
    REQUIRE(out);
    REQUIRE(out->empty());
}
