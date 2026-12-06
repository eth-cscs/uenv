// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <optional>
#include <string>

#include <fmt/ranges.h>
#include <spdlog/spdlog.h>

#include <uenv/log.h>
#include <uenv/mount_rootless.h>
#include <uenv/parse.h>
#include <util/expected.h>

#include "environ.h"

extern "C" {
#include <slurm/slurm_errno.h>
#include <slurm/spank.h>
}

namespace impl {

// The FUSE backend mounts per task in task_init, so there is nothing to do in
// the remote context. This no-op satisfies the shared dispatcher in plugin.cpp
// (the kernel backend provides the real implementation in plugin_kernel.cpp).
util::expected<void, std::string> init_post_opt_remote(spank_t) {
    return {};
}

// Called from slurm_spank_task_init in plugin.cpp: mounts the images using the
// squashfuse_ll interface.
//
// A failure here fails only the task (Slurm makes it _exit(1) before execve),
// never the node, so it is returned to Slurm directly.
int task_init(spank_t sp) {
    uenv::init_log(spdlog::level::off);

    // parse environment variables to test whether there is anything to
    // mount
    auto mount_var = uenv::slurm::getenv_wrapper(sp, "UENV_MOUNT_LIST");

    // variable is not set - nothing to do here
    if (!mount_var)
        return ESPANK_SUCCESS;

    const uid_t uid = getuid();
    const gid_t gid = getgid();

    uint32_t ntasks = 0;
    uint32_t job_id = 0;
    uint32_t step_id = 0;
    if (spank_get_item(sp, S_JOB_LOCAL_TASK_COUNT, &ntasks) != ESPANK_SUCCESS) {
        slurm_error("uenv: failed to get local task count");
        return -ESPANK_ERROR;
    }
    if (spank_get_item(sp, S_JOB_ID, &job_id) != ESPANK_SUCCESS) {
        slurm_error("uenv: failed to get job id");
        return -ESPANK_ERROR;
    }
    if (spank_get_item(sp, S_JOB_STEPID, &step_id) != ESPANK_SUCCESS) {
        slurm_error("uenv: failed to get job step id");
        return -ESPANK_ERROR;
    }
    const auto barrier_tag = fmt::format("{}-{}", job_id, step_id);

    // parse and validate the mount descriptions
    // note that it is very important to carefully validate the mount_list
    // * check that the squashfs files exist and can be read by the user
    // * check that the mount points exist
    // bind mounts and tmpfs mounts are not exposed to the slurm plugin
    const auto request = uenv::parse_mount_request(mount_var.value());
    if (!request) {
        slurm_error("%s", request.error().c_str());
        return -ESPANK_ERROR;
    }
    const auto plan = uenv::mount_plan::create(request.value());
    if (!plan) {
        slurm_error("%s", plan.error().c_str());
        return -ESPANK_ERROR;
    }

    if (auto r = uenv::rootless::mount_and_join_ns(
            barrier_tag, static_cast<int>(ntasks), plan.value(),
            false /*use multi threaded fuse*/, uid, gid);
        !r) {
        slurm_error("%s", r.error().c_str());
        return -ESPANK_ERROR;
    }

    return ESPANK_SUCCESS;
}

} // namespace impl
