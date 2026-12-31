# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Corner cases: hostile input to verify, the rarer release keys, every input error, and fuzzing.

verify runs on envelopes that come from outside the tool, so each malformed structure it can meet
is built here on purpose and must be refused with a reason, never accepted and never a crash.
"""
import json
import os
import random
import time

import pytest
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec, ed25519, x25519

from esp_suit_tool import cbor, codes, cose, ids, keys, release
from esp_suit_tool.cbor import Raw, Tag, dumps, loads
from esp_suit_tool.encrypt import (EncryptError, content_alg, decrypt_payload, describe, encrypt_payload,
                                   esdh_recipient, kw_recipient, parse_info, recipient_alg)
from esp_suit_tool.envelope import Signer, authentication, envelope
from esp_suit_tool.verify import verify

from conftest import run_cli

PLAIN = b'corner case payload ' * 20


# ---------- helpers ----------

@pytest.fixture
def built(workdir):
    return release.build(release.load(str(workdir / 'release.json')))


def members(env_bytes):
    return loads(env_bytes).value


def resign(spec_key, manifest, env, over=None, drop=()):
    """An envelope with this manifest (dict or bytes), validly signed, other members kept."""
    man = manifest if isinstance(manifest, bytes) else dumps(manifest)
    rest = {k: v for k, v in env.items() if k not in (codes.ENV_AUTH, codes.ENV_MANIFEST) and k not in drop}
    rest.update(over or {})
    return envelope(authentication(man, [Signer(spec_key)]), man, extra=rest)


def with_block(env, block):
    """The same envelope with its signature block replaced by block (any CBOR value)."""
    auth = loads(env[codes.ENV_AUTH])
    env = dict(env)
    env[codes.ENV_AUTH] = dumps([auth[0], dumps(block)])
    return dumps(Tag(codes.ENVELOPE_TAG, env))


def text(report):
    return str(report)


def write_release(tmp, spec, files=None):
    files = files or {'a.bin': PLAIN}
    for name, data in files.items():
        (tmp / name).write_bytes(data)
    if not (tmp / 'sign.pem').exists():
        keys.write_private(keys.generate(), str(tmp / 'sign.pem'))
    base = {'sequence_number': 1, 'vendor': 'example.com', 'class': 'corner',
            'components': [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}], 'signing': {'keys': ['sign.pem']}}
    base.update(spec)
    (tmp / 'release.json').write_text(json.dumps(base))
    return tmp / 'release.json'


# ======================================================================================
# HIGH: malformed authentication blocks
# ======================================================================================

ALG_ES = dumps({1: codes.ESP256})


@pytest.mark.parametrize('block, reason', [
    (Tag(16, [ALG_ES, {}, None, b'x' * 64, []]), 'neither a tagged COSE_Sign1 nor a tagged COSE_Mac0'),
    ([ALG_ES, {}, None, b'x' * 64], 'neither a tagged COSE_Sign1 nor a tagged COSE_Mac0'),
    (Tag(18, [ALG_ES, {}, None]), 'not an array of four'),
    (Tag(18, [ALG_ES, {}, b'embedded', b'x' * 64]), 'payload field must be nil'),
    (Tag(18, [ALG_ES, {}, None, 'text']), 'not a byte string'),
    (Tag(17, [ALG_ES, {}, None, b'x' * 32]), 'COSE_Mac0 algorithm -9 is not HMAC'),
    (Tag(18, [dumps({1: -36}), {}, None, b'x' * 132]), 'COSE_Sign1 algorithm -36'),
    (Tag(18, [ALG_ES, {}, None, b'x' * 63]), 'no given key verifies'),
])
def test_a_malformed_signature_block_is_refused_with_a_reason(built, spec_pub, block, reason):
    r = verify(with_block(members(built.envelope), block), [spec_pub])
    assert not r.ok
    assert reason in text(r)


@pytest.mark.parametrize('unprotected, reason', [
    (-1, 'unprotected header is not a map'),             # found by the fuzz test: a0 -> 20
    ([], 'unprotected header is not a map'),
    ({1: codes.ESP256}, 'both protected and unprotected'),
])
def test_the_unsigned_header_must_still_be_well_formed(built, spec_pub, unprotected, reason):
    """RFC 9052 section 3. The unprotected header is outside the signature, so a valid signature
    says nothing about it: its shape has to be checked on its own."""
    env = members(built.envelope)
    block = loads(loads(env[codes.ENV_AUTH])[1])
    block.value[1] = unprotected
    r = verify(with_block(env, block), [spec_pub])
    assert not r.ok and reason in text(r)


@pytest.mark.parametrize('protected, reason', [
    ('text', 'protected header is not a byte string'),
    (dumps([1]), 'protected header does not hold a map'),
])
def test_the_protected_header_must_be_a_bstr_holding_a_map(built, spec_pub, protected, reason):
    env = members(built.envelope)
    block = loads(loads(env[codes.ENV_AUTH])[1])
    block.value[0] = protected
    r = verify(with_block(env, block), [spec_pub])
    assert not r.ok and reason in text(r)


def test_cose_encrypt_headers_are_checked_too(device, info):
    p = body(info.info)
    with pytest.raises(EncryptError, match='unprotected header is not a map'):
        decrypt_payload(info.ciphertext, rebuilt([p[0], -1, None, p[3]]), device)
    with pytest.raises(EncryptError, match='unprotected header is not a map'):
        decrypt_payload(info.ciphertext, recipient_with(info.info, unprotected=-1), device)
    with pytest.raises(EncryptError, match='array of three'):
        decrypt_payload(info.ciphertext, rebuilt([p[0], p[1], None, [[b'', {}]]]), device)


def test_a_malformed_hss_signature_fails_without_a_crash(built):
    hss = keys.HssKey.generate(levels=1, lms_height=5)
    block = Tag(18, [dumps({1: codes.HSS_LMS}), {}, None, b'\x00' * 10])
    r = verify(with_block(members(built.envelope), block), [hss.public_key()])
    assert not r.ok and 'no given key verifies' in text(r)


def test_an_authentication_wrapper_without_a_block_is_refused(built, spec_pub):
    env = members(built.envelope)
    env[codes.ENV_AUTH] = dumps([loads(env[codes.ENV_AUTH])[0]])
    r = verify(dumps(Tag(107, env)), [spec_pub])
    assert not r.ok and 'needs a digest and at least one' in text(r)


def test_an_envelope_that_is_not_a_map_is_refused(spec_pub):
    r = verify(dumps(Tag(107, [1, 2])), [spec_pub])
    assert not r.ok and 'envelope is a map' in {c.name for c in r.failed()}


def test_an_unknown_extension_member_is_reported_but_allowed(built, spec_pub):
    env = members(built.envelope)
    env[99] = b'vendor extension'                    # outside the signed manifest, so the signature holds
    r = verify(dumps(Tag(107, env)), [spec_pub])
    assert r.ok, text(r)
    assert 'unknown members [99] will be skipped' in text(r)


def test_cose_signing_refuses_a_key_of_the_wrong_kind():
    p256, ed = keys.generate(), ed25519.Ed25519PrivateKey.generate()
    with pytest.raises(cose.CoseError, match='signs with a P-256 key'):
        cose.sign1(b'd', ed, codes.ESP256)
    with pytest.raises(cose.CoseError, match='Ed25519 signs with an Ed25519 key'):
        cose.sign1(b'd', p256, codes.ED25519)
    with pytest.raises(cose.CoseError, match='HSS-LMS signs with an HSS-LMS key'):
        cose.sign1(b'd', p256, codes.HSS_LMS)
    with pytest.raises(cose.CoseError, match='not a supported signature algorithm'):
        cose.sign1(b'd', p256, -36)                 # ES512: P-521 is not supported
    with pytest.raises(cose.CoseError, match='not HMAC 256/256'):
        cose.mac0(b'd', os.urandom(32), 6)
    with pytest.raises(cose.CoseError, match='at least 32 bytes'):
        cose.mac0(b'd', os.urandom(16))
    with pytest.raises(cose.CoseError, match='not a tagged COSE_Sign1'):
        cose.verify1(Tag(17, [b'', {}, None, b'']), b'd', [p256.public_key()])


# ======================================================================================
# HIGH: malformed encryption info
# ======================================================================================

@pytest.fixture
def device():
    return keys.generate()


@pytest.fixture
def info(device):
    return encrypt_payload(PLAIN, device.public_key(), codes.A128GCM)


def body(info):
    return [x for x in loads(info).value]


def rebuilt(parts, tag=codes.COSE_ENCRYPT_TAG):
    return dumps(Tag(tag, parts))


def recipient_with(info_bytes, unprotected=None, protected=None):
    p = body(info_bytes)
    rp, ru, wrapped = p[3][0]
    p[3] = [[rp if protected is None else protected, ru if unprotected is None else unprotected, wrapped]]
    return rebuilt(p)


@pytest.mark.parametrize('mangle, reason', [
    (lambda p: rebuilt(p, tag=97), 'is not #6.96'),
    (lambda p: rebuilt(p[:3]), 'four members'),
    (lambda p: rebuilt([p[0], p[1], b'inline', p[3]]), 'ciphertext of an encrypted payload is detached'),
    (lambda p: rebuilt([p[0], {}, None, p[3]]), 'content algorithm or the IV is missing'),
    (lambda p: rebuilt([p[0], p[1], None, []]), 'no recipient'),
    # every recipient is checked, not only the one this key opens
    (lambda p: rebuilt([p[0], p[1], None, p[3] + [[dumps({1: codes.A128KW, 2: [99], 99: 1}), {}, bytes(24)]]]),
     'crit names header 99'),
])
def test_a_malformed_cose_encrypt_is_refused(device, info, mangle, reason):
    with pytest.raises(EncryptError, match=reason):
        decrypt_payload(info.ciphertext, mangle(body(info.info)), device)


def test_an_unknown_recipient_algorithm_is_refused(device, info):
    bad = recipient_with(info.info, protected=dumps({1: -25}))
    with pytest.raises(EncryptError, match='neither ECDH-ES \\+ AES-KW nor AES-KW'):
        decrypt_payload(info.ciphertext, bad, device)
    with pytest.raises(EncryptError, match='neither ECDH-ES \\+ AES-KW nor AES-KW'):
        describe(bad)                   # found with no key too


def test_a_missing_or_unknown_ephemeral_key_is_refused(device, info):
    with pytest.raises(EncryptError, match='ephemeral key is missing'):
        decrypt_payload(info.ciphertext, recipient_with(info.info, unprotected={}), device)
    odd = {codes.HDR_EPHEMERAL_KEY: {1: 3, -1: 1}}           # kty RSA
    with pytest.raises(EncryptError, match='neither EC2 on P-256 or P-384 nor OKP on X25519'):
        decrypt_payload(info.ciphertext, recipient_with(info.info, unprotected=odd), device)


def test_a_p256_recipient_given_an_x25519_key_says_which_key_it_needs(info):
    with pytest.raises(EncryptError, match='give the device P-256 private key'):
        decrypt_payload(info.ciphertext, info.info, x25519.X25519PrivateKey.generate())


def test_an_aes_kw_recipient_given_the_wrong_kind_of_key_says_which_key_it_needs():
    out = encrypt_payload(PLAIN, keys.KwSecret(os.urandom(16)), codes.A128CTR)
    with pytest.raises(EncryptError, match='give the 16-byte key wrap key'):
        decrypt_payload(out.ciphertext, out.info, os.urandom(32))
    with pytest.raises(EncryptError, match='give the 16-byte key wrap key'):
        decrypt_payload(out.ciphertext, out.info, keys.generate())


def test_public_parsers_refuse_garbage():
    with pytest.raises(EncryptError, match='not a COSE_Encrypt'):
        content_alg(b'\xff')
    with pytest.raises(EncryptError, match='not a supported content encryption algorithm'):
        content_alg(rebuilt([dumps({1: 99}), {}, None, []]))
    # a key wrap algorithm has a key length too, but encrypts no payload
    with pytest.raises(EncryptError, match='-3 is not a supported content encryption algorithm'):
        content_alg(rebuilt([dumps({1: codes.A128KW}), {5: bytes(12)}, None, [[b'', {1: codes.A128KW}, bytes(24)]]]))
    with pytest.raises(EncryptError, match='no readable recipient'):
        recipient_alg(b'\xff')


def test_encrypt_refuses_bad_parameters(device):
    pub = device.public_key()
    for alg in (99, codes.A128KW):
        with pytest.raises(EncryptError, match='not a supported content encryption algorithm'):
            encrypt_payload(PLAIN, pub, alg)
    with pytest.raises(EncryptError, match='content key length'):
        encrypt_payload(PLAIN, pub, codes.A128GCM, cek=os.urandom(32))
    with pytest.raises(EncryptError, match='IV length'):
        encrypt_payload(PLAIN, pub, codes.A128GCM, iv=os.urandom(16))
    with pytest.raises(EncryptError, match='not a supported key wrap algorithm'):
        esdh_recipient(pub, os.urandom(16), kw_alg=-99)
    with pytest.raises(EncryptError, match='P-256, P-384 or X25519'):
        esdh_recipient(ed25519.Ed25519PrivateKey.generate().public_key(), os.urandom(16))
    with pytest.raises(EncryptError, match='16 bytes \\(A128KW\\) or 32 bytes'):
        kw_recipient(keys.KwSecret(os.urandom(20)), os.urandom(16))


def test_a_garbled_encryption_info_in_a_signed_manifest_fails_verify_without_a_crash(tmp_path, device):
    """The signature is valid, so only the payload check can catch it."""
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(device.public_key()))
    keys.write_private(keys.generate(), str(tmp_path / 'sign.pem'))
    r = release.load(str(write_release(tmp_path, {'encryption': {'recipient': 'dev.bin'}})))
    env = members(release.build(r).envelope)
    man = loads(env[codes.ENV_MANIFEST])
    install = loads(man[codes.MAN_INSTALL])
    for arg in install[1::2]:
        if isinstance(arg, dict) and codes.P_ENCRYPTION_INFO in arg:
            arg[codes.P_ENCRYPTION_INFO] = b'\xa0'               # an empty map, not a COSE_Encrypt
    man[codes.MAN_INSTALL] = dumps(install)
    key = r.signers[0].key
    out = resign(key, man, env)
    report = verify(out, [key.public_key()], {'a.bin': r.components[0].data}, recipient_private=device)
    assert not report.ok
    assert report.profile is None
    assert 'payload "a.bin" decrypted' in {c.name for c in report.failed()}


# ======================================================================================
# HIGH: determinism inside nested members
# ======================================================================================

NON_SHORTEST = Raw(b'\x82\x18\x03\x0f')                 # [3, 15] with 3 written in two bytes


def test_a_non_deterministic_try_each_branch_is_found(built, spec_key, spec_pub):
    env = members(built.envelope)
    man = loads(env[codes.ENV_MANIFEST])
    install = loads(man[codes.MAN_INSTALL])
    i = install.index(codes.TRY_EACH)
    install[i + 1][0] = bytes(NON_SHORTEST)
    man[codes.MAN_INSTALL] = dumps(install)
    r = verify(resign(spec_key, man, env), [spec_pub])
    assert 'install try-each branch 0' in text(r) and not r.ok


def test_a_non_deterministic_run_sequence_is_found(built, spec_key, spec_pub):
    env = members(built.envelope)
    man = loads(env[codes.ENV_MANIFEST])
    man[codes.MAN_VALIDATE] = dumps(loads(man[codes.MAN_VALIDATE]) + [codes.RUN_SEQUENCE, bytes(NON_SHORTEST)])
    r = verify(resign(spec_key, man, env), [spec_pub])
    assert 'validate run-sequence' in text(r) and not r.ok


def test_a_run_sequence_in_install_is_followed(built, spec_key, spec_pub):
    env = members(built.envelope)
    man = loads(env[codes.ENV_MANIFEST])
    inner = dumps([codes.OVERRIDE, {codes.P_URI: 'other.bin'}])
    man[codes.MAN_INSTALL] = dumps(loads(man[codes.MAN_INSTALL]) + [codes.SET_INDEX, 0, codes.RUN_SEQUENCE, inner])
    r = verify(resign(spec_key, man, env), [spec_pub])
    assert r.components[0]['uri'] == 'other.bin', 'the parameters set inside run-sequence are seen'


def test_a_non_deterministic_image_digest_is_found(built, spec_key, spec_pub):
    env = members(built.envelope)
    man = loads(env[codes.ENV_MANIFEST])
    common = loads(man[codes.MAN_COMMON])
    shared = loads(common[codes.COMMON_SHARED])
    for arg in shared[1::2]:
        if isinstance(arg, dict) and codes.P_DIGEST in arg:
            alg, value = loads(arg[codes.P_DIGEST])
            arg[codes.P_DIGEST] = b'\x82\x2f\x59\x00\x20' + value       # length 32 in a 2-byte head
            break
    common[codes.COMMON_SHARED] = dumps(shared)
    man[codes.MAN_COMMON] = dumps(common)
    r = verify(resign(spec_key, man, env), [spec_pub])
    assert 'shared-sequence image-digest' in text(r) and not r.ok


def test_a_severed_install_that_is_not_deterministic_is_found(built, spec_key, spec_pub):
    env = members(built.envelope)
    man = loads(env[codes.ENV_MANIFEST])
    sev = bytes(NON_SHORTEST)
    man[codes.MAN_INSTALL] = [codes.SHA256, __import__('hashlib').sha256(dumps(sev)).digest()]
    r = verify(resign(spec_key, man, env, over={codes.ENV_INSTALL: sev}), [spec_pub])
    assert not r.ok and 'install' in text(r)


def test_a_severed_install_that_is_not_a_sequence_fails_cleanly(built, spec_key, spec_pub):
    env = members(built.envelope)
    man = loads(env[codes.ENV_MANIFEST])
    sev = dumps({1: 1})
    man[codes.MAN_INSTALL] = [codes.SHA256, __import__('hashlib').sha256(dumps(sev)).digest()]
    r = verify(resign(spec_key, man, env, over={codes.ENV_INSTALL: sev}), [spec_pub])
    assert not r.ok
    assert {'deterministic CBOR inside the members', 'command sequences'} & {c.name for c in r.failed()}


# ======================================================================================
# HIGH: fuzzing. verify must never raise, and never accept a changed envelope.
# ======================================================================================

@pytest.fixture
def signed(tmp_path, device):
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(device.public_key()))
    spec = {'components': [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}, {'id': ['b'], 'file': 'b.bin', 'uri': '#b'}],
            'text': {'en': {'update-description': 'fuzz'}}, 'encryption': {'recipient': 'dev.bin'}}
    r = release.load(str(write_release(tmp_path, spec, {'a.bin': PLAIN, 'b.bin': b'B' * 40})))
    return r, release.build(r)


def test_fuzz_every_single_byte_change_is_refused(signed, device):
    r, built = signed
    pub, data = r.signers[0].key.public_key(), built.envelope
    rng = random.Random(1)
    for pos in range(len(data)):
        for flip in (0x01, 0x80, 0xff, rng.randrange(1, 256)):     # low bit, high bit, all bits, random
            mutated = bytearray(data)
            mutated[pos] ^= flip
            report = verify(bytes(mutated), [pub], {'a.bin': r.components[0].data}, recipient_private=device)
            assert not report.ok, f'byte {pos} ^ {flip:#x} and the envelope still verifies'


def test_fuzz_every_truncation_is_refused(signed):
    r, built = signed
    pub = r.signers[0].key.public_key()
    for n in range(len(built.envelope)):
        assert not verify(built.envelope[:n], [pub]).ok


def test_fuzz_random_input_never_crashes_and_never_passes(spec_pub):
    rng = random.Random(2)
    for _ in range(500):
        blob = bytes(rng.randrange(256) for _ in range(rng.randrange(0, 200)))
        assert not verify(blob, [spec_pub]).ok
    for _ in range(300):                                  # random CBOR shapes behind tag 107
        env = {rng.choice([2, 3, 16, 20, 23, '#x', 99]): rng.choice([b'', b'\xa0', b'\x80', 1, 'x', [], {}])
               for _ in range(rng.randrange(1, 6))}
        assert not verify(dumps(Tag(107, env)), [spec_pub]).ok


# ======================================================================================
# MEDIUM: release keys that had no test
# ======================================================================================

def test_fetch_args_are_written_into_install(tmp_path):
    spec = {'components': [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin', 'fetch_args': 'range=0-'}]}
    built = release.build(release.load(str(write_release(tmp_path, spec))))
    install = loads(loads(members(built.envelope)[codes.ENV_MANIFEST])[codes.MAN_INSTALL])
    params = [a for a in install[1::2] if isinstance(a, dict) and codes.P_URI in a][0]
    assert params[codes.P_FETCH_ARGS] == b'range=0-'


def test_more_than_sixteen_components_are_refused(tmp_path):
    files = {f'c{i}.bin': bytes([i]) for i in range(17)}
    spec = {'components': [{'id': [f'c{i}'], 'file': f'c{i}.bin', 'uri': f'#c{i}'} for i in range(17)]}
    with pytest.raises(release.ReleaseError, match='more than 16 components'):
        release.load(str(write_release(tmp_path, spec, files)))


def test_sixteen_components_are_allowed(tmp_path):
    files = {f'c{i}.bin': bytes([i]) for i in range(16)}
    spec = {'components': [{'id': [f'c{i}'], 'file': f'c{i}.bin', 'uri': f'#c{i}'} for i in range(16)]}
    r = release.load(str(write_release(tmp_path, spec, files)))
    assert verify(release.build(r).envelope, [r.signers[0].key.public_key()]).ok


def test_signing_kid_is_written_into_the_protected_header(tmp_path):
    r = release.load(str(write_release(tmp_path, {'signing': {'keys': ['sign.pem'], 'kid': 'mfg01'}})))
    built = release.build(r)
    block = loads(loads(members(built.envelope)[codes.ENV_AUTH])[1])
    assert loads(block.value[0]) == {1: codes.ESP256, 4: b'mfg01'}
    assert verify(built.envelope, [r.signers[0].key.public_key()]).ok


def test_an_aes_kw_recipient_carries_its_kid(tmp_path):
    keys.write_private(keys.generate('aes128kw'), str(tmp_path / 'k.kek'))
    r = release.load(str(write_release(tmp_path, {'encryption': {'kek': 'k.kek', 'kid': 'dev-1'}})))
    rp, ru, _ = loads(r.components[0].encryption_info).value[3][0]
    assert rp == b'' and ru == {1: codes.A128KW, 4: b'dev-1'}


def test_auto_utc_is_the_current_time(tmp_path, monkeypatch):
    monkeypatch.delenv('SOURCE_DATE_EPOCH', raising=False)
    monkeypatch.setattr(time, 'time', lambda: 1767225600.7)
    path = write_release(tmp_path, {'sequence_number': 'auto-utc'})
    r = release.load(str(path))
    assert r.sequence_number == 1767225600 and r.sequence_source == 'auto-utc from the system clock'


def test_create_build_dir_sets_the_floor(tmp_path):
    write_release(tmp_path, {'sequence_number': 7})
    (tmp_path / 'proj').mkdir()
    (tmp_path / 'proj' / 'sdkconfig').write_text('CONFIG_ESP_SUIT_OTA_INITIAL_SEQ=100\n')
    r = run_cli('create', 'release.json', '--build-dir', 'proj/build', cwd=tmp_path)
    assert r.returncode == 2 and 'below the floor 100' in r.stderr


@pytest.mark.parametrize('doc, key', [
    ('{"class": "a", "class": "b"}', 'class'),
    ('{"vendor": "v", "components": [{"id": ["a"], "uri": "x", "uri": "y"}]}', 'uri'),
])
def test_a_key_given_twice_in_json_is_refused(tmp_path, doc, key):
    (tmp_path / 'r.json').write_text(doc)
    with pytest.raises(release.ReleaseError, match=f'the key "{key}" appears twice'):
        release.load(str(tmp_path / 'r.json'))


def test_a_corrupted_hss_key_file_is_refused(tmp_path):
    (tmp_path / 'h.key').write_text('-----BEGIN HSS-LMS PRIVATE KEY-----\nAAAA\n-----END OTHER-----\n')
    with pytest.raises(keys.KeyFileError, match='not an HSS-LMS private key'):
        keys.load_any(str(tmp_path / 'h.key'))


def test_hss_parameters_out_of_range_are_refused(tmp_path):
    with pytest.raises(keys.KeyFileError, match='tree height'):
        keys.HssKey.generate(levels=2, lms_height=7)
    with pytest.raises(keys.KeyFileError, match='1 to 8 levels'):
        keys.HssKey.generate(levels=9, lms_height=5)
    assert run_cli('keygen', 'h', '--type', 'hss-lms', '--hss-levels', '9', cwd=tmp_path).returncode == 2
    assert run_cli('keygen', 'h', '--type', 'hss-lms', '--lms-height', '7', cwd=tmp_path).returncode == 2


def test_raw_device_keys_decrypt(tmp_path):
    """A device key given as the raw bytes the firmware embeds: an X25519 key or a P-256 scalar."""
    xk, pk = x25519.X25519PrivateKey.generate(), keys.generate()
    for priv, raw in ((xk, keys.scalar(xk)), (pk, keys.scalar(pk))):
        out = encrypt_payload(PLAIN, priv.public_key(), codes.A128GCM)
        assert decrypt_payload(out.ciphertext, out.info, raw) == PLAIN


# ======================================================================================
# LOW: every input error has its message
# ======================================================================================

@pytest.mark.parametrize('enc, files, reason', [
    ({'kek': 'k.bin'}, {'k.bin': os.urandom(16)}, 'a raw file is not taken for one'),
    ({'kek': 'k.bin'}, {'k.bin': os.urandom(32)}, 'a raw file is not taken for one'),
    ({'kek': 'k.kw', 'key_wrap': 'A256KW'}, {}, 'does not fit a 16-byte kek'),
    ({'kek': 'k.kw', 'salt': 8}, {}, 'salt applies to ECDH-ES only'),
    ({'recipient': 'p.bin', 'key_wrap': 'A192KW'}, {}, 'key_wrap must be one of'),
    ({'recipient': 'ed.pem'}, {}, 'encryption.recipient is the device public key'),
    ({'recipient': 'p.bin', 'kek': 'k.bin'}, {'k.bin': os.urandom(16)}, 'needs one of "recipient"'),
])
def test_encryption_block_errors(tmp_path, enc, files, reason):
    (tmp_path / 'p.bin').write_bytes(keys.anchor(keys.generate().public_key()))
    (tmp_path / 'ed.pem').write_bytes(ed25519.Ed25519PrivateKey.generate().public_key().public_bytes(
        serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo))
    keys.write_private(keys.generate('aes128kw'), str(tmp_path / 'k.kw'))
    for name, data in files.items():
        (tmp_path / name).write_bytes(data)
    with pytest.raises(release.ReleaseError, match=reason):
        release.load(str(write_release(tmp_path, {'encryption': enc})))


def test_an_hmac_secret_signs_only_hmac(tmp_path):
    keys.write_private(keys.generate('hmac'), str(tmp_path / 's.key'))
    with pytest.raises(release.ReleaseError, match='HMAC-256 secret makes HMAC-256 MACs, not ES256'):
        release.load(str(write_release(tmp_path, {'signing': {'keys': ['s.key'], 'alg': 'ES256'}})))


def test_only_the_secret_file_makes_a_mac(tmp_path):
    """A raw file signs nothing, even with alg HMAC-256: it could be a public anchor. The
    armoured secret file makes an HMAC-256 MAC, named or not."""
    (tmp_path / 'raw.key').write_bytes(os.urandom(32))
    for signing in ({'keys': ['raw.key']}, {'keys': ['raw.key'], 'alg': 'HMAC-256'}):
        with pytest.raises(release.ReleaseError, match='raw key file signs nothing'):
            release.load(str(write_release(tmp_path, {'signing': signing})))
    keys.write_private(keys.generate('hmac'), str(tmp_path / 's.key'))
    for signing in ({'keys': ['s.key']}, {'keys': ['s.key'], 'alg': 'HMAC-256'}):
        r = release.load(str(write_release(tmp_path, {'signing': signing})))
        assert r.signers[0].alg == codes.HMAC256


def _public_files(tmp_path):
    """The raw public keys keygen --anchor writes: a P-256 point and an HSS-LMS public key."""
    p256 = keys.anchor(keys.generate().public_key())
    hss = keys.anchor(keys.generate('hss-lms', hss_levels=1, lms_height=5).public_key())
    (tmp_path / 'p256.pub').write_bytes(p256)
    (tmp_path / 'hss.pub').write_bytes(hss)
    return ['p256.pub', 'hss.pub']


def test_a_public_anchor_is_refused_as_an_hmac_secret(tmp_path):
    """Review finding: signing with s.pub made a MAC that verify --key s.pub accepted, so anyone
    with the published anchor could make a release that passes. A public key never makes a MAC."""
    for name in _public_files(tmp_path):
        for extra in ({'signing': {'keys': [name]}}, {'signing': {'keys': [name], 'alg': 'HMAC-256'}}):
            with pytest.raises(release.ReleaseError, match='raw key file signs nothing|public key'):
                release.load(str(write_release(tmp_path, extra)))


def test_a_mac_made_with_a_public_key_does_not_verify_with_that_key(tmp_path):
    """Even an envelope MACed with the anchor's bytes, made outside the tool, fails verify --key."""
    r = release.load(str(write_release(tmp_path, {})))
    anchor = keys.anchor(r.signers[0].key.public_key())
    r.signers = [Signer(keys.HmacSecret(anchor), codes.HMAC256)]     # as a tool built outside would
    data = release.build(r).envelope
    for trusted in ([anchor], [keys.load_any(str(tmp_path / 'sign.pem'))]):
        report = verify(data, trusted)
        assert not report.ok and 'checked with the HMAC secret (--mac-key)' in str(report)


