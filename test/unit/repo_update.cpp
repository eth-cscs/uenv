// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>
#include <nlohmann/json.hpp>

#include <uenv/name.h>
#include <uenv/record_db.h>
#include <uenv/repo_update.h>
#include <uenv/store.h>
#include <util/fs.h>
#include <util/sha.h>
#include <util/sqlite.h>

// The v1 repositories in test/data/v1-repos were made by uenv 10.2.1:
//
//  - empty: made by `uenv repo create`;
//  - images: four images added with `uenv image add`, and three pulled from
//    a registry with `uenv image pull`. Two pulled tags share one v1 image,
//    and two pairs of v1 images have squashfs files with the same bytes.
//    Three of the five image directories have no manifest.json, as in
//    repositories that older versions of uenv made.

namespace fs = std::filesystem;
using uenv::store;
using mode = util::sqlite::open_mode;

namespace {

// a copy of a v1 repository of the test data, which a test can change
fs::path v1_repo(const char* name) {
    const auto exe = util::exe_path();
    REQUIRE(exe);
    const auto src = exe->parent_path() / "data" / "v1-repos" / name;
    REQUIRE(fs::is_directory(src));
    const auto dst = util::make_temp_dir().value() / name;
    fs::copy(src, dst, fs::copy_options::recursive);
    return dst;
}

// each file of the v1 part, with the sha256 of its bytes: the files that
// uenv 10 uses, not the filestats.json that the update adds
std::map<fs::path, std::string> contents(const fs::path& root) {
    std::map<fs::path, std::string> files;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (e.is_regular_file() &&
            !e.path().string().starts_with((root / "v2").string()) &&
            e.path().filename() != "filestats.json") {
            files[fs::relative(e.path(), root)] =
                util::sha256_file(e.path()).value().string();
        }
    }
    return files;
}

std::string label_of(const uenv::image_record& r) {
    return fmt::format("{}/{}:{}@{}%{}", r.label.name, *r.label.version,
                       *r.label.release, r.label.meta.at(uenv::names::system()),
                       r.label.meta.at(uenv::names::uarch()));
}

std::set<std::string> labels(store& s) {
    std::set<std::string> result;
    const auto records = s.images({}).value();
    for (const auto& r : records) {
        result.insert(label_of(r));
    }
    return result;
}

const std::set<std::string> all_labels{
    "app/42.0:v1@arapiles%zen3", "app/42.0:v2@arapiles%zen3",
    "app/42.0:v3@arapiles%zen3", "app/43.0:v1@arapiles%zen3",
    "app/43.0:v1@eiger%gh200",   "tool/17.3.2:v1@arapiles%zen3"};

// the squashfs file of each v1 image directory
std::vector<fs::path> v1_squashfs(const fs::path& root) {
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(root / "images")) {
        if (e.is_directory()) {
            files.push_back(e.path() / "store.squashfs");
        }
    }
    return files;
}

void exec(const fs::path& db, const std::string& sql) {
    auto d = util::sqlite::database::open(db, mode::readwrite).value();
    REQUIRE(d.exec(sql));
}

} // namespace

TEST_CASE("repo_update_v2: an empty v1 repository", "[repo_update]") {
    const auto root = v1_repo("empty");
    const auto v1 = contents(root);
    REQUIRE(uenv::has_v1_part(root));
    REQUIRE(uenv::inspect_repo(root) == uenv::repo_layout::v1_only);

    // a dry run writes nothing
    auto dry = uenv::repo_update_v2(root, {.dry_run = true});
    REQUIRE(dry);
    REQUIRE(dry->pending == 0);
    REQUIRE_FALSE(fs::exists(root / "v2"));

    auto r = uenv::repo_update_v2(root);
    REQUIRE(r);
    REQUIRE(r->added == 0);
    REQUIRE(r->errors.empty());
    // the repository has a v2 part, with no images
    REQUIRE(uenv::inspect_repo(root) == uenv::repo_layout::v2);
    auto s = store::open(root, mode::readonly).value();
    REQUIRE(s.images({}).value().empty());
    REQUIRE(contents(root) == v1);
}

