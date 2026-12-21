# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Encrypted payloads: the wire format, the round trip, the fetch-then-copy layout, and the refusals."""
import hashlib

import pytest
from cryptography.hazmat.primitives.asymmetric import ec

from esp_suit_tool import codes, keys, release
from esp_suit_tool.cbor import Tag, dumps, loads
from esp_suit_tool.encrypt import EncryptError, decrypt_payload, encrypt_payload
from esp_suit_tool.envelope import Signer, authentication, envelope
from esp_suit_tool.verify import verify

# draft-ietf-suit-firmware-encryption section 6.2.1
VECTOR_KEY = bytes.fromhex('261DE6165070FB8951EC5D7B92A065FE')
VECTOR_IV = bytes.fromhex('DAE613B2E0DC55F4322BE38BDBA9DC68')
VECTOR_PLAIN = b'This is a real firmware image.'
VECTOR_CIPHER = bytes.fromhex('2BB8DB522AE978246CC775C3B0241BD4B0333FFDD2DB70C7EE7A4966E3B7')

PLAIN = bytes(range(256)) * 8


@pytest.fixture
def device():
    return keys.generate()


def test_aes_ctr_matches_the_draft_test_vector(device):
    out = encrypt_payload(VECTOR_PLAIN, device.public_key(), codes.A128CTR,
                          cek=VECTOR_KEY, iv=VECTOR_IV)
    assert out.ciphertext == VECTOR_CIPHER


# draft-ietf-suit-firmware-encryption-26 section 6.1: the AES-KW examples. The key encryption key
# is the COSE_Key {kty: Symmetric, k: 'aaaaaaaaaaaaaaaa', kid: 'kid-1'}, the content keys are the
# ones sections 6.1.1 and 6.2.1 give. AES-KW is deterministic, so the output is fixed.
KW_KEK = keys.KwSecret(b'aaaaaaaaaaaaaaaa')          # the draft's key wrap key, as keygen gives it
GCM_KEY = bytes.fromhex('15F785B5C931414411B4B71373A9C0F7')
GCM_IV = bytes.fromhex('F14AAB9D81D51F7AD943FE87')
GCM_INFO_6_1_2 = bytes.fromhex('D8608443A10101A1054CF14AAB9D81D51F7AD943FE87F6818340A2012204456B69642D31'
                               '581875603FFC9518D794713C8CA8A115A7FB32565A6D59534D62')
GCM_CIPHER_6_1_2 = bytes.fromhex('758C4B7BBAE2C4C1D462423E0F0DC3164FFA7B85BB94D4BD6D7ED26AB32FEB06'
                                 '3385D4D3465927EC82CB5E198A59')
CTR_WRAPPED_6_2_2 = bytes.fromhex('CE34035CE5C2E2666E46D4C131FC561DD190A6D26CFA1990')


def test_aes_kw_gcm_matches_draft_section_6_1_2_byte_for_byte():
    out = encrypt_payload(VECTOR_PLAIN, KW_KEK, codes.A128GCM, kid='kid-1', iv=GCM_IV, cek=GCM_KEY)
    assert out.info == GCM_INFO_6_1_2
    assert out.ciphertext == GCM_CIPHER_6_1_2
    assert decrypt_payload(GCM_CIPHER_6_1_2, GCM_INFO_6_1_2, KW_KEK) == VECTOR_PLAIN


def test_aes_kw_ctr_matches_draft_section_6_2_2():
    """Figure 12, written out with cbor2: protected h'', {alg: A128CTR, iv}, nil, one AES-KW recipient."""
    import cbor2
    want = cbor2.dumps(cbor2.CBORTag(96, [b'', {1: -65534, 5: VECTOR_IV}, None,
                                          [[b'', {1: -3, 4: b'kid-1'}, CTR_WRAPPED_6_2_2]]]))
    out = encrypt_payload(VECTOR_PLAIN, KW_KEK, codes.A128CTR, kid='kid-1', iv=VECTOR_IV, cek=VECTOR_KEY)
    assert out.info == want
    assert len(out.info.hex()) == 134, 'the length of the hex the draft prints'
    assert out.ciphertext == VECTOR_CIPHER
    assert decrypt_payload(VECTOR_CIPHER, want, KW_KEK) == VECTOR_PLAIN