def test_mac_keys_check_only_mac_blocks(tmp_path):
    """A COSE_Mac0 is checked with mac_keys alone, and a COSE_Sign1 with public keys alone."""
    secret = keys.generate('hmac')
    keys.write_private(secret, str(tmp_path / 's.key'))
    mac = release.build(release.load(str(write_release(
        tmp_path, {'signing': {'keys': ['s.key'], 'alg': 'HMAC-256'}})))).envelope
    assert verify(mac, mac_keys=[secret]).ok
    assert not verify(mac, [secret]).ok                         # a secret given as a public key
    assert not verify(mac, mac_keys=[os.urandom(32)]).ok
    signed_r = release.load(str(write_release(tmp_path, {})))
    signed = release.build(signed_r).envelope
    pub = signed_r.signers[0].key.public_key()
    assert verify(signed, [pub]).ok
    assert not verify(signed, mac_keys=[secret]).ok             # a secret never checks a signature


def test_signers_that_do_not_match_the_profile_are_refused(tmp_path):
    path = write_release(tmp_path, {'profile': 'suit-sha256-esp256-ecdh-a128gcm'})
    with pytest.raises(release.ReleaseError, match='authenticates with ESP256, but the keys make ES256'):
        release.load(str(path), alg='ES256')


def test_a_release_without_a_class_or_with_a_bad_component_is_refused(tmp_path):
    path = write_release(tmp_path, {})
    spec = json.loads(path.read_text())
    del spec['class']
    path.write_text(json.dumps(spec))
    with pytest.raises(release.ReleaseError, match='no "class"'):
        release.load(str(path))
    with pytest.raises(release.ReleaseError, match='component 1 is an object of keys and values'):
        release.load(str(write_release(tmp_path, {'components': ['a.bin']})))


