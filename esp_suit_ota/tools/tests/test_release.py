# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Envelopes built from a release description follow the draft's structure rules."""
import hashlib
import json
import os

import pytest

from esp_suit_tool import cbor, codes, ids, keys, release, verify
from esp_suit_tool.envelope import entry_offsets


def _manifest(env_bytes):
    env = cbor.loads(env_bytes).value
    return env, cbor.loads(env[codes.ENV_MANIFEST])


def _sequences(env, man):
    common = cbor.loads(man[codes.MAN_COMMON])
    install = man[codes.MAN_INSTALL] if isinstance(man[codes.MAN_INSTALL], bytes) else env[codes.ENV_INSTALL]
    return {'shared': cbor.loads(common[codes.COMMON_SHARED]), 'install': cbor.loads(install),
            'validate': cbor.loads(man[codes.MAN_VALIDATE])}


def test_release_verifies(workdir, spec_pub):
    built = release.build(release.load(str(workdir / 'release.json')))
    r = verify(built.envelope, [spec_pub])
    assert r.ok, str(r)
    assert r.sequence_number == 7


def test_manifest_structure(workdir):
    env, man = _manifest(release.build(release.load(str(workdir / 'release.json'))).envelope)
    assert man[codes.MAN_VERSION] == 1 and man[codes.MAN_SEQUENCE] == 7
    common = cbor.loads(man[codes.MAN_COMMON])
    assert common[codes.COMMON_COMPONENTS] == [[b'esp32c5', b'app'], [b'esp32c5', b'cfg']]
    assert set(env) == {codes.ENV_AUTH, codes.ENV_MANIFEST, codes.ENV_TEXT, '#cfg'}


def test_every_sequence_begins_with_set_component_index(workdir):
    """Section 6.3: with more than one component, every command sequence begins with it."""
    env, man = _manifest(release.build(release.load(str(workdir / 'release.json'))).envelope)
    for name, seq in _sequences(env, man).items():
        assert seq[0] == codes.SET_INDEX, name


def test_shared_sequence_checks_vendor_and_class(workdir):
    """Section 6.3: the shared sequence carries the vendor and class conditions."""
    env, man = _manifest(release.build(release.load(str(workdir / 'release.json'))).envelope)
    shared = _sequences(env, man)['shared']
    assert codes.COND_VENDOR in shared[0::2] and codes.COND_CLASS in shared[0::2]


def test_single_component_needs_no_index(workdir):
    y = workdir / 'one.json'
    y.write_text('{"sequence_number": 1, "vendor": "espressif.com", "class": "c",'
                 ' "components": [{"id": ["x"], "file": "cfg.bin", "uri": "#cfg"}],'
                 ' "signing": {"keys": ["key.pem"]}}')
    env, man = _manifest(release.build(release.load(str(y))).envelope)
    assert _sequences(env, man)['shared'][0] == codes.OVERRIDE


def test_skip_if_installed_is_a_try_each(workdir):
    env, man = _manifest(release.build(release.load(str(workdir / 'release.json'))).envelope)
    install = _sequences(env, man)['install']
    i = install.index(codes.TRY_EACH)
    branches = install[i + 1]
    assert cbor.loads(branches[0]) == [codes.COND_IMAGE_MATCH, codes.REP_ALL]
    assert cbor.loads(branches[1])[0] == codes.FETCH


def test_integrated_payload_is_carried_under_its_uri(workdir):
    env, _ = _manifest(release.build(release.load(str(workdir / 'release.json'))).envelope)
    assert env['#cfg'] == (workdir / 'cfg.bin').read_bytes()


def test_text_is_severed_unless_inline(workdir, spec_pub):
    r = release.load(str(workdir / 'release.json'))
    env, man = _manifest(release.build(r).envelope)
    assert isinstance(man[codes.MAN_TEXT], list) and codes.ENV_TEXT in env
    env, man = _manifest(release.build(r, inline_text=True).envelope)
    assert isinstance(man[codes.MAN_TEXT], bytes) and codes.ENV_TEXT not in env
    assert cbor.loads(man[codes.MAN_TEXT]) == {'en': {codes.TEXT_UPDATE_DESCRIPTION: 'tool test'}}


def test_sever_install(workdir, spec_pub):
    built = release.build(release.load(str(workdir / 'release.json')), sever_install=True)
    env, man = _manifest(built.envelope)
    assert man[codes.MAN_INSTALL] == [codes.SHA256, hashlib.sha256(cbor.dumps(env[codes.ENV_INSTALL])).digest()]
    assert verify(built.envelope, [spec_pub]).ok


