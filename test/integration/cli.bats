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

@test "repo create" {
    RP=$(mktemp -d $TMP/create-XXXXXX)
    rmdir $RP
    run uenv repo create $RP
    assert_success
    assert_output --partial "the repository $RP has been created"
    assert [ -e $RP/v2/index.db ]
    run uenv repo status $RP
    assert_line --index 0 "cli:$RP is readwrite"

    # create a repo in the same location: this is an error
    run uenv repo create $RP
    assert_failure
    assert_line --partial "unable to create repository"

    RP=$TMP/ro
    mkdir --mode=-w $RP
    run uenv repo create $RP/test
    assert_failure
    assert_line --partial "error: unable to create repository"
    if [ "$(id -u)" -ne 0 ]; then
        assert_line --partial "Permission denied"
    fi
}

@test "repo status" {
    local RP=$TMP/apptool
    uenv repo create $RP > /dev/null

    # using --repo flag to uenv: name is derived from the path basename
    run uenv --repo=$RP repo status
    assert_success
    assert_line --index 0 "apptool:$RP is readwrite"

    # as a positional argument to the repo status command itself
    run uenv repo status $RP
    assert_success
    assert_line --index 0 "cli:$RP is readwrite"

    # no error for a path that does not exist
    run uenv repo status /wombat
    assert_success
    assert_line --index 0 "cli:/wombat is not a repository"

    # a repository of uenv 10
    run uenv repo status $REPOS/apptool
    assert_success
    assert_line --index 0 "cli:$REPOS/apptool is out of date"

    # a --repo flag that can't be parsed is reported with the reason
    run uenv --repo='a=b=c' repo status
    assert_failure
    assert_output --partial "invalid --repo argument: expected a path"

    run uenv repo status --json $RP
    assert_success
    [ "$(echo "$output" | jq -r '.repos[0].status')" = readwrite ]
    [ "$(echo "$output" | jq -r '.repos[0].name')" = cli ]
    [ "$(echo "$output" | jq -c '.repos[0].updates')" = '[]' ]

    if [ "$(id -u)" -ne 0 ]; then
        chmod -w $RP
        run uenv repo status $RP
        chmod +w $RP
        assert_success
        assert_line --index 0 "cli:$RP is readonly"

        chmod -w $RP
        run uenv repo update $RP
        chmod +w $RP
        assert_failure
        assert_output --partial "is read only"
    fi
}

@test "repo update deletes unused files" {
    local RP=$TMP/prune
    uenv repo create $RP > /dev/null
    # a blob that no image uses, and a download that did not complete
    local blob=$RP/v2/blobs/sha256/$(printf 'a%.0s' {1..64})
    head -c 5000 /dev/zero > $blob
    mkdir -p $RP/v2/tmp
    touch $RP/v2/tmp/x.part

    # new files are kept: an add or a pull can be writing them
    run uenv repo status $RP
    assert_success
    assert_output --partial "has 2 unused files that changed in the last 24 hours"
    run uenv repo update $RP
    assert_success
    assert_output --partial "kept 2 unused files"
    [ -e $blob ]
    [ -e $RP/v2/tmp/x.part ]

    # files that did not change in the last 24 hours are deleted
    touch -d '2 days ago' $blob
    run uenv repo status --json $RP
    [ "$(echo "$output" | jq -c '.repos[0].updates')" = '["prune"]' ]
    [ "$(echo "$output" | jq -c '.repos[0].prune')" = '{"bytes":5000,"files":1,"recent":1}' ]
    run uenv repo update $RP
    assert_success
    assert_output --partial "deleted 1 unused files"
    [ ! -e $blob ]
    [ -e $RP/v2/tmp/x.part ]

    # --force also deletes the new files
    run uenv repo update --force $RP
    assert_success
    assert_output --partial "deleted 1 unused files"
    [ ! -e $RP/v2/tmp/x.part ]

    run uenv repo update /wombat
    assert_failure
    assert_output --partial "there is no repository at /wombat"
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
