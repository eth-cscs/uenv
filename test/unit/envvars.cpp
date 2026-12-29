// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <unistd.h>

#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <util/envvars.h>

TEST_CASE("prefix_path update", "[envvars]") {
    envvars::prefix_path_update pr_empty{envvars::update_kind::prepend, {}};
    envvars::prefix_path_update pr_2{envvars::update_kind::prepend, {"a", "b"}};
    envvars::prefix_path_update set_empty{envvars::update_kind::set, {}};
    envvars::prefix_path_update set_2{envvars::update_kind::set, {"c", "d"}};
    envvars::prefix_path_update ap_empty{envvars::update_kind::append, {}};
    envvars::prefix_path_update ap_2{envvars::update_kind::append, {"e", "f"}};
    envvars::prefix_path_update unset{envvars::update_kind::unset, {}};

    {
        std::vector<std::string> value = {};
        bool is_set = false;

        set_2.apply(value, is_set);
        REQUIRE_THAT(
            value, Catch::Matchers::Equals(std::vector<std::string>{"c", "d"}));

        // check that applying unset works
        unset.apply(value, is_set);
        REQUIRE(!is_set);

        // setting an unset variable will reset the variable
        set_2.apply(value, is_set);
        REQUIRE_THAT(
            value, Catch::Matchers::Equals(std::vector<std::string>{"c", "d"}));

        set_empty.apply(value, is_set);
        REQUIRE_THAT(value,
                     Catch::Matchers::Equals(std::vector<std::string>{}));
        REQUIRE(is_set);

        // check that applying unset works
        unset.apply(value, is_set);
        REQUIRE(!is_set);
    }
    {
        std::vector<std::string> value = {};
        bool is_set = false;
        set_2.apply(value, is_set);
        REQUIRE_THAT(
            value, Catch::Matchers::Equals(std::vector<std::string>{"c", "d"}));
        pr_2.apply(value, is_set);
        REQUIRE_THAT(value, Catch::Matchers::Equals(
                                std::vector<std::string>{"a", "b", "c", "d"}));
        pr_empty.apply(value, is_set);
        REQUIRE_THAT(value, Catch::Matchers::Equals(
                                std::vector<std::string>{"a", "b", "c", "d"}));
        ap_empty.apply(value, is_set);
        REQUIRE_THAT(value, Catch::Matchers::Equals(
                                std::vector<std::string>{"a", "b", "c", "d"}));
        ap_2.apply(value, is_set);
        REQUIRE_THAT(value, Catch::Matchers::Equals(std::vector<std::string>{
                                "a", "b", "c", "d", "e", "f"}));
        REQUIRE(is_set);
    }
}

TEST_CASE("prefix_path simplify", "[envvars]") {
    REQUIRE_THAT(envvars::simplify_prefix_path_list({}),
                 Catch::Matchers::Equals(std::vector<std::string>{}));

    REQUIRE_THAT(envvars::simplify_prefix_path_list({"a"}),
                 Catch::Matchers::Equals(std::vector<std::string>{"a"}));

    REQUIRE_THAT(envvars::simplify_prefix_path_list({"a", "a"}),
                 Catch::Matchers::Equals(std::vector<std::string>{"a"}));

    REQUIRE_THAT(envvars::simplify_prefix_path_list({"a", "b", "a"}),
                 Catch::Matchers::Equals(std::vector<std::string>{"a", "b"}));

    REQUIRE_THAT(envvars::simplify_prefix_path_list({"c", "d"}),
                 Catch::Matchers::Equals(std::vector<std::string>{"c", "d"}));

    REQUIRE_THAT(envvars::simplify_prefix_path_list(
                     {"z", "hello", "apple", "cat", "apple", "z", "wombat"}),
                 Catch::Matchers::Equals(std::vector<std::string>{
                     "z", "hello", "apple", "cat", "wombat"}));
    REQUIRE_THAT(envvars::simplify_prefix_path_list(
                     {"/opt/cray/libfabric/1.15.2.0", "/usr/lib64",
                      "/opt/cray/libfabric/1.15.2.0"}),
                 Catch::Matchers::Equals(std::vector<std::string>{
                     "/opt/cray/libfabric/1.15.2.0", "/usr/lib64"}));
}

