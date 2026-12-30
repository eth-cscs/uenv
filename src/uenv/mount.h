// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <sys/types.h>
#include <variant>
#include <vector>

#include <fmt/core.h>

#include <util/expected.h>
#include <util/unique_fd.h>

namespace uenv {

//
// mounts as written on the command line or in UENV_MOUNT_LIST
//
// These are the output of the parsers in parse.h. Paths are strings, exactly
// as they were given: nothing has been resolved or checked.
//

struct mount_description {
    std::string sqfs_path;
    std::string mount_path;
};

struct bindmount_description {
    std::string src;
    std::string dst;
};

struct tmpfs_description {
    std::string mount;
    // the size in bytes, as it was written: 0 asks for the default size, the
    // same as no size
    std::optional<std::uint64_t> size;
};

// every mount that was requested: the values of --sqfs (or UENV_MOUNT_LIST),
// --bind-mount and --tmpfs
struct mount_request {
    std::vector<mount_description> sqfs;
    std::vector<bindmount_description> bind_mounts;
    std::vector<tmpfs_description> tmpfs;
};

// The most mounts that one request can have, of all kinds together. This is far
// more than a uenv or a build sandbox needs. Every image takes a loop device or
// a fuse daemon, and the Slurm plugin of the kernel backend mounts inside
// slurmstepd.
inline constexpr std::size_t max_mounts = 100;

//
// mounts that are ready to be mounted
//
// Every path is absolute (a relative path is resolved against the working
// directory), without "." or ".." components or a trailing separator.
// - The sources (`sqfs`, `src`) are taken from the host before anything is
//   mounted, and their symlinks are resolved.
// - The destinations (`mount`, `dst`) are the paths that were requested: see
//   destination_path.
//

struct mount_pair {
    std::filesystem::path sqfs;
    std::filesystem::path mount;
};

// Two or more squashfs images with the same mount point. They are mounted as
// one read-only overlayfs, which shows the files of all of them. A file that is
// in more than one image is taken from the last of those images.
//
// An image can also take away what the images before it provide, in the two
// ways that the layers of an OCI image can:
//
//  - delete a name: a character device with the device number 0:0 and that
//    name (an overlayfs whiteout);
//  - replace a directory instead of adding to it: the extended attribute
//    user.overlay.opaque=y on the directory.
//
// No other overlayfs marker is supported. The attributes in the trusted
// namespace (trusted.overlay.*) have no effect, and a renamed directory
// (user.overlay.redirect) or a file without its content
// (user.overlay.metacopy) is not followed.
struct image_stack {
    // in the order that they were requested: the last one is on top
    std::vector<std::filesystem::path> sqfs;
    std::filesystem::path mount;
};

// The largest size that a --tmpfs can be given, in bytes: 2^63 - 1, the limit
// that bubblewrap uses. The kernel rounds a size up to a whole page, and a
// size in the last page below 2^64 wraps to 0, which it reads as "no limit".
inline constexpr std::uint64_t max_tmpfs_size =
    std::numeric_limits<std::uint64_t>::max() >> 1;

struct tmpfs_mount {
    std::filesystem::path mount;
    // The limit on what the tmpfs can hold, in bytes: from 1 to
    // max_tmpfs_size. The kernel rounds it up to a whole page.
    // nullopt is the default size of the kernel: half of the memory of the
    // node. A tmpfs in a plan always has a limit: the size is never 0.
    std::optional<std::uint64_t> size;
};

struct bindmount_pair {
    std::filesystem::path src;
    std::filesystem::path dst;
};

using mount_list = std::vector<mount_pair>;

// One mount to perform: a squashfs image (--sqfs), several squashfs images on
// one mount point, a bind mount (--bind-mount) or a tmpfs (--tmpfs).
using mount_entry =
    std::variant<mount_pair, image_stack, bindmount_pair, tmpfs_mount>;

// which of the four an entry is
enum class mount_kind { sqfs, sqfs_stack, bind_mount, tmpfs };
mount_kind kind_of(const mount_entry& entry);

// Where an entry is mounted: the mount point of a squashfs image, a stack of
// images or a tmpfs, or the destination of a bind mount.
const std::filesystem::path& destination_of(const mount_entry& entry);

// One step of a mount_plan: an entry, and what its mount point is part of.
struct mount_step {
    mount_entry entry;
    // The mount that provides the mount point of `entry`: of the other
    // entries in the plan, the closest one that the mount point is below.
    // With steps on /a, /a/b and /a/b/c, the provider of /a/b/c is the step
    // on /a/b. nullopt when the mount point is a directory on the host.
    //
    // The provider decides whether a missing mount point can be created: in
    // a --tmpfs always (it is empty, writable and private to the mount
    // namespace), and never on the host, in a squashfs image (read only) or
    // in a bind mount (which would write into its source on the host).
    std::optional<mount_entry> provider;
};

// Check that `path` can be written in a mount list (--sqfs or UENV_MOUNT_LIST)
// and is read back as the same path. ':' and ',' separate the entries of a
// list, and the parser only takes paths made of letters, digits and "_./-".
//
// A mount list is written from paths that the parser did not read: an image
// path with its symlinks resolved, or a relative path made absolute. Such a
// path can have any character, and would be read back as other mounts. The
// error names the path.
util::expected<void, std::string>
check_mount_list_path(const std::filesystem::path& path);

// The path to mount on, for a destination that was written as `text`: the same
// path made absolute, without "." or ".." components or a trailing separator.
// In /home/bob:
//   ./a/../b/  ->  /home/bob/b
//
// Symlinks are kept. Where they lead depends on the mounts that are made first:
// with --tmpfs=/x --bind-mount=/src:/x/data, the path /x/data is a directory in
// the tmpfs, whatever it is on the host. So they are followed by the kernel,
// when the mount point is opened (open_mount_point).
//
// A ".." after a symlink is an error, because removing it names another
// directory.
util::expected<std::filesystem::path, std::string>
destination_path(const std::string& text);

class mount_plan;

// What to do with a request that has several squashfs images with the same
// mount point: refuse it, or stack them (image_stack). The caller chooses
// `stack` only if it can mount a stack.
enum class shared_mount_point { refuse, stack };

namespace impl {
// The step of mount_plan::create that puts `entries` in the order to mount
// them. It is declared here only because it has to be a friend of
// mount_plan. Apart from create, the unit tests call it, to make a plan from
// entries that do not exist on disk: nothing else should.
//
// With shared_mount_point::stack, the images that have the same destination
// become one image_stack, in the order that they have in `entries`. Any other
// two entries with the same destination are an error.
util::expected<mount_plan, std::string>
plan_from_entries(std::vector<mount_entry> entries,
                  shared_mount_point shared = shared_mount_point::refuse);
} // namespace impl

// Everything that is to be mounted, in the order to mount it.
//
// A plan with steps can only come from mount_plan::create, so every
// mount_plan has these properties:
// - every path has the form described above;
// - every squashfs image has been checked: it is a regular file that the
//   caller can read, and it starts with the squashfs magic number;
// - every bind-mount source, and every mount point that is not inside another
//   destination, is an existing directory. A mount point inside another
//   destination is provided by that mount, and can not be checked before it is
//   mounted;
// - no two steps have the same destination: images that share one are a single
//   step;
// - the steps are sorted by destination, which puts a directory before
//   everything below it:
//     /a  /a/b  /a/b/c  /a-b  /z
//   So each step comes after the step that provides its mount point, whatever
//   kind either is and whatever order they were given in: a --bind-mount or
//   --tmpfs can be placed inside a squashfs image, and a squashfs image
//   inside a --tmpfs;
// - the provider of every step is set.
class mount_plan {
  public:
    // a plan with nothing to mount
    mount_plan() = default;