def test_algorithms(workdir, spec_pub):
    for name, alg in codes.SIGNATURE_ALGS.items():
        if alg not in codes.ECDSA_P256_ALGS:
            continue                    # the other algorithms take other keys: test_profiles.py, test_p384.py
        built = release.build(release.load(str(workdir / 'release.json'), alg=name))
        auth = cbor.loads(cbor.loads(built.envelope).value[codes.ENV_AUTH])
        assert cbor.loads(cbor.loads(auth[1]).value[0]) == {1: alg}
        assert verify(built.envelope, [spec_pub]).ok


def test_default_algorithm_is_esp256(workdir):
    built = release.build(release.load(str(workdir / 'release.json')))
    auth = cbor.loads(cbor.loads(built.envelope).value[codes.ENV_AUTH])
    assert cbor.loads(cbor.loads(auth[1]).value[0]) == {1: codes.ESP256}


def test_two_signers_each_verify(workdir, spec_pub):
    other = keys.generate()
    keys.write_private(other, str(workdir / 'other.pem'))
    built = release.build(release.load(str(workdir / 'release.json'),
                                       key_paths=[str(workdir / 'key.pem'), str(workdir / 'other.pem')]))
    auth = cbor.loads(cbor.loads(built.envelope).value[codes.ENV_AUTH])
    assert len(auth) == 3
    assert verify(built.envelope, [spec_pub]).ok
    assert verify(built.envelope, [other.public_key()]).ok


def test_builds_are_reproducible(workdir):
    a = release.build(release.load(str(workdir / 'release.json'))).envelope
    b = release.build(release.load(str(workdir / 'release.json'))).envelope
    assert a == b


def test_vendor_pen_uses_tag_112_and_the_pen_class_rule(workdir, spec_pub):
    y = workdir / 'pen.json'
    y.write_text('{"sequence_number": 1, "vendor_pen": 41381, "class": "c",'
                 ' "components": [{"id": ["x"], "file": "cfg.bin", "uri": "#cfg"}],'
                 ' "signing": {"keys": ["key.pem"]}}')
    env, man = _manifest(release.build(release.load(str(y))).envelope)
    params = cbor.loads(cbor.loads(man[codes.MAN_COMMON])[codes.COMMON_SHARED])[1]
    assert params[codes.P_VENDOR] == cbor.Tag(codes.PEN_TAG, bytes([0x82, 0xc3, 0x25]))
    assert params[codes.P_CLASS] == ids.pen_class_uuid(41381, 'c').bytes


def test_entry_offsets_point_at_each_member(workdir):
    built = release.build(release.load(str(workdir / 'release.json')))
    env = cbor.loads(built.envelope).value
    entries = entry_offsets(built.envelope)
    assert len(entries) == len(env)
    for key, e in entries.items():
        k = e['key']
        assert key == (f'"{k}"' if isinstance(k, str) else str(k))
        assert built.envelope[e['content_offset']:e['content_offset'] + e['content_size']] == env[k]
        assert built.envelope[e['offset']:e['offset'] + e['size']] == cbor.dumps(env[k])


ONE = [{'id': ['x'], 'file': 'cfg.bin', 'uri': 'a'}]
SIGN = {'keys': ['key.pem']}


@pytest.mark.parametrize('spec,message', [
    ({'sequence_number': 9, 'vendor': 'v', 'class': 'c', 'components': [], 'signing': SIGN}, 'no components'),
    ({'sequence_number': 9, 'class': 'c', 'components': ONE, 'signing': SIGN}, 'vendor'),
    ({'sequence_number': 9, 'vendor': 'v', 'class': 'c', 'components': ONE}, 'no signing key'),
    ({'sequence_number': 9, 'vendor': 'v', 'class': 'c', 'signing': SIGN,
      'components': ONE + [{'id': ['x'], 'file': 'cfg.bin', 'uri': 'b'}]}, 'listed twice'),
    ({'sequence_number': 9, 'vendor': 'v', 'class': 'c', 'components': ONE,
      'signing': {'keys': ['key.pem'], 'alg': 'EdDSA'}}, 'signing.alg'),
    ({'sequence_number': 3, 'vendor': 'v', 'class': 'c', 'components': ONE, 'signing': SIGN}, 'below the floor'),
    ({'sequence_number': 9, 'vendor': 'v', 'class': 'c', 'signing': SIGN,
      'components': [{'id': ['x'], 'file': 'cfg.bin'}]}, 'component 1 has no "uri"'),
    ({'sequence_number': 9, 'vendor': 'v', 'class': 'c', 'signing': SIGN,
      'components': [{'id': ['x'], 'file': 'gone.bin', 'uri': 'a'}]}, 'cannot read'),
])
def test_bad_release_is_refused(workdir, spec, message):
    y = workdir / 'bad.json'
    y.write_text(json.dumps(spec))
    with pytest.raises(release.ReleaseError, match=message):
        release.load(str(y), min_seq=5)


