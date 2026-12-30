# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

function setup() {
    # set the cluster name to be arapiles
    # this is required for tests to work when run on a vCluster
    # that sets this variable
    set -u
    export CLUSTER_NAME=arapiles

    #echo "BATS_LIB_PATH $BATS_LIB_PATH" 1>&3
    bats_load_library bats-support
    bats_load_library bats-assert
    load ./common

    export PATH="$UENV_BIN_PATH:$PATH"

    unset UENV_MOUNT_LIST

    # set up location for creation of working repos
    export TMP=$DATA/scratch
    reset_scratch_dir $TMP
}

function teardown() {
    # the root-owned fixtures live in a root-owned mode-700 directory, so
    # setup()'s rm -rf cannot clear them if a test failed before its own
    # cleanup ran.
    if [ -d "${TMP:-}/rootonly" ] && sudo -n true 2>/dev/null; then
        sudo -n rm -rf "$TMP/rootonly"
    fi
}

@test "noargs" {
    run squashfs-mount
    assert_output --partial "no command given"
    assert_failure
}

@test "--version" {
    run squashfs-mount --version
    assert_output "$(cat $SRC_PATH/VERSION)"
    assert_success
}

@test "noop" {
    # check that no namespace is unshared, when nothing is mounted
    original_mnt=$(readlink /proc/$$/ns/mnt)
    run bash -c $(which squashfs-mount)' -- readlink /proc/$$/ns/mnt'
    assert_output --partial "${original_mnt}"
}

@test "squashfs-mount drops back to the calling user (not root), nothing mounted" {
    # only meaningful for the setuid (kernel squashfs) build: the fuse build
    # is never installed setuid and refuses to run if it is.
    squashfs_mount_bin=$(command -v squashfs-mount)
    if [[ ! -u "$squashfs_mount_bin" ]]; then
        skip "squashfs-mount is not installed setuid"
    fi

    my_uid=$(id -u)
    run bash -c "$squashfs_mount_bin"' -- sh -c "id -u; id -ru"'
    assert_success
    assert_output "$my_uid
$my_uid"
}

@test "squashfs-mount sets NoNewPrivs before exec, nothing mounted" {
    squashfs_mount_bin=$(command -v squashfs-mount)
    if [[ ! -u "$squashfs_mount_bin" ]]; then
        skip "squashfs-mount is not installed setuid"
    fi

    run bash -c "$squashfs_mount_bin"' -- grep NoNewPrivs /proc/self/status'
    assert_success
    assert_line --regexp '^NoNewPrivs:[[:space:]]+1$'
}

@test "squashfs-mount drops back to the calling user (not root), after mounting" {
    squashfs_mount_bin=$(command -v squashfs-mount)
    if [[ ! -u "$squashfs_mount_bin" ]]; then
        skip "squashfs-mount is not installed setuid"
    fi

    my_uid=$(id -u)
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    run squashfs-mount --sqfs=$SQFS_PATH/app42.squashfs:/user-environment -- sh -c "id -u; id -ru"
    assert_success
    assert_output "$my_uid
$my_uid"
}

@test "squashfs-mount sets NoNewPrivs before exec, after mounting" {
    squashfs_mount_bin=$(command -v squashfs-mount)
    if [[ ! -u "$squashfs_mount_bin" ]]; then
        skip "squashfs-mount is not installed setuid"
    fi

    SQFS_PATH=$SQFS_LIB/apptool/standalone
    run squashfs-mount --sqfs=$SQFS_PATH/app42.squashfs:/user-environment -- grep NoNewPrivs /proc/self/status
    assert_success
    assert_line --regexp '^NoNewPrivs:[[:space:]]+1$'
}

@test "fwd_env_ld_library_path" {
    # check forwarding for LD_LIBRARY_PATH
    run bash -c 'SQFSMNT_FWD_LD_LIBRARY_PATH=foo squashfs-mount -- sh -c "env | grep ^LD_LIBRARY_PATH="'
    assert_output "LD_LIBRARY_PATH=foo"
}

@test "fwd_non_posix_envvars" {
    # check that exported bash functions (which have non-posix names) are forwarded correctly
    hello() { echo "hello world $1"; }
    export -f hello
    run squashfs-mount -- bash -c 'hello hpc'
    assert_output "hello world hpc"

    # check that non-posix names are forwarded
    run env 'SCRATCH.OLD=/capstor/scratch/robert' squashfs-mount -- printenv 'SCRATCH.OLD'
    assert_output "/capstor/scratch/robert"
}

@test "mount_single_image" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    run squashfs-mount --sqfs=$SQFS_PATH/app42.squashfs:/user-environment -- /user-environment/env/app/bin/app
    assert_output "hello app"
    assert_success
}

@test "mount_two_images" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    SQFS_MOUNTS=$SQFS_PATH/app42.squashfs:/user-environment,$SQFS_PATH/tool.squashfs:/user-tools
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- /user-environment/env/app/bin/app
    assert_output "hello app"
    assert_success

    run squashfs-mount --sqfs=$SQFS_MOUNTS -- /user-tools/env/tool/bin/tool
    assert_output "hello tool"
    assert_success

    run squashfs-mount --sqfs=$SQFS_MOUNTS -- findmnt --noheadings /user-environment
    assert_line --regexp "(/user-environment.*squashfs.*[, ]ro,.*nosuid|/user-environment[[:space:]]+/dev/fuse[[:space:]]+fuse[[:space:]]+ro,nosuid.*)"
    assert_success
}

# images that share a mount point are stacked with a read-only overlayfs
@test "shared mount point is an overlay" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    SQFS_MOUNTS=$SQFS_PATH/app42.squashfs:/user-environment,$SQFS_PATH/tool.squashfs:/user-environment

    # the files of both images are visible
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- /user-environment/env/app/bin/app
    assert_output "hello app"
    assert_success
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- /user-environment/env/tool/bin/tool
    assert_output "hello tool"
    assert_success
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- ls /user-environment/modules
    assert_line "app"
    assert_line "tool"
    assert_success

    # one read-only overlay, and nothing left of the staging tmpfs or layers
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- findmnt --noheadings --raw --output TARGET,FSTYPE,OPTIONS
    assert_line --regexp "^/user-environment overlay ro,nosuid,nodev"
    refute_line --regexp "^/user-environment(/[^ ]+)? (tmpfs|squashfs|fuse)"
    assert_success

    # the mount list records every image
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- bash -c 'echo $UENV_MOUNT_LIST'
    assert_output "$SQFS_PATH/app42.squashfs:/user-environment,$SQFS_PATH/tool.squashfs:/user-environment"
    assert_success
}

# the image given last is on top
@test "shared mount point precedence" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    APP=$SQFS_PATH/app42.squashfs
    TOOL=$SQFS_PATH/tool.squashfs

    run squashfs-mount --sqfs=$APP:/user-environment,$TOOL:/user-environment -- cat /user-environment/meta/env.json
    assert_output --partial "A tool uenv for testing"
    assert_success

    run squashfs-mount --sqfs=$TOOL:/user-environment,$APP:/user-environment -- cat /user-environment/meta/env.json
    assert_output --partial "A simple app uenv for testing"
    assert_success
}

# an image can be mounted inside an overlay, and more than two can be stacked.
# tool.squashfs at /user-environment/meta puts its own meta/ at meta/meta.
@test "shared mount point with nested mount" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    APP42=$SQFS_PATH/app42.squashfs
    APP43=$SQFS_PATH/app43.squashfs
    TOOL=$SQFS_PATH/tool.squashfs

    run squashfs-mount --sqfs=$TOOL:/user-environment/meta,$APP42:/user-environment,$APP43:/user-environment,$TOOL:/user-environment -- ls /user-environment/modules/app /user-environment/meta/meta/extra
    assert_line "42.0"
    assert_line "43.0"
    assert_line "readme.txt"
    assert_success
}

