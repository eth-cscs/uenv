#!/bin/bash
# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

function setup_repo_apptool() {
    scratch=$1
    working=$(cd -- "$( dirname -- "${BASH_SOURCE[0]}" )" &> /dev/null && pwd)

    repo=${scratch}/repos/apptool
    sqfs_path=${scratch}/sqfs/apptool
    sources=${working}/apptool

    # clean up previous builds before starting
    rm -rf ${repo}
    rm -rf ${sqfs_path}

    # create an empty repo
    mkdir -p ${repo}
    mkdir -p ${sqfs_path}

    cp ${sources}/schema.sql.template schema.sql

    # create a squashfs image for each uenv
    # and copy into the repo
    for name in app42 app43 tool
    do
        sqfs=${working}/${name}.squashfs
        mksquashfs ${sources}/${name} ${sqfs} > /dev/null
        sha=$(sha256sum ${sqfs} | awk '{print $1}')
        id=${sha:0:16}

        for img_path in "$repo/images/${sha}" "$sqfs_path/$name"
        do
            mkdir -p $img_path
            cp ${sqfs} $img_path/store.squashfs
            cp -R ${sources}/${name}/meta $img_path
        done

        img_path="$sqfs_path/standalone"
        mkdir -p $img_path
        cp ${sqfs} $img_path/${name}.squashfs

        rm ${sqfs}

        sed -i "s|{${name}-sha}|${sha}|g" schema.sql
        sed -i "s|{${name}-id}|${id}|g" schema.sql
    done

    # create the database
    sqlite3 ${repo}/index.db < schema.sql

    rm -rf store.squashfs
    rm schema.sql
}

# make_layer IMAGE TREE [PSEUDO DEFINITION...]
# An image of the directory TREE in which root owns every file, so that both
# backends can read all of it. Each definition is given to mksquashfs with -p.
function make_layer() {
    local image=$1
    local tree=$2
    shift 2
    local definitions=()
    local definition
    for definition in "$@"; do
        definitions+=(-p "$definition")
    done
    mkdir -p "$tree"
    if ! mksquashfs "$tree" "$image" -noappend -all-root -quiet -no-progress \
        "${definitions[@]}" > /dev/null; then
        echo "error: mksquashfs was unable to create $image (the definitions" \
             "of extended attributes need squashfs-tools 4.6 or later)" >&2
        exit 1
    fi
}

# The images for the tests of what an image in a stack can take away from the
# images below it (see image_stack in src/uenv/mount.h). `base` is the image at
# the bottom, and each of the others has one kind of overlayfs marker.
#
# They are created here, not in the tests, so that no test has to be skipped
# where mksquashfs is missing or too old.
function setup_layers() {
    local scratch=$1
    local layers=${scratch}/sqfs/layers
    local trees=${scratch}/layer-trees

    rm -rf ${layers} ${trees}
    mkdir -p ${layers}

    mkdir -p ${trees}/base/dir ${trees}/base/removed ${trees}/base/replaced
    echo base > ${trees}/base/keep
    echo base > ${trees}/base/gone
    echo base > ${trees}/base/dir/keep
    echo base > ${trees}/base/dir/gone
    echo base > ${trees}/base/removed/file
    echo base > ${trees}/base/replaced/old
    make_layer ${layers}/base.squashfs ${trees}/base

    # deletes a file, a file in a directory, and a directory: a whiteout is a
    # character device with the device number 0:0
    mkdir -p ${trees}/delete/dir
    echo delete > ${trees}/delete/added
    make_layer ${layers}/delete.squashfs ${trees}/delete \
        "gone c 0 0 0 0 0" "dir/gone c 0 0 0 0 0" "removed c 0 0 0 0 0"

    # adds names again that `delete` deleted
    mkdir -p ${trees}/restore/removed
    echo restore > ${trees}/restore/gone
    echo restore > ${trees}/restore/removed/again
    make_layer ${layers}/restore.squashfs ${trees}/restore

    # replaces a directory, with the attribute in the namespace that is
    # supported and in the one that is not
    mkdir -p ${trees}/opaque/replaced
    echo opaque > ${trees}/opaque/replaced/new
    make_layer ${layers}/opaque.squashfs ${trees}/opaque \
        "replaced x user.overlay.opaque=y"
    make_layer ${layers}/opaque-trusted.squashfs ${trees}/opaque \
        "replaced x trusted.overlay.opaque=y"

    # the markers that are not followed: a directory that was renamed from
    # `replaced`, and a file `keep` that has no content of its own. The value
    # for the file is the smallest that overlayfs accepts: a header of 4 bytes,
    # of which the second is its length.
    mkdir -p ${trees}/redirect/moved
    echo redirect > ${trees}/redirect/moved/new
    make_layer ${layers}/redirect.squashfs ${trees}/redirect \
        "moved x user.overlay.redirect=/replaced"
    make_layer ${layers}/metacopy.squashfs ${trees}/metacopy \
        "keep f 644 0 0 true" "keep x user.overlay.metacopy=0x00040000"

    rm -rf ${trees}
}

function setup_repos() {
    scratch=$1

    rm -rf $scratch
    mkdir -p $scratch
    scratch=$(realpath $scratch)

    setup_repo_apptool $scratch
    setup_layers $scratch
}
