// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fmt/chrono.h>
#include <fmt/core.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>
#include <slurm/spank.h>
#include <spdlog/spdlog.h>

#include <slurm/elastic.h>
#include <uenv/config.h>
#include <uenv/log.h>
#include <uenv/parse.h>
#include <uenv/settings.h>
#include <util/curl.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/strings.h>

namespace uenv {

util::expected<std::vector<std::string>, std::string>
slurm_elastic_payload(const std::vector<telemetry_data>& uenv_data,
                      const envvars::state& calling_env) {
    // handle exceptions thrown by nlohmann::json
    try {

        nlohmann::json data;

        // timestamp in ISO 8601 format
        data["@timestamp"] =
            fmt::format("{:%FT%T%z}", fmt::localtime(std::time(nullptr)));
        data["data_stream"] = nlohmann::json{{"type", "logs"},
                                             {"dataset", "telemetry.uenv"},
                                             {"namespace", "slurm.v01"}};

        // The Slurm jobid and stepid are required
        if (auto slurm_stepid = calling_env.get("SLURM_STEPID")) {
            data["stepid"] = *slurm_stepid;
        } else {
            return util::unexpected{"SLURM_STEPID is not set"};
        }
        if (auto slurm_jobid = calling_env.get("SLURM_JOBID")) {
            data["jobid"] = *slurm_jobid;
        } else {
            return util::unexpected{"SLURM_JOBID is not set"};
        }

        // determine the system name. We go out of our way to infer the cluster
        // name from e.g. /etc/xthostname and SLURM_CLUSTER_NAME to best match
        // the system name used by slurm, and to make it harder to accidentally
        // or deliberately spoof a cluster name.
        //
        // fields that can be "null" are set as empty strings. this is because
        // elastic does not like the types of fields to differ over time, and
        // setting an unset field to null would violate that.
        const auto xthostname = util::read_single_line_file("/etc/xthostname");
        std::string slurm_cluster_name =
            calling_env.get("SLURM_CLUSTER_NAME").value_or("");

        std::string cluster_name =
            xthostname
                ? parse_xthostname(*xthostname).value_or(slurm_cluster_name)
                : slurm_cluster_name;

        // this looks a bit funny because parse_cluster_name returns
        // expected<optional<string>>
        // - nullopt implies "all clusters" in other parts of uenv
        data["vcluster"] =
            parse_cluster_name(cluster_name).value_or("").value_or("");
        data["hostname"] =
            util::read_single_line_file("/etc/hostname")
                .value_or(calling_env.get("HOSTNAME").value_or(""));
        data["user"] = calling_env.get("USER").value_or("");
        data["uenv_version"] = UENV_VERSION;

        std::vector<std::string> payloads;
        for (auto& u : uenv_data) {
            auto payload = data;

            payload["mount"] = u.mount;
            payload["sqfs"] = u.sqfs;
            payload["digest"] = u.digest.value_or("");
            payload["views"] = fmt::format("{}", fmt::join(u.views, ","));
            payload["label"] = u.label.value_or("");
            payload["name"] = u.name;

            payloads.push_back(payload.dump());
        }

        return payloads;
    } catch (std::exception const& e) {
        return util::unexpected{e.what()};
    }
}

} // namespace uenv
