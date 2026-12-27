#!/usr/bin/env python3
# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

# Print the table "reference" of test/unit/jcs.cpp: the expected output of
# each input, from the RFC 8785 implementation in the Python package rfc8785
# (Trail of Bits). The tests do not run this script. To check the table:
#
#   python3 -m venv /tmp/jcs && /tmp/jcs/bin/pip install rfc8785
#   /tmp/jcs/bin/python3 test/unit/jcs_reference.py
#
# and compare the output with the table.
#
# Each input is ASCII JSON text, with \u escapes for the other characters, so
# that nlohmann::json and Python parse the same value.

import json

import rfc8785

cases = [
    ("RFC 8785 3.2.2, literals and strings",
     r'''{"literals": [null, true, false], "string": "\u20ac$\u000F\u000aA'\u0042\u0022\u005c\\\"\/"}'''),
    ("RFC 8785 3.2.3, the order of keys",
     r'''{"\u20ac": "Euro Sign", "\r": "Carriage Return", "\ufb33": "Hebrew Letter Dalet With Dagesh", "1": "One", "\ud83d\ude00": "Emoji: Grinning Face", "\u0080": "Control", "\u00f6": "Latin Small Letter O With Diaeresis"}'''),
    ("keys above U+FFFF sort before U+E000 to U+FFFF",
     r'''{"\uffff": 1, "\ud800\udc00": 2, "\ue000": 3, "\ud7ff": 4, "\udbff\udfff": 5, "z": 6}'''),
    ("keys that are prefixes of other keys",
     r'''{"ab": 1, "a": 2, "": 3, "aa": 4, "b": 5, "A": 6}'''),
    ("each control character",
     '"' + "".join("\\u%04x" % c for c in range(0x20)) + '"'),
    ("characters that are not escaped",
     r'''["\u007f", "\u0080", "\u2028", "\u2029", "\ufeff", "\ud83d\ude00", "/", "'", "<>&"]'''),
    ("escapes in the input",
     r'''"\"\\\/\b\f\n\r\t\u0041\u00e9"'''),
    ("integers",
     r'''[0, -0, 1, -1, 4046512128, 9007199254740991, -9007199254740991]'''),
    ("floats with an integral value",
     r'''[1.0, -0.0, 1e2, 1E2, 2.5e1, 9007199254740991.0]'''),
    ("empty values and nesting",
     r'''{"o": {}, "a": [], "s": "", "n": [[[{"b": {"d": [1], "c": null}}]]]}'''),
    ("whitespace in the input",
     ' \n\t{ "b" :\r\n[ 1 , 2 ] ,\n "a" : { } }\n '),
    ("an OCI image config",
     r'''{"mediaType": "application/vnd.oci.image.config.v1+json", "config": {"Env": ["PATH=/usr/bin"], "Labels": {"org.cscs.uenv.name": "prgenv-gnu", "org.cscs.uenv.version": "24.11"}}, "rootfs": {"type": "layers", "diff_ids": ["sha256:0000000000000000000000000000000000000000000000000000000000000000"]}, "architecture": "arm64", "os": "linux", "size": 4046512128}'''),
]


def escape(c: str) -> str:
    o = ord(c)
    if o < 0x80:
        return "\\%03o" % o
    if o <= 0xffff:
        return "\\u%04x" % o
    return "\\U%08x" % o


def cpp_string(s: str) -> str:
    """C++ string literals for the UTF-8 bytes of s: printable ASCII in raw
    literals, and each other character as an escape in a literal of its own,
    so that no character is invisible."""
    parts = []
    run = ""
    for c in s:
        if 0x20 <= ord(c) < 0x7f:
            run += c
            continue
        if run:
            parts.append('R"json(' + run + ')json"')
            run = ""
        if parts and not parts[-1].startswith("R"):
            parts[-1] = parts[-1][:-1] + escape(c) + '"'
        else:
            parts.append('"' + escape(c) + '"')
    if run or not parts:
        parts.append('R"json(' + run + ')json"')
    return " ".join(parts)


for name, text in cases:
    out = rfc8785.dumps(json.loads(text)).decode("utf-8")
    print("    {")
    print(f'        "{name}",')
    print(f"        {cpp_string(text)},")
    print(f"        {cpp_string(out)},")
    print("    },")
