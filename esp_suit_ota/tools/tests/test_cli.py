# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""The esp-suit command line, run the way a user runs it."""
import json
import os
import stat
import subprocess
import sys

import pytest

from conftest import TOOLS, run_cli

from esp_suit_tool import ids, keys


def test_help_lists_every_command():
    out = run_cli('--help').stdout
    for cmd in ('keygen', 'anchor', 'ids', 'create', 'verify', 'inspect'):
        assert cmd in out


def test_keygen(tmp_path):
    r = run_cli('keygen', tmp_path / 'k.pem', '--anchor', tmp_path / 'a.bin')
    assert r.returncode == 0, r.stderr
    assert stat.S_IMODE(os.stat(tmp_path / 'k.pem').st_mode) == 0o600
    anchor = (tmp_path / 'a.bin').read_bytes()
    assert len(anchor) == 65 and anchor[0] == 0x04
    r = run_cli('keygen', tmp_path / 'k.pem')
    assert r.returncode == 2 and 'exists' in r.stderr
    assert run_cli('keygen', tmp_path / 'k.pem', '--force').returncode == 0


def test_anchor(tmp_path, workdir):
    r = run_cli('anchor', workdir / 'key.pem', '-o', tmp_path / 'a.bin', '--c-array', 'anchor')
    assert r.returncode == 0, r.stderr
    assert 'static const uint8_t anchor[65]' in r.stdout
    assert run_cli('anchor', tmp_path / 'a.bin').stdout.strip() == (tmp_path / 'a.bin').read_bytes().hex()


def test_ids(tmp_path):
    r = run_cli('ids', '--vendor', 'arm.com', '--class', 'x', '-o', tmp_path / 'id.h')
    assert r.returncode == 0, r.stderr
    header = (tmp_path / 'id.h').read_text()
    assert '0xfa, 0x6b, 0x4a, 0x53' in header and 'class_uuid[16]' in header
    r = run_cli('ids', '--pen', '41381', '--class', 'x')
    assert 'vendor_pen = 41381' in r.stdout
    assert run_cli('ids', '--class', 'x').returncode == 2


def test_create_verify_inspect(workdir):
    r = run_cli('create', 'release.json', cwd=workdir)
    assert r.returncode == 0, r.stderr
    assert (workdir / 'release.suit').exists()
    info = json.loads((workdir / 'release.info.json').read_text())
    assert info['sequence_number'] == 7 and len(info['components']) == 2

    r = run_cli('verify', 'release.suit', '--key', 'key.pem', '--payload', 'app.bin=app.bin',
                '--vendor', 'espressif.com', '--class', 'tool-test', cwd=workdir)
    assert r.returncode == 0, r.stdout
    assert 'ok    signature' in r.stdout

    r = run_cli('inspect', 'release.suit', cwd=workdir)
    assert r.returncode == 0 and 'directive-try-each' in r.stdout and '"#cfg"' in r.stdout
    r = run_cli('inspect', 'release.suit', '--json', cwd=workdir)
    assert json.loads(r.stdout)['components'][1]['uri'] == '#cfg'


def test_verify_fails_on_a_changed_payload(workdir):
    run_cli('create', 'release.json', cwd=workdir)
    (workdir / 'bad.bin').write_bytes((workdir / 'app.bin').read_bytes()[:-1])
    r = run_cli('verify', 'release.suit', '--key', 'key.pem', '--payload', 'app.bin=bad.bin', cwd=workdir)
    assert r.returncode == 1 and 'FAIL  payload "app.bin"' in r.stdout


def test_verify_without_a_key_fails_unless_asked_to_skip_the_signature(workdir):
    """Review finding: verify exited 0 with no key, so a release check without --key passed
    anything. It fails now; --skip-signature checks the rest on purpose, and says so."""
    run_cli('create', 'release.json', cwd=workdir)
    r = run_cli('verify', 'release.suit', cwd=workdir)
    assert r.returncode == 1 and 'FAIL  signature: no --key or --mac-key given' in r.stdout
    r = run_cli('verify', 'release.suit', '--skip-signature', cwd=workdir)
    assert r.returncode == 0 and 'skip  signature' in r.stdout and 'signature was not checked' in r.stdout
    r = run_cli('verify', 'release.suit', '--skip-signature', '--key', 'key.pem', cwd=workdir)
    assert r.returncode == 0 and 'ok    signature' in r.stdout and 'signature was not checked' not in r.stdout


def test_a_public_anchor_cannot_make_a_release(workdir):
    """Review finding: create with the anchor s.pub made an HMAC MAC, and verify --key s.pub said
    ok. The anchor is public, so anyone could have made such a release."""
    assert run_cli('anchor', 'key.pem', '-o', 's.pub', cwd=workdir).returncode == 0
    r = run_cli('create', 'release.json', '--key', 's.pub', cwd=workdir)
    assert r.returncode == 2 and 'raw key file signs nothing' in r.stderr
    r = run_cli('create', 'release.json', '--key', 's.pub', '--alg', 'HMAC-256', cwd=workdir)
    assert r.returncode == 2 and 'raw key file signs nothing' in r.stderr
    assert not (workdir / 'release.suit').exists()


@pytest.mark.parametrize('kind', ['ed25519', 'x25519'])
def test_a_32_byte_anchor_is_never_an_hmac_secret(workdir, kind):
    """Review finding: a 32-byte Ed25519 or X25519 anchor cannot be told from a raw 32-byte
    secret, so it was accepted as the HMAC key, and anyone with the anchor could make the MAC.
    A secret is now only its armoured file."""
    assert run_cli('keygen', 'k.pem', '--type', kind, '--anchor', 'a.bin', cwd=workdir).returncode == 0
    assert len((workdir / 'a.bin').read_bytes()) == 32
    r = run_cli('create', 'release.json', '--key', 'a.bin', '--alg', 'HMAC-256', cwd=workdir)
    assert r.returncode == 2 and 'raw key file signs nothing' in r.stderr
    assert not (workdir / 'release.suit').exists()
    run_cli('keygen', 'mac.key', '--type', 'hmac', cwd=workdir)
    assert run_cli('create', 'release.json', '--key', 'mac.key', cwd=workdir).returncode == 0
    r = run_cli('verify', 'release.suit', '--mac-key', 'a.bin', cwd=workdir)
    assert r.returncode == 2 and 'not taken as an HMAC secret' in r.stderr


def test_an_hmac_secret_file_is_armoured_and_the_device_gets_the_raw_bytes(workdir):
    r = run_cli('keygen', 'mac.key', '--type', 'hmac', '--device-secret', 'mac.bin', cwd=workdir)
    assert r.returncode == 0, r.stderr
    text = (workdir / 'mac.key').read_text()
    assert text.startswith(keys.HMAC_ARMOUR[0]) and text.rstrip().endswith(keys.HMAC_ARMOUR[1])
    raw = (workdir / 'mac.bin').read_bytes()
    assert len(raw) == 32 and keys.load_any(str(workdir / 'mac.key')) == raw
    assert stat.S_IMODE(os.stat(workdir / 'mac.bin').st_mode) == 0o600
    # the raw copy is for the device only: the tool never takes it as a secret
    r = run_cli('create', 'release.json', '--key', 'mac.bin', '--alg', 'HMAC-256', cwd=workdir)
    assert r.returncode == 2 and 'raw key file signs nothing' in r.stderr
    r = run_cli('keygen', 'k.pem', '--device-secret', 'x.bin', cwd=workdir)
    assert r.returncode == 2 and '--type hmac' in r.stderr
    for body, reason in (('!!not base64!!', 'not base64'), ('AAAA', 'at least 32 bytes')):
        (workdir / 'bad.key').write_text(f'{keys.HMAC_ARMOUR[0]}\n{body}\n{keys.HMAC_ARMOUR[1]}\n')
        r = run_cli('create', 'release.json', '--key', 'bad.key', cwd=workdir)
        assert r.returncode == 2 and reason in r.stderr, r.stderr
    (workdir / 'bad.key').write_text(f'{keys.HMAC_ARMOUR[0]}\nAAAA\n')
    r = run_cli('create', 'release.json', '--key', 'bad.key', cwd=workdir)
    assert r.returncode == 2 and 'not an HMAC-256 secret file' in r.stderr


