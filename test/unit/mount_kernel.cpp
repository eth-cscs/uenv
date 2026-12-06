// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// Tests for the kernel mounting backend's access check.
//
// open_images() is what decides whether the calling user may read a squashfs
// image: the descriptors it returns are bound to the loop devices, so the
// check the kernel makes at open(2) is the check that governs the mount.
//
// Nothing here needs privilege. An ordinary user cannot read their own
// mode-000 file, nor traverse their own mode-000 directory, so both halves of
// the bypass this guards against are reachable unprivileged. Running as root
// bypasses exactly what is under test, so those cases skip.

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>
#include <fmt/std.h>

#include <uenv/mount.h>
#include <uenv/mount_kernel.h>
#include <util/defer.h>
#include <util/fs.h>
#include <util/privilege.h>

namespace fs = std::filesystem;

namespace {

// a file that passes the squashfs magic check
void write_image(const fs::path& path) {
    std::ofstream{path} << "hsqsx";
}

// a plan of `entries`, which have distinct destinations
uenv::mount_plan plan_of(std::vector<uenv::mount_entry> entries) {
    return uenv::impl::plan_from_entries(std::move(entries)).value();
}

uenv::mount_plan one_mount(const fs::path& sqfs, const fs::path& mount) {
    return plan_of({uenv::mount_pair{.sqfs = sqfs, .mount = mount}});
}

} // namespace

TEST_CASE("open_images opens readable images", "[mount][kernel]") {
    auto root = util::make_temp_dir().value();
    auto first = root / "first.squashfs";
    auto second = root / "second.squashfs";
    write_image(first);
    write_image(second);
    auto mount_root = util::make_temp_dir().value();
    auto mount_a = mount_root / "a";
    auto mount_b = mount_root / "b";

    // given in the other order than they are mounted in
    auto steps = uenv::open_images(
        plan_of({uenv::mount_pair{.sqfs = second, .mount = mount_b},
                 uenv::mount_pair{.sqfs = first, .mount = mount_a}}));
    REQUIRE(steps.has_value());
    REQUIRE(steps->size() == 2);

    // the steps are in the order of the plan, which has a parent mount
    // before anything nested inside it: do_mount relies on that order.
    REQUIRE(steps->at(0).mount == mount_a);
    REQUIRE(steps->at(0).images.size() == 1);
    REQUIRE(steps->at(0).images.at(0).sqfs == first);
    REQUIRE(steps->at(1).mount == mount_b);
    REQUIRE(steps->at(1).images.size() == 1);
    REQUIRE(steps->at(1).images.at(0).sqfs == second);

    for (const auto& step : *steps) {
        const auto& image = step.images.at(0);
        REQUIRE(image.fd);
        // the descriptor must not leak into the command that is exec'd after
        // the mount
        const int flags = fcntl(image.fd.get(), F_GETFD);
        REQUIRE(flags != -1);
        REQUIRE((flags & FD_CLOEXEC) != 0);
    }
}

// the images of a stack are one step, with its layers in the order that they
// were requested: do_mount puts the last one on top
TEST_CASE("open_images opens a stack as one step", "[mount][kernel]") {
    auto root = util::make_temp_dir().value();
    auto mount = util::make_temp_dir().value();
    const std::vector<fs::path> sqfs = {root / "2", root / "3", root / "1"};
    std::vector<uenv::mount_entry> entries;
    for (const auto& path : sqfs) {
        write_image(path);
        entries.push_back(uenv::mount_pair{.sqfs = path, .mount = mount});
    }

    auto steps = uenv::open_images(
        uenv::impl::plan_from_entries(entries, uenv::shared_mount_point::stack)
            .value());
    REQUIRE(steps.has_value());
    REQUIRE(steps->size() == 1);
    REQUIRE(steps->at(0).mount == mount);
    const auto& images = steps->at(0).images;
    REQUIRE(images.size() == sqfs.size());
    for (std::size_t i = 0; i < sqfs.size(); ++i) {
        REQUIRE(images.at(i).sqfs == sqfs[i]);
        REQUIRE(images.at(i).fd);
    }
}

TEST_CASE("open_images refuses an image that cannot be read",
          "[mount][kernel]") {
    if (geteuid() == 0) {
        SKIP("running as root: file modes are bypassed");
    }
    auto root = util::make_temp_dir().value();
    auto sqfs = root / "unreadable.squashfs";
    write_image(sqfs);
    fs::permissions(sqfs, fs::perms::none);
    auto mount = util::make_temp_dir().value();

    auto images = uenv::open_images(one_mount(sqfs, mount));
    REQUIRE(!images.has_value());
    REQUIRE(images.error().find("Permission denied") != std::string::npos);
    REQUIRE(images.error().find(sqfs.string()) != std::string::npos);
}