def test_encryption_info_shape(device):
    out = encrypt_payload(PLAIN, device.public_key(), codes.A128GCM)
    top = loads(out.info)
    assert isinstance(top, Tag) and top.tag == codes.COSE_ENCRYPT_TAG
    protected, unprotected, ciphertext, recipients = top.value
    assert loads(protected)[codes.HDR_ALG] == codes.A128GCM
    assert len(unprotected[codes.HDR_IV]) == 12
    assert ciphertext is None, 'the ciphertext is detached'
    assert len(recipients) == 1
    rp, ru, wrapped = recipients[0]
    assert loads(rp)[codes.HDR_ALG] == codes.ECDH_ES_A128KW
    ek = ru[codes.HDR_EPHEMERAL_KEY]
    assert ek[codes.KEY_KTY] == codes.KTY_EC2 and ek[codes.KEY_CRV] == codes.CRV_P256
    assert len(ek[codes.KEY_X]) == 32 and len(ek[codes.KEY_Y]) == 32
    assert len(wrapped) == 24, 'a wrapped 16-byte key is 24 bytes'


def test_aes_ctr_protected_header_is_zero_length(device):
    out = encrypt_payload(PLAIN, device.public_key(), codes.A128CTR)
    protected, unprotected, _, _ = loads(out.info).value
    assert protected == b'', 'draft section 6 requires it'
    assert unprotected[codes.HDR_ALG] == codes.A128CTR
    assert len(unprotected[codes.HDR_IV]) == 16


@pytest.mark.parametrize('alg', [codes.A128GCM, codes.A256GCM, codes.A128CTR, codes.A256CTR])
def test_round_trip(device, alg):
    out = encrypt_payload(PLAIN, device.public_key(), alg)
    assert out.ciphertext != PLAIN
    assert decrypt_payload(out.ciphertext, out.info, device) == PLAIN


@pytest.mark.parametrize('alg', [codes.A128GCM, codes.A128CTR])
def test_every_release_uses_a_fresh_content_key(device, alg):
    a = encrypt_payload(PLAIN, device.public_key(), alg)
    b = encrypt_payload(PLAIN, device.public_key(), alg)
    assert a.cek != b.cek
    assert a.ciphertext != b.ciphertext


def test_an_aead_appends_its_tag(device):
    out = encrypt_payload(PLAIN, device.public_key(), codes.A128GCM)
    assert len(out.ciphertext) == len(PLAIN) + codes.GCM_TAG_BYTES


def test_aes_ctr_keeps_the_length(device):
    out = encrypt_payload(PLAIN, device.public_key(), codes.A128CTR)
    assert len(out.ciphertext) == len(PLAIN)


def test_another_device_cannot_unwrap(device):
    out = encrypt_payload(PLAIN, device.public_key(), codes.A128GCM)
    with pytest.raises(EncryptError, match='another device'):
        decrypt_payload(out.ciphertext, out.info, keys.generate())


def test_a_changed_byte_fails_the_tag(device):
    out = encrypt_payload(PLAIN, device.public_key(), codes.A128GCM)
    bad = bytearray(out.ciphertext)
    bad[0] ^= 0x01
    with pytest.raises(EncryptError, match='tag'):
        decrypt_payload(bytes(bad), out.info, device)


def test_a_fixed_ephemeral_key_is_reproducible(device):
    fixed = ec.derive_private_key(0x0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A,
                                  ec.SECP256R1())
    a = encrypt_payload(PLAIN, device.public_key(), codes.A128GCM, cek=VECTOR_KEY,
                        iv=bytes(12), ephemeral=fixed)
    b = encrypt_payload(PLAIN, device.public_key(), codes.A128GCM, cek=VECTOR_KEY,
                        iv=bytes(12), ephemeral=fixed)
    assert a.info == b.info and a.ciphertext == b.ciphertext


def _release(tmp_path, device, content='A128GCM'):
    sign = keys.generate()
    keys.write_private(sign, str(tmp_path / 'sign.pem'))
    (tmp_path / 'device_pub.bin').write_bytes(keys.anchor(device.public_key()))
    (tmp_path / 'fw.bin').write_bytes(PLAIN)
    spec = {
        'sequence_number': 7,
        'vendor': 'example.com',
        'class': 'my-board-rev2',
        'components': [{'id': ['esp32c5', 'app'], 'file': 'fw.bin', 'uri': '#fw'}],
        'encryption': {'recipient': 'device_pub.bin', 'content': content},
        'signing': {'keys': ['sign.pem']},
    }
    r = release.from_spec(spec, str(tmp_path))
    return sign, release.build(r)