def test_rsa_key_is_refused(workdir):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    k = rsa.generate_private_key(65537, 2048)
    (workdir / 'rsa.pem').write_bytes(k.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                                      serialization.NoEncryption()))
    with pytest.raises(keys.KeyFileError, match='P-256'):
        release.load(str(workdir / 'release.json'), key_paths=[str(workdir / 'rsa.pem')])


def test_floor_from_sdkconfig(tmp_path):
    (tmp_path / 'sdkconfig').write_text('CONFIG_FOO=y\nCONFIG_ESP_SUIT_OTA_INITIAL_SEQ=1700000000\n')
    assert release.read_floor(str(tmp_path)) == 1700000000
    assert release.read_floor(str(tmp_path / 'build')) == 1700000000   # the project next to its build dir
    with pytest.raises(release.ReleaseError, match='no sdkconfig'):
        release.read_floor(str(tmp_path / 'a' / 'b'))  # named, and nothing there: no silent floor of 0
    assert release.read_floor(None) == 0               # no build directory at all


# ---------- digest and size, invoke, component text, A/B slots, class_id ----------

def _write(workdir, spec):
    spec = {'sequence_number': 9, 'vendor': 'espressif.com', 'class': 'tool-test', 'signing': SIGN, **spec}
    if spec['class'] is None:
        del spec['class']
    (workdir / 'r.json').write_text(json.dumps(spec))
    return str(workdir / 'r.json')


def test_ab_slots_from_files_build_verify_and_check_each_payload(workdir, spec_pub):
    (workdir / 'b.bin').write_bytes(b'slot B image' * 10)
    r = release.load(_write(workdir, {'components': [{'id': ['esp32c5', 'app'], 'slots': [
        {'file': 'app.bin', 'uri': 'app_a.bin'}, {'file': 'b.bin', 'uri': 'app_b.bin'}]}]}))
    built = release.build(r)
    payloads = {'app_a.bin': (workdir / 'app.bin').read_bytes(), 'app_b.bin': (workdir / 'b.bin').read_bytes()}
    report = verify(built.envelope, [spec_pub], payloads)
    assert report.ok, str(report)
    assert [c['slot'] for c in report.components] == [0, 1]
    swapped = {'app_a.bin': payloads['app_b.bin'], 'app_b.bin': payloads['app_a.bin']}
    assert not verify(built.envelope, [spec_pub], swapped).ok
    assert [p for p, _, _ in release.fetched_payloads(r)] == ['app_a.bin', 'app_b.bin']


def test_ab_slots_encrypt_each_slot_and_can_be_enclosed(workdir, spec_pub):
    dev = keys.generate()
    (workdir / 'dev.bin').write_bytes(keys.anchor(dev.public_key()))
    (workdir / 'b.bin').write_bytes(b'B' * 300)
    r = release.load(_write(workdir, {'encryption': {'recipient': 'dev.bin'}, 'components': [
        {'id': ['app'], 'slots': [{'file': 'app.bin', 'uri': '#a'}, {'file': 'b.bin', 'uri': '#b'}],
         'skip_if_installed': True}]}))
    built = release.build(r)
    assert {'#a', '#b'} <= set(cbor.loads(built.envelope).value)
    report = verify(built.envelope, [spec_pub], recipient_private=dev)
    assert report.ok, str(report)
    slots = [c for c in report.components if not c.get('staging')]
    assert len(slots) == 2 and all(c['encryption_info'] for c in slots)
    assert [c['id'] for c in report.components if c.get('staging')] == [['staging']]
    assert built.info['profile'] == 'suit-sha256-esp256-ecdh-a128gcm'


