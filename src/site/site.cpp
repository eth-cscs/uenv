// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <filesystem>
#include <string>
#include <system_error>

#include <fmt/format.h>
#include <fmt/std.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <uenv/parse.h>
#include <uenv/repository.h>
#include <util/curl.h>
#include <util/envvars.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/sha.h>
#include <util/url.h>

#include "site.h"

namespace site {

namespace {

// a namespace name is used as a file name in the cache: accept only what the
// uenv parser accepts as a namespace, which excludes '/' and a leading '.'
bool is_namespace(const std::string& nspace) {
    auto parse = uenv::parse_uenv_nslabel(nspace + "::");
    return parse && parse->nspace == nspace;
}

} // namespace

util::expected<std::vector<uenv::uenv_record>, std::string>
parse_registry_listing(std::string_view body, const std::string& nspace) {
    using json = nlohmann::json;

    std::vector<uenv::uenv_record> records;
    try {
        auto raw = json::parse(body);

        for (auto& j : raw["results"]) {
            const std::string sha = j["sha256"];
            const auto date =
                uenv::parse_uenv_date(j["created"].get<std::string>());
            auto rg = uenv::parse_registry_entry(j["path"].get<std::string>());
            if (!rg) {
                spdlog::warn("drop due to error: {}", rg.error().message());
            } else if (!date) {
                spdlog::warn("drop {} due to invalid date: {}", rg.value(),
                             date.error().message());
            } else if (rg->nspace == nspace) {
                auto sha_value = util::sha256::parse(sha);
                auto id_value = util::uenv_id::parse(sha.substr(0, 16));
                if (!sha_value || !id_value) {
                    spdlog::warn("drop due to invalid sha256 '{}'", sha);
                    continue;
                }
                spdlog::trace("keep {} {}", sha.substr(0, 16), *rg);
                records.push_back({
                    .system = rg->system,
                    .uarch = rg->uarch,
                    .name = rg->name,
                    .version = rg->version,
                    .tag = rg->tag,
                    .date = *date,
                    .size_byte = j["size"],
                    .sha = *sha_value,
                    .id = *id_value,
                });
            } else {
                spdlog::trace("drop {} {}", sha.substr(0, 16), *rg);
            }
        }
    } catch (std::exception& e) {
        return util::unexpected(fmt::format("{}", e.what()));
    }

    return records;
}

util::expected<uenv::v1::repository, std::string>
registry_listing(const std::optional<util::url>& listing_url,
                 const std::string& nspace,
                 const std::optional<std::filesystem::path>& cache_root) {
    // perform curl call against middleware end point
    // example of full url end point call:
    //   https://uenv-list.svc.cscs.ch/list?namespace=deploy&cluster=todi&arch=gh200&app=prgenv-gnu&version=24.7
    // we only filter on namespace, and use the database to do more querying
    // later. the base URL can be overridden via registry.listing_url (e.g. to a
    // local mock endpoint for testing).
    const auto base =
        listing_url.value_or(*util::parse_url(default_listing_url));
    // query_param picks the separator and encodes, so a listing_url that
    // already carries a query no longer grows a second '?'.
    const auto url = base.query_param("namespace", nspace).string();
    spdlog::debug("registry_listing: {}", url);
    auto raw_records = util::curl::get(url);

    if (!raw_records) {
        int ec = raw_records.error().code;
        spdlog::error("curl error {}: {}", ec, raw_records.error().message);
        return util::unexpected{fmt::format(
            "unable to reach {} to get list of available uenv", base.string())};
    }

    auto records = parse_registry_listing(*raw_records, nspace);
    if (!records) {
        spdlog::error("error results returned from uenv listing: {}",
                      records.error());
        return util::unexpected(records.error());
    }

    if (cache_root) {
        save_registry_listing(listing_cache_dir(*cache_root, listing_url),
                              nspace, *raw_records);
    }

    //   generate list of records from json
    auto store = uenv::v1::create_repository();
    for (auto r : records.value()) {
        store->add(r);
    }

    spdlog::debug("registry_listing: {} records found in namespace {}",
                  records->size(), nspace);

    return store;
}

std::filesystem::path
listing_cache_dir(const std::filesystem::path& cache_root,
                  const std::optional<util::url>& listing_url) {
    const auto url =
        listing_url ? listing_url->string() : std::string(default_listing_url);
    return cache_root / "listing" /
           util::sha256_string(url).string().substr(0, 16);
}

void save_registry_listing(const std::filesystem::path& dir,
                           const std::string& nspace, std::string_view body) {
    namespace fs = std::filesystem;

    if (!is_namespace(nspace)) {
        return;
    }
    if (auto r = util::ensure_directory(dir); !r) {
        spdlog::debug("unable to cache the listing: {}", r.error());
        return;
    }
    const auto file = dir / fmt::format("{}.json", nspace);
    auto written = util::write_file_atomic(file, body);
    // only a directory in the way stops the rename: replace it, so that no
    // state of the cache needs to be repaired by hand
    std::error_code ec;
    if (!written && fs::is_directory(fs::symlink_status(file, ec))) {
        fs::remove_all(file, ec);
        written = util::write_file_atomic(file, body);
    }
    if (!written) {
        spdlog::debug("unable to cache the listing: {}", written.error());
        return;
    }
    spdlog::debug("cached the listing of {} in {}", nspace, file);
}

std::optional<std::vector<uenv::uenv_record>>
cached_registry_listing(const std::filesystem::path& dir,
                        const std::string& nspace) {
    if (!is_namespace(nspace)) {
        return std::nullopt;
    }
    const auto file = dir / fmt::format("{}.json", nspace);
    if (!util::modified_within(file, listing_cache_max_age)) {
        return std::nullopt;
    }
    auto body = util::read_regular_file(file, listing_cache_max_size);
    if (!body) {
        return std::nullopt;
    }
    auto records = parse_registry_listing(*body, nspace);
    if (!records) {
        return std::nullopt;
    }
    return std::move(*records);
}

std::vector<std::string> cached_namespaces(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;

    std::vector<std::string> result;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        const auto& path = it->path();
        if (path.extension() != ".json") {
            continue;
        }
        auto nspace = path.stem().string();
        if (is_namespace(nspace)) {
            result.push_back(std::move(nspace));
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

bool claim_listing_refresh(const std::filesystem::path& dir,
                           const std::string& nspace, bool usable) {
    namespace fs = std::filesystem;

    if (!is_namespace(nspace)) {
        return false;
    }
    if (usable && util::modified_within(dir / fmt::format("{}.json", nspace),
                                        listing_refresh_interval)) {
        return false;
    }
    const auto stamp = dir / fmt::format(".{}.refresh", nspace);
    if (util::modified_within(stamp, listing_refresh_interval)) {
        return false;
    }
    if (!util::ensure_directory(dir)) {
        return false;
    }
    if (util::touch(stamp)) {
        return true;
    }
    // something other than a file is in the way (a directory, a FIFO or a
    // symbolic link): replace it, so that no state of the cache needs to be
    // repaired by hand
    std::error_code ec;
    if (fs::exists(fs::symlink_status(stamp, ec)) &&
        !fs::is_regular_file(fs::symlink_status(stamp, ec))) {
        fs::remove_all(stamp, ec);
        return util::touch(stamp);
    }
    return false;
}

void refresh_registry_listing(const std::optional<util::url>& listing_url,
                              const std::string& nspace,
                              const std::filesystem::path& cache_root) {
    namespace fs = std::filesystem;

    // the temporary files of util::write_file_atomic, .<nspace>.json.<pid>
    const auto dir = listing_cache_dir(cache_root, listing_url);
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (name.starts_with('.') && name.find(".json.") != std::string::npos &&
            !util::modified_within(it->path(), std::chrono::hours(1))) {
            std::error_code remove_ec;
            fs::remove(it->path(), remove_ec);
        }
    }
    (void)registry_listing(listing_url, nspace, cache_root);
}

std::optional<std::string> get_system_name(const envvars::state& calling_env) {
    if (auto name = calling_env.get("CLUSTER_NAME")) {
        spdlog::debug("cluster name is '{}'", name.value());
        return name.value();
    }

    spdlog::debug("cluster name is undefined");

    return std::nullopt;
}

} // namespace site
