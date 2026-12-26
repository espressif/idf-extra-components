# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Sign a manifest and assemble an envelope. The caller decides every byte of the manifest."""
from __future__ import annotations

import hashlib
import json
from dataclasses import dataclass

from . import codes, cose, keys
from .cbor import Tag, dumps, head


_HASH = {codes.SHA256: hashlib.sha256, codes.SHA384: hashlib.sha384}


def hash_bytes(data, alg=codes.SHA256):
    """The raw digest of data with a SUIT digest algorithm (codes.DIGEST_ALGS)."""
    if alg not in _HASH:
        raise ValueError(f'digest algorithm {alg} is not SHA-256 or SHA-384')
    return _HASH[alg](bytes(data)).digest()


def digest(data, alg=codes.SHA256):
    """SUIT_Digest of raw bytes."""
    return [alg, hash_bytes(data, alg)]


def bstr_digest(content, alg=codes.SHA256):
    """SUIT_Digest of a byte-string member: the digest covers the bstr head and its content."""
    return digest(dumps(bytes(content)), alg)


@dataclass
class Signer:
    key: object                       # P-256, P-384 or Ed25519 private key, keys.HssKey, or HMAC secret bytes
    alg: int = codes.ESP256
    kid: bytes | None = None

    @property
    def is_mac(self):
        """True for an HMAC signer, whose block is a COSE_Mac0 checked with the secret itself."""
        return self.alg == codes.HMAC256

    @property
    def verification_key(self):
        """What checks this signer's block: the public key, or the HMAC secret itself."""
        return keys.public_of(self.key)


def authentication(manifest_bytes, signers, digest_override=None, digest_alg=codes.SHA256):
    """SUIT_Authentication: the manifest digest, then one COSE_Sign1 or COSE_Mac0 per signer."""
    d = dumps(digest_override if digest_override is not None else bstr_digest(manifest_bytes, digest_alg))
    return dumps([d] + [dumps(cose.authenticate(d, s.key, s.alg, s.kid)) for s in signers])


def envelope(auth, manifest_bytes, severed=None, integrated=None, extra=None, tagged=True):
    """The envelope map. severed maps 16/20/23 to section bytes, integrated maps URI to payload."""
    env = {codes.ENV_AUTH: auth, codes.ENV_MANIFEST: manifest_bytes}
    for part in (severed, integrated, extra):
        env.update(part or {})
    return dumps(Tag(codes.ENVELOPE_TAG, env) if tagged else env)


def _read_head(data, pos):
    ib = data[pos]
    ai = ib & 0x1f
    if ai < 24:
        return ib >> 5, ai, pos + 1
    size = {24: 1, 25: 2, 26: 4, 27: 8}[ai]
    return ib >> 5, int.from_bytes(data[pos + 1:pos + 1 + size], 'big'), pos + 1 + size


def entry_offsets(env_bytes):
    """Byte position of every envelope member and of its content, for transports that fetch ranges.

    Each entry is named as diagnostic notation writes its key: a member by its number ("2"), an
    integrated payload by its URI in quotes ("\"#cfg\""), so a URI "2" and member 2 stay apart.
    'key' holds the key itself.
    """
    pos = 0
    major, value, pos = _read_head(env_bytes, pos)
    if major == 6:
        major, value, pos = _read_head(env_bytes, pos)
    out = {}
    for _ in range(value):
        kmajor, kval, after = _read_head(env_bytes, pos)
        if kmajor == 3:
            key = env_bytes[after:after + kval].decode()
            after += kval
        else:
            key = kval if kmajor == 0 else -1 - kval
        _, vlen, content = _read_head(env_bytes, after)
        name = json.dumps(key, ensure_ascii=False) if isinstance(key, str) else str(key)
        out[name] = {'key': key, 'offset': after, 'size': content - after + vlen,
                     'content_offset': content, 'content_size': vlen}
        pos = content + vlen
    return out


__all__ = ['hash_bytes', 'digest', 'bstr_digest', 'Signer', 'authentication', 'envelope', 'entry_offsets', 'head']