// check that conflicts are correctly flagged
TEST_CASE("patch validate", "[envvars]") {
    envvars::patch ev;
    REQUIRE_FALSE(ev.update_scalar("FOO", "wombat"));
    REQUIRE(
        ev.update_prefix_path("FOO", {envvars::update_kind::set, {"wombat"}}));
    REQUIRE_FALSE(ev.update_prefix_path("apple", {{}, {}}));
    REQUIRE(ev.update_scalar("apple", ""));
}

// check environment variable substitution
TEST_CASE("patch expand", "[envvars]") {
    envvars::state vars;
    vars.set("SCRATCH", "/scratch/cscs/wombat");
    vars.set("CLUSTER_NAME", "daint");

    envvars::patch patch;
    patch.update_scalar("JULIA_HOME",
                        "${@SCRATCH@}/julia-up/${@CLUSTER_NAME@}");

    vars.apply_patch(patch, envvars::expand_delim::view);

    REQUIRE(vars.get("JULIA_HOME"));
    REQUIRE(vars.get("JULIA_HOME").value() ==
            "/scratch/cscs/wombat/julia-up/daint");
}

// check that final patch variables are correctly generated
TEST_CASE("patch get final values", "[envvars]") {
    envvars::patch ev;
    ev.update_scalar("ANIMAL", "wombat");
    ev.update_scalar("VEHICLE", "car");
    ev.update_scalar("ABODE", "tent");

    ev.update_prefix_path("A", {envvars::update_kind::set, {"c", "d"}});
    ev.update_prefix_path("B", {envvars::update_kind::prepend, {"a", "b"}});
    ev.update_prefix_path("C", {envvars::update_kind::append, {"c", "d"}});

    {
        auto getenv = []([[maybe_unused]] const std::string& name)
            -> std::optional<std::string> { return std::nullopt; };
        REQUIRE_THAT(ev.get_values(getenv),
                     Catch::Matchers::UnorderedEquals(
                         std::vector<envvars::scalar>{{"ABODE", "tent"},
                                                      {"VEHICLE", "car"},
                                                      {"ANIMAL", "wombat"},
                                                      {"A", "c:d"},
                                                      {"B", "a:b"},
                                                      {"C", "c:d"}}));
    }

    {
        auto getenv =
            [](const std::string& name) -> std::optional<std::string> {
            if (name == "A")
                return "hello";
            if (name == "B")
                return "c:d";
            if (name == "C")
                return "a:b:b:a:c:a";
            return std::nullopt;
        };
        REQUIRE_THAT(ev.get_values(getenv),
                     Catch::Matchers::UnorderedEquals(
                         std::vector<envvars::scalar>{{"ABODE", "tent"},
                                                      {"VEHICLE", "car"},
                                                      {"ANIMAL", "wombat"},
                                                      {"A", "c:d"},
                                                      {"B", "a:b:c:d"},
                                                      {"C", "a:b:c:d"}}));
    }
}

/*
 * test the environment variable handler below here
 */

TEST_CASE("validate envvar names", "[environment]") {
    REQUIRE(envvars::validate_name("wombat", true));
    REQUIRE(envvars::validate_name("_", true));
    REQUIRE(envvars::validate_name("__", true));
    REQUIRE(envvars::validate_name("_WOMBAT", true));
    REQUIRE(envvars::validate_name("a", true));
    REQUIRE(envvars::validate_name("A", true));
    REQUIRE(envvars::validate_name("ab", true));
    REQUIRE(envvars::validate_name("AB", true));
    REQUIRE(envvars::validate_name("PATH", true));
    REQUIRE(envvars::validate_name("CUDA_HOME", true));
    REQUIRE(envvars::validate_name("P1", true));
    REQUIRE(envvars::validate_name("_1", true));
    REQUIRE(envvars::validate_name("a123_4", true));

    REQUIRE(!envvars::validate_name("a-b", true));
    REQUIRE(!envvars::validate_name("b?", true));
    REQUIRE(!envvars::validate_name("-", true));
    REQUIRE(!envvars::validate_name("!", true));
    REQUIRE(!envvars::validate_name("wombat soup", true));
}