def test_invoke_in_a_multi_component_release_sets_the_index(workdir):
    r = release.load(_write(workdir, {'components': [
        {'id': ['app'], 'file': 'app.bin', 'uri': 'app.bin', 'invoke': True},
        {'id': ['cfg'], 'file': 'cfg.bin', 'uri': 'cfg.bin'}]}))
    man = cbor.loads(release.build(r).manifest)
    assert cbor.loads(man[codes.MAN_INVOKE]) == [codes.SET_INDEX, 0, codes.INVOKE, codes.REP_FAIL]


def test_a_digest_only_component_beside_a_fetched_one_is_not_installed(workdir, spec_pub):
    r = release.load(_write(workdir, {'components': [
        {'id': ['boot'], 'digest': '11' * 32, 'size': 4096},
        {'id': ['app'], 'file': 'app.bin', 'uri': 'app.bin'}]}))
    built = release.build(r)
    install = cbor.loads(cbor.loads(built.manifest)[codes.MAN_INSTALL])
    assert install[:2] == [codes.SET_INDEX, 1] and codes.SET_INDEX not in install[2:]
    assert verify(built.envelope, [spec_pub]).ok
    assert [p for p, _, _ in release.fetched_payloads(r)] == ['app.bin']


def test_class_id_and_hex_identifier_parts(workdir):
    r = release.load(_write(workdir, {'class': None, 'class_id': '00112233-4455-6677-8899-aabbccddeeff',
                                      'components': [{'id': [{'hex': '00ff'}, 'app'], 'file': 'app.bin',
                                                      'uri': 'a'}]}))
    assert r.class_id == bytes.fromhex('00112233445566778899aabbccddeeff')
    assert r.components[0].id == [b'\x00\xff', b'app']


DIG = {'digest': '22' * 32, 'size': 10}


@pytest.mark.parametrize('extra,message', [
    ({'components': [{'id': ['x'], 'digest': '22' * 32}]}, '"digest" and "size" go together'),
    ({'components': [{'id': ['x'], 'file': 'cfg.bin', 'uri': 'a', **DIG}]}, 'not both'),
    ({'components': [{'id': ['x'], 'digest': '22' * 31, 'size': 10}]}, '32 bytes'),
    ({'components': [{'id': ['x'], 'digest': 'zz' * 32, 'size': 10}]}, 'not hex'),
    ({'components': [{'id': ['x'], 'digest': '22' * 32, 'size': -1}]}, '"size" in component 1 is between 0 and'),
    ({'components': [{'id': ['x'], 'digest': '22' * 32, 'size': 2 ** 64}]}, '"size" in component 1 is between 0 and'),
    ({'components': [{'id': ['x'], 'slots': [{'digest': '22' * 32, 'size': 2 ** 64}]}]},
     '"size" in component 1 slot 0 is between 0 and'),
    ({'components': [{'id': ['x'], **DIG, 'uri': '#x'}]}, 'carried in the envelope needs its "file"'),
    ({'components': [{'id': ['x'], **DIG, 'skip_if_installed': True}]}, 'skip_if_installed needs a "uri"'),
    ({'components': [{'id': ['x'], 'slots': [DIG]}]}, 'two or more'),
    ({'components': [{'id': ['x'], 'uri': 'a', 'slots': [DIG, DIG]}]}, 'goes inside each slot'),
    ({'components': [{'id': ['x'], 'slots': [{**DIG, 'uri': 'a'}, DIG]}]}, 'every slot a "uri", or none'),
    ({'components': [{'id': ['x'], 'slots': [{'file': 'cfg.bin'}, DIG]}]}, 'slot 0 has no "uri"'),
    ({'components': [{'id': [1], **DIG}]}, 'identifier part is text'),
    ({'components': [{'id': [{'hex': '00', 'x': 1}], **DIG}]}, 'identifier part is text'),
    ({'components': [{'id': ['x'], **DIG, 'text': {'en': {'colour': 'red'}}}]}, 'unknown field "colour"'),
    ({'text': {'en': {'release-notes': 'x'}}, 'components': [{'id': ['x'], **DIG}]}, 'unknown field'),
    ({'class_id': 'aa' * 16, 'components': [{'id': ['x'], **DIG}]}, 'not both'),
    ({'class': None, 'class_id': 'aa' * 15, 'components': [{'id': ['x'], **DIG}]}, '16 bytes'),
])
def test_bad_new_keys_are_refused(workdir, extra, message):
    with pytest.raises(release.ReleaseError, match=message):
        release.load(_write(workdir, extra))


