# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

Name:           uenv
Version:        UENV_VERSION
Release:        UENV_RELEASE
Summary:        UENV cli and Slurm spank plugin.
Prefix:         /usr

License:        BSD-3-Clause AND Apache-2.0 AND BSD-2-Clause AND MIT AND curl AND Zlib AND blessing
URL:            https://github.com/eth-cscs/uenv
Source0:        %{name}-%{version}.tar.gz

%define _build_id_links none

%description
uenv cli, uenv Slurm spank plugin and squashfs-mount.

%prep
%autosetup -c

%build
%meson_setup
%meson_build

%install
%meson_install

%post
REQ="required /usr/lib64/libslurm-uenv-mount.so"
CNF=/etc/plugstack.conf.d/99-slurm-uenv-mount.conf
mkdir -p /etc/plugstack.conf.d
echo "$REQ" > "$CNF"

%files
%license %{_datadir}/licenses/%{name}/LICENSE
%license %{_datadir}/licenses/%{name}/THIRD-PARTY-NOTICES
%{_libdir}/libslurm-uenv-mount.so
%{_bindir}/uenv
%{_bindir}/squashfs-mount
%attr(4755, root, root) %{_bindir}/squashfs-mount
/usr/share/bash-completion/completions/uenv
/usr/share/zsh/site-functions/_uenv