    // Turn the mounts that were requested into the mounts to perform. More than
    // max_mounts is an error, before any path is examined.
    //
    // The same function serves both mount backends. The kernel backend has
    // no --bind-mount or --tmpfs, so its requests only have sqfs entries.
    //
    // This examines paths that the caller named, so it must run with the
    // credentials of the calling user. Both privileged callers of the kernel
    // backend (the setuid helper and the Slurm plugin) do so: do not move it
    // above a privilege elevation, where it would report on paths that the
    // user can not see.
    static util::expected<mount_plan, std::string>
    create(const mount_request& request,
           shared_mount_point shared = shared_mount_point::refuse);

    const std::vector<mount_step>& steps() const {
        return steps_;
    }

    // whether the plan mounts any squashfs image, alone or in a stack
    bool has_images() const;

    // The squashfs images, in the order to mount them. The images of a stack
    // are next to each other, with the same mount point, and the last one is on
    // top: a request for this list gives the same plan.
    mount_list images() const;

  private:
    friend util::expected<mount_plan, std::string>
        impl::plan_from_entries(std::vector<mount_entry>, shared_mount_point);

    std::vector<mount_step> steps_;
};

// Check that `fd` is a squashfs image: a regular file that starts with the
// squashfs magic number. The error is the reason, without the name of the
// file.
util::expected<void, std::string> check_squashfs_fd(int fd);

// Open a squashfs image for reading, and check it (check_squashfs_fd) on the
// descriptor that is returned: what was checked is what the caller goes on to
// use, whatever happens to `path` afterwards.
//
// The open does not block, whatever `path` names: opening a FIFO would
// otherwise wait until it has a writer, which the callers that run inside
// slurmstepd can not afford. Nor can a terminal become the controlling
// terminal of the process. The descriptor that is returned is an ordinary
// blocking one.
//
// `flags` are added to those of the open (O_NOFOLLOW, for example). The error
// is the reason, without the path. The image is opened with the credentials
// that are in effect: see mount_plan::create.
util::expected<util::unique_fd, std::string>
open_squashfs(const std::filesystem::path& path, int flags = 0);

//
// for the backends, when they make the mounts of a plan
//

// Open the directory to mount on, in the tree as the mounts made so far have
// left it. The descriptor is an O_PATH one.
//
// A symlink earlier in the path is followed, but `dst` itself must be an
// existing directory, and not a symlink to one. The error names the path.
//
// This and the two functions below must run with the credentials of the calling
// user: a symlink in an image can lead anywhere on the host.
util::expected<util::unique_fd, std::string>
open_mount_point(const std::filesystem::path& dst);

// open_mount_point(dst), for a step of a plan. `provider` is the destination of
// the mount that provides the mount point, if there is one: the error also
// names it, because the path can be a directory on the host and still be
// missing inside that mount.
util::expected<util::unique_fd, std::string>
open_mount_point(const std::filesystem::path& dst,
                 const std::optional<std::filesystem::path>& provider);

// A mount that has been made, and the directory that its destination showed
// directly afterwards: the root of the mount.
struct made_mount {
    std::filesystem::path destination;
    dev_t device;
    ino_t inode;
};

// call this directly after mounting on `dst`
util::expected<made_mount, std::string>
record_mount(const std::filesystem::path& dst);

// Check that every destination still shows the mount that was made on it. Call
// this when all mounts of a plan have been made.
//
// The steps of a plan are ordered by the text of the destinations, which does
// not show that two paths lead to one place. When /s is a symlink to /mnt/s,
// a plan with /mnt/s/x and /s mounts on /mnt/s/x first, and the mount on /s
// then hides it.
util::expected<void, std::string>
check_visible(const std::vector<made_mount>& mounts);

// Mount the image of layer `layer` on the directory `path`.
using mount_layer_fn = std::function<util::expected<void, std::string>(
    std::size_t layer, const std::string& path)>;

// Mount two or more images as one read-only overlayfs on the directory that the
// descriptor `mount_point` is open on. `mount_layer` is called for each of the
// `layers` images in turn, and the last one is on top. `destination` is only
// for error messages.
//
// overlayfs takes its layers as paths, so each image has to be mounted
// somewhere before the overlay can be created. That is done in a tmpfs on the
// mount point itself, which needs no other directory on the host:
//
//  1. mount a tmpfs, the staging area, on the mount point;
//  2. mount each image i on the directory i of the staging area;
//  3. mount the overlay on the directory "overlay" of the staging area, and
//     make a detached copy of that mount;
//  4. detach the staging area, with everything mounted in it: the overlay keeps
//     private references to its layers;
//  5. attach the copy of the overlay to the mount point.
//
// The user can own the mount point and the directories above it, and can rename
// or replace them at any time, and the kernel backend calls this as root. So
// the path of the mount point is never resolved here: every path starts at the
// descriptor of the staging area. If the user removes the mount point, the
// kernel detaches what is mounted on it, and the next step fails.
//
// The mount namespace must have been unshared. The staging area is detached on
// every path out of this function.
util::expected<void, std::string>
mount_stack(const std::filesystem::path& destination, int mount_point,
            std::size_t layers, const mount_layer_fn& mount_layer);

/// wrapper to `mount` from `sys/mount.h`
util::expected<void, std::string> mount(std::optional<std::string> source,
                                        const std::string& dest,
                                        std::optional<std::string> fstype,
                                        unsigned long mountflags,
                                        const void* nullable_data);

} // namespace uenv

template <> class fmt::formatter<uenv::mount_pair> {
  public:
    // parse format specification and store it:
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.end();
    }
    // format a value using stored specification:
    template <typename FmtContext>
    constexpr auto format(uenv::mount_pair const& r, FmtContext& ctx) const {
        return fmt::format_to(ctx.out(), "{}:{}", r.sqfs.string(),
                              r.mount.string());
    }
};