def test_a_digest_only_component_cannot_be_encrypted(workdir):
    (workdir / 'dev.bin').write_bytes(keys.anchor(keys.generate().public_key()))
    path = _write(workdir, {'encryption': {'recipient': 'dev.bin'}, 'components': [{'id': ['x'], **DIG}]})
    with pytest.raises(release.ReleaseError, match='encryption needs the payload "file"'):
        release.load(path)
    path = _write(workdir, {'encryption': {'recipient': 'dev.bin'},
                            'components': [{'id': ['x'], **DIG, 'encrypt': False}]})
    assert release.load(path).components[0].encryption_info is None


# ---------- component text keys and the drafts that define them (review nit) ----------

def test_component_text_keys_are_those_of_the_two_drafts():
    """Keys 1 to 6: draft-ietf-suit-manifest-38 section 8.4.4. Keys 7 and 8:
    draft-ietf-suit-update-management-17 sections 3.3 and 3.4. Nothing else."""
    assert codes.MANIFEST_COMPONENT_TEXT_KEYS == {
        'vendor-name': 1, 'model-name': 2, 'vendor-domain': 3, 'model-info': 4,
        'component-description': 5, 'component-version': 6}
    assert codes.UPDATE_MANAGEMENT_COMPONENT_TEXT_KEYS == {'version-required': 7, 'current-version': 8}
    assert codes.COMPONENT_TEXT_KEYS == {**codes.MANIFEST_COMPONENT_TEXT_KEYS,
                                         **codes.UPDATE_MANAGEMENT_COMPONENT_TEXT_KEYS}
    assert sorted(codes.COMPONENT_TEXT_KEYS.values()) == list(range(1, 9))


def test_update_management_text_keys_are_written_under_their_numbers(workdir, spec_pub):
    r = release.load(_write(workdir, {'components': [{'id': ['app'], 'file': 'app.bin', 'uri': 'app.bin', 'text': {
        'en': {'component-version': '1.2.3', 'version-required': '>=1.0.0', 'current-version': '1.2.3'}}}]}))
    built = release.build(r, inline_text=True)
    text = cbor.loads(cbor.loads(built.manifest)[codes.MAN_TEXT])
    assert text == {'en': {(b'app',): {6: '1.2.3', 7: '>=1.0.0', 8: '1.2.3'}}}
    assert verify(built.envelope, [spec_pub]).ok


def test_no_a_b_reference_points_at_section_7_6():
    """A/B images are section 7.7 of draft-ietf-suit-manifest-38 ("A/B Image Template");
    7.6 is "Load from Nonvolatile Storage Template"."""
    import glob
    import os
    from conftest import TOOLS
    files = [f for pattern in ('esp_suit_tool/*.py', 'tests/*.py', 'docs/*.md', 'README.md')
             for f in glob.glob(os.path.join(TOOLS, pattern))]
    assert files
    stale = [f'{os.path.relpath(f, TOOLS)}:{n}' for f in files
             for n, line in enumerate(open(f, encoding='utf-8'), 1)
             if 'A/B' in line and 'section 7.6' in line and 'stale' not in line]
    assert not stale, stale


def test_the_floor_is_found_beside_a_windows_build_dir_with_a_trailing_backslash(monkeypatch):
    """rstrip('/') left the trailing backslash, so dirname gave the build directory itself and the
    sdkconfig beside it was never read."""
    import ntpath
    from types import SimpleNamespace
    seen = []
    path = SimpleNamespace(dirname=ntpath.dirname, normpath=ntpath.normpath, join=ntpath.join,
                           exists=lambda p: seen.append(p) or False)
    monkeypatch.setattr(release, 'os', SimpleNamespace(path=path))
    assert release.floor_source('C:\\proj\\build\\') is None
    assert 'C:\\proj\\sdkconfig' in seen, seen


def test_an_empty_signing_alg_is_refused_not_taken_for_the_default(workdir):
    """An empty signing.alg was falsy, so the or-chain fell back to the key's default algorithm."""
    spec = json.loads((workdir / 'release.json').read_text())
    spec.setdefault('signing', {})['alg'] = ''
    with pytest.raises(release.ReleaseError, match='signing.alg must be one of'):
        release.from_spec(spec, str(workdir))


def test_an_integrated_uri_that_reads_as_a_member_number_keeps_its_own_entry(workdir):
    """URI "2" and member 2 were both named "2", so one entry replaced the other."""
    spec = json.loads((workdir / 'release.json').read_text())
    for c in spec['components']:
        if c.get('uri', '').startswith('#'):
            c['uri'] = '2'
            c['prefetch'] = True
    (workdir / 'release.json').write_text(json.dumps(spec))
    built = release.build(release.load(str(workdir / 'release.json')))
    env = cbor.loads(built.envelope).value
    assert '2' in env and 2 in env
    entries = entry_offsets(built.envelope)
    assert entries['2']['key'] == 2 and entries['"2"']['key'] == '2' and len(entries) == len(env)