# UENV_MOUNT_LIST is parsed again by the Slurm plugin and by nested commands:
# it gives the same mounts, and the same list
@test "UENV_MOUNT_LIST gives the same mounts again" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    APP42=$SQFS_PATH/app42.squashfs
    APP43=$SQFS_PATH/app43.squashfs
    TOOL=$SQFS_PATH/tool.squashfs
    ln -s $TOOL $TMP/link.squashfs
    SQFS_MOUNTS=$TMP/link.squashfs:/user-tools,$APP43:/user-environment,$TOOL:/user-environment/meta,$APP42:/user-tools,$TOOL:/user-environment
    show='echo $UENV_MOUNT_LIST; findmnt -rn -o TARGET,FSTYPE | grep "^/user-" | sort; ls /user-environment/modules/* /user-tools/modules/* /user-environment/meta'

    run squashfs-mount --sqfs=$SQFS_MOUNTS -- bash -c "$show"
    assert_success
    first="$output"
    list="${lines[0]}"
    # the symlink is resolved
    assert_equal "$list" "$APP43:/user-environment,$TOOL:/user-environment,$TOOL:/user-environment/meta,$TOOL:/user-tools,$APP42:/user-tools"

    run squashfs-mount --sqfs=$list -- bash -c "$show"
    assert_success
    assert_equal "$output" "$first"
}

# A path that can not be written in UENV_MOUNT_LIST would be read back as other
# mounts. Here, the path that the symlink leads to would be read as two images.
@test "an image with a path that a mount list can not hold is refused" {
    TOOL=$SQFS_LIB/apptool/standalone/tool.squashfs
    dir="$TMP/d/app.squashfs:/user-environment,."
    mkdir -p "$dir"
    cp $TOOL "$dir/b.squashfs"
    cp $TOOL "$TMP/d/app.squashfs"
    ln -s "$dir/b.squashfs" $TMP/link.squashfs

    run squashfs-mount --sqfs=$TMP/link.squashfs:/user-environment -- echo "command ran"
    assert_failure
    assert_output --partial "can not be written in a mount list"
    refute_output --partial "command ran"
}

# two mount points, each with its own overlay
@test "two shared mount points" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    APP42=$SQFS_PATH/app42.squashfs
    APP43=$SQFS_PATH/app43.squashfs
    TOOL=$SQFS_PATH/tool.squashfs
    SQFS_MOUNTS=$APP42:/user-environment,$TOOL:/user-environment,$TOOL:/user-tools,$APP43:/user-tools

    # each overlay has the files of its own two images
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- ls /user-environment/modules/app /user-tools/modules/app
    assert_line "42.0"
    assert_line "43.0"
    assert_success
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- ls /user-environment/modules /user-tools/modules
    assert_line "tool"
    assert_success

    # the image given last is on top, per mount point
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- cat /user-environment/meta/env.json
    assert_output --partial "A tool uenv for testing"
    assert_success
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- cat /user-tools/meta/env.json
    assert_output --partial "A simple app uenv for testing"
    assert_success

    # two read-only overlays, and nothing left of either staging tmpfs
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- findmnt --noheadings --raw --output TARGET,FSTYPE,OPTIONS
    assert_line --regexp "^/user-environment overlay ro,nosuid,nodev"
    assert_line --regexp "^/user-tools overlay ro,nosuid,nodev"
    refute_line --regexp "^/user-(environment|tools)(/[^ ]+)? (tmpfs|squashfs|fuse)"
    assert_success
}

# the calling user can own the mount point: the layers are staged on it
@test "shared mount point owned by the user" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/stack
    SQFS_MOUNTS=$SQFS_PATH/app42.squashfs:$TMP/stack,$SQFS_PATH/tool.squashfs:$TMP/stack

    run squashfs-mount --sqfs=$SQFS_MOUNTS -- sh -c "ls $TMP/stack/modules && grep -c ' $TMP/stack' /proc/self/mountinfo"
    assert_success
    assert_output "app
tool
1"
    # nothing is written to the directory itself
    run ls -A $TMP/stack
    assert_output ""
}

# the largest stack that can be requested
@test "shared mount point with 100 images" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    list=$(printf "$SQFS_PATH/tool.squashfs:/user-environment,%.0s" $(seq 99))

    run squashfs-mount --sqfs=$list$SQFS_PATH/app42.squashfs:/user-environment -- ls /user-environment/modules
    assert_output "app
tool"
    assert_success
}

# a layer that can not be mounted is an error that names the image and the
# mount point, and the command is not run
@test "shared mount point with a corrupt image" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    head -c 4 $SQFS_PATH/tool.squashfs > $TMP/corrupt.squashfs
    head -c 8192 /dev/zero >> $TMP/corrupt.squashfs

    run squashfs-mount --sqfs=$SQFS_PATH/app42.squashfs:/user-environment,$TMP/corrupt.squashfs:/user-environment -- echo "command ran"
    assert_failure
    assert_output --partial "$TMP/corrupt.squashfs at /user-environment"
    refute_output --partial "command ran"
}

#
# what an image in a stack takes away from the images below it
#
# The images are created with the test data (setup_layers in
# test/setup/setup_repos.bash). base.squashfs is at the bottom of every stack.
# The tests are the same for both backends, which have to agree.
#

# A character device with the device number 0:0 deletes its name: a file, a
# file in a directory, and a directory with what is in it.
@test "shared mount point: an image deletes names of the images below it" {
    LAYERS=$SQFS_LIB/layers
    mkdir -p $TMP/stack
    SQFS_MOUNTS=$LAYERS/base.squashfs:$TMP/stack,$LAYERS/delete.squashfs:$TMP/stack

    run squashfs-mount --sqfs=$SQFS_MOUNTS -- sh -c "cd $TMP/stack && find . -mindepth 1 | LC_ALL=C sort"
    assert_success
    assert_output "./added
./dir
./dir/keep
./keep
./replaced
./replaced/old"

    # a deleted name is not found by a lookup either
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- sh -c \
        "cd $TMP/stack && ls -d gone dir/gone removed removed/file; cat keep dir/keep added"
    assert_success
    refute_line --regexp "^(gone|dir/gone|removed|removed/file)$"
    assert_line --index 4 "base"
    assert_line --index 5 "base"
    assert_line --index 6 "delete"
}

# a name that one image deletes can be in an image above that one
@test "shared mount point: a deleted name can be added again" {
    LAYERS=$SQFS_LIB/layers
    mkdir -p $TMP/stack
    SQFS_MOUNTS=$LAYERS/base.squashfs:$TMP/stack,$LAYERS/delete.squashfs:$TMP/stack,$LAYERS/restore.squashfs:$TMP/stack

    run squashfs-mount --sqfs=$SQFS_MOUNTS -- sh -c "cd $TMP/stack && find . -mindepth 1 | LC_ALL=C sort && cat gone"
    assert_success
    assert_output "./added
./dir
./dir/keep
./gone
./keep
./removed
./removed/again
./replaced
./replaced/old
restore"
}

# The attribute user.overlay.opaque=y on a directory: the directory has what
# is in this image, and nothing of the images below it.
@test "shared mount point: an image replaces a directory of the images below it" {
    LAYERS=$SQFS_LIB/layers
    mkdir -p $TMP/stack
    SQFS_MOUNTS=$LAYERS/base.squashfs:$TMP/stack,$LAYERS/opaque.squashfs:$TMP/stack

    run squashfs-mount --sqfs=$SQFS_MOUNTS -- sh -c \
        "cd $TMP/stack && ls replaced && cat replaced/new keep && ls replaced/old"
    assert_failure
    assert_line --index 0 "new"
    assert_line --index 1 "opaque"
    assert_line --index 2 "base"
    assert_line --index 3 --partial "No such file or directory"

    # under the image that replaces the directory, it changes nothing
    SQFS_MOUNTS=$LAYERS/opaque.squashfs:$TMP/stack,$LAYERS/base.squashfs:$TMP/stack
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- ls $TMP/stack/replaced
    assert_success
    assert_output "new
old"
}