def test_a_release_carries_the_encryption_info(tmp_path, device):
    _, built = _release(tmp_path, device)
    comp = built.info['components'][0]
    assert comp['encrypted'] is True
    assert comp['size'] == len(PLAIN), 'the size covers the image, like the digest'
    assert comp['fetched_size'] == len(PLAIN) + codes.GCM_TAG_BYTES


def test_verify_checks_an_encrypted_payload_with_the_device_key(tmp_path, device):
    sign, built = _release(tmp_path, device)
    report = verify(built.envelope, [sign.public_key()], recipient_private=device)
    assert report.ok and not report.failed()
    assert any('after decryption' in c.detail for c in report.checks)


def test_verify_without_the_device_key_says_so(tmp_path, device):
    sign, built = _release(tmp_path, device)
    report = verify(built.envelope, [sign.public_key()])
    assert report.ok
    assert any('--recipient-key' in c.detail for c in report.checks)


def test_verify_refuses_an_encrypted_payload_with_the_wrong_key(tmp_path, device):
    sign, built = _release(tmp_path, device)
    report = verify(built.envelope, [sign.public_key()], recipient_private=keys.generate())
    assert not report.ok


def test_a_release_without_an_encryption_block_stays_in_the_clear(tmp_path, device):
    sign = keys.generate()
    keys.write_private(sign, str(tmp_path / 'sign.pem'))
    (tmp_path / 'fw.bin').write_bytes(PLAIN)
    spec = {
        'sequence_number': 7, 'vendor': 'example.com', 'class': 'my-board-rev2',
        'components': [{'id': ['esp32c5', 'app'], 'file': 'fw.bin', 'uri': '#fw'}],
        'signing': {'keys': ['sign.pem']},
    }
    built = release.build(release.from_spec(spec, str(tmp_path)))
    assert built.info['components'][0]['encrypted'] is False
    assert verify(built.envelope, [sign.public_key()]).ok


def test_an_unknown_content_algorithm_is_refused(tmp_path, device):
    (tmp_path / 'device_pub.bin').write_bytes(keys.anchor(device.public_key()))
    (tmp_path / 'fw.bin').write_bytes(PLAIN)
    sign = keys.generate()
    keys.write_private(sign, str(tmp_path / 'sign.pem'))
    spec = {
        'sequence_number': 7, 'vendor': 'example.com', 'class': 'my-board-rev2',
        'components': [{'id': ['esp32c5', 'app'], 'file': 'fw.bin', 'uri': '#fw'}],
        'encryption': {'recipient': 'device_pub.bin', 'content': 'AES-CBC'},
        'signing': {'keys': ['sign.pem']},
    }
    with pytest.raises(release.ReleaseError, match='encryption.content'):
        release.from_spec(spec, str(tmp_path))


def test_an_encryption_block_without_a_recipient_is_refused(tmp_path):
    with pytest.raises(release.ReleaseError, match='recipient'):
        release.from_spec({'sequence_number': 1, 'vendor': 'example.com', 'class': 'c',
                           'components': [{'id': ['a'], 'file': 'f', 'uri': 'u'}],
                           'encryption': {'content': 'A128GCM'}}, str(tmp_path))


def test_a_salt_is_carried_in_the_protected_header(device):
    salt = bytes(range(16))
    out = encrypt_payload(PLAIN, device.public_key(), codes.A128GCM, salt=salt)
    _, _, _, recipients = loads(out.info).value
    protected = loads(recipients[0][0])
    assert protected[codes.HDR_SALT] == salt, 'a public salt travels in the protected header'
    assert decrypt_payload(out.ciphertext, out.info, device) == PLAIN


def test_a_salt_changes_the_derived_key(device):
    fixed = ec.derive_private_key(0x0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A,
                                  ec.SECP256R1())
    plain = encrypt_payload(PLAIN, device.public_key(), codes.A128GCM, cek=VECTOR_KEY,
                            iv=bytes(12), ephemeral=fixed)
    salted = encrypt_payload(PLAIN, device.public_key(), codes.A128GCM, cek=VECTOR_KEY,
                             iv=bytes(12), ephemeral=fixed, salt=bytes(16))
    assert plain.info != salted.info, 'the same content key wraps differently under a salt'
    assert decrypt_payload(salted.ciphertext, salted.info, device) == PLAIN


