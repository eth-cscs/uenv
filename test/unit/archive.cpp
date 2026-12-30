// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <span>
#include <string>
#include <vector>

#include <archive.h>
#include <archive_entry.h>
#include <catch2/catch_all.hpp>
#include <zlib.h>

#include <util/archive.h>
#include <util/fs.h>
#include <util/sha.h>

namespace fs = std::filesystem;

namespace {

void write_file(const fs::path& p, const std::string& contents) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(contents.data(), static_cast<std::streamsize>(contents.size()));
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

// build a small directory tree with nested subdirectories under a fresh temp
// dir, returning the path of the top directory to be packed.
fs::path make_tree() {
    auto root = *util::make_temp_dir();
    auto dir = root / "meta";
    write_file(dir / "env.json", "{\"name\":\"tool\"}");
    write_file(dir / "recipe" / "config.yaml", "store: /user-environment\n");
    write_file(dir / "recipe" / "extra" / "reframe.yaml", "systems: []\n");
    write_file(dir / "extra" / "notes.txt", "hello");
    return dir;
}

// gunzip a file entirely into memory using zlib (windowBits 15+16 = gzip).
std::vector<unsigned char> gunzip(const fs::path& gz) {
    std::string in = read_file(gz);
    std::vector<unsigned char> out;
    z_stream zs{};
    REQUIRE(inflateInit2(&zs, 15 + 16) == Z_OK);
    zs.next_in = reinterpret_cast<unsigned char*>(in.data());
    zs.avail_in = static_cast<uInt>(in.size());
    std::vector<unsigned char> buf(64 * 1024);
    int rc = Z_OK;
    do {
        zs.next_out = buf.data();
        zs.avail_out = static_cast<uInt>(buf.size());
        rc = inflate(&zs, Z_NO_FLUSH);
        REQUIRE((rc == Z_OK || rc == Z_STREAM_END));
        out.insert(out.end(), buf.data(),
                   buf.data() + (buf.size() - zs.avail_out));
    } while (rc != Z_STREAM_END);
    inflateEnd(&zs);
    return out;
}

// The entries of a gzipped tar: each regular file by its name, with its
// bytes. An entry of another type, other than a directory, fails the test.
std::map<std::string, std::string> entries_of(const fs::path& gz) {
    archive* a = archive_read_new();
    archive_read_support_filter_gzip(a);
    archive_read_support_format_tar(a);
    REQUIRE(archive_read_open_filename(a, gz.c_str(), 10240) == ARCHIVE_OK);
    std::map<std::string, std::string> out;
    archive_entry* e = nullptr;
    while (archive_read_next_header(a, &e) == ARCHIVE_OK) {
        const std::string name = archive_entry_pathname(e);
        INFO(name);
        if (archive_entry_filetype(e) == AE_IFDIR) {
            continue;
        }
        REQUIRE(archive_entry_filetype(e) == AE_IFREG);
        std::string bytes(static_cast<std::size_t>(archive_entry_size(e)),
                          '\0');
        REQUIRE(archive_read_data(a, bytes.data(), bytes.size()) ==
                static_cast<la_ssize_t>(bytes.size()));
        out.emplace(name, std::move(bytes));
    }
    archive_read_free(a);
    return out;
}

} // namespace

TEST_CASE("pack_directory_targz packs each file", "[archive]") {
    auto dir = make_tree();
    auto work = *util::make_temp_dir();

    auto packed = util::pack_directory_targz(dir, work);
    REQUIRE(packed);
    REQUIRE(fs::exists(packed->gz_path));

    // the top-level entry name is the packed directory's own name ("meta").
    REQUIRE(
        entries_of(packed->gz_path) ==
        std::map<std::string, std::string>{
            {"meta/env.json", read_file(dir / "env.json")},
            {"meta/recipe/config.yaml",
             read_file(dir / "recipe" / "config.yaml")},
            {"meta/recipe/extra/reframe.yaml",
             read_file(dir / "recipe" / "extra" / "reframe.yaml")},
            {"meta/extra/notes.txt", read_file(dir / "extra" / "notes.txt")}});
}

