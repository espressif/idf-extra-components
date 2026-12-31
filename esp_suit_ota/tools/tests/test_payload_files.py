# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""The payload files `esp-suit create` writes for the server, and pre-encrypted images.

A payload fetched by URI is a separate file on the server. When it is encrypted, its ciphertext
exists only inside one build, because every release makes a fresh content key, so create writes it
out. A pre-encrypted image, such as one made by esp_encrypted_img, is a payload like any other:
the tool carries its bytes unchanged and the digest covers them as they are.
"""
import hashlib
import json
import os
import re

import pytest

from esp_suit_tool import keys, release
from esp_suit_tool.encrypt import decrypt_payload
from esp_suit_tool.verify import verify

from conftest import run_cli

# The first bytes of an esp_encrypted_img image: its magic, little endian, then header fields.
PRE_ENC_MAGIC = (0x0788b6cf).to_bytes(4, 'little')


@pytest.fixture
def rel(tmp_path):
    """A release directory with a signing key, a device key and three payload files."""
    keys.write_private(keys.generate(), str(tmp_path / 'sign.pem'))
    device = keys.generate()
    keys.write_private(device, str(tmp_path / 'dev.pem'))
    (tmp_path / 'dev_pub.bin').write_bytes(keys.anchor(device.public_key()))
    (tmp_path / 'app.bin').write_bytes(bytes([0xE9]) + bytes(range(256)) * 20)
    (tmp_path / 'cfg.bin').write_bytes(b'CFG-' + bytes(40))
    (tmp_path / 'pre.bin').write_bytes(PRE_ENC_MAGIC + os.urandom(1500))
    return tmp_path


def device_key(rel):
    return keys.load_private(str(rel / 'dev.pem'))


def spec(rel, components, encryption=True):
    s = {'sequence_number': 5, 'vendor': 'espressif.com', 'class': 'payloads',
         'components': components, 'signing': {'keys': ['sign.pem']}}
    if encryption:
        s['encryption'] = {'recipient': 'dev_pub.bin'}
    (rel / 'release.json').write_text(json.dumps(s))
    return rel / 'release.json'


APP = {'id': ['esp32c5', 'app'], 'file': 'app.bin', 'uri': 'app.bin'}
CFG = {'id': ['esp32c5', 'cfg'], 'file': 'cfg.bin', 'uri': '#cfg'}


def test_an_encrypted_payload_is_written_by_default(rel):
    r = run_cli('create', spec(rel, [APP, CFG]), cwd=rel)
    assert r.returncode == 0, r.stderr
    out = rel / 'release.payloads' / 'app.bin'
    assert out.exists()
    assert out.read_bytes() != (rel / 'app.bin').read_bytes(), 'the ciphertext, not the plaintext'
    assert not (rel / 'release.payloads' / 'cfg').exists(), 'an integrated payload needs no file'


def test_the_written_ciphertext_decrypts_to_the_payload(rel):
    run_cli('create', spec(rel, [APP]), cwd=rel)
    report = verify((rel / 'release.suit').read_bytes(), [keys.load_private(str(rel / 'sign.pem')).public_key()],
                    {'app.bin': (rel / 'release.payloads' / 'app.bin').read_bytes()},
                    recipient_private=device_key(rel))
    assert report.ok, str(report)


def test_hosting_the_plaintext_instead_is_caught_by_verify(rel):
    run_cli('create', spec(rel, [APP]), cwd=rel)
    r = run_cli('verify', 'release.suit', '--key', 'sign.pem', '--recipient-key', 'dev.pem',
                '--payload', 'app.bin=app.bin', cwd=rel)
    assert r.returncode == 1
    assert 'FAIL' in r.stdout


def test_verify_reads_a_payload_directory(rel):
    run_cli('create', spec(rel, [APP, CFG]), cwd=rel)
    r = run_cli('verify', 'release.suit', '--key', 'sign.pem', '--recipient-key', 'dev.pem',
                '--payload-dir', 'release.payloads', cwd=rel)
    assert r.returncode == 0, r.stdout + r.stderr
    assert 'after decryption' in r.stdout


def test_a_changed_byte_in_the_payload_directory_fails(rel):
    run_cli('create', spec(rel, [APP]), cwd=rel)
    f = rel / 'release.payloads' / 'app.bin'
    data = bytearray(f.read_bytes())
    data[100] ^= 1
    f.write_bytes(bytes(data))
    r = run_cli('verify', 'release.suit', '--key', 'sign.pem', '--recipient-key', 'dev.pem',
                '--payload-dir', 'release.payloads', cwd=rel)
    assert r.returncode == 1


def test_a_plain_release_writes_no_payload_files_unless_asked(rel):
    run_cli('create', spec(rel, [APP], encryption=False), cwd=rel)
    assert not (rel / 'release.payloads').exists()
    r = run_cli('create', spec(rel, [APP], encryption=False), '--payload-dir', 'www', cwd=rel)
    assert r.returncode == 0, r.stderr
    assert (rel / 'www' / 'app.bin').read_bytes() == (rel / 'app.bin').read_bytes()


def test_payload_dir_mirrors_the_uri_path():
    assert release.payload_path('app.bin') == 'app.bin'
    assert release.payload_path('fw/v2/app.bin') == os.path.join('fw', 'v2', 'app.bin')
    assert release.payload_path('https://cdn.example.com/fw/app.bin') == os.path.join('fw', 'app.bin')
    assert release.payload_path('ble://f1.bin') == 'f1.bin'
    assert release.payload_path('ble://f1.bin/') == 'f1.bin'          # one resource, so one file


@pytest.mark.parametrize('uri', ['../escape.bin', 'fw/../../x.bin', 'https://host//', 'a//b.bin'])
def test_a_uri_that_names_no_safe_file_is_refused(uri):
    with pytest.raises(release.ReleaseError):
        release.payload_path(uri)


def test_two_components_with_one_file_name_are_refused(rel):
    other = dict(APP, id=['esp32c5', 'app2'], file='cfg.bin')
    r = run_cli('create', spec(rel, [APP, other]), cwd=rel)
    assert r.returncode == 2
    assert "both use 'app.bin', and it is encrypted" in r.stderr


def test_a_prefetched_payload_is_in_the_envelope_not_in_the_directory(rel):
    pre = dict(APP, prefetch=True)
    run_cli('create', spec(rel, [pre], encryption=False), '--payload-dir', 'www', cwd=rel)
    assert not (rel / 'www' / 'app.bin').exists()
    # verify checks it in the envelope; it used to look for it in the folder and call it missing
    (rel / 'www').mkdir(exist_ok=True)
    r = run_cli('verify', 'release.suit', '--key', 'sign.pem', '--payload-dir', 'www', cwd=rel)
    assert r.returncode == 0 and 'not in www' not in r.stdout, r.stdout


# ---------- pre-encrypted images ----------

PRE = {'id': ['esp32c5', 'app_pre_enc'], 'file': 'pre.bin', 'uri': 'app_pre_enc.bin'}


def test_a_pre_encrypted_image_is_carried_unchanged(rel):
    r = release.load(str(spec(rel, [PRE], encryption=False)))
    c = r.components[0]
    assert c.data == (rel / 'pre.bin').read_bytes()
    assert c.encryption_info is None


def test_the_digest_of_a_pre_encrypted_image_covers_its_encrypted_bytes(rel):
    r = release.load(str(spec(rel, [PRE], encryption=False)))
    assert hashlib.sha256(r.components[0].image).digest() == hashlib.sha256((rel / 'pre.bin').read_bytes()).digest()
    report = verify(release.build(r).envelope, [r.signers[0].key.public_key()],
                    {'app_pre_enc.bin': (rel / 'pre.bin').read_bytes()})
    assert report.ok, str(report)


def test_encrypt_false_keeps_a_pre_encrypted_image_out_of_suit_encryption(rel):
    r = release.load(str(spec(rel, [APP, dict(PRE, encrypt=False)])))
    app, pre = r.components
    assert app.encryption_info is not None
    assert pre.encryption_info is None and pre.data == (rel / 'pre.bin').read_bytes()


def test_a_pre_encrypted_image_may_also_be_suit_encrypted(rel):
    """Both layers: the digest still covers the pre-encrypted image, which is what lands in the slot."""
    r = release.load(str(spec(rel, [PRE])))
    c = r.components[0]
    assert c.encryption_info is not None
    assert decrypt_payload(c.data, c.encryption_info, device_key(rel)) == (rel / 'pre.bin').read_bytes()
    assert c.image == (rel / 'pre.bin').read_bytes()


def test_the_cli_writes_a_pre_encrypted_image_for_the_server(rel):
    r = run_cli('create', spec(rel, [PRE], encryption=False), '--payload-dir', 'www', cwd=rel)
    assert r.returncode == 0, r.stderr
    assert (rel / 'www' / 'app_pre_enc.bin').read_bytes() == (rel / 'pre.bin').read_bytes()


def test_verify_rejects_a_fetched_file_of_the_wrong_length_without_the_device_key(rel):
    run_cli('create', spec(rel, [APP]), cwd=rel)
    f = rel / 'release.payloads' / 'app.bin'
    f.write_bytes(f.read_bytes()[:-1])
    r = run_cli('verify', 'release.suit', '--key', 'sign.pem', '--payload-dir', 'release.payloads', cwd=rel)
    assert r.returncode == 1
    assert 'FAIL  payload "app.bin"' in r.stdout and 'manifest says' in r.stdout


def test_verify_checks_the_ciphertext_digest_without_the_device_key(rel):
    """The staging component carries the digest of the ciphertext, so a hosted file with one byte
    changed, same length, fails even without the device's private key."""
    run_cli('create', spec(rel, [APP]), cwd=rel)
    f = rel / 'release.payloads' / 'app.bin'
    data = bytearray(f.read_bytes())
    data[10] ^= 1
    f.write_bytes(bytes(data))
    r = run_cli('verify', 'release.suit', '--key', 'sign.pem', '--payload-dir', 'release.payloads', cwd=rel)
    assert r.returncode == 1 and 'FAIL  payload "app.bin"' in r.stdout