def test_hmac_release_is_checked_with_mac_key_only(workdir):
    assert run_cli('keygen', 'mac.key', '--type', 'hmac', cwd=workdir).returncode == 0
    r = run_cli('create', 'release.json', '--key', 'mac.key', '--alg', 'HMAC-256', cwd=workdir)
    assert r.returncode == 0, r.stderr
    r = run_cli('verify', 'release.suit', '--mac-key', 'mac.key', cwd=workdir)
    assert r.returncode == 0 and 'ok    signature' in r.stdout, r.stdout
    r = run_cli('verify', 'release.suit', '--key', 'mac.key', cwd=workdir)
    assert r.returncode == 2 and 'give it with --mac-key' in r.stderr
    assert run_cli('keygen', 'other.key', '--type', 'hmac', cwd=workdir).returncode == 0
    assert run_cli('verify', 'release.suit', '--mac-key', 'other.key', cwd=workdir).returncode == 1


def test_mac_key_refuses_what_is_not_an_hmac_secret(workdir):
    run_cli('create', 'release.json', cwd=workdir)
    assert run_cli('anchor', 'key.pem', '-o', 's.pub', cwd=workdir).returncode == 0
    (workdir / 'raw.key').write_bytes(os.urandom(32))
    for path, reason in (('s.pub', 'not taken as an HMAC secret'), ('key.pem', 'not a PEM key'),
                         ('raw.key', 'not taken as an HMAC secret')):
        r = run_cli('verify', 'release.suit', '--mac-key', path, cwd=workdir)
        assert r.returncode == 2 and reason in r.stderr, (path, r.stderr)
    r = run_cli('verify', 'release.suit', '--mac-key', 'mac.key', cwd=workdir)
    assert r.returncode == 2
    # a signed release is not checked by an HMAC secret
    assert run_cli('keygen', 'mac.key', '--type', 'hmac', cwd=workdir).returncode == 0
    r = run_cli('verify', 'release.suit', '--mac-key', 'mac.key', cwd=workdir)
    assert r.returncode == 1 and 'FAIL  signature' in r.stdout


def test_create_options(workdir):
    r = run_cli('create', 'release.json', '-o', 'x.suit', '--sever-install', '--inline-text', '--alg', 'ES256',
                cwd=workdir)
    assert r.returncode == 0, r.stderr
    assert (workdir / 'x.info.json').exists()
    out = run_cli('inspect', 'x.suit', cwd=workdir).stdout
    assert '/ install / 20: [ -16' in out and 'ES256' in out


def test_errors_exit_2_with_a_message(workdir):
    r = run_cli('create', 'release.json', '--key', 'missing.pem', cwd=workdir)
    assert r.returncode == 2 and r.stderr.startswith('esp-suit:')
    r = run_cli('create', 'release.json', '--min-seq', '100', cwd=workdir)
    assert r.returncode == 2 and 'below the floor' in r.stderr


def test_runs_as_a_module(workdir):
    r = subprocess.run([sys.executable, '-m', 'esp_suit_tool', 'ids', '--vendor', 'arm.com', '--class', 'x'],
                       cwd=TOOLS, capture_output=True, text=True)
    assert r.returncode == 0 and str(ids.vendor_uuid('arm.com')) in r.stdout


# ---------- create writes only what passed every check, all of it or none (review finding) ----------

def _spec_with(workdir, components, name='release.json'):
    spec = json.loads((workdir / 'release.json').read_text())
    spec['components'] = components
    (workdir / name).write_text(json.dumps(spec))
    return name


def _temporaries(folder):
    return [p.name for p in folder.rglob('.*.tmp')]


def test_a_release_that_does_not_verify_writes_nothing_and_keeps_the_old_one(workdir, monkeypatch):
    from esp_suit_tool import cli
    from esp_suit_tool.verify import Report
    assert run_cli('create', 'release.json', cwd=workdir).returncode == 0
    old_suit, old_info = (workdir / 'release.suit').read_bytes(), (workdir / 'release.info.json').read_bytes()
    text = (workdir / 'release.json').read_text()
    (workdir / 'release.json').write_text(text.replace('"sequence_number": 7', '"sequence_number": 8'))
    bad = Report()
    bad.add('signature', False, 'forced')
    monkeypatch.setattr(cli, 'verify', lambda *a, **k: bad)
    monkeypatch.chdir(workdir)
    assert cli.main(['create', 'release.json', '--payload-dir', 'hosted']) == 2
    assert (workdir / 'release.suit').read_bytes() == old_suit
    assert (workdir / 'release.info.json').read_bytes() == old_info
    assert not (workdir / 'hosted').exists() and not _temporaries(workdir)


def test_two_payloads_with_one_name_write_nothing(workdir):
    """Two URIs, one file name in the payload folder."""
    name = _spec_with(workdir, [{'id': ['a'], 'file': 'app.bin', 'uri': 'x.bin'},
                                {'id': ['b'], 'file': 'cfg.bin', 'uri': 'https://cdn.example.com/x.bin'}])
    r = run_cli('create', name, '--payload-dir', 'hosted', cwd=workdir)
    assert r.returncode == 2 and 'same file name' in r.stderr
    assert not (workdir / 'release.suit').exists() and not (workdir / 'release.info.json').exists()


def test_payload_names_that_differ_only_in_case_are_refused(workdir):
    name = _spec_with(workdir, [{'id': ['a'], 'file': 'app.bin', 'uri': 'A.bin'},
                                {'id': ['b'], 'file': 'cfg.bin', 'uri': 'a.bin'}])
    r = run_cli('create', name, '--payload-dir', 'hosted', cwd=workdir)
    assert r.returncode == 2 and 'differ only in case or Unicode normalization (A.bin, a.bin)' in r.stderr
    assert not (workdir / 'release.suit').exists()


def test_the_summary_and_the_envelope_cannot_be_one_file(workdir):
    for out, info in (('same.bin', 'same.bin'), ('Rel.suit', 'rel.suit')):
        r = run_cli('create', 'release.json', '-o', out, '--info', info, cwd=workdir)
        assert r.returncode == 2 and 'would be the same file' in r.stderr, r.stderr
        assert not (workdir / out).exists()


@pytest.mark.parametrize('uri, hit', [('key.pem', 'an input of the release'),        # the signing key
                                      ('cfg.bin', 'an input of the release'),        # the payload file itself
                                      ('r2.json', 'the release description'),
                                      ('release.suit', 'the envelope'),
                                      ('KEY.PEM', 'an input of the release')])