# The attributes that overlayfs reads by default are in the trusted namespace,
# which only the kernel backend, mounting as root, would be able to read.
@test "shared mount point: attributes in the trusted namespace have no effect" {
    LAYERS=$SQFS_LIB/layers
    mkdir -p $TMP/stack
    SQFS_MOUNTS=$LAYERS/base.squashfs:$TMP/stack,$LAYERS/opaque-trusted.squashfs:$TMP/stack

    run squashfs-mount --sqfs=$SQFS_MOUNTS -- ls $TMP/stack/replaced
    assert_success
    assert_output "new
old"
}

# An image can have the attributes with which overlayfs marks a renamed
# directory, and a file that has its content in the image below. Neither is
# followed: the directory does not show what is at the old name, and the file
# does not have the content of the file below it.
@test "shared mount point does not follow overlayfs redirects and metacopy" {
    LAYERS=$SQFS_LIB/layers
    mkdir -p $TMP/stack

    # moved is marked as renamed from replaced, which has the file old
    SQFS_MOUNTS=$LAYERS/base.squashfs:$TMP/stack,$LAYERS/redirect.squashfs:$TMP/stack
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- sh -c "cd $TMP/stack && ls moved; cat keep"
    assert_success
    refute_output --partial "old"
    assert_line "base"

    # keep is marked as having the content of keep in base
    SQFS_MOUNTS=$LAYERS/base.squashfs:$TMP/stack,$LAYERS/metacopy.squashfs:$TMP/stack
    run squashfs-mount --sqfs=$SQFS_MOUNTS -- sh -c "cd $TMP/stack && cat keep; cat dir/keep"
    assert_success
    assert_equal "$(grep -c base <<< "$output")" 1
}

# The modes of the files in an image apply in a stack. The user who built the
# image can read the files that only their owner can read.
@test "shared mount point with files that only the owner can read" {
    command -v mksquashfs > /dev/null || skip "mksquashfs is not available"
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/tree/private
    echo "file content" > $TMP/tree/file
    echo "private content" > $TMP/tree/private/file
    printf '#!/bin/sh\necho "script ran"\n' > $TMP/tree/script
    chmod 600 $TMP/tree/file
    chmod 700 $TMP/tree/private $TMP/tree/script
    mksquashfs $TMP/tree $TMP/private.squashfs -quiet -no-progress > /dev/null

    run squashfs-mount --sqfs=$SQFS_PATH/tool.squashfs:/user-environment,$TMP/private.squashfs:/user-environment -- \
        sh -c "cat /user-environment/file /user-environment/private/file && /user-environment/script"
    assert_output "file content
private content
script ran"
    assert_success
}

@test "the mounts survive a signal that the command handles" {
    # a signal to the process group also reaches the squashfuse daemons of the
    # fuse backend. If one ends them, the command gets "Transport endpoint is not
    # connected" for every file that is not in the page cache.
    lib=$SQFS_LIB/apptool/standalone
    single=$lib/tool.squashfs:/user-environment
    stack=$lib/app42.squashfs:/user-environment,$single
    for mounts in $single $stack; do
        for signal in TERM HUP INT QUIT USR1 USR2 ALRM; do
            # setsid: a process group with only this command in it
            run setsid --wait squashfs-mount --sqfs=$mounts -- bash -c "
                trap 'echo got $signal' $signal
                kill -$signal 0
                sleep 0.2
                cat /user-environment/meta/env.json > /dev/null && echo alive"
            assert_success
            assert_output --partial "got $signal"
            assert_output --partial "alive"
        done
    done
}

@test "the squashfuse daemons end with the command" {
    require_fuse_backend
    lib=$SQFS_LIB/apptool/standalone
    stack=$lib/app42.squashfs:/user-environment,$lib/tool.squashfs:/user-environment
    run squashfs-mount --sqfs=$stack -- bash -c 'pgrep -P $$ -x squashfs-mount'
    assert_success
    [ "${#lines[@]}" -eq 2 ]
    for pid in "${lines[@]}"; do
        for _ in $(seq 50); do
            # an orphan that has ended can stay as a zombie in a container
            state=$(ps -o stat= -p $pid) || break
            [[ "$state" != Z* ]] || break
            sleep 0.1
        done
        [[ -z "$state" || "$state" == Z* ]]
    done
}

@test "the squashfuse daemons hold only their image and the fuse device" {
    # A daemon inherits every descriptor of the process that forks it: the
    # caller's, the other images, and those of the staging area of a stack.
    # Inside the namespace the command has no capability over the daemons, so
    # they are examined from here while the command waits.
    require_fuse_backend
    lib=$(realpath $SQFS_LIB/apptool/standalone)
    stack=$lib/app42.squashfs:/user-environment,$lib/tool.squashfs:/user-environment
    mkfifo $TMP/go
    squashfs-mount --sqfs=$stack -- bash -c "echo \$\$ > $TMP/pid; read < $TMP/go" 3>&- &
    for _ in $(seq 50); do
        [ -s $TMP/pid ] && break
        sleep 0.1
    done
    daemons=$(pgrep -P $(cat $TMP/pid) -x squashfs-mount)

    unexpected=""
    for pid in $daemons; do
        images=0
        for link in /proc/$pid/fd/*; do
            fd=${link##*/}
            target=$(readlink $link)
            case "$target" in
            /dev/null | /dev/fuse) ;;
            $lib/app42.squashfs | $lib/tool.squashfs) images=$((images + 1)) ;;
            *)
                # a daemon of the command keeps its stderr
                [ "$fd" = 2 ] || unexpected+="$pid:$fd -> $target "
                ;;
            esac
        done
        [ "$images" = 1 ] || unexpected+="$pid: $images images "
    done
    echo > $TMP/go
    wait

    [ "$(echo $daemons | wc -w)" -eq 2 ]
    [ -z "$unexpected" ] || {
        echo "unexpected descriptors: $unexpected"
        false
    }
}

# verify that mounting an image inside another works
@test "more than 100 mounts are refused" {
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs
    list=$(printf "$SQFS:/user-environment/%d," $(seq 101))

    run squashfs-mount --sqfs=$list -- true
    assert_failure
    assert_output --partial "101 mounts were requested: the maximum is 100"
}

@test "an error is reported with exit 1 when stderr is closed" {
    # Every write to a closed stderr fails: for the setuid build, glibc points
    # descriptor 2 at /dev/null, opened for reading only. The error must still
    # end squashfs-mount with exit 1, not abort it (exit 134).
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs

    # before anything is mounted
    run bash -c 'exec 2>&-; exec squashfs-mount --sqfs="$0" -- true' \
        "$TMP/missing.squashfs:/user-environment"
    assert_failure 1

    # while mounting, which the setuid build does as root: a mount point that
    # is not in the image below it
    run bash -c 'exec 2>&-; exec squashfs-mount --sqfs="$0" -- true' \
        "$SQFS:/user-environment,$SQFS:/user-environment/missing"
    assert_failure 1
}

@test "recursive mount" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    SQFS=$SQFS_PATH/tool.squashfs
    # pass the inputs in the a different order that they have to be mounted
    run squashfs-mount --sqfs=$SQFS:/user-environment/meta/meta,$SQFS:/user-environment/meta,$SQFS:/user-environment/meta/meta/meta,$SQFS:/user-environment -- realpath /user-environment/meta/meta/meta/meta
    assert_output "/user-environment/meta/meta/meta/meta"
    assert_success
}


#
# the calling user's access to the image is what governs the mount
#
# squashfs-mount is setuid root, so it could open any image on the node. These
# tests check that it does not: the images are opened with the calling user's
# credentials, before any privilege is reclaimed.
#