def test_key_file_errors(tmp_path):
    p521 = ec.generate_private_key(ec.SECP521R1())
    keys.write_private(p521, str(tmp_path / 'p521.pem'))
    ed = ed25519.Ed25519PrivateKey.generate()
    keys.write_private(ed, str(tmp_path / 'ed.pem'))
    with pytest.raises(keys.KeyFileError, match='an EC key on secp521r1; esp-suit uses P-256'):
        release.load(str(write_release(tmp_path, {'signing': {'keys': ['p521.pem']}})))
    with pytest.raises(keys.KeyFileError, match='must be EC P-256'):
        keys.load_private(str(tmp_path / 'ed.pem'))
    with pytest.raises(keys.KeyFileError, match='not an EC key'):
        keys.load_public(str(tmp_path / 'ed.pem'))
    (tmp_path / 'junk.bin').write_bytes(b'\x01' * 10)
    with pytest.raises(keys.KeyFileError, match='65-byte P-256 point'):
        keys.load_public(str(tmp_path / 'junk.bin'))
    pub = keys.generate().public_key()
    (tmp_path / 'pt.bin').write_bytes(keys.anchor(pub))
    assert keys.anchor(keys.load_public(str(tmp_path / 'pt.bin'))) == keys.anchor(pub)
    with pytest.raises(keys.KeyFileError, match='unknown key kind'):
        keys.generate('rsa')
    with pytest.raises(keys.KeyFileError, match='only a P-256, P-384 or X25519 key'):
        keys.scalar(ed)
    with pytest.raises(keys.KeyFileError, match='no public half'):
        keys.anchor(os.urandom(32))
    assert keys.kind_of(b'12345') == '5 raw bytes'
    with pytest.raises(keys.KeyFileError, match='No such file'):
        keys.load_any(str(tmp_path / 'missing.pem'))