def test_a_payload_never_overwrites_an_input_or_an_output(workdir, uri, hit):
    """Found while reviewing: "uri": "key.pem" with --payload-dir . overwrote the signing key."""
    (workdir / 'r2.json').write_text('{}')
    before = {p: (workdir / p).read_bytes() for p in ('key.pem', 'cfg.bin')}
    name = _spec_with(workdir, [{'id': ['a'], 'file': 'cfg.bin', 'uri': uri}], name='r2.json')
    out = ['-o', 'release.suit'] if uri == 'release.suit' else []
    r = run_cli('create', name, '--payload-dir', '.', *out, cwd=workdir)
    assert r.returncode == 2 and hit in r.stderr, r.stderr
    assert {p: (workdir / p).read_bytes() for p in before} == before
    assert not (workdir / 'r2.suit').exists()


def test_a_payload_folder_that_cannot_be_written_leaves_everything_as_it_was(workdir):
    if os.name == 'nt' or os.geteuid() == 0:
        pytest.skip('needs a folder this user cannot write')
    assert run_cli('create', 'release.json', cwd=workdir).returncode == 0
    old = (workdir / 'release.suit').read_bytes()
    (workdir / 'locked').mkdir()
    os.chmod(workdir / 'locked', 0o500)
    try:
        r = run_cli('create', 'release.json', '--payload-dir', 'locked', cwd=workdir)
    finally:
        os.chmod(workdir / 'locked', 0o700)
    assert r.returncode == 2
    assert (workdir / 'release.suit').read_bytes() == old
    assert not _temporaries(workdir) and not list((workdir / 'locked').iterdir())


def test_a_successful_create_leaves_no_temporary_file(workdir):
    r = run_cli('create', 'release.json', '--payload-dir', 'hosted', cwd=workdir)
    assert r.returncode == 0, r.stderr
    assert (workdir / 'hosted' / 'app.bin').read_bytes() == (workdir / 'app.bin').read_bytes()
    assert not _temporaries(workdir)


@pytest.mark.parametrize('fail_at', range(1, 6))
def test_write_all_restores_every_target_when_any_rename_fails(tmp_path, monkeypatch, fail_at):
    """Copilot: a rename that failed after an earlier one had replaced an existing file left that
    file replaced. Whichever rename fails (the five: new.bin, old.bin aside, old.bin, third.bin
    aside, third.bin), every target is as it was and no temporary file is left."""
    from esp_suit_tool import cli
    (tmp_path / 'old.bin').write_bytes(b'old')
    (tmp_path / 'third.bin').write_bytes(b'old3')
    real = os.replace
    calls = []

    def flaky(a, b):
        calls.append(b)
        if len(calls) == fail_at:
            raise OSError('rename failed')
        real(a, b)

    monkeypatch.setattr(os, 'replace', flaky)
    with pytest.raises(OSError):
        cli._write_all([(str(tmp_path / 'new.bin'), b'1'), (str(tmp_path / 'old.bin'), b'2'),
                        (str(tmp_path / 'third.bin'), b'3')])
    assert not (tmp_path / 'new.bin').exists(), 'a file this run created is removed'
    assert (tmp_path / 'old.bin').read_bytes() == b'old', 'a replaced file is put back'
    assert (tmp_path / 'third.bin').read_bytes() == b'old3'
    assert not _temporaries(tmp_path)


def test_write_all_after_ctrl_c_while_writing_leaves_targets_alone(tmp_path, monkeypatch):
    from esp_suit_tool import cli
    (tmp_path / 'a.bin').write_bytes(b'old')
    real = cli._temp_beside
    n = []

    def interrupted(*a, **k):
        n.append(1)
        if len(n) == 2:
            raise KeyboardInterrupt
        return real(*a, **k)

    monkeypatch.setattr(cli, '_temp_beside', interrupted)
    with pytest.raises(KeyboardInterrupt):
        cli._write_all([(str(tmp_path / 'a.bin'), b'new'), (str(tmp_path / 'b.bin'), b'new')])
    assert (tmp_path / 'a.bin').read_bytes() == b'old' and not (tmp_path / 'b.bin').exists()
    assert not _temporaries(tmp_path)


# ---------- verify checks every kind of vendor and class (review finding) ----------
#
# --vendor took a domain only, so a vendor_pen release could not be checked, and --class without
# --vendor was skipped silently (Copilot).

APPENDIX_CLASS = '1492af14-2569-5e48-bf42-9b2d51f2ab45'


def _pen_release(workdir, pen=41381, name='pen.json'):
    spec = json.loads((workdir / 'release.json').read_text())
    del spec['vendor']
    spec['vendor_pen'] = pen
    (workdir / name).write_text(json.dumps(spec))
    r = run_cli('create', name, cwd=workdir)
    assert r.returncode == 0, r.stderr
    return name.replace('.json', '.suit')


def _verify(workdir, envelope, *args):
    return run_cli('verify', envelope, '--key', 'key.pem', *args, cwd=workdir)


def test_a_vendor_pen_release_is_checked_with_pen(workdir):
    env = _pen_release(workdir)
    r = _verify(workdir, env, '--pen', '41381', '--class', 'tool-test')
    assert r.returncode == 0, r.stdout
    assert 'ok    vendor identifier: enterprise number 41381' in r.stdout
    assert 'ok    class identifier' in r.stdout
    r = _verify(workdir, env, '--pen', '1')
    assert r.returncode == 1
    assert 'the manifest has enterprise number 41381, expected enterprise number 1' in r.stdout
    r = _verify(workdir, env, '--pen', '41381', '--class', 'other-board')
    assert r.returncode == 1 and 'FAIL  class identifier' in r.stdout


def test_the_largest_enterprise_number_round_trips(workdir):
    env = _pen_release(workdir, pen=2 ** 32 - 1)
    r = _verify(workdir, env, '--pen', str(2 ** 32 - 1))
    assert r.returncode == 0 and f'enterprise number {2 ** 32 - 1}' in r.stdout


@pytest.mark.parametrize('pen', [-1, 2 ** 32])
def test_ids_refuses_an_enterprise_number_outside_uint32(pen):
    """The header holds it as uint32_t: a larger one was truncated there, and a negative one raised."""
    r = run_cli('ids', '--pen', str(pen), '--class', 'x')
    assert r.returncode == 2 and 'an enterprise number is from 0 to 4294967295' in r.stderr
    assert 'Traceback' not in r.stderr


def test_a_pen_and_a_domain_are_told_apart(workdir):
    env = _pen_release(workdir)
    r = _verify(workdir, env, '--vendor', 'espressif.com')
    assert r.returncode == 1 and 'names its vendor by an enterprise number: check it with --pen' in r.stdout
    run_cli('create', 'release.json', cwd=workdir)
    r = _verify(workdir, 'release.suit', '--pen', '41381')
    assert r.returncode == 1 and 'names its vendor by a UUID: check it with --vendor' in r.stdout
    r = _verify(workdir, 'release.suit', '--vendor', 'espressif.com', '--class', 'tool-test')
    assert r.returncode == 0 and 'ok    vendor identifier: UUID ' in r.stdout


def test_class_id_checks_the_class_uuid_itself(workdir):
    run_cli('create', 'release.json', cwd=workdir)
    want = ids.class_uuid(ids.vendor_uuid('espressif.com'), 'tool-test')
    for form in (str(want), want.hex):
        r = _verify(workdir, 'release.suit', '--class-id', form)
        assert r.returncode == 0 and f'ok    class identifier: UUID {want}' in r.stdout, r.stdout
    r = _verify(workdir, 'release.suit', '--class-id', APPENDIX_CLASS)
    assert r.returncode == 1 and 'FAIL  class identifier' in r.stdout