TEST_CASE("repo_update_v2: a repository with no v1 part", "[repo_update]") {
    const auto dir = util::make_temp_dir().value();
    REQUIRE_FALSE(uenv::has_v1_part(dir));
    REQUIRE_FALSE(uenv::repo_update_v2(dir));
    REQUIRE_FALSE(uenv::repo_update_v2(dir / "none"));
    REQUIRE(store::create(dir / "v2-only"));
    REQUIRE_FALSE(uenv::repo_update_v2(dir / "v2-only"));
}

TEST_CASE("repo_update_v2: the images of uenv 10.2", "[repo_update]") {
    const auto root = v1_repo("images");
    const auto v1 = contents(root);

    // before an update: each v1 image is pending, and nothing is hashed
    auto dry = uenv::repo_update_v2(root, {.dry_run = true});
    REQUIRE(dry);
    REQUIRE(dry->pending == 6);
    REQUIRE(dry->hashed == 0);
    REQUIRE_FALSE(fs::exists(root / "v2"));

    std::vector<std::string> log;
    auto r = uenv::repo_update_v2(
        root, {}, [&log](const std::string& line) { log.push_back(line); });
    REQUIRE(r);
    REQUIRE(r->errors.empty());
    REQUIRE(r->added == 6);
    REQUIRE(r->skipped == 0);
    // the two pulled tags of one v1 image share its squashfs file: it is
    // hashed once
    REQUIRE(r->hashed == 5);
    REQUIRE(log.size() == 6);

    auto s = store::open(root, mode::readonly).value();
    REQUIRE(labels(s) == all_labels);
    // the v1 part is not changed
    REQUIRE(contents(root) == v1);

    // each image has one layer, with the config of meta/env.json in its
    // squashfs file, and the label of the v1 database
    std::set<std::string> squashfs;
    const auto records = s.images({}).value();
    for (const auto& rec : records) {
        INFO(label_of(rec));
        REQUIRE(rec.layers.size() == 1);
        const auto& l = rec.layers[0].layer;
        REQUIRE(l.label.name == rec.label.name);
        REQUIRE(l.label.version == rec.label.version);
        REQUIRE(l.label.release == rec.label.release);
        REQUIRE_FALSE(l.relocatable);
        REQUIRE(l.squashfs_size == 4096);
        squashfs.insert(l.squashfs.string());
        // the blob of the squashfs file is a link to a file of the v1 part
        const auto blob = s.blob_file(l.squashfs);
        REQUIRE(blob);
        REQUIRE(fs::hard_link_count(*blob) == 2);

        auto loaded = s.load(rec.digest);
        REQUIRE(loaded);
        const auto& img = loaded->object.as_image();
        std::set<std::string> views;
        for (const auto& [v, _] : img.views()) {
            views.insert(fmt::format("{}", v));
        }
        if (rec.label.name.string() == "tool") {
            REQUIRE(fmt::format("{}", l.mount) == "/user-tools");
            REQUIRE(views == std::set<std::string>{"defaultwombat", "modules",
                                                   "spack", "tool", "wombat"});
        } else {
            REQUIRE(fmt::format("{}", l.mount) == "/user-environment");
            REQUIRE(views == std::set<std::string>{"app", "modules", "spack"});
        }
    }
    // three different file system images
    REQUIRE(squashfs.size() == 3);

    // the digest of each squashfs file is saved next to it
    for (const auto& f : v1_squashfs(root)) {
        INFO(f);
        const auto j = nlohmann::json::parse(
            util::read_file(f.parent_path() / "filestats.json").value());
        REQUIRE(j.at("sha256") == util::sha256_file(f).value().string());
        REQUIRE(j.at("size") == fs::file_size(f));
    }

    // An update that runs again adds nothing, and hashes nothing. It finds
    // each squashfs file that it linked by its inode. Two v1 files with the
    // same bytes have one blob, which is only one of them: the digest of the
    // other is in its filestats.json.
    auto again = uenv::repo_update_v2(root);
    REQUIRE(again);
    REQUIRE(again->errors.empty());
    REQUIRE(again->added == 0);
    REQUIRE(again->skipped == 6);
    REQUIRE(again->hashed == 0);
    REQUIRE(contents(root) == v1);
    REQUIRE(labels(s) == all_labels);
}

