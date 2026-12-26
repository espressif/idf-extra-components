# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""What `esp-suit create` writes, checked against the drafts without the tool's own code.

Every envelope here is decoded with cbor2 and checked with the cryptography package directly, so a
mistake shared by the tool's encoder and its own verifier cannot hide. Each test names the section
of the draft it checks:

  manifest    draft-ietf-suit-manifest-38
  encryption  draft-ietf-suit-firmware-encryption
  profiles    draft-ietf-suit-mti
"""
import hashlib
import json

import cbor2
import pytest
from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives.keywrap import aes_key_unwrap

from esp_suit_tool import keys, release

ENVELOPE_TAG, SIGN1_TAG, ENCRYPT_TAG = 107, 18, 96
SHA256 = -16
SIGNATURE_ALGS = (-7, -9)                       # ES256, ESP256
CONDITIONS = {1, 2, 3, 5, 6, 14, 24}            # their argument is a reporting policy
DIRECTIVES = {12, 15, 18, 20, 21, 22, 23, 31, 32}
SEVERABLE = (16, 20, 23)
MTI = {                                         # draft-ietf-suit-mti: content, key exchange
    'suit-sha256-esp256-ecdh-a128ctr': (-65534, -29),
    'suit-sha256-esp256-ecdh-a128gcm': (1, -29),
}


def write_release(tmp, spec, files):
    for name, data in files.items():
        (tmp / name).write_bytes(data)
    keys.write_private(keys.generate(), str(tmp / 'sign.pem'))
    spec = dict({'sequence_number': 42, 'vendor': 'espressif.com', 'class': 'compliance',
                 'signing': {'keys': ['sign.pem']}}, **spec)
    (tmp / 'release.json').write_text(json.dumps(spec))
    r = release.load(str(tmp / 'release.json'))
    return r, release.build(r)


@pytest.fixture
def device():
    return keys.generate()


@pytest.fixture
def full(tmp_path, device):
    """One release that uses every feature the tool writes."""
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(device.public_key()))
    spec = {
        'reference_uri': 'https://ota.example.com/release.suit',
        'text': {'en': {'update-description': 'compliance release'}},
        'components': [
            {'id': ['esp32c5', 'app'], 'file': 'app.bin', 'uri': 'app.bin', 'skip_if_installed': True},
            {'id': ['esp32c5', 'cfg'], 'file': 'cfg.bin', 'uri': '#cfg', 'encrypt': False},
            {'id': ['esp32c5', 'f1'], 'file': 'f1.bin', 'uri': 'https://cdn.example.com/f1.bin'},
        ],
        'encryption': {'recipient': 'dev.bin', 'content': 'A128GCM'},
    }
    files = {'app.bin': bytes([0xE9]) + bytes(range(256)) * 40, 'cfg.bin': b'CFG-' + bytes(60),
             'f1.bin': b'F1-DATA' + bytes(range(200))}
    r, built = write_release(tmp_path, spec, files)
    return r, built, files


def decode(built):
    tagged = cbor2.loads(built.envelope)
    assert isinstance(tagged, cbor2.CBORTag) and tagged.tag == ENVELOPE_TAG
    env = tagged.value
    manifest = cbor2.loads(env[3])
    return env, manifest


def sequences(manifest, env):
    """(name, decoded command sequence) for every sequence in the manifest, severed ones included."""
    common = cbor2.loads(manifest[3])
    out = [('shared', cbor2.loads(common[4]))]
    for key, name in ((7, 'validate'), (8, 'load'), (9, 'invoke'), (16, 'payload-fetch'), (20, 'install')):
        if key in manifest:
            member = env[key] if isinstance(manifest[key], list) else manifest[key]
            out.append((name, cbor2.loads(member)))
    return out


def walk(seq):
    """Every (command, argument) pair, descending into try-each and run-sequence."""
    assert isinstance(seq, list) and len(seq) % 2 == 0, 'a command sequence is a list of pairs'
    for cmd, arg in zip(seq[::2], seq[1::2]):
        yield cmd, arg
        if cmd == 15:
            for branch in arg:
                yield from walk(cbor2.loads(branch))
        elif cmd == 32:
            yield from walk(cbor2.loads(arg))


def is_shortest_definite(data):
    """RFC 8949 section 4.2.1: shortest heads, definite lengths, map keys in bytewise order."""
    def item(pos):
        ib = data[pos]
        major, ai = ib >> 5, ib & 0x1f
        if ai == 31:
            raise AssertionError('indefinite length')
        if ai < 24:
            val, pos = ai, pos + 1
        else:
            size = {24: 1, 25: 2, 26: 4, 27: 8}[ai]
            val = int.from_bytes(data[pos + 1:pos + 1 + size], 'big')
            minimum = {1: 24, 2: 256, 4: 65536, 8: 1 << 32}[size]
            if major != 7 and val < minimum:
                raise AssertionError('a head is longer than it needs to be')
            pos += 1 + size
        if major in (2, 3):
            return pos + val
        if major == 4:
            for _ in range(val):
                pos = item(pos)
            return pos
        if major == 5:
            last = None
            for _ in range(val):
                start = pos
                pos = item(pos)
                key = data[start:pos]
                if last is not None and key <= last:
                    raise AssertionError('map keys are not in bytewise order')
                last = key
                pos = item(pos)
            return pos
        if major == 6:
            return item(pos)
        return pos
    return item(0) == len(data)


# ---------- manifest draft ----------

def test_s8_envelope_is_tag_107_with_only_known_members(full):
    _, built, _ = full
    env, _ = decode(built)
    for k in env:
        assert k in (2, 3) + SEVERABLE or (isinstance(k, str) and k.startswith('#'))


def test_s8_every_cbor_item_is_deterministic(full):
    _, built, _ = full
    env, manifest = decode(built)
    items = [built.envelope, env[2], env[3], manifest[3]] + [env[k] for k in SEVERABLE if k in env]
    auth = cbor2.loads(env[2])
    items += list(auth)
    items += [m for m in (manifest.get(k) for k in (7, 20)) if isinstance(m, bytes)]
    for data in items:
        assert is_shortest_definite(data)


def test_s8_3_digest_covers_the_manifest_bstr(full):
    _, built, _ = full
    env, _ = decode(built)
    auth = cbor2.loads(env[2])
    alg, value = cbor2.loads(auth[0])
    assert alg == SHA256
    assert value == hashlib.sha256(cbor2.dumps(env[3])).digest()


def test_s8_3_cose_sign1_is_detached_and_verifies(full):
    """Sig_structure of RFC 9052 section 4.4 over the SUIT_Digest, checked with cryptography."""
    r, built, _ = full
    env, _ = decode(built)
    auth = cbor2.loads(env[2])
    assert len(auth) == 1 + len(r.signers)
    for block, signer in zip(auth[1:], r.signers):
        sign1 = cbor2.loads(block)
        assert isinstance(sign1, cbor2.CBORTag) and sign1.tag == SIGN1_TAG
        protected, unprotected, payload, signature = sign1.value
        assert payload is None, 'the payload is detached'
        assert cbor2.loads(protected)[1] in SIGNATURE_ALGS
        assert len(signature) == 64
        tbs = cbor2.dumps(['Signature1', protected, b'', auth[0]])
        der = encode_dss_signature(int.from_bytes(signature[:32], 'big'), int.from_bytes(signature[32:], 'big'))
        signer.key.public_key().verify(der, tbs, ec.ECDSA(hashes.SHA256()))


def test_s8_3_a_changed_manifest_fails_the_signature(full):
    r, built, _ = full
    env, _ = decode(built)
    auth = cbor2.loads(env[2])
    _, _, _, signature = cbor2.loads(auth[1]).value
    protected = cbor2.loads(auth[1]).value[0]
    other = cbor2.dumps([SHA256, hashlib.sha256(b'another manifest').digest()])
    der = encode_dss_signature(int.from_bytes(signature[:32], 'big'), int.from_bytes(signature[32:], 'big'))
    with pytest.raises(InvalidSignature):
        r.signers[0].key.public_key().verify(der, cbor2.dumps(['Signature1', protected, b'', other]),
                                             ec.ECDSA(hashes.SHA256()))


def test_s8_4_version_sequence_and_reference_uri(full):
    _, built, _ = full
    _, manifest = decode(built)
    assert manifest[1] == 1
    assert manifest[2] == 42
    assert manifest[4] == 'https://ota.example.com/release.suit'


def test_s8_4_5_components_are_arrays_of_byte_strings(full):
    _, built, _ = full
    _, manifest = decode(built)
    components = cbor2.loads(manifest[3])[2]
    # the encrypted payloads are fetched into the staging component, last
    assert components == [[b'esp32c5', b'app'], [b'esp32c5', b'cfg'], [b'esp32c5', b'f1'], [b'staging']]


def test_s8_4_6_every_sequence_is_well_formed(full):
    _, built, _ = full
    env, manifest = decode(built)
    for _, seq in sequences(manifest, env):
        for cmd, arg in walk(seq):
            assert cmd in CONDITIONS | DIRECTIVES, f'command {cmd} is not defined'
            if cmd in CONDITIONS:
                assert isinstance(arg, int) and 0 <= arg <= 15, 'a reporting policy'


def test_s8_4_10_1_with_several_components_each_sequence_starts_with_an_index(full):
    _, built, _ = full
    env, manifest = decode(built)
    for name, seq in sequences(manifest, env):
        assert seq[0] == 12, f'{name} does not begin with set-component-index'


def test_s7_1_shared_sequence_checks_vendor_and_class_for_every_component(full):
    r, built, _ = full
    env, manifest = decode(built)
    shared = sequences(manifest, env)[0][1]
    real = set(range(len(r.components)))      # the staging component, last, is not the device's image
    index, checked = None, {1: set(), 2: set()}
    for cmd, arg in walk(shared):
        if cmd == 12:
            index = arg
        if cmd == 20 and index in real:
            assert arg[1] == r.vendor and arg[2] == r.class_id
        if cmd in (1, 2):
            checked[cmd] |= real if index is True else {index}
    assert checked == {1: real, 2: real}, 'vendor and class are checked on every real component, and only those'


def test_s8_4_8_image_digest_and_size_describe_each_payload(full):
    r, built, files = full
    env, manifest = decode(built)
    shared = sequences(manifest, env)[0][1]
    params = [arg for cmd, arg in walk(shared) if cmd == 20]
    for c, p in zip(r.components, params):
        alg, value = cbor2.loads(p[3])
        assert alg == SHA256
        assert value == hashlib.sha256(c.image).digest(), 'the digest covers what lands in the slot'
        assert p[14] == len(c.image), 'the size describes the same bytes as the digest'


def test_s8_4_10_install_fetches_then_checks_the_image(full):
    _, built, _ = full
    env, manifest = decode(built)
    install = dict(sequences(manifest, env))['install']
    pairs = list(walk(install))
    fetches = [i for i, (cmd, _) in enumerate(pairs) if cmd == 21]
    assert len(fetches) == 3
    for i in fetches:
        assert pairs[i + 1][0] == 3, 'image-match follows every fetch'


def test_s7_3_skip_if_installed_is_a_try_each_that_ends_in_the_fetch(full):
    _, built, _ = full
    env, manifest = decode(built)
    install = dict(sequences(manifest, env))['install']
    tries = [arg for cmd, arg in zip(install[::2], install[1::2]) if cmd == 15]
    assert len(tries) == 1
    first, last = (cbor2.loads(b) for b in tries[0])
    assert first == [3, 15]
    assert 21 in last[::2]                       # the fetch, here of the ciphertext into staging


def test_s8_5_integrated_payload_sits_under_its_uri(full):
    _, built, files = full
    env, _ = decode(built)
    assert env['#cfg'] == files['cfg.bin']


def test_s8_5_severed_text_is_replaced_by_its_digest(full):
    _, built, _ = full
    env, manifest = decode(built)
    alg, value = manifest[23]
    assert alg == SHA256
    assert value == hashlib.sha256(cbor2.dumps(env[23])).digest()
    text = cbor2.loads(env[23])
    assert text['en'][2] == 'compliance release'


def test_s8_5_severed_install_is_replaced_by_its_digest(tmp_path):
    r, _ = write_release(tmp_path, {'components': [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}]},
                         {'a.bin': b'payload'})
    built = release.build(r, sever_install=True)
    env, manifest = decode(built)
    alg, value = manifest[20]
    assert alg == SHA256 and value == hashlib.sha256(cbor2.dumps(env[20])).digest()


# ---------- encryption draft ----------

def unwrap(info, device):
    """Section 5 of the encryption draft, written out from the text: the content key and IV."""
    enc = cbor2.loads(info)
    assert isinstance(enc, cbor2.CBORTag) and enc.tag == ENCRYPT_TAG
    protected, unprotected, ciphertext, recipients = enc.value
    assert ciphertext is None, 'the ciphertext is detached: it is the payload'
    rp, ru, wrapped = recipients[0]
    head = cbor2.loads(rp)
    assert head[1] == -29, 'ECDH-ES + A128KW'
    eph = ru[-1]
    assert eph[1] == 2 and eph[-1] == 1, 'an EC2 key on P-256'
    peer = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), b'\x04' + eph[-2] + eph[-3])
    shared = device.exchange(ec.ECDH(), peer)
    context = cbor2.dumps([-3, [None, None, None], [None, None, None], [128, rp, b'SUIT Payload Encryption']])
    kek = HKDF(algorithm=hashes.SHA256(), length=16, salt=head.get(-20), info=context).derive(shared)
    cek = aes_key_unwrap(kek, wrapped)
    alg = cbor2.loads(protected)[1] if protected else unprotected[1]
    return alg, cek, unprotected[5], protected


def test_enc_s5_the_payload_decrypts_without_the_tool(full, device):
    """AES-GCM with the Enc_structure of RFC 9052 section 5.3 as associated data."""
    r, _, files = full
    app = r.components[0]
    alg, cek, iv, protected = unwrap(app.encryption_info, device)
    assert alg == 1
    plain = AESGCM(cek).decrypt(iv, app.data, cbor2.dumps(['Encrypt', protected, b'']))
    assert plain == files['app.bin']


def test_enc_s5_aes_ctr_decrypts_without_the_tool(tmp_path, device):
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(device.public_key()))
    r, _ = write_release(tmp_path, {'components': [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}],
                                    'encryption': {'recipient': 'dev.bin', 'content': 'A128CTR'}},
                         {'a.bin': bytes(range(256)) * 3})
    c = r.components[0]
    alg, cek, iv, protected = unwrap(c.encryption_info, device)
    assert alg == -65534 and protected == b'', 'AES-CTR has a zero-length protected header'
    d = Cipher(algorithms.AES(cek), modes.CTR(iv)).decryptor()
    assert d.update(c.data) + d.finalize() == bytes(range(256)) * 3


def test_enc_encryption_info_is_parameter_19_in_install(full):
    r, built, _ = full
    env, manifest = decode(built)
    install = dict(sequences(manifest, env))['install']
    infos = [arg[19] for cmd, arg in walk(install) if cmd == 20 and 19 in arg]
    assert infos == [c.encryption_info for c in r.components if c.encryption_info is not None]
    assert len(infos) == 2, 'cfg was left in the clear with "encrypt": false'


def test_enc_every_release_has_a_fresh_content_key(tmp_path, device):
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(device.public_key()))
    spec = {'components': [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}], 'encryption': {'recipient': 'dev.bin'}}
    r1, _ = write_release(tmp_path, spec, {'a.bin': b'x' * 100})
    r2 = release.load(str(tmp_path / 'release.json'))
    assert unwrap(r1.components[0].encryption_info, device)[1] != unwrap(r2.components[0].encryption_info, device)[1]


# ---------- profiles draft ----------

@pytest.mark.parametrize('profile', sorted(MTI))
def test_mti_a_release_uses_exactly_one_profile(tmp_path, device, profile):
    content, kex = MTI[profile]
    name = {1: 'A128GCM', -65534: 'A128CTR'}[content]
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(device.public_key()))
    r, built = write_release(tmp_path, {'components': [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}],
                                        'encryption': {'recipient': 'dev.bin', 'content': name}},
                             {'a.bin': b'payload' * 10})
    env, _ = decode(built)
    auth = cbor2.loads(env[2])
    assert cbor2.loads(auth[0])[0] == SHA256
    assert cbor2.loads(cbor2.loads(auth[1]).value[0])[1] == -9, 'ESP256 is the default'
    alg, _, _, _ = unwrap(r.components[0].encryption_info, device)
    assert alg == content
    recipient = cbor2.loads(r.components[0].encryption_info).value[3][0]
    assert cbor2.loads(recipient[0])[1] == kex


@pytest.mark.parametrize('content, overhead', [('A128GCM', 16), ('A128CTR', 0)])
def test_enc_image_size_describes_the_decrypted_image(tmp_path, device, content, overhead):
    """Image digest and image size describe the same component, the one the device writes: the
    plaintext. Encryption draft Figure 14 (decrypt while fetching) has `image-size: 30 / size of
    plaintext payload /` for its 30-byte image. Only the fetched resource carries the GCM tag."""
    plain = b'This is a real firmware image.'                 # the draft's 30-byte sample
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(device.public_key()))
    r, built = write_release(tmp_path, {'components': [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}],
                                        'encryption': {'recipient': 'dev.bin', 'content': content}},
                             {'a.bin': plain})
    env, manifest = decode(built)
    p = next(arg for cmd, arg in walk(sequences(manifest, env)[0][1]) if cmd == 20)
    assert p[14] == 30
    assert cbor2.loads(p[3])[1] == hashlib.sha256(plain).digest()
    assert len(r.components[0].data) == 30 + overhead          # 46 for GCM, as in draft section 9.2