@test "unreadable image is refused" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    cp $SQFS_PATH/app42.squashfs $TMP/unreadable.squashfs
    chmod 000 $TMP/unreadable.squashfs

    run squashfs-mount --sqfs=$TMP/unreadable.squashfs:/user-environment -- true
    assert_failure
    assert_output --partial "Permission denied"

    # it must fail before mounting, not after
    run findmnt -r /user-environment
    assert_failure
}

@test "image in an untraversable directory is refused" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/closed
    cp $SQFS_PATH/app42.squashfs $TMP/closed/image.squashfs
    # the image itself is world readable: only the directory is closed, which
    # is the half of the bypass a file-mode check would miss
    chmod 644 $TMP/closed/image.squashfs
    chmod 000 $TMP/closed

    run squashfs-mount --sqfs=$TMP/closed/image.squashfs:/user-environment -- true
    chmod 700 $TMP/closed

    assert_failure
    assert_output --partial "Permission denied"
}

@test "root-owned image is refused" {
    squashfs_mount_bin=$(command -v squashfs-mount)
    if [[ ! -u "$squashfs_mount_bin" ]]; then
        skip "squashfs-mount is not installed setuid"
    fi

    SQFS_PATH=$SQFS_LIB/apptool/standalone
    make_root_only_image $SQFS_PATH/app42.squashfs $TMP/rootonly

    run squashfs-mount --sqfs=$ROOT_ONLY_IMAGE:/user-environment -- true
    remove_root_only_image $TMP/rootonly

    assert_failure
    refute_output --partial "hello app"
}

@test "a root-owned image is not an existence oracle" {
    squashfs_mount_bin=$(command -v squashfs-mount)
    if [[ ! -u "$squashfs_mount_bin" ]]; then
        skip "squashfs-mount is not installed setuid"
    fi

    SQFS_PATH=$SQFS_LIB/apptool/standalone
    make_root_only_image $SQFS_PATH/app42.squashfs $TMP/rootonly

    # A file that exists and one that does not, both inside a directory the
    # caller cannot traverse, must fail the same way. As root the helper could
    # tell them apart and hand the difference back to the caller, which makes
    # it an existence oracle for any path on the node.
    run squashfs-mount --sqfs=$ROOT_ONLY_IMAGE:/user-environment -- true
    assert_failure
    assert_output --partial "Permission denied"
    refute_output --partial "No such file"

    run squashfs-mount --sqfs=$TMP/rootonly/absent.squashfs:/user-environment -- true
    remove_root_only_image $TMP/rootonly
    assert_failure
    assert_output --partial "Permission denied"
    refute_output --partial "No such file"
}

@test "squashfs-mount keeps the calling user's gid, after mounting" {
    squashfs_mount_bin=$(command -v squashfs-mount)
    if [[ ! -u "$squashfs_mount_bin" ]]; then
        skip "squashfs-mount is not installed setuid"
    fi

    # The binary is setuid but not setgid, so the caller's group set is
    # already correct and must survive to the exec'd command. A setegid()
    # introduced around the mount, or a gid dropped in the wrong order, would
    # show up here.
    my_gid=$(id -g)
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    run squashfs-mount --sqfs=$SQFS_PATH/app42.squashfs:/user-environment -- sh -c "id -g; id -rg"
    assert_success
    assert_output "$my_gid
$my_gid"
}

@test "group-readable image mounts" {
    # Positive control for the group half of the access check: an image the
    # caller reaches only through a supplementary group must still mount. This
    # is what a check that used the primary gid alone would wrongly refuse.
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    make_group_readable_image $SQFS_PATH/app42.squashfs $TMP/group.squashfs

    run squashfs-mount --sqfs=$GROUP_IMAGE:/user-environment -- /user-environment/env/app/bin/app
    assert_output "hello app"
    assert_success
}

@test "a mount point below a symlink in an image is not an existence oracle" {
    command -v mksquashfs > /dev/null || skip "mksquashfs is not available"
    tool=$SQFS_LIB/apptool/standalone/tool.squashfs
    make_root_only_image $tool $TMP/rootonly
    sudo -n mkdir $TMP/rootonly/dir
    # mksquashfs does not follow the link: in the image it leads to the host
    mkdir -p $TMP/tree $TMP/mnt
    ln -s $TMP/rootonly $TMP/tree/link
    mksquashfs $TMP/tree $TMP/links.squashfs -quiet -no-progress > /dev/null

    # a directory, a file and a name that does not exist, in a directory that the
    # caller can't enter, must fail the same way, also for a stack of images
    for name in dir image.squashfs absent; do
        dst=$TMP/mnt/link/$name
        for nested in $tool:$dst $tool:$dst,$tool:$dst; do
            run squashfs-mount --sqfs=$TMP/links.squashfs:$TMP/mnt,$nested -- true
            assert_failure
            assert_output --partial "the mount point $dst can't be accessed: Permission denied"
        done
    done
    remove_root_only_image $TMP/rootonly
}

#
# when the setuid bit has no effect, the error names the cause
#

function require_setuid() {
    if [[ ! -u $(command -v squashfs-mount) ]]; then
        skip "squashfs-mount is not installed setuid"
    fi
}

@test "squashfs-mount in the command of squashfs-mount names no_new_privs" {
    require_setuid
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs

    run squashfs-mount --sqfs=$SQFS:/user-environment -- \
        squashfs-mount --sqfs=$SQFS:/user-environment -- true
    assert_failure
    assert_output --partial "no_new_privs is set for this process"
}

@test "squashfs-mount in a user namespace names it" {
    require_setuid
    unshare -r true 2> /dev/null || skip "unprivileged user namespaces are not available"
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs

    # the caller is root in the namespace
    run unshare -r squashfs-mount --sqfs=$SQFS:/user-environment -- true
    assert_failure
    assert_output --partial "squashfs-mount is running in a user namespace"

    # the caller is not mapped in the namespace
    run unshare -U squashfs-mount --sqfs=$SQFS:/user-environment -- true
    assert_failure
    assert_output --partial "squashfs-mount is running in a user namespace"
}

@test "squashfs-mount without a capability that it needs names it" {
    require_setuid
    sudo -n true 2> /dev/null || skip "passwordless sudo is not available"
    command -v setpriv > /dev/null || skip "setpriv is not available"
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs

    # as the caller, with a bounding set that a container could have
    as_caller=(sudo -n setpriv --reuid=$(id -u) --regid=$(id -g) --init-groups)
    for cap in sys_admin setuid setgid; do
        run "${as_caller[@]}" --bounding-set=-$cap -- \
            $(command -v squashfs-mount) --sqfs=$SQFS:/user-environment -- true
        assert_failure
        assert_output --partial "squashfs-mount needs CAP_${cap^^}, which is not in the capability bounding set"
    done
}

@test "a squashfs-mount that is not setuid root names its mode" {
    if squashfs-mount --help | grep -q -- --bind-mount; then
        skip "the fuse backend is not setuid"
    fi
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs
    cp $(command -v squashfs-mount) $TMP/squashfs-mount
    chmod 0755 $TMP/squashfs-mount

    run $TMP/squashfs-mount --sqfs=$SQFS:/user-environment -- true
    assert_failure
    assert_output --partial "squashfs-mount is not installed setuid root (mode 4755, owned by root): it has mode 0755 and is owned by uid $(id -u)"
}

#
# --bind-mount and --tmpfs
#
# Both flags exist only in the fuse/rootless backend: the kernel backend's
# parser does not define them at all, and passing them there is a plain
# parse error rather than a meaningful skip. --help output is a reliable way
# to tell the backends apart, whether or not the binary happens to be
# installed setuid (that bit only distinguishes kernel builds that *are*
# installed from ones that are not).
#
# A mount point on the host must exist: only one inside a --tmpfs is created.
#

function require_fuse_backend() {
    run squashfs-mount --help
    if [[ "$output" != *"bind-mount"* ]]; then
        skip "squashfs-mount is not built with the fuse backend (no bind-mount support)"
    fi
}