TEST_CASE("repo_update_v2: filestats.json", "[repo_update]") {
    const auto root = v1_repo("images");
    REQUIRE(uenv::repo_update_v2(root).value().hashed == 5);

    // the files of app/42.0:v1 (one tag) and app/42.0:v2 (two tags) have the
    // same bytes. The second is the blob.
    const auto v1_tag =
        root / "images" /
        "560cab73b45d9ed014ed55d0d7f5a27d3834fde1f83d5f8ec487e0d760d157fe" /
        "store.squashfs";
    const auto v2_tag =
        root / "images" /
        "93c6109242d7056287d85782deff7c0703923644588a319655efe51d5526d180" /
        "store.squashfs";
    REQUIRE(fs::hard_link_count(v1_tag) == 1);
    REQUIRE(fs::hard_link_count(v2_tag) == 2);
    const auto stats = v1_tag.parent_path() / "filestats.json";

    auto rerun = [&root]() {
        auto r = uenv::repo_update_v2(root);
        REQUIRE(r);
        REQUIRE(r->errors.empty());
        REQUIRE(r->skipped == 6);
        return r->hashed;
    };
    auto age = [](const fs::path& f, int hours) {
        fs::last_write_time(f, fs::file_time_type::clock::now() -
                                   std::chrono::hours(hours));
    };

    // a file that changed is hashed again, and its stats are saved again
    const auto saved = util::read_file(stats).value();
    age(v1_tag, 1);
    REQUIRE(rerun() == 1);
    REQUIRE(util::read_file(stats).value() != saved);
    // the file that was hashed is now the blob, and the other one is found
    // by its stats
    REQUIRE(fs::hard_link_count(v1_tag) == 2);
    REQUIRE(fs::hard_link_count(v2_tag) == 1);
    REQUIRE(rerun() == 0);

    // stats that can not be used: the file is hashed, and becomes the blob.
    // Each case breaks the stats of the file that is not the blob.
    auto not_blob = [&]() {
        return fs::hard_link_count(v1_tag) == 1 ? v1_tag : v2_tag;
    };
    for (const auto* text :
         {"not json", "[]", "{}",
          R"({"size": "4096", "mtime_ns": 0, "inode": 0, "sha256": "ab"})"}) {
        INFO(text);
        const auto f = not_blob();
        std::ofstream{f.parent_path() / "filestats.json"} << text;
        REQUIRE(rerun() == 1);
        REQUIRE(fs::hard_link_count(f) == 2);
    }
    // the stats were written again: a run hashes nothing
    REQUIRE(rerun() == 0);

    // a dry run finds the image of the file that is not the blob
    auto dry = uenv::repo_update_v2(root, {.dry_run = true});
    REQUIRE(dry);
    REQUIRE(dry->pending == 0);
    REQUIRE(dry->skipped == 6);
    REQUIRE(dry->hashed == 0);

    // stats that are not valid in a dry run: the image is pending, and
    // nothing is written
    const auto bad = not_blob().parent_path() / "filestats.json";
    std::ofstream{bad} << "not json";
    dry = uenv::repo_update_v2(root, {.dry_run = true});
    REQUIRE(dry);
    // one image for v1_tag, two for v2_tag
    REQUIRE(dry->pending == (not_blob() == v1_tag ? 1u : 2u));
    REQUIRE(util::read_file(bad).value() == "not json");
}