@pytest.mark.parametrize('where', ['vendor', 'key'])
def test_a_lone_surrogate_in_the_release_is_a_release_error(workdir, where):
    """json.loads takes an escaped lone surrogate into a str, and encoding it later raised
    UnicodeEncodeError, a traceback in create."""
    text = (workdir / 'release.json').read_text()
    spec = json.loads(text)
    if where == 'vendor':
        spec['vendor'] = 'PLACEHOLDER'
    else:
        spec['PLACEHOLDER'] = 1
    (workdir / 'release.json').write_text(json.dumps(spec).replace('PLACEHOLDER', 'a\\ud800b'))
    with pytest.raises(release.ReleaseError, match='lone surrogate'):
        release.load(str(workdir / 'release.json'))


def test_a_raw_file_is_never_taken_for_a_key_wrap_key(workdir):
    """A raw 32-byte file was taken as an A256KW kek, and a public Ed25519 or X25519 anchor is one:
    anyone with the anchor could then unwrap the content key."""
    anchor = keys.anchor(keys.generate('ed25519').public_key())
    (workdir / 'anchor.bin').write_bytes(anchor)
    spec = json.loads((workdir / 'release.json').read_text())
    spec['encryption'] = {'kek': 'anchor.bin'}
    with pytest.raises(release.ReleaseError, match='a raw file is not taken for one'):
        release.from_spec(spec, str(workdir))
    secret = keys.generate('aes256kw')
    assert isinstance(secret, keys.KwSecret)
    keys.write_private(secret, str(workdir / 'dev.kw'))
    assert keys.load_any(str(workdir / 'dev.kw')) == secret
    spec['encryption'] = {'kek': 'dev.kw'}
    assert release.from_spec(spec, str(workdir)).components


def test_encrypt_true_without_an_encryption_block_is_refused(workdir):
    """An explicit "encrypt": true with no encryption block built the payload in plaintext."""
    spec = json.loads((workdir / 'release.json').read_text())
    spec.pop('encryption', None)
    spec['components'][0]['encrypt'] = True
    with pytest.raises(release.ReleaseError, match='"encrypt": true, but the release has no "encryption"'):
        release.from_spec(spec, str(workdir))
    spec['components'][0]['encrypt'] = False
    assert release.from_spec(spec, str(workdir)).components


def test_uris_that_differ_only_in_scheme_or_host_case_are_one_resource(workdir):
    """https://CDN.example/x.bin and https://cdn.example/x.bin name one file, but were compared as
    different strings, so two payloads could claim it."""
    spec = json.loads((workdir / 'release.json').read_text())
    spec.pop('encryption', None)
    spec['components'] = [{'id': ['a'], 'file': 'app.bin', 'uri': 'HTTPS://CDN.example/x.bin'},
                          {'id': ['b'], 'file': 'cfg.bin', 'uri': 'https://cdn.example/x.bin'}]
    with pytest.raises(release.ReleaseError, match='both use'):
        release.from_spec(spec, str(workdir))
    spec['components'][1]['uri'] = 'https://cdn.example/X.bin'      # the path keeps its case
    assert len(release.from_spec(spec, str(workdir)).components) == 2


@pytest.mark.parametrize('a, b', [
    ('https://cdn.example/x.bin#a', 'https://cdn.example/x.bin#b'),
    ('https://cdn.example:443/x.bin', 'https://cdn.example/x.bin'),
    ('http://cdn.example:80/x.bin', 'http://cdn.example/x.bin'),
    ('https://cdn.example/%7Efw/x.bin', 'https://cdn.example/~fw/x.bin'),
    ('https://cdn.example/a%2fb', 'https://cdn.example/a%2Fb'),
])
def test_uris_that_name_one_fetched_resource_are_one(a, b):
    """A fragment, a default port or an escaped unreserved character made two strings of one resource."""
    assert release._resource(a) == release._resource(b)


@pytest.mark.parametrize('a, b', [
    ('https://cdn.example:8443/x.bin', 'https://cdn.example/x.bin'),
    ('https://cdn.example/a%2Fb', 'https://cdn.example/a/b'),
    ('https://cdn.example/X.bin', 'https://cdn.example/x.bin'),
    ('#a', '#A'),
])
def test_uris_of_different_resources_stay_apart(a, b):
    assert release._resource(a) != release._resource(b)