# ---------- a payload path stays inside the payload folder on every system (Copilot review) ----------
#
# The check split on "/" only, so on Windows "..\\..\\evil.bin" or "C:\\Windows\\evil.bin" wrote
# outside --payload-dir. The rules do not depend on the system running them, so this runs
# everywhere and covers Windows too.

@pytest.mark.parametrize('uri, why', [
    ('..\\..\\evil.bin', 'folder separator on Windows'),
    ('sub\\..\\..\\evil.bin', 'folder separator on Windows'),
    ('C:\\Windows\\evil.bin', 'folder separator on Windows'),
    ('\\\\server\\share\\x.bin', 'folder separator on Windows'),
    ('a/b\\..\\..\\..\\evil.bin', 'folder separator on Windows'),
    ('https://host/fw\\..\\..\\x.bin', 'folder separator on Windows'),
    ('%2e%2e/evil.bin', '".." is not a file or folder name'),
    ('fw/%2E%2E/%2e%2e/x.bin', '".." is not a file or folder name'),
    ('a%2Fb.bin', 'encoded "/"'),
    ('a%5Cb.bin', 'folder separator on Windows'),
    ('fw/a:b.bin', 'a drive or stream on Windows'),
    ('a%00.bin', 'NUL byte'),
    ('a%0a.bin', 'control character'),
    ('con', 'device name on Windows'),
    ('fw/CON.bin', 'device name on Windows'),
    ('aux.tar.gz', 'device name on Windows'),
    ('Nul', 'device name on Windows'),
    ('com1.bin', 'device name on Windows'),
    ('COM%C2%B9.bin', 'device name on Windows'),
    ('fw%3F.bin', 'cannot be in a file name on Windows'),
    ('a%3Cb%3E.bin', 'cannot be in a file name on Windows'),
    ('a%22.bin', 'cannot be in a file name on Windows'),
    ('a%7Cb', 'cannot be in a file name on Windows'),
    ('a%2A', 'cannot be in a file name on Windows'),     # COM\u00b9: Windows reserves the superscripts too
    ('lpt%C2%B3', 'device name on Windows'),
    ('lpt9', 'device name on Windows'),
    ('name.', 'ends with a dot or a space'),
    ('name%20', 'ends with a dot or a space'),
    ('fw./app.bin', 'ends with a dot or a space'),
    ('%ff.bin', 'not UTF-8'),
])
def test_a_uri_that_would_leave_the_payload_folder_is_refused(uri, why):
    with pytest.raises(release.ReleaseError, match=re.escape(why)):
        release.payload_path(uri)