def test_every_published_example_checks_against_its_vendor_and_class(workdir):
    """The Appendix B envelopes: vendor arm.com, and a class UUID given as such."""
    from conftest import VECTORS
    for n in range(6):
        r = run_cli('verify', os.path.join(VECTORS, f'appendix_b_example{n}.suit'),
                    '--key', os.path.join(VECTORS, 'spec_public.pem'),
                    '--vendor', 'arm.com', '--class-id', APPENDIX_CLASS, cwd=workdir)
        assert r.returncode == 0, f'example {n}:\n{r.stdout}'
        assert 'ok    vendor identifier' in r.stdout and 'ok    class identifier' in r.stdout


@pytest.mark.parametrize('args, reason', [
    (['--class', 'tool-test'], '--class is hashed under the vendor'),
    (['--vendor', 'espressif.com', '--pen', '1'], 'give --vendor (a domain) or --pen'),
    (['--vendor', 'espressif.com', '--class', 'x', '--class-id', APPENDIX_CLASS],
     'give --class (a name) or --class-id'),
    (['--class-id', 'zz'], '--class-id is not hex'),
    (['--class-id', '00' * 15], '--class-id is 15 bytes; it must be 16 bytes'),
    (['--pen', '-1'], '--pen is an enterprise number from 0 to 4294967295'),
    (['--pen', str(2 ** 32)], '--pen is an enterprise number from 0 to 4294967295'),
])
def test_identity_options_that_do_not_fit_are_refused(workdir, args, reason):
    run_cli('create', 'release.json', cwd=workdir)
    r = _verify(workdir, 'release.suit', *args)
    assert r.returncode == 2 and reason in r.stderr, r.stderr


@pytest.mark.parametrize('number', [0, 1, 127, 128, 16383, 16384, 41381, 2 ** 64])
def test_an_enterprise_number_survives_cbor_pen(number):
    assert ids.pen_number(ids.pen(number)) == number
    assert ids.describe_vendor(ids.pen(number)) == f'enterprise number {number}'


# ---------- private keys are owner-only, even over an existing file (Copilot review) ----------
#
# O_CREAT with mode 0600 sets the mode of a new file only: keygen --force or --scalar over an
# existing world-readable file left the private key world-readable.

posix_only = pytest.mark.skipif(os.name == 'nt', reason='POSIX permission bits')


def _mode(path):
    return stat.S_IMODE(os.lstat(path).st_mode)


@posix_only
@pytest.mark.parametrize('kind', ['p256', 'ed25519', 'x25519', 'hss-lms', 'hmac', 'aes128kw', 'aes256kw'])
def test_keygen_force_over_a_readable_file_makes_it_private(tmp_path, kind):
    """Copilot review (r5003139388): keygen --force kept the old file's permissions."""
    key = tmp_path / 'k.key'
    key.write_bytes(b'old')
    os.chmod(key, 0o644)
    r = run_cli('keygen', key, '--type', kind, '--force', '--hss-levels', '1', '--lms-height', '5')
    assert r.returncode == 0, r.stderr
    assert _mode(key) == 0o600 and key.read_bytes() != b'old'
    left = sorted(p.name for p in tmp_path.iterdir())
    assert left == (['k.key', 'k.key.lock'] if kind == 'hss-lms' else ['k.key']), 'no temporary file left'


@posix_only
@pytest.mark.parametrize('kind', ['p256', 'x25519'])
def test_scalar_over_a_readable_file_makes_it_private(tmp_path, kind):
    scalar = tmp_path / 'device.bin'
    scalar.write_bytes(b'old')
    os.chmod(scalar, 0o666)
    r = run_cli('keygen', tmp_path / 'device.pem', '--type', kind, '--scalar', scalar, '--force')
    assert r.returncode == 0, r.stderr
    assert _mode(scalar) == 0o600 and len(scalar.read_bytes()) == 32


@posix_only
def test_a_symlink_is_replaced_not_written_through(tmp_path):
    elsewhere = tmp_path / 'public.txt'
    elsewhere.write_bytes(b'public')
    os.chmod(elsewhere, 0o644)
    link = tmp_path / 'device.bin'
    link.symlink_to(elsewhere)
    r = run_cli('keygen', tmp_path / 'device.pem', '--scalar', link, '--force')
    assert r.returncode == 0, r.stderr
    assert elsewhere.read_bytes() == b'public', 'the file the link pointed at never gets the key'
    assert not link.is_symlink() and _mode(link) == 0o600 and len(link.read_bytes()) == 32


@posix_only
def test_another_hard_link_does_not_get_the_key(tmp_path):
    key = tmp_path / 'k.pem'
    key.write_bytes(b'old')
    os.link(key, tmp_path / 'other-name')
    assert run_cli('keygen', key, '--force').returncode == 0
    assert (tmp_path / 'other-name').read_bytes() == b'old'
    assert b'PRIVATE KEY' in key.read_bytes() and _mode(key) == 0o600


def test_a_failed_write_leaves_the_old_file(tmp_path, monkeypatch):
    from esp_suit_tool import keys
    key = tmp_path / 'k.key'
    key.write_bytes(b'old key')

    def fail(*a):
        raise OSError('disk full')

    monkeypatch.setattr(os, 'fsync', fail)
    with pytest.raises(OSError, match='disk full'):
        keys.write_private_file(str(key), b'new key')
    assert key.read_bytes() == b'old key'
    assert sorted(p.name for p in tmp_path.iterdir()) == ['k.key']


@posix_only
def test_the_anchor_is_an_ordinary_public_file(tmp_path):
    assert run_cli('keygen', tmp_path / 'k.pem', '--anchor', tmp_path / 'a.bin').returncode == 0
    assert _mode(tmp_path / 'k.pem') == 0o600
    umask = os.umask(0)
    os.umask(umask)
    assert _mode(tmp_path / 'a.bin') == 0o666 & ~umask, 'the anchor is meant to be shared: the usual mode'


# ---------- P-256 is the only elliptic curve (Copilot review) ----------
#
# anchor wrote a 97-byte "anchor" for a P-384 key, and a secp256k1 key gave 65 bytes that look
# like a P-256 point and are not; a P-384 recipient crashed create with a traceback.

def _ec_files(folder, curve):
    from cryptography.hazmat.primitives import serialization as s
    from cryptography.hazmat.primitives.asymmetric import ec
    k = ec.generate_private_key(curve())
    (folder / 'k.pem').write_bytes(k.private_bytes(s.Encoding.PEM, s.PrivateFormat.PKCS8, s.NoEncryption()))
    (folder / 'k.pub').write_bytes(k.public_key().public_bytes(s.Encoding.PEM, s.PublicFormat.SubjectPublicKeyInfo))
    return k


def _other_curves():
    from cryptography.hazmat.primitives.asymmetric import ec
    return [(ec.SECP521R1, 'secp521r1'), (ec.SECP256K1, 'secp256k1'), (ec.SECP224R1, 'secp224r1')]