TEST_CASE("state::clear", "[environment]") {
    {
        envvars::state E{};
        auto initial_vars = E.c_env();
        // assume that the calling environment has at least one environment
        // variabls
        REQUIRE(initial_vars != nullptr);
        REQUIRE(initial_vars[0] == nullptr);
        E.clear();
        auto final_vars = E.c_env();
        REQUIRE(final_vars != nullptr);
        REQUIRE(final_vars[0] == nullptr);

        envvars::c_env_free(final_vars);
        envvars::c_env_free(initial_vars);
    }
    {
        envvars::state E{environ};
        auto initial_vars = E.c_env();
        // assume that the calling environment has at least one environment
        // variabls
        REQUIRE(initial_vars != nullptr);
        REQUIRE(initial_vars[0] != nullptr);
        E.clear();
        auto final_vars = E.c_env();
        REQUIRE(final_vars != nullptr);
        REQUIRE(final_vars[0] == nullptr);

        envvars::c_env_free(final_vars);
        envvars::c_env_free(initial_vars);
    }
}

TEST_CASE("user_name", "[envvars]") {
    envvars::state E{};

    // neither variable set: the caller has to ask for the name explicitly.
    REQUIRE(envvars::user_name(E) == std::nullopt);

    E.set("LOGNAME", "alice");
    REQUIRE(envvars::user_name(E) == "alice");

    // USER wins, matching the rest of the code base, which keys off USER
    E.set("USER", "bob");
    REQUIRE(envvars::user_name(E) == "bob");

    // a blank USER is not a user name: fall through to LOGNAME
    E.set("USER", "");
    REQUIRE(envvars::user_name(E) == "alice");
    E.set("USER", "  \t ");
    REQUIRE(envvars::user_name(E) == "alice");

    // surrounding whitespace is trimmed, e.g. a token store file written with
    // a trailing newline
    E.set("USER", " bob\n");
    REQUIRE(envvars::user_name(E) == "bob");

    E.unset("USER");
    E.set("LOGNAME", " ");
    REQUIRE(envvars::user_name(E) == std::nullopt);
}

TEST_CASE("state::set-get-unset", "[environment]") {
    auto n_env = [](char** env) -> unsigned {
        if (env == nullptr) {
            return 0u;
        }
        unsigned count = 0;
        while (*env) {
            ++env;
            ++count;
        }
        return count;
    };

    envvars::state E{};

    {
        auto vars = E.c_env();
        REQUIRE(n_env(vars) == 0u);
        envvars::c_env_free(vars);
    }

    E.set("hello", "world");
    REQUIRE(E.get("hello"));
    REQUIRE(E.get("hello").value() == "world");
    {

        auto vars = E.c_env();
        REQUIRE(n_env(vars) == 1u);
        REQUIRE(vars[0] == std::string("hello=world"));
        envvars::c_env_free(vars);
    }
    E.set("hello", "there");
    REQUIRE(E.get("hello"));
    REQUIRE(E.get("hello").value() == "there");
    {

        auto vars = E.c_env();
        REQUIRE(n_env(vars) == 1u);
        REQUIRE(vars[0] == std::string("hello=there"));
        envvars::c_env_free(vars);
    }
    E.set("another", "variable");
    REQUIRE(E.get("another"));
    REQUIRE(E.get("another").value() == "variable");
    {
        auto vars = E.c_env();
        REQUIRE(n_env(vars) == 2u);
        envvars::c_env_free(vars);
    }
    E.set("and", "another");
    {
        auto vars = E.c_env();
        REQUIRE(n_env(vars) == 3u);
        envvars::c_env_free(vars);
    }
    E.set("and", "overwrite");
    {
        auto vars = E.c_env();
        REQUIRE(n_env(vars) == 3u);
        envvars::c_env_free(vars);
    }
    // an illegal environment variable name will be ignored (a warning log
    // message is generated)
    E.set("and it was always thus", "antechinus");
    {
        auto vars = E.c_env();
        REQUIRE(n_env(vars) == 3u);
        envvars::c_env_free(vars);
    }
    REQUIRE(!E.get("and it was always thus"));

    REQUIRE(!E.get("A_VALID_NAME"));
    REQUIRE(!E.get("_"));

    // set a variable, then check that unset removes the variable
    E.set("wombat", "soup");
    REQUIRE(E.get("wombat").value() == "soup");
    E.unset("wombat");
    REQUIRE(!E.get("wombat"));
}