@pytest.mark.parametrize('uri, path', [
    ('app.bin', ['app.bin']),
    ('sub/dir/app.bin', ['sub', 'dir', 'app.bin']),
    ('https://cdn.example.com/fw/app.bin', ['fw', 'app.bin']),
    ('ble://f1.bin', ['f1.bin']),
    ('my%20app.bin', ['my app.bin']),
    ('app.bin?v=2', ['app.bin']),
    ('console.bin', ['console.bin']),             # not a device name: only CON itself is
    ('com10.bin', ['com10.bin']),
    ('caf%C3%A9.bin', ['café.bin']),
])
def test_ordinary_uris_still_map_to_files(uri, path):
    assert release.payload_path(uri) == os.path.join(*path)


def test_a_symlink_in_the_payload_folder_cannot_lead_outside(tmp_path):
    if os.name == 'nt':
        pytest.skip('symbolic links need privileges on Windows')
    (tmp_path / 'www').mkdir()
    (tmp_path / 'outside').mkdir()
    (tmp_path / 'www' / 'fw').symlink_to(tmp_path / 'outside')
    with pytest.raises(release.ReleaseError, match='resolves outside'):
        release.payload_file(str(tmp_path / 'www'), 'fw/app.bin')
    assert release.payload_file(str(tmp_path / 'www'), 'app.bin') == os.path.join(str(tmp_path / 'www'), 'app.bin')