def test_command_line_input_errors(workdir):
    r = run_cli('verify', 'x.suit', '--payload', 'no-equals-sign', cwd=workdir)
    assert r.returncode == 2 and 'URI=FILE' in r.stderr
    r = run_cli('create', 'release.json', '-o', 'release.json', cwd=workdir)
    assert r.returncode == 2 and 'overwrite the release description' in r.stderr
    (workdir / 'junk.bin').write_bytes(b'\x01' * 10)
    r = run_cli('anchor', 'junk.bin', cwd=workdir)
    assert r.returncode == 2 and 'neither a P-256 or P-384 point nor an HSS-LMS public key' in r.stderr
    r = run_cli('verify', 'missing.suit', cwd=workdir)
    assert r.returncode == 2 and r.stderr.startswith('esp-suit:')


def test_cbor_and_identifier_limits():
    with pytest.raises(ValueError, match='never negative'):
        cbor.head(0, -1)
    with pytest.raises(ValueError, match='64 bits'):
        dumps(2 ** 64)
    assert dumps(2 ** 64 - 1) == b'\x1b' + b'\xff' * 8
    assert dumps(-(2 ** 64)) == b'\x3b' + b'\xff' * 8
    with pytest.raises(ValueError, match='not negative'):
        ids.pen(-1)