@test "--bind-mount and --tmpfs inside a stack of images" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    STACK=$SQFS_PATH/app42.squashfs:/user-environment,$SQFS_PATH/tool.squashfs:/user-environment
    mkdir -p $TMP/bindsrc
    echo "bind-content" > $TMP/bindsrc/file.txt

    # env/app is in the lower image, and env/tool in the upper one
    run squashfs-mount \
        --tmpfs=/user-environment/env/app \
        --bind-mount=$TMP/bindsrc:/user-environment/env/tool \
        --sqfs=$STACK \
        -- sh -c "touch /user-environment/env/app/new && ls /user-environment/env/app /user-environment/env/tool /user-environment/modules"
    assert_success
    assert_output "/user-environment/env/app:
new

/user-environment/env/tool:
file.txt

/user-environment/modules:
app
tool"

    # a mount point that is in none of the images is not created
    run squashfs-mount --sqfs=$STACK --tmpfs=/user-environment/absent -- true
    assert_failure
    assert_output --partial "the mount point /user-environment/absent does not exist (inside the mount on /user-environment)"
}

@test "a stack of images inside a --tmpfs, with an image inside the stack" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/outer
    DST=$TMP/outer/stack

    run squashfs-mount \
        --sqfs=$SQFS_PATH/app42.squashfs:$DST,$SQFS_PATH/app43.squashfs:$DST/meta,$SQFS_PATH/tool.squashfs:$DST \
        --tmpfs=$TMP/outer \
        -- ls $DST/modules $DST/meta/modules/app
    assert_success
    assert_line "tool"
    assert_line "43.0"
    run ls -A $TMP/outer
    assert_output ""
}

@test "a stack of images can not share its mount point with a --tmpfs or --bind-mount" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    STACK=$SQFS_PATH/app42.squashfs:/user-environment,$SQFS_PATH/tool.squashfs:/user-environment
    mkdir -p $TMP/bindsrc

    run squashfs-mount --sqfs=$STACK --tmpfs=/user-environment -- true
    assert_failure
    assert_output --partial "/user-environment is the destination of more than one mount"
    run squashfs-mount --sqfs=$STACK --bind-mount=$TMP/bindsrc:/user-environment -- true
    assert_failure
    assert_output --partial "/user-environment is the destination of more than one mount"
}

@test "a --sqfs mount point that does not exist is refused" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone

    run squashfs-mount --sqfs=$SQFS_PATH/app42.squashfs:/uenv-bats-missing-mount -- true
    assert_failure
    assert_output --partial "does not exist"
}

@test "--bind-mount to a destination that already exists" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc $TMP/binddst
    echo "bind-mount-content" > $TMP/bindsrc/file.txt

    run squashfs-mount --bind-mount=$TMP/bindsrc:$TMP/binddst -- cat $TMP/binddst/file.txt
    assert_output "bind-mount-content"
    assert_success
}

@test "a --bind-mount destination that does not exist is refused" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc

    run squashfs-mount --bind-mount=$TMP/bindsrc:/uenv-bats-missing-bind -- true
    assert_failure
    assert_output --partial "does not exist"
}

@test "a --bind-mount source that does not exist is refused before mounting" {
    require_fuse_backend
    mkdir -p $TMP/binddst

    run squashfs-mount -vvv --bind-mount=$TMP/uenv-bats-no-such-src:$TMP/binddst -- true
    assert_failure
    assert_output --partial "the bind-mount source $TMP/uenv-bats-no-such-src does not exist"
    # nothing was unshared or mounted
    refute_output --partial "become fake root"
}

@test "--bind-mount cannot be repeated: use a comma separated list" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc1 $TMP/bindsrc2 $TMP/binddst1 $TMP/binddst2

    run squashfs-mount \
        --bind-mount=$TMP/bindsrc1:$TMP/binddst1 \
        --bind-mount=$TMP/bindsrc2:$TMP/binddst2 \
        -- true
    assert_failure
    assert_output --partial "can only be given once"
}

@test "--bind-mount accepts a comma separated list, like --sqfs" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc1 $TMP/bindsrc2 $TMP/binddst1 $TMP/binddst2
    echo "first" > $TMP/bindsrc1/file.txt
    echo "second" > $TMP/bindsrc2/file.txt

    run squashfs-mount \
        --bind-mount=$TMP/bindsrc1:$TMP/binddst1,$TMP/bindsrc2:$TMP/binddst2 \
        -- sh -c "cat $TMP/binddst1/file.txt && cat $TMP/binddst2/file.txt"
    assert_output "first
second"
    assert_success
}

@test "--sqfs, --bind-mount and a command with its own flags together" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/bindsrc $TMP/combo-mount $TMP/combo-bind
    echo "bind-mount-content" > $TMP/bindsrc/file.txt

    # regression test: --bind-mount used to swallow the "--" that separates
    # squashfs-mount's own options from the exec'd command, so a command
    # using its own short option (here `sh -c`) was misparsed as an
    # unrecognized option of squashfs-mount itself.
    run squashfs-mount \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/combo-mount \
        --bind-mount=$TMP/bindsrc:$TMP/combo-bind \
        -- sh -c "cat $TMP/combo-bind/file.txt && $TMP/combo-mount/env/app/bin/app"
    assert_output "bind-mount-content
hello app"
    assert_success
}

#
# --sqfs/--bind-mount/--tmpfs are applied in the order produced by a lexical,
# stable sort of their destination paths, like bubblewrap's nesting
# semantics but without needing to track what order the flags were actually
# typed in: a parent destination's path always sorts before anything nested
# under it, which is what lets a --tmpfs mount correctly bury a --bind-mount
# nested under it, a --tmpfs land inside a squashfs image, or vice versa,
# regardless of flag order. Two entries with the identical destination are
# an error rather than a pick between them.
#

@test "--bind-mount and --tmpfs at an identical destination is refused" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc $TMP/order-mount

    run squashfs-mount \
        --bind-mount=$TMP/bindsrc:$TMP/order-mount \
        --tmpfs=$TMP/order-mount \
        -- true
    assert_failure
    assert_output --partial "is the destination of more than one mount"

    # same error regardless of flag order
    run squashfs-mount \
        --tmpfs=$TMP/order-mount \
        --bind-mount=$TMP/bindsrc:$TMP/order-mount \
        -- true
    assert_failure
    assert_output --partial "is the destination of more than one mount"
}

@test "a --bind-mount nested under a --tmpfs is visible on top of it, regardless of flag order" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc $TMP/order-mount
    echo "bind-content" > $TMP/bindsrc/file.txt

    run squashfs-mount \
        --bind-mount=$TMP/bindsrc:$TMP/order-mount/child \
        --tmpfs=$TMP/order-mount \
        -- cat $TMP/order-mount/child/file.txt
    assert_output "bind-content"
    assert_success

    run squashfs-mount \
        --tmpfs=$TMP/order-mount \
        --bind-mount=$TMP/bindsrc:$TMP/order-mount/child \
        -- cat $TMP/order-mount/child/file.txt
    assert_output "bind-content"
    assert_success
}

@test "a --tmpfs nested under an --sqfs mount point is mounted inside the image, regardless of flag order" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone

    mkdir -p $TMP/sqfs-tmpfs

    # /env exists inside the image: the tmpfs hides its content and is writable
    run squashfs-mount \
        --tmpfs=$TMP/sqfs-tmpfs/env \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/sqfs-tmpfs \
        -- sh -c "touch $TMP/sqfs-tmpfs/env/new && ls $TMP/sqfs-tmpfs/env && ls $TMP/sqfs-tmpfs/meta"
    assert_success
    assert_line --index 0 "new"
    assert_line --index 1 "env.json"
}

@test "a --bind-mount nested under an --sqfs mount point is visible inside the image" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/bindsrc $TMP/sqfs-bind
    echo "bind-content" > $TMP/bindsrc/file.txt

    run squashfs-mount \
        --bind-mount=$TMP/bindsrc:$TMP/sqfs-bind/env/app \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/sqfs-bind \
        -- cat $TMP/sqfs-bind/env/app/file.txt
    assert_output "bind-content"
    assert_success
}