def test_create_refuses_a_payload_that_would_be_written_outside(rel):
    # a raw "\\" is not a URI character at all; percent-encoded, it is one, and decodes to a
    # Windows folder separator
    bad = dict(APP, uri='..%5C..%5Cevil.bin')
    r = run_cli('create', spec(rel, [bad], encryption=False), '--payload-dir', 'www', cwd=rel)
    assert r.returncode == 2 and 'folder separator on Windows' in r.stderr
    assert not (rel / 'release.suit').exists() and not (rel / 'www').exists()


def test_create_refuses_a_symlink_out_of_the_payload_folder(rel):
    if os.name == 'nt':
        pytest.skip('symbolic links need privileges on Windows')
    (rel / 'www').mkdir()
    (rel / 'elsewhere').mkdir()
    (rel / 'www' / 'fw').symlink_to(rel / 'elsewhere')
    r = run_cli('create', spec(rel, [dict(APP, uri='fw/app.bin')], encryption=False), '--payload-dir', 'www', cwd=rel)
    assert r.returncode == 2 and 'resolves outside' in r.stderr
    assert not list((rel / 'elsewhere').iterdir())


def test_a_percent_escaped_name_is_written_as_the_server_serves_it(rel):
    r = run_cli('create', spec(rel, [dict(APP, uri='my%20app.bin')], encryption=False), '--payload-dir', 'www', cwd=rel)
    assert r.returncode == 0, r.stderr
    assert (rel / 'www' / 'my app.bin').read_bytes() == (rel / 'app.bin').read_bytes()
    r = run_cli('verify', 'release.suit', '--key', 'sign.pem', '--payload-dir', 'www', cwd=rel)
    assert r.returncode == 0 and 'ok    payload "my%20app.bin"' in r.stdout, r.stdout


def test_verify_payload_dir_fails_on_a_uri_it_cannot_look_for(rel, monkeypatch):
    """create refuses such a URI, so the envelope comes from elsewhere: here the check is forced."""
    from esp_suit_tool import cli
    assert run_cli('create', spec(rel, [APP], encryption=False), cwd=rel).returncode == 0
    (rel / 'www').mkdir()

    def refuse(folder, uri):
        raise release.ReleaseError(f'URI {uri!r}: resolves outside {folder}')

    monkeypatch.setattr(release, 'payload_file', refuse)
    monkeypatch.chdir(rel)
    assert cli.main(['verify', 'release.suit', '--key', 'sign.pem', '--payload-dir', 'www']) == 1


# ---------- one URI is one resource (Copilot review) ----------
#
# The envelope keys integrated payloads by URI and a server returns one file per URI: two
# different payloads under one URI left a component whose digest could never match.

def _two(rel, first, second, encryption=False):
    (rel / 'copy.bin').write_bytes((rel / 'app.bin').read_bytes())
    return spec(rel, [dict(APP, id=['a'], **first), dict(APP, id=['b'], **second)], encryption=encryption)


def test_one_integrated_uri_with_two_contents_is_refused_early(rel):
    r = run_cli('create', _two(rel, {'uri': '#x'}, {'uri': '#x', 'file': 'cfg.bin'}), cwd=rel)
    assert r.returncode == 2
    assert "component 1 and component 2 both use '#x' with different contents" in r.stderr
    assert 'does not verify' not in r.stderr, 'refused before building, not by the self-check'
    assert not (rel / 'release.suit').exists()