@pytest.mark.parametrize('kind, dev_kind', [('hmac', 'aes128kw'), ('ed25519', 'x25519')])
def test_fuzz_other_authentication_blocks(tmp_path, kind, dev_kind):
    """COSE_Mac0 with HMAC, and Ed25519 with an X25519 recipient: every byte change is refused."""
    sign, dev = keys.generate(kind), keys.generate(dev_kind)
    keys.write_private(sign, str(tmp_path / 's.key'))
    if isinstance(dev, bytes):
        keys.write_private(dev, str(tmp_path / 'd.key'))
        enc = {'kek': 'd.key'}
    else:
        (tmp_path / 'd.pub').write_bytes(keys.anchor(dev.public_key()))
        enc = {'recipient': 'd.pub'}
    signing = {'keys': ['s.key'], **({'alg': 'HMAC-256'} if kind == 'hmac' else {})}
    r = release.load(str(write_release(tmp_path, {'signing': signing, 'encryption': enc})))
    data = release.build(r).envelope
    auth = {'mac_keys': [sign]} if kind == 'hmac' else {'public_keys': [keys.public_of(sign)]}
    assert verify(data, payloads={'a.bin': r.components[0].data}, recipient_private=dev, **auth).ok
    for pos in range(len(data)):
        for flip in (0x01, 0xff):
            m = bytearray(data)
            m[pos] ^= flip
            assert not verify(bytes(m), payloads={'a.bin': r.components[0].data}, recipient_private=dev,
                              **auth).ok, \
                f'{kind}: byte {pos} ^ {flip:#x} still verifies'