@pytest.mark.parametrize('curve, name', _other_curves())
@pytest.mark.parametrize('which', ['k.pem', 'k.pub'])
def test_a_key_on_another_curve_is_refused_by_every_command(workdir, curve, name, which):
    _ec_files(workdir, curve)
    said = f'{which}: an EC key on {name}; esp-suit uses P-256 (secp256r1) and P-384 (secp384r1) only'
    run_cli('create', 'release.json', cwd=workdir)
    spec = json.loads((workdir / 'release.json').read_text())
    signing = dict(spec, signing={'keys': [which]})
    recipient = dict(spec, encryption={'recipient': which})
    (workdir / 'sign.json').write_text(json.dumps(signing))
    (workdir / 'enc.json').write_text(json.dumps(recipient))
    for args in (['anchor', which, '-o', 'a.bin'],
                 ['create', 'enc.json'],
                 ['verify', 'release.suit', '--key', which],
                 ['create', 'sign.json'] if which == 'k.pem' else None,
                 ['verify', 'release.suit', '--key', 'key.pem', '--recipient-key', which]):
        if args is None:
            continue
        r = run_cli(*args, cwd=workdir)
        assert r.returncode == 2 and said in r.stderr and 'Traceback' not in r.stderr, (args, r.stderr)
    assert not (workdir / 'a.bin').exists() and not (workdir / 'enc.suit').exists()


def test_a_raw_point_that_is_not_on_p256_is_refused(workdir):
    from cryptography.hazmat.primitives import serialization as s
    from cryptography.hazmat.primitives.asymmetric import ec
    point = ec.generate_private_key(ec.SECP256K1()).public_key().public_bytes(
        s.Encoding.X962, s.PublicFormat.UncompressedPoint)
    assert len(point) == 65 and point[0] == 4, 'the same shape as a P-256 point'
    (workdir / 'k1.bin').write_bytes(point)
    spec = json.loads((workdir / 'release.json').read_text())
    (workdir / 'enc.json').write_text(json.dumps(dict(spec, encryption={'recipient': 'k1.bin'})))
    run_cli('create', 'release.json', cwd=workdir)
    for args, said in ((['anchor', 'k1.bin', '-o', 'a.bin'], 'k1.bin: 65 bytes that are not a point on P-256'),
                       (['create', 'enc.json'], 'encryption.recipient k1.bin: 65 bytes that are not a point on P-256'),
                       (['verify', 'release.suit', '--key', 'k1.bin'],
                        'k1.bin: 65 bytes that are not a point on P-256')):
        r = run_cli(*args, cwd=workdir)
        assert r.returncode == 2 and said in r.stderr and 'Traceback' not in r.stderr, (args, r.stderr)


@pytest.mark.parametrize('content, said', [(b'\x04' + bytes(64), '65 raw bytes'),
                                           (b'x' * 20, '20 raw bytes')])
def test_recipient_key_must_be_able_to_decrypt(workdir, content, said):
    (workdir / 'rk.bin').write_bytes(content)
    run_cli('create', 'release.json', cwd=workdir)
    r = run_cli('verify', 'release.suit', '--key', 'key.pem', '--recipient-key', 'rk.bin', cwd=workdir)
    assert r.returncode == 2 and said in r.stderr


def test_recipient_key_refuses_a_public_key(workdir):
    from cryptography.hazmat.primitives.asymmetric import ec
    _ec_files(workdir, ec.SECP256R1)
    (workdir / 'dev.pub').write_bytes((workdir / 'k.pub').read_bytes())
    run_cli('create', 'release.json', cwd=workdir)
    r = run_cli('verify', 'release.suit', '--key', 'key.pem', '--recipient-key', 'dev.pub', cwd=workdir)
    assert r.returncode == 2 and 'a public key; --recipient-key is the private key' in r.stderr


def test_the_helpers_refuse_another_curve_when_called_directly():
    from cryptography.hazmat.primitives.asymmetric import ec
    from esp_suit_tool import codes, encrypt, keys
    k = ec.generate_private_key(ec.SECP521R1())
    assert keys.kind_of(k) == 'EC secp521r1' and keys.kind_of(k.public_key()) == 'EC secp521r1'
    assert keys.kind_of(ec.generate_private_key(ec.SECP256R1())) == 'p256'
    with pytest.raises(keys.KeyFileError, match='no anchor for an EC key on secp521r1'):
        keys.anchor(k.public_key())
    with pytest.raises(keys.KeyFileError, match='only a P-256, P-384 or X25519 key'):
        keys.scalar(k)
    with pytest.raises(encrypt.EncryptError, match='device key is on secp521r1'):
        encrypt.encrypt_payload(b'data', k.public_key(), codes.CONTENT_ALGS['A128GCM'], codes.KW_ALGS['A128KW'])


def test_a_forged_ephemeral_point_is_an_error_not_a_crash():
    """The ephemeral key comes from the envelope, so it may be anything: off the curve, it fails
    to decrypt with a reason instead of a ValueError out of verify."""
    from esp_suit_tool import cbor, codes, encrypt, keys
    device = keys.generate()
    out = encrypt.encrypt_payload(b'payload', device.public_key())

    def forge(obj):
        if isinstance(obj, dict):
            return {k: (bytes(32) if k == codes.KEY_X and isinstance(v, bytes) else forge(v)) for k, v in obj.items()}
        if isinstance(obj, list):
            return [forge(v) for v in obj]
        if isinstance(obj, bytes):
            # only a bstr that is CBOR through and through (a header map), not random bytes such as
            # the wrapped key that happen to start like an item
            if not cbor.is_deterministic(obj):
                return obj
            inner = cbor.loads(obj)
            return cbor.dumps(forge(inner)) if isinstance(inner, (dict, list)) else obj
        if isinstance(obj, cbor.Tag):
            return cbor.Tag(obj.tag, forge(obj.value))
        return obj

    forged = cbor.dumps(forge(cbor.loads(out.info)))
    assert forged != out.info, 'the ephemeral x coordinate was found and replaced'
    with pytest.raises(encrypt.EncryptError, match='not a point on P-256'):
        encrypt.decrypt_payload(out.ciphertext, forged, device)


# ---------- review round 2 (Copilot and AdityaHPatwardhan, PR 947) ----------

@pytest.mark.parametrize('extra', [['--anchor', 'k.pem'], ['--scalar', 'k.pem'], ['--anchor', 'K.PEM'],
                                   ['--anchor', 'out.bin', '--scalar', './out.bin']])
def test_keygen_refuses_two_outputs_that_name_one_file(tmp_path, extra):
    """"keygen k.pem --anchor k.pem" wrote the private key and then replaced it with its public
    half. Paths are compared resolved and case-folded, before anything is generated."""
    r = run_cli('keygen', 'k.pem', *extra, cwd=tmp_path)
    assert r.returncode == 2 and 'name the same file' in r.stderr
    assert not list(tmp_path.iterdir()), 'nothing is written'


@pytest.mark.parametrize('link', [None, 'hard'])
def test_anchor_refuses_to_overwrite_its_own_key(workdir, link):
    """A hard link is the same file under another name, which realpath cannot see: writing the
    anchor through it truncated the private key."""
    before = (workdir / 'key.pem').read_bytes()
    out = 'key.pem'
    if link:
        os.link(workdir / 'key.pem', workdir / 'other.pem')
        out = 'other.pem'
    r = run_cli('anchor', 'key.pem', '-o', out, cwd=workdir)
    assert r.returncode == 2 and 'is the key file itself' in r.stderr
    assert (workdir / 'key.pem').read_bytes() == before


def test_create_writes_its_outputs_with_the_umask_like_any_file(workdir):
    """The envelope, its summary and the payloads are published: they used to keep the 0600 of the
    temporary files they were renamed from, so a web server running as another user could not read them."""
    before = set(os.listdir(workdir))
    old = os.umask(0o022)
    try:
        r = run_cli('create', 'release.json', cwd=workdir)
    finally:
        os.umask(old)
    assert r.returncode == 0, r.stderr
    made = [p for p in workdir.rglob('*') if p.is_file() and p.relative_to(workdir).parts[0] not in before]
    assert made
    for p in made:
        assert stat.S_IMODE(p.stat().st_mode) == 0o644, p


