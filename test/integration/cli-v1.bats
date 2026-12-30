# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

# The tests of the uenv 10 commands that are not built yet. meson does not run
# this file. The PR that writes a group of commands again moves its tests to
# cli.bats, ported to the new commands, or removes them with a reason.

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

@test "status" {
    export RP=$REPOS/apptool

    run uenv --repo=$RP status
    assert_success
    assert_line --index 0 "there is no uenv loaded"

    run uenv --repo=$RP status --format=short
    assert_success
    run uenv --repo=$RP status --format=views
    assert_success

    run uenv --repo=$RP status --error-if-unset
    assert_failure
}

@test "run" {
    export CLUSTER_NAME=arapiles

    #
    # check that run looks up images in the repo and mounts at the correct location
    #
    run uenv -v --repo=$REPOS/apptool run tool -- findmnt /user-tools
    assert_success
    assert_output --regexp "meta"

    run uenv --repo=$REPOS/apptool run app/42.0:v1 -- ls /user-environment
    assert_success
    assert_output --regexp "meta"

    #
    # check --view and @system
    #
    run uenv --repo=$REPOS/apptool run --view=tool tool@$CLUSTER_NAME -- tool
    assert_success
    assert_output "hello tool"

    run uenv --repo=$REPOS/apptool run --view=app app/42.0:v1 -- app
    assert_success
    assert_output "hello app"

    # the tool view in the tool environment:
    # - sets TOOLVAR=SET
    # - unsets TOOLCONFLICT
    # check that this is the case
    export TOOLCONFLICT="yes"
    unset TOOLVAR
    run uenv --repo=$REPOS/apptool run --view=tool tool -- printenv
    assert_success
    assert_line "TOOLVAR=SET"
    refute_line "TOOLCONFLICT=yes"
    unset TOOLCONFLICT

    # the tool uenv provides a default-view called defaultwombat
    # - sets WOMBAT=soup
    # check that this is the case
    unset WOMBAT
    run uenv --repo=$REPOS/apptool run tool -- bash -c 'echo WOMBAT=$WOMBAT'
    assert_success
    assert_line "WOMBAT=soup"

    # verify that disabling default views works
    export WOMBAT=sleepy
    run uenv --repo=$REPOS/apptool run --no-default-view tool -- bash -c 'echo WOMBAT=$WOMBAT'
    assert_success
    assert_line "WOMBAT=sleepy"

    #
    # check --view works when reading meta data from inside a standalone sqfs file
    #

    run uenv --repo=$REPOS/apptool run --view=tool $SQFS_LIB/apptool/standalone/tool.squashfs -- tool
    assert_success
    assert_output "hello tool"

    #
    # check --view works when the view has a different name to the uenv
    #

    run uenv --repo=$REPOS/apptool run --view=wombat tool -- printenv WOMBAT
    assert_success
    assert_output "soup for $USER"

    #
    # check that relative paths can be used for squashfs images
    #

    relativepath=./$(realpath -s --relative-to=$PWD $SQFS_LIB/apptool/standalone/tool.squashfs)
    run uenv --repo=$REPOS/apptool run --view=tool $relativepath -- tool
    assert_success
    assert_output "hello tool"
}

@test "run mounts on the path that was given" {
    mkdir -p $TMP/real/mnt
    ln -s real $TMP/link
    ln -s real/mnt $TMP/mnt-link

    # a symlink on the way is kept, and a trailing separator is dropped, in
    # every variable that has the mount point
    run uenv --repo=$REPOS/apptool run --view=tool tool:$TMP/link/mnt/ -- \
        sh -c 'echo "$UENV_MOUNT_LIST"; echo "$UENV_VIEW"; ls '$TMP/real/mnt
    assert_success
    assert_line --index 0 --regexp "squashfs:$TMP/link/mnt\$"
    assert_line --index 1 --regexp "^$TMP/link/mnt:tool:"
    assert_line "meta"

    # a mount point that is a symlink is refused
    run uenv --repo=$REPOS/apptool run tool:$TMP/mnt-link -- true
    assert_failure
    assert_output --partial "the mount point $TMP/mnt-link is a symlink"

    # one directory written in two ways is one mount point
    run uenv --repo=$REPOS/apptool run tool:$TMP/link/mnt,app/42.0:v1:$TMP/real/mnt -- true
    assert_failure
    assert_output --partial "more than one image mounted at the mount point"
}

# uenv run writes the images and mount points in UENV_MOUNT_LIST, without
# escaping. A path that the parser would not read back as the same path is
# refused, also when it was not typed: a relative path is made absolute, and
# squashfs-mount follows a symlink.
@test "run refuses an image path that a mount list can not hold" {
    tool=$SQFS_LIB/apptool/standalone/tool.squashfs

    # a relative path, in a directory with a ','
    mkdir -p "$TMP/a,b"
    cp $tool "$TMP/a,b/tool.squashfs"
    cd "$TMP/a,b"
    run uenv --repo=$REPOS/apptool run ./tool.squashfs -- echo "command ran"
    assert_failure
    assert_output --partial "can not be written in a mount list: unexpected symbol ','"
    refute_output --partial "command ran"
    cd -

    # a symlink to a path with a ':' and a ','
    dir="$TMP/d/app.squashfs:/user-environment,."
    mkdir -p "$dir"
    cp $tool "$dir/tool.squashfs"
    ln -s "$dir/tool.squashfs" $TMP/link.squashfs
    run uenv --repo=$REPOS/apptool run $TMP/link.squashfs -- echo "command ran"
    assert_failure
    assert_output --partial "can not be written in a mount list"
    refute_output --partial "command ran"
}

