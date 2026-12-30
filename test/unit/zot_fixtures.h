// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// A zot registry for the tests that need a real registry. A zot binary is
// started when a test first asks for one, and killed at process exit. If no
// zot binary is found, the base url is empty, and the tests SKIP.
//
// The binary is located via -DUENV_TEST_ZOT_PATH (set by meson), the
// UENV_TEST_ZOT env override, or the PATH.

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include <fmt/format.h>

#include <util/curl.h>
#include <util/fs.h>
#include <util/subprocess.h>

namespace fixtures {

// locate the zot binary: build-time path, env override, then PATH.
inline std::string zot_binary() {
    if (const char* e = std::getenv("UENV_TEST_ZOT")) {
        if (::access(e, X_OK) == 0) {
            return e;
        }
    }
#ifdef UENV_TEST_ZOT_PATH
    if (::access(UENV_TEST_ZOT_PATH, X_OK) == 0) {
        return UENV_TEST_ZOT_PATH;
    }
#endif
    // let execvp resolve "zot" on PATH; empty means "not found here".
    return "zot";
}

inline int free_port() {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    int port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

inline bool ready(const std::string& base) {
    util::curl::request req;
    req.url = base + "/v2/";
    auto resp = util::curl::perform(req);
    return resp && (resp->status == 200 || resp->status == 401);
}

// a lazily-started zot registry, shared by all [registry] cases and killed when
// the process exits.
struct zot_instance {
    std::optional<util::subprocess> proc;
    std::string base; // http://127.0.0.1:PORT, empty when unavailable
    std::filesystem::path state;

    zot_instance() {
        const auto zot = zot_binary();
        const int port = free_port();
        state = util::make_temp_dir().value();
        const auto cfg = state / "config.json";
        {
            std::ofstream f{cfg};
            // no dedupe: else zot finds a blob of any repository in each
            // repository, and the tests can not see whether uenv wrote it
            f << fmt::format(R"({{"storage":{{"rootDirectory":"{}",)"
                             R"("dedupe":false}},)"
                             R"("http":{{"address":"127.0.0.1","port":"{}"}},)"
                             R"("log":{{"level":"error","output":"{}"}}}})",
                             (state / "registry").string(), port,
                             (state / "zot.log").string());
        }
        auto p = util::run({zot, "serve", cfg.string()});
        if (!p) {
            return; // no zot binary / failed to launch -> tests skip
        }
        const auto url = fmt::format("http://127.0.0.1:{}", port);
        for (int i = 0; i < 3000; ++i) { // up to ~30s
            if (p->finished()) {
                return; // zot died on startup
            }
            if (ready(url)) {
                proc = std::move(*p);
                base = url;
                return;
            }
            ::usleep(10 * 1000);
        }
        p->kill();
    }

    ~zot_instance() {
        if (proc) {
            proc->kill();
        }
    }
};

// the shared registry base URL, or empty when no registry could be started.
inline const std::string& registry_base() {
    static zot_instance instance;
    return instance.base;
}

// a second registry, for the tests of a copy between two registries
inline const std::string& second_registry_base() {
    static zot_instance instance;
    return instance.base;
}

} // namespace fixtures