def test_an_ecdh_recipient_carries_its_kid(tmp_path):
    dev = keys.generate()
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(dev.public_key()))
    r = release.load(str(write_release(tmp_path, {'encryption': {'recipient': 'dev.bin', 'kid': 'dev-7'}})))
    _, ru, _ = loads(r.components[0].encryption_info).value[3][0]
    assert ru[codes.HDR_KID] == b'dev-7'
    assert decrypt_payload(r.components[0].data, r.components[0].encryption_info, dev) == PLAIN


def _first_recipient(p, protected=None, wrapped=None, unprotected=None):
    rp, ru, w = p[3][0]
    return [[rp if protected is None else protected, ru if unprotected is None else unprotected,
             w if wrapped is None else wrapped]] + p[3][1:]


@pytest.mark.parametrize('mangle, reason', [
    # CBOR true equals 1 (A128GCM) in Python
    (lambda p: rebuilt([dumps({1: True}), p[1], None, p[3]]), 'True is not a content encryption algorithm'),
    (lambda p: rebuilt([p[0], {5: b''}, None, p[3]]), 'the IV is 0 bytes; A128GCM takes 12'),
    (lambda p: rebuilt([p[0], {5: bytes(16)}, None, p[3]]), 'the IV is 16 bytes; A128GCM takes 12'),
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, wrapped=5)]), 'wrapped content key'),
    # AES-KW of a 16-byte A128GCM key is 24 bytes
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, wrapped=bytes(23))]), 'is 23 bytes; AES-KW'),
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, protected=dumps({}))]), 'recipient algorithm None'),
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, protected=dumps({1: True}))]),
     'recipient algorithm True'),
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, unprotected={})]), 'ephemeral key is missing'),
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, unprotected={-1: {1: 2, -1: 1, -2: b'x', -3: b'y'}})]),
     'not a point on P-256'),
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, unprotected={-1: {1: 1, -1: 4, -2: b'x'}})]),
     'not a 32-byte X25519 key'),
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, unprotected={-1: {1: 1, -1: 4, -2: bytes(32)}})]),
     'low-order X25519 point'),
    # CBOR true equals 1: OKP's kty
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, unprotected={-1: {1: True, -1: 4, -2: bytes(32)}})]),
     'no integer kty and crv'),
    # 31 + 33 bytes concatenate into 64, but each P-256 coordinate is 32
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, unprotected={
        -1: {**p[3][0][1][-1], -2: p[3][0][1][-1][-2][:31], -3: p[3][0][1][-1][-2][31:] + p[3][0][1][-1][-3]}})]),
     'not a point on P-256'),
    (lambda p: rebuilt([p[0], p[1], None, _first_recipient(p, unprotected={-1: {1: 2, -1: 7}})]),
     'neither EC2 on P-256 or P-384 nor OKP on X25519'),
])
def test_what_a_device_cannot_decrypt_is_refused_with_no_key(info, mangle, reason):
    """verify with no recipient key reads encryption-info through parse_info: each of these passed it,
    though a device cannot decrypt the payload."""
    with pytest.raises(EncryptError, match=reason):
        parse_info(mangle(body(info.info)))