def test_one_resource_under_two_spellings_is_hosted_once(workdir):
    """The collision check grouped HTTPS://CDN.example and https://cdn.example, but the payload list
    did not, so --payload-dir tried to write fw.bin twice."""
    spec = json.loads((workdir / 'release.json').read_text())
    spec.pop('encryption', None)
    spec['components'] = [{'id': ['a'], 'file': 'app.bin', 'uri': 'HTTPS://CDN.example/fw.bin'},
                          {'id': ['b'], 'file': 'app.bin', 'uri': 'https://cdn.example:443/fw.bin'}]
    r = release.from_spec(spec, str(workdir))
    assert [p for p, _, _ in release.fetched_payloads(r)] == ['fw.bin']


@pytest.mark.parametrize('a, b', [
    ('https://%63dn.example/fw.bin', 'https://cdn.example/fw.bin'),
    ('https://cdn.example/a/../fw.bin', 'https://cdn.example/fw.bin'),
    ('https://cdn.example/./fw.bin', 'https://cdn.example/fw.bin'),
    ('https://cdn.example/a/%2E%2E/fw.bin', 'https://cdn.example/fw.bin'),
    ('//CDN.example/fw.bin', '//cdn.example/fw.bin'),
    ('https://cdn.example', 'https://cdn.example/'),
    ('dir/../fw.bin', 'fw.bin'),
])
def test_more_spellings_of_one_resource_are_one(a, b):
    """Escaped host characters, dot segments and host case in a scheme-relative URI made two keys
    of one resource."""
    assert release._resource(a) == release._resource(b)


@pytest.mark.parametrize('a, b', [('../fw.bin', 'fw.bin'),
                                  ('https://cdn.example/a/fw.bin', 'https://cdn.example/fw.bin')])
def test_dot_segments_that_change_the_resource_stay_apart(a, b):
    assert release._resource(a) != release._resource(b)


@pytest.mark.parametrize('uri', ['https://host//fw.bin', 'dir//x.bin', '/a//b.bin'])
def test_a_uri_with_an_empty_path_segment_names_no_file(uri):
    """lstrip('/') dropped the empty segment, so https://host//fw.bin was written as fw.bin."""
    with pytest.raises(release.ReleaseError, match='empty part'):
        release.payload_path(uri)


@pytest.mark.parametrize('a, b, same', [('a/../../fw.bin', '../fw.bin', True), ('a/b/../../../x.bin', '../x.bin', True),
                                        ('../a/../fw.bin', '../fw.bin', True), ('../../fw.bin', '../fw.bin', False)])
def test_leading_dot_dot_segments_are_kept_and_the_rest_removed(a, b, same):
    """A relative path that climbed above its start was kept whole, so a/../../fw.bin and ../fw.bin,
    one resource against any base, were two keys."""
    assert (release._resource(a) == release._resource(b)) is same


def test_a_uri_with_and_without_its_root_slash_is_one_file():
    """https://host was the file "host" and https://host/ an error, though _resource takes them as one."""
    assert release.payload_path('https://fw.example') == release.payload_path('https://fw.example/') == 'fw.example'


@pytest.mark.parametrize('uri, ok', [('https://user@one@host/fw.bin', False), ('//a@b@host/fw.bin', False),
                                     ('https://user%40one@host/fw.bin', True), ('https://host/a@b.bin', True)])
def test_an_authority_has_at_most_one_raw_at(uri, ok):
    """urlsplit took user@one@host, which parsers read as two different hosts."""
    if ok:
        release.check_uri(uri, 'uri')
    else:
        with pytest.raises(release.ReleaseError, match='more than one "@"'):
            release.check_uri(uri, 'uri')


@pytest.mark.parametrize('name', ['COM0.bin', 'LPT0', 'com0.txt'])
def test_com0_and_lpt0_are_ordinary_file_names(name):
    """Only COM1-9 and LPT1-9 (and the superscripts) are Windows device names."""
    assert release.payload_path(name) == name


@pytest.mark.parametrize('a, b', [('https://[2001:db8::1]/fw.bin', 'https://[2001:0DB8:0:0:0:0:0:1]/fw.bin'),
                                  ('https://[::ffff:1.2.3.4]:8443/x', 'https://[0:0:0:0:0:ffff:102:304]:8443/x')])
