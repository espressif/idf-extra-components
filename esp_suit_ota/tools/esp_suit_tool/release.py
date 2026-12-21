# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Build a signed envelope from a release description.

release.json (paths are relative to the file). Keys are described in tools/docs/release_json.md:

  {
    "sequence_number": 42,                   required; or "auto-utc", SOURCE_DATE_EPOCH or the clock
    "vendor": "espressif.com",               UUIDv5(DNS, domain); or "vendor_pen": 41381
    "class": "my-product",                   UUIDv5(vendor UUID, class), section 8.4.8.2
    "reference_uri": "https://ota.example.com/rel.suit",       optional
    "text": { "en": { "update-description": "1.2.3: fixes" } } optional, severed by default
    "components": [
      { "id": ["esp32c5", "app"], "file": "build/app.bin", "uri": "app.bin",
        "skip_if_installed": true },
      { "id": ["esp32c5", "cfg"], "file": "cfg.bin", "uri": "#cfg" },  "#name": in the envelope
      { "id": ["boot"], "digest": "<64 hex>", "size": 4096, "invoke": true },   no file, no install
      { "id": ["esp32c5", "app"], "slots": [ {"file": "a.bin", "uri": "a.bin"},  A/B, section 7.7
                                             {"file": "b.bin", "uri": "b.bin"} ] }
    ],
    "sever_install": true                    optional, as create --sever-install
    "staging": ["esp32c5", "staging"]        encrypted releases: where the ciphertext is fetched to,
                                             then decrypted by copy into each component; default ["staging"]
    "signing": {
      "keys": ["keys/manifest.pem"],         one COSE_Sign1 or COSE_Mac0 per key
      "alg": "ESP256",                       ES256, ESP384, ES384, Ed25519, HSS-LMS, HMAC-256;
                                             default from the key (ESP384 for a P-384 key)
      "kid": "mfg01"                         optional
    },
    "digest": "SHA-256",                     or "SHA-384": every digest in the manifest
    "profile": "suit-sha256-esp256-ecdh-a128gcm"   optional: draft-ietf-suit-mti, checked; or one of
                                             esp-suit's private P-384 profiles (codes.PRIVATE_PROFILES)
  }