TEST_CASE("pack_directory_targz has no padding past the tar EOF marker",
          "[archive]") {
    auto dir = make_tree();
    auto work = *util::make_temp_dir();
    auto packed = util::pack_directory_targz(dir, work);
    REQUIRE(packed);

    auto tar = gunzip(packed->gz_path);
    const std::size_t n = tar.size();

    // a well-formed tar is a whole number of 512-byte blocks and ends with two
    // all-zero blocks (the end-of-archive marker).
    REQUIRE(n % 512 == 0);
    REQUIRE(n >= 1024);
    const bool last_two_zero = std::all_of(
        tar.end() - 1024, tar.end(), [](unsigned char c) { return c == 0; });
    REQUIRE(last_two_zero);
    // the block *before* the marker must carry real data: this is what fails if
    // GNU-tar-style record padding sneaks back in (oras would then hash fewer
    // bytes than the recorded content digest and report a mismatch).
    const bool third_last_nonzero =
        !std::all_of(tar.end() - 1536, tar.end() - 1024,
                     [](unsigned char c) { return c == 0; });
    REQUIRE(third_last_nonzero);

    // the recorded uncompressed-tar digest must equal the digest of the full
    // stream a reader consumes.
    auto full = util::sha256_bytes(std::as_bytes(std::span(tar)));
    REQUIRE(full == packed->tar_sha256);

    // the recorded gz digest and size must match the blob on disk.
    auto gz = util::sha256_file(packed->gz_path);
    REQUIRE(gz);
    REQUIRE(*gz == packed->gz_sha256);
    REQUIRE(fs::file_size(packed->gz_path) == packed->gz_size);
}

TEST_CASE("pack_directory_targz is deterministic", "[archive]") {
    auto dir = make_tree();
    auto p1 = util::pack_directory_targz(dir, *util::make_temp_dir());
    auto p2 = util::pack_directory_targz(dir, *util::make_temp_dir());
    REQUIRE(p1);
    REQUIRE(p2);
    REQUIRE(p1->tar_sha256 == p2->tar_sha256);
    REQUIRE(p1->gz_sha256 == p2->gz_sha256);
}

TEST_CASE("pack_directory_targz strip_root packs the contents", "[archive]") {
    auto dir = make_tree();
    auto packed = util::pack_directory_targz(dir, *util::make_temp_dir(),
                                             {.strip_root = true});
    REQUIRE(packed);

    // no "meta/" level: the names are relative to the directory
    const auto entries = entries_of(packed->gz_path);
    REQUIRE(entries.at("env.json") == read_file(dir / "env.json"));
    REQUIRE(entries.at("recipe/extra/reframe.yaml") ==
            read_file(dir / "recipe" / "extra" / "reframe.yaml"));
    REQUIRE(entries.at("extra/notes.txt") ==
            read_file(dir / "extra" / "notes.txt"));
    for (const auto& [name, _] : entries) {
        REQUIRE_FALSE(name.starts_with("meta"));
    }
}

TEST_CASE("pack_directory_targz and symlinks", "[archive]") {
    auto dir = make_tree();
    write_file(dir.parent_path() / "outside.txt", "target contents");
    fs::create_symlink(dir.parent_path() / "outside.txt", dir / "link.txt");
    fs::create_directory(dir.parent_path() / "outside-dir");
    write_file(dir.parent_path() / "outside-dir" / "deep.txt", "deep");
    fs::create_directory_symlink(dir.parent_path() / "outside-dir",
                                 dir / "linked-dir");

    // the default rejects a symlink
    SECTION("rejected by default") {
        auto packed = util::pack_directory_targz(dir, *util::make_temp_dir());
        REQUIRE_FALSE(packed);
        REQUIRE(packed.error().find("unsupported file type") !=
                std::string::npos);
    }

    // dereference replaces each link with what it points at, matching
    // `tar --dereference`.
    SECTION("dereference follows them") {
        auto packed = util::pack_directory_targz(dir, *util::make_temp_dir(),
                                                 {.dereference = true});
        REQUIRE(packed);

        // entries_of fails on an entry that is not a file or a directory
        const auto entries = entries_of(packed->gz_path);
        REQUIRE(entries.at("meta/link.txt") == "target contents");
        REQUIRE(entries.at("meta/linked-dir/deep.txt") == "deep");
    }
}
