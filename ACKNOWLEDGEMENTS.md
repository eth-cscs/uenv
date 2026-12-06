# Acknowledgements

uenv took ideas, protocols and formats from these projects. Unless an entry
says otherwise, no code from them is in uenv: they are listed here as credit,
not because of their licences. The code from other projects that uenv does
contain, and its licences, are in `THIRD-PARTY-NOTICES`.

- [Charliecloud](https://github.com/hpc/charliecloud) (Apache-2.0): the
  `--join` barrier, in which the tasks on a node elect one leader that mounts
  and the others join its namespaces.
- [bubblewrap](https://github.com/containers/bubblewrap) (LGPL-2.0-or-later):
  the largest tmpfs size, and making nested mounts in order of their
  destination.
- [util-linux](https://github.com/util-linux/util-linux) (`lib/loopdev.c`,
  public domain): the retries when a loop device is set up. `unshare
  --map-root-user` (GPL-2.0-or-later) is the behaviour of
  `unshare_mount_map_root()`.
- [squashfs-mount](https://github.com/eth-cscs/squashfs-mount)
  (BSD-3-Clause, ETH Zürich): the kernel backend's `squashfs-mount` began as
  this project, which has the same copyright holder and licence as uenv.
- [squashfuse](https://github.com/vasi/squashfuse) (BSD-2-Clause): the
  low-level FUSE daemon. Some of its code is in uenv (see
  `THIRD-PARTY-NOTICES`), and uenv's cache of directory listings was
  contributed back to it.
- [Cobra](https://github.com/spf13/cobra) (Apache-2.0): tab completion
  through a hidden `__complete` command.
- [ORAS](https://github.com/oras-project/oras) (Apache-2.0): the layout of
  the artifacts that `uenv image push` writes, which is the same as `oras`
  writes.
- [docker-credential-helpers](https://github.com/docker/docker-credential-helpers)
  (MIT): the credential helper protocol.
- [AppImage](https://github.com/AppImage/type2-runtime) (MIT): a pipe that
  tells a parent that its forked FUSE daemon is ready.