TEST_CASE("open_images refuses an image in a directory that cannot be "
          "traversed",
          "[mount][kernel]") {
    if (geteuid() == 0) {
        SKIP("running as root: directory permissions are bypassed");
    }
    auto root = util::make_temp_dir().value();
    auto closed = root / "closed";
    fs::create_directory(closed);
    auto sqfs = closed / "image.squashfs";
    write_image(sqfs);
    // world-readable image, unreachable directory: this is the half of the
    // bypass that a file-mode check alone would miss.
    fs::permissions(sqfs, fs::perms::all);
    fs::permissions(closed, fs::perms::none);
    auto mount = util::make_temp_dir().value();

    auto images = uenv::open_images(one_mount(sqfs, mount));

    fs::permissions(closed,
                    fs::perms::owner_all); // so the temp dir can be removed

    REQUIRE(!images.has_value());
    REQUIRE(images.error().find("Permission denied") != std::string::npos);
}

TEST_CASE("open_images refuses an image that does not exist",
          "[mount][kernel]") {
    auto root = util::make_temp_dir().value();
    auto mount = util::make_temp_dir().value();

    auto images = uenv::open_images(one_mount(root / "absent.squashfs", mount));
    REQUIRE(!images.has_value());
    REQUIRE(images.error().find("No such file") != std::string::npos);
}

// The image is opened inside slurmstepd by the Slurm plugin, and an open that
// never returns leaves a step that Slurm can not clean up. Opening a FIFO for
// reading blocks until it has a writer, so open_images must not wait for one.
TEST_CASE("open_images refuses a FIFO without blocking", "[mount][kernel]") {
    auto root = util::make_temp_dir().value();
    auto fifo = root / "fifo.squashfs";
    REQUIRE(mkfifo(fifo.c_str(), 0600) == 0);
    auto mount = util::make_temp_dir().value();

    // an open that blocks would hang the tests: stop them instead
    alarm(30);
    auto disarm = util::defer([]() { alarm(0); });

    auto images = uenv::open_images(one_mount(fifo, mount));
    REQUIRE(!images.has_value());
    REQUIRE(images.error().find("is not a regular file") != std::string::npos);
}

TEST_CASE("open_images refuses a file that is not a squashfs image",
          "[mount][kernel]") {
    auto root = util::make_temp_dir().value();
    auto file = root / "other.squashfs";
    std::ofstream{file} << "not an image";
    auto mount = util::make_temp_dir().value();

    auto images = uenv::open_images(one_mount(file, mount));
    REQUIRE(!images.has_value());
    REQUIRE(images.error().find("not a valid squashfs file") !=
            std::string::npos);
}

TEST_CASE("do_mount reports a mount point that can't be examined",
          "[mount][kernel]") {
    auto root = util::make_temp_dir().value();
    auto sqfs = root / "image.squashfs";
    write_image(sqfs);
    auto mount = util::make_temp_dir().value();

    auto steps = uenv::open_images(one_mount(sqfs, mount));
    REQUIRE(steps.has_value());

    // a nested mount point is first examined in do_mount. The check comes
    // before any privileged call, and must return an error rather than throw:
    // in the Slurm plugin an exception would terminate slurmstepd.
    steps->front().mount = mount / std::string(300, 'a');

    auto result = uenv::do_mount(*steps, util::current_user().value());
    REQUIRE(!result.has_value());
    REQUIRE(result.error().find("File name too long") != std::string::npos);
}

TEST_CASE("open_images refuses --bind-mount and --tmpfs entries",
          "[mount][kernel]") {
    auto root = util::make_temp_dir().value();
    auto sqfs = root / "image.squashfs";
    write_image(sqfs);
    auto mount = util::make_temp_dir().value();

    const uenv::mount_pair image{.sqfs = sqfs, .mount = mount};

    auto with_tmpfs = plan_of(
        {image, uenv::tmpfs_mount{.mount = root, .size = std::nullopt}});
    auto images = uenv::open_images(with_tmpfs);
    REQUIRE(!images.has_value());
    REQUIRE(images.error().find("not supported") != std::string::npos);

    auto with_bind =
        plan_of({image, uenv::bindmount_pair{.src = root, .dst = root}});
    REQUIRE(!uenv::open_images(with_bind).has_value());
}

TEST_CASE("mount_plan::create reports a permission error as such", "[mount]") {
    if (geteuid() == 0) {
        SKIP("running as root: file modes are bypassed");
    }
    auto root = util::make_temp_dir().value();
    auto sqfs = root / "unreadable.squashfs";
    write_image(sqfs);
    fs::permissions(sqfs, fs::perms::none);
    auto mount = util::make_temp_dir().value();

    auto mounts = uenv::mount_plan::create(
        {.sqfs = {{.sqfs_path = sqfs.string(), .mount_path = mount.string()}},
         .bind_mounts = {},
         .tmpfs = {}});
    REQUIRE(!mounts.has_value());
    // an image the caller may not read is not the same thing as an image that
    // is not a regular file, and saying so sends users hunting for the wrong
    // problem.
    REQUIRE(mounts.error().find("Permission denied") != std::string::npos);
    REQUIRE(mounts.error().find("not a regular file") == std::string::npos);
}
