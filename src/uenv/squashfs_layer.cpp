// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

#include <fmt/core.h>
#include <spdlog/spdlog.h>

#include <uenv/label_config.h>
#include <uenv/layer.h>
#include <uenv/meta.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/squashfs_layer.h>
#include <uenv/v1_meta.h>
#include <util/expected.h>
#include <util/fs.h>

namespace uenv {

namespace fs = std::filesystem;
using util::unexpected;

meta_info find_meta_path(const std::filesystem::path& sqfs_path) {
    // this test checks whether the meta path contains env.json.
    // extend in the future to check for other required files, as needed.
    auto is_valid_meta_path = [](const std::filesystem::path& path) -> bool {
        return util::path_is_file(path / "env.json");
    };

    meta_info meta;

    if (const auto p = sqfs_path.parent_path() / "meta";
        is_valid_meta_path(p)) {
        meta.path = p;
    } else if (const auto p = util::unsquashfs_tmp(sqfs_path, "meta");
               p && is_valid_meta_path(*p / "meta")) {
        meta.path = *p / "meta";
    }

    if (meta.path) {
        spdlog::debug("find_meta_path: {} found meta path {}",
                      sqfs_path.string(), meta.path->string());
    }

    if (meta.path) {
        auto env_meta = meta.path.value() / "env.json";

        if (util::path_is_file(env_meta)) {
            meta.env = env_meta;
        }
        if (meta.env) {
            spdlog::debug("find_meta_path: {} found env meta {}",
                          sqfs_path.string(), meta.env->string());
        }
    }

    return meta;
}

util::expected<layer, std::string>
layer_from_squashfs(const fs::path& sqfs, std::optional<mount_point> mount) {
    if (auto r = util::check_file(sqfs); !r) {
        return unexpected{
            fmt::format("the uenv image {} {}", sqfs.string(), r.error())};
    }
    // the layer config: from meta/env.json, else a layer with no views at the
    // mount point that the user gives. A squashfs file can only describe
    // itself with a meta/env.json in the v1 format, also a file that a build
    // tool makes today: the layer config of a stored layer is a blob outside
    // its squashfs file.
    auto cfg = [&]() -> util::expected<layer_config, std::string> {
        const auto info = find_meta_path(sqfs);
        if (info.env) {
            if (auto m = v1::load_meta(*info.env)) {
                auto c = v1::make_layer_config(*m);
                if (!c) {
                    return unexpected{
                        fmt::format("{}: {}", sqfs.string(), c.error())};
                }
                return c;
            } else {
                spdlog::warn("opening the uenv meta data {}: {}",
                             info.env->string(), m.error());
            }
        } else {
            spdlog::warn("no meta file available for {}", sqfs.string());
        }
        if (!mount) {
            return unexpected{
                fmt::format("no mount point provided for {}: give one, for "
                            "example {}:/user-environment",
                            sqfs.string(), sqfs.string())};
        }
        auto n = uenv::name::parse(sqfs.stem().string());
        if (!n) {
            n = uenv::name::parse("anonymous");
        }
        return layer_config::make(label_config{.name = n.value()}, "", *mount,
                                  false, false, {}, std::nullopt);
    }();
    if (!cfg) {
        return unexpected{std::move(cfg.error())};
    }
    if (mount && *mount != cfg->mount) {
        spdlog::warn("{} was made for the mount point {}, and is mounted at {}",
                     sqfs.string(), cfg->mount, *mount);
        auto moved = layer_config::make(cfg->label, cfg->description, *mount,
                                        cfg->relocatable, cfg->overlay,
                                        cfg->views, cfg->default_view);
        if (!moved) {
            return unexpected{std::move(moved.error())};
        }
        cfg = std::move(moved);
    }
    std::error_code ec;
    const auto size = fs::file_size(sqfs, ec);
    if (ec) {
        return unexpected{
            fmt::format("unable to read {}: {}", sqfs.string(), ec.message())};
    }
    return layer::make(std::move(*cfg), storage{.size = size, .file = sqfs});
}

} // namespace uenv
