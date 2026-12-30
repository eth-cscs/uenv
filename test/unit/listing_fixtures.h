// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// A listing in memory, for the tests of the code that uses a listing. The test
// keeps a pointer to its state, which the listing shares, to give the records
// and to see the calls.

#include <memory>
#include <set>
#include <string>
#include <vector>

#include <fmt/core.h>

#include <oci/digest.h>
#include <uenv/listing.h>
#include <uenv/lookup.h>
#include <uenv/name.h>
#include <uenv/record_db.h>
#include <uenv/record_print.h>
#include <util/expected.h>

namespace fixtures {

struct mock_listing_state {
    // the images of the registry
    std::vector<uenv::object_record> records;
    // each call, in order: "find", "refresh", "prepare:<name>",
    // "added:<digest>", "deleted:<digest>"
    std::vector<std::string> calls;
    // the names for which prepare gives an error
    std::set<std::string> refused;
    // refresh gives an error
    bool refresh_fails = false;
};

struct mock_listing {
    std::shared_ptr<mock_listing_state> state =
        std::make_shared<mock_listing_state>();

    uenv::listing_result<std::vector<uenv::object_record>>
    find(const uenv::record_query& q) {
        state->calls.push_back("find");
        std::vector<uenv::object_record> result;
        for (const auto& r : state->records) {
            if (uenv::matches(q, r.label, r.digest)) {
                result.push_back(r);
            }
        }
        return result;
    }
    uenv::listing_result<void> refresh() {
        state->calls.push_back("refresh");
        if (state->refresh_fails) {
            return util::unexpected{std::string("the registry is down")};
        }
        return {};
    }
    uenv::listing_result<void> prepare(const uenv::name& n) {
        state->calls.push_back(fmt::format("prepare:{}", n));
        if (state->refused.contains(n.string())) {
            return util::unexpected{
                fmt::format("no right to write the name {}", n)};
        }
        return {};
    }
    uenv::listing_result<void> added(const uenv::object_record& r) {
        state->calls.push_back(fmt::format("added:{}", r.digest));
        state->records.push_back(r);
        return {};
    }
    uenv::listing_result<void> deleted(const uenv::object_record& r) {
        state->calls.push_back(fmt::format("deleted:{}", r.digest));
        std::erase_if(state->records, [&r](const uenv::object_record& x) {
            return x.digest == r.digest;
        });
        return {};
    }
};

} // namespace fixtures