def test_a_salted_release_round_trips(tmp_path, device):
    sign = keys.generate()
    keys.write_private(sign, str(tmp_path / 'sign.pem'))
    (tmp_path / 'device_pub.bin').write_bytes(keys.anchor(device.public_key()))
    (tmp_path / 'fw.bin').write_bytes(PLAIN)
    spec = {
        'sequence_number': 7, 'vendor': 'example.com', 'class': 'my-board-rev2',
        'components': [{'id': ['esp32c5', 'app'], 'file': 'fw.bin', 'uri': '#fw'}],
        'encryption': {'recipient': 'device_pub.bin', 'content': 'A128GCM', 'salt': 16},
        'signing': {'keys': ['sign.pem']},
    }
    built = release.build(release.from_spec(spec, str(tmp_path)))
    report = verify(built.envelope, [sign.public_key()], recipient_private=device)
    assert report.ok and not report.failed()


def test_an_oversized_salt_is_refused(tmp_path, device):
    (tmp_path / 'device_pub.bin').write_bytes(keys.anchor(device.public_key()))
    with pytest.raises(release.ReleaseError, match='"salt" in "encryption" is between 0 and 64'):
        release.from_spec({'sequence_number': 1, 'vendor': 'example.com', 'class': 'c',
                           'components': [{'id': ['a'], 'file': 'f', 'uri': 'u'}],
                           'encryption': {'recipient': 'device_pub.bin', 'salt': 999}},
                          str(tmp_path))


# ---------- fetch, then copy: draft-ietf-suit-firmware-encryption section 4, Figures 14 and 15 ----------

IMG_A, IMG_B, IMG_C = b'A' * 700, b'B' * 900, b'C' * 300


def _encrypted(tmp_path, device, components, **extra):
    """A release of the given components, encrypted to device unless a component says otherwise."""
    sign = keys.generate()
    keys.write_private(sign, str(tmp_path / 'sign.pem'))
    (tmp_path / 'dev.bin').write_bytes(keys.anchor(device.public_key()))
    for name, data in (('a.bin', IMG_A), ('b.bin', IMG_B), ('c.bin', IMG_C)):
        (tmp_path / name).write_bytes(data)
    spec = {'sequence_number': 1, 'vendor': 'example.com', 'class': 'stage', 'components': components,
            'encryption': {'recipient': 'dev.bin', 'content': extra.pop('content', 'A128GCM')},
            'signing': {'keys': ['sign.pem']}, **extra}
    r = release.from_spec(spec, str(tmp_path))
    return sign, r, release.build(r)


def _walk(seq_bytes, index=0, out=None):
    """(component index, command, argument) for every command, try-each branches included, with
    the component index as set-component-index leaves it. Written from the manifest draft, not
    from the tool."""
    out = [] if out is None else out
    seq = loads(seq_bytes)
    for cmd, arg in zip(seq[::2], seq[1::2]):
        if cmd == codes.SET_INDEX:
            index = arg
        elif cmd == codes.TRY_EACH:
            for b in arg:
                _walk(b, index, out)
        out.append((index, cmd, arg))
    return out


def _manifest(built):
    return loads(built.manifest)


def test_no_encryption_info_is_ever_set_for_a_fetch(tmp_path, device):
    """Section 4: "the manifest processor will attempt to decrypt data during copy or write
    operations". A fetch never decrypts, so no component fetched into has encryption-info."""
    _, _, built = _encrypted(tmp_path, device, [
        {'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin', 'skip_if_installed': True},
        {'id': ['b'], 'slots': [{'file': 'b.bin', 'uri': 'b0.bin'}, {'file': 'c.bin', 'uri': '#c'}]}])
    steps = _walk(_manifest(built)[codes.MAN_INSTALL])
    fetched = {i for i, cmd, _ in steps if cmd == codes.FETCH}
    with_info = {i for i, cmd, arg in steps if cmd == codes.OVERRIDE and codes.P_ENCRYPTION_INFO in arg}
    assert fetched == {2} and with_info == {0, 1}, 'fetch into staging (2) only, decrypt into a and b'
    for i, cmd, arg in steps:
        if cmd == codes.OVERRIDE and codes.P_ENCRYPTION_INFO in arg:
            assert codes.P_URI not in arg and arg[codes.P_SOURCE] == 2


