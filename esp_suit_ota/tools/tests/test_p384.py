# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""ECDSA P-384 signing (ESP384, RFC 9864; ES384, RFC 9053) and SHA-384 digests.

Neither is part of a draft-ietf-suit-mti profile: P-384 only signs, never decrypts, and a release
that uses either names no profile. The signatures are also checked here with cbor2 and
cryptography directly, without the tool's own COSE code.
"""
import hashlib
import json

import cbor2
import pytest
from conftest import run_cli
from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature

from esp_suit_tool import codes, cose, keys, release
from esp_suit_tool.cbor import Tag, dumps, loads
from esp_suit_tool.envelope import authentication, envelope
from esp_suit_tool.verify import verify

IMAGE = bytes([0xE9]) + bytes(range(256)) * 8
CFG = b'CFG-v1' + bytes(100)


@pytest.fixture
def p384(tmp_path):
    """A P-384 signing key, its PEM public key and its 97-byte anchor, in tmp_path."""
    k = ec.generate_private_key(ec.SECP384R1())
    keys.write_private(k, str(tmp_path / 'p384.pem'))
    (tmp_path / 'p384.pub').write_bytes(k.public_key().public_bytes(serialization.Encoding.PEM,
                                                                    serialization.PublicFormat.SubjectPublicKeyInfo))
    (tmp_path / 'p384.bin').write_bytes(keys.anchor(k.public_key()))
    return k


def _release(tmp, **extra):
    """release.json signed by p384.pem, with an installed image, an integrated payload and text."""
    (tmp / 'app.bin').write_bytes(IMAGE)
    (tmp / 'cfg.bin').write_bytes(CFG)
    spec = {'sequence_number': 3, 'vendor': 'espressif.com', 'class': 'p384-test',
            'text': {'en': {'update-description': 'p384'}},
            'components': [{'id': ['esp32c5', 'app'], 'file': 'app.bin', 'uri': 'app.bin'},
                           {'id': ['esp32c5', 'cfg'], 'file': 'cfg.bin', 'uri': '#cfg'}],
            'signing': {'keys': ['p384.pem']}}
    spec.update(extra)
    (tmp / 'release.json').write_text(json.dumps(spec))
    return tmp / 'release.json'


def _build(tmp, **extra):
    return release.build(release.load(str(_release(tmp, **extra))), sever_install=True)


def _auth(env_bytes):
    """(envelope map, authentication digest bstr, [COSE_Sign1 blocks]) decoded with cbor2 alone."""
    env = cbor2.loads(env_bytes).value
    auth = cbor2.loads(env[codes.ENV_AUTH])
    return env, auth[0], [cbor2.loads(b) for b in auth[1:]]


def _independent_verify(env_bytes, public_key, hash_alg):
    """RFC 9052 section 4.4 by hand: Sig_structure, raw r || s, ECDSA with hash_alg."""
    _, digest_bstr, blocks = _auth(env_bytes)
    protected, _, payload, sig = blocks[0].value
    assert payload is None and len(sig) == 96
    tbs = cbor2.dumps(['Signature1', protected, b'', digest_bstr])
    der = encode_dss_signature(int.from_bytes(sig[:48], 'big'), int.from_bytes(sig[48:], 'big'))
    public_key.verify(der, tbs, ec.ECDSA(hash_alg()))
    return cbor2.loads(protected)


# ---------- keys ----------

def test_keygen_makes_a_p384_key_and_its_97_byte_anchor(tmp_path):
    r = run_cli('keygen', 'k.pem', '--type', 'p384', '--anchor', 'k.bin', cwd=tmp_path)
    assert r.returncode == 0, r.stderr
    assert 'P-384 private key' in r.stdout and '97-byte public key' in r.stdout
    k = keys.load_any(str(tmp_path / 'k.pem'))
    assert keys.kind_of(k) == 'p384' and keys.is_p384(k) and not keys.is_p256(k)
    point = (tmp_path / 'k.bin').read_bytes()
    assert len(point) == 97 and point[0] == 0x04
    assert point == k.public_key().public_bytes(serialization.Encoding.X962,
                                                serialization.PublicFormat.UncompressedPoint)


def test_anchor_of_a_p384_key_and_of_its_raw_point(tmp_path, p384):
    want = (tmp_path / 'p384.bin').read_bytes()
    for src in ('p384.pem', 'p384.pub', 'p384.bin'):
        r = run_cli('anchor', src, cwd=tmp_path)
        assert r.returncode == 0 and r.stdout.strip() == want.hex(), (src, r.stderr)
    r = run_cli('anchor', 'p384.pem', '--c-array', 'anchor', cwd=tmp_path)
    assert 'static const uint8_t anchor[97]' in r.stdout
    assert keys.anchor(keys.load_public(str(tmp_path / 'p384.bin'))) == want


def test_a_97_byte_file_off_the_curve_is_refused(tmp_path):
    (tmp_path / 'bad.bin').write_bytes(b'\x04' + bytes(96))
    for args in (['anchor', 'bad.bin'], ['verify', 'x.suit', '--key', 'bad.bin']):
        (tmp_path / 'x.suit').write_bytes(b'')
        r = run_cli(*args, cwd=tmp_path)
        assert r.returncode == 2 and '97 bytes that are not a point on P-384' in r.stderr, (args, r.stderr)
    with pytest.raises(keys.KeyFileError, match='97 bytes that are not a point on P-384'):
        keys.load_public(str(tmp_path / 'bad.bin'))


def test_keygen_writes_the_48_byte_p384_scalar(tmp_path):
    r = run_cli('keygen', 'k.pem', '--type', 'p384', '--scalar', 'k.scalar', cwd=tmp_path)
    assert r.returncode == 0 and '48-byte private key' in r.stdout, r.stdout + r.stderr
    k = keys.load_any(str(tmp_path / 'k.pem'))
    scalar = (tmp_path / 'k.scalar').read_bytes()
    assert scalar == k.private_numbers().private_value.to_bytes(48, 'big') == keys.scalar(k)
    assert (tmp_path / 'k.scalar').stat().st_mode & 0o077 == 0, 'a private key file is for its owner only'
    rebuilt = keys.as_p384_private(scalar)
    assert rebuilt.private_numbers() == k.private_numbers()
    assert keys.as_p384_private(bytes(48)) is None, 'zero is not a private key'
    assert keys.as_p384_private(b'\xff' * 48) is None, 'not below the group order'
    assert keys.as_p256_private(k) is None and keys.as_p384_private(keys.generate()) is None


def test_a_p384_anchor_is_never_taken_as_an_hmac_secret(tmp_path, p384):
    assert keys.ec_point((tmp_path / 'p384.bin').read_bytes()) is not None
    with pytest.raises(release.ReleaseError, match='raw key file signs nothing'):
        release.load(str(_release(tmp_path, signing={'keys': ['p384.bin'], 'alg': 'HMAC-256'})))


def test_other_curves_are_still_refused(tmp_path):
    k = ec.generate_private_key(ec.SECP521R1())
    keys.write_private(k, str(tmp_path / 'p521.pem'))
    with pytest.raises(keys.KeyFileError, match='an EC key on secp521r1'):
        keys.load_any(str(tmp_path / 'p521.pem'))
    with pytest.raises(keys.KeyFileError, match='the device takes P-256 and P-384 only'):
        keys.anchor(k.public_key())


# ---------- signing and verifying ----------

@pytest.mark.parametrize('digest_name, hash_alg', [('SHA-256', hashlib.sha256), ('SHA-384', hashlib.sha384)])
@pytest.mark.parametrize('alg_name, alg', [(None, codes.ESP384), ('ESP384', codes.ESP384), ('ES384', codes.ES384)])
def test_p384_signs_and_verifies(tmp_path, p384, alg_name, alg, digest_name, hash_alg):
    signing = {'keys': ['p384.pem'], **({'alg': alg_name} if alg_name else {})}
    built = _build(tmp_path, signing=signing, digest=digest_name)
    digest_alg = codes.DIGEST_ALGS[digest_name]

    # the signature, checked without the tool's COSE code; ECDSA with SHA-384 for both identifiers
    header = _independent_verify(built.envelope, p384.public_key(), hashes.SHA384)
    assert header == {1: alg}

    # the manifest digest, with the chosen algorithm
    env, digest_bstr, _ = _auth(built.envelope)
    assert cbor2.loads(digest_bstr) == [digest_alg, hash_alg(cbor2.dumps(env[codes.ENV_MANIFEST])).digest()]

    # the tool verifies it with the PEM private key, the PEM public key and the raw anchor
    for key in (p384, p384.public_key(), (tmp_path / 'p384.bin').read_bytes()):
        report = verify(built.envelope, [key])
        assert report.ok, str(report)
    assert report.digest_algs == {digest_alg}
    assert report.profile is None and built.info['profile'] is None
    assert built.info['digest'] == digest_name
    if digest_name == 'SHA-256' and alg == codes.ESP384:
        assert report.profile_text.startswith('none named: unencrypted, ESP384 (the authentication of '
                                              'esp-sha256-esp384-ecdh-a128ctr and esp-sha256-esp384-ecdh-a128gcm')
        assert release.PRIVATE_NOTE in report.profile_text
    elif digest_name == 'SHA-256':
        assert report.profile_text == 'none: ES384 is not the authentication of a draft-ietf-suit-mti profile'
    else:
        assert 'every draft-ietf-suit-mti profile digests with SHA-256' in report.profile_text


def test_a_p384_signature_is_deterministic(tmp_path, p384):
    assert _build(tmp_path).envelope == _build(tmp_path).envelope


def test_sha384_covers_every_digest_in_the_manifest(tmp_path, p384):
    built = _build(tmp_path, digest='SHA-384')
    env = loads(built.envelope).value
    man = loads(env[codes.ENV_MANIFEST])
    # severed install and text: digest of the bstr-wrapped section
    for man_key, env_key in ((codes.MAN_INSTALL, codes.ENV_INSTALL), (codes.MAN_TEXT, codes.ENV_TEXT)):
        assert man[man_key] == [codes.SHA384, hashlib.sha384(dumps(env[env_key])).digest()]
    # every image digest parameter, wherever it is set
    found = []

    def walk(seq):
        for item in loads(seq) if isinstance(seq, bytes) else seq:
            if isinstance(item, dict) and codes.P_DIGEST in item:
                found.append(loads(item[codes.P_DIGEST]))
    walk(loads(man[codes.MAN_COMMON])[codes.COMMON_SHARED])
    assert sorted(found) == sorted([[codes.SHA384, hashlib.sha384(IMAGE).digest()],
                                    [codes.SHA384, hashlib.sha384(CFG).digest()]])
    app = built.info['components'][0]
    assert app['sha384'] == hashlib.sha384(IMAGE).hexdigest() and 'sha256' not in app


def test_a_sha384_payload_is_checked_with_sha384(tmp_path, p384):
    built = _build(tmp_path, digest='SHA-384')
    anchor = (tmp_path / 'p384.bin').read_bytes()
    assert verify(built.envelope, [anchor], payloads={'app.bin': IMAGE}).ok
    report = verify(built.envelope, [anchor], payloads={'app.bin': IMAGE[:-1] + b'\x00'})
    assert not report.ok and 'SHA-384' in str(report)
    (tmp_path / 'r.suit').write_bytes(built.envelope)
    r = run_cli('verify', 'r.suit', '--key', 'p384.bin', '--payload', 'app.bin=app.bin', cwd=tmp_path)
    assert r.returncode == 0, r.stdout + r.stderr


def test_a_digest_only_component_takes_a_48_byte_digest_with_sha384(tmp_path, p384):
    comp = {'id': ['boot'], 'digest': hashlib.sha384(b'boot').hexdigest(), 'size': 4, 'invoke': True}
    built = release.build(release.load(str(_release(tmp_path, digest='SHA-384', components=[comp]))))
    assert verify(built.envelope, [p384.public_key()]).ok
    short = dict(comp, digest=hashlib.sha256(b'boot').hexdigest())
    with pytest.raises(release.ReleaseError, match=r'digest is 32 bytes; it must be 48 bytes \(96 hex digits\)'):
        release.load(str(_release(tmp_path, digest='SHA-384', components=[short])))


def test_tampering_with_a_p384_envelope_is_caught(tmp_path, p384):
    built = _build(tmp_path)
    env, digest_bstr, blocks = _auth(built.envelope)
    protected, unprotected, _, sig = blocks[0].value
    pub = p384.public_key()

    def with_sig(new):
        e = dict(env)
        e[codes.ENV_AUTH] = cbor2.dumps([digest_bstr, cbor2.dumps(cbor2.CBORTag(18, [protected, {}, None, new]))])
        return cbor2.dumps(cbor2.CBORTag(107, e))
    for bad in (sig[:-1] + bytes([sig[-1] ^ 1]), sig[:64], sig + b'\x00'):
        report = verify(with_sig(bad), [pub])
        assert not report.ok and 'no given key verifies' in str(report)
    with pytest.raises(InvalidSignature):
        _independent_verify(with_sig(sig[:-1] + bytes([sig[-1] ^ 1])), pub, hashes.SHA384)


def test_the_algorithm_and_the_curve_must_agree(tmp_path, p384):
    """A P-384 block is not checked with a P-256 key, and the other way round."""
    p256 = keys.generate()
    keys.write_private(p256, str(tmp_path / 'p256.pem'))
    p384_env = _build(tmp_path).envelope
    assert not verify(p384_env, [p256.public_key()]).ok
    p256_env = _build(tmp_path, signing={'keys': ['p256.pem']}).envelope
    assert verify(p256_env, [p256.public_key()]).ok
    assert not verify(p256_env, [p384.public_key()]).ok
    with pytest.raises(release.ReleaseError, match='a p256 key cannot sign ESP384'):
        release.load(str(_release(tmp_path, signing={'keys': ['p256.pem'], 'alg': 'ESP384'})))
    for alg in ('ESP256', 'ES256', 'Ed25519'):
        with pytest.raises(release.ReleaseError, match=f'a p384 key cannot sign {alg}'):
            release.load(str(_release(tmp_path, signing={'keys': ['p384.pem'], 'alg': alg})))
    with pytest.raises(cose.CoseError, match='ESP384 signs with a P-384 key'):
        cose.sign1(b'd', p256, codes.ESP384)
    with pytest.raises(cose.CoseError, match='ESP256 signs with a P-256 key'):
        cose.sign1(b'd', p384, codes.ESP256)


def test_a_p384_and_a_p256_signer_together(tmp_path, p384):
    p256 = keys.generate()
    keys.write_private(p256, str(tmp_path / 'p256.pem'))
    built = _build(tmp_path, signing={'keys': ['p384.pem', 'p256.pem']})
    _, _, blocks = _auth(built.envelope)
    assert [cbor2.loads(b.value[0]) for b in blocks] == [{1: codes.ESP384}, {1: codes.ESP256}]
    for key in (p384.public_key(), p256.public_key()):
        assert verify(built.envelope, [key]).ok
    assert 'none: ESP384, ESP256 is not' in built.info['profile_text']


# ---------- profiles ----------

def test_no_profile_takes_p384_or_sha384(tmp_path, p384):
    # the profile names the algorithm, which a P-384 key cannot make
    with pytest.raises(release.ReleaseError, match='a p384 key cannot sign ESP256'):
        release.load(str(_release(tmp_path, profile='suit-sha256-esp256-ecdh-a128gcm')))
    with pytest.raises(release.ReleaseError, match='authenticates with ESP256, but the keys make ESP384'):
        release.load(str(_release(tmp_path, signing={'keys': ['p384.pem'], 'alg': 'ESP384'},
                                  profile='suit-sha256-esp256-ecdh-a128gcm')))
    p256 = keys.generate()
    keys.write_private(p256, str(tmp_path / 'p256.pem'))
    with pytest.raises(release.ReleaseError, match='digests with SHA-256, not SHA-384'):
        release.load(str(_release(tmp_path, signing={'keys': ['p256.pem']}, digest='SHA-384',
                                  profile='suit-sha256-esp256-ecdh-a128gcm')))


def test_sha384_alone_leaves_a_release_without_a_profile(tmp_path):
    """ESP256 with ECDH-ES P-256 + A128KW + A128GCM is suit-sha256-esp256-ecdh-a128gcm; the same
    release with SHA-384 digests is no profile, and verify says so too."""
    signer, device = keys.generate(), keys.generate()
    keys.write_private(signer, str(tmp_path / 'p256.pem'))
    keys.write_private(device, str(tmp_path / 'dev.pem'))
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(device.public_key()))     # the recipient is the public half
    enc = {'recipient': 'dev.bin', 'content': 'A128GCM'}
    same = dict(signing={'keys': ['p256.pem']}, encryption=enc)
    named = _build(tmp_path, **same)
    assert named.info['profile'] == 'suit-sha256-esp256-ecdh-a128gcm'
    r = release.load(str(_release(tmp_path, digest='SHA-384', **same)))
    built = release.build(r)
    assert built.info['profile'] is None
    report = verify(built.envelope, [signer.public_key()], recipient_private=device,
                    payloads={u: d for _, d, _, u in release.fetched_payloads(r, with_uri=True)})
    assert report.ok, str(report)
    assert report.profile is None and 'digests with SHA-256' in report.profile_text


def test_p384_signing_with_p256_encryption_and_sha384(tmp_path, p384):
    """Signing only: the payload is still encrypted to a P-256 device key, and the fetched
    ciphertext and the decrypted image are both checked with SHA-384."""
    device = keys.generate()
    keys.write_private(device, str(tmp_path / 'dev.pem'))
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(device.public_key()))
    r = release.load(str(_release(tmp_path, digest='SHA-384', encryption={'recipient': 'dev.bin'})))
    built = release.build(r)
    payloads = {u: d for _, d, _, u in release.fetched_payloads(r, with_uri=True)}
    report = verify(built.envelope, [p384.public_key()], payloads=payloads, recipient_private=device)
    assert report.ok, str(report)
    assert report.digest_algs == {codes.SHA384}
    assert any(c.name.endswith('decrypted') and c.ok for c in report.checks), str(report)
    assert built.info['profile'] is None and 'sha-384 digests with ESP384' in built.info['profile_text']


# ---------- malformed digests ----------

def test_an_unsupported_digest_algorithm_is_a_failed_check(tmp_path, p384):
    built = _build(tmp_path)
    env = loads(built.envelope).value
    signer = release.Signer(p384, codes.ESP384)
    for digest in ([-44, b'\x00' * 64], ['SHA-384', b'\x00' * 48], [codes.SHA384, b'\x00' * 48]):
        auth = authentication(env[codes.ENV_MANIFEST], [signer], digest_override=digest)
        bad = envelope(auth, env[codes.ENV_MANIFEST], severed={k: env[k] for k in codes.SEVERABLE if k in env},
                       integrated={'#cfg': env['#cfg']})
        report = verify(bad, [p384.public_key()])
        assert not report.ok and 'Traceback' not in str(report)
        assert any(c.name == 'manifest digest' and c.ok is False for c in report.checks), str(report)
    assert 'digest algorithm -44 (not SHA-256 or SHA-384)' in str(verify(
        envelope(authentication(env[codes.ENV_MANIFEST], [signer], digest_override=[-44, b'\x00' * 64]),
                 env[codes.ENV_MANIFEST]), [p384.public_key()]))


def test_hash_bytes_takes_sha256_and_sha384_only():
    from esp_suit_tool.envelope import digest, hash_bytes
    assert hash_bytes(b'x', codes.SHA384) == hashlib.sha384(b'x').digest()
    assert digest(b'x') == [codes.SHA256, hashlib.sha256(b'x').digest()]
    with pytest.raises(ValueError, match='digest algorithm -44 is not SHA-256 or SHA-384'):
        hash_bytes(b'x', -44)


@pytest.mark.parametrize('value, said', [('SHA-512', '"digest" must be one of SHA-256, SHA-384'),
                                         ('sha384', '"digest" must be one of SHA-256, SHA-384'),
                                         (384, '"digest"')])
def test_the_digest_name_is_checked(tmp_path, p384, value, said):
    with pytest.raises(release.ReleaseError, match=said):
        release.load(str(_release(tmp_path, digest=value)))


# ---------- command line ----------

def test_the_command_line_end_to_end(tmp_path):
    assert run_cli('keygen', 'p384.pem', '--type', 'p384', '--anchor', 'p384.bin', cwd=tmp_path).returncode == 0
    _release(tmp_path, digest='SHA-384')
    for alg in ('ESP384', 'ES384'):
        r = run_cli('create', 'release.json', '--alg', alg, '-o', f'{alg}.suit', cwd=tmp_path)
        assert r.returncode == 0 and 'profile none' in r.stdout, r.stdout + r.stderr
        r = run_cli('verify', f'{alg}.suit', '--key', 'p384.bin', cwd=tmp_path)
        assert r.returncode == 0, r.stdout + r.stderr
        r = run_cli('inspect', f'{alg}.suit', cwd=tmp_path)
        assert r.returncode == 0 and alg in r.stdout and 'sha-384' in r.stdout, r.stdout + r.stderr
        info = json.loads((tmp_path / f'{alg}.info.json').read_text())
        assert info['digest'] == 'SHA-384' and info['profile'] is None


def test_the_cose_block_names_its_algorithm(p384):
    for alg in codes.ECDSA_P384_ALGS:
        tagged = cose.sign1(b'payload', p384, alg)
        assert isinstance(tagged, Tag) and loads(tagged.value[0]) == {1: alg} and len(tagged.value[3]) == 96
        assert cose.block_alg(tagged) == alg
        assert cose.verify_block(tagged, b'payload', [p384.public_key()]) == 0


# ---------- ECDH-ES on P-384: a P-384 device key ----------

def _device(tmp):
    """A P-384 device key: its PEM private key, PEM public key, 97-byte point and 48-byte scalar."""
    d = ec.generate_private_key(ec.SECP384R1())
    keys.write_private(d, str(tmp / 'dev.pem'))
    (tmp / 'dev.pub').write_bytes(d.public_key().public_bytes(serialization.Encoding.PEM,
                                                              serialization.PublicFormat.SubjectPublicKeyInfo))
    (tmp / 'dev.bin').write_bytes(keys.anchor(d.public_key()))
    (tmp / 'dev.scalar').write_bytes(keys.scalar(d))
    return d


def _encrypted(tmp, recipient='dev.pub', **extra):
    r = release.load(str(_release(tmp, encryption={'recipient': recipient, **extra.pop('enc', {})}, **extra)))
    return r, release.build(r), {u: d for _, d, _, u in release.fetched_payloads(r, with_uri=True)}


def _recipient(built):
    """The COSE_recipient of the first encrypted payload, decoded with cbor2."""
    infos = []

    def walk(o):
        if isinstance(o, bytes):
            try:
                walk(cbor2.loads(o))
            except Exception:
                pass
        elif isinstance(o, (list, tuple)):
            for x in o:
                walk(x)
        elif isinstance(o, dict):
            if codes.P_ENCRYPTION_INFO in o:
                infos.append(cbor2.loads(o[codes.P_ENCRYPTION_INFO]))
            for v in o.values():
                walk(v)
    walk(cbor2.loads(built.envelope).value[codes.ENV_MANIFEST])
    return infos[0].value[3][0]


@pytest.mark.parametrize('content, kw', [('A128CTR', 'A128KW'), ('A128GCM', 'A128KW'), ('A256GCM', 'A256KW')])
@pytest.mark.parametrize('recipient', ['dev.pub', 'dev.bin'])
@pytest.mark.parametrize('private', ['dev.pem', 'dev.scalar'])
def test_a_payload_encrypted_to_a_p384_device_key(tmp_path, p384, content, kw, recipient, private):
    _device(tmp_path)
    r, built, payloads = _encrypted(tmp_path, recipient, enc={'content': content, 'key_wrap': kw})
    report = verify(built.envelope, [p384.public_key()], payloads=payloads,
                    recipient_private=keys.load_any(str(tmp_path / private)))
    assert report.ok, str(report)
    assert any(c.name.endswith('decrypted') and c.ok for c in report.checks), str(report)
    rp, ru, wrapped = _recipient(built)
    assert cbor2.loads(rp)[1] == codes.ESDH_FOR_KW[codes.KW_ALGS[kw]]
    ek = ru[codes.HDR_EPHEMERAL_KEY]
    assert ek[codes.KEY_KTY] == codes.KTY_EC2 and ek[codes.KEY_CRV] == codes.CRV_P384 == 2
    assert len(ek[codes.KEY_X]) == len(ek[codes.KEY_Y]) == 48
    # the ephemeral key is a real P-384 point, checked by cryptography itself
    ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP384R1(), b'\x04' + ek[codes.KEY_X] + ek[codes.KEY_Y])
    assert len(wrapped) == codes.KEY_BYTES[codes.CONTENT_ALGS[content]] + 8


def test_the_command_line_with_a_p384_device_key(tmp_path):
    for args in (['keygen', 'sign.pem', '--type', 'p384', '--anchor', 'sign.bin'],
                 ['keygen', 'dev.pem', '--type', 'p384', '--anchor', 'dev.bin', '--scalar', 'dev.scalar']):
        assert run_cli(*args, cwd=tmp_path).returncode == 0
    _release(tmp_path, signing={'keys': ['sign.pem']}, encryption={'recipient': 'dev.bin'},
             profile='esp-sha256-esp384-ecdh-a128ctr')
    r = run_cli('create', 'release.json', '--payload-dir', 'out', cwd=tmp_path)
    assert r.returncode == 0 and 'esp-sha256-esp384-ecdh-a128ctr' in r.stdout, r.stdout + r.stderr
    r = run_cli('verify', 'release.suit', '--key', 'sign.bin', '--recipient-key', 'dev.scalar',
                '--payload-dir', 'out', cwd=tmp_path)
    assert r.returncode == 0 and 'decrypted' in r.stdout, r.stdout + r.stderr
    assert 'esp-sha256-esp384-ecdh-a128ctr' in r.stdout and 'esp-suit private' in r.stdout


def test_the_wrong_device_key_does_not_decrypt(tmp_path, p384):
    _device(tmp_path)
    r, built, payloads = _encrypted(tmp_path)
    for key, said in ((keys.generate(), 'the recipient uses P-384: give the device P-384 private key'),
                      (ec.generate_private_key(ec.SECP384R1()), 'this release is for another device')):
        report = verify(built.envelope, [p384.public_key()], payloads=payloads, recipient_private=key)
        assert not report.ok and said in str(report), str(report)


def test_a_forged_p384_ephemeral_point_is_a_failed_check(tmp_path, p384):
    from esp_suit_tool import encrypt
    d = _device(tmp_path)
    out = encrypt.encrypt_payload(b'payload', d.public_key())
    info = cbor2.loads(out.info)
    rp, ru, wrapped = info.value[3][0]
    ek = dict(ru[codes.HDR_EPHEMERAL_KEY])
    ek[codes.KEY_Y] = bytes(48)
    forged = cbor2.dumps(cbor2.CBORTag(info.tag, [*info.value[:3], [[rp, {**ru, codes.HDR_EPHEMERAL_KEY: ek},
                                                                     wrapped]]]))
    with pytest.raises(encrypt.EncryptError, match='not a point on P-384'):
        encrypt.decrypt_payload(out.ciphertext, forged, d)
    with pytest.raises(encrypt.EncryptError, match='not on the curve of the device key'):
        encrypt.esdh_recipient(d.public_key(), bytes(16), ephemeral=keys.generate())
    assert encrypt.describe(out.info)[0] == 'ecdh-p384'


# ---------- esp-suit's private P-384 profiles ----------

@pytest.mark.parametrize('name, content', [('esp-sha256-esp384-ecdh-a128ctr', codes.A128CTR),
                                           ('esp-sha256-esp384-ecdh-a128gcm', codes.A128GCM)])
def test_the_private_p384_profiles(tmp_path, p384, name, content):
    d = _device(tmp_path)
    r, built, payloads = _encrypted(tmp_path, profile=name)        # content and key wrap from the profile
    assert built.info['profile'] == name
    assert built.info['profile_text'] == f'{name} ({release.PRIVATE_NOTE})'
    report = verify(built.envelope, [p384.public_key()], payloads=payloads, recipient_private=d)
    assert report.ok and report.profile == name, str(report)
    assert cbor2.loads(_recipient(built)[0])[1] == codes.ECDH_ES_A128KW
    # without "profile", the same algorithms are still recognised as that profile
    r, built, _ = _encrypted(tmp_path, enc={'content': codes.ALG_NAMES[content]})
    assert built.info['profile'] == name


def test_the_private_profiles_are_kept_apart_from_the_registered_ones():
    assert len(codes.PROFILES) == 6 and not any(n.startswith('esp-') for n in codes.PROFILES)
    assert all(n.startswith('esp-') for n in codes.PRIVATE_PROFILES)
    assert set(codes.ALL_PROFILES) == set(codes.PROFILES) | set(codes.PRIVATE_PROFILES)
    for name, p in codes.PRIVATE_PROFILES.items():
        twin = codes.PROFILES[name.replace('esp-', 'suit-').replace('esp384', 'esp256')]
        assert {**twin, 'auth': codes.ESP384, 'key_exchange': 'ecdh-p384'} == p, 'P-384 in both places'


def test_a_private_profile_checks_every_algorithm(tmp_path, p384):
    _device(tmp_path)
    p256 = keys.generate()
    keys.write_private(p256, str(tmp_path / 'p256.pem'))
    (tmp_path / 'dev256.bin').write_bytes(keys.anchor(keys.generate().public_key()))
    prof = 'esp-sha256-esp384-ecdh-a128gcm'
    cases = [({'signing': {'keys': ['p256.pem']}}, 'a p256 key cannot sign ESP384'),
             ({'signing': {'keys': ['p384.pem'], 'alg': 'ES384'}},
              'authenticates with ESP384, but the keys make ES384'),
             ({'encryption': {'recipient': 'dev256.bin'}}, 'encrypts with ecdh-p384'),
             ({'encryption': {'recipient': 'dev.pub', 'content': 'A128CTR'}}, 'encrypts with ecdh-p384'),
             ({'digest': 'SHA-384'}, 'digests with SHA-256, not SHA-384')]
    for extra, said in cases:
        spec = {'encryption': {'recipient': 'dev.pub'}, 'profile': prof, **extra}
        with pytest.raises(release.ReleaseError, match=said):
            release.load(str(_release(tmp_path, **spec)))
    # and a registered P-256 profile refuses a P-384 device key
    with pytest.raises(release.ReleaseError, match='encrypts with ecdh-p256'):
        release.load(str(_release(tmp_path, signing={'keys': ['p256.pem']}, encryption={'recipient': 'dev.pub'},
                                  profile='suit-sha256-esp256-ecdh-a128gcm')))


def test_mixed_curves_fit_no_profile(tmp_path, p384):
    """P-384 signing with a P-256 device key, or the other way round, is neither the registered
    ESP256 profile nor a private P-384 one."""
    _device(tmp_path)
    keys.write_private(keys.generate(), str(tmp_path / 'p256.pem'))
    (tmp_path / 'dev256.bin').write_bytes(keys.anchor(keys.generate().public_key()))
    for extra in ({'encryption': {'recipient': 'dev256.bin'}},
                  {'signing': {'keys': ['p256.pem']}, 'encryption': {'recipient': 'dev.pub'}}):
        built = release.build(release.load(str(_release(tmp_path, **extra))))
        assert built.info['profile'] is None
        assert 'with this encryption is not a draft-ietf-suit-mti profile' in built.info['profile_text']