@pytest.mark.parametrize('field', ['recipient', 'kek'])
def test_an_hmac_secret_is_neither_a_recipient_nor_a_key_wrap_key(tmp_path, field):
    """HmacSecret is bytes: as encryption.recipient it was taken for an X25519 public key, and as a
    kek for a 32-byte A256KW key, so the release went to a key no device holds."""
    keys.write_private(keys.generate('hmac'), str(tmp_path / 'mac.key'))
    with pytest.raises(release.ReleaseError, match='HMAC-256 secret'):
        release.load(str(write_release(tmp_path, {'encryption': {field: 'mac.key'}})))


def test_an_hss_key_file_that_is_not_ascii_is_a_key_file_error(tmp_path):
    """A non-ASCII byte after the armour raised UnicodeDecodeError, a traceback in the CLI."""
    (tmp_path / 'k.hss').write_bytes(keys.HSS_ARMOUR[0].encode() + b'\n\xff\n' + keys.HSS_ARMOUR[1].encode())
    with pytest.raises(keys.KeyFileError, match='ASCII'):
        keys.load_any(str(tmp_path / 'k.hss'))
    (tmp_path / 'k.hss').write_text(f'{keys.HSS_ARMOUR[0]}\n!!\n{keys.HSS_ARMOUR[1]}')
    with pytest.raises(keys.KeyFileError, match='not base64'):
        keys.load_any(str(tmp_path / 'k.hss'))


def test_every_recipient_is_checked_not_the_first_alone(info):
    """A later ECDH-ES recipient with no ephemeral key, or an unknown algorithm, passed parse_info."""
    p = body(info.info)
    rp, ru, w = p[3][0]
    no_key = [rp, {k: v for k, v in ru.items() if k != codes.HDR_EPHEMERAL_KEY}, w]
    with pytest.raises(EncryptError, match='ephemeral key is missing'):
        parse_info(rebuilt([p[0], p[1], None, [p[3][0], no_key]]))
    other = [dumps({1: -999}), {}, bytes(24)]
    with pytest.raises(EncryptError, match='recipient 1 algorithm -999'):
        parse_info(rebuilt([p[0], p[1], None, [p[3][0], other]]))
    parse_info(rebuilt([p[0], p[1], None, [p[3][0], p[3][0]]]))      # two good recipients


def test_a_low_order_x25519_recipient_is_a_release_error(tmp_path):
    """An all-zero X25519 key made exchange() raise ValueError, a traceback in create."""
    (tmp_path / 'zero.bin').write_bytes(bytes(32))
    with pytest.raises(release.ReleaseError, match='low-order X25519 point'):
        release.load(str(write_release(tmp_path, {'encryption': {'recipient': 'zero.bin'}})))


def test_a_p256_scalar_that_is_no_private_key_is_none():
    """derive_private_key raised ValueError for zero, out of decrypt_payload, where as_p384_private
    gave None."""
    assert keys.as_p256_private(bytes(32)) is None
    assert keys.as_p256_private(b'\xff' * 32) is None
    assert keys.as_p256_private(b'\x00' * 31 + b'\x01') is not None


def test_a_recipient_salt_that_is_not_bytes_is_refused_with_no_key(info):
    """A non-bstr HKDF salt passed parse_info and failed only at decryption."""
    p = body(info.info)
    rp, ru, w = p[3][0]
    with pytest.raises(EncryptError, match='HKDF salt'):
        parse_info(rebuilt([p[0], p[1], None, [[rp, {**ru, codes.HDR_SALT: 7}, w]]]))


def test_an_hss_state_rename_is_written_through_on_windows(tmp_path, monkeypatch):
    """os.replace on Windows returns before the rename is on the disk, and there is no directory to
    flush, so a power loss could bring back an HSS state that already signed."""
    moves = []
    monkeypatch.setattr(keys, '_WINDOWS', True)
    monkeypatch.setattr(keys, '_win_move', lambda src, dst: moves.append(dst) or os.replace(src, dst))
    keys.write_private_file(str(tmp_path / 'k'), b'state')
    assert moves == [str(tmp_path / 'k')] and (tmp_path / 'k').read_bytes() == b'state'


def test_the_sdkconfig_build_dir_reads_is_never_overwritten(tmp_path):
    """The sdkconfig read for the sequence floor was no protected input: -o could land on it."""
    write_release(tmp_path, {'sequence_number': 200})
    (tmp_path / 'proj').mkdir()
    (tmp_path / 'proj' / 'sdkconfig').write_text('CONFIG_ESP_SUIT_OTA_INITIAL_SEQ=100\n')
    r = run_cli('create', 'release.json', '--build-dir', 'proj/build', '-o', 'proj/sdkconfig', cwd=tmp_path)
    assert r.returncode == 2 and 'sdkconfig' in r.stderr, r.stderr
    assert (tmp_path / 'proj' / 'sdkconfig').read_text() == 'CONFIG_ESP_SUIT_OTA_INITIAL_SEQ=100\n'


def test_an_hss_key_file_with_a_broken_state_is_a_key_file_error(tmp_path):
    """Valid armour and base64 around a state pyhsslms cannot read raised its own error, a traceback."""
    import base64
    (tmp_path / 'k.hss').write_text(f'{keys.HSS_ARMOUR[0]}\n{base64.b64encode(b"no state").decode()}\n'
                                    f'{keys.HSS_ARMOUR[1]}\n')
    with pytest.raises(keys.KeyFileError, match='not a valid HSS-LMS private key state'):
        keys.load_any(str(tmp_path / 'k.hss'))


def test_a_payload_link_to_another_drive_is_outside_the_folder(tmp_path, monkeypatch):
    """On Windows commonpath raises ValueError for paths on two drives: that is outside, not a crash."""
    def two_drives(paths):
        raise ValueError("Paths don't have the same drive")
    monkeypatch.setattr(release.os.path, 'commonpath', two_drives)
    with pytest.raises(release.ReleaseError, match='resolves outside'):
        release.payload_file(str(tmp_path), 'fw.bin')