def test_the_ciphertext_is_checked_before_it_is_decrypted(tmp_path, device):
    """Section 7.2 recommends checking integrity before decryption, above all for AES-CTR: every
    fetch is followed by image-match on the ciphertext before the copy, and every copy by
    image-match on the plaintext."""
    _, r, built = _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}],
                             content='A128CTR')
    install = loads(_manifest(built)[codes.MAN_INSTALL])
    st = 1
    ciphertext = r.components[0].data
    assert install == [
        codes.SET_INDEX, st, codes.OVERRIDE, {codes.P_URI: 'a.bin', codes.P_SIZE: len(ciphertext),
                                              codes.P_DIGEST: dumps([codes.SHA256,
                                                                     hashlib.sha256(ciphertext).digest()])},
        codes.FETCH, codes.REP_FAIL, codes.COND_IMAGE_MATCH, codes.REP_ALL,
        codes.SET_INDEX, 0, codes.OVERRIDE, {codes.P_ENCRYPTION_INFO: r.components[0].encryption_info,
                                             codes.P_SOURCE: st},
        codes.COPY, codes.REP_FAIL, codes.COND_IMAGE_MATCH, codes.REP_ALL]


def test_validate_leaves_the_staging_component_out(tmp_path, device):
    """The staging component holds nothing once installed, so a boot-time image-match on it would
    fail. It is not the device's image either, so vendor and class are checked on the real
    components only, as in Appendix B. Every check sets one index at a time: an index list is
    valid, but libcsuit refuses it (review finding)."""
    _, _, one = _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}])
    assert loads(_manifest(one)[codes.MAN_VALIDATE]) == [codes.SET_INDEX, 0, codes.COND_IMAGE_MATCH, codes.REP_ALL]
    _, _, two = _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'},
                                              {'id': ['b'], 'file': 'b.bin', 'uri': 'b.bin'}])
    assert loads(_manifest(two)[codes.MAN_VALIDATE]) == [codes.SET_INDEX, 0, codes.COND_IMAGE_MATCH, codes.REP_ALL,
                                                         codes.SET_INDEX, 1, codes.COND_IMAGE_MATCH, codes.REP_ALL]
    common = loads(_manifest(two)[codes.MAN_COMMON])
    shared = loads(common[codes.COMMON_SHARED])
    assert common[codes.COMMON_COMPONENTS][-1] == [b'staging']
    checks = [codes.COND_VENDOR, codes.REP_ALL, codes.COND_CLASS, codes.REP_ALL]
    assert shared[-12:] == [codes.SET_INDEX, 0, *checks, codes.SET_INDEX, 1, *checks]
    assert all(i != 2 for i, cmd, _ in _walk(common[codes.COMMON_SHARED])), 'the staging component is left out'


def test_one_staging_component_serves_every_encrypted_payload(tmp_path, device):
    """Two encrypted components and an A/B pair share the staging component; each fetch carries its
    own URI, ciphertext digest and size, and verify checks each payload against its own."""
    sign, r, built = _encrypted(tmp_path, device, [
        {'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'},
        {'id': ['b'], 'file': 'b.bin', 'uri': 'b.bin'},
        {'id': ['c'], 'slots': [{'file': 'c.bin', 'uri': 'c0.bin'}, {'file': 'a.bin', 'uri': 'c1.bin'}]}])
    hosted = {'a.bin': r.components[0].data, 'b.bin': r.components[1].data,
              'c0.bin': r.components[2].slots[0].data, 'c1.bin': r.components[2].slots[1].data}
    report = verify(built.envelope, [sign.public_key()], hosted, recipient_private=device)
    assert report.ok, str(report)
    names = {c.name for c in report.checks if c.ok}
    for uri in hosted:
        assert f'payload "{uri}"' in names and f'payload "{uri}" decrypted' in names
    assert report.fetches == ['a.bin', 'b.bin', 'c0.bin', 'c1.bin']
    swapped = dict(hosted, **{'a.bin': hosted['b.bin'], 'b.bin': hosted['a.bin']})
    bad = verify(built.envelope, [sign.public_key()], swapped, recipient_private=device)
    assert {c.name for c in bad.failed()} == {'payload "a.bin"', 'payload "b.bin"'}