def test_one_integrated_uri_with_the_same_contents_is_carried_once(rel):
    r = run_cli('create', _two(rel, {'uri': '#x'}, {'uri': '#x', 'file': 'copy.bin'}), cwd=rel)
    assert r.returncode == 0, r.stderr
    from esp_suit_tool.cbor import loads
    env = loads((rel / 'release.suit').read_bytes()).value
    assert [k for k in env if isinstance(k, str)] == ['#x'], 'one payload in the envelope'
    assert env['#x'] == (rel / 'app.bin').read_bytes()
    r = run_cli('verify', 'release.suit', '--key', 'sign.pem', cwd=rel)
    assert r.returncode == 0 and r.stdout.count('ok    integrated "#x"') == 2, 'both components check it'


def test_one_fetched_uri_with_the_same_contents_is_hosted_once(rel):
    r = run_cli('create', _two(rel, {}, {'file': 'copy.bin'}), '--payload-dir', 'www', cwd=rel)
    assert r.returncode == 0, r.stderr
    assert [p.name for p in (rel / 'www').iterdir()] == ['app.bin']
    r = run_cli('verify', 'release.suit', '--key', 'sign.pem', '--payload-dir', 'www', cwd=rel)
    assert r.returncode == 0, r.stdout


def test_one_fetched_uri_with_two_contents_is_refused(rel):
    r = run_cli('create', _two(rel, {}, {'file': 'cfg.bin'}), cwd=rel)
    assert r.returncode == 2 and "both use 'app.bin' with different contents" in r.stderr


def test_encrypted_payloads_cannot_share_a_uri(rel):
    r = run_cli('create', _two(rel, {}, {'file': 'copy.bin'}, encryption=True), cwd=rel)
    assert r.returncode == 2 and 'every encrypted payload has its own ciphertext' in r.stderr


def test_a_uri_cannot_be_both_carried_and_fetched(rel):
    r = run_cli('create', _two(rel, {'prefetch': True}, {'file': 'copy.bin'}), cwd=rel)
    assert r.returncode == 2 and 'one carried in the envelope and one fetched' in r.stderr


def test_slots_of_one_component_are_held_to_the_same_rule(rel):
    s = spec(rel, [{'id': ['a'], 'slots': [{'file': 'app.bin', 'uri': 'img.bin'},
                                           {'file': 'cfg.bin', 'uri': 'img.bin'}]}], encryption=False)
    r = run_cli('create', s, cwd=rel)
    assert r.returncode == 2 and "component 1 slot 0 and component 1 slot 1 both use 'img.bin'" in r.stderr


def test_payloads_given_by_digest_are_compared_by_digest_and_size(rel):
    d = 'ab' * 32
    same = {'id': ['a'], 'digest': d, 'size': 10, 'uri': 'ext.bin', 'encrypt': False}
    r = run_cli('create', spec(rel, [same, dict(same, id=['b'])], encryption=False), cwd=rel)
    assert r.returncode == 0, r.stderr
    r = run_cli('create', spec(rel, [same, dict(same, id=['b'], size=11)], encryption=False), cwd=rel)
    assert r.returncode == 2 and 'with different contents' in r.stderr


def test_uris_that_differ_only_in_case_are_two_resources_in_the_envelope(rel):
    r = run_cli('create', _two(rel, {'uri': '#x'}, {'uri': '#X', 'file': 'cfg.bin'}), cwd=rel)
    assert r.returncode == 0, r.stderr


# ---------- verify --payload-dir does not pass a folder that lacks a payload (Copilot review) ----------
#
# A file missing from the folder was skipped without a word and verify still exited 0, so a
# forgotten upload passed, and the device would then fail to fetch it.

def _hosted(rel, components=None, encryption=False):
    r = run_cli('create', spec(rel, components or [APP], encryption=encryption), '--payload-dir', 'www', cwd=rel)
    assert r.returncode == 0, r.stderr
    return rel / 'www'


def _check(rel, *args):
    return run_cli('verify', 'release.suit', '--key', 'sign.pem', *args, cwd=rel)


def test_a_full_payload_folder_passes(rel):
    _hosted(rel)
    r = _check(rel, '--payload-dir', 'www')
    assert r.returncode == 0 and 'ok    payload "app.bin"' in r.stdout, r.stdout


def test_a_payload_missing_from_the_folder_fails(rel):
    (_hosted(rel) / 'app.bin').unlink()
    r = _check(rel, '--payload-dir', 'www')
    assert r.returncode == 1
    assert f'FAIL  payload "app.bin": not in www (looked for {os.path.join("www", "app.bin")})' in r.stdout


