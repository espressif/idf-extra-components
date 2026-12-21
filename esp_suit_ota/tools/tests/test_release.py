# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Envelopes built from a release description follow the draft's structure rules."""
import hashlib
import json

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
