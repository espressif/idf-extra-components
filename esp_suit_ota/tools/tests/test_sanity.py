# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Quick checks that the tool is usable at all: it starts, reports itself, and does a whole release."""
import ast
import json
import os
import re
import subprocess
import sys

import pytest

import esp_suit_tool
from esp_suit_tool.cli import parser

from conftest import TOOLS, run_cli

COMMANDS = ['keygen', 'anchor', 'ids', 'create', 'verify', 'inspect']


def test_the_package_version_matches_pyproject():
    text = open(os.path.join(TOOLS, 'pyproject.toml')).read()
    assert re.search(r'^version = "([^"]+)"', text, re.M).group(1) == esp_suit_tool.__version__


def test_the_parser_lists_every_command():
    choices = parser()._subparsers._group_actions[0].choices
    assert sorted(choices) == sorted(COMMANDS)


@pytest.mark.parametrize('cmd', COMMANDS)
def test_every_command_has_help(cmd):
    r = run_cli(cmd, '--help')
    assert r.returncode == 0
    assert 'usage: esp-suit ' + cmd in r.stdout


def test_it_runs_as_a_module():
    r = subprocess.run([sys.executable, '-m', 'esp_suit_tool', '--help'], cwd=TOOLS, capture_output=True, text=True)
    assert r.returncode == 0 and 'create' in r.stdout


def test_no_command_is_a_usage_error():
    r = run_cli()
    assert r.returncode == 2
    assert 'usage' in r.stderr


def test_it_imports_only_its_declared_dependencies():
    allowed = {'cbor2', 'cryptography', 'pyhsslms', 'esp_suit_tool'} | set(sys.stdlib_module_names)
    pkg = os.path.join(TOOLS, 'esp_suit_tool')
    for name in os.listdir(pkg):
        if not name.endswith('.py'):
            continue
        tree = ast.parse(open(os.path.join(pkg, name)).read())
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                mods = [a.name for a in node.names]
            elif isinstance(node, ast.ImportFrom) and node.level == 0:
                mods = [node.module]
            else:
                continue
            for m in mods:
                assert m.split('.')[0] in allowed, f'{name} imports {m}'


def test_a_whole_release_from_scratch(tmp_path):
    """The commands a user runs, in order, each one exiting 0."""
    def ok(*args):
        r = run_cli(*args, cwd=tmp_path)
        assert r.returncode == 0, f'{args}: {r.stdout}{r.stderr}'
        return r.stdout

    ok('keygen', 'sign.pem', '--anchor', 'anchor.bin')
    ok('keygen', 'dev.pem', '--anchor', 'dev_pub.bin', '--scalar', 'dev_key.bin')
    ok('ids', '--vendor', 'example.com', '--class', 'sanity', '-o', 'suit_identity.h')
    assert os.path.getsize(tmp_path / 'anchor.bin') == 65
    assert os.path.getsize(tmp_path / 'dev_key.bin') == 32
    assert 'class_uuid' in (tmp_path / 'suit_identity.h').read_text()

    (tmp_path / 'app.bin').write_bytes(bytes([0xE9]) + os.urandom(3000))
    (tmp_path / 'cfg.bin').write_bytes(b'CFG-' + bytes(32))
    (tmp_path / 'release.json').write_text(json.dumps({
        'sequence_number': 1, 'vendor': 'example.com', 'class': 'sanity',
        'components': [{'id': ['esp32c5', 'app'], 'file': 'app.bin', 'uri': 'app.bin'},
                       {'id': ['esp32c5', 'cfg'], 'file': 'cfg.bin', 'uri': '#cfg'}],
        'encryption': {'recipient': 'dev_pub.bin'},
        'signing': {'keys': ['sign.pem']},
    }))
    ok('create', 'release.json')
    out = ok('verify', 'release.suit', '--key', 'anchor.bin', '--vendor', 'example.com', '--class', 'sanity',
             '--recipient-key', 'dev.pem', '--payload-dir', 'release.payloads')
    assert 'FAIL' not in out
    summary = json.loads(ok('inspect', 'release.suit', '--json'))
    assert summary['sequence_number'] == 1
    assert len([c for c in summary['components'] if not c.get('staging')]) == 2
    assert [c['id'] for c in summary['components'] if c.get('staging')] == [['staging']]
    assert 'manifest-sequence-number' in ok('inspect', 'release.suit')