@test "a --tmpfs inside an --sqfs mount point is not checked on the host" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/sqfs-mnt

    # $TMP/sqfs-mnt/env does not exist on the host, only inside the image
    run squashfs-mount \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/sqfs-mnt \
        --tmpfs=$TMP/sqfs-mnt/env \
        -- sh -c "touch $TMP/sqfs-mnt/env/new && ls $TMP/sqfs-mnt/env"
    assert_output "new"
    assert_success
}

@test "a mount point missing inside an --sqfs image is an error" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone

    mkdir -p $TMP/sqfs-missing

    # the image is read only, so the mount point can not be created in it
    run squashfs-mount \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/sqfs-missing \
        --tmpfs=$TMP/sqfs-missing/not-in-image \
        -- true
    assert_failure
    assert_output --partial "$TMP/sqfs-missing/not-in-image"
}

@test "a mount point missing inside an image of an --sqfs is an error" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone

    mkdir -p $TMP/sqfs-in-sqfs

    # app42.squashfs has no directory not-in-image, and the image is read only
    run squashfs-mount \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/sqfs-in-sqfs,$SQFS_PATH/tool.squashfs:$TMP/sqfs-in-sqfs/not-in-image \
        -- true
    assert_failure
    assert_output --partial "mount failed: the mount point $TMP/sqfs-in-sqfs/not-in-image does not exist (inside the mount on $TMP/sqfs-in-sqfs)"
}

@test "--tmpfs above an --sqfs mount point is fine" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone

    mkdir -p $TMP/tmpfs-sqfs-ok

    # the tmpfs is mounted first, then the image inside it, on a mount point
    # created in the tmpfs
    run squashfs-mount \
        --tmpfs=$TMP/tmpfs-sqfs-ok \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/tmpfs-sqfs-ok/inner \
        -- $TMP/tmpfs-sqfs-ok/inner/env/app/bin/app
    assert_output "hello app"
    assert_success
}

# A --bind-mount source is always the host's directory, as it was before
# anything was mounted: never another --sqfs, --tmpfs or --bind-mount.

@test "a --bind-mount whose source is inside an --sqfs mount point binds the host's directory" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    # $TMP/a-alias sorts before $TMP/sqfs-src; the image also has an env
    # directory, which the bind does not see
    mkdir -p $TMP/a-alias $TMP/sqfs-src/env
    echo "host-content" > $TMP/sqfs-src/env/file.txt

    run squashfs-mount \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/sqfs-src \
        --bind-mount=$TMP/sqfs-src/env:$TMP/a-alias \
        -- sh -c "cat $TMP/a-alias/file.txt && test -x $TMP/sqfs-src/env/app/bin/app && test ! -e $TMP/a-alias/app"
    assert_success
    assert_output "host-content"
}

@test "a --bind-mount whose source is the directory of another --bind-mount binds the host's directory" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc/sub $TMP/a-alias $TMP/data/sub
    echo "bound-content" > $TMP/bindsrc/sub/file.txt
    echo "host-content" > $TMP/data/sub/file.txt

    # $TMP/a-alias sorts before $TMP/data, whose bind does not change what
    # $TMP/data/sub refers to
    run squashfs-mount \
        --bind-mount=$TMP/data/sub:$TMP/a-alias,$TMP/bindsrc:$TMP/data \
        -- sh -c "cat $TMP/a-alias/file.txt $TMP/data/sub/file.txt"
    assert_success
    assert_line --index 0 "host-content"
    assert_line --index 1 "bound-content"
}

@test "--bind-mounts whose sources are inside each other's destination bind the host's directories" {
    require_fuse_backend
    mkdir -p $TMP/a/y $TMP/b/x
    echo "a-y" > $TMP/a/y/file.txt
    echo "b-x" > $TMP/b/x/file.txt

    run squashfs-mount \
        --bind-mount=$TMP/b/x:$TMP/a,$TMP/a/y:$TMP/b \
        -- sh -c "cat $TMP/a/file.txt $TMP/b/file.txt"
    assert_success
    assert_line --index 0 "b-x"
    assert_line --index 1 "a-y"
}

@test "a --bind-mount whose source encloses an --sqfs mount point does not see the image" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    # $TMP/app sorts before $TMP/proj/env: the result must not depend on it
    mkdir -p $TMP/proj/env $TMP/app

    run squashfs-mount \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/proj/env \
        --bind-mount=$TMP/proj:$TMP/app \
        -- sh -c "test -x $TMP/proj/env/env/app/bin/app && ls -A $TMP/app/env"
    assert_success
    assert_output ""
}

# A squashfs image is always the host's file too: it is opened before
# anything is mounted, so a --tmpfs or --bind-mount over its directory can not
# hide it.

@test "an --sqfs image under a --tmpfs is mounted from the host" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/imgs $TMP/ue
    cp $SQFS_PATH/app42.squashfs $TMP/imgs/

    # $TMP/imgs sorts before $TMP/ue: the tmpfs is mounted first
    run squashfs-mount \
        --sqfs=$TMP/imgs/app42.squashfs:$TMP/ue \
        --tmpfs=$TMP/imgs \
        -- sh -c "$TMP/ue/env/app/bin/app && ls -A $TMP/imgs"
    assert_success
    assert_output "hello app"
}

@test "an --sqfs image under a --bind-mount destination is mounted from the host" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/bindsrc $TMP/imgs $TMP/ue
    cp $SQFS_PATH/app42.squashfs $TMP/imgs/

    run squashfs-mount \
        --sqfs=$TMP/imgs/app42.squashfs:$TMP/ue \
        --bind-mount=$TMP/bindsrc:$TMP/imgs \
        -- sh -c "$TMP/ue/env/app/bin/app && ls -A $TMP/imgs"
    assert_success
    assert_output "hello app"
}

# Destinations are compared as written: a trailing separator, "." or ".."
# would otherwise defeat the duplicate check and the parent-before-child
# order.

@test "a trailing separator does not hide a duplicate destination" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc $TMP/dup

    run squashfs-mount \
        --tmpfs=$TMP/dup/ \
        --bind-mount=$TMP/bindsrc:$TMP/dup \
        -- true
    assert_failure
    assert_output --partial "is the destination of more than one mount"
}

@test "a '.' or '..' component does not hide a duplicate destination" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc $TMP/dup $TMP/other

    run squashfs-mount \
        --tmpfs=$TMP/./dup \
        --bind-mount=$TMP/bindsrc:$TMP/other/../dup \
        -- true
    assert_failure
    assert_output --partial "is the destination of more than one mount"
}

@test "a '..' component does not break the parent-before-child order" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/sq $TMP/z

    # $TMP/z/../sq is the parent of $TMP/sq/env, but sorts after it as
    # written: mounted second, the image would hide the tmpfs. env exists
    # inside the image, so this does not depend on creating mount points.
    run squashfs-mount \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/z/../sq \
        --tmpfs=$TMP/sq/env \
        -- sh -c "touch $TMP/sq/env/new && ls $TMP/sq/env && ls $TMP/sq/meta"
    assert_success
    assert_line --index 0 "new"
    assert_line --index 1 "env.json"
}

@test "a relative --tmpfs or --bind-mount path is resolved against the working directory" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc $TMP/cwd/rel
    echo "bind-content" > $TMP/bindsrc/file.txt
    cd $TMP/cwd

    run squashfs-mount --tmpfs=./rel -- sh -c "touch $TMP/cwd/rel/new && ls $TMP/cwd/rel"
    assert_output "new"
    assert_success

    run squashfs-mount --bind-mount=$TMP/bindsrc:./rel -- cat $TMP/cwd/rel/file.txt
    assert_output "bind-content"
    assert_success

    # the relative and the absolute spelling of a directory are the same
    # destination
    run squashfs-mount \
        --tmpfs=./rel \
        --bind-mount=$TMP/bindsrc:$TMP/cwd/rel \
        -- true
    assert_failure
    assert_output --partial "is the destination of more than one mount"
}