@pytest.mark.parametrize('data, said', [
    (b'\xff\xfe not cbor', 'is not CBOR'),
    (bytes.fromhex('a10102'), 'is not a SUIT envelope'),            # {1: 2}
    (bytes.fromhex('d86ba2024101034100'), 'is a malformed SUIT envelope'),   # 107({2: h'01', 3: h'00'})
])
def test_inspect_refuses_a_malformed_file_without_a_traceback(tmp_path, data, said):
    (tmp_path / 'x.suit').write_bytes(data)
    for args in (['inspect', 'x.suit'], ['inspect', 'x.suit', '--json']):
        # --json used to print an empty summary with exit status 0 for a malformed envelope
        r = run_cli(*args, cwd=tmp_path)
        assert r.returncode == 2 and said in r.stderr and 'Traceback' not in r.stderr, r.stderr


def test_help_names_every_kind_of_key():
    """The help texts are made from the key-kind lists, so P-384 (missing before) and any kind
    added later appear without editing them."""
    from esp_suit_tool import keys
    keygen = run_cli('keygen', '--help').stdout
    assert all(k in keygen for k in keys.KINDS)
    verify_help = ' '.join(run_cli('verify', '--help').stdout.split())
    assert all(k in verify_help for k in keys.DEVICE_KINDS + keys.KEY_WRAP_KINDS)


def test_inspect_keeps_the_traceback_of_a_bug_on_a_good_envelope(workdir, monkeypatch):
    """Only a malformed envelope turns a decoding error into a message: on one verify accepts, the
    error is a bug in the printer, and it stays visible."""
    from esp_suit_tool import cli
    assert cli.main(['create', str(workdir / 'release.json')]) == 0

    def broken(data):
        raise KeyError('bug')

    monkeypatch.setattr(cli, 'dump', broken)
    with pytest.raises(KeyError):
        cli.main(['inspect', str(workdir / 'release.suit')])


@pytest.mark.parametrize('opt', [['--vendor', 'evil */ int pwned; /*'], ['--pen', '41381']])
def test_a_name_cannot_end_the_header_comment(opt):
    """Names went into the C comment as they were: "*/" ended it and the rest became source."""
    r = run_cli('ids', *opt, '--class', 'x */ int pwned; /*')
    assert r.returncode == 0, r.stderr
    comment, rest = r.stdout.split('*/', 1)
    assert comment.startswith('/* generated by esp-suit ids') and 'pwned' not in rest


def test_inspect_refuses_an_envelope_with_a_broken_structure_even_where_it_prints(workdir, spec_key):
    """A manifest without its common member printed, and inspect (text and --json) succeeded with
    no components. A bad signature still leaves an envelope that can be inspected."""
    from esp_suit_tool import cbor, codes
    from esp_suit_tool.envelope import Signer, authentication, envelope
    run_cli('create', 'release.json', cwd=workdir)
    env = cbor.loads((workdir / 'release.suit').read_bytes()).value
    man = cbor.loads(env[codes.ENV_MANIFEST])
    del man[codes.MAN_COMMON]
    man_bytes = cbor.dumps(man)
    rest = {k: v for k, v in env.items() if k not in (codes.ENV_AUTH, codes.ENV_MANIFEST)}
    (workdir / 'bad.suit').write_bytes(envelope(authentication(man_bytes, [Signer(spec_key)]), man_bytes, extra=rest))
    for args in (['inspect', 'bad.suit'], ['inspect', 'bad.suit', '--json']):
        r = run_cli(*args, cwd=workdir)
        assert r.returncode == 2 and 'is a malformed SUIT envelope: command sequences' in r.stderr, r.stderr
    assert run_cli('inspect', 'release.suit', cwd=workdir).returncode == 0     # signature never checked here


def test_keygen_refuses_an_anchor_that_is_a_hard_link_to_the_key(workdir):
    """Only resolved names were compared: with --force, an anchor hard-linked to the key was written
    over the key's old inode, and over every backup link to it."""
    assert run_cli('keygen', 'k.pem', cwd=workdir).returncode == 0
    os.link(workdir / 'k.pem', workdir / 'backup.pem')
    before = (workdir / 'backup.pem').read_bytes()
    r = run_cli('keygen', 'k.pem', '--force', '--anchor', 'backup.pem', cwd=workdir)
    assert r.returncode == 2 and 'name the same file' in r.stderr, r.stderr
    assert (workdir / 'backup.pem').read_bytes() == before


def test_keygen_bounds_hss_levels_before_counting_signatures(workdir):
    r = run_cli('keygen', 'k.hss', '--type', 'hss-lms', '--hss-levels', '1000000000', cwd=workdir)
    assert r.returncode == 2 and '--hss-levels is 1 to 8' in r.stderr


def test_uris_that_share_a_file_name_are_fine_when_no_file_is_written(workdir):
    """The local file names were compared even with no payload folder, so two resources that differ
    in their query were refused though nothing was written."""
    name = _spec_with(workdir, [{'id': ['a'], 'file': 'app.bin', 'uri': 'fw.bin?board=app'},
                                {'id': ['b'], 'file': 'cfg.bin', 'uri': 'fw.bin?board=cfg'}])
    r = run_cli('create', name, cwd=workdir)
    assert r.returncode == 0, r.stderr
    r = run_cli('create', name, '--payload-dir', 'hosted', cwd=workdir)
    assert r.returncode == 2 and 'same file name' in r.stderr


def test_an_hss_key_lock_file_is_never_written_over(workdir):
    """The lock file an HSS-LMS signer leaves was no protected input: -o could replace it, and two
    signers would then lock different files."""
    assert run_cli('keygen', 'k.hss', '--type', 'hss-lms', '--hss-levels', '1', '--lms-height', '5',
                   cwd=workdir).returncode == 0
    (workdir / 'k.hss.lock').write_bytes(b'')
    r = run_cli('create', 'release.json', '--key', 'k.hss', '-o', 'k.hss.lock', cwd=workdir)
    assert r.returncode == 2 and 'lock file of an HSS-LMS key' in r.stderr, r.stderr
    assert (workdir / 'k.hss.lock').read_bytes() == b''


@pytest.mark.parametrize('flag', ['--anchor', '--scalar', '--device-secret'])
def test_keygen_never_replaces_an_existing_extra_output_without_force(workdir, flag):
    """Only the key path was guarded: an existing --anchor, --scalar or --device-secret file was replaced."""
    kind = {'--anchor': 'p256', '--scalar': 'p256', '--device-secret': 'hmac'}[flag]
    (workdir / 'old.bin').write_bytes(b'precious')
    r = run_cli('keygen', 'new.key', '--type', kind, flag, 'old.bin', cwd=workdir)
    assert r.returncode == 2 and 'old.bin exists' in r.stderr, r.stderr
    assert (workdir / 'old.bin').read_bytes() == b'precious' and not (workdir / 'new.key').exists()