TEST_CASE("state::expand-curly", "[environment]") {
    envvars::state V{};
    auto mode = envvars::expand_delim::curly;

    V.set("USER", "wombat");

    REQUIRE(V.expand("", mode) == "");
    REQUIRE(V.expand("_", mode) == "_");
    REQUIRE(V.expand("hello", mode) == "hello");
    REQUIRE(V.expand("{} aa", mode) == "{} aa");
    REQUIRE(V.expand("$$", mode) == "$$");
    REQUIRE(V.expand("$UNSET", mode) == "$UNSET");
    REQUIRE(V.expand("$", mode) == "$");
    REQUIRE(V.expand("a-$", mode) == "a-$");
    REQUIRE(V.expand("${USER}", mode) == "wombat");
    REQUIRE(V.expand("${USER}s", mode) == "wombats");
    REQUIRE(V.expand("${USER}-soup", mode) == "wombat-soup");
    REQUIRE(V.expand("${USER}${USER}", mode) == "wombatwombat");
    REQUIRE(V.expand("hello ${USER}", mode) == "hello wombat");

    V.set("greeting", "hello");
    REQUIRE(V.expand("${greeting} world", mode) == "hello world");
    REQUIRE(V.expand("I say \"${greeting}\"", mode) == "I say \"hello\"");

    // this is treated as an error by bash
    // we simply "do nothing", and log an error
    //   > bash -c 'echo ${PATH'
    //   bash: -c: line 1: unexpected EOF while looking for matching `}'
    REQUIRE(V.expand("${USER", mode) == "");

    REQUIRE(V.expand("${USER NAME}", mode) == "");
    REQUIRE(V.expand("${$happy}-there", mode) == "-there");

    V.set("CUDA_HOME", "/opt/cuda");
    REQUIRE(V.expand("/usr/lib:${CUDA_HOME}/lib:${CUDA_HOME}/lib64", mode) ==
            "/usr/lib:/opt/cuda/lib:/opt/cuda/lib64");
}

TEST_CASE("state::expand-view", "[environment]") {
    envvars::state V{};
    auto mode = envvars::expand_delim::view;

    V.set("USER", "wombat");

    REQUIRE(V.expand("", mode) == "");
    REQUIRE(V.expand("_", mode) == "_");
    REQUIRE(V.expand("hello", mode) == "hello");
    REQUIRE(V.expand("{} aa", mode) == "{} aa");
    REQUIRE(V.expand("$$", mode) == "$$");
    REQUIRE(V.expand("$UNSET", mode) == "$UNSET");
    REQUIRE(V.expand("$", mode) == "$");
    REQUIRE(V.expand("a-$", mode) == "a-$");
    REQUIRE(V.expand("${USER}", mode) == "${USER}");
    REQUIRE(V.expand("${@USER@}", mode) == "wombat");
    REQUIRE(V.expand("${@USER@}s", mode) == "wombats");
    REQUIRE(V.expand("${@USER@}-soup", mode) == "wombat-soup");
    REQUIRE(V.expand("${@USER@}${@USER@}", mode) == "wombatwombat");
    REQUIRE(V.expand("hello ${@USER@}", mode) == "hello wombat");
    REQUIRE(V.expand("hello ${@USER@} and welcome", mode) ==
            "hello wombat and welcome");

    V.set("greeting", "hello");
    REQUIRE(V.expand("${@greeting@} world", mode) == "hello world");
    REQUIRE(V.expand("I say \"${@greeting@}\"", mode) == "I say \"hello\"");

    // this is treated as an error by bash
    // we simply "do nothing", and log an error
    //   > bash -c 'echo ${PATH'
    //   bash: -c: line 1: unexpected EOF while looking for matching `}'
    REQUIRE(V.expand("${@USER", mode) == "");
    REQUIRE(V.expand("${@USER}", mode) == "");

    REQUIRE(V.expand("${@USER NAME@}", mode) == "");
    REQUIRE(V.expand("${@$happy@}-there", mode) == "-there");

    V.set("CUDA_HOME", "/opt/cuda");
    REQUIRE(V.expand("/usr/lib:${@CUDA_HOME@}/lib:${@CUDA_HOME@}/lib64",
                     mode) == "/usr/lib:/opt/cuda/lib:/opt/cuda/lib64");
}