def test_a_changed_ciphertext_fails_before_decryption_even_without_the_device_key(tmp_path, device):
    sign, r, built = _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}],
                                content='A128CTR')
    data = bytearray(r.components[0].data)
    data[5] ^= 0x80                                 # CTR: the plaintext would change, silently
    for recipient in (None, device):
        report = verify(built.envelope, [sign.public_key()], {'a.bin': bytes(data)}, recipient_private=recipient)
        assert [c.name for c in report.failed()] == ['payload "a.bin"']
        assert not any(c.name.endswith('decrypted') for c in report.checks), 'never decrypted'


def test_verify_without_the_device_key_checks_the_ciphertext_and_skips_the_plaintext(tmp_path, device):
    sign, r, built = _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}])
    report = verify(built.envelope, [sign.public_key()], {'a.bin': r.components[0].data})
    assert report.ok
    by_name = {c.name: c for c in report.checks}
    assert by_name['payload "a.bin"'].ok is True
    decrypted = by_name['payload "a.bin" decrypted']
    assert decrypted.ok is None and '--recipient-key' in decrypted.detail


def test_the_staging_identifier_can_be_named(tmp_path, device):
    _, _, built = _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}],
                             staging=['esp32c5', {'hex': '00ff'}])
    common = loads(_manifest(built)[codes.MAN_COMMON])
    assert common[codes.COMMON_COMPONENTS] == [[b'a'], [b'esp32c5', b'\x00\xff']]
    assert built.info['staging'] == ['esp32c5', '\x00�']


@pytest.mark.parametrize('staging, reason', [
    (['a'], 'also the identifier of a component'),
    ([], 'non-empty list'),
    ('staging', 'non-empty list'),
    ([5], 'identifier part is text'),
])
def test_a_bad_staging_identifier_is_refused(tmp_path, device, staging, reason):
    with pytest.raises(release.ReleaseError, match=reason):
        _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}], staging=staging)


def test_staging_without_encryption_is_refused(tmp_path, device):
    with pytest.raises(release.ReleaseError, match='nothing is encrypted'):
        _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin', 'encrypt': False}],
                   staging=['staging'])


def test_an_unencrypted_component_beside_an_encrypted_one_is_fetched_directly(tmp_path, device):
    sign, r, built = _encrypted(tmp_path, device, [
        {'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'},
        {'id': ['b'], 'file': 'b.bin', 'uri': 'b.bin', 'encrypt': False}])
    steps = _walk(_manifest(built)[codes.MAN_INSTALL])
    assert [i for i, cmd, _ in steps if cmd == codes.FETCH] == [2, 1]
    assert [i for i, cmd, _ in steps if cmd == codes.COPY] == [0]
    report = verify(built.envelope, [sign.public_key()], {'a.bin': r.components[0].data, 'b.bin': IMG_B},
                    recipient_private=device)
    assert report.ok, str(report)


def test_skip_if_installed_checks_the_component_before_fetching(tmp_path, device):
    _, _, built = _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin',
                                                 'skip_if_installed': True}])
    install = loads(_manifest(built)[codes.MAN_INSTALL])
    assert install[:3] == [codes.SET_INDEX, 0, codes.TRY_EACH]
    first, second = (loads(b) for b in install[3])
    assert first == [codes.COND_IMAGE_MATCH, codes.REP_ALL]
    assert second[:2] == [codes.SET_INDEX, 1] and codes.COPY in second[::2]


def test_an_encrypted_slot_branch_does_the_whole_install(tmp_path, device):
    """Each A/B branch selects its slot, then fetches, checks, copies and checks, so the end state
    never depends on the component index surviving the end of a try-each branch."""
    _, r, built = _encrypted(tmp_path, device, [
        {'id': ['a'], 'slots': [{'file': 'a.bin', 'uri': 'a0.bin'}, {'file': 'b.bin', 'uri': 'a1.bin'}]}])
    install = loads(_manifest(built)[codes.MAN_INSTALL])
    assert install[:3] == [codes.SET_INDEX, 0, codes.TRY_EACH] and len(install) == 4
    for n, b in enumerate(install[3]):
        branch = loads(b)
        assert branch[:4] == [codes.OVERRIDE, {codes.P_SLOT: n}, codes.COND_SLOT, release.SLOT_POLICY]
        assert branch[4:6] == [codes.SET_INDEX, 1] and branch[-4:-2] == [codes.COPY, codes.REP_FAIL]
        assert branch[-2:] == [codes.COND_IMAGE_MATCH, codes.REP_ALL]
        assert branch[7][codes.P_URI] == f'a{n}.bin'