TEST_CASE("repo_update_v2: an image that fails", "[repo_update]") {
    const auto root = v1_repo("images");
    const auto images = root / "images";
    // the squashfs file of tool is missing, and that of app/43.0@eiger is
    // not a squashfs file
    const auto tool =
        images /
        "0f51b94053ccd6c95f780563936e4320ba211b7bd611cebf4cabacdeae8a852e" /
        "store.squashfs";
    const auto eiger =
        images /
        "bdbba4b9f9c5ef7940221688b0aebfcc29aa02dd53470bf261a9a9dec308893d" /
        "store.squashfs";
    fs::rename(tool, root / "tool.squashfs");
    fs::rename(eiger, root / "eiger.squashfs");
    {
        std::ofstream f{eiger};
        f << "not a squashfs file";
    }
    // the squashfs file of app/43.0@arapiles has no meta/env.json
    const auto arapiles =
        images /
        "52153b7ba0751d20aca0658923b30ca119fa5ce2f7e3ddfc5867d0a9851d678e" /
        "store.squashfs";
    fs::rename(arapiles, root / "arapiles.squashfs");
    fs::copy_file(util::exe_path()->parent_path() /
                      "data/v1-repos/no-meta.squashfs",
                  arapiles);
    // the tag of app/42.0:v1 is not a name
    exec(root / "index.db",
         "UPDATE tags SET tag = 'v 1' WHERE sha256 = "
         "'560cab73b45d9ed014ed55d0d7f5a27d3834fde1f83d5f8ec487e0d760d157fe'");

    auto r = uenv::repo_update_v2(root);
    REQUIRE(r);
    REQUIRE(r->added == 2);
    REQUIRE(r->errors.size() == 4);
    auto has_error = [&](const std::string& label) {
        return std::ranges::any_of(r->errors, [&](const std::string& e) {
            return e.starts_with(label + ": ");
        });
    };
    REQUIRE(has_error("tool/17.3.2:v1@arapiles%zen3"));
    REQUIRE(has_error("app/43.0:v1@eiger%gh200"));
    REQUIRE(has_error("app/42.0:v 1@arapiles%zen3"));
    REQUIRE(std::ranges::any_of(r->errors, [](const std::string& e) {
        return e.starts_with("app/43.0:v1@arapiles%zen3: ") &&
               e.ends_with("has no meta/env.json");
    }));
    {
        auto s = store::open(root, mode::readonly).value();
        REQUIRE(labels(s) ==
                std::set<std::string>{"app/42.0:v2@arapiles%zen3",
                                      "app/42.0:v3@arapiles%zen3"});
    }
    // an image that fails leaves no file in the v2 part
    REQUIRE(util::sha256_file(eiger).value() ==
            util::sha256_string("not a squashfs file"));
    REQUIRE(fs::hard_link_count(eiger) == 1);
    REQUIRE(fs::hard_link_count(arapiles) == 1);

    // the update adds the images after the problems are solved
    fs::rename(root / "tool.squashfs", tool);
    fs::remove(eiger);
    fs::rename(root / "eiger.squashfs", eiger);
    fs::remove(arapiles);
    fs::rename(root / "arapiles.squashfs", arapiles);
    exec(root / "index.db", "UPDATE tags SET tag = 'v1' WHERE tag = 'v 1'");
    auto fixed = uenv::repo_update_v2(root);
    REQUIRE(fixed);
    REQUIRE(fixed->errors.empty());
    REQUIRE(fixed->added == 4);
    REQUIRE(fixed->skipped == 2);
    auto s = store::open(root, mode::readonly).value();
    REQUIRE(labels(s) == all_labels);
}

TEST_CASE("repo_update_v2: a dry run after an update", "[repo_update]") {
    const auto root = v1_repo("images");
    REQUIRE(uenv::repo_update_v2(root).value().added == 6);
    const auto before = contents(root);

    auto dry = uenv::repo_update_v2(root, {.dry_run = true});
    REQUIRE(dry);
    REQUIRE(dry->errors.empty());
    REQUIRE(dry->hashed == 0);
    REQUIRE(dry->pending == 0);
    REQUIRE(dry->skipped == 6);
    REQUIRE(contents(root) == before);

    // an image that is deleted from the v2 part is pending
    auto s = store::open(root, mode::readwrite).value();
    const auto tool = s.images({.name = uenv::name::parse("tool").value()})
                          .value()
                          .at(0)
                          .digest;
    REQUIRE(s.remove(tool));
    auto after = uenv::repo_update_v2(root, {.dry_run = true});
    REQUIRE(after);
    REQUIRE(after->pending == 1);
}
