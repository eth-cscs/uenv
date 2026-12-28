// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <oci/digest.h>
#include <oci/types.h>
#include <uenv/oci_format.h>
#include <uenv/record_db.h>
#include <util/expected.h>
#include <util/sqlite.h>

namespace uenv {

// The v2 part of a local repository, in repo/v2/:
//
//   oci-layout          the version of the OCI image layout
//   index.json          the images, for other tools
//   index.db            the database: record_db
//   blobs/sha256/<hex>  each object of each image and layer, by its digest
//   tmp/                files that are not complete
//
// The directory is an OCI image layout. A blob in blobs/ is always complete
// and has its digest: each blob is written to a file in tmp/, and then renamed.
//
// The database records only images and layers whose blobs are all in the
// store. Thus each write keeps one rule, a record never refers to a blob that
// is not in the store: an add stores the blobs first and records the image
// last, and a remove deletes the record first and the blobs last. A process
// that stops at any step leaves blobs that no record uses, which the
// maintenance of the repository deletes.
class store {
  public:
    // The largest blob that read_blob reads: the OCI limit of a manifest. Only
    // the manifests, the configs and the index are read, never a file system
    // image.
    static constexpr std::uintmax_t max_read_size = 4u * 1024u * 1024u;

    // Open the v2 part of the repository at root, to read (open_mode::readonly)
    // or to read and write (open_mode::readwrite). It is an error if the
    // repository has no v2 part.
    static util::expected<store, std::string>
    open(const std::filesystem::path& root, util::sqlite::open_mode mode);

    // Open the v2 part of the repository at root to read and write, and make
    // it first if root has no repository. On a Lustre file system, v2/ is
    // striped. A repository that has only a v1 part is converted by the
    // migration: it is an error here.
    static util::expected<store, std::string>
    create(const std::filesystem::path& root);

    // the root of the repository: the parent of v2/
    const std::filesystem::path& root() const;
    // the path of the blob with the digest d, also if it is not in the store
    std::filesystem::path blob_path(const oci::digest& d) const;
    bool has_blob(const oci::digest& d) const;

    // Store a blob that uenv made or received. A blob that is in the store is
    // not written again: its modification time is set to now, so that the
    // maintenance does not delete it before it is recorded.
    util::expected<void, std::string> put_bytes(const oci::blob& b);

    // Copy the file src into the store, and give its digest. src is read once.
    // `progress` is called with the number of bytes copied.
    util::expected<oci::digest, std::string>
    put_file(const std::filesystem::path& src,
             std::function<void(std::uint64_t)> progress = {});

    // The bytes of a blob of at most max_read_size bytes, checked against its
    // digest.
    util::expected<std::string, std::string>
    read_blob(const oci::digest& d) const;

    // The image whose index, or the layer whose layer manifest, has the digest
    // d. The file of each file system image is its blob in the store.
    util::expected<oci_format::loaded_object, std::string>
    load(const oci::digest& d) const;

    // Record the image whose index, or the layer on its own whose layer
    // manifest, has the digest d. Each blob that it refers to must be in the
    // store, with the size of its descriptor. A record that is in the database
    // is not changed.
    util::expected<void, std::string> record(const oci::digest& d);

    // Delete the record of an image or of a layer on its own, and then the
    // blobs that no other record uses. The blobs are a best effort: a blob
    // that can not be deleted is left for the maintenance. Gives the digests
    // of the blobs that the record used alone.
    util::expected<std::vector<oci::digest>, std::string>
    remove(const oci::digest& d);

    // the database, for queries
    record_db& records();

  private:
    store(std::filesystem::path root, record_db db, bool writable);

    // an error if the store was opened to read
    util::expected<void, std::string> check_writable() const;

    std::filesystem::path root_;
    record_db db_;
    bool writable_;
};

} // namespace uenv