def test_info_lists_the_ciphertext_digest_for_the_server(tmp_path, device):
    _, r, built = _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}])
    comp = built.info['components'][0]
    assert comp['fetched_sha256'] == hashlib.sha256(r.components[0].data).hexdigest()
    assert comp['sha256'] == hashlib.sha256(IMG_A).hexdigest()
    assert built.info['staging'] == ['staging']


def test_verify_refuses_decryption_on_fetch(tmp_path, device):
    """An envelope that sets encryption-info for the fetch, the layout this tool wrote before,
    fails: a draft-conforming device stores that ciphertext and its image-match fails."""
    sign, r, built = _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'}])
    c = r.components[0]
    man = _manifest(built)
    man[codes.MAN_INSTALL] = dumps([codes.OVERRIDE, {codes.P_URI: 'a.bin', codes.P_ENCRYPTION_INFO: c.encryption_info},
                                    codes.FETCH, codes.REP_FAIL, codes.COND_IMAGE_MATCH, codes.REP_ALL])
    man_bytes = dumps(man)
    env = envelope(authentication(man_bytes, [Signer(sign)]), man_bytes)
    report = verify(env, [sign.public_key()], {'a.bin': c.data}, recipient_private=device)
    assert not report.ok
    assert any('decrypts on copy or write only' in f.detail for f in report.failed())


def test_fetch_arguments_never_carry_over_to_the_next_staged_fetch(tmp_path, device):
    """Every encrypted payload is fetched into the one staging component, and override-parameters
    never removes a parameter: b.bin went out with the Range of a.bin (review finding). Now each
    staged fetch sets its own fetch-arguments, empty when it has none, and verify sees that."""
    _, _, built = _encrypted(tmp_path, device, [
        {'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin', 'fetch_args': 'Range: bytes=0-'},
        {'id': ['b'], 'file': 'b.bin', 'uri': 'b.bin'}])
    staged = [arg for i, cmd, arg in _walk(_manifest(built)[codes.MAN_INSTALL])
              if i == 2 and cmd == codes.OVERRIDE]
    assert [p[codes.P_URI] for p in staged] == ['a.bin', 'b.bin']
    assert [p[codes.P_FETCH_ARGS] for p in staged] == [b'Range: bytes=0-', b'']
    # with no fetch-arguments anywhere, none are set
    _, _, plain = _encrypted(tmp_path, device, [{'id': ['a'], 'file': 'a.bin', 'uri': 'a.bin'},
                                                {'id': ['b'], 'file': 'b.bin', 'uri': 'b.bin'}])
    assert all(codes.P_FETCH_ARGS not in arg for _, cmd, arg in _walk(_manifest(plain)[codes.MAN_INSTALL])
               if cmd == codes.OVERRIDE)


def test_a_payload_without_image_size_is_checked_by_its_digest(tmp_path, device, monkeypatch):
    """image-size is optional, but the integrated and the decrypted payload checks demanded it."""
    keep = release._image_params
    monkeypatch.setattr(release, '_image_params', lambda c: {k: v for k, v in keep(c).items() if k != codes.P_SIZE})
    sign, built = _release(tmp_path, device)
    report = verify(built.envelope, [sign.public_key()], recipient_private=device)
    assert report.ok, report
    assert any('after decryption' in c.detail for c in report.checks)


def test_verify_never_takes_raw_bytes_for_a_key_wrap_key():
    """A raw 16- or 32-byte value, which may be a public anchor, was taken as the AES-KW key."""
    from esp_suit_tool.encrypt import EncryptError
    with pytest.raises(EncryptError, match='the secret file keygen writes'):
        decrypt_payload(GCM_CIPHER_6_1_2, GCM_INFO_6_1_2, bytes(KW_KEK))


def test_encrypt_never_takes_raw_bytes_for_a_key_wrap_key():
    """encrypt_payload took any bytes as the AES-KW key, a public 32-byte anchor included."""
    from esp_suit_tool.encrypt import EncryptError
    with pytest.raises(EncryptError, match='KwSecret'):
        encrypt_payload(VECTOR_PLAIN, bytes(32), codes.A128CTR, kw_alg=codes.A256KW)