# The order of the mounts is decided by the text of the mount points. Two
# paths that lead to the same place through a symlink can put the parent after
# the child, or hide a duplicate: one mount would hide the other.

@test "two images on one mount point, through a symlink, are refused" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/real/mnt
    ln -s real $TMP/link

    run squashfs-mount \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/link/mnt,$SQFS_PATH/tool.squashfs:$TMP/real/mnt \
        -- true
    assert_failure
    assert_output --partial "the mount on $TMP/link/mnt is hidden by another requested mount"
}

@test "a --sqfs and a --tmpfs on one mount point, through a symlink, are refused" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/real/mnt
    ln -s real $TMP/link

    run squashfs-mount \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/link/mnt \
        --tmpfs=$TMP/real/mnt \
        -- true
    assert_failure
    assert_output --partial "is hidden by another requested mount"
}

@test "a parent written through a symlink never hides a mount inside it" {
    require_fuse_backend
    mkdir -p $TMP/m/s/sub $TMP/bindsrc
    touch $TMP/bindsrc/from-src
    # one symlink sorts before $TMP/m, and one after it
    ln -s m $TMP/a
    ln -s m $TMP/z

    # the parent sorts last: it is mounted on top of the bind
    run squashfs-mount --tmpfs=$TMP/z/s --bind-mount=$TMP/bindsrc:$TMP/m/s/sub -- true
    assert_failure
    assert_output --partial "the mount on $TMP/m/s/sub is hidden by another requested mount"

    # the parent sorts first: sub is not written inside it, so it is not
    # created in the tmpfs
    run squashfs-mount --tmpfs=$TMP/a/s --bind-mount=$TMP/bindsrc:$TMP/m/s/sub -- true
    assert_failure
    assert_output --partial "the mount point $TMP/m/s/sub does not exist"

    # the same spelling for both
    for link in a z; do
        run squashfs-mount --tmpfs=$TMP/$link/s --bind-mount=$TMP/bindsrc:$TMP/$link/s/sub \
            -- test -e $TMP/m/s/sub/from-src
        assert_success
    done
}

@test "a mount point on the host can be below a symlink, but not be one" {
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs
    mkdir -p $TMP/real/mnt
    ln -s real $TMP/link
    ln -s real/mnt $TMP/mnt-link

    run squashfs-mount --sqfs=$SQFS:$TMP/link/mnt \
        -- sh -c "test -d $TMP/link/mnt/meta && test -d $TMP/real/mnt/meta && echo \$UENV_MOUNT_LIST"
    assert_success
    # the mount point is reported as it was written
    assert_output --partial "tool.squashfs:$TMP/link/mnt"

    run squashfs-mount --sqfs=$SQFS:$TMP/mnt-link -- true
    assert_failure
    assert_output --partial "the mount point $TMP/mnt-link is a symlink"
}

# A --tmpfs is empty and always writable: a mount point nested in it does not
# exist until it is created there.

@test "a --bind-mount nested in a --tmpfs is mounted, whether or not its destination exists on the host" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc $TMP/tmpfs-mnt/exists
    echo "bind-content" > $TMP/bindsrc/file.txt

    # exists on the host, but is hidden by the tmpfs
    run squashfs-mount \
        --tmpfs=$TMP/tmpfs-mnt \
        --bind-mount=$TMP/bindsrc:$TMP/tmpfs-mnt/exists \
        -- cat $TMP/tmpfs-mnt/exists/file.txt
    assert_output "bind-content"
    assert_success

    # does not exist on the host
    run squashfs-mount \
        --tmpfs=$TMP/tmpfs-mnt \
        --bind-mount=$TMP/bindsrc:$TMP/tmpfs-mnt/missing/deeper \
        -- cat $TMP/tmpfs-mnt/missing/deeper/file.txt
    assert_output "bind-content"
    assert_success
    # nothing was created on the host
    [ ! -e $TMP/tmpfs-mnt/missing ]
}

@test "an --sqfs nested in a --tmpfs is mounted, whether or not its mount point exists on the host" {
    require_fuse_backend
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    mkdir -p $TMP/tmpfs-mnt/exists

    run squashfs-mount \
        --tmpfs=$TMP/tmpfs-mnt \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/tmpfs-mnt/exists \
        -- $TMP/tmpfs-mnt/exists/env/app/bin/app
    assert_output "hello app"
    assert_success

    run squashfs-mount \
        --tmpfs=$TMP/tmpfs-mnt \
        --sqfs=$SQFS_PATH/app42.squashfs:$TMP/tmpfs-mnt/missing \
        -- $TMP/tmpfs-mnt/missing/env/app/bin/app
    assert_output "hello app"
    assert_success
    [ ! -e $TMP/tmpfs-mnt/missing ]
}

@test "a --tmpfs nested in a --tmpfs is mounted, whether or not its mount point exists on the host" {
    require_fuse_backend
    mkdir -p $TMP/tmpfs-mnt

    run squashfs-mount \
        --tmpfs=$TMP/tmpfs-mnt,$TMP/tmpfs-mnt/inner \
        -- sh -c "touch $TMP/tmpfs-mnt/inner/new && ls $TMP/tmpfs-mnt/inner"
    assert_output "new"
    assert_success
    [ ! -e $TMP/tmpfs-mnt/inner ]
}

@test "a mount point missing inside a --bind-mount is not created in its source" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc $TMP/bind-provider

    # creating the mount point would write into $TMP/bindsrc on the host
    run squashfs-mount \
        --bind-mount=$TMP/bindsrc:$TMP/bind-provider \
        --tmpfs=$TMP/bind-provider/new \
        -- true
    assert_failure
    assert_output --partial "the mount point $TMP/bind-provider/new does not exist (inside the mount on $TMP/bind-provider)"
    [ ! -e $TMP/bindsrc/new ]
}

@test "a mount point inside a --bind-mount is the directory below its source on the host" {
    require_fuse_backend
    mkdir -p $TMP/bindsrc/sub $TMP/dst

    run squashfs-mount \
        --bind-mount=$TMP/bindsrc:$TMP/dst \
        --tmpfs=$TMP/dst/sub \
        -- sh -c "touch $TMP/dst/sub/file && test ! -e $TMP/bindsrc/sub/file"
    assert_success
}

@test "a mount point inside a --tmpfs is not resolved through a symlink on the host" {
    require_fuse_backend
    mkdir -p $TMP/covered $TMP/elsewhere/data $TMP/bindsrc
    ln -s ../elsewhere/data $TMP/covered/data
    touch $TMP/bindsrc/from-src $TMP/elsewhere/data/host-file

    # $TMP/covered/data is a directory in the tmpfs, not the target of the
    # symlink that the tmpfs covers
    run squashfs-mount \
        --tmpfs=$TMP/covered \
        --bind-mount=$TMP/bindsrc:$TMP/covered/data \
        -- sh -c "test -e $TMP/covered/data/from-src && test -e $TMP/elsewhere/data/host-file && test ! -e $TMP/elsewhere/data/from-src"
    assert_success
}

@test "a mount point with '..' after a symlink is refused" {
    mkdir -p $TMP/a $TMP/b/sub
    ln -s ../b/sub $TMP/a/link

    # $TMP/a/link/.. is $TMP/b, and not $TMP/a
    run squashfs-mount \
        --sqfs=$SQFS_LIB/apptool/standalone/tool.squashfs:$TMP/a/link/.. \
        -- true
    assert_failure
    assert_output --partial "invalid mount point $TMP/a/link/.. (it has a '..' after a symlink)"
}

