// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sched.h>

#include <linux/loop.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/types.h>
#include <unistd.h>

#include <fmt/format.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>

#include <uenv/mount.h>
#include <uenv/mount_kernel.h>
#include <uenv/parse.h>
#include <util/defer.h>
#include <util/expected.h>
#include <util/privilege.h>

namespace uenv {

util::expected<void, std::string> unshare_mount_namespace() {
    // unshare(CLONE_NEWNS) and the MS_SLAVE remount both need CAP_SYS_ADMIN in
    // the effective set, which only an effective uid of 0 provides
    // (capabilities(7), "Effect of user ID changes").
    if (unshare(CLONE_NEWNS) != 0) {
        return util::unexpected(fmt::format(
            "failed to unshare the mount namespace: {}", strerror(errno)));
    }

    if (auto r = uenv::mount(std::nullopt, "/", std::nullopt, MS_SLAVE | MS_REC,
                             nullptr);
        !r) {
        return r;
    }

    return {};
}

//
// open_images
//

namespace {
// The images of `entry`: one, or the layers of a stack. None for a kind of
// mount that this backend does not make.
std::vector<std::filesystem::path> images_of(const mount_entry& entry) {
    if (const auto* image = std::get_if<mount_pair>(&entry)) {
        return {image->sqfs};
    }
    if (const auto* stack = std::get_if<image_stack>(&entry)) {
        return stack->sqfs;
    }
    return {};
}
} // namespace

util::expected<std::vector<opened_step>, std::string>
open_images(const mount_plan& plan) {
    for (const auto& step : plan.steps()) {
        if (images_of(step.entry).empty()) {
            return util::unexpected("--bind-mount and --tmpfs are not "
                                    "supported by the kernel mount backend");
        }
    }

    // Precondition: the calling thread has the identity of the user whose
    // images these are. An effective uid of 0 with a different real uid means
    // that privilege has not been dropped, and opening the images would bypass
    // the user's access check.
    auto ids = util::current_ids();
    if (!ids) {
        return util::unexpected(ids.error());
    }
    if (ids->effective.uid == 0 && ids->real.uid != 0) {
        return util::unexpected(
            "internal error: refusing to open uenv images as root on behalf of "
            "another user");
    }

    std::vector<opened_step> steps;
    steps.reserve(plan.steps().size());
    for (const auto& planned : plan.steps()) {
        opened_step step{.mount = destination_of(planned.entry), .images = {}};
        if (planned.provider) {
            step.provider = destination_of(*planned.provider);
        }
        for (const auto& sqfs : images_of(planned.entry)) {
            // open_squashfs checks the image on the descriptor that is bound
            // to the loop device, and does not block if the path names a
            // FIFO.
            //
            // O_NOFOLLOW rejects a final-component symlink swap. sqfs is the
            // already-canonicalized path (see mount_plan::create), so under
            // honest use the final component is a regular file and
            // O_NOFOLLOW never triggers. This guarantees that the open is
            // made with the caller's credentials, a symlink the caller can
            // create points only at things the caller could have named
            // directly, but it costs nothing and mirrors util-linux's loopdev
            // symlink-attack fix (LOOPDEV_FL_NOFOLLOW, advisory
            // GHSA-qq4x-vfq4-9h9g).
            auto fd = open_squashfs(sqfs, O_NOFOLLOW);
            if (!fd) {
                return util::unexpected(fmt::format(
                    "unable to open the uenv image {}: {}", sqfs, fd.error()));
            }
            spdlog::debug("open_images: opened {} as uid {}", sqfs,
                          ids->real.uid);
            step.images.push_back(
                opened_image{.fd = std::move(fd.value()), .sqfs = sqfs});
        }
        steps.push_back(std::move(step));
    }

    return steps;
}

namespace {

// Retry an ioctl while it returns EAGAIN: udev and blkid briefly open loop
// devices when their state changes, and the kernel returns EAGAIN while such
// a transient opener holds the device.
// Mirrors util-linux repeat_on_eagain (lib/loopdev.c): 10 tries at 250ms.
template <typename F> int retry_on_eagain(F&& f) {
    constexpr int max_tries = 10;
    int rc = 0;
    for (int i = 0; i <= max_tries; ++i) {
        errno = 0;
        rc = f();
        if (rc == 0 || errno != EAGAIN) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    return rc;
}

struct loop_device {
    std::string path;
    // A read-only fd that keeps the device attached until it is mounted:
    // LO_FLAGS_AUTOCLEAR detaches the device as soon as the last reference
    // (open fd or mount) is dropped.
    int fd;
};

// Attach a squashfs image, already opened read-only, to a free loop device.
//
// The descriptor is supplied by the caller rather than opened here:
// open_images() opens the image with the *calling user's* credentials, and this
// function then binds that descriptor with LOOP_CONFIGURE while running as
// root. DAC is checked at open(2) only, so the mount inherits the caller's
// authority over the image and no privileged re-open of a caller-named path
// ever happens. `display_name` is the canonical path, used for lo_file_name and
// diagnostics.
//
// We use direct loop ioctls + mount(2) instead of libmount's context API
// because libmount >= 2.42 marks any setuid process as "restricted" (via
// AT_SECURE / is_privileged_execution) and refuses to mount without a
// matching /etc/fstab entry, even after setreuid(0,0).
//
// The acquire sequence is retried on EBUSY: LOOP_CTL_GET_FREE does not
// reserve the device it returns, and the loop device pool is global to the
// node, so a concurrent process (another job step or uenv invocation) can
// claim the device before our LOOP_CONFIGURE.
util::expected<loop_device, std::string>
attach_loop_device(const int sqfs_fd, const std::string& squashfs_file) {
    // Validate the image on the fd we are about to bind.
    // Binding the fd we validated, rather than re-opening the path, closes the
    // time-of-check/time-of-use gap that would otherwise let the path be
    // swapped between validation and bind.
    // open_images made the same check when it opened the image. It is made
    // again here because this function binds whatever descriptor it is
    // given: it is the authoritative validation of a caller-provided fd.
    if (auto r = check_squashfs_fd(sqfs_fd); !r) {
        return util::unexpected(
            fmt::format("{}: {}", squashfs_file, r.error()));
    }

    constexpr int max_acquire_attempts = 16;
    for (int attempt = 0; attempt < max_acquire_attempts; ++attempt) {
        int ctrl_fd = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
        if (ctrl_fd < 0) {
            return util::unexpected(
                fmt::format("open /dev/loop-control: {}", strerror(errno)));
        }
        const int loopnum = ioctl(ctrl_fd, LOOP_CTL_GET_FREE);
        const int get_free_errno = errno;
        close(ctrl_fd);
        if (loopnum < 0) {
            return util::unexpected(
                fmt::format("LOOP_CTL_GET_FREE: {}", strerror(get_free_errno)));
        }

        const std::string loopdev = fmt::format("/dev/loop{}", loopnum);

        // When LOOP_CTL_GET_FREE allocates a new device the /dev/loopN node
        // is created asynchronously by udev, so wait out ENOENT (node not
        // yet created) and EACCES (permissions not yet applied), with the
        // same retries as util-linux loopcxt_setup_device() (lib/loopdev.c).
        // The device is opened O_RDWR, as required by LOOP_CONFIGURE.
        int loop_fd = -1;
        for (int i = 0; i < 16; ++i) {
            loop_fd = open(loopdev.c_str(), O_RDWR | O_CLOEXEC);
            if (loop_fd >= 0 || (errno != ENOENT && errno != EACCES)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        if (loop_fd < 0) {
            const int err = errno;
            // the kernel made the device, but nothing made its node: in a
            // container, /dev is often a copy of the host's /dev at the time
            // the container started
            return util::unexpected(fmt::format(
                "open {}: {}{}", loopdev, strerror(err),
                err == ENOENT ? " (the device node was not created: is /dev "
                                "a devtmpfs, or is this a container?)"
                              : ""));
        }
        auto close_loop = util::defer([loop_fd] { close(loop_fd); });

        // Bind the backing file and set the flags in one atomic
        // LOOP_CONFIGURE (Linux >= 5.8):
        // - LO_FLAGS_READ_ONLY makes the block device read-only (also
        //   implied by the O_RDONLY backing fd);
        // - LO_FLAGS_AUTOCLEAR detaches the device automatically once the
        //   last reference (mount or open fd) is gone, so no explicit
        //   LOOP_CLR_FD cleanup is needed on any path after this point.
        struct loop_config config = {};
        config.fd = static_cast<unsigned int>(sqfs_fd);
        config.info.lo_flags = LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR;
        strncpy(reinterpret_cast<char*>(config.info.lo_file_name),
                squashfs_file.c_str(), LO_NAME_SIZE - 1);

        if (retry_on_eagain(
                [&] { return ioctl(loop_fd, LOOP_CONFIGURE, &config); }) != 0) {
            if (errno == EBUSY) {
                // the device was claimed by another process between
                // LOOP_CTL_GET_FREE and LOOP_CONFIGURE - try the next one
                spdlog::debug("attach_loop_device: {} stolen, retrying",
                              loopdev);
                continue;
            }
            return util::unexpected(fmt::format("{}: LOOP_CONFIGURE: {}",
                                                loopdev, strerror(errno)));
        }

        // Swap the setup fd for a read-only one before mounting: the kernel
        // blocks mounting a block device that has writable openers.
        const int ro_fd = open(loopdev.c_str(), O_RDONLY | O_CLOEXEC);
        if (ro_fd < 0) {
            // closing loop_fd (close_loop) drops the last reference and
            // AUTOCLEAR detaches the device
            return util::unexpected(
                fmt::format("open {} read-only: {}", loopdev, strerror(errno)));
        }
        return loop_device{loopdev, ro_fd};
    }

    return util::unexpected(fmt::format(
        "unable to acquire a free loop device for {} after {} attempts",
        squashfs_file, max_acquire_attempts));
}

// Attach `image` to a loop device and mount it read-only at `target`: the mount
// point of the image, or the directory of a layer in the staging area of
// mount_stack. `destination` is the mount point of the step, for messages.
// This runs as root, so `target` is always a path below /proc/self/fd, and
// never one that the user can change.
util::expected<void, std::string>
mount_squashfs(const opened_image& image,
               const std::filesystem::path& destination,
               const std::string& target) {
    const std::string squashfs_file = image.sqfs;

    auto loop = attach_loop_device(image.fd.get(), squashfs_file);
    if (!loop) {
        return util::unexpected(
            fmt::format("{}: {}", destination.string(), loop.error()));
    }
    // The mount takes its own reference to the loop device, after which
    // the fd is no longer needed; if the mount fails, closing the fd
    // drops the last reference and AUTOCLEAR detaches the device.
    auto close_loop = util::defer([fd = loop->fd] { close(fd); });

    // Ask for parallel decompression: the default (threads=single) has
    // one decompressor per mount behind a mutex, which serialises every
    // page-cache miss when many ranks on a node read the image at once.
    // "multi" adds decompressors only under contention, whereas
    // "percpu" would allocate one per CPU for every mount.
    //
    // threads= needs Linux >= 6.2 built with
    // CONFIG_SQUASHFS_CHOICE_DECOMP_BY_MOUNT; anywhere else the option is
    // rejected with EINVAL, so retry once without it. A corrupt image
    // fails the retry too, so the error reported below is still accurate.
    const auto flags = MS_RDONLY | MS_NOSUID | MS_NODEV;
    int rc = ::mount(loop->path.c_str(), target.c_str(), "squashfs", flags,
                     "threads=multi");
    if (rc != 0 && errno == EINVAL) {
        spdlog::debug("mount {}: threads=multi rejected, retrying with "
                      "the kernel's default decompressor",
                      target);
        rc = ::mount(loop->path.c_str(), target.c_str(), "squashfs", flags,
                     nullptr);
    }
    if (rc != 0) {
        const int saved_errno = errno;
        const char* hint =
            saved_errno == EINVAL
                ? " (bad superblock - corrupt or truncated squashfs?)"
                : "";
        return util::unexpected(fmt::format(
            "failed to mount {} at {} via {}: {}{}", squashfs_file,
            destination.string(), loop->path, strerror(saved_errno), hint));
    }
    return {};
}

// The result of `work`, an expected with a std::string error, when it is run
// with the identity of `user` (see util::run_as_user).
template <typename F>
auto as_user(const util::user_ids& user, F&& work) -> decltype(work()) {
    decltype(work()) result = util::unexpected(std::string{"not run"});
    if (auto r = util::run_as_user(user, [&] { result = work(); }); !r) {
        return util::unexpected(r.error());
    }
    return result;
}

} // namespace

util::expected<void, std::string>
do_mount(const std::vector<opened_step>& steps, const util::user_ids& user) {
    std::vector<made_mount> made;
    for (const auto& step : steps) {
        // Check the mount point inside the mount loop, because it may be
        // provided by a previous mount.
        const auto& destination = step.mount;
        const auto mount_point = as_user(
            user, [&] { return open_mount_point(destination, step.provider); });
        if (!mount_point) {
            return util::unexpected(mount_point.error());
        }

        // a single image directly, several as an overlay. Mount on the
        // directory that the user could reach, not on the path.
        const auto& images = step.images;
        if (auto r = images.size() == 1
                         ? mount_squashfs(images.front(), destination,
                                          fmt::format("/proc/self/fd/{}",
                                                      mount_point->get()))
                         : mount_stack(
                               destination, mount_point->get(), images.size(),
                               [&](std::size_t i, const std::string& layer) {
                                   return mount_squashfs(images[i], destination,
                                                         layer);
                               });
            !r) {
            return r;
        }

        auto m = as_user(user, [&] { return record_mount(destination); });
        if (!m) {
            return util::unexpected(m.error());
        }
        made.push_back(std::move(m.value()));
    }

    return as_user(user, [&] { return check_visible(made); });
}

} // namespace uenv