@pytest.mark.parametrize('kind, size', [('aes128kw', 16), ('aes256kw', 32)])
def test_keygen_writes_a_key_wrap_key_armoured_and_its_raw_bytes_for_the_device(workdir, kind, size):
    r = run_cli('keygen', 'k.kw', '--type', kind, '--device-secret', 'k.raw', cwd=workdir)
    assert r.returncode == 0, r.stderr
    assert (workdir / 'k.kw').read_text().startswith(keys.KW_ARMOUR[0])
    assert keys.load_any(str(workdir / 'k.kw')) == (workdir / 'k.raw').read_bytes()
    assert len((workdir / 'k.raw').read_bytes()) == size


@pytest.mark.parametrize('cmd', ['keygen', 'anchor', 'ids'])
def test_public_outputs_replace_a_symlink_rather_than_write_through_it(workdir, cmd):
    """--anchor, anchor -o and ids -o opened the path, so with a link there the target was truncated."""
    (workdir / 'victim').write_bytes(b'precious')
    (workdir / 'out').symlink_to(workdir / 'victim')
    assert run_cli('keygen', 'src.pem', cwd=workdir).returncode == 0
    args = {'keygen': ['keygen', 'k.pem', '--anchor', 'out', '--force'],
            'anchor': ['anchor', 'src.pem', '-o', 'out'],
            'ids': ['ids', '--vendor', 'example.com', '--class', 'board', '-o', 'out']}[cmd]
    r = run_cli(*args, cwd=workdir)
    assert r.returncode == 0, r.stderr
    assert (workdir / 'victim').read_bytes() == b'precious'
    assert not (workdir / 'out').is_symlink() and (workdir / 'out').read_bytes() != b'precious'


def test_keygen_writes_all_its_outputs_or_none(workdir):
    """The key was written first, so when a later output failed, --force had already replaced the key
    and its anchor was left stale."""
    assert run_cli('keygen', 'dev.pem', '--type', 'x25519', '--anchor', 'dev.pub', cwd=workdir).returncode == 0
    key, pub = (workdir / 'dev.pem').read_bytes(), (workdir / 'dev.pub').read_bytes()
    (workdir / 'blocker').write_bytes(b'')          # a file where the --scalar folder would be
    r = run_cli('keygen', 'dev.pem', '--type', 'x25519', '--anchor', 'dev.pub', '--scalar', 'blocker/dev.bin',
                '--force', cwd=workdir)
    assert r.returncode != 0
    assert (workdir / 'dev.pem').read_bytes() == key and (workdir / 'dev.pub').read_bytes() == pub
    assert not [p.name for p in workdir.iterdir() if p.name.startswith('.dev')], 'no temporary file left'


def test_write_all_writes_through_the_descriptor_it_made(tmp_path, monkeypatch):
    """The temporary file was closed and opened again by name, so a link swapped in between was
    followed. Now nothing opens it by name: a file put at that name is renamed over, never written."""
    from esp_suit_tool import cli
    victim = tmp_path / 'victim'
    victim.write_bytes(b'precious')
    real = cli._temp_beside

    def swapped(dest, tag, private=False):
        fd, tmp = real(dest, tag, private)
        if tag == '.tmp':
            os.unlink(tmp)
            os.symlink(victim, tmp)     # what another user of the folder could do
        return fd, tmp

    monkeypatch.setattr(cli, '_temp_beside', swapped)
    cli._write_all([(str(tmp_path / 'out.bin'), b'new', True)])
    assert victim.read_bytes() == b'precious'


def test_anchor_and_keygen_never_write_over_an_hss_lock_file(workdir):
    """anchor -o and keygen --anchor could replace an HSS-LMS key's lock file, so a second signer could
    take a new lock and sign with the same one-time key."""
    assert run_cli('keygen', 'h.key', '--type', 'hss-lms', '--hss-levels', '1', '--lms-height', '5',
                   cwd=workdir).returncode == 0
    (workdir / 'h.key.lock').write_bytes(b'')
    r = run_cli('anchor', 'h.key', '-o', 'h.key.lock', cwd=workdir)
    assert r.returncode == 2 and 'lock file' in r.stderr, r.stderr
    r = run_cli('keygen', 'g.key', '--type', 'hss-lms', '--hss-levels', '1', '--lms-height', '5',
                '--anchor', 'g.key.lock', cwd=workdir)
    assert r.returncode == 2 and 'lock file' in r.stderr, r.stderr
    assert not (workdir / 'g.key').exists()


@pytest.mark.parametrize('name, ok', [('spki', True), ('_k1', True), ('bad-name', False), ('1st', False),
                                      ('a[1]; int x', False), ('static', False), ('bool', False)])
def test_c_array_needs_a_c_identifier(workdir, name, ok):
    """--c-array took any text, so bad-name gave invalid C and other text could add declarations."""
    assert run_cli('keygen', 'k.pem', '--anchor', 'k.pub', cwd=workdir).returncode == 0
    r = run_cli('anchor', 'k.pem', '--c-array', name, cwd=workdir)
    assert (r.returncode == 0) is ok, r.stderr
    if not ok:
        assert 'not a C identifier' in r.stderr


def test_anchor_never_writes_over_the_lock_of_a_key_reached_through_a_link(workdir):
    """HssKey.load locks <real key>.lock, but only <link>.lock was protected."""
    assert run_cli('keygen', 'real.hss', '--type', 'hss-lms', '--hss-levels', '1', '--lms-height', '5',
                   cwd=workdir).returncode == 0
    (workdir / 'alias.hss').symlink_to(workdir / 'real.hss')
    (workdir / 'real.hss.lock').write_bytes(b'')
    r = run_cli('anchor', 'alias.hss', '-o', 'real.hss.lock', cwd=workdir)
    assert r.returncode == 2 and 'lock file' in r.stderr, r.stderr


def test_inspect_refuses_an_odd_length_command_sequence(workdir, spec_key):
    """An odd-length sequence failed verify's command audit, which inspect did not count as
    structural, so it printed the envelope and exited 0."""
    from esp_suit_tool import cbor, codes
    from esp_suit_tool.envelope import Signer, authentication, envelope
    run_cli('create', 'release.json', cwd=workdir)
    env = cbor.loads((workdir / 'release.suit').read_bytes()).value
    man = cbor.loads(env[codes.ENV_MANIFEST])
    man[codes.MAN_INSTALL] = cbor.dumps([codes.SET_INDEX, 0, codes.FETCH])      # three items
    man_bytes = cbor.dumps(man)
    rest = {k: v for k, v in env.items() if k not in (codes.ENV_AUTH, codes.ENV_MANIFEST)}
    (workdir / 'odd.suit').write_bytes(envelope(authentication(man_bytes, [Signer(spec_key)]), man_bytes, extra=rest))
    r = run_cli('inspect', 'odd.suit', cwd=workdir)
    assert r.returncode == 2 and 'command structure' in r.stderr, r.stderr


def test_keygen_never_replaces_a_key_another_run_made_after_its_check(tmp_path, monkeypatch):
    """The existence check and the os.replace that wrote the key were apart, so a second keygen
    that made the file in between had its key silently replaced."""
    from esp_suit_tool import cli
    monkeypatch.chdir(tmp_path)
    real = keys.generate

    def racing(*args, **kw):
        (tmp_path / 'k.pem').write_bytes(b'the other run')     # made after the check
        return real(*args, **kw)
    monkeypatch.setattr(keys, 'generate', racing)
    assert cli.main(['keygen', 'k.pem', '--type', 'p256', '--anchor', 'k.pub']) == 2
    assert (tmp_path / 'k.pem').read_bytes() == b'the other run'
    assert not (tmp_path / 'k.pub').exists(), 'all outputs or none'
    assert sorted(os.listdir(tmp_path)) == ['k.pem']