# The same rule as on the host: a mount point inside another requested mount can
# be below a symlink, but not be one.
@test "a mount point inside a --bind-mount can be below a symlink, but not be one" {
    require_fuse_backend
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs
    mkdir -p $TMP/bindsrc/real $TMP/other/sub $TMP/dst
    ln -s ../other $TMP/bindsrc/link

    # the mount point is the symlink, for a --tmpfs and for an image
    run squashfs-mount --bind-mount=$TMP/bindsrc:$TMP/dst --tmpfs=$TMP/dst/link \
        -- touch $TMP/dst/link/leaked
    assert_failure
    assert_output --partial "$TMP/dst/link is a symlink"
    run squashfs-mount --bind-mount=$TMP/bindsrc:$TMP/dst --sqfs=$SQFS:$TMP/dst/link -- true
    assert_failure
    assert_output --partial "$TMP/dst/link is a symlink"

    # the symlink is on the way to the mount point: the path that was written
    # shows the tmpfs
    run squashfs-mount --bind-mount=$TMP/bindsrc:$TMP/dst --tmpfs=$TMP/dst/link/sub \
        -- sh -c "touch $TMP/dst/link/sub/new && findmnt -n -o FSTYPE --target $TMP/dst/link/sub"
    assert_success
    assert_output "tmpfs"

    # nothing was written to the target of the symlink on the host
    [ -z "$(ls -A $TMP/other/sub)" ]
    [ "$(ls -A $TMP/other)" = "sub" ]

    # a directory of the bind source is a mount point as before
    run squashfs-mount --bind-mount=$TMP/bindsrc:$TMP/dst --sqfs=$SQFS:$TMP/dst/real \
        -- test -d $TMP/dst/real/meta
    assert_success
}

@test "an image inside an image can be mounted below a symlink, but not on one" {
    command -v mksquashfs > /dev/null || skip "mksquashfs is not available"
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs
    mkdir -p $TMP/tree/real/sub $TMP/mnt
    ln -s real $TMP/tree/link
    mksquashfs $TMP/tree $TMP/links.squashfs -quiet -no-progress > /dev/null

    run squashfs-mount --sqfs=$TMP/links.squashfs:$TMP/mnt,$SQFS:$TMP/mnt/link -- true
    assert_failure
    assert_output --partial "the mount point $TMP/mnt/link is a symlink"

    run squashfs-mount --sqfs=$TMP/links.squashfs:$TMP/mnt,$SQFS:$TMP/mnt/link/sub \
        -- test -d $TMP/mnt/link/sub/meta
    assert_success

    run squashfs-mount --sqfs=$TMP/links.squashfs:$TMP/mnt,$SQFS:$TMP/mnt/absent -- true
    assert_failure
    assert_output --partial "the mount point $TMP/mnt/absent does not exist"
}

@test "a mount point inside a squashfs image can not be a symlink" {
    require_fuse_backend
    command -v mksquashfs > /dev/null || skip "mksquashfs is not available"
    mkdir -p $TMP/tree/real $TMP/other $TMP/mnt $TMP/bindsrc
    ln -s $TMP/other $TMP/tree/link
    touch $TMP/bindsrc/from-src
    mksquashfs $TMP/tree $TMP/links.squashfs -quiet -no-progress > /dev/null

    run squashfs-mount --sqfs=$TMP/links.squashfs:$TMP/mnt --bind-mount=$TMP/bindsrc:$TMP/mnt/link \
        -- true
    assert_failure
    assert_output --partial "$TMP/mnt/link is a symlink"
    run squashfs-mount --sqfs=$TMP/links.squashfs:$TMP/mnt --tmpfs=$TMP/mnt/link \
        -- touch $TMP/mnt/link/leaked
    assert_failure
    assert_output --partial "$TMP/mnt/link is a symlink"
    [ -z "$(ls -A $TMP/other)" ]

    # a directory in the image is a mount point, and one that is missing is
    # not created
    run squashfs-mount --sqfs=$TMP/links.squashfs:$TMP/mnt --bind-mount=$TMP/bindsrc:$TMP/mnt/real \
        -- test -e $TMP/mnt/real/from-src
    assert_success
    run squashfs-mount --sqfs=$TMP/links.squashfs:$TMP/mnt --tmpfs=$TMP/mnt/absent -- true
    assert_failure
    assert_output --partial "$TMP/mnt/absent does not exist"
}

@test "--tmpfs with a size is a tmpfs of that size, mode 755, nosuid and nodev" {
    require_fuse_backend
    mkdir -p $TMP/t

    run squashfs-mount --tmpfs=$TMP/t:1048576 \
        -- sh -c "df -B1 --output=size $TMP/t | tail -n1; stat -c %a $TMP/t; findmnt -n -o OPTIONS $TMP/t"
    assert_success
    assert_line --index 0 --regexp '^ *1048576$'
    assert_line --index 1 "755"
    assert_line --index 2 --partial "nosuid"
    assert_line --index 2 --partial "nodev"
}

# the kernel reads size=0 as "no limit", and so it does a size in the last
# page below 2^64: neither is passed on
@test "--tmpfs is never unlimited: 0 is the default size, and a size above the maximum is refused" {
    require_fuse_backend
    mkdir -p $TMP/t

    run squashfs-mount --tmpfs=$TMP/t -- sh -c "df -B1 --output=size $TMP/t | tail -n1"
    assert_success
    default_size=$(echo $output)
    [ "$default_size" -gt 0 ]

    run squashfs-mount --tmpfs=$TMP/t:0 -- sh -c "df -B1 --output=size $TMP/t | tail -n1"
    assert_success
    [ "$(echo $output)" = "$default_size" ]

    run squashfs-mount --tmpfs=$TMP/t:9223372036854775808 -- true
    assert_failure
    assert_output --partial "invalid --tmpfs size 9223372036854775808 for $TMP/t: the maximum is 9223372036854775807"
    run squashfs-mount --tmpfs=$TMP/t:18446744073709551615 -- true
    assert_failure
    assert_output --partial "the maximum is 9223372036854775807"
}

# every mount point is created and opened below the root of the tmpfs, one
# level at a time, whatever kind of mount goes on it
@test "mount points several levels deep in a --tmpfs are created for every kind of mount" {
    require_fuse_backend
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs
    mkdir -p $TMP/t $TMP/bindsrc
    touch $TMP/bindsrc/from-src

    run squashfs-mount \
        --tmpfs=$TMP/t,$TMP/t/a/b/tmp \
        --sqfs=$SQFS:$TMP/t/a/b/image \
        --bind-mount=$TMP/bindsrc:$TMP/t/a/c/bind \
        -- sh -c "test -d $TMP/t/a/b/image/meta && test -e $TMP/t/a/c/bind/from-src && touch $TMP/t/a/b/tmp/file"
    assert_success
    # none of it on the host
    [ -z "$(ls -A $TMP/t)" ]
}

# The stackinator build sandbox:
#   squashfs-mount --bind-mount /dev/shm/store:/user-environment --tmpfs ~ -- <build>
# what the build writes to /user-environment must outlive the sandbox, in the
# bind source; what it writes to ~ must not reach the real home.
@test "stackinator sandbox: writes to a --bind-mount persist, writes to a --tmpfs home do not" {
    require_fuse_backend
    mkdir -p $TMP/store $TMP/user-environment $TMP/home
    echo host > $TMP/home/existing

    run env HOME=$TMP/home squashfs-mount \
        --bind-mount=$TMP/store:$TMP/user-environment \
        --tmpfs=$TMP/home \
        -- sh -c "echo built > $TMP/user-environment/out \
                  && echo scratch > \$HOME/scratch \
                  && test ! -e \$HOME/existing \
                  && cat $TMP/user-environment/out"
    assert_success
    assert_output "built"

    # after the sandbox: the write to the bind mount persists in its source,
    [ "$(cat $TMP/store/out)" = "built" ]
    # the host mount point is untouched,
    [ ! -e $TMP/user-environment/out ]
    # and the tmpfs home was thrown away, leaving the real one intact
    [ ! -e $TMP/home/scratch ]
    [ "$(cat $TMP/home/existing)" = "host" ]
}
