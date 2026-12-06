#!/usr/bin/env python3
# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

"""The licence notices of the code from other projects in uenv's binaries.

    third-party-notices.py notices ROOT
        print THIRD-PARTY-NOTICES, from the licence files of every subproject.
        `meson setup` extracts only the subprojects that the build uses, so
        extract them all first:

            meson subprojects download
            meson-scripts/third-party-notices.py notices . > THIRD-PARTY-NOTICES

    third-party-notices.py header ROOT BACKEND OUTPUT
        write the C++ header behind `uenv licenses`: the full text of LICENSE
        and THIRD-PARTY-NOTICES, and the components in a build of BACKEND
        (kernel or fuse), for `uenv licenses --summary`. Run by meson.

The components are listed in COMPONENTS. Adding or bumping a dependency means
updating it, and running the first command: CI checks that THIRD-PARTY-NOTICES
is up to date.
"""
import configparser
import os
import re
import sys

# The binaries that contain each component, measured with a linker map
# (-Wl,-Map) of a release build of each backend, and with nm for the header-only
# libraries. Measure again after adding or bumping a dependency.
UENV = 'uenv'
MOUNT = 'squashfs-mount'
PLUGIN = 'libslurm-uenv-mount.so'

SQLITE_NOTICE = '''\
The author disclaims copyright to this source code. In place of a legal
notice, here is a blessing:

   May you do good and not evil.
   May you find forgiveness for yourself and forgive others.
   May you share freely, never taking more than you give.

See https://www.sqlite.org/copyright.html
'''

# name: as printed
# wrap: the meson wrap in subprojects/, which gives the version and the
#       directory; or None for code that is part of the uenv repository
# path, version: for code without a wrap
# used_in: the binaries that contain the component
# backends: the builds that contain the component, if not both
# files: the licence files, relative to the directory of the component
# text: the licence text, for a component that has no licence file
# copyright_from: a directory whose SPDX-FileCopyrightText lines are listed,
#       for a component whose files have more copyright holders than its
#       licence file names
# copyright_in: a file whose "Copyright <year>" lines are listed, for a
#       component whose licence file names no copyright holder
# note: printed before the licence text
COMPONENTS = [
    dict(name='curl', wrap='curl', url='https://curl.se',
         spdx='curl', files=['COPYING'], used_in=[UENV, PLUGIN]),
    dict(name='fmt', wrap='fmt', url='https://github.com/fmtlib/fmt',
         spdx='MIT', files=['LICENSE'], used_in=[UENV, MOUNT, PLUGIN]),
    dict(name='libarchive', wrap='libarchive', url='https://libarchive.org',
         spdx='BSD-2-Clause', files=['COPYING'], used_in=[UENV],
         note='COPYING lists files of libarchive that are under other '
              'licences. None of them is linked into uenv.'),
    dict(name='nlohmann_json', wrap='nlohmann_json',
         url='https://github.com/nlohmann/json',
         spdx='MIT', files=['LICENSE.MIT'], copyright_from='include',
         used_in=[UENV, PLUGIN]),
    dict(name='OpenSSL', wrap='openssl', url='https://www.openssl.org',
         spdx='Apache-2.0', files=['LICENSE.txt'], copyright_in='README.md',
         used_in=[UENV, PLUGIN]),
    dict(name='spdlog', wrap='spdlog', url='https://github.com/gabime/spdlog',
         spdx='MIT', files=['LICENSE'], used_in=[UENV, MOUNT, PLUGIN]),
    dict(name='SQLite', wrap='sqlite3', url='https://www.sqlite.org',
         spdx='blessing', text=SQLITE_NOTICE, used_in=[UENV, PLUGIN]),
    dict(name='toml++', wrap='tomlplusplus',
         url='https://github.com/marzer/tomlplusplus',
         spdx='MIT', files=['LICENSE'], used_in=[UENV, PLUGIN],
         note='Modified by uenv: subprojects/packagefiles/'
              'tomlplusplus-3.4.0-parser-fixes.diff fixes parser defects.'),
    dict(name='zlib', wrap='zlib', url='https://zlib.net',
         spdx='Zlib', files=['LICENSE'],
         used_in=[UENV, PLUGIN, MOUNT + ' (fuse builds only)']),
    dict(name='squashfuse', wrap='squashfuse',
         url='https://github.com/vasi/squashfuse',
         spdx='BSD-2-Clause', files=['LICENSE'], backends=['fuse'],
         used_in=[MOUNT, PLUGIN]),
    dict(name='zstd', wrap='zstd', url='https://github.com/facebook/zstd',
         spdx='BSD-3-Clause', files=['LICENSE'], backends=['fuse'],
         used_in=[MOUNT, PLUGIN],
         note='zstd is dual-licensed under BSD-3-Clause and GPL-2.0-only. '
              'uenv uses it under BSD-3-Clause.'),
    dict(name='barkeep', path='extern/barkeep', version='0.1.3',
         url='https://github.com/oir/barkeep',
         spdx='Apache-2.0', files=['LICENSE'],
         copyright_in='barkeep/barkeep.h', used_in=[UENV, PLUGIN]),
]