def test_an_encrypted_payload_missing_from_the_folder_fails(rel):
    (_hosted(rel, encryption=True) / 'app.bin').unlink()
    r = _check(rel, '--payload-dir', 'www')
    assert r.returncode == 1 and 'FAIL  payload "app.bin": not in www' in r.stdout


def test_skip_missing_turns_the_failure_into_a_note(rel):
    (_hosted(rel) / 'app.bin').unlink()
    r = _check(rel, '--payload-dir', 'www', '--skip-missing')
    assert r.returncode == 0 and 'skip  payload "app.bin": not in www, not checked (--skip-missing)' in r.stdout


def test_a_payload_hosted_elsewhere_needs_skip_missing(rel):
    """create does not write a payload given by digest: the folder lacks it by design."""
    elsewhere = {'id': ['ext'], 'digest': 'ab' * 32, 'size': 10, 'uri': 'https://cdn.example.com/ext.bin',
                 'encrypt': False}
    _hosted(rel, [APP, elsewhere])
    r = _check(rel, '--payload-dir', 'www')
    assert r.returncode == 1 and 'FAIL  payload "https://cdn.example.com/ext.bin": not in www' in r.stdout
    r = _check(rel, '--payload-dir', 'www', '--skip-missing')
    assert r.returncode == 0 and 'ok    payload "app.bin"' in r.stdout, r.stdout


@pytest.mark.parametrize('folder', ['nosuch', 'release.json'])
def test_a_payload_dir_that_is_not_a_folder_is_refused(rel, folder):
    _hosted(rel)
    r = _check(rel, '--payload-dir', folder)
    assert r.returncode == 2 and f'--payload-dir {folder} is not a folder' in r.stderr


def test_payload_names_a_file_for_one_uri_and_the_folder_gives_the_rest(rel):
    (_hosted(rel) / 'app.bin').unlink()
    r = _check(rel, '--payload-dir', 'www', '--payload', 'app.bin=app.bin')
    assert r.returncode == 0 and 'ok    payload "app.bin"' in r.stdout, r.stdout


def test_a_folder_with_the_payload_name_as_a_directory_is_missing_it(rel):
    www = _hosted(rel)
    (www / 'app.bin').unlink()
    (www / 'app.bin').mkdir()
    r = _check(rel, '--payload-dir', 'www')
    assert r.returncode == 1 and 'FAIL  payload "app.bin": not in www' in r.stdout


def test_without_payload_options_each_fetched_payload_says_it_was_not_checked(rel):
    _hosted(rel, [APP, CFG])
    r = _check(rel)
    assert r.returncode == 0
    assert 'skip  payload "app.bin": not checked; pass --payload or --payload-dir' in r.stdout
    assert 'payload "#cfg"' not in r.stdout and 'ok    integrated "#cfg"' in r.stdout


def test_an_integrated_payload_is_never_looked_for_in_the_folder(rel):
    _hosted(rel, [APP, CFG])
    r = _check(rel, '--payload-dir', 'www')
    assert r.returncode == 0, r.stdout
    assert not (rel / 'www' / 'cfg').exists() and 'not in www' not in r.stdout


def test_a_uri_that_does_not_split_is_refused_not_raised():
    """urlsplit raises ValueError for http://[not-ip]/; verify --payload-dir only catches ReleaseError."""
    with pytest.raises(release.ReleaseError, match='does not name a file to write'):
        release.payload_path('http://[not-ip]/fw.bin')


def test_a_file_and_a_digest_for_the_same_bytes_may_share_a_uri(rel):
    """The raw data and the given digest were compared, so a file and a digest-only payload of the
    same bytes under one URI were called different."""
    data = (rel / 'app.bin').read_bytes()
    filed = {'id': ['a'], 'file': 'app.bin', 'uri': 'ext.bin', 'encrypt': False}
    given = {'id': ['b'], 'digest': hashlib.sha256(data).hexdigest(), 'size': len(data), 'uri': 'ext.bin',
             'encrypt': False}
    r = run_cli('create', spec(rel, [filed, given], encryption=False), cwd=rel)
    assert r.returncode == 0, r.stderr
    r = run_cli('create', spec(rel, [filed, dict(given, size=len(data) + 1)], encryption=False), cwd=rel)
    assert r.returncode == 2 and 'with different contents' in r.stderr
