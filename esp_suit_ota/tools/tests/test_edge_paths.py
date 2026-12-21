# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Paths the other tests do not reach: rare errors, malformed input, and the Windows branches of the
key file locking, simulated here so that every line of the tool runs in CI on any system."""
import errno
import json
import os
import runpy
import sys
import types

import pytest

from conftest import run_cli
from test_verify import _env, _resign, _with_sequences

from esp_suit_tool import cbor, cli, codes, cose, ids, keys, release
from esp_suit_tool import codes as C
from esp_suit_tool.dump import dump
from esp_suit_tool.envelope import entry_offsets
from esp_suit_tool.verify import verify


@pytest.fixture
def built(workdir):
    return release.build(release.load(str(workdir / 'release.json')))


def _spec(**over):
    s = {'sequence_number': 1, 'vendor': 'e.com', 'class': 'c',
         'components': [{'id': ['a'], 'digest': '00' * 32, 'size': 1}], 'signing': {'keys': ['k.pem']}}
    s.update(over)
    return s


# ---------- the command line ----------

def test_verify_of_something_that_is_not_an_envelope_prints_no_summary(tmp_path):
    (tmp_path / 'junk.suit').write_bytes(b'\x00\x01')
    r = run_cli('verify', 'junk.suit', '--skip-signature', cwd=tmp_path)
    assert r.returncode == 1 and 'FAIL' in r.stdout and 'sequence' not in r.stdout


def test_json_summary_refuses_what_it_cannot_write():
    assert cli._json_bytes(b'\x01\x02') == '0102'
    with pytest.raises(TypeError, match='object is not JSON serializable'):
        cli._json_bytes(object())


def test_the_cli_module_runs_as_a_script(monkeypatch):
    monkeypatch.setattr(sys, 'argv', ['esp-suit', '--help'])
    sys.modules.pop('esp_suit_tool.cli', None)
    with pytest.raises(SystemExit) as e:
        runpy.run_module('esp_suit_tool.cli', run_name='__main__')
    assert e.value.code == 0


# ---------- COSE ----------

def test_a_raw_key_off_the_curve_verifies_nothing():
    assert cose._check_one(codes.ESP256, b'tbs', bytes(64), b'\x04' + bytes(64)) is False


def test_an_algorithm_with_no_verifier_verifies_nothing():
    assert cose._check_one(-99999, b'tbs', bytes(64), b'key') is False


# ---------- inspect ----------

def test_inspect_names_tags_run_sequence_unknown_common_keys_and_extensions(built, spec_key):
    shared = cbor.loads(cbor.loads(cbor.loads(_env(built.envelope)[C.ENV_MANIFEST])[C.MAN_COMMON])[C.COMMON_SHARED])
    shared = shared + [C.RUN_SEQUENCE, cbor.dumps([C.TRY_EACH, [None]])]
    shared[shared.index(C.OVERRIDE) + 1][C.P_VENDOR] = ids.pen(41381)
    env = _with_sequences(built, spec_key, shared=shared)
    e = _env(env)
    man = cbor.loads(e[C.ENV_MANIFEST])
    common = cbor.loads(man[C.MAN_COMMON])
    common[99] = 'odd'
    man[C.MAN_COMMON] = cbor.dumps(common)
    env = _resign(spec_key, cbor.dumps(man), e, over={77: 'extension'})
    text = dump(env)
    assert '112(' in text, 'the cbor-pen tag is shown as a tag'
    assert '/ directive-run-sequence / 32, << [' in text
    assert '/ 99 / 99: "odd"' in text
    assert '/ extension / 77: "extension"' in text


def test_entry_offsets_take_an_untagged_envelope(built):
    tagged = entry_offsets(built.envelope)
    untagged = cbor.dumps(_env(built.envelope))
    shift = len(built.envelope) - len(untagged)
    assert {k: v['offset'] - shift for k, v in tagged.items()} == \
        {k: v['offset'] for k, v in entry_offsets(untagged).items()}


def test_pen_number_of_something_that_is_not_a_pen():
    assert ids.pen_number(b'x') is None and ids.pen_number(cbor.Tag(111, b'\x01')) is None
    assert ids.pen_number(cbor.Tag(codes.PEN_TAG, b'')) is None


# ---------- key files ----------

def test_write_private_file_closes_its_descriptor_when_wrapping_it_fails(tmp_path, monkeypatch):
    closed = []
    real_close = os.close
    monkeypatch.setattr(keys.os, 'fdopen', lambda *a, **k: (_ for _ in ()).throw(OSError('no file object')))
    monkeypatch.setattr(keys.os, 'close', lambda fd: (closed.append(fd), real_close(fd)))
    with pytest.raises(OSError, match='no file object'):
        keys.write_private_file(str(tmp_path / 'k.bin'), b'secret')
    assert closed and not list(tmp_path.iterdir())


class _FakeMsvcrt(types.ModuleType):
    """msvcrt.locking as Windows has it: LK_LOCK gives up with OSError after a while."""
    LK_LOCK, LK_UNLCK = 1, 0

    def __init__(self):
        super().__init__('msvcrt')
        self.calls = []

    def locking(self, fd, mode, n):
        self.calls.append(mode)
        if mode == self.LK_LOCK and self.calls.count(self.LK_LOCK) == 1:
            raise OSError(errno.EDEADLK, 'timed out, try again')


def test_the_windows_lock_waits_and_releases(tmp_path, monkeypatch):
    fake = _FakeMsvcrt()
    monkeypatch.setitem(sys.modules, 'msvcrt', fake)
    monkeypatch.setattr(keys, '_WINDOWS', True)
    with keys._locked(str(tmp_path / 'h.key')):
        pass
    keys._fsync_dir(str(tmp_path / 'h.key'))          # no directory handle on Windows: nothing to do
    assert fake.calls == [fake.LK_LOCK, fake.LK_LOCK, fake.LK_UNLCK], 'retried after the time-out, then released'


def test_an_hss_key_whose_file_vanished_does_not_sign(tmp_path):
    run_cli('keygen', 'h.key', '--type', 'hss-lms', '--hss-levels', '1', '--lms-height', '5', cwd=tmp_path)
    key = keys.load_any(str(tmp_path / 'h.key'))
    os.unlink(tmp_path / 'h.key')
    with pytest.raises(keys.KeyFileError, match='h.key'):
        key.sign(b'manifest')


@pytest.mark.parametrize('call, said', [
    (lambda: keys.hss_public(b'not a key'), 'not an HSS-LMS public key'),
    (lambda: keys.anchor(object()), 'no anchor for a object'),
])
def test_key_helpers_refuse_what_they_cannot_use(call, said):
    with pytest.raises(keys.KeyFileError, match=said):
        call()


def test_a_pem_file_that_holds_no_key_is_refused(tmp_path):
    (tmp_path / 'c.pem').write_text('-----BEGIN SOMETHING-----\nAAAA\n-----END SOMETHING-----\n')
    with pytest.raises(keys.KeyFileError, match='a PEM file, but not an unencrypted private or public key'):
        keys.load_any(str(tmp_path / 'c.pem'))


def test_load_public_wants_an_ec_key(tmp_path):
    run_cli('keygen', 'e.pem', '--type', 'ed25519', cwd=tmp_path)
    with pytest.raises(keys.KeyFileError, match='not an EC key'):
        keys.load_public(str(tmp_path / 'e.pem'))
    run_cli('keygen', 'p.pem', cwd=tmp_path)
    private = keys.load_private(str(tmp_path / 'p.pem'))
    assert keys.anchor(keys.load_public(str(tmp_path / 'p.pem'))) == keys.anchor(private.public_key())


def test_raw_bytes_that_are_no_known_public_key():
    assert keys.as_hss_public(b'x' * 60) is None
    with pytest.raises(keys.KeyFileError):
        keys.ec_point(b'\x04' + bytes(64))                     # a 65-byte point off the curve is no anchor
    assert keys.as_x25519_public(keys.generate('ed25519')) is None
    x = keys.generate('x25519')
    assert keys.anchor(keys.as_x25519_public(x)) == keys.anchor(x.public_key())


# ---------- release descriptions ----------

@pytest.fixture
def enc_dir(tmp_path):
    keys.write_private(keys.generate(), str(tmp_path / 'k.pem'))
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(keys.generate().public_key()))
    (tmp_path / 'p.bin').write_bytes(b'payload' * 10)
    return tmp_path


@pytest.mark.parametrize('spec, said', [
    (_spec(components=[{'id': ['a', {'hex': 5}], 'digest': '00' * 32, 'size': 1}]), 'is a hex string'),
    (_spec(text={'en': 'words'}), 'maps a language tag to an object of fields'),
    (_spec(components=[{'digest': '00' * 32, 'size': 1}]), 'component 1 has no "id"'),
    (_spec(components=[{'id': ['a'], 'slots': ['s0', 's1']}]), 'slot 0 is an object of keys and values, not text'),
])
def test_rare_release_errors(enc_dir, spec, said):
    with pytest.raises(release.ReleaseError, match=said):
        release.from_spec(spec, str(enc_dir))


def test_a_release_without_components_is_refused(enc_dir):
    spec = _spec()
    del spec['components']
    with pytest.raises(release.ReleaseError, match='has no "components"'):
        release.from_spec(spec, str(enc_dir))


def test_sixteen_encrypted_components_leave_no_room_for_staging(enc_dir):
    comps = [{'id': [f'c{n}'], 'file': 'p.bin', 'uri': f'p{n}.bin'} for n in range(release.MAX_COMPONENTS)]
    spec = _spec(components=comps, encryption={'recipient': 'dev.bin'})
    with pytest.raises(release.ReleaseError, match='with the staging component'):
        release.from_spec(spec, str(enc_dir))


def test_fetch_arguments_reach_the_staged_fetch(enc_dir):
    spec = _spec(components=[{'id': ['a'], 'file': 'p.bin', 'uri': 'p.bin', 'fetch_args': '01ff'}],
                 encryption={'recipient': 'dev.bin'})
    (enc_dir / 'r.json').write_text(json.dumps(spec))
    env = release.build(release.load(str(enc_dir / 'r.json'))).envelope
    install = cbor.loads(cbor.loads(_env(env)[C.ENV_MANIFEST])[C.MAN_INSTALL])
    fetch = next(arg for cmd, arg in zip(install[::2], install[1::2])
                 if cmd == C.OVERRIDE and C.P_URI in arg)
    assert fetch[C.P_FETCH_ARGS] == b'01ff'


# ---------- verify ----------

def test_a_try_each_branch_that_is_not_a_sequence_fails(built, spec_key, spec_pub):
    shared = cbor.loads(cbor.loads(cbor.loads(_env(built.envelope)[C.ENV_MANIFEST])[C.MAN_COMMON])[C.COMMON_SHARED])
    r = verify(_with_sequences(built, spec_key, shared=shared + [C.TRY_EACH, [5]]), [spec_pub])
    assert any('try-each takes two or more sequences' in c.detail for c in r.failed())


def test_an_expected_vendor_that_the_manifest_never_sets_fails(built, spec_key, spec_pub):
    shared = cbor.loads(cbor.loads(cbor.loads(_env(built.envelope)[C.ENV_MANIFEST])[C.MAN_COMMON])[C.COMMON_SHARED])
    for cmd, arg in zip(shared[::2], shared[1::2]):
        if cmd == C.OVERRIDE:
            arg.pop(C.P_VENDOR)             # every component sets its own
    r = verify(_with_sequences(built, spec_key, shared=shared), [spec_pub], vendor=bytes(16))
    assert ('vendor identifier', False, 'the manifest sets no vendor identifier') in \
        [(c.name, c.ok, c.detail) for c in r.checks]


def test_a_staged_fetch_without_a_digest_still_checks_the_size(enc_dir, spec_key, spec_pub):
    spec = _spec(components=[{'id': ['a'], 'file': 'p.bin', 'uri': 'p.bin'}], encryption={'recipient': 'dev.bin'},
                 signing={'keys': ['k.pem']})
    (enc_dir / 'r.json').write_text(json.dumps(spec))
    rel = release.load(str(enc_dir / 'r.json'))
    b = release.build(rel)
    install = cbor.loads(cbor.loads(_env(b.envelope)[C.ENV_MANIFEST])[C.MAN_INSTALL])
    fetch = next(arg for cmd, arg in zip(install[::2], install[1::2]) if cmd == C.OVERRIDE and C.P_URI in arg)
    fetch.pop(C.P_DIGEST)
    fetch[C.P_SIZE] += 1
    env = _with_sequences(b, spec_key, install=install)
    data = release.fetched_payloads(rel)[0][1]     # the ciphertext of this build
    r = verify(env, [spec_pub], {'p.bin': data})
    assert any(c.name == 'payload "p.bin"' and c.ok is False and 'bytes fetched, the manifest says' in c.detail
               for c in r.checks), [(c.name, c.detail) for c in r.checks]
