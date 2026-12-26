# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""The six profiles of draft-ietf-suit-mti-23, all MANDATORY for a manifest author (section 3).

Every release here is built by the tool and then checked without it: decoded with cbor2, the
authentication block checked with hmac, cryptography or pyhsslms directly, and the payload
decrypted from the COSE structures as RFC 9052, RFC 9053 and draft-ietf-suit-firmware-encryption
describe them.
"""
import hashlib
import hmac
import json
import os
import stat

import cbor2
import pyhsslms
import pytest
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec, ed25519, x25519
from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.ciphers.aead import AESGCM, ChaCha20Poly1305
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives.keywrap import aes_key_unwrap

from esp_suit_tool import codes, keys, release
from esp_suit_tool.verify import verify

from conftest import run_cli

# draft-ietf-suit-mti-23 sections 3.1 to 3.6, written out from the draft
DRAFT = {
    'suit-sha256-hmac-a128kw-a128ctr': (5, -3, -65534),
    'suit-sha256-esp256-ecdh-a128ctr': (-9, -29, -65534),
    'suit-sha256-ed25519-ecdh-a128ctr': (-19, -29, -65534),
    'suit-sha256-esp256-ecdh-a128gcm': (-9, -29, 1),
    'suit-sha256-ed25519-ecdh-chacha-poly': (-19, -29, 24),
    'suit-sha256-hsslms-a256kw-a256ctr': (-46, -5, -65532),
}
# which keys each profile takes: signing key kind, device key kind
KEYS = {
    'suit-sha256-hmac-a128kw-a128ctr': ('hmac', 'aes128kw'),
    'suit-sha256-esp256-ecdh-a128ctr': ('p256', 'p256'),
    'suit-sha256-ed25519-ecdh-a128ctr': ('ed25519', 'x25519'),
    'suit-sha256-esp256-ecdh-a128gcm': ('p256', 'p256'),
    'suit-sha256-ed25519-ecdh-chacha-poly': ('ed25519', 'x25519'),
    'suit-sha256-hsslms-a256kw-a256ctr': ('hss-lms', 'aes256kw'),
}
PLAIN = b'This is a real firmware image.' * 50


def make_key(kind, path):
    k = keys.generate(kind, hss_levels=2, lms_height=5)
    keys.write_private(k, str(path))
    return k


def build_profile(tmp, name, plain=PLAIN):
    """Keys, a release description naming the profile, and the built release."""
    sign_kind, dev_kind = KEYS[name]
    sign = make_key(sign_kind, tmp / 'sign.key')
    dev = make_key(dev_kind, tmp / 'dev.key')
    (tmp / 'app.bin').write_bytes(plain)
    if dev_kind in keys.SECRET_BYTES:
        enc = {'kek': 'dev.key'}
    else:
        (tmp / 'dev.pub').write_bytes(keys.anchor(dev.public_key()))
        enc = {'recipient': 'dev.pub'}
    (tmp / 'release.json').write_text(json.dumps({
        'sequence_number': 3, 'vendor': 'example.com', 'class': 'profiles', 'profile': name,
        'components': [{'id': ['esp32c5', 'app'], 'file': 'app.bin', 'uri': 'app.bin'}],
        'encryption': enc, 'signing': {'keys': ['sign.key']}}))
    r = release.load(str(tmp / 'release.json'))
    return r, release.build(r), sign, dev


def decode(built):
    """The envelope, the parameters of each component index, and the install steps as
    (component index, command, parameters of that component at that moment)."""
    env = cbor2.loads(built.envelope).value
    manifest = cbor2.loads(env[3])
    shared = cbor2.loads(cbor2.loads(manifest[3])[4])
    install = cbor2.loads(manifest[20])
    params, steps = {}, []
    for seq, record in ((shared, False), (install, True)):
        index = 0
        for cmd, arg in zip(seq[::2], seq[1::2]):
            if cmd == 12:
                index = arg
            elif cmd == 20:
                params.setdefault(index, {}).update(arg)
            elif record:
                steps.append((index, cmd, dict(params.get(index, {}))))
    return env, params, steps


# ---------- checks written from the RFCs, not from the tool ----------

def check_authentication(env, sign_kind, sign):
    auth = cbor2.loads(env[2])
    block = cbor2.loads(auth[1])
    protected, unprotected, payload, sig = block.value
    assert payload is None
    alg = cbor2.loads(protected)[1]
    if sign_kind == 'hmac':                                  # RFC 9052 section 6.3, MAC_structure
        assert block.tag == 17 and alg == 5
        mac = hmac.new(sign, cbor2.dumps(['MAC0', protected, b'', auth[0]]), hashlib.sha256).digest()
        assert hmac.compare_digest(mac, sig)
        return alg
    assert block.tag == 18                                   # RFC 9052 section 4.4, Sig_structure
    tbs = cbor2.dumps(['Signature1', protected, b'', auth[0]])
    if sign_kind == 'p256':
        der = encode_dss_signature(int.from_bytes(sig[:32], 'big'), int.from_bytes(sig[32:], 'big'))
        sign.public_key().verify(der, tbs, ec.ECDSA(hashes.SHA256()))
    elif sign_kind == 'ed25519':
        sign.public_key().verify(sig, tbs)
    else:                                                    # RFC 8778: the HSS signature as is
        pub = pyhsslms.HssPublicKey.deserialize(keys.anchor(sign.public_key()))
        assert pub.verify(tbs, sig)
    return alg


def content_key(info, dev):
    """(content alg, CEK, IV, protected, recipient alg) from SUIT_Encryption_Info."""
    protected, unprotected, ciphertext, recipients = cbor2.loads(info).value
    assert ciphertext is None
    head = dict(cbor2.loads(protected)) if protected else {}
    head.update(unprotected)
    rp, ru, wrapped = recipients[0]
    rhead = dict(cbor2.loads(rp)) if rp else {}
    rhead.update(ru)
    r_alg = rhead[1]
    if r_alg in (-3, -5):                                    # RFC 9053 6.2.1: AES-KW, empty protected
        assert rp == b''
        cek = aes_key_unwrap(dev, wrapped)
    else:                                                    # RFC 9053 6.3 with the draft's KDF context
        eph = ru[-1]
        if eph[1] == 1:
            assert eph[-1] == 4, 'OKP on X25519'
            shared = dev.exchange(x25519.X25519PublicKey.from_public_bytes(eph[-2]))
        else:
            assert eph[1] == 2 and eph[-1] == 1, 'EC2 on P-256'
            peer = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), b'\x04' + eph[-2] + eph[-3])
            shared = dev.exchange(ec.ECDH(), peer)
        context = cbor2.dumps([-3, [None, None, None], [None, None, None], [128, rp, b'SUIT Payload Encryption']])
        kek = HKDF(algorithm=hashes.SHA256(), length=16, salt=None, info=context).derive(shared)
        cek = aes_key_unwrap(kek, wrapped)
    return head[1], cek, head[5], protected, r_alg


def decrypt(ciphertext, info, dev):
    alg, cek, iv, protected, r_alg = content_key(info, dev)
    aad = cbor2.dumps(['Encrypt', protected, b''])          # RFC 9052 section 5.3, Enc_structure
    if alg == 1:
        return AESGCM(cek).decrypt(iv, ciphertext, aad), alg, r_alg
    if alg == 24:
        return ChaCha20Poly1305(cek).decrypt(iv, ciphertext, aad), alg, r_alg
    assert protected == b'', 'AES-CTR has a zero-length protected header'
    d = Cipher(algorithms.AES(cek), modes.CTR(iv)).decryptor()
    return d.update(ciphertext) + d.finalize(), alg, r_alg


# ---------- the profiles ----------

def test_the_profile_table_is_the_draft():
    assert set(codes.PROFILES) == set(DRAFT)
    for name, (auth, recipient, content) in DRAFT.items():
        p = codes.PROFILES[name]
        assert p['auth'] == auth and p['content'] == content
        wrap = codes.ESDH_FOR_KW[p['key_wrap']] if p['key_exchange'].startswith('ecdh') else p['key_wrap']
        assert wrap == recipient


@pytest.mark.parametrize('name', list(DRAFT))
def test_each_profile_is_written_as_the_draft_defines_it(tmp_path, name):
    r, built, sign, dev = build_profile(tmp_path, name)
    env, params, steps = decode(built)
    auth, recipient, content = DRAFT[name]
    assert check_authentication(env, KEYS[name][0], sign) == auth
    assert cbor2.loads(cbor2.loads(env[2])[0])[0] == -16, 'SHA-256 digest'
    target, staging = params[0], params[1]
    ciphertext = r.components[0].data
    plain, got_content, got_recipient = decrypt(ciphertext, target[19], dev)
    assert (got_recipient, got_content) == (recipient, content)
    assert plain == PLAIN
    # firmware-encryption section 4 and Figures 15 and 14: fetch the ciphertext into another
    # component and check it there, then copy it, decrypting, and check the plaintext
    assert [(i, cmd) for i, cmd, _ in steps] == [(1, 21), (1, 3), (0, 22), (0, 3)]
    fetch_params = steps[0][2]
    assert 19 not in fetch_params, 'no decryption on fetch'
    assert fetch_params[21] == 'app.bin'
    assert fetch_params[14] == len(ciphertext)
    assert cbor2.loads(fetch_params[3]) == [-16, hashlib.sha256(ciphertext).digest()]
    copy_params = steps[2][2]
    assert copy_params[22] == 1 and 19 in copy_params
    assert target[14] == len(PLAIN)
    assert cbor2.loads(target[3]) == [-16, hashlib.sha256(PLAIN).digest()]
    assert 21 not in target, 'the target is never fetched into directly'
    assert staging[21] == 'app.bin'
    if KEYS[name][1] == 'x25519':
        assert cbor2.loads(target[19]).value[3][0][1][-1][-1] == 4, 'the ephemeral key is on X25519'


@pytest.mark.parametrize('name', list(DRAFT))
def test_each_profile_is_named_and_verifies(tmp_path, name):
    r, built, sign, dev = build_profile(tmp_path, name)
    assert built.info['profile'] == name
    auth = {'mac_keys': [sign]} if isinstance(sign, bytes) else {'public_keys': [keys.public_of(sign)]}
    report = verify(built.envelope, payloads={'app.bin': r.components[0].data}, recipient_private=dev, **auth)
    assert report.ok, str(report)
    assert report.profile == name


@pytest.mark.parametrize('name', list(DRAFT))
def test_each_profile_from_the_command_line(tmp_path, name):
    sign_kind, dev_kind = KEYS[name]

    def ok(*a):
        return run_cli(*a, cwd=tmp_path)

    r = ok('keygen', 'sign.key', '--type', sign_kind, '--lms-height', '5',
           *([] if sign_kind == 'hmac' else ['--anchor', 'sign.pub']))
    assert r.returncode == 0, r.stderr
    r = ok('keygen', 'dev.key', '--type', dev_kind, *([] if dev_kind in keys.SECRET_BYTES else ['--anchor', 'dev.pub']))
    assert r.returncode == 0, r.stderr
    (tmp_path / 'app.bin').write_bytes(PLAIN)
    enc = {'kek': 'dev.key'} if dev_kind in keys.SECRET_BYTES else {'recipient': 'dev.pub'}
    (tmp_path / 'release.json').write_text(json.dumps({
        'sequence_number': 1, 'vendor': 'example.com', 'class': 'cli', 'encryption': enc,
        'components': [{'id': ['a'], 'file': 'app.bin', 'uri': 'app.bin'}], 'signing': {'keys': ['sign.key']}}))
    r = ok('create', 'release.json', '--profile', name)
    assert r.returncode == 0, r.stderr
    assert f'profile {name}' in r.stdout
    trust = ['--mac-key', 'sign.key'] if sign_kind == 'hmac' else ['--key', 'sign.pub']
    r = ok('verify', 'release.suit', *trust, '--recipient-key', 'dev.key', '--payload-dir', 'release.payloads')
    assert r.returncode == 0, r.stdout + r.stderr
    assert f'profile {name}' in r.stdout and 'after decryption' in r.stdout


# ---------- refusals ----------

def test_a_profile_refuses_a_key_of_another_kind(tmp_path):
    build_profile(tmp_path, 'suit-sha256-esp256-ecdh-a128gcm')
    spec = json.loads((tmp_path / 'release.json').read_text())
    spec['profile'] = 'suit-sha256-ed25519-ecdh-a128ctr'
    (tmp_path / 'release.json').write_text(json.dumps(spec))
    with pytest.raises(release.ReleaseError, match='cannot sign Ed25519'):
        release.load(str(tmp_path / 'release.json'))


def test_a_profile_refuses_other_encryption(tmp_path):
    build_profile(tmp_path, 'suit-sha256-esp256-ecdh-a128gcm')
    spec = json.loads((tmp_path / 'release.json').read_text())
    spec['encryption']['content'] = 'A128CTR'
    (tmp_path / 'release.json').write_text(json.dumps(spec))
    with pytest.raises(release.ReleaseError, match='encrypts with'):
        release.load(str(tmp_path / 'release.json'))


def test_a_profile_fills_in_its_own_algorithms(tmp_path):
    r, built, _, _ = build_profile(tmp_path, 'suit-sha256-ed25519-ecdh-chacha-poly')
    spec = json.loads((tmp_path / 'release.json').read_text())
    assert 'content' not in spec['encryption'] and 'alg' not in spec['signing']
    assert built.info['profile'] == 'suit-sha256-ed25519-ecdh-chacha-poly'


def test_a_release_outside_every_profile_is_reported_as_none(tmp_path):
    build_profile(tmp_path, 'suit-sha256-esp256-ecdh-a128gcm')
    spec = json.loads((tmp_path / 'release.json').read_text())
    del spec['profile']
    spec['encryption']['content'] = 'A256GCM'
    (tmp_path / 'release.json').write_text(json.dumps(spec))
    assert release.build(release.load(str(tmp_path / 'release.json'))).info['profile'] is None


def test_an_unknown_profile_is_refused(tmp_path):
    build_profile(tmp_path, 'suit-sha256-esp256-ecdh-a128gcm')
    with pytest.raises(release.ReleaseError, match='profile must be one of'):
        release.load(str(tmp_path / 'release.json'), profile='suit-sha384-esp384')


def test_hmac_with_another_secret_fails(tmp_path):
    r, built, _, _ = build_profile(tmp_path, 'suit-sha256-hmac-a128kw-a128ctr')
    report = verify(built.envelope, mac_keys=[os.urandom(32)])
    assert not report.ok and 'no given HMAC secret verifies' in str(report)


def test_hmac_secret_given_as_a_public_key_is_not_used(tmp_path):
    """The right secret passed with --key (public_keys) does not check a COSE_Mac0."""
    r, built, sign, _ = build_profile(tmp_path, 'suit-sha256-hmac-a128kw-a128ctr')
    report = verify(built.envelope, [sign])
    assert not report.ok and '--mac-key' in str(report)
    assert verify(built.envelope, mac_keys=[sign]).ok


def test_ed25519_does_not_verify_with_a_p256_key(tmp_path):
    r, built, _, _ = build_profile(tmp_path, 'suit-sha256-ed25519-ecdh-a128ctr')
    assert not verify(built.envelope, [keys.generate().public_key()]).ok


def test_the_wrong_key_wrap_key_does_not_decrypt(tmp_path):
    r, built, sign, _ = build_profile(tmp_path, 'suit-sha256-hsslms-a256kw-a256ctr')
    report = verify(built.envelope, [sign.public_key()], {'app.bin': r.components[0].data},
                    recipient_private=keys.KwSecret(os.urandom(32)))
    assert not report.ok and 'does not unwrap' in str(report)


def test_an_x25519_release_needs_the_x25519_key(tmp_path):
    r, built, sign, _ = build_profile(tmp_path, 'suit-sha256-ed25519-ecdh-a128ctr')
    report = verify(built.envelope, [sign.public_key()], {'app.bin': r.components[0].data},
                    recipient_private=keys.generate())
    assert not report.ok and 'X25519' in str(report)


# ---------- HSS-LMS signing state ----------

def test_every_hss_signature_advances_the_key_file(tmp_path):
    build_profile(tmp_path, 'suit-sha256-hsslms-a256kw-a256ctr')   # signed once already
    path = tmp_path / 'sign.key'
    before = path.read_bytes()
    k = keys.load_any(str(path))
    left = k.remaining()
    leaves = []
    for _ in range(2):
        built = release.build(release.load(str(tmp_path / 'release.json')))
        sig = cbor2.loads(cbor2.loads(cbor2.loads(built.envelope).value[2])[1]).value[3]
        leaves.append(pyhsslms.HssSignature.deserialize(sig).lms_sig.q)
    assert path.read_bytes() != before
    assert keys.load_any(str(path)).remaining() == left - 2
    assert leaves[0] != leaves[1], 'never the same one-time key twice'


def test_an_exhausted_hss_key_refuses_to_sign(tmp_path):
    k = keys.HssKey.generate(levels=1, lms_height=5)
    keys.write_private(k, str(tmp_path / 'h.key'))
    for _ in range(32):
        k.sign(b'm')
    with pytest.raises(keys.KeyFileError, match='no signatures left'):
        keys.load_any(str(tmp_path / 'h.key')).sign(b'm')


def _leaf(sig):
    return pyhsslms.HssSignature.deserialize(sig).lms_sig.q


def _leaf_of_envelope(path):
    env = cbor2.loads(path.read_bytes()).value
    return _leaf(cbor2.loads(cbor2.loads(env[2])[1]).value[3])


def _hss_release_dir(tmp_path, runs):
    """An HSS-LMS key (32 signatures) and one release description per run, each another manifest."""
    keys.write_private(keys.generate('hss-lms', hss_levels=1, lms_height=5), str(tmp_path / 'h.key'))
    (tmp_path / 'a.bin').write_bytes(PLAIN)
    for i in range(runs):
        (tmp_path / f'r{i}.json').write_text(json.dumps({
            'sequence_number': i + 1, 'vendor': 'example.com', 'class': 'race',
            'components': [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}], 'signing': {'keys': ['h.key']}}))


def test_parallel_creates_never_share_an_hss_one_time_key(tmp_path):
    """Review finding: 4 create runs at once with one key all signed with leaf q=0, which gives the
    HSS-LMS private key away. The runs now take turns on a file lock."""
    import subprocess
    import sys
    from conftest import TOOLS
    runs = 6
    _hss_release_dir(tmp_path, runs)
    procs = [subprocess.Popen([sys.executable, os.path.join(TOOLS, 'esp_suit.py'), 'create', f'r{i}.json'],
                              cwd=tmp_path, stdout=subprocess.PIPE, stderr=subprocess.PIPE) for i in range(runs)]
    for p in procs:
        _, err = p.communicate(timeout=120)
        assert p.returncode == 0, err.decode()
    leaves = [_leaf_of_envelope(tmp_path / f'r{i}.suit') for i in range(runs)]
    assert sorted(leaves) == list(range(runs)), f'one-time keys reused: {leaves}'
    assert keys.load_any(str(tmp_path / 'h.key')).remaining() == 32 - runs


def test_a_second_create_waits_for_the_lock(tmp_path):
    """While one process holds the key's lock, create cannot sign."""
    import subprocess
    import sys
    import time
    from conftest import TOOLS
    _hss_release_dir(tmp_path, 1)
    with keys._locked(str(tmp_path / 'h.key')):
        p = subprocess.Popen([sys.executable, os.path.join(TOOLS, 'esp_suit.py'), 'create', 'r0.json'],
                             cwd=tmp_path, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        time.sleep(3)
        assert p.poll() is None, 'create signed while another process held the lock'
        assert not (tmp_path / 'r0.suit').exists()
    _, err = p.communicate(timeout=60)
    assert p.returncode == 0, err.decode()


def test_a_stale_hss_key_in_memory_signs_from_the_file(tmp_path):
    """Two copies loaded from one file, as two processes would hold them: the second does not
    reuse the leaf the first one used, because every signature reads the state again."""
    path = str(tmp_path / 'h.key')
    keys.write_private(keys.generate('hss-lms', hss_levels=1, lms_height=5), path)
    first, second = keys.load_any(path), keys.load_any(path)
    leaves = [_leaf(first.sign(b'one')), _leaf(second.sign(b'two')), _leaf(first.sign(b'three'))]
    assert leaves == [0, 1, 2]
    assert keys.load_any(path).remaining() == 32 - 3


def test_hss_state_is_private_and_leaves_no_temporary_file(tmp_path):
    path = tmp_path / 'h.key'
    keys.write_private(keys.generate('hss-lms', hss_levels=1, lms_height=5), str(path))
    os.chmod(path, 0o644)
    keys.load_any(str(path)).sign(b'm')
    assert stat.S_IMODE(os.stat(path).st_mode) == 0o600
    assert sorted(p.name for p in tmp_path.iterdir()) == ['h.key', 'h.key.lock']


def test_hss_save_flushes_the_file_then_the_directory(tmp_path, monkeypatch):
    """The rename only lasts a power loss once its directory entry is on disk: the file is flushed
    before os.replace, and the directory after it, all before sign returns."""
    path = str(tmp_path / 'h.key')
    keys.write_private(keys.generate('hss-lms', hss_levels=1, lms_height=5), path)
    k = keys.load_any(path)
    events = []
    real_fsync, real_replace = os.fsync, os.replace

    def fsync(fd):
        events.append('fsync dir' if stat.S_ISDIR(os.fstat(fd).st_mode) else 'fsync file')
        real_fsync(fd)

    def replace(a, b):
        events.append('replace')
        real_replace(a, b)

    monkeypatch.setattr(os, 'fsync', fsync)
    monkeypatch.setattr(os, 'replace', replace)
    k.sign(b'm')
    assert events == ['fsync file', 'replace', 'fsync dir']


def test_a_replaced_hss_key_file_is_not_signed_with(tmp_path):
    path = str(tmp_path / 'h.key')
    keys.write_private(keys.generate('hss-lms', hss_levels=1, lms_height=5), path)
    k = keys.load_any(path)
    keys.write_private(keys.generate('hss-lms', hss_levels=1, lms_height=5), path)
    with pytest.raises(keys.KeyFileError, match='another HSS-LMS key'):
        k.sign(b'm')


def test_a_refused_create_does_not_use_up_an_hss_signature(tmp_path):
    """Checks that can refuse a release run before it is signed, so no one-time key is wasted."""
    _hss_release_dir(tmp_path, 1)
    (tmp_path / 'b.bin').write_bytes(b'other')
    spec = json.loads((tmp_path / 'r0.json').read_text())
    spec['components'].append({'id': ['b'], 'file': 'b.bin', 'uri': 'a.bin'})      # a.bin twice
    (tmp_path / 'r0.json').write_text(json.dumps(spec))
    before = (tmp_path / 'h.key').read_bytes()
    r = run_cli('create', 'r0.json', cwd=tmp_path)
    assert r.returncode == 2 and 'with different contents' in r.stderr
    assert (tmp_path / 'h.key').read_bytes() == before
    assert not (tmp_path / 'r0.suit').exists()


def test_an_hss_key_in_memory_only_refuses_to_sign():
    with pytest.raises(keys.KeyFileError, match='from a file'):
        keys.HssKey.generate(levels=1, lms_height=5).sign(b'm')


# ---------- key files ----------

@pytest.mark.parametrize('kind, size', [('hmac', 32), ('aes128kw', 16), ('aes256kw', 32)])
def test_a_secret_key_is_private(tmp_path, kind, size):
    """Shared secrets are armoured, so no anchor can pass for one."""
    r = run_cli('keygen', 'k', '--type', kind, cwd=tmp_path)
    assert r.returncode == 0, r.stderr
    assert len(keys.load_any(str(tmp_path / 'k'))) == size
    assert stat.S_IMODE(os.stat(tmp_path / 'k').st_mode) == 0o600
    assert run_cli('keygen', 'k2', '--type', kind, '--anchor', 'a', cwd=tmp_path).returncode == 2


@pytest.mark.parametrize('kind, size', [('p256', 65), ('ed25519', 32), ('x25519', 32), ('hss-lms', 60)])
def test_a_public_key_has_an_anchor(tmp_path, kind, size):
    r = run_cli('keygen', 'k', '--type', kind, '--lms-height', '5', '--anchor', 'a', cwd=tmp_path)
    assert r.returncode == 0, r.stderr
    assert len((tmp_path / 'a').read_bytes()) == size
    assert stat.S_IMODE(os.stat(tmp_path / 'k').st_mode) == 0o600


def test_an_x25519_device_key_has_a_scalar_to_embed(tmp_path):
    r = run_cli('keygen', 'd.pem', '--type', 'x25519', '--scalar', 'd.bin', cwd=tmp_path)
    assert r.returncode == 0, r.stderr
    raw = (tmp_path / 'd.bin').read_bytes()
    assert x25519.X25519PrivateKey.from_private_bytes(raw).public_key().public_bytes_raw() == \
        keys.load_any(str(tmp_path / 'd.pem')).public_key().public_bytes_raw()


def test_an_ed25519_signing_key_has_no_scalar(tmp_path):
    assert run_cli('keygen', 'e.pem', '--type', 'ed25519', '--scalar', 's', cwd=tmp_path).returncode == 2


def test_a_public_key_cannot_sign(tmp_path):
    k = ed25519.Ed25519PrivateKey.generate()
    from cryptography.hazmat.primitives import serialization
    (tmp_path / 'pub.pem').write_bytes(k.public_key().public_bytes(serialization.Encoding.PEM,
                                                                   serialization.PublicFormat.SubjectPublicKeyInfo))
    with pytest.raises(keys.KeyFileError, match='a signing key is a private'):
        release._signer(str(tmp_path / 'pub.pem'), None, None)


def test_an_unencrypted_release_names_no_single_profile(tmp_path):
    """Two profiles share each signature algorithm, so without encryption none is named."""
    build_profile(tmp_path, 'suit-sha256-esp256-ecdh-a128gcm')
    spec = json.loads((tmp_path / 'release.json').read_text())
    del spec['encryption']
    # naming the profile anyway is refused: the envelope would fit none (it used to give profile null)
    (tmp_path / 'release.json').write_text(json.dumps(spec))
    with pytest.raises(release.ReleaseError, match='encrypts payloads, and nothing in this release is encrypted'):
        release.load(str(tmp_path / 'release.json'))
    del spec['profile']
    (tmp_path / 'release.json').write_text(json.dumps(spec))
    info = release.build(release.load(str(tmp_path / 'release.json'))).info
    assert info['profile'] is None
    assert info['profile_text'].startswith('none named: unencrypted, ESP256')
    assert 'suit-sha256-esp256-ecdh-a128ctr and suit-sha256-esp256-ecdh-a128gcm' in info['profile_text']


def test_an_hss_key_through_a_symlink_locks_and_saves_its_target(tmp_path):
    """Loaded through a link, the key took the link's lock file and its save replaced the link, so a
    process using the target could sign with the same one-time key."""
    target = tmp_path / 'h.key'
    keys.write_private(keys.generate('hss-lms', hss_levels=1, lms_height=5), str(target))
    os.symlink(target, tmp_path / 'link.key')
    via_link, direct = keys.load_any(str(tmp_path / 'link.key')), keys.load_any(str(target))
    assert via_link.path == direct.path == os.path.realpath(target)
    assert [_leaf(via_link.sign(b'one')), _leaf(direct.sign(b'two'))] == [0, 1]
    assert os.path.islink(tmp_path / 'link.key')
    assert not (tmp_path / 'link.key.lock').exists()


def test_an_hss_key_file_with_another_hard_link_does_not_sign(tmp_path):
    path = tmp_path / 'h.key'
    keys.write_private(keys.generate('hss-lms', hss_levels=1, lms_height=5), str(path))
    os.link(path, tmp_path / 'other.key')
    with pytest.raises(keys.KeyFileError, match='another hard link'):
        keys.load_any(str(path)).sign(b'm')