def test_the_device_key_may_fit_a_later_recipient(info, device):
    """Only the first recipient was tried, so a device whose key is in the second could not decrypt."""
    from esp_suit_tool.encrypt import decrypt_payload
    other = keys.generate()
    theirs = body(encrypt_payload(PLAIN, other.public_key(), codes.A128GCM).info)
    mine = body(info.info)
    # the same content key and IV under two recipients: the other device's first, then this one's
    both = rebuilt([mine[0], mine[1], None, [theirs[3][0], mine[3][0]]])
    assert decrypt_payload(info.ciphertext, both, device) == PLAIN
    with pytest.raises(EncryptError, match='fits none of the 2 recipients'):
        decrypt_payload(info.ciphertext, both, keys.generate())


def test_the_windows_lock_waits_on_contention_only(tmp_path, monkeypatch):
    """Every OSError was retried, so a lock that can never be taken hung keygen and create."""
    import errno
    import sys
    import types
    calls = []

    def locking(fd, mode, n):
        calls.append(mode)
        if mode == 'lock' and len(calls) == 1:
            raise OSError(errno.EDEADLK, 'contention')       # wait again
        if mode == 'lock' and fail[0]:
            raise OSError(errno.EBADF, 'bad descriptor')
    fail = [False]
    monkeypatch.setitem(sys.modules, 'msvcrt', types.SimpleNamespace(locking=locking, LK_LOCK='lock',
                                                                     LK_UNLCK='unlock'))
    monkeypatch.setattr(keys, '_WINDOWS', True)
    with keys._locked(str(tmp_path / 'k')):
        pass
    assert calls == ['lock', 'lock', 'unlock']
    fail[0] = True
    calls.clear()
    with pytest.raises(OSError, match='bad descriptor'):
        with keys._locked(str(tmp_path / 'k')):
            pass
    assert 'unlock' not in calls, 'never unlocks a lock it did not take: that would hide the error'


def test_recipients_of_two_kinds_fit_no_single_profile(info):
    """The profile was read from the first recipient only, so a P-256 then X25519 set was called the
    P-256 profile."""
    from esp_suit_tool.encrypt import describe
    p = body(info.info)
    x = body(encrypt_payload(PLAIN, keys.generate('x25519').public_key(), codes.A128GCM).info)
    assert describe(info.info)[0] == 'ecdh-p256'
    assert describe(rebuilt([p[0], p[1], None, [p[3][0], x[3][0]]]))[0] == 'mixed'
    assert describe(rebuilt([p[0], p[1], None, [p[3][0], p[3][0]]]))[0] == 'ecdh-p256'


def test_a_signing_key_is_never_the_device_decryption_key(tmp_path):
    """A recipient that was the signing key's public half let anyone who extracted the device's
    embedded decryption key sign updates."""
    r = release.load(str(write_release(tmp_path, {})))
    (tmp_path / 'same.pub').write_bytes(keys.anchor(r.signers[0].key.public_key()))
    with pytest.raises(release.ReleaseError, match='public half of a signing key'):
        release.load(str(write_release(tmp_path, {'encryption': {'recipient': 'same.pub'}})))


@pytest.mark.parametrize('field', ['cek', 'iv'])
def test_an_empty_content_key_or_iv_is_refused_not_replaced(field):
    """cek or os.urandom(...) took an explicit b'' as absent and encrypted with random material."""
    with pytest.raises(EncryptError, match='length'):
        encrypt_payload(PLAIN, keys.generate().public_key(), codes.A128GCM, **{field: b''})


def test_a_protected_header_that_is_not_cbor_raises_the_callers_error():
    """loads raised DecodeError, so check_block and parse_info leaked it instead of their own."""
    from esp_suit_tool import cose
    from esp_suit_tool.cbor import Tag
    with pytest.raises(cose.CoseError, match='not valid CBOR'):
        cose.check_block(Tag(codes.COSE_SIGN1_TAG, [b'\xff', {}, None, bytes(64)]))
    info = dumps(Tag(codes.COSE_ENCRYPT_TAG, [b'\xff', {}, None, []]))
    with pytest.raises(EncryptError, match='not valid CBOR'):
        parse_info(info)


# ---------- sweep: every entry point of a key or secret ----------

def test_an_ed25519_signing_anchor_is_never_the_x25519_device_key(tmp_path):
    """Only P-256 and P-384 signers were compared, so an Ed25519 anchor, the same 32 bytes as an
    X25519 key, was taken as the device key."""
    ed = ed25519.Ed25519PrivateKey.generate()
    keys.write_private(ed, str(tmp_path / 'ed.pem'))
    (tmp_path / 'ed.bin').write_bytes(keys.anchor(ed.public_key()))
    with pytest.raises(release.ReleaseError, match='public half of a signing key'):
        release.load(str(write_release(tmp_path, {'signing': {'keys': ['ed.pem']},
                                                  'encryption': {'recipient': 'ed.bin', 'content': 'A128CTR'}})))


@pytest.mark.parametrize('make', [lambda: keys.generate('p256'), lambda: x25519.X25519PrivateKey.generate()])
def test_a_private_key_is_never_the_recipient(tmp_path, make):
    """A private PEM was taken as encryption.recipient, though encrypt_payload refuses one."""
    keys.write_private(make(), str(tmp_path / 'dev.pem'))
    with pytest.raises(release.ReleaseError, match='is a private key'):
        release.load(str(write_release(tmp_path, {'encryption': {'recipient': 'dev.pem'}})))


def test_kw_recipient_never_takes_raw_bytes():
    """kw_recipient wrapped the content key with any 16 or 32 bytes, a public anchor included."""
    with pytest.raises(EncryptError, match='KwSecret'):
        kw_recipient(os.urandom(32), os.urandom(16))
    assert kw_recipient(keys.KwSecret(os.urandom(16)), os.urandom(16))[1][1] == codes.A128KW


@pytest.mark.parametrize('cls', [keys.HmacSecret, keys.KwSecret])
def test_a_shared_secret_is_never_a_device_private_key(cls):
    """HmacSecret and KwSecret are bytes, so as_*_private took one for a raw scalar."""
    assert keys.as_x25519_private(cls(os.urandom(32))) is None
    assert keys.as_p256_private(cls(os.urandom(32))) is None
    assert keys.as_p384_private(cls(os.urandom(48))) is None
    assert keys.as_x25519_private(os.urandom(32)) is not None      # a raw scalar still is one