def test_keygen_makes_the_folder_of_a_new_hss_key_before_its_lock(workdir):
    """The lock file was opened before _write_all made the key's folder, so keygen failed."""
    r = run_cli('keygen', 'new/sub/k.hss', '--type', 'hss-lms', '--hss-levels', '1', '--lms-height', '5',
                cwd=workdir)
    assert r.returncode == 0, r.stderr
    assert (workdir / 'new' / 'sub' / 'k.hss').exists()


def test_payload_names_that_differ_only_in_unicode_normalization_are_refused(workdir):
    """The composed and decomposed spellings of one name (U+00E9, or e and U+0301) passed the check,
    though macOS writes both to one file."""
    name = _spec_with(workdir, [{'id': ['a'], 'file': 'app.bin', 'uri': 'caf%C3%A9.bin'},
                                {'id': ['b'], 'file': 'cfg.bin', 'uri': 'cafe%CC%81.bin'}])
    r = run_cli('create', name, '--payload-dir', 'hosted', cwd=workdir)
    assert r.returncode == 2 and 'Unicode normalization' in r.stderr, r.stderr
    assert not (workdir / 'release.suit').exists()


@pytest.mark.parametrize('name, ok', [('_BitInt', False), ('_Decimal64', False), ('__x', False), ('_Future', False),
                                      ('_k1', True), ('_lower', True), ('Anchor_1', True)])
def test_a_c_array_name_is_no_reserved_identifier(name, ok):
    """_BitInt, a C23 keyword, passed: every "_X" and "__" name is reserved, later keywords included."""
    assert keys.is_c_identifier(name) is ok


# ---------- sweep: every file a command writes ----------

NFC, NFD = 'caf\u00e9', 'cafe\u0301'


def test_anchor_refuses_a_shared_secret(workdir):
    """A secret shaped like a P-256 point passed ec_point, and its bytes were printed as an anchor."""
    point = keys.anchor(keys.generate('p256').public_key())
    (workdir / 'big.hmac').write_bytes(keys.private_bytes(keys.HmacSecret(point)))
    r = run_cli('anchor', 'big.hmac', cwd=workdir)
    assert r.returncode == 2 and 'shared secret' in r.stderr and point.hex() not in r.stdout, r.stderr


@pytest.mark.skipif(sys.platform != 'darwin', reason='macOS takes both Unicode spellings for one name')
def test_an_output_in_the_other_unicode_spelling_of_an_input_is_refused(workdir):
    """_file_key case-folded but did not normalize, so -o café.pem (decomposed) replaced the key
    café.pem (composed)."""
    os.rename(workdir / 'key.pem', workdir / f'{NFC}.pem')
    spec = json.loads((workdir / 'release.json').read_text())
    spec['signing'] = {'keys': [f'{NFC}.pem']}
    (workdir / 'release.json').write_text(json.dumps(spec))
    key = (workdir / f'{NFC}.pem').read_bytes()
    r = run_cli('create', 'release.json', '-o', f'{NFD}.pem', cwd=workdir)
    assert r.returncode == 2 and 'would overwrite' in r.stderr, r.stderr
    assert (workdir / f'{NFC}.pem').read_bytes() == key
    r = run_cli('keygen', f'k{NFC}.pem', '--force', '--anchor', f'k{NFD}.pem', cwd=workdir)
    assert r.returncode == 2 and 'name the same file' in r.stderr, r.stderr


def test_keygen_takes_the_lock_of_an_hss_key_it_replaces(workdir, monkeypatch):
    """Only a new HSS-LMS key was written under the lock, so keygen --type p256 --force over an
    HSS-LMS key could be overwritten by a create that was signing with it."""
    from esp_suit_tool import cli
    assert run_cli('keygen', 'h.pem', '--type', 'hss-lms', '--hss-levels', '1', '--lms-height', '5',
                   cwd=workdir).returncode == 0
    (workdir / 'h.pem.lock').touch()
    (workdir / 'link.pem').symlink_to(workdir / 'h.pem')
    held = []
    real_locked = keys._locked

    def spy(path):
        held.append(path)
        return real_locked(path)
    monkeypatch.setattr(keys, '_locked', spy)
    monkeypatch.chdir(workdir)
    assert cli.main(['keygen', 'link.pem', '--type', 'p256', '--force']) == 0
    assert held == [os.path.realpath(workdir / 'h.pem')]
    assert cli.main(['keygen', 'plain.pem', '--type', 'p256']) == 0
    assert not (workdir / 'plain.pem.lock').exists(), 'no lock file left beside a key of another type'


def test_keygen_never_writes_over_the_lock_of_an_hss_key_behind_a_link(workdir):
    """Only <link>.lock was protected, so --anchor real.pem.lock replaced the live lock."""
    assert run_cli('keygen', 'real.pem', '--type', 'hss-lms', '--hss-levels', '1', '--lms-height', '5',
                   cwd=workdir).returncode == 0
    (workdir / 'real.pem.lock').touch()
    (workdir / 'link.pem').symlink_to(workdir / 'real.pem')
    inode = os.stat(workdir / 'real.pem.lock').st_ino
    r = run_cli('keygen', 'link.pem', '--force', '--type', 'p256', '--anchor', 'real.pem.lock', cwd=workdir)
    assert r.returncode == 2 and 'lock file' in r.stderr, r.stderr
    assert os.stat(workdir / 'real.pem.lock').st_ino == inode


def test_create_never_writes_to_a_hard_link_of_an_input_or_of_another_output(workdir):
    """create compared resolved names only, which a hard link does not share."""
    os.link(workdir / 'key.pem', workdir / 'alias.pem')
    r = run_cli('create', 'release.json', '-o', 'alias.pem', cwd=workdir)
    assert r.returncode == 2 and 'would overwrite' in r.stderr, r.stderr
    (workdir / 'old.suit').write_bytes(b'old')
    os.link(workdir / 'old.suit', workdir / 'old.info.json')
    r = run_cli('create', 'release.json', '-o', 'old.suit', '--info', 'old.info.json', cwd=workdir)
    assert r.returncode == 2 and 'would both be written' in r.stderr, r.stderr


def test_a_backup_that_could_not_be_made_leaves_no_placeholder(tmp_path, monkeypatch):
    """The placeholder for the backup was left behind when moving the old file there failed."""
    from esp_suit_tool import cli
    (tmp_path / 'a').write_bytes(b'old')
    real = os.replace

    def failing(src, dst):
        if str(dst).endswith('.bak'):
            raise OSError('no room')
        return real(src, dst)
    monkeypatch.setattr(os, 'replace', failing)
    with pytest.raises(OSError, match='no room'):
        cli._write_all([(str(tmp_path / 'a'), b'new')])
    assert os.listdir(tmp_path) == ['a'] and (tmp_path / 'a').read_bytes() == b'old'


def test_private_outputs_are_renamed_durably(tmp_path, monkeypatch):
    """os.replace does not wait for the disk on Windows, and the directory fsync does nothing there:
    private outputs go through keys._replace, which moves with write-through."""
    from esp_suit_tool import cli
    moved = []
    real = keys._replace
    monkeypatch.setattr(keys, '_replace', lambda s, d: (moved.append(os.path.basename(d)), real(s, d)))
    (tmp_path / 'k').write_bytes(b'old')
    cli._write_all([(str(tmp_path / 'k'), b'secret', True), (str(tmp_path / 'p'), b'public')])
    assert moved == ['k']
