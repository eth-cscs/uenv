# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

function setup() {
    # set the cluster name to be arapiles
    # this is required for tests to work when run on a vCluster
    # that sets this variable
    set -u
    # USER may be unset in privileged containers (e.g. GitHub Actions with --privileged)
    export USER="${USER:-$(whoami)}"
    export CLUSTER_NAME=arapiles

    #echo "BATS_LIB_PATH $BATS_LIB_PATH" 1>&3
    bats_load_library bats-support
    bats_load_library bats-assert
    load ./common

    export PATH="$UENV_BIN_PATH:$PATH"

    unset UENV_MOUNT_LIST

    # set up location for creation of working repos
    export TMP=$DATA/scratch
    rm -rf $TMP
    mkdir -p $TMP

    # force the system name to arapiles via a user config file.
    # a system config (e.g. /etc/uenv/config.toml on Alps) sets system_name and
    # takes priority over the CLUSTER_NAME environment variable, so tests point
    # XDG_CONFIG_HOME at a throwaway user config that wins over the system one.
    export XDG_CONFIG_HOME=$TMP/user-config
    mkdir -p $XDG_CONFIG_HOME/uenv
    cat > $XDG_CONFIG_HOME/uenv/config.toml <<EOF
system_name = 'arapiles'
EOF
    # the registry listings fetched by the tests are cached here, not in the
    # user's home
    export XDG_CACHE_HOME=$TMP/cache

    # remove the bash function uenv, if an older version of uenv is installed on
    # the system
    unset -f uenv
}

function teardown() {
    :
}

@test "noargs" {
    run uenv
    assert_output --partial "uenv version $(cat $SRC_PATH/VERSION)"
    assert_success
}

@test "--version" {
    run uenv --version
    assert_output "$(cat $SRC_PATH/VERSION)"
    assert_success
}

@test "config" {
    cat >> $XDG_CONFIG_HOME/uenv/config.toml <<EOF
default_registry = 'cscs'

[[registries]]
name = 'cscs'
url = 'https://jfrog.svc.cscs.ch/uenv'
namespace = 'production/deploy'

[[registries]]
name = 'local'
url = 'http://localhost:5000'

[label]
at = 'cluster'
EOF
    run uenv --no-color config
    assert_success
    assert_line "  system:      arapiles"
    assert_line "  registries:  cscs:https://jfrog.svc.cscs.ch/uenv production/deploy (default)"
    assert_line "               local:http://localhost:5000"
    assert_line "  label:       @cluster %uarch"
}

@test "user config that can't be examined is not fatal" {
    [ "$(id -u)" -ne 0 ] || skip "root ignores file permissions"

    local config_home=$TMP/noaccess
    mkdir -p $config_home/uenv
    echo "color = false" > $config_home/uenv/config.toml
    chmod 000 $config_home

    XDG_CONFIG_HOME=$config_home run uenv
    chmod 700 $config_home

    assert_success
    assert_output --partial "unable to examine"
    # the existing configuration must not have been replaced by the default
    assert_equal "$(cat $config_home/uenv/config.toml)" "color = false"
}

@test "malformed user config is reported, not fatal" {
    # a broken user config is a warning and uenv keeps working: a DEL where a
    # key is expected, a dotted key deeper than the parser's nesting limit, an
    # empty repositories array, and a non-ascii byte in a key position.
    local cfg=$XDG_CONFIG_HOME/uenv/config.toml

    printf '[\n\x7f' > $cfg
    run uenv
    assert_success
    assert_output --partial "config.toml"
    assert_output --partial "line 1"

    python3 -c "print('[' + '.'.join(['a']*100000) + ']\nx = 1')" > $cfg
    run uenv
    assert_success
    assert_output --partial "dotted key depth"

    printf 'system_name = "arapiles"\nrepositories = []\n' > $cfg
    run uenv
    assert_success
    refute_output --partial "config.toml"

    # a non-ascii byte in a key position
    printf '1\xc3\x81\t' > $cfg
    run uenv
    assert_success
    assert_output --partial "config.toml"
}

@test "licenses prints the licence and the third-party notices" {
    run uenv licenses
    assert_success
    diff <(uenv licenses) <(cat $SRC_PATH/LICENSE $SRC_PATH/THIRD-PARTY-NOTICES)
}

@test "licenses --summary lists the components of this build" {
    local backend
    backend=$(jq -r '.[] | select(.name == "mount_backend") | .value' \
        $BUILD_PATH/meson-info/intro-buildoptions.json)

    run uenv licenses --summary
    assert_success
    assert_line --regexp '^uenv +[0-9][^ ]* +BSD-3-Clause$'
    assert_line --regexp '^OpenSSL +3\.[0-9.]+ +Apache-2\.0$'
    if [[ $backend == fuse ]]; then
        assert_line --regexp '^squashfuse +[0-9.]+ +BSD-2-Clause$'
        assert_line --regexp '^zstd '
    else
        refute_line --regexp '^squashfuse '
        refute_line --regexp '^zstd '
    fi
}
