# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Encrypted payloads, draft-ietf-suit-firmware-encryption.

The manifest carries suit-parameter-encryption-info (19), a bstr holding SUIT_Encryption_Info,
which is #6.96(COSE_Encrypt) with a detached ciphertext. The ciphertext is the resource the device
fetches, by URI or from the envelope.

Every content and key exchange of the draft-ietf-suit-mti profiles is produced here:

  content   AES-CTR (no tag, integrity from the image digest), AES-GCM, ChaCha20/Poly1305
            (16-byte tag appended to the ciphertext)
  recipient ECDH-ES + AES-KW on P-256, P-384 (esp-suit's own profiles only) or X25519: an
            ephemeral key agrees a secret with the
            device's static public key, HKDF-SHA256 turns it into a key encryption key, and
            AES-KW wraps the content key with it (RFC 9053 section 6.3);
            or AES-KW alone, with a key encryption key the device already shares (6.2.1)

The content encryption key is fresh for every release.

A fetch never decrypts. Section 4 of the encryption draft decrypts "during copy or write
operations" only, and its Figures 14 and 15 fetch the ciphertext into one component and then copy
it, decrypting, into another. The release builder does both checks those figures show
(release._staged):

  staging component  image digest and size of the CIPHERTEXT, checked right after the fetch,
                     before anything is decrypted (Figure 15; section 7.2 recommends checking
                     integrity before decryption, above all for AES-CTR, which has no tag)
  target component   image digest and size of the PLAINTEXT, which is what the copy writes and
                     what image-match reads back afterwards (Figure 14)

The ciphertext is longer than the plaintext by the 16-byte tag for AES-GCM and
ChaCha20/Poly1305.
"""
from __future__ import annotations

import os
from dataclasses import dataclass

from cryptography.exceptions import InvalidTag
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec, x25519
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.ciphers.aead import AESGCM, ChaCha20Poly1305
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives.keywrap import InvalidUnwrap, aes_key_unwrap, aes_key_wrap

from . import codes, keys
from .cbor import DecodeError, Tag, dumps, loads


class EncryptError(Exception):
    pass


@dataclass
class Encrypted:
    ciphertext: bytes            # what the device fetches, tag included for an AEAD
    info: bytes                  # SUIT_Encryption_Info, the value of parameter 19
    cek: bytes                   # kept for tests and for the release summary, never published


def _header_salt(protected, unprotected):
    """The "salt" header parameter, RFC 9053 label -20, from either header bucket."""
    for head in (protected, unprotected):
        if head and codes.HDR_SALT in head:
            return head[codes.HDR_SALT]
    return None


def _kdf_context(kw_alg, protected):
    """COSE_KDF_Context of RFC 9053 section 5.2, with the values draft section 5.2.4 fixes.

    AlgorithmID is the key wrap algorithm, keyDataLength matches it, protected is the serialized
    recipient header, and SuppPubInfo.other is the constant string. Both party identities are
    left empty, which the draft states explicitly.
    """
    key_bits = codes.KEY_BYTES[kw_alg] * 8
    party = [None, None, None]
    return dumps([kw_alg, party, party, [key_bits, protected, codes.KDF_OTHER]])


def _cose_key(public):
    """The COSE_Key of an ephemeral public key: EC2 on P-256 or P-384, or OKP on X25519."""
    raw = keys.anchor(public)
    if isinstance(public, x25519.X25519PublicKey):
        return {codes.KEY_KTY: codes.KTY_OKP, codes.KEY_CRV: codes.CRV_X25519, codes.KEY_X: raw}
    n = (len(raw) - 1) // 2             # 32 bytes a coordinate on P-256, 48 on P-384
    return {codes.KEY_KTY: codes.KTY_EC2, codes.KEY_CRV: codes.CRV_P256 if n == 32 else codes.CRV_P384,
            codes.KEY_X: raw[1:1 + n], codes.KEY_Y: raw[1 + n:]}


# ECDH-ES curves: COSE curve id -> (curve, name, private key from a loaded key or a scalar)
_EC_CURVES = {codes.CRV_P256: (ec.SECP256R1, 'P-256', keys.as_p256_private),
              codes.CRV_P384: (ec.SECP384R1, 'P-384', keys.as_p384_private)}


def _aead(alg, cek):
    return ChaCha20Poly1305(cek) if alg == codes.CHACHA20_POLY1305 else AESGCM(cek)


def esdh_recipient(recipient_public, cek, kw_alg=codes.A128KW, kid=None, ephemeral=None, salt=None):
    """One COSE_recipient that wraps cek for the holder of recipient_public.

    Returns the recipient array. The ephemeral key is generated here and discarded, so every
    release agrees a different key encryption key even for the same device. A caller may pass
    one in, which only test vectors should do: a fixed ephemeral key makes the output
    reproducible and gives away nothing, because the content key is fresh anyway.
    """
    if kw_alg not in codes.ESDH_FOR_KW:
        raise EncryptError(f'{kw_alg} is not a supported key wrap algorithm')
    if isinstance(recipient_public, x25519.X25519PublicKey):
        ephemeral = ephemeral or x25519.X25519PrivateKey.generate()
        shared = ephemeral.exchange(recipient_public)
    elif isinstance(recipient_public, ec.EllipticCurvePublicKey):
        if not isinstance(recipient_public.curve, (ec.SECP256R1, ec.SECP384R1)):
            raise EncryptError(f'ECDH-ES here is on P-256 or P-384, and the device key is on '
                               f'{recipient_public.curve.name}')
        ephemeral = ephemeral or ec.generate_private_key(type(recipient_public.curve)())
        if not isinstance(ephemeral.curve, type(recipient_public.curve)):
            raise EncryptError('the ephemeral key is not on the curve of the device key')
        shared = ephemeral.exchange(ec.ECDH(), recipient_public)
    else:
        raise EncryptError('ECDH-ES takes the device public key, P-256, P-384 or X25519')
    head = {codes.HDR_ALG: codes.ESDH_FOR_KW[kw_alg]}
    if salt is not None:
        head[codes.HDR_SALT] = salt          # public, so it travels in the protected header
    protected = dumps(head)
    kek = HKDF(algorithm=hashes.SHA256(), length=codes.KEY_BYTES[kw_alg], salt=salt,
               info=_kdf_context(kw_alg, protected)).derive(shared)
    unprotected = {codes.HDR_EPHEMERAL_KEY: _cose_key(ephemeral.public_key())}
    if kid is not None:
        unprotected[codes.HDR_KID] = kid if isinstance(kid, bytes) else str(kid).encode()
    return [protected, unprotected, aes_key_wrap(kek, cek)]


def kw_recipient(kek, cek, kid=None):
    """One COSE_recipient that wraps cek with a key encryption key the device already holds.

    RFC 9053 section 6.2.1: the protected header is empty, and the algorithm, A128KW or A256KW,
    follows from the key length. kek is a keys.KwSecret: raw bytes may be a public anchor.
    """
    if not isinstance(kek, keys.KwSecret):
        raise EncryptError('an AES key wrap key is a keys.KwSecret (an armoured AES-KW secret file), '
                           'never raw bytes, which may be a public key')
    kw_alg = {16: codes.A128KW, 32: codes.A256KW}.get(len(kek))
    if kw_alg is None:
        raise EncryptError('an AES key wrap key is 16 bytes (A128KW) or 32 bytes (A256KW)')
    unprotected = {codes.HDR_ALG: kw_alg}
    if kid is not None:
        unprotected[codes.HDR_KID] = kid if isinstance(kid, bytes) else str(kid).encode()
    return [b'', unprotected, aes_key_wrap(bytes(kek), cek)]


def _enc_structure(protected):
    """Enc_structure of RFC 9052 section 5.3. The draft fixes external_aad to zero length."""
    return dumps(['Encrypt', protected, b''])


def encrypt_payload(data, recipient, content_alg=codes.A128GCM, kw_alg=codes.A128KW,
                    kid=None, iv=None, cek=None, ephemeral=None, salt=None):
    """Encrypt one payload and build the SUIT_Encryption_Info that unlocks it.

    recipient is the device's public key (P-256, P-384 or X25519) for ECDH-ES + AES-KW, or the bytes of
    a shared key encryption key for AES-KW alone, whose length then sets the key wrap algorithm.
    """
    if content_alg not in codes.CONTENT_ALGS.values():
        raise EncryptError(f'{content_alg} is not a supported content encryption algorithm')
    # only an absent key or IV is made here: an empty one given is refused below, not replaced
    cek = os.urandom(codes.KEY_BYTES[content_alg]) if cek is None else cek
    iv = os.urandom(codes.IV_BYTES[content_alg]) if iv is None else iv
    if len(cek) != codes.KEY_BYTES[content_alg]:
        raise EncryptError('the content key length does not match the algorithm')
    if len(iv) != codes.IV_BYTES[content_alg]:
        raise EncryptError('the IV length does not match the algorithm')

    if content_alg in codes.AEAD_ALGS:
        protected = dumps({codes.HDR_ALG: content_alg})
        ciphertext = _aead(content_alg, cek).encrypt(iv, data, _enc_structure(protected))
        unprotected = {codes.HDR_IV: iv}
    else:
        # draft section 6: the protected header of an AES-CTR structure is a zero-length bstr
        protected = b''
        enc = Cipher(algorithms.AES(cek), modes.CTR(iv)).encryptor()
        ciphertext = enc.update(data) + enc.finalize()
        unprotected = {codes.HDR_ALG: content_alg, codes.HDR_IV: iv}

    if isinstance(recipient, keys.KwSecret):
        recipients = [kw_recipient(recipient, cek, kid)]
    elif isinstance(recipient, (bytes, bytearray)):
        # a raw 32-byte value may be a public Ed25519 or X25519 anchor: a content key wrapped with
        # it is no secret. Only the armoured key wrap key (keys.KwSecret) is a key wrap key here.
        raise EncryptError('an AES-KW recipient is a keys.KwSecret (the file keygen --type aes128kw or '
                           'aes256kw writes), not raw bytes')
    else:
        recipients = [esdh_recipient(recipient, cek, kw_alg, kid, ephemeral, salt)]
    info = dumps(Tag(codes.COSE_ENCRYPT_TAG, [protected, unprotected, None, recipients]))
    return Encrypted(ciphertext=ciphertext, info=info, cek=cek)


def parse_info(info, structure_only=False, every_recipient=False):
    """A SUIT_Encryption_Info checked as a device checks it before any key is used.

    With structure_only, only the shape is checked, and algorithms this tool does not support are
    let through (inspect shows those), and nothing is returned.

    The COSE_Encrypt is tagged, has four members and a nil (detached) ciphertext, and its headers
    and those of every recipient pass cose.check_headers (crit included). It names a content
    algorithm and an IV, and has a recipient of three members. Every reader goes through this, so
    verify with no decryption key refuses the same malformed info as verify with one.
    Returns (protected, content header, (recipient protected, recipient unprotected, wrapped key,
    recipient protected header, recipient header)) for the first recipient.
    """
    from .cose import UNDERSTOOD_HEADERS, check_headers
    try:
        outer = loads(info)
    except (DecodeError, TypeError, ValueError):
        raise EncryptError('encryption info is not a COSE_Encrypt: it is not CBOR') from None
    if not isinstance(outer, Tag) or outer.tag != codes.COSE_ENCRYPT_TAG:
        raise EncryptError('encryption info is not #6.96(COSE_Encrypt)')
    body = outer.value
    if not isinstance(body, list) or len(body) != 4:
        raise EncryptError('COSE_Encrypt takes four members')
    protected, unprotected, ciphertext, recipients = body
    if ciphertext is not None:
        raise EncryptError('the ciphertext of an encrypted payload is detached, so the field is nil')
    # besides the common headers, a recipient of ECDH-ES carries the ephemeral key and the salt
    understood = UNDERSTOOD_HEADERS | {codes.HDR_EPHEMERAL_KEY, codes.HDR_SALT}
    head, _ = check_headers(protected, unprotected, EncryptError, understood)
    head = dict(head)
    head.update(unprotected)
    alg = head.get(codes.HDR_ALG)
    # a bool equals 0 or 1 in Python, and CBOR true would pass for A128GCM (1)
    if alg is not None and (isinstance(alg, bool) or not isinstance(alg, (int, str))):
        raise EncryptError(f'{alg!r} is not a content encryption algorithm (an int or a tstr)')
    if alg is not None and not structure_only and alg not in codes.CONTENT_ALGS.values():
        raise EncryptError(f'{alg!r} is not a supported content encryption algorithm')
    iv = head.get(codes.HDR_IV)
    if alg is None or not isinstance(iv, bytes):
        raise EncryptError('the content algorithm or the IV is missing')
    if alg in codes.IV_BYTES and len(iv) != codes.IV_BYTES[alg]:
        raise EncryptError(f'the IV is {len(iv)} bytes; {codes.ALG_NAMES.get(alg, alg)} takes {codes.IV_BYTES[alg]}')
    if not isinstance(recipients, list) or not recipients:
        raise EncryptError('no recipient')
    parsed = []
    for recipient in recipients:
        if not isinstance(recipient, list) or len(recipient) != 3:
            raise EncryptError('a COSE_recipient is an array of three')
        rp, ru, wrapped = recipient
        rhead_protected, _ = check_headers(rp, ru, EncryptError, understood)
        if not isinstance(wrapped, bytes):
            raise EncryptError('the wrapped content key of a COSE_recipient is a byte string')
        r_alg_n = {**rhead_protected, **ru}.get(codes.HDR_ALG)
        salt = {**rhead_protected, **ru}.get(codes.HDR_SALT)
        if salt is not None and not isinstance(salt, bytes):
            raise EncryptError(f'the HKDF salt of a COSE_recipient is a byte string, not {salt!r}')
        # AES-KW wraps the content key with 8 bytes more (RFC 3394), whatever wrapped the KEK
        if alg in codes.KEY_BYTES and not isinstance(r_alg_n, bool) and \
                r_alg_n in (*codes.KW_ALGS.values(), *codes.ESDH_FOR_KW.values()) and \
                len(wrapped) != codes.KEY_BYTES[alg] + 8:
            raise EncryptError(f'the wrapped content key is {len(wrapped)} bytes; AES-KW of a '
                               f'{codes.ALG_NAMES.get(alg, alg)} key is {codes.KEY_BYTES[alg] + 8}')
        parsed.append((rp, ru, wrapped, rhead_protected, {**rhead_protected, **ru}))
    # the recipient this tool and the device use: an algorithm neither can unwrap with is refused
    # here, so verify with no key reports it too
    # every recipient, not the first alone: verify must not call info valid that holds a recipient
    # no device can use
    for n, rec in enumerate(parsed):
        r_alg = rec[4].get(codes.HDR_ALG)
        who = 'recipient algorithm' if len(parsed) == 1 else f'recipient {n} algorithm'
        if isinstance(r_alg, bool) or not isinstance(r_alg, (int, str)):
            raise EncryptError(f'{who} {r_alg!r} is missing or not an int or a tstr')
        if not structure_only and r_alg not in (*codes.KW_ALGS.values(), *codes.ESDH_FOR_KW.values()):
            raise EncryptError(f'{who} {r_alg!r} is neither ECDH-ES + AES-KW nor AES-KW')
        if r_alg in codes.ESDH_FOR_KW.values():
            _ephemeral_point(rec[4].get(codes.HDR_EPHEMERAL_KEY))
    if structure_only:
        return None
    return protected, head, (parsed if every_recipient else parsed[0])


def _ephemeral_point(ek):
    """The ephemeral public key of an ECDH-ES recipient, a COSE_Key: OKP on X25519 or EC2 on P-256
    or P-384, with coordinates of the curve's size on the curve. No private key is needed to check
    it, so verify with no key refuses what a device could not agree a key with."""
    if not isinstance(ek, dict):
        raise EncryptError('the ephemeral key is missing')
    if codes.KEY_D in ek:
        raise EncryptError('the ephemeral key carries its private part (d): anyone could decrypt the payload')
    x, y = ek.get(codes.KEY_X), ek.get(codes.KEY_Y)
    # CBOR true equals 1 in Python: OKP's kty, and P-256's crv
    if any(isinstance(ek.get(k), bool) or not isinstance(ek.get(k), int) for k in (codes.KEY_KTY, codes.KEY_CRV)):
        raise EncryptError('the ephemeral key has no integer kty and crv')
    if ek.get(codes.KEY_KTY) == codes.KTY_OKP and ek.get(codes.KEY_CRV) == codes.CRV_X25519:
        if not (isinstance(x, bytes) and len(x) == 32):
            raise EncryptError('the ephemeral key in the envelope is not a 32-byte X25519 key')
        point = x25519.X25519PublicKey.from_public_bytes(x)
        try:
            # a low-order point gives an all-zero shared secret, which a device must refuse
            x25519.X25519PrivateKey.generate().exchange(point)
        except ValueError:
            raise EncryptError('the ephemeral key in the envelope is a low-order X25519 point') from None
        return point
    if ek.get(codes.KEY_KTY) == codes.KTY_EC2 and ek.get(codes.KEY_CRV) in _EC_CURVES:
        curve, name, _ = _EC_CURVES[ek[codes.KEY_CRV]]
        try:
            size = (curve().key_size + 7) // 8
            # each coordinate its own size: 31 + 33 bytes would concatenate into a valid point
            if not (isinstance(x, bytes) and isinstance(y, bytes) and len(x) == len(y) == size):
                raise ValueError
            return ec.EllipticCurvePublicKey.from_encoded_point(curve(), b'\x04' + x + y)
        except ValueError:
            raise EncryptError(f'the ephemeral key in the envelope is not a point on {name}') from None
    raise EncryptError('the ephemeral key is neither EC2 on P-256 or P-384 nor OKP on X25519')


def content_alg(info):
    """The content encryption algorithm of a SUIT_Encryption_Info. It is public, no key needed."""
    return parse_info(info)[1][codes.HDR_ALG]


def unwrap_cek(info, recipient_private):
    """The content key and the content parameters of a SUIT_Encryption_Info, for the key holder.

    This is the same work the device does: agree with the ephemeral key, derive the key
    encryption key, unwrap the content key. It exists so that verify can check an encrypted
    release end to end, and so the device code has a reference to match.
    """
    protected, head, recipients = parse_info(info, every_recipient=True)
    # one COSE_Encrypt may carry a recipient per device: the key given may fit any of them
    errors = []
    for rec in recipients:
        try:
            return _unwrap_one(rec, recipient_private), head[codes.HDR_ALG], head[codes.HDR_IV], protected
        except EncryptError as e:
            errors.append(e)
    # the reason a single recipient gives; with several, the key fits none of them
    if len(errors) == 1:
        raise errors[0]
    raise EncryptError(f'the key fits none of the {len(errors)} recipients: this release is for another device '
                       f'({"; ".join(dict.fromkeys(str(e) for e in errors))})')


def _unwrap_one(recipient, recipient_private):
    """The content key from one parsed recipient, or EncryptError."""
    rp, ru, wrapped, rhead_protected, rhead = recipient
    r_alg = rhead.get(codes.HDR_ALG)
    if r_alg in (codes.A128KW, codes.A256KW):
        # only the armoured secret: a raw 32-byte value may be a public Ed25519 or X25519 anchor,
        # and a content key wrapped with a public value is no secret (raw scalars stay for ECDH)
        kek = recipient_private if isinstance(recipient_private, keys.KwSecret) else None
        if kek is None or len(kek) != codes.KEY_BYTES[r_alg]:
            raise EncryptError(f'the recipient uses {codes.ALG_NAMES[r_alg]}: give the '
                               f'{codes.KEY_BYTES[r_alg]}-byte key wrap key, the secret file keygen writes')
    else:
        kek = _esdh_kek(r_alg, rhead, rhead_protected, rp, ru, recipient_private)
    try:
        return aes_key_unwrap(kek, wrapped)
    except InvalidUnwrap:
        raise EncryptError('the content key does not unwrap: this release is for another device') from None


def _esdh_kek(r_alg, rhead, rhead_protected, rp, ru, recipient_private):
    """The key encryption key of an ECDH-ES + AES-KW recipient, on P-256, P-384 or X25519."""
    # parse_info has refused any recipient algorithm other than these
    kw_alg = next(k for k, v in codes.ESDH_FOR_KW.items() if v == r_alg)
    ek = rhead[codes.HDR_EPHEMERAL_KEY]
    point = _ephemeral_point(ek)        # parse_info has checked it; this is the key itself
    if isinstance(point, x25519.X25519PublicKey):
        own = keys.as_x25519_private(recipient_private)
        if own is None:
            raise EncryptError('the recipient uses X25519: give the device X25519 private key')
        shared = own.exchange(point)
    else:
        _, name, private_of = _EC_CURVES[ek[codes.KEY_CRV]]
        own = private_of(recipient_private)
        if own is None:
            raise EncryptError(f'the recipient uses {name}: give the device {name} private key')
        shared = own.exchange(ec.ECDH(), point)
    return HKDF(algorithm=hashes.SHA256(), length=codes.KEY_BYTES[kw_alg],
                salt=_header_salt(rhead_protected, ru), info=_kdf_context(kw_alg, rp)).derive(shared)


def recipient_alg(info):
    """(recipient algorithm, ephemeral key curve or None) of a SUIT_Encryption_Info, public data."""
    try:
        head = parse_info(info)[2][4]
    except EncryptError as e:
        raise EncryptError(f'encryption info has no readable recipient: {e}') from None
    ek = head.get(codes.HDR_EPHEMERAL_KEY)
    return head.get(codes.HDR_ALG), (ek.get(codes.KEY_CRV) if isinstance(ek, dict) else None)


def describe(info):
    """(key exchange, key wrap, content) of a SUIT_Encryption_Info, the terms of a profile:
    key exchange is 'aes-kw', 'ecdh-p256', 'ecdh-p384' or 'ecdh-x25519', or 'mixed' when the
    recipients do not all use the same one (then no single profile fits)."""
    _, head, recipients = parse_info(info, every_recipient=True)
    names = {codes.CRV_P256: 'ecdh-p256', codes.CRV_P384: 'ecdh-p384', codes.CRV_X25519: 'ecdh-x25519'}
    terms = []
    for rec in recipients:
        r_alg = rec[4].get(codes.HDR_ALG)
        if r_alg in (codes.A128KW, codes.A256KW):
            terms.append(('aes-kw', r_alg))
        else:
            # parse_info has refused any other recipient algorithm or ephemeral key curve
            kw = next(k for k, v in codes.ESDH_FOR_KW.items() if v == r_alg)
            terms.append((names[rec[4][codes.HDR_EPHEMERAL_KEY][codes.KEY_CRV]], kw))
    if any(t != terms[0] for t in terms):
        return 'mixed', None, head[codes.HDR_ALG]
    return terms[0][0], terms[0][1], head[codes.HDR_ALG]


def decrypt_payload(ciphertext, info, recipient_private):
    """The plaintext of a fetched payload. Raises EncryptError when the key does not fit."""
    cek, content_alg, iv, protected = unwrap_cek(info, recipient_private)
    if content_alg in codes.AEAD_ALGS:
        try:
            return _aead(content_alg, cek).decrypt(iv, ciphertext, _enc_structure(protected))
        except InvalidTag:
            raise EncryptError('the AEAD tag does not match: wrong key, or the payload was changed') from None
    dec = Cipher(algorithms.AES(cek), modes.CTR(iv)).decryptor()
    return dec.update(ciphertext) + dec.finalize()
