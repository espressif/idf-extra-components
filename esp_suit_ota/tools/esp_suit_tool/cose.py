# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""COSE_Sign1 and COSE_Mac0 with a detached payload, the way SUIT authenticates a manifest.

Draft-ietf-suit-manifest-38 section 8.3: the detached payload bytes are the contents of the first
byte string of SUIT_Authentication, the CBOR encoding of the SUIT_Digest array. They become the
payload field of Sig_structure or MAC_structure. The payload field of the transmitted structure is
nil. A SUIT_Authentication_Block may be either (draft section 8.3, RFC 9052 sections 4.2 and 6.2).

  ESP256 (-9), ES256 (-7)   ECDSA P-256 with SHA-256, 64-byte r || s
  Ed25519 (-19)             EdDSA on Ed25519, RFC 9864
  HSS-LMS (-46)             hash-based, stateful, RFC 8778
  HMAC 256/256 (5)          COSE_Mac0 with a shared secret, RFC 9053 section 3.1
"""
import hashlib
import hmac

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec, ed25519
from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature, encode_dss_signature

from . import codes, keys
from .cbor import DecodeError, Tag, dumps, is_deterministic, loads


class CoseError(Exception):
    pass


def sig_structure(protected, payload):
    return dumps(['Signature1', protected, b'', payload])


def mac_structure(protected, payload):
    return dumps(['MAC0', protected, b'', payload])


def _protected(alg, kid):
    header = {codes.HDR_ALG: alg}
    if kid is not None:
        header[codes.HDR_KID] = kid.encode() if isinstance(kid, str) else bytes(kid)
    return dumps(header)


# ECDSA algorithm: (curve, hash, bytes of r and of s). ESP256/ES256 on P-256, ESP384/ES384 on P-384.
_ECDSA = {**{a: (ec.SECP256R1, hashes.SHA256, 32) for a in codes.ECDSA_P256_ALGS},
          **{a: (ec.SECP384R1, hashes.SHA384, 48) for a in codes.ECDSA_P384_ALGS}}


def sign1(payload, key, alg=codes.ESP256, kid=None, deterministic=True):
    """A tagged COSE_Sign1 over payload. ECDSA is deterministic (RFC 6979) by default."""
    if alg not in codes.SIGNATURE_ALGS.values():
        raise CoseError(f'algorithm {alg} is not a supported signature algorithm')
    protected = _protected(alg, kid)
    tbs = sig_structure(protected, payload)
    if alg in codes.ECDSA_ALGS:
        curve, hash_, n = _ECDSA[alg]
        if not isinstance(key, ec.EllipticCurvePrivateKey) or not isinstance(key.curve, curve):
            raise CoseError(f'{codes.ALG_NAMES[alg]} signs with a {"P-256" if n == 32 else "P-384"} key')
        der = key.sign(tbs, ec.ECDSA(hash_(), deterministic_signing=deterministic))
        r, s = decode_dss_signature(der)
        sig = r.to_bytes(n, 'big') + s.to_bytes(n, 'big')
    elif alg == codes.ED25519:
        if not isinstance(key, ed25519.Ed25519PrivateKey):
            raise CoseError('Ed25519 signs with an Ed25519 key')
        sig = key.sign(tbs)
    else:
        if not isinstance(key, keys.HssKey):
            raise CoseError('HSS-LMS signs with an HSS-LMS key')
        sig = key.sign(tbs)
    return Tag(codes.COSE_SIGN1_TAG, [protected, {}, None, sig])


def mac0(payload, secret, alg=codes.HMAC256, kid=None):
    """A tagged COSE_Mac0 over payload with HMAC 256/256, the full 32-byte tag."""
    if alg != codes.HMAC256:
        raise CoseError(f'algorithm {alg} is not HMAC 256/256')
    if keys.as_secret(secret) is None:
        # an HmacSecret, never plain bytes: a public anchor is plain bytes too, and a MAC made
        # with one anyone holding the anchor can make
        raise CoseError('HMAC 256/256 needs an HMAC secret (keys.HmacSecret) of at least 32 bytes')
    protected = _protected(alg, kid)
    tag = hmac.new(secret, mac_structure(protected, payload), hashlib.sha256).digest()
    return Tag(codes.COSE_MAC0_TAG, [protected, {}, None, tag])


def authenticate(payload, key, alg, kid=None):
    """The authentication block for one signer: COSE_Mac0 for HMAC, COSE_Sign1 otherwise."""
    if alg == codes.HMAC256:
        return mac0(payload, key, alg, kid)
    return sign1(payload, key, alg, kid)


def _check_one(alg, tbs, sig, key):
    """True when key, interpreted for alg, verifies sig over tbs. False when it does not fit."""
    if alg in codes.ECDSA_ALGS:
        _, hash_, n = _ECDSA[alg]
        try:
            pub = (keys.as_p256_public if n == 32 else keys.as_p384_public)(key)
        except keys.KeyFileError:
            return False                # a point-shaped anchor that is not on the curve
        if pub is None or len(sig) != 2 * n:
            return False
        der = encode_dss_signature(int.from_bytes(sig[:n], 'big'), int.from_bytes(sig[n:], 'big'))
        try:
            pub.verify(der, tbs, ec.ECDSA(hash_()))
            return True
        except InvalidSignature:
            return False
    if alg in (codes.ED25519, codes.EDDSA):
        pub = keys.as_ed25519_public(key)
        if pub is None or len(sig) != 64:
            return False
        try:
            pub.verify(sig, tbs)
            return True
        except InvalidSignature:
            return False
    if alg == codes.HSS_LMS:
        pub = keys.as_hss_public(key)
        try:
            return pub is not None and bool(pub.verify(tbs, sig))
        except Exception:               # a malformed signature is a failed one
            return False
    return False


# RFC 9052 section 3.1, Table 3: the common header parameters this tool understands. A label in
# "crit" outside this set (and outside what the caller adds) is one the tool does not implement,
# so the structure must be refused. Partial IV (6) is left out: nothing here builds a nonce from it.
UNDERSTOOD_HEADERS = frozenset((codes.HDR_ALG, codes.HDR_CRIT, codes.HDR_CONTENT_TYPE, codes.HDR_KID,
                                codes.HDR_IV))


def check_headers(protected, unprotected, error, understood=UNDERSTOOD_HEADERS):
    """RFC 9052 section 3: protected is a bstr holding a map (or empty), unprotected is a map, and
    no label is in both. The unprotected bucket is not signed, so its type is all that holds it to
    the structure: without this, a flipped bit there would leave a valid signature on a malformed
    block. Returns the protected map and its algorithm.

    Section 3.1, crit: it is protected, a non-empty array of labels, and each label it names must
    be one the recipient understands (understood) and present in the protected header; otherwise the
    structure is refused, whatever its signature."""
    if not isinstance(protected, bytes):
        raise error('the protected header is not a byte string')
    try:
        header = loads(protected) if protected else {}
    except DecodeError:                 # the caller's error, so COSE and encryption info each keep theirs
        raise error('the protected header is not valid CBOR') from None
    if not isinstance(header, dict):
        raise error('the protected header does not hold a map')
    # the bytes are signed as they stand, and the envelope's check cannot see inside a bstr
    if protected and not is_deterministic(protected):
        raise error('the protected header is not deterministic CBOR (RFC 8949 section 4.2)')
    if not isinstance(unprotected, dict):
        raise error('the unprotected header is not a map')
    # header labels are ints or text strings (RFC 9052 section 3); CBOR true would pass for 1
    for bucket in (header, unprotected):
        odd = [k for k in bucket if isinstance(k, bool) or not isinstance(k, (int, str))]
        if odd:                         # a list: null is a CBOR map key, and no label either
            raise error(f'header label {odd[0]!r} is neither an int nor a text string')
    both = set(header) & set(unprotected)
    if both:
        raise error(f'header labels {sorted(both, key=str)} are both protected and unprotected')
    if codes.HDR_CRIT in unprotected:
        raise error('crit is in the unprotected header; RFC 9052 section 3.1 puts it in the protected one')
    if codes.HDR_CRIT in header:
        crit = header[codes.HDR_CRIT]
        if not isinstance(crit, list) or not crit or \
                not all(isinstance(x, (int, str)) and not isinstance(x, bool) for x in crit):
            raise error('crit is not a non-empty array of header labels (RFC 9052 section 3.1)')
        if codes.HDR_CRIT in crit:
            raise error('crit names itself: it lists the other header parameters a recipient must understand')
        unknown = [x for x in crit if x not in understood]
        if unknown:
            raise error(f'crit names header {unknown[0]!r}, which this tool does not understand '
                        '(RFC 9052 section 3.1: the structure is then refused)')
        # crit names protected header parameters: one left unprotected could be changed without
        # breaking the signature, so it does not count as present
        absent = [x for x in crit if x not in header]
        if absent:
            raise error(f'crit names header {absent[0]!r}, which the protected header does not carry')
    return header, header.get(codes.HDR_ALG)


def check_block(block):
    """The structure of a COSE_Sign1 or COSE_Mac0 block, checked with no key: tag, four members, a
    nil payload, a bstr signature, and headers that pass check_headers (crit included). Returns the
    protected header and its algorithm; raises CoseError."""
    if not isinstance(block, Tag) or block.tag not in (codes.COSE_SIGN1_TAG, codes.COSE_MAC0_TAG):
        raise CoseError('the block is neither a tagged COSE_Sign1 nor a tagged COSE_Mac0')
    if not isinstance(block.value, list) or len(block.value) != 4:
        raise CoseError('the COSE structure is not an array of four')
    protected, unprotected, embedded, sig = block.value
    if embedded is not None:
        raise CoseError('the payload field must be nil: SUIT authenticates a detached payload')
    if not isinstance(sig, bytes):
        raise CoseError('the signature or tag is not a byte string')
    header, alg = check_headers(protected, unprotected, CoseError)
    # the algorithm decides how the block is checked, so it is protected and an int or a tstr
    if isinstance(alg, bool) or not isinstance(alg, (int, str)):
        raise CoseError(f'the protected header has no algorithm (an int or a tstr), it has {alg!r}')
    return header, alg


def verify_block(block, payload, trusted, secrets=()):
    """Index of the key that verifies a COSE_Sign1 or COSE_Mac0 block.

    A COSE_Sign1 is checked against trusted: public keys of any kind (keys.load_any), each tried as
    the block's algorithm needs it. A COSE_Mac0 is checked against secrets only: HMAC secrets the
    caller names as such. The two never mix, so a public key can never pass as an HMAC secret: a
    MAC made with a public key would otherwise verify for anyone who has that public key.
    Raises CoseError when the block is malformed or no key verifies it.
    """
    header, alg = check_block(block)
    protected, _, _, sig = block.value
    if block.tag == codes.COSE_MAC0_TAG:
        if alg != codes.HMAC256:
            raise CoseError(f'COSE_Mac0 algorithm {alg} is not HMAC 256/256')
        if not secrets:
            raise CoseError('a COSE_Mac0 block is checked with the HMAC secret (--mac-key), not a public key')
        mac_input = mac_structure(protected, payload)
        for i, k in enumerate(secrets):
            secret = keys.as_secret(k)
            if secret is not None and hmac.compare_digest(hmac.new(secret, mac_input, hashlib.sha256).digest(), sig):
                return i
        raise CoseError('no given HMAC secret verifies the MAC')
    if alg not in codes.SIGNATURE_ALGS.values() and alg not in codes.VERIFY_ONLY_ALGS:
        raise CoseError(f'COSE_Sign1 algorithm {alg} is not '
                        f'{", ".join([*codes.SIGNATURE_ALGS, *codes.VERIFY_ONLY_ALGS.values()])}')
    tbs = sig_structure(protected, payload)
    for i, k in enumerate(trusted):
        if _check_one(alg, tbs, sig, k):
            return i
    raise CoseError('no given key verifies the signature')


def block_alg(block):
    """The algorithm in a block's protected header, or None."""
    try:
        protected = block.value[0]
        return (loads(protected) if protected else {}).get(codes.HDR_ALG)
    except Exception:
        return None


def verify1(block, payload, public_keys):
    """COSE_Sign1 only, kept for callers that check signatures alone."""
    if not isinstance(block, Tag) or block.tag != codes.COSE_SIGN1_TAG:
        raise CoseError('the block is not a tagged COSE_Sign1')
    return verify_block(block, payload, public_keys)