# subprojects that are only used by the tests
TEST_ONLY = {'catch2'}

ADAPTED = [
    dict(name='arbor', url='https://github.com/arbor-sim/arbor',
         spdx='BSD-3-Clause', where='src/util/expected.h',
         used_in=[UENV, MOUNT, PLUGIN],
         what='util::expected, taken from arbor with small changes.',
         text_from='src/util/expected.h'),
    dict(name='squashfuse', url='https://github.com/vasi/squashfuse',
         spdx='BSD-2-Clause', where='src/uenv/mount_rootless.cpp',
         used_in=[MOUNT, PLUGIN], backends=['fuse'],
         what='do_sqfs_ll_mount(), make_fuse_lowlevel_options(), '
              'sqfs_ll_open_fd(), layer_ll_op_lookup() and '
              'layer_ll_op_getattr() are adapted from ll_main.c and ll.c of '
              'squashfuse, Copyright (c) 2012 Dave Vasilevsky. The licence '
              'is the squashfuse licence above.'),
]

NOT_SHIPPED = '''\
Used, but not part of uenv's binaries:

- libfuse 3 (LGPL-2.1-only): fuse builds link the system's libfuse3.so
  dynamically.
- The C and C++ runtime libraries of the system (glibc, libstdc++, libgcc_s),
  linked dynamically.
- Catch2, bats and zot: used only by the tests.
'''

RULE = '=' * 79
THIN = '-' * 79


def fail(msg):
    sys.stderr.write(f'third-party-notices: {msg}\n')
    sys.exit(1)


def read(path):
    try:
        with open(path, encoding='utf-8') as f:
            return f.read()
    except OSError as e:
        fail(f'can not read {path}: {e.strerror}')


def wrap_directory(root, wrap):
    path = os.path.join(root, 'subprojects', f'{wrap}.wrap')
    cfg = configparser.ConfigParser(interpolation=None)
    if not cfg.read(path, encoding='utf-8'):
        fail(f'can not read {path}')
    try:
        return cfg['wrap-file']['directory']
    except KeyError:
        fail(f'{path} has no directory in [wrap-file]')


def resolve(root, c):
    """the directory and version of a component"""
    if c.get('wrap'):
        directory = wrap_directory(root, c['wrap'])
        version = directory.rsplit('-', 1)[-1]
        # SQLite numbers its releases XYYZZPP: 3460000 is 3.46.0
        if c['wrap'] == 'sqlite3' and re.fullmatch(r'\d{7}', version):
            version = (f'{int(version[0])}.{int(version[1:3])}.'
                       f'{int(version[3:5])}')
        return os.path.join(root, 'subprojects', directory), version
    return os.path.join(root, c['path']), c['version']


def check_manifest(root):
    """every wrap and every extern/ directory must be listed"""
    listed = {c['wrap'] for c in COMPONENTS if c.get('wrap')}
    for name in sorted(os.listdir(os.path.join(root, 'subprojects'))):
        if name.endswith('.wrap'):
            wrap = name[:-len('.wrap')]
            if wrap not in listed and wrap not in TEST_ONLY:
                fail(f'subprojects/{name} is not listed in COMPONENTS')
    paths = {c['path'] for c in COMPONENTS if c.get('path')}
    for name in sorted(os.listdir(os.path.join(root, 'extern'))):
        if f'extern/{name}' not in paths:
            fail(f'extern/{name} is not listed in COMPONENTS')


def used_in(c):
    where = ', '.join(c['used_in'])
    if c.get('backends') == ['fuse']:
        where += ' (fuse builds only)'
    return where


def leading_comment(path):
    """the first /* ... */ comment of a file"""
    text = read(path)
    start = text.find('/*')
    end = text.find('*/', start)
    if start < 0 or end < 0:
        fail(f'{path} has no /* */ comment')
    return text[start + 2:end].strip('\n') + '\n'


def copyright_lines(directory):
    lines = set()
    for d, _, names in os.walk(directory):
        for n in names:
            for line in read(os.path.join(d, n)).splitlines():
                key = 'SPDX-FileCopyrightText:'
                if key in line:
                    lines.add('Copyright ' + line.split(key, 1)[1].strip())
    return sorted(lines)


def copyright_notices(path):
    """the "Copyright <year>" and "Copyright (c) <year>" lines of a file"""
    lines = []
    for line in read(path).splitlines():
        text = line.strip().lstrip('/*# ').strip()
        if re.match(r'Copyright (\(c\) )?\d', text) and text not in lines:
            lines.append(text)
    if not lines:
        fail(f'{path} has no copyright line')
    return lines


def heading(title):
    return f'\n{title}\n' + '=' * len(title) + '\n\n'


def entry(name, version, url, spdx, where, body):
    title = f'{name} {version}' if version else name
    head = [RULE, title, url, f'SPDX-License-Identifier: {spdx}',
            f'Used in: {where}', THIN]
    return '\n'.join(head) + '\n' + body.rstrip('\n') + '\n'