TEST_CASE("state::expand-unterminated", "[environment]") {
    envvars::state env{};
    env.set("HOME", "/users/wombat");

    // an opening delimiter that is never closed: the text is dropped and the
    // scan must stop at the end of the input rather than read past it.
    REQUIRE(env.expand("${HOME", envvars::expand_delim::curly) == "");
    REQUIRE(env.expand("a/${HOME", envvars::expand_delim::curly) == "a/");
    REQUIRE(env.expand("${", envvars::expand_delim::curly) == "");
    REQUIRE(env.expand("${@HOME", envvars::expand_delim::view) == "");
    REQUIRE(env.expand("${@HOME}", envvars::expand_delim::view) == "");
    REQUIRE(env.expand("${@", envvars::expand_delim::view) == "");
    // a lone '$' or '}' is literal text
    REQUIRE(env.expand("$", envvars::expand_delim::curly) == "$");
    REQUIRE(env.expand("}", envvars::expand_delim::curly) == "}");
    REQUIRE(env.expand("$}", envvars::expand_delim::curly) == "$}");
}

TEST_CASE("apply_patches", "[envvars]") {
    using envvars::update_kind;
    envvars::state env{};
    env.set("ROOT", "/opt/app");
    env.set("PATH", "/usr/bin");
    auto scalar = [](const char* name, std::optional<std::string> value) {
        envvars::patch p;
        p.update_scalar(name, std::move(value));
        return p;
    };

    SECTION("in order, each patch with the environment before it") {
        auto first = scalar("A", "${@ROOT@}/a");
        auto second = scalar("B", "${@A@}/b");
        // a patch does not see the variables that it sets itself
        second.update_scalar("ROOT", "/other");
        second.update_scalar("C", "${@ROOT@}/c");
        const auto r = envvars::apply_patches(env, {first, second});
        REQUIRE(r.warnings.empty());
        REQUIRE(r.errors.empty());
        REQUIRE(env.get("A") == "/opt/app/a");
        REQUIRE(env.get("B") == "/opt/app/a/b");
        REQUIRE(env.get("ROOT") == "/other");
        REQUIRE(env.get("C") == "/opt/app/c");
    }
    SECTION(
        "the order of the variables of a patch does not change the result") {
        // the variables of a patch are in a hash table: with many of them,
        // some come after ROOT, and some before
        envvars::patch p;
        p.update_scalar("ROOT", "/other");
        for (int i = 0; i < 20; ++i) {
            p.update_scalar(fmt::format("C{}", i), "${@ROOT@}/c");
        }
        // the prefix paths come after the values
        p.update_prefix_path("LIB", {update_kind::append, {"${@ROOT@}/lib"}});
        REQUIRE(envvars::apply_patches(env, {p}).warnings.empty());
        for (int i = 0; i < 20; ++i) {
            REQUIRE(env.get(fmt::format("C{}", i)) == "/opt/app/c");
        }
        REQUIRE(env.get("LIB") == "/opt/app/lib");
    }
    SECTION("unset a value") {
        REQUIRE(envvars::apply_patches(env, {scalar("ROOT", std::nullopt)})
                    .warnings.empty());
        REQUIRE_FALSE(env.get("ROOT"));
    }
    SECTION("prefix paths") {
        envvars::patch p;
        p.update_prefix_path("PATH",
                             {update_kind::prepend, {"${@ROOT@}/bin", ""}});
        p.update_prefix_path("PATH", {update_kind::append, {"/usr/bin"}});
        p.update_prefix_path("NEW", {update_kind::append, {"${@ROOT@}/lib"}});
        p.update_prefix_path("GONE", {update_kind::unset, {}});
        env.set("GONE", "/x");
        // the current value is not expanded: only what the patch adds
        env.set("KEEP", "/k/${@ROOT@}");
        p.update_prefix_path("KEEP", {update_kind::append, {"/l"}});
        const auto r = envvars::apply_patches(env, {p});
        REQUIRE(r.warnings.empty());
        // empty and duplicate entries are removed, and the first is kept
        REQUIRE(env.get("PATH") == "/opt/app/bin:/usr/bin");
        REQUIRE(env.get("NEW") == "/opt/app/lib");
        REQUIRE_FALSE(env.get("GONE"));
        REQUIRE(env.get("KEEP") == "/k/${@ROOT@}:/l");
    }
    SECTION("a name that is not set") {
        auto p = scalar("A", "${@NONE@}/a:${@NONE@}");
        const auto r =
            envvars::apply_patches(env, {p, scalar("B", "${@NONE@}")});
        REQUIRE(env.get("A") == "/a:");
        REQUIRE(env.get("B") == "");
        // one warning for each name
        REQUIRE(r.warnings ==
                std::vector<std::string>{"the variable NONE is not set: it is "
                                         "replaced with an empty string"});
        REQUIRE(r.errors.empty());
    }
    SECTION("a name that is not valid") {
        auto p = scalar("A", "${@MY-ROOT@}/bin:${@MY-ROOT@}");
        p.update_prefix_path("PATH", {update_kind::prepend, {"${@@}/x"}});
        const auto r = envvars::apply_patches(env, {p});
        // the text is kept as it is
        REQUIRE(env.get("A") == "${@MY-ROOT@}/bin:${@MY-ROOT@}");
        REQUIRE(env.get("PATH") == "${@@}/x:/usr/bin");
        REQUIRE(r.warnings ==
                std::vector<std::string>{
                    "'MY-ROOT' in '${@MY-ROOT@}' is not a valid variable "
                    "name: the text is kept as it is",
                    "'' in '${@@}' is not a valid variable name: the text is "
                    "kept as it is"});
        REQUIRE(r.errors.empty());
    }
    SECTION("no closing @}") {
        auto p = scalar("A", "/a/${@ROOT@}/${@ROOT/b");
        const auto r = envvars::apply_patches(env, {p, scalar("B", "${@")});
        // the text from ${@ is dropped, and the patches are still applied
        REQUIRE(env.get("A") == "/a//opt/app/");
        REQUIRE(env.get("B") == "");
        REQUIRE(r.errors ==
                std::vector<std::string>{
                    "the value '/a/${@ROOT@}/${@ROOT/b' has '${@' with no "
                    "closing '@}': the text from '${@' to the end is dropped",
                    "the value '${@' has '${@' with no closing '@}': the text "
                    "from '${@' to the end is dropped"});
        REQUIRE(r.warnings.empty());
    }
}

TEST_CASE("xdg_dir", "[envvars]") {
    envvars::state E{};

    REQUIRE(envvars::xdg_dir(E, "XDG_CONFIG_HOME", ".config") == std::nullopt);

    E.set("HOME", "/home/alice");
    REQUIRE(envvars::xdg_dir(E, "XDG_CONFIG_HOME", ".config") ==
            "/home/alice/.config");
    REQUIRE(envvars::xdg_dir(E, "XDG_CACHE_HOME", ".cache") ==
            "/home/alice/.cache");

    E.set("XDG_CONFIG_HOME", "/config");
    REQUIRE(envvars::xdg_dir(E, "XDG_CONFIG_HOME", ".config") == "/config");
    REQUIRE(envvars::xdg_dir(E, "XDG_CACHE_HOME", ".cache") ==
            "/home/alice/.cache");

    // an empty variable is treated as unset, as the XDG specification requires
    E.set("XDG_CONFIG_HOME", "");
    REQUIRE(envvars::xdg_dir(E, "XDG_CONFIG_HOME", ".config") ==
            "/home/alice/.config");

    E.set("HOME", "");
    REQUIRE(envvars::xdg_dir(E, "XDG_CONFIG_HOME", ".config") == std::nullopt);
}
