// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <sys/types.h>

#include <fmt/core.h>

#include <uenv/mount.h>
#include <util/expected.h>
#include <util/privilege.h>
#include <util/unique_fd.h>

namespace uenv {

/// Move into a private mount namespace and make every mount in it a slave, so
/// that mounts made here never propagate back to the parent namespace.
/// Requires CAP_SYS_ADMIN: the caller must already be root.
util::expected<void, std::string> unshare_mount_namespace();

/// An image opened with the calling user's credentials.
///
/// Generated in open_images, using the credentials of the user, then passed to
/// do_mount for mounting as root. The file descriptor is not closed between
/// being opened and mounted, ensuring that only files that the user has access
/// to can be mounted.
struct opened_image {
    util::unique_fd fd;
    /// the canonical path, used for diagnostics and lo_file_name only - never
    /// re-opened, because re-opening it would re-introduce the question of
    /// whose credentials the open is made with.
    std::filesystem::path sqfs;
};

/// The images of one step of a mount_plan, opened by open_images: a single
/// image, or the layers of an image_stack in the order that they were
/// requested, with the one that goes on top last.
struct opened_step {
    std::filesystem::path mount;
    std::vector<opened_image> images;
    // the destination of the mount that provides the mount point, if there is
    // one (mount_step::provider)
    std::optional<std::filesystem::path> provider = {};
};

/// Open every image of `plan` with the credentials currently in effect: one
/// opened_step for each step of the plan, in the order of the plan (parent
/// mounts precede the mounts nested inside them).
///
/// This backend only mounts squashfs images: a plan that has --bind-mount or
/// --tmpfs entries is an error.
///
/// Refuses to run when the effective user is root but the real user is not, to
/// avoid opening a caller-named image with privileges the caller does not have.
util::expected<std::vector<opened_step>, std::string>
open_images(const mount_plan& plan);

/// mount the steps that have already been opened by open_images().
///
/// A step with one image is mounted directly. The images of a step with more
/// than one are mounted as one read-only overlayfs, with the last one on top.
///
/// `user` is the user that the images are mounted for. The mounts are made as
/// root, and every mount point is looked up with the identity of `user`: a path
/// can lead anywhere on the host through a symlink in an image, and as root the
/// error would tell the user what is in a directory that they can't enter.
///
/// NOTE: the mount namespace must have been unshared before calling this
/// function.
util::expected<void, std::string>
do_mount(const std::vector<opened_step>& steps, const util::user_ids& user);

} // namespace uenv
