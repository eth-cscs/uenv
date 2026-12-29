// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <util/expected.h>

namespace uenv {

//
// The update of a repository from v1 to v2.
//
// This is v1 code: it reads the v1 part of a repository. Remove it with the
// v1 support.
//

// What repo_update_v2 did, or would do.
struct update_v2_report {
    // the v1 images that were added to the v2 part
    unsigned added = 0;
    // the v1 images that were already in the v2 part
    unsigned skipped = 0;
    // a dry run: the v1 images that an update would add
    unsigned pending = 0;
    // the squashfs files that were hashed
    unsigned hashed = 0;
    // the v1 images that could not be added: one message for each
    std::vector<std::string> errors;
};

struct update_v2_options {
    // write nothing and hash nothing: count the v1 images that are not in the
    // v2 part. An image whose squashfs file has no digest, from its blob or
    // from filestats.json, is pending.
    bool dry_run = false;
};

// true if the repository at root has a v1 part
bool has_v1_part(const std::filesystem::path& root);

// Add each image of the v1 part of the repository at root, that is not in the
// v2 part, to the v2 part, as an image with one layer. The v2 part is made if
// it does not exist.
//
//  - The layer config comes from the meta/env.json inside the squashfs file,
//    and the name, version and tag (the release) from the v1 database. The
//    system and the uarch go in the meta of the image.
//  - The squashfs file is not copied: its blob is a hard link to it. A file
//    that an earlier update linked is found by its inode, and is not hashed
//    again.
//  - The digest of each squashfs file that is hashed is saved next to it, in
//    filestats.json, with the size, the modification time and the inode of
//    the file. The next update uses it while the file does not change. Thus
//    a file with the same bytes as a blob that is a different file is not
//    hashed again. This is the only file that the update adds to the v1
//    part: it changes no file that uenv 10 uses.
//  - Each image is added as an add does it: the blobs first, and the record
//    last. Thus the v2 part can be used after each image.
//  - The same v1 image always gives the same index. An image whose index is
//    in the v2 part is skipped, so the update can run again at any time, also
//    after it stopped.
//  - An image that fails is reported in the errors of the report, and the
//    update continues with the next image.
//
// log is called with a line for each image that is added.
util::expected<update_v2_report, std::string>
repo_update_v2(const std::filesystem::path& root,
               const update_v2_options& options = {},
               std::function<void(const std::string&)> log = {});

} // namespace uenv