def summary_rows(root, backend=None):
    rows = []
    for c in COMPONENTS:
        if backend and c.get('backends', ['kernel', 'fuse']).count(backend) == 0:
            continue
        _, version = resolve(root, c)
        rows.append((c['name'], version, c['spdx']))
    names = {r[0] for r in rows}
    for a in ADAPTED:
        if backend and a.get('backends', ['kernel', 'fuse']).count(backend) == 0:
            continue
        if a['name'] not in names:
            rows.append((a['name'], '-', a['spdx']))
    rows.sort(key=lambda r: r[0].lower())
    return rows


def notices(root):
    check_manifest(root)
    out = []
    out.append('''\
uenv: third-party notices

This file is generated by meson-scripts/third-party-notices.py: do not edit
it by hand.

uenv is distributed under the BSD-3-Clause licence in LICENSE. Its binaries,
uenv, squashfs-mount and the Slurm plugin libslurm-uenv-mount.so, contain the
components below, each under its own licence. What is marked "fuse builds
only" is not in builds that use the kernel mount backend.

''')
    rows = summary_rows(root)
    width = max(len(r[0]) for r in rows) + 2
    vwidth = max(len(r[1]) for r in rows) + 2
    for name, version, spdx in rows:
        out.append(f'  {name:<{width}}{version:<{vwidth}}{spdx}\n')
    out.append('\n')

    for c in sorted(COMPONENTS, key=lambda c: c['name'].lower()):
        directory, version = resolve(root, c)
        if not os.path.isdir(directory):
            fail(f'{os.path.relpath(directory, root)} has not been extracted: '
                 'run `meson subprojects download`')
        parts = []
        if c.get('note'):
            parts.append(c['note'] + '\n')
        if c.get('copyright_from'):
            lines = copyright_lines(os.path.join(directory,
                                                 c['copyright_from']))
            parts.append('The files of this component name these copyright '
                         'holders:\n\n' +
                         ''.join(f'  {line}\n' for line in lines))
        if c.get('copyright_in'):
            lines = copyright_notices(os.path.join(directory,
                                                   c['copyright_in']))
            parts.append(''.join(f'{line}\n' for line in lines))
        for f in c.get('files', []):
            parts.append(read(os.path.join(directory, f)))
        if c.get('text'):
            parts.append(c['text'])
        out.append(entry(c['name'], version, c['url'], c['spdx'], used_in(c),
                         '\n'.join(parts)))
        out.append('\n')

    out.append(heading('Code adapted from other projects'))
    for a in ADAPTED:
        body = f'{a["where"]}: {a["what"]}\n'
        if a.get('text_from'):
            body += '\n' + leading_comment(os.path.join(root, a['text_from']))
        out.append(entry(a['name'], None, a['url'], a['spdx'], used_in(a),
                         body))
        out.append('\n')

    out.append(heading('Not part of the binaries'))
    out.append(NOT_SHIPPED + '\n')

    out.append(heading('Acknowledgements (no licence obligation)'))
    out.append(read(os.path.join(root, 'ACKNOWLEDGEMENTS.md')))
    return ''.join(out)


def cpp_string(name, text):
    delim = '__uenv_license__'
    if f'){delim}"' in text:
        fail(f'the text of {name} contains the raw string delimiter')
    return f'constexpr std::string_view {name} = R"{delim}({text}){delim}";\n'


def header(root, backend, output):
    if backend not in ('kernel', 'fuse'):
        fail(f'unknown backend {backend}')
    check_manifest(root)
    rows = summary_rows(root, backend)
    lines = [
        '// The licence notices compiled into uenv, generated by',
        '// meson-scripts/third-party-notices.py: do not edit this file.',
        '#pragma once',
        '',
        '#include <array>',
        '#include <string_view>',
        '',
        'namespace uenv::license_notices {',
        '',
        'struct component {',
        '    std::string_view name;',
        '    std::string_view version;',
        '    std::string_view spdx;',
        '};',
        '',
        '// the components in this build',
        f'constexpr std::array<component, {len(rows)}> components{{{{',
    ]
    for name, version, spdx in rows:
        lines.append(f'    {{"{name}", "{version}", "{spdx}"}},')
    lines += ['}};', '']
    text = '\n'.join(lines) + '\n'
    text += cpp_string('license', read(os.path.join(root, 'LICENSE')))
    text += cpp_string('third_party',
                       read(os.path.join(root, 'THIRD-PARTY-NOTICES')))
    text += '\n} // namespace uenv::license_notices\n'
    with open(output, 'w', encoding='utf-8') as f:
        f.write(text)


def main(argv):
    if len(argv) == 3 and argv[1] == 'notices':
        sys.stdout.write(notices(argv[2]))
    elif len(argv) == 5 and argv[1] == 'header':
        header(argv[2], argv[3], argv[4])
    else:
        fail('usage: third-party-notices.py notices ROOT\n'
             '       third-party-notices.py header ROOT BACKEND OUTPUT')


main(sys.argv)