def test_ipv6_literals_in_any_spelling_are_one_resource(a, b):
    """Equivalent IPv6 spellings were different keys, so two payloads could be signed for one resource."""
    assert release._resource(a) == release._resource(b)


@pytest.mark.parametrize('uri', ['https://HOST', 'https://host:443/', 'https://Host/'])
def test_a_pathless_uri_is_the_file_of_its_host_as_compared(uri):
    """The raw authority named the file, so https://HOST and https://host/ were two files for one resource."""
    assert release.payload_path(uri) == 'host'


@pytest.mark.parametrize('uri, path', [('./fw.bin', 'fw.bin'), ('a/./b.bin', os.path.join('a', 'b.bin')),
                                       ('%2e/fw.bin', 'fw.bin'), ('https://h/./x/fw.bin', os.path.join('x', 'fw.bin')),
                                       ('a/./../b.bin', 'b.bin')])
def test_dot_segments_name_the_folder_they_stand_in(uri, path):
    """./fw.bin, a valid relative URI, was refused for the payload folder."""
    assert release.payload_path(uri) == path


@pytest.mark.parametrize('uri', ['./', '.', './/fw.bin', 'fw/.', 'x/../../fw.bin'])
def test_only_single_dots_go_empty_and_dot_dot_segments_stay_refused(uri):
    with pytest.raises(release.ReleaseError, match='does not name a file|names a folder'):
        release.payload_path(uri)


# ---------- sweep: one key per resource, one file per key ----------

@pytest.mark.parametrize('a, b', [('http://h/x/../fw.bin', 'http://h/fw.bin'), ('http://h:/a', 'http://h/a'),
                                  ('http://h:08080/a', 'http://h:8080/a'), ('http://[V1.x]/a', 'http://[v1.x]/a')])
def test_equivalent_uris_are_one_key_and_one_file(a, b):
    """Dot segments, an empty port and a port's leading zeros were in the key, or only in the key and
    not in payload_path, so one resource had two keys or two files."""
    assert release._resource(a) == release._resource(b)
    pa = release.payload_path(a) if 'V1' not in a else None
    assert pa is None or pa == release.payload_path(b)


@pytest.mark.parametrize('a, b', [('./urn:b', 'urn:b'), ('.//x', '/x'), ('//?q', '?q'), ('http://h/a?', 'http://h/a')])
def test_different_references_are_different_keys(a, b):
    """The key was a string rebuilt with urlunsplit, which read ./urn:b back as urn:b and .//x as /x;
    an empty query was dropped."""
    assert release._resource(a) != release._resource(b)


def _payload_release(uris):
    comps = [release.Component(id=[], data=b'x', uri=u, digest_alg=codes.SHA256) for u in uris]
    return type('R', (), {'components': [type('C', (), {'payloads': [c]})() for c in comps]})()


def test_every_spelling_is_checked_before_duplicates_go():
    """The second spelling of one resource was skipped before payload_path, so .//x wrote no file
    and no error came."""
    with pytest.raises(release.ReleaseError, match='does not name a file'):
        release.fetched_payloads(_payload_release(['/x', './/x']))


@pytest.mark.parametrize('uris', [['http://h/a', 'http://h/a/x'], ['http://h/A/x', 'http://h/a']])
def test_a_file_that_another_payload_needs_as_a_folder_is_refused(uris):
    """a and a/x passed the check, and create crashed writing one over the other."""
    with pytest.raises(release.ReleaseError, match='needs the other as a folder'):
        release.fetched_payloads(_payload_release(uris))


def test_a_character_unassigned_in_unicode_is_refused():
    """Python's tables could not tell which names macOS folds it together with."""
    with pytest.raises(release.ReleaseError, match='unassigned'):
        release.payload_path('http://h/%EA%9F%9C.bin')


@pytest.mark.parametrize('uri', ['fw.bin?u=http://a@b@c', 'fw.bin#http://a@b@c', '/fw.bin?r=https://u@v@w'])
def test_an_at_outside_the_authority_is_fine(uri):
    """The "@" count ran on any text after "//", the query and fragment included."""
    release.check_uri(uri, 'uri')


@pytest.mark.parametrize('name', ['CON .bin', 'COM1  .txt', 'nul .tar.gz'])
def test_a_device_name_with_spaces_before_its_extension_is_refused(name):
    with pytest.raises(release.ReleaseError, match='device name'):
        release.payload_path(name.replace(' ', '%20'))