@test "start" {
    UENV_REPO_PATH=$REPOS/apptool
    export CLUSTER_NAME=arapiles

    # set UENV_BATS_SKIP_START to skip the start tests.
    # used when running tests in a no-tty env (e.g. in GitHub action runner).
    [[ -n "${UENV_BATS_SKIP_START-}" ]] && skip

    #
    # check that run looks up images in the repo and mounts at the correct location
    #
    run uenv --repo=$REPOS/apptool start tool <<EOF
echo 'hello world'
exit
EOF
    assert_failure
    assert_output --partial "must be run in an interactive shell"

    run uenv --repo=$REPOS/apptool start --ignore-tty tool <<EOF
echo 'hello world'
exit
EOF
    assert_success

    #
    # check that attempting to call 'uenv run' in an already running session produces
    # a user-friendly error message.
    #
    run uenv --repo=$REPOS/apptool start --ignore-tty tool <<EOF
uenv run tool -- echo "hi"
exit
EOF
    assert_failure
    assert_output --partial "a uenv session is already running"

    run uenv --repo=$REPOS/apptool start --ignore-tty tool <<EOF
uenv start --ignore-tty tool
exit
EOF
    assert_failure
    assert_output --partial "a uenv session is already running"
}

@test "multi repo run" {
    RP1=$(mktemp -d $TMP/repo1-XXXXXX)
    RP2=$(mktemp -d $TMP/repo2-XXXXXX)
    run uenv repo create $RP1
    assert_success
    run uenv repo create $RP2
    assert_success

    # put app42 in repo1 and app43 in repo2, both registered as app/1.0:v1
    run uenv --repo=first=$RP1 image add app/1.0:v1@$CLUSTER_NAME%zen3 $SQFS_LIB/apptool/standalone/app42.squashfs
    assert_success
    run uenv --repo=second=$RP2 image add app/1.0:v1@$CLUSTER_NAME%zen3 $SQFS_LIB/apptool/standalone/app43.squashfs
    assert_success

    # repo1 has higher priority: app --version should print 42.0
    run uenv --repo=first=$RP1,second=$RP2 run --view=app app -- app --version
    assert_success
    assert_output "42.0"

    # with reversed priority repo2 wins: app --version should print 43.0
    run uenv --repo=second=$RP2,first=$RP1 run --view=app app -- app --version
    assert_success
    assert_output "43.0"

    # with only repo2 the match comes from there: app --version should print 43.0
    run uenv --repo=second=$RP2 run --view=app app -- app --version
    assert_success
    assert_output "43.0"
}

@test "registry credentials without a username" {
    # the username that a token is paired with comes from --username, else
    # $USER: with neither, uenv has to say so instead of guessing.
    #
    # append to the config written by setup(), which sets system_name. the
    # listing service is pointed at a closed local port so that the cases which
    # get *past* credential resolution fail immediately, without a network call.
    cat >> $XDG_CONFIG_HOME/uenv/config.toml <<EOF
[registry]
url = 'https://registry.example.com/uenv'
default_namespace = 'deploy'
listing_url = 'http://127.0.0.1:1/list'
EOF

    printf 'tok\n' > $TMP/tok
    chmod 600 $TMP/tok
    local dst=deploy::app/1.0:v1@arapiles%zen3

    # credentials are resolved before the registry is contacted and before the
    # source squashfs is read, so neither has to exist for this test.
    run env -u USER -u LOGNAME uenv image push --token=$TMP/tok x.squashfs $dst
    assert_failure
    assert_output --partial "--username"

    # with --username the same command gets as far as the listing service
    run env -u USER -u LOGNAME uenv image push --token=$TMP/tok --username=bob \
        x.squashfs $dst
    assert_failure
    refute_output --partial "--username"
    assert_output --partial "unable to get a listing of the uenv: "

    # ... and $USER is used when the flag is absent (note that env requires its
    # options before any NAME=VALUE assignment)
    run env -u LOGNAME USER=bob uenv image push --token=$TMP/tok x.squashfs $dst
    assert_failure
    refute_output --partial "--username"
    assert_output --partial "unable to get a listing"
}

@test "build recipe that can't be examined is not fatal" {
    [ "$(id -u)" -ne 0 ] || skip "root ignores file permissions"

    local noaccess=$TMP/noaccess
    mkdir -p $noaccess/recipe
    chmod 000 $noaccess

    run uenv build $noaccess/recipe app/1.0@arapiles%zen3
    chmod 700 $noaccess

    assert_failure 1
    # the reason is reported: the recipe is not "not a directory"
    assert_output --partial "can't be accessed: Permission denied"
    refute_output --partial "not a directory"
}

@test "unusable temporary directory is not fatal" {
    local recipe=$TMP/recipe
    mkdir -p $recipe
    touch $recipe/compilers.yaml $recipe/config.yaml $recipe/environments.yaml

    TMPDIR=/nonexistent run uenv build $recipe app/1.0@arapiles%zen3

    assert_failure 1
    assert_output --partial "unable to find a temporary directory"
}
