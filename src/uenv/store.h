// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <oci/digest.h>
#include <oci/types.h>
#include <uenv/label_config.h>
#include <uenv/layer.h>
#include <uenv/oci_format.h>
#include <uenv/record_db.h>
#include <util/expected.h>
#include <util/sqlite.h>

namespace uenv {

// What is at the root of a repository.
enum class repo_layout {
    // the root does not exist, or is a directory with no repository in it
    none,
    // a repository of uenv v1, with no v2 part: uenv repo update converts it
    v1_only,
    // a repository with a v2 part, which uenv uses
    v2,
    // the root is not a directory
    invalid,
};
repo_layout inspect_repo(const std::filesystem::path& root);

// The options of store::update.
struct update_options {
    // also delete the files that changed in the grace period. Use it only when
    // no add or pull writes to the repository.
    bool force = false;
    // change nothing: the report says what an update would do
    bool dry_run = false;
};

// What store::update did, or would do.
struct update_report {
    // a record that refers to a blob that is not in the store
    struct missing_record {
        oci::digest digest;
        label_config label;
        // a layer on its own, else an image
        bool layer = false;
    };
    // the records that are deleted
    std::vector<missing_record> missing;
    // the files that are deleted: each blob that no record uses, and each
    // .part file in tmp/
    std::vector<std::filesystem::path> pruned;
    // the bytes of the files that are deleted
    std::uint64_t released = 0;
    // the files that no record uses, that changed in the grace period: they
    // are kept
    std::vector<std::filesystem::path> recent;
};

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

    // Make the v2 part of a repository that has only a v1 part, or open the
    // v2 part if it has one. Only the update of a repository to v2 uses it.
    static util::expected<store, std::string>
    create_beside_v1(const std::filesystem::path& root);

    // the root of the repository: the parent of v2/
    const std::filesystem::path& root() const;
    bool has_blob(const oci::digest& d) const;
    // the file of the blob with the digest d, if it is in the store
    std::optional<std::filesystem::path> blob_file(const oci::digest& d) const;

    // Store a blob that uenv made or received. A blob that is in the store is
    // not written again: its modification time is set to now, so that the
    // maintenance does not delete it before it is recorded.
    util::expected<void, std::string> put_bytes(const oci::blob& b);

    // Copy the squashfs file src into the store. Gives the file system image:
    // its digest, its size, and its blob as the file. src is read once.
    // A blob with the digest that is in the store is replaced by the copy.
    // `progress` is called with the number of bytes copied.
    util::expected<storage, std::string>
    put_file(const std::filesystem::path& src,
             std::function<void(std::uint64_t)> progress = {});

    // Store the file src as a hard link, with no copy: src and the blob are
    // then the same file, which uses its space until both are deleted. Gives
    // the file system image, as put_file does, and src is read once to hash
    // it. A blob with the digest that is in the store is replaced by the link.
    // It is an error if src is on a different file system.
    util::expected<storage, std::string>
    link_file(const std::filesystem::path& src,
              std::function<void(std::uint64_t)> progress = {});

    // Store the file system image with the digest d, which write puts in the
    // file that it is given, for example a download. write must check the
    // bytes against d: the store does not read them again. The file is in
    // tmp/ until write is done, and is then renamed to the blob, so that a
    // reader sees the whole blob or none. A blob with the digest that is in
    // the store is replaced.
    util::expected<storage, std::string>
    put_download(const oci::digest& d,
                 const std::function<util::expected<void, std::string>(
                     const std::filesystem::path&)>& write);

    // The file system image whose blob is the file src, if link_file stored
    // it before, also in a different process. src is not read: the blob is
    // found by its inode.
    std::optional<storage> find_link(const std::filesystem::path& src);

    // The bytes of a blob of at most max_read_size bytes, checked against its
    // digest.
    util::expected<std::string, std::string>
    read_blob(const oci::digest& d) const;

    // The image whose index, or the layer whose layer manifest, has the digest
    // d. The file of each file system image is its blob in the store.
    util::expected<oci_format::loaded_object, std::string>
    load(const oci::digest& d) const;

    // Add the image whose index, or the layer on its own whose layer
    // manifest, has the digest d: store each blob of blobs, then record d.
    // Each other blob that d refers to must be in the store, for example the
    // file system images of put_file. Each blob must have the size of its
    // descriptor. A record that is in the database is not changed.
    util::expected<void, std::string> add(const std::vector<oci::blob>& blobs,
                                          const oci::digest& d);

    // Delete the record of an image or of a layer on its own, and then the
    // blobs that no other record uses. The blobs are a best effort: a blob
    // that can not be deleted is left for the maintenance. Gives the digests
    // of the blobs that the record used alone.
    util::expected<std::vector<oci::digest>, std::string>
    remove(const oci::digest& d);

    // A file that no record uses is deleted only when it did not change in this
    // time: an add or a pull stores its blobs before it records them.
    static constexpr std::chrono::hours grace_period{24};

    // The maintenance of the store, in this order:
    //
    //  1. delete each record that refers to a blob that is not in the store;
    //  2. delete each blob that no record uses, and each .part file in tmp/,
    //     that did not change in the grace period;
    //  3. write index.json from the database.
    //
    // Step 1 comes first, so that the prune does not keep the blobs of a record
    // that it deletes. Only the files in blobs/ whose names are digests are
    // deleted, and a file whose modification time can not be read is kept.
    util::expected<update_report, std::string>
    update(const update_options& options = {});

    // The records that match q, as record_db gives them.
    util::expected<std::vector<image_record>, std::string>
    images(const record_query& q);
    // each layer: a layer on its own, or a layer of an image
    util::expected<std::vector<layer_record>, std::string>
    layers(const record_query& q);
    util::expected<std::vector<standalone_layer>, std::string>
    standalone_layers(const record_query& q);
    // the blobs that an image or a layer on its own reaches
    util::expected<std::vector<oci::digest>, std::string>
    blobs_of(const oci::digest& d);

  private:
    store(std::filesystem::path root, record_db db, bool writable);

    // make the v2 part at root
    static util::expected<store, std::string>
    make_v2(const std::filesystem::path& root);

    // the path of the blob with the digest d, also if it is not in the store
    std::filesystem::path blob_path(const oci::digest& d) const;

    // record d: each blob that it refers to must be in the store
    util::expected<void, std::string> record(const oci::digest& d);

    // an error if the store was opened to read
    util::expected<void, std::string> check_writable() const;

    // index.json: an entry for each image and each layer on its own, with its
    // tag
    util::expected<void, std::string> write_index_json();

    std::filesystem::path root_;
    record_db db_;
    bool writable_;
    // the blobs that have more than one name, by their inode: find_link makes
    // it when it is first called
    using inode = std::pair<std::uint64_t, std::uint64_t>;
    std::optional<std::map<inode, oci::digest>> links_;
};

} // namespace uenv