"""
from __future__ import annotations

import difflib
import ipaddress
import json
import os
import re
import time
import unicodedata
import urllib.parse
from dataclasses import dataclass, field

from . import codes, ids, keys
from .cbor import dumps
from .encrypt import describe, encrypt_payload
from .envelope import Signer, authentication, bstr_digest, entry_offsets, envelope, hash_bytes

MAX_COMPONENTS = 16
# reporting policy on condition-component-slot: record on success and send system info on success,
# as in section 7.7. A branch for the other slot fails on purpose, so failure is not recorded.
SLOT_POLICY = 5
# The component an encrypted payload is fetched into, as ciphertext, before suit-directive-copy
# decrypts it into its own component (draft-ietf-suit-firmware-encryption section 4: decryption
# happens on copy or write, never on fetch; Figures 14 and 15).
DEFAULT_STAGING = ['staging']

# the signature or MAC algorithm a key of each kind makes when signing.alg is not given
# ESP384 rather than ES384 for P-384: RFC 9864 deprecates ES384, which does not name the curve.
DEFAULT_ALG = {'p256': codes.ESP256, 'p384': codes.ESP384, 'ed25519': codes.ED25519, 'hss-lms': codes.HSS_LMS}
ALG_KIND = {codes.ESP256: 'p256', codes.ES256: 'p256', codes.ESP384: 'p384', codes.ES384: 'p384',
            codes.ED25519: 'ed25519', codes.HSS_LMS: 'hss-lms'}


class ReleaseError(Exception):
    pass


@dataclass
class Component:
    id: list                            # list of bytes
    data: bytes                         # what the device fetches: the ciphertext when encrypted
    uri: str
    skip_if_installed: bool = False
    fetch_args: bytes | None = None
    enclose: bool = False               # carry the payload in the envelope under its URI
    plain: bytes | None = None          # what lands in the slot; the digest covers this
    encryption_info: bytes | None = None   # SUIT_Encryption_Info when the payload is encrypted
    image_digest: bytes | None = None   # given in the release instead of hashed from a file
    image_size: int | None = None
    invoke: bool = False                # add the component to the invoke sequence (secure boot)
    text: dict | None = None            # {language: {component text key: value}}
    slots: list | None = None           # A/B: one Component per slot, its id unused
    digest_alg: int = codes.SHA256      # the release's digest algorithm, codes.DIGEST_ALGS

    @property
    def image(self):
        """The bytes the device ends up with, which is what suit-parameter-image-digest covers."""
        return self.data if self.plain is None else self.plain

    @property
    def digest_value(self):
        return self.image_digest if self.image_digest is not None else hash_bytes(self.image, self.digest_alg)

    @property
    def size(self):
        return self.image_size if self.image_size is not None else len(self.image)

    @property
    def payloads(self):
        """What the device installs: the slots of an A/B component, or the component itself."""
        return self.slots if self.slots else [self]

    @property
    def encrypted(self):
        return any(p.encryption_info is not None for p in self.payloads)


@dataclass
class Release:
    sequence_number: int
    vendor: object                      # 16 UUID bytes or a cbor-pen tag
    class_id: bytes
    components: list
    reference_uri: str | None = None
    text: dict | None = None            # {language: {text key: value}}
    signers: list = field(default_factory=list)
    profile: str | None = None          # the draft-ietf-suit-mti profile the release was checked against
    sever_install: bool = False
    staging: list | None = None         # component the ciphertext is fetched into; set when anything is encrypted
    inputs: list = field(default_factory=list)   # every file the release was read from: keys, payloads
    sequence_source: str = 'given'      # 'given', or where "auto-utc" took the time from
    digest_alg: int = codes.SHA256      # one digest algorithm for every digest in the manifest


@dataclass
class Built:
    envelope: bytes
    manifest: bytes
    info: dict


def floor_source(build_dir):
    """The sdkconfig read_floor reads for build_dir (in it, or beside it), or None."""
    if not build_dir:
        return None
    # normpath drops a trailing separator, "\\" too on Windows, so dirname gives the parent
    parent = os.path.dirname(os.path.normpath(build_dir))
    return next((cfg for cfg in (os.path.join(build_dir, 'sdkconfig'), os.path.join(parent, 'sdkconfig'))
                 if os.path.exists(cfg)), None)


def read_floor(build_dir):
    """CONFIG_ESP_SUIT_OTA_INITIAL_SEQ from a build directory, so a release never goes below it."""
    if not build_dir:
        return 0
    cfg = floor_source(build_dir)
    if cfg is None:
        # a build directory was named: a typo must not quietly drop the rollback floor
        raise ReleaseError(f'--build-dir {build_dir}: no sdkconfig in it or beside it, so the '
                           'CONFIG_ESP_SUIT_OTA_INITIAL_SEQ floor cannot be read')
    m = re.search(r'^CONFIG_ESP_SUIT_OTA_INITIAL_SEQ=(\d+)', open(cfg).read(), re.M)
    return int(m.group(1)) if m else 0


def _part(p):
    return p.encode() if isinstance(p, str) else bytes(p)


def _name_of(table, value):
    return next(k for k, v in table.items() if v == value)


def _encryption(block, path, profile=None):
    """The encryption settings of a release, or None when payloads travel in the clear.

    encryption:
      recipient: keys/device_pub.pem   # ECDH-ES: the device public key, P-256, P-384 or X25519
      kek: keys/device.kek             # or AES-KW alone: the secret file keygen --type aes128kw writes
      content: A128GCM                 # A128CTR, A256GCM, A256CTR, ChaCha20/Poly1305
      key_wrap: A128KW                 # or A256KW; with kek it follows from the key length
      kid: device-01                   # optional, identifies the recipient key
      salt: 16                         # optional, bytes of random HKDF salt to send (ECDH-ES)

    A profile supplies the content and key wrap algorithms when they are not given.
    """
    if block is None:                   # an empty block is refused by check_spec
        return None
    if ('recipient' in block) == ('kek' in block):
        raise ReleaseError('the encryption block needs one of "recipient" (the device public key, for ECDH-ES) '
                           'and "kek" (a key wrap key the device shares, for AES-KW)')
    content_name = block.get('content', _name_of(codes.CONTENT_ALGS, profile['content']) if profile else 'A128GCM')
    if content_name not in codes.CONTENT_ALGS:
        raise ReleaseError(f'encryption.content must be one of {", ".join(codes.CONTENT_ALGS)}')
    salt_len = block.get('salt', 0)             # 0 to 64, checked by check_spec
    if 'kek' in block:
        kek = keys.load_any(path(block['kek']))
        if isinstance(kek, keys.HmacSecret):
            raise ReleaseError('encryption.kek is an HMAC-256 secret, which signs; a key wrap key is made with '
                               'keygen --type aes128kw or aes256kw')
        if not isinstance(kek, keys.KwSecret):
            # a raw file is never taken for one: a 32-byte Ed25519 or X25519 anchor is raw bytes too,
            # and a content key wrapped with a public value anyone can unwrap
            raise ReleaseError('encryption.kek is the AES-KW secret file keygen --type aes128kw or aes256kw '
                               'writes; a raw file is not taken for one, since a public anchor is one too')
        kw_alg = codes.A128KW if len(kek) == 16 else codes.A256KW
        if 'key_wrap' in block and codes.KW_ALGS.get(block['key_wrap']) != kw_alg:
            raise ReleaseError(f'encryption.key_wrap {block["key_wrap"]} does not fit a {len(kek)}-byte kek')
        if salt_len:
            raise ReleaseError('encryption.salt applies to ECDH-ES only, not to a kek')
        return {'recipient': kek, 'content_alg': codes.CONTENT_ALGS[content_name], 'kw_alg': kw_alg,
                'kid': block.get('kid'), 'salt_len': 0, 'key_exchange': 'aes-kw'}
    kw_name = block.get('key_wrap', _name_of(codes.KW_ALGS, profile['key_wrap']) if profile else 'A128KW')
    if kw_name not in codes.KW_ALGS:
        raise ReleaseError(f'encryption.key_wrap must be one of {", ".join(codes.KW_ALGS)}')
    pub = keys.load_any(path(block['recipient']))
    if isinstance(pub, keys.HmacSecret):
        raise ReleaseError('encryption.recipient is an HMAC-256 secret, not the device public key')
    if isinstance(pub, keys.KwSecret):
        raise ReleaseError('encryption.recipient is an AES-KW secret: name a key wrap key with "kek"')
    if not isinstance(pub, bytes) and keys.public_of(pub) is not pub:
        # a private key file: the release is shared with whoever builds it, the device key is not
        raise ReleaseError(f'encryption.recipient {block["recipient"]} is a private key: give its public half '
                           '(keygen --anchor, or a public PEM)')
    if isinstance(pub, bytes):
        pub = keys.ec_point(pub, f'encryption.recipient {block["recipient"]}') or keys.as_x25519_public(pub)
    kind = keys.kind_of(pub) if pub is not None else None
    if kind not in keys.DEVICE_KINDS:
        raise ReleaseError('encryption.recipient is the device public key: P-256 (PEM or a 65-byte point), '
                           'P-384 (PEM or a 97-byte point) or X25519 (PEM or 32 bytes)')
    if kind == 'x25519':
        from cryptography.hazmat.primitives.asymmetric import x25519
        try:
            # a low-order point (all zeros, say) gives an all-zero shared secret, which cryptography refuses
            x25519.X25519PrivateKey.generate().exchange(pub)
        except ValueError:
            raise ReleaseError(f'encryption.recipient {block["recipient"]}: a low-order X25519 point, '
                               'not a device public key') from None
    return {'recipient': pub, 'content_alg': codes.CONTENT_ALGS[content_name], 'kw_alg': codes.KW_ALGS[kw_name],
            'kid': block.get('kid'), 'salt_len': salt_len, 'key_exchange': f'ecdh-{kind}'}


def _signer(p, alg_name, kid):
    """A Signer from a key file. Without alg_name the key kind decides: P-256 signs ESP256,
    Ed25519 signs Ed25519, and an HSS-LMS key signs HSS-LMS.

    An HMAC-256 MAC is made only with the armoured secret file keygen --type hmac writes. A raw
    file is never taken for one: raw bytes are also what a public anchor is (a 32-byte Ed25519 or
    X25519 one cannot be told from a secret), and a MAC made with a public key verifies for anyone
    who has it."""
    key = keys.load_any(p)
    if isinstance(key, keys.HmacSecret):
        alg = codes.HMAC256
        if alg_name not in (None, 'HMAC-256'):
            raise ReleaseError(f'{p}: an HMAC-256 secret makes HMAC-256 MACs, not {alg_name}')
    elif isinstance(key, keys.KwSecret):
        raise ReleaseError(f'{p}: an AES-KW secret wraps content keys and signs nothing; name it as encryption.kek')
    elif isinstance(key, bytes):
        raise ReleaseError(f'{p}: a raw key file signs nothing. To sign, give the private key (PEM or HSS-LMS); '
                           'for an HMAC-256 MAC, the secret file keygen --type hmac writes (a raw file could be '
                           'a public anchor, and a MAC made with one could be made by anyone)')
    else:
        kind = keys.kind_of(key)
        if kind not in DEFAULT_ALG or keys.public_of(key) is key:     # a public key cannot sign
            raise keys.KeyFileError(f'{p}: a signing key is a private P-256, P-384, Ed25519 or HSS-LMS key, '
                                    f'not {kind}')
        alg = codes.AUTH_ALGS[alg_name] if alg_name else DEFAULT_ALG[kind]
        if ALG_KIND.get(alg) != kind:
            raise ReleaseError(f'{p}: a {kind} key cannot sign {alg_name}')
        keys._check_curve(key, p)
    return Signer(key, alg, kid.encode() if isinstance(kid, str) else kid)


PRIVATE_NOTE = 'esp-suit private: not a draft-ietf-suit-mti profile, not in the IANA registry'


def profile_of(auth_algs, encryptions, digest_alg=codes.SHA256):
    """The profile a release fits exactly, or None: a draft-ietf-suit-mti profile, or one of
    esp-suit's private P-384 profiles (codes.PRIVATE_PROFILES).

    auth_algs is the set of signature or MAC algorithms; encryptions is a list of
    (key_exchange, key_wrap, content) for every encrypted payload. Only an encrypted release
    names one profile: without encryption, two profiles share each signature algorithm, so none is
    named (see profile_text). Every profile digests with SHA-256.
    """
    if digest_alg != codes.SHA256 or len(set(auth_algs)) != 1 or len(set(encryptions)) != 1:
        return None
    auth = next(iter(auth_algs))
    for name, p in codes.ALL_PROFILES.items():
        if p['auth'] == auth and encryptions[0] == (p['key_exchange'], p['key_wrap'], p['content']):
            return name
    return None


def profile_text(auth_algs, encryptions, digest_alg=codes.SHA256):
    """One line on the profile of a release, for people: the profile, or why there is none."""
    name = profile_of(auth_algs, encryptions, digest_alg)
    if name in codes.PRIVATE_PROFILES:
        return f'{name} ({PRIVATE_NOTE})'
    if name:
        return name
    algs = ', '.join(codes.ALG_NAMES.get(a, str(a)) for a in sorted(auth_algs, key=str))
    if digest_alg != codes.SHA256:
        return (f'none: {codes.ALG_NAMES.get(digest_alg, digest_alg)} digests with {algs}; '
                'every draft-ietf-suit-mti profile digests with SHA-256')
    if not encryptions and len(set(auth_algs)) == 1:
        fits = [n for n, p in codes.ALL_PROFILES.items() if p['auth'] in auth_algs]
        if fits:
            note = f'; {PRIVATE_NOTE}' if any(n in codes.PRIVATE_PROFILES for n in fits) else ''
            return f'none named: unencrypted, {algs} (the authentication of {" and ".join(fits)}{note})'
    if not encryptions:
        return f'none: {algs} is not the authentication of a draft-ietf-suit-mti profile'
    return f'none: {algs} with this encryption is not a draft-ietf-suit-mti profile'


def _hex(value, length, what):
    """Bytes from a hex string, of an exact length when one is given."""
    if not isinstance(value, str):
        raise ReleaseError(f'{what} is a hex string')
    try:
        out = bytes.fromhex(value.replace('-', ''))
    except ValueError:
        raise ReleaseError(f'{what} is not hex: {value!r}') from None
    if length is not None and len(out) != length:
        raise ReleaseError(f'{what} is {len(out)} bytes; it must be {length} bytes ({2 * length} hex digits)')
    return out


def _id_part(p, n):
    """One part of a component identifier: text as UTF-8, or {"hex": "00"} for any bytes."""
    if isinstance(p, dict):
        if set(p) != {'hex'}:
            raise ReleaseError(f'component {n + 1}: an identifier part is text or {{"hex": "..."}}')
        return _hex(p['hex'], None, f'component {n + 1} identifier part')
    if not isinstance(p, str):
        raise ReleaseError(f'component {n + 1}: an identifier part is text or {{"hex": "..."}}, '
                           f'not {_type_name(p)}')
    return p.encode()


# tag38-ltag of draft-ietf-suit-manifest (RFC 9290): a language tag such as en, en-US or zh-Hant
_LANGUAGE_TAG = re.compile(r'[a-zA-Z]{1,8}(-[a-zA-Z0-9]{1,8})*')

# RFC 3986 section 2: the characters a URI reference may hold. Anything else (a space, "<", a
# quote, non-ASCII) must be percent-encoded, and "%" must start such an escape.
_URI_CHARS = re.compile(r"(?:[A-Za-z0-9\-._~:/?#\[\]@!$&'()*+,;=]|%[0-9A-Fa-f]{2})+")


def check_uri(uri, what):
    """Refuse a URI that is not an RFC 3986 URI reference, before it is signed into the manifest."""
    if not _URI_CHARS.fullmatch(uri):
        bad = next((c for c in uri if not re.fullmatch(r"[A-Za-z0-9\-._~:/?#\[\]@!$&'()*+,;=%]", c)), None)
        why = (f'{bad!r} must be percent-encoded' if bad is not None else
               'an empty URI' if not uri else '"%" must start a %XX escape')
        raise ReleaseError(f'{what} {uri!r} is not a URI (RFC 3986): {why}')
    if uri.count('#') > 1:
        raise ReleaseError(f'{what} {uri!r} is not a URI (RFC 3986): more than one "#"')
    # the characters are fine, but the parts may not be: "http://[not-ip]/fw.bin" holds a bracketed
    # host that is no IP literal, which urlsplit refuses (and payload_path would raise on)
    try:
        parts = _split(uri)
        parts.port                      # raises on a port that is not a number up to 65535
    except ValueError as e:
        raise ReleaseError(f'{what} {uri!r} is not a URI (RFC 3986): {e}') from None
    if parts.netloc.count('@') > 1:
        # userinfo ends at the one "@" (section 3.2.1): another must be %40, or parsers disagree on
        # the host (user@one@host is "one@host" to some, "host" to others). The authority only: an
        # "@" in the query or fragment is fine
        raise ReleaseError(f'{what} {uri!r} is not a URI (RFC 3986): more than one "@" in the authority; '
                           'write an "@" in the user name as %40')
    # a relative reference cannot have ":" in its first segment (section 4.2): "1abc:fw.bin" reads
    # as a scheme to a strict parser
    if not parts.scheme and not uri.startswith('/') and ':' in parts.path.split('/')[0]:
        raise ReleaseError(f'{what} {uri!r} is not a URI (RFC 3986): a relative reference cannot have ":" in its '
                           'first segment; start it with "./"')
    # "[" and "]" are gen-delims that only bracket an IP literal host (section 3.2.2)
    if any(ch in part for ch in '[]' for part in (parts.path, parts.query, parts.fragment)):
        raise ReleaseError(f'{what} {uri!r} is not a URI (RFC 3986): "[" and "]" only enclose an IP literal '
                           'host; percent-encode them elsewhere (%5B, %5D)')


def _text(block, names, what):
    """A text map: {language: {field name: text}}, field names turned into their keys."""
    block = {k: v for k, v in block.items() if not k.startswith('_')} if isinstance(block, dict) else block
    if not isinstance(block, dict) or not all(isinstance(v, dict) for v in block.values()):
        raise ReleaseError(f'{what} maps a language tag to an object of fields')
    out = {}
    for lang, fields in block.items():
        if not _LANGUAGE_TAG.fullmatch(lang):
            raise ReleaseError(f'{what}: {lang!r} is not a language tag such as "en" or "en-US" '
                               '(draft section 8.4.4, tag38-ltag: letters, then "-" and letters or digits)')
        out[lang] = {}
        for k, v in fields.items():
            if k.startswith('_'):
                continue                # a comment
            if k not in names:
                raise ReleaseError(f'{what}: unknown field "{k}", use one of {", ".join(names)}')
            if not isinstance(v, str):
                raise ReleaseError(f'{what}: "{k}" is text, not {_type_name(v)}')
            out[lang][names[k]] = v
    return out


def _payload(c, where, path, enc, digest_alg=codes.SHA256):
    """A Component for one image: read from "file", or given by "digest" and "size".

    A component given by digest may leave out "uri": nothing is installed, and the image already
    on the device is only checked or invoked, as in secure boot.
    """
    has_file, has_digest = 'file' in c, 'digest' in c or 'size' in c
    if has_file == has_digest:
        raise ReleaseError(f'{where} has no "file"' if not has_file else
                           f'{where}: give "file", or "digest" and "size", not both')
    uri = c.get('uri')
    if uri is not None:
        check_uri(uri, f'{where}: "uri"')
    if has_digest:
        if 'digest' not in c or 'size' not in c:
            raise ReleaseError(f'{where}: "digest" and "size" go together')
        size = c['size']
        if uri is not None and uri.startswith('#') or c.get('prefetch'):
            raise ReleaseError(f'{where}: a payload carried in the envelope needs its "file"')
        if enc is not None:
            raise ReleaseError(f'{where}: encryption needs the payload "file"; '
                               'add "encrypt": false to carry a digest only')
        return Component(id=[], data=b'', uri=uri, digest_alg=digest_alg, image_size=size,
                         image_digest=_hex(c['digest'], codes.DIGEST_BYTES[digest_alg], f'{where} digest'))
    if uri is None:
        raise ReleaseError(f'{where} has no "uri": a payload file is there to be fetched')
    try:
        plain = open(path(c['file']), 'rb').read()
    except OSError as e:
        raise ReleaseError(f'{where}: cannot read {c["file"]} ({e.strerror})') from None
    data, info = plain, None
    if enc is not None:
        salt = os.urandom(enc['salt_len']) if enc['salt_len'] else None
        out = encrypt_payload(plain, enc['recipient'], enc['content_alg'], enc['kw_alg'], enc['kid'], salt=salt)
        data, info = out.ciphertext, out.info
    return Component(id=[], data=data, uri=uri, digest_alg=digest_alg,
                     enclose=uri is not None and (uri.startswith('#') or bool(c.get('prefetch', False))),
                     plain=plain if info is not None else None, encryption_info=info)


def _split(uri):
    """urllib.parse.urlsplit, which takes an IPvFuture host only with a lowercase "v": RFC 3986
    section 3.2.2 lets it be either, so [V1.x] is read as [v1.x]."""
    return urllib.parse.urlsplit(re.sub(r'^((?:[A-Za-z][A-Za-z0-9+.-]*:)?//(?:[^/?#@\[]*@)?\[)V', r'\1v', uri))


def _resource(uri):
    """The URI as a resource is named, for comparison (RFC 3986 sections 6.2.2 and 6.2.3): one key
    for every spelling of one resource, and different keys for different ones.

    A tuple, not a string rebuilt from its parts: urlunsplit reads ./urn:b back as urn:b, and .//x
    as /x. Scheme and host are compared without case, escapes of unreserved characters decoded and
    the hex of the others in upper case, dot segments removed (the leading ".." of a relative path
    kept), a default or empty port dropped, an empty path after a host taken as "/", and an IPv6
    literal in its RFC 5952 form. The fragment is never sent to the server (section 3.5), so it is
    dropped; an empty query is kept apart from none. A reference into the envelope (#name) is an
    exact map key."""
    if uri.startswith('#'):
        return ('#', uri)
    try:
        parts = _split(uri)
        port = parts.port
    except ValueError:
        return ('?', uri)
    scheme = parts.scheme.lower()
    rest = uri[len(parts.scheme) + 1:] if parts.scheme else uri
    has_authority = rest.startswith('//')
    user, at, hostport = parts.netloc.rpartition('@')
    host = hostport[:hostport.index(']') + 1] if hostport.startswith('[') and ']' in hostport else \
        hostport.rsplit(':', 1)[0] if ':' in hostport else hostport
    # a reg-name is case-insensitive, its escapes of unreserved characters too (%63dn is cdn)
    host = _ipv6_canonical(_unreserved(host).lower())
    # the port as a number, so 08080 is 8080; the scheme's default, or an empty one, is none (6.2.3)
    port = None if port is None or port == _DEFAULT_PORTS.get(scheme) else str(port)
    path = _without_dot_segments(_unreserved(parts.path))
    if has_authority:
        path = path or '/'              # http://h is http://h/ (section 6.2.3)
    has_query = '?' in uri.split('#', 1)[0]
    return (scheme, has_authority, _unreserved(user) if at else None, host, port, path,
            _unreserved(parts.query) if has_query else None)


def _ipv6_canonical(host):
    """[2001:0db8:0:0::1] as [2001:db8::1] (RFC 5952): one address, one resource."""
    if not (host.startswith('[') and host.endswith(']')):
        return host
    try:
        return f'[{ipaddress.IPv6Address(host[1:-1]).compressed}]'
    except ValueError:
        return host                     # an IPvFuture or zone literal: compared as written


def _without_dot_segments(path):
    """remove_dot_segments of RFC 3986 section 5.2.4, for comparison only. In a relative path the
    ".." that climb above its start stay, since they depend on the base: a/../../fw.bin is ../fw.bin."""
    if '.' not in path:
        return path
    out, rooted = [], path.startswith('/')
    segments = path.split('/')[1:] if rooted else path.split('/')
    for i, seg in enumerate(segments):
        last = i == len(segments) - 1
        if seg == '.':
            if last:
                out.append('')
        elif seg == '..':
            if out and out[-1] != '..':
                out.pop()
            elif not rooted:
                out.append('..')        # above where the path starts: resolved against the base
            if last:
                out.append('')
        else:
            out.append(seg)
    path = '/'.join(out)
    if not rooted and path.startswith('/'):
        # an empty first segment (.//x): kept apart from the absolute /x, as RFC 3986 section 5.3
        # writes it, with "./" in front
        path = './' + path
    return ('/' if rooted else '') + path


_DEFAULT_PORTS = {'http': 80, 'https': 443, 'coap': 5683, 'coaps': 5684}
_UNRESERVED = frozenset('ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~')


def _unreserved(s):
    """Percent-encoded unreserved characters decoded (RFC 3986 section 6.2.2.2), and the hex of
    every other escape in upper case (section 6.2.2.1): %7E and ~ are one character, %2F is not /."""
    def one(m):
        ch = chr(int(m.group(1), 16))
        return ch if ch in _UNRESERVED else m.group(0).upper()
    return re.sub(r'%([0-9A-Fa-f]{2})', one, s)


def _signing_key_is_no_device_key(signers, enc):
    """Refuse a device decryption key that is also a signing key. The device's private key is
    built into the firmware (keygen --scalar), and whoever extracts it could then sign updates."""
    recipient = enc.get('recipient') if enc else None
    if recipient is None or isinstance(recipient, (bytes, bytearray)):
        return                          # AES-KW alone: a shared secret, never a signing key
    theirs = keys.anchor(recipient)
    for s in signers:
        # every kind: a 32-byte Ed25519 anchor read as an X25519 recipient is the same bytes
        if not s.is_mac and keys.anchor(keys.public_of(s.key)) == theirs:
            raise ReleaseError('encryption.recipient is the public half of a signing key: the device keeps its '
                               'decryption key in the firmware, and whoever extracts it could sign updates. '
                               'Make the device key apart with keygen --type p256, p384 or x25519')


def _one_resource_per_uri(components):
    """A URI names one resource, so every payload that uses it must expect the same bytes.

    The envelope carries integrated payloads in a map keyed by URI, and a server returns one file
    for one URI: two different payloads under one URI would leave one component with a digest
    that can never match, and the update could never install. The same bytes under one URI are
    fine: carried once, or hosted once.
    """
    by_uri = {}
    for n, comp in enumerate(components):
        for i, p in enumerate(comp.payloads):
            if p.uri is not None:
                where = f'component {n + 1}' + (f' slot {i}' if comp.slots else '')
                by_uri.setdefault(_resource(p.uri), []).append((where, p))
    for uri, users in by_uri.items():
        if len(users) < 2:
            continue
        names = f'{users[0][0]} and {users[1][0]} both use {users[0][1].uri!r}'
        if any(p.enclose for _, p in users) and not all(p.enclose for _, p in users):
            raise ReleaseError(f'{names}, one carried in the envelope and one fetched; give each its own URI')
        if any(p.encryption_info is not None for _, p in users):
            raise ReleaseError(f'{names}, and it is encrypted: every encrypted payload has its own ciphertext, '
                               'so give each its own URI')
        ref = users[0][1]
        for where, p in users[1:]:
            # a file and a digest-only payload are the same when the file has that digest and size
            both_files = p.image_digest is None and ref.image_digest is None
            same = p.data == ref.data if both_files else \
                (p.digest_alg, p.digest_value, p.size) == (ref.digest_alg, ref.digest_value, ref.size)
            if not same:
                raise ReleaseError(f'{users[0][0]} and {where} both use {users[0][1].uri!r} with different contents; '
                                   'one URI is one file: give each its own URI')


# ---------- the shape of a release description ----------
#
# Every key a release description may hold, per object, and the type of its value. An unknown key
# is refused, not ignored: a typo such as "encryptoin" would otherwise ship the release in the
# clear without a word. A key that starts with "_" is a comment and is skipped.

TOP_KEYS = {'sequence_number', 'vendor', 'vendor_pen', 'class', 'class_id', 'reference_uri', 'text',
            'components', 'sever_install', 'signing', 'profile', 'encryption', 'staging', 'digest'}
COMPONENT_KEYS = {'id', 'file', 'uri', 'digest', 'size', 'skip_if_installed', 'fetch_args', 'invoke', 'text',
                  'slots', 'encrypt', 'prefetch'}
SLOT_KEYS = {'file', 'uri', 'digest', 'size', 'prefetch'}
SIGNING_KEYS = {'keys', 'key', 'alg', 'kid'}
ENCRYPTION_KEYS = {'recipient', 'kek', 'content', 'key_wrap', 'kid', 'salt'}
UINT64_MAX = 2 ** 64 - 1                # a CBOR uint, and the device's uint64_t
MAX_SEQUENCE = UINT64_MAX

# A null value means "not given" for these keys only; anywhere else it is refused.
NULL_MEANS_ABSENT = {'encryption', 'text', 'reference_uri'}

_TYPE_NAMES = {str: 'text', bool: 'true or false', int: 'a whole number', list: 'a list', dict: 'an object'}


def _type_name(value):
    if value is None:
        return 'null'
    if isinstance(value, bool):
        return 'true/false'
    if isinstance(value, float):
        return 'a fractional number'
    names = {str: 'text', int: 'a whole number', list: 'a list', dict: 'an object'}
    return names.get(type(value), type(value).__name__)


def _known_keys(obj, allowed, where):
    """Refuse a key not in allowed, naming the closest allowed one."""
    for k in obj:
        if k.startswith('_') or k in allowed:
            continue
        near = difflib.get_close_matches(k, sorted(allowed), 1, 0.6)
        hint = f'; did you mean "{near[0]}"?' if near else f'; use one of {", ".join(sorted(allowed))}'
        raise ReleaseError(f'unknown key "{k}" in {where}{hint}')


def _typed(obj, where, **types):
    """Check that each key given in obj has the type named for it. bool is never taken for int."""
    for key, want in types.items():
        if key not in obj:
            continue
        v = obj[key]
        if v is None and key in NULL_MEANS_ABSENT and where == 'the release description':
            continue
        ok = isinstance(v, want) and not (want is int and isinstance(v, bool))
        if not ok:
            raise ReleaseError(f'"{key}" in {where} is {_TYPE_NAMES[want]}, not {_type_name(v)}')


def _count(obj, key, where, lo=0, hi=None):
    if key in obj:
        _typed(obj, where, **{key: int})
        if obj[key] < lo or (hi is not None and obj[key] > hi):
            raise ReleaseError(f'"{key}" in {where} is between {lo} and {hi}' if hi is not None else
                               f'"{key}" in {where} is {lo} or more')


def _identifier(value, what):
    if not isinstance(value, list) or not value:
        raise ReleaseError(f'{what} is a non-empty list of identifier parts, not '
                           f'{"an empty list" if value == [] else _type_name(value)}')


def auto_utc():
    """The sequence number for "auto-utc": seconds since 1970, and where they came from.

    SOURCE_DATE_EPOCH, the variable reproducible builds use (reproducible-builds.org), wins over
    the clock, so the same release description builds the same envelope. The clock is the last
    resort: two builds in one second get the same number, and a clock set ahead raises the
    devices' anti-rollback floor until the real date catches up. Use explicit numbers for releases.

    SOURCE_DATE_EPOCH is usually the time of the last commit. A fix built later from an older
    branch then gets a lower number than a release already out, and devices refuse it: with
    auto-utc, give the floor with --min-seq or --build-dir.
    """
    env = os.environ.get('SOURCE_DATE_EPOCH')
    if env is not None:
        if not re.fullmatch(r'[0-9]+', env.strip()) or int(env) > MAX_SEQUENCE:
            raise ReleaseError(f'SOURCE_DATE_EPOCH is {env!r}: it must be seconds since 1970, a whole number')
        return int(env), 'auto-utc from SOURCE_DATE_EPOCH'
    return int(time.time()), 'auto-utc from the system clock'


def check_spec(spec):
    """Refuse a release description with an unknown key or a value of the wrong type, before
    anything is read, hashed or signed. Only the shape is checked here; from_spec checks what the
    values mean."""
    top = 'the release description'
    _known_keys(spec, TOP_KEYS, top)
    _typed(spec, top, vendor=str, class_id=str, reference_uri=str, text=dict, components=list,
           sever_install=bool, signing=dict, profile=str, encryption=dict, digest=str)
    _typed(spec, top, **{'class': str})
    if 'sequence_number' not in spec:
        raise ReleaseError('"sequence_number" is required: the anti-rollback counter, a whole number above the '
                           'one the devices have installed. "auto-utc" takes the time instead, see the docs')
    seq = spec['sequence_number']
    if seq != 'auto-utc':
        if not isinstance(seq, int) or isinstance(seq, bool):
            raise ReleaseError(f'"sequence_number" is a whole number or "auto-utc", not {_type_name(seq)}')
        if not 0 <= seq <= MAX_SEQUENCE:
            raise ReleaseError(f'"sequence_number" is between 0 and {MAX_SEQUENCE}')
    _count(spec, 'vendor_pen', top, 0, ids.MAX_PEN)
    if 'vendor' in spec and 'vendor_pen' in spec:
        raise ReleaseError('give "vendor" (a domain) or "vendor_pen" (an enterprise number), not both')
    if spec.get('encryption') == {}:
        raise ReleaseError('"encryption" is empty: name the device key with "recipient" or "kek", '
                           'or leave "encryption" out for a release in the clear')
    if 'staging' in spec:
        _identifier(spec['staging'], '"staging"')

    signing = spec.get('signing')
    if signing is not None:
        where = '"signing"'
        _known_keys(signing, SIGNING_KEYS, where)
        _typed(signing, where, keys=list, key=str, alg=str, kid=str)
        if 'keys' in signing and 'key' in signing:
            raise ReleaseError('give "keys" (a list) or "key" (one file) in "signing", not both')
        if 'keys' in signing and not all(isinstance(k, str) for k in signing['keys']):
            raise ReleaseError('"keys" in "signing" is a list of key file names')

    enc = spec.get('encryption')
    if enc is not None:
        where = '"encryption"'
        _known_keys(enc, ENCRYPTION_KEYS, where)
        _typed(enc, where, recipient=str, kek=str, content=str, key_wrap=str, kid=str)
        _count(enc, 'salt', where, 0, 64)

    for n, c in enumerate(spec.get('components') or []):
        where = f'component {n + 1}'
        if not isinstance(c, dict):
            raise ReleaseError(f'{where} is an object of keys and values, not {_type_name(c)}')
        _known_keys(c, COMPONENT_KEYS, where)
        if 'id' in c:
            _identifier(c['id'], f'"id" of {where}')
        _typed(c, where, file=str, uri=str, digest=str, skip_if_installed=bool, fetch_args=str, invoke=bool,
               text=dict, slots=list, encrypt=bool, prefetch=bool)
        _count(c, 'size', where, 0, UINT64_MAX)
        for i, slot in enumerate(c.get('slots') or []):
            sw = f'{where} slot {i}'
            if not isinstance(slot, dict):
                raise ReleaseError(f'{sw} is an object of keys and values, not {_type_name(slot)}')
            extra = set(slot) & (COMPONENT_KEYS - SLOT_KEYS)
            if extra:
                k = sorted(extra)[0]
                raise ReleaseError(f'"{k}" in {sw} belongs on the component, beside "slots"')
            _known_keys(slot, SLOT_KEYS, sw)
            _typed(slot, sw, file=str, uri=str, digest=str, prefetch=bool)
            _count(slot, 'size', sw, 0, UINT64_MAX)


def from_spec(spec, base_dir='.', key_paths=None, alg=None, min_seq=0, profile=None):
    """A Release from a parsed release.json. Relative paths resolve against base_dir."""
    inputs = []

    def path(p):
        full = p if os.path.isabs(p) else os.path.join(base_dir, p)
        inputs.append(full)
        return full

    check_spec(spec)
    if 'components' not in spec:
        raise ReleaseError('release description has no "components"')
    if ('class' in spec) == ('class_id' in spec):
        raise ReleaseError('release description has no "class"' if 'class' not in spec else
                           'give "class" (a name to hash) or "class_id" (the 16-byte UUID in hex), not both')
    if not spec.get('vendor') and 'vendor_pen' not in spec:
        raise ReleaseError('release description needs "vendor" (a domain) or "vendor_pen" (an enterprise number)')
    # The identifiers are hashed from these words, so a value of another type would hash to
    # something nobody meant. Quote a name a parser could read as a number or a boolean.
    comps = spec['components'] or []
    if not comps:
        raise ReleaseError('no components')
    if len(comps) > MAX_COMPONENTS:
        raise ReleaseError(f'more than {MAX_COMPONENTS} components')
    seq, seq_source = spec['sequence_number'], 'given'
    if seq == 'auto-utc':
        seq, seq_source = auto_utc()
    if seq < min_seq:
        raise ReleaseError(f'sequence number {seq} is below the floor {min_seq}')

    if 'vendor_pen' in spec:
        vendor = ids.pen(spec['vendor_pen'])
        klass = ids.pen_class_uuid(spec['vendor_pen'], spec['class']).bytes if 'class' in spec else None
    else:
        vendor = ids.vendor_uuid(spec['vendor']).bytes
        klass = ids.class_uuid(ids.vendor_uuid(spec['vendor']), spec['class']).bytes if 'class' in spec else None
    if 'class_id' in spec:
        klass = _hex(spec['class_id'], 16, 'class_id')
    profile_name = profile or spec.get('profile')
    if profile_name is not None and profile_name not in codes.ALL_PROFILES:
        raise ReleaseError(f'profile must be one of {", ".join(codes.ALL_PROFILES)}')
    prof = codes.ALL_PROFILES.get(profile_name)
    digest_name = spec.get('digest', 'SHA-256')
    if digest_name not in codes.DIGEST_ALGS:
        raise ReleaseError(f'"digest" must be one of {", ".join(codes.DIGEST_ALGS)}, not {digest_name!r}')
    digest_alg = codes.DIGEST_ALGS[digest_name]
    if prof is not None and digest_alg != codes.SHA256:
        raise ReleaseError(f'profile {profile_name} digests with SHA-256, not {digest_name}')
    enc = _encryption(spec.get('encryption'), path, prof)
    components = []
    for n, c in enumerate(comps):
        if 'id' not in c:
            raise ReleaseError(f'component {n + 1} has no "id"')
        cid = [_id_part(p, n) for p in c['id']]
        if c.get('encrypt') is True and enc is None:
            # asked for in so many words: building it in plaintext would pass for a protected release
            raise ReleaseError(f'component {n + 1} sets "encrypt": true, but the release has no "encryption" block')
        encrypt = enc if c.get('encrypt', True) else None
        if 'slots' in c:
            for k in ('file', 'uri', 'digest', 'size'):
                if k in c:
                    raise ReleaseError(f'component {n + 1}: "{k}" goes inside each slot, not beside "slots"')
            slots = c['slots']
            if not isinstance(slots, list) or len(slots) < 2 or not all(isinstance(s, dict) for s in slots):
                raise ReleaseError(f'component {n + 1}: "slots" is a list of two or more objects')
            # a component's prefetch is the default for each of its slots
            default = {'prefetch': c['prefetch']} if 'prefetch' in c else {}
            parts = [_payload({**default, **s}, f'component {n + 1} slot {i}', path, encrypt, digest_alg)
                     for i, s in enumerate(slots)]
            if len({p.uri is None for p in parts}) != 1:
                raise ReleaseError(f'component {n + 1}: give every slot a "uri", or none of them')
            comp = Component(id=cid, data=b'', uri=None, slots=parts)
        else:
            comp = _payload(c, f'component {n + 1}', path, encrypt, digest_alg)
            comp.id = cid
        comp.skip_if_installed = bool(c.get('skip_if_installed', False))
        comp.fetch_args = _part(c['fetch_args']) if 'fetch_args' in c else None
        comp.invoke = bool(c.get('invoke', False))
        if c.get('text'):
            comp.text = _text(c['text'], codes.COMPONENT_TEXT_KEYS, f'component {n + 1} text')
        if comp.skip_if_installed and all(p.uri is None for p in comp.payloads):
            raise ReleaseError(f'component {n + 1}: skip_if_installed needs a "uri" to install from')
        components.append(comp)
    seen = set()
    for c in components:
        if tuple(c.id) in seen:
            raise ReleaseError(f'component {c.id} is listed twice')
        seen.add(tuple(c.id))
    _one_resource_per_uri(components)

    signing = spec.get('signing', {}) or {}
    paths = key_paths or signing.get('keys') or ([signing['key']] if signing.get('key') else [])
    if not paths:
        raise ReleaseError('no signing key: set signing.keys in the release or pass --key')
    # only an absent value falls back: an empty one is refused below, not taken for the default
    alg_name = next((v for v in (alg, signing.get('alg')) if v is not None),
                    _name_of(codes.AUTH_ALGS, prof['auth']) if prof else None)
    if alg_name is not None and alg_name not in codes.AUTH_ALGS:
        raise ReleaseError(f'signing.alg must be one of {", ".join(codes.AUTH_ALGS)}')
    kid = signing.get('kid')
    signers = [_signer(path(p) if key_paths is None else (inputs.append(p) or p), alg_name, kid) for p in paths]
    _signing_key_is_no_device_key(signers, enc)
    if prof is not None:
        algs = {s.alg for s in signers}
        if algs != {prof['auth']}:
            raise ReleaseError(f'profile {profile_name} authenticates with '
                               f'{codes.ALG_NAMES[prof["auth"]]}, but the keys make '
                               f'{", ".join(codes.ALG_NAMES[a] for a in sorted(algs))}')
        if not any(c.encrypted for c in components):
            # every profile names its encryption: an envelope with nothing encrypted fits none of them
            raise ReleaseError(f'profile {profile_name} encrypts payloads, and nothing in this release is '
                               'encrypted: add an "encryption" block, or leave the profile out')
        if enc is not None and (enc['key_exchange'], enc['kw_alg'], enc['content_alg']) != \
                (prof['key_exchange'], prof['key_wrap'], prof['content']):
            raise ReleaseError(f'profile {profile_name} encrypts with {prof["key_exchange"]}, '
                               f'{codes.ALG_NAMES[prof["key_wrap"]]}, {codes.ALG_NAMES[prof["content"]]}; '
                               f'the encryption block gives {enc["key_exchange"]}, '
                               f'{codes.ALG_NAMES[enc["kw_alg"]]}, {codes.ALG_NAMES[enc["content_alg"]]}')

    text = _text(spec['text'], codes.TEXT_KEYS, 'text') if spec.get('text') else None
    for c in components:
        for lang, fields in (c.text or {}).items():
            text = text or {}
            text.setdefault(lang, {})[tuple(c.id)] = fields

    staging = None
    if any(c.encrypted for c in components):
        given = spec.get('staging', DEFAULT_STAGING)    # a non-empty list, checked by check_spec
        staging = [_id_part(p, len(components)) for p in given]
        if tuple(staging) in seen:
            raise ReleaseError(f'"staging" {given} is also the identifier of a component')
        if len(components) + 1 > MAX_COMPONENTS:
            raise ReleaseError(f'more than {MAX_COMPONENTS} components with the staging component')
    elif 'staging' in spec:
        raise ReleaseError('"staging" is where encrypted payloads are fetched to, and nothing is encrypted')

    if spec.get('reference_uri') is not None:
        check_uri(spec['reference_uri'], '"reference_uri"')
    return Release(sequence_number=seq,
                   vendor=vendor,
                   class_id=klass, components=components, reference_uri=spec.get('reference_uri'),
                   text=text, signers=signers, profile=profile_name,
                   sever_install=bool(spec.get('sever_install', False)), staging=staging,
                   sequence_source=seq_source, inputs=inputs, digest_alg=digest_alg)


# Names Windows keeps for devices, with or without an extension, in any case. A payload folder is
# often built on one system and served from another, so these rules hold on every system.
# COM and LPT take the superscript digits 1 to 3 too (U+00B9, U+00B2, U+00B3).
_SUP = '\u00b9\u00b2\u00b3'
# COM and LPT take 1 to 9 and the superscripts, as Microsoft's "Naming Files" lists them: COM0 is free
# Win32 drops the spaces before an extension, so "CON .bin" is the device too
_WINDOWS_RESERVED = re.compile(rf'(CON|PRN|AUX|NUL|COM[1-9{_SUP}]|LPT[1-9{_SUP}]|CONIN\$|CONOUT\$) *(\..*)?',
                               re.IGNORECASE)


def _segment_problem(seg):
    """Why seg cannot be one part of a payload path, or None."""
    if seg in ('', '.', '..'):
        return f'"{seg}" is not a file or folder name' if seg else 'an empty part ("//")'
    for ch, what in (('/', 'an encoded "/" (%2F)'), ('\\', '"\\", a folder separator on Windows'),
                     (':', '":", a drive or stream on Windows'), ('\x00', 'a NUL byte')):
        if ch in seg:
            return f'{what} is not allowed in a payload path'
    bad = next((ch for ch in '<>"|?*' if ch in seg), None)
    if bad is not None:
        return f'"{bad}" cannot be in a file name on Windows'
    if any(ord(c) < 32 or c == '\x7f' for c in seg):
        return 'a control character is not allowed in a payload path'
    if any(unicodedata.category(c) == 'Cn' for c in seg):
        # unassigned in this Python's Unicode tables, so the case-folded comparison of names cannot
        # know which other name a file system takes it for (macOS folds some of them already)
        return 'a character unassigned in Unicode is not allowed in a payload path'
    if seg[-1] in '. ':
        return f'"{seg}" ends with a dot or a space, which Windows drops'
    if _WINDOWS_RESERVED.fullmatch(seg):
        return f'"{seg}" is a device name on Windows'
    return None


def payload_path(uri):
    """Where the payload of a URI goes inside a payload directory, as a relative path.

    A relative URI keeps its path, so the directory mirrors the server layout the device resolves
    against. An absolute URI keeps the path after its host, and a URI with no path, such as
    ble://f1.bin, uses its host part as the file name. Percent-escapes are decoded, as a server
    decodes them when it maps the request to a file: my%20app.bin is the file "my app.bin".

    Only a path that stays inside the directory on every system is accepted: no "..", and none of
    "\\" or ":" (a separator and a drive on Windows), Windows device names, or names ending in a dot
    or a space. The path is checked after decoding, so %2e%2e is "..".
    """
    # from the comparison key, so every spelling of one resource is one file, and dot segments,
    # escapes, case and ports are worked out once (_resource)
    key = _resource(uri)
    if key[0] in ('#', '?'):
        raise ReleaseError(f'URI {uri!r} does not name a file to write' +
                           (': it does not parse' if key[0] == '?' else ''))
    _, has_authority, user, host, port, path, _ = key
    if has_authority and path == '/':
        # no path: the file named after its host part (ble://f1.bin), which a port's ":" refuses
        name = (f'{user}@' if user is not None else '') + host + (f':{port}' if port else '')
    else:
        # only the one slash that starts the path: https://host//fw.bin has an empty first segment,
        # which the segment checks refuse, rather than the file fw.bin
        name = path[1:] if path.startswith('/') else path
    if not name:
        raise ReleaseError(f'URI {uri!r} does not name a file to write')
    if name.endswith('/'):
        raise ReleaseError(f'URI {uri!r} names a folder, not a file to write')
    try:
        segments = [urllib.parse.unquote(s, errors='strict') if '%' in s else s for s in name.split('/')]
    except UnicodeDecodeError:
        raise ReleaseError(f'URI {uri!r} does not name a file to write: a %-escape that is not UTF-8') from None
    for seg in segments:
        why = _segment_problem(seg)
        if why:
            raise ReleaseError(f'URI {uri!r} does not name a file to write: {why}')
    return os.path.join(*segments)


def payload_file(folder, uri):
    """The file for uri inside folder, refused if it would resolve outside folder, through a
    symbolic link inside it for example."""
    dest = os.path.join(folder, payload_path(uri))
    root = os.path.realpath(folder)
    try:
        inside = os.path.commonpath([root, os.path.realpath(dest)]) == root
    except ValueError:                  # Windows: a link to another drive or share has no common path
        inside = False
    if not inside:
        raise ReleaseError(f'URI {uri!r}: {dest} resolves outside {folder}')
    return dest


def fetched_payloads(r, with_uri=False, names=True):
    """(relative path, bytes, encrypted) for every payload the device fetches by URI, as the device
    receives it; with_uri adds the URI as a fourth item.

    The local file names are worked out, and two that collide refused, only with names: a release
    that writes no payload files may well use fw.bin?board=a and fw.bin?board=b. Without, the
    path is None.

    An encrypted payload is the ciphertext, which exists only in this build: a fresh content key
    is made for every release, so the plaintext file next to the release description is not what
    the device can decrypt.
    """
    out, uris = [], set()
    for c in (p for comp in r.components for p in comp.payloads):
        if c.enclose or c.uri is None or c.image_digest is not None:
            continue                    # carried in the envelope, not installed, or hosted elsewhere
        # named, and refused, for every URI before the duplicates go: a second spelling of one
        # resource must not escape the checks by being skipped
        name = payload_path(c.uri) if names else None
        if _resource(c.uri) in uris:
            continue                    # the same file for another component, checked by from_spec
        uris.add(_resource(c.uri))
        out.append((name, c.data, c.encryption_info is not None, c.uri))

    def folded(name):
        # case-folded: on macOS and Windows, A.bin and a.bin are one file, and so they are on many
        # servers. And NFC-normalized: macOS takes café in its composed (U+00E9) and decomposed
        # (e + U+0301) spellings for one name. NFC again after casefold, which can undo it.
        return unicodedata.normalize('NFC', unicodedata.normalize('NFC', name).casefold())
    seen, folders = {}, {}
    for name, *_ in (out if names else []):
        key = folded(name)
        if key in seen:
            same = ('the same file name' if seen[key] == name else
                    f'file names that differ only in case or Unicode normalization ({seen[key]}, {name})')
            raise ReleaseError(f'two components fetch {same}')
        parts = name.split(os.sep)
        prefixes = [folded(os.sep.join(parts[:n])) for n in range(1, len(parts))]
        # a file that another payload needs as a folder (a and a/x): one of them cannot be written
        clash = next((seen[p] for p in prefixes if p in seen), None) or folders.get(key)
        if clash is not None:
            raise ReleaseError(f'two components fetch {clash} and {name}: one needs the other as a folder')
        seen[key] = name
        for p in prefixes:
            folders.setdefault(p, name)
    return out if with_uri else [item[:3] for item in out]


def _no_duplicate_keys(pairs):
    """A JSON object, refusing a key given twice. Python's json keeps the last value silently, so
    a release could sign something other than what its author read at the top of the file."""
    out = {}
    for k, v in pairs:
        if k in out:
            raise ReleaseError(f'the key "{k}" appears twice in one object of the release description')
        out[k] = v
    return out


def read_spec(path):
    """A release description from a JSON file.

    JSON is the only format. It is in the standard library, so the tool has one dependency
    less, and every value means exactly what it looks like. A YAML 1.1 parser read the plain
    word no as False, so `class: no` silently produced the identifier of an empty string, which
    no device matched.
    """
    try:
        text = open(path, encoding='utf-8').read()
    except OSError as e:
        raise ReleaseError(f'cannot read {path} ({e.strerror})') from None
    except UnicodeDecodeError as e:
        raise ReleaseError(f'{path} is not UTF-8 text (byte {e.start}); a release description is JSON') from None
    try:
        spec = json.loads(text, object_pairs_hook=_no_duplicate_keys)
    except json.JSONDecodeError as e:
        hint = ''
        if path.lower().endswith(('.yml', '.yaml')):
            hint = '. A release description is JSON, and YAML is no longer read'
        raise ReleaseError(f'{path}: not valid JSON ({e}){hint}') from None
    if not isinstance(spec, dict):
        raise ReleaseError(f'{path}: not a release description')
    _encodable(spec, path)
    return spec


def _encodable(value, path):
    """Refuse a string UTF-8 cannot encode: JSON reads an escaped lone surrogate (\\ud800) into one,
    and it would raise UnicodeEncodeError once a vendor, an identifier or a URI is encoded."""
    stack = [value]
    while stack:
        v = stack.pop()
        if isinstance(v, dict):
            stack += list(v) + list(v.values())
        elif isinstance(v, list):
            stack += v
        elif isinstance(v, str):
            try:
                v.encode('utf-8')
            except UnicodeEncodeError as e:
                raise ReleaseError(f'{path}: the string {v!r} holds a lone surrogate ({e.object[e.start]!r}), '
                                   'which is no Unicode text') from None


def load(path, key_paths=None, alg=None, min_seq=0, profile=None):
    return from_spec(read_spec(path), os.path.dirname(os.path.abspath(path)), key_paths, alg, min_seq, profile)


def sequences(r):
    """The shared, install, validate and invoke command sequences for a release.

    Draft section 6.3: with more than one component, every sequence begins with set-component-index.
    The shared sequence sets each component's identity and image parameters, then checks vendor and
    class for all of them. Install fetches each one, or skips it when the image already matches.

    An encrypted payload is never decrypted by the fetch. Following the encryption draft (section 4,
    Figures 14 and 15) it is fetched as ciphertext into the staging component and checked there
    against the digest of the ciphertext, so nothing unverified is decrypted, which matters for
    AES-CTR; then suit-directive-copy decrypts it into its component, where the plaintext digest is
    checked. Validate leaves the staging component out: it holds nothing once installed.
    """
    comps = r.components
    st = len(comps) if r.staging else None
    multi = len(comps) + (1 if r.staging else 0) > 1
    ident = {codes.P_VENDOR: r.vendor, codes.P_CLASS: r.class_id}
    shared = []
    for i, c in enumerate(comps):
        if multi:
            shared += [codes.SET_INDEX, i]
        if c.slots:
            shared += [codes.OVERRIDE, ident, codes.TRY_EACH, _slot_branches(c, _image_params)]
        else:
            shared += [codes.OVERRIDE, {**ident, **_image_params(c)}]
    if r.staging:
        # The staging component is not the device's own image: like Appendix B, the vendor and
        # class are checked on the real components only, one index at a time (an index list is
        # valid but some parsers, libcsuit among them, refuse it)
        for i in range(len(comps)):
            shared += [codes.SET_INDEX, i, codes.COND_VENDOR, codes.REP_ALL, codes.COND_CLASS, codes.REP_ALL]
    else:
        if multi:
            shared += [codes.SET_INDEX, True]
        shared += [codes.COND_VENDOR, codes.REP_ALL, codes.COND_CLASS, codes.REP_ALL]

    # Every encrypted payload is fetched into the one staging component, and override-parameters
    # never removes a parameter: fetch-arguments set for one fetch would go out with the next.
    # When any of them has fetch-arguments, each staged fetch sets its own, empty when it has none.
    reset_args = any(c.encrypted and c.fetch_args is not None for c in comps)
    install = []
    for i, c in enumerate(comps):
        if all(p.uri is None for p in c.payloads):
            continue                    # nothing to fetch: the image is only checked, or invoked
        if c.encrypted:
            # _staged sets the index itself; a slot choice or a skip check needs it set first
            if c.slots or c.skip_if_installed:
                install += [codes.SET_INDEX, i]
            install += _staged_install(c, i, st, reset_args)
            continue
        if multi:
            install += [codes.SET_INDEX, i]
        if c.slots:
            install += [codes.TRY_EACH, _slot_branches(c, _fetch_params)]
        else:
            install += [codes.OVERRIDE, _fetch_params(c)]
        fetch = [codes.FETCH, codes.REP_FAIL, codes.COND_IMAGE_MATCH, codes.REP_ALL]
        install += _skippable(c, fetch)

    if not r.staging:
        validate = ([codes.SET_INDEX, True] if multi else []) + [codes.COND_IMAGE_MATCH, codes.REP_ALL]
    else:
        # every component but the staging one, one index at a time, as in the shared sequence
        validate = [x for i in range(len(comps)) for x in (codes.SET_INDEX, i, codes.COND_IMAGE_MATCH, codes.REP_ALL)]

    invoke = []
    for i, c in enumerate(comps):
        if c.invoke:
            invoke += ([codes.SET_INDEX, i] if multi else []) + [codes.INVOKE, codes.REP_FAIL]
    return shared, install, validate, invoke


def _skippable(c, commands):
    """commands, or with skip_if_installed a try-each that runs them only when the image in the
    component does not match already."""
    if not c.skip_if_installed:
        return commands
    return [codes.TRY_EACH, [dumps([codes.COND_IMAGE_MATCH, codes.REP_ALL]), dumps(commands)]]


def _staged(p, parent, i, st, reset_args=False):
    """Fetch the ciphertext of p into the staging component st and check it there; then copy it,
    decrypting, into component i and check the plaintext (Figure 15, then Figure 14).

    reset_args: set fetch-arguments even when p has none (as an empty string), so that those of
    an earlier fetch into the same staging component are not used for this one."""
    fetch = {codes.P_URI: p.uri, codes.P_DIGEST: dumps([p.digest_alg, hash_bytes(p.data, p.digest_alg)]),
             codes.P_SIZE: len(p.data)}
    if parent.fetch_args is not None or reset_args:
        fetch[codes.P_FETCH_ARGS] = parent.fetch_args or b''
    return [codes.SET_INDEX, st, codes.OVERRIDE, fetch, codes.FETCH, codes.REP_FAIL,
            codes.COND_IMAGE_MATCH, codes.REP_ALL,
            codes.SET_INDEX, i, codes.OVERRIDE, {codes.P_ENCRYPTION_INFO: p.encryption_info, codes.P_SOURCE: st},
            codes.COPY, codes.REP_FAIL, codes.COND_IMAGE_MATCH, codes.REP_ALL]


def _staged_install(c, i, st, reset_args=False):
    """The install commands of an encrypted component. With A/B slots, each try-each branch selects
    its slot and then does the whole fetch, check, copy and check, so that it never depends on the
    component index surviving the end of a branch."""
    if not c.slots:
        return _skippable(c, _staged(c, c, i, st, reset_args))
    branches = [dumps([codes.OVERRIDE, {codes.P_SLOT: n}, codes.COND_SLOT, SLOT_POLICY,
                       *_skippable(c, _staged(s, c, i, st, reset_args))])
                for n, s in enumerate(c.slots)]
    return [codes.TRY_EACH, branches]


def _image_params(c):
    return {codes.P_DIGEST: dumps([c.digest_alg, c.digest_value]), codes.P_SIZE: c.size}


def _fetch_params(c, parent=None):
    """The fetch parameters of an unencrypted payload. An encrypted one goes through _staged."""
    params = {codes.P_URI: c.uri}
    fetch_args = (parent or c).fetch_args
    if fetch_args is not None:
        params[codes.P_FETCH_ARGS] = fetch_args
    return params


def _slot_branches(c, params):
    """Section 7.7, A/B images: one try-each branch per slot. Each sets component-slot, checks
    that the device wants that slot, and then sets the slot's own parameters. The device takes
    the first branch whose condition holds."""
    out = []
    for n, s in enumerate(c.slots):
        p = params(s, c) if params is _fetch_params else params(s)
        out.append(dumps([codes.OVERRIDE, {codes.P_SLOT: n}, codes.COND_SLOT, SLOT_POLICY, codes.OVERRIDE, p]))
    return out


def _algorithms(r):
    return ({s.alg for s in r.signers}, [describe(p.encryption_info) for c in r.components for p in c.payloads
                                         if p.encryption_info], r.digest_alg)


def _payload_info(c):
    if c.slots:
        return {}
    name = codes.ALG_NAMES[c.digest_alg].replace('-', '')            # sha256 or sha384
    return {'uri': c.uri, 'size': c.size, name: c.digest_value.hex(), 'enclosed': c.enclose,
            'encrypted': c.encryption_info is not None,
            **({'fetched_size': len(c.data), f'fetched_{name}': hash_bytes(c.data, c.digest_alg).hex()}
               if c.plain is not None else {})}


def build(r, sever_install=False, inline_text=False):
    shared, install, validate, invoke = sequences(r)
    sever_install = sever_install or r.sever_install
    ids_ = [c.id for c in r.components] + ([r.staging] if r.staging else [])
    common = dumps({codes.COMMON_COMPONENTS: ids_, codes.COMMON_SHARED: dumps(shared)})
    manifest = {codes.MAN_VERSION: 1, codes.MAN_SEQUENCE: r.sequence_number, codes.MAN_COMMON: common,
                codes.MAN_VALIDATE: dumps(validate)}
    if r.reference_uri:
        manifest[codes.MAN_REFERENCE_URI] = r.reference_uri
    if invoke:
        manifest[codes.MAN_INVOKE] = dumps(invoke)
    severed = {}
    install_bytes = dumps(install)
    if not install:
        pass                            # nothing to install: secure boot only, section 7.2
    elif sever_install:
        manifest[codes.MAN_INSTALL] = bstr_digest(install_bytes, r.digest_alg)
        severed[codes.ENV_INSTALL] = install_bytes
    else:
        manifest[codes.MAN_INSTALL] = install_bytes
    if r.text:
        text_bytes = dumps(r.text)
        if inline_text:
            manifest[codes.MAN_TEXT] = text_bytes
        else:
            manifest[codes.MAN_TEXT] = bstr_digest(text_bytes, r.digest_alg)
            severed[codes.ENV_TEXT] = text_bytes
    manifest_bytes = dumps(manifest)
    integrated = {p.uri: p.data for c in r.components for p in c.payloads if p.enclose}
    env = envelope(authentication(manifest_bytes, r.signers, digest_alg=r.digest_alg), manifest_bytes,
                   severed, integrated)
    vendor = r.vendor.hex() if isinstance(r.vendor, bytes) else f'pen:{r.vendor.value.hex()}'
    info = {
        'sequence_number': r.sequence_number,
        'vendor_id': vendor,
        'class_id': r.class_id.hex(),
        'envelope_size': len(env),
        'entries': entry_offsets(env),
        'digest': _name_of(codes.DIGEST_ALGS, r.digest_alg),
        'profile': profile_of(*_algorithms(r)),
        'profile_text': profile_text(*_algorithms(r)),
        **({'staging': [p.decode(errors='replace') for p in r.staging]} if r.staging else {}),
        'components': [{'id': [p.decode(errors='replace') for p in c.id], **_payload_info(c),
                        **({'slots': [_payload_info(s) for s in c.slots]} if c.slots else {}),
                        **({'invoke': True} if c.invoke else {})}
                       for c in r.components],
    }
    return Built(env, manifest_bytes, info)
