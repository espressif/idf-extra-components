# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Key files for every profile of draft-ietf-suit-mti, and the trust anchors the device embeds.

  kind      private file                        public half / anchor
  p256      PEM (PKCS#8)                        65-byte point 0x04 || X || Y
  p384      PEM (PKCS#8)                        97-byte point 0x04 || X || Y
  ed25519   PEM (PKCS#8)                        32-byte public key
  x25519    PEM (PKCS#8)                        32-byte public key
  hss-lms   PEM-style armour, the signing STATE 60-byte HSS public key, RFC 8554 section 6
  hmac      armoured: 32 random bytes, base64   the same secret, raw, on the device (--device-secret)
  aes128kw  armoured: 16 random bytes, base64   the same secret, raw, on the device (--device-secret)
  aes256kw  armoured: 32 random bytes, base64   the same secret, raw, on the device (--device-secret)

A raw file of 32 bytes could be an Ed25519 or X25519 public key or a symmetric key, so raw bytes
are kept as bytes here and interpreted by the algorithm that uses them (see as_*). The shared
secrets are the exception: an HMAC secret and a key wrap key are only ever read from their
armoured files (HMAC_ARMOUR, KW_ARMOUR), because a public anchor taken for one would let anyone
who has the anchor make a valid MAC, or unwrap the content key and decrypt the payloads.
"""
import base64
import contextlib
import errno
import os
import re
import tempfile

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec, ed25519, x25519

# What each kind of key is for. The help texts and checks are made from these lists, so a new
# kind is added in one place.
SIGNING_KINDS = ('p256', 'p384', 'ed25519', 'hss-lms')     # sign a manifest (COSE_Sign1)
MAC_KINDS = ('hmac',)                                   # MAC a manifest (COSE_Mac0)
DEVICE_KINDS = ('p256', 'p384', 'x25519')               # device key for ECDH-ES payload decryption
KEY_WRAP_KINDS = ('aes128kw', 'aes256kw')               # key wrap key the device shares (AES-KW)
KINDS = tuple(dict.fromkeys(SIGNING_KINDS + DEVICE_KINDS + MAC_KINDS + KEY_WRAP_KINDS))
SECRET_BYTES = {'hmac': 32, 'aes128kw': 16, 'aes256kw': 32}
HSS_ARMOUR = ('-----BEGIN HSS-LMS PRIVATE KEY-----', '-----END HSS-LMS PRIVATE KEY-----')
HMAC_ARMOUR = ('-----BEGIN SUIT HMAC-256 SECRET-----', '-----END SUIT HMAC-256 SECRET-----')
KW_ARMOUR = ('-----BEGIN SUIT AES-KW SECRET-----', '-----END SUIT AES-KW SECRET-----')


class KeyFileError(Exception):
    pass


class HmacSecret(bytes):
    """An HMAC-256 secret, as read from or written to its armoured file. The armour is what tells
    it from a 32-byte Ed25519 or X25519 anchor, which raw bytes cannot."""


class KwSecret(bytes):
    """An AES key wrap key (16 bytes for A128KW, 32 for A256KW), as read from or written to its
    armoured file: a 32-byte anchor taken for one would let anyone unwrap the content key."""


# ---------- generation ----------

def generate(kind='p256', hss_levels=2, lms_height=10):
    if kind == 'p256':
        return ec.generate_private_key(ec.SECP256R1())
    if kind == 'p384':
        return ec.generate_private_key(ec.SECP384R1())
    if kind == 'ed25519':
        return ed25519.Ed25519PrivateKey.generate()
    if kind == 'x25519':
        return x25519.X25519PrivateKey.generate()
    if kind == 'hmac':
        return HmacSecret(os.urandom(SECRET_BYTES[kind]))
    if kind in KEY_WRAP_KINDS:
        return KwSecret(os.urandom(SECRET_BYTES[kind]))
    if kind == 'hss-lms':
        return HssKey.generate(hss_levels, lms_height)
    raise KeyFileError(f'unknown key kind {kind}, use one of {", ".join(KINDS)}')


def write_private_file(path, data):
    """Put data at path in a new file only its owner can read (mode 0600), whatever was there.

    Opening the old file with O_CREAT and mode 0600 would apply that mode only to a new file: an
    existing one keeps its permissions, so a key written over a world-readable file stays world
    readable. Instead the data goes to a new file made by mkstemp, which is always 0600, flushed,
    then renamed over path. That also replaces a symbolic link at path rather than writing through
    it, and leaves another hard link to the old file without the key. A failure leaves path as it
    was. The directory entry is flushed too, so the new file survives a power loss.
    """
    folder, name = os.path.split(os.path.abspath(path))
    fd, tmp = tempfile.mkstemp(prefix=f'.{name}.', suffix='.tmp', dir=folder)
    try:
        try:
            f = os.fdopen(fd, 'wb')
        except BaseException:
            os.close(fd)
            raise
        with f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        _replace(tmp, path)
    except BaseException:
        with contextlib.suppress(OSError):
            os.unlink(tmp)
        raise
    _fsync_dir(path)


def private_bytes(key):
    """The contents of the private file of any key: PEM, the HSS-LMS state armour, an armoured
    shared secret, or raw bytes."""
    if isinstance(key, (HmacSecret, KwSecret)):
        begin, end = HMAC_ARMOUR if isinstance(key, HmacSecret) else KW_ARMOUR
        return f'{begin}\n{base64.b64encode(key).decode()}\n{end}\n'.encode('ascii')
    if isinstance(key, (bytes, bytearray)):
        return bytes(key)
    if isinstance(key, HssKey):
        return key.state_text()
    return key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                             serialization.NoEncryption())


def write_private(key, path):
    """Write any private or secret key with mode 0600."""
    if isinstance(key, HssKey):
        key.path = path
        with _locked(path):             # never under a create that is signing with this file
            return key.save()
    write_private_file(path, private_bytes(key))


# ---------- HSS/LMS: a stateful signing key ----------

_WINDOWS = os.name == 'nt'
# what msvcrt.locking raises when LK_LOCK times out (EDEADLOCK, which is EDEADLK on Windows)
_CONTENTION = {errno.EDEADLK, getattr(errno, 'EDEADLOCK', errno.EDEADLK)}


def _win_move(src, dst, replace=True):
    """MoveFileExW with MOVEFILE_WRITE_THROUGH: it returns only once the rename is on the disk.
    Without replace it fails, FileExistsError, when dst exists."""
    import ctypes
    replace_existing, write_through = 0x1, 0x8
    if not ctypes.windll.kernel32.MoveFileExW(str(src), str(dst), (replace_existing if replace else 0) | write_through):
        err = ctypes.WinError()
        if err.winerror in (80, 183):   # ERROR_FILE_EXISTS, ERROR_ALREADY_EXISTS
            raise FileExistsError(errno.EEXIST, 'the file exists', str(src), None, str(dst))
        raise err


def _replace(src, dst):
    """Rename src over dst durably. os.replace on Windows does not wait for the rename to reach the
    disk, and Windows has no directory handle to flush, so it moves with write-through there; an
    HSS-LMS signature must never be returned while the old state could come back."""
    if _WINDOWS:
        _win_move(src, dst)
    else:
        os.replace(src, dst)


def _fsync_dir(path):
    """Flush the directory entry of path, so a rename into it survives a power loss.

    os.replace changes only the directory; until that reaches the disk, a crash can bring the old
    file back. On Windows _replace already moved with write-through, and there is no directory
    handle to flush.
    """
    if _WINDOWS:
        return
    fd = os.open(os.path.dirname(os.path.abspath(path)), os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


@contextlib.contextmanager
def _locked(path):
    """Hold an exclusive lock on path + '.lock' across processes.

    The lock file is left in place: removing it would let a process that waits on the old file
    and one that creates a new file both hold "the" lock. It needs a local file system; network
    file systems may not honour the lock, so keep an HSS-LMS key on a local disk.
    """
    fd = os.open(path + '.lock', os.O_RDWR | os.O_CREAT, 0o600)
    held = False
    try:
        if _WINDOWS:
            import msvcrt
            while True:
                try:
                    msvcrt.locking(fd, msvcrt.LK_LOCK, 1)
                    held = True
                    break
                except OSError as e:
                    # LK_LOCK gives up after 10 s with EDEADLOCK while another process holds it:
                    # wait again. Any other failure is no contention, and would never clear.
                    if e.errno not in _CONTENTION:
                        raise
        else:
            import fcntl
            fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        if _WINDOWS and held:           # unlocking a lock never taken would hide why it failed
            import msvcrt
            os.lseek(fd, 0, os.SEEK_SET)
            msvcrt.locking(fd, msvcrt.LK_UNLCK, 1)
        os.close(fd)                    # also releases a flock


class HssKey:
    """An HSS/LMS private key in a file. Every signature changes the file.

    An HSS/LMS one-time key that signs twice gives its secret away, so every signature is made
    under an exclusive lock on the key file, from the state read again from disk under that lock,
    and the new state is written, flushed and its directory entry flushed before the signature is
    handed out. Two create runs at once then take turns and use different one-time keys, and a
    crash costs an unused signature, never a reused one. Never copy the key file or restore it from
    a backup: two copies sign with the same one-time keys, and no lock can see that.
    """

    def __init__(self, key, path=None):
        self.key = key
        self.path = path

    @classmethod
    def generate(cls, levels=2, lms_height=10):
        import pyhsslms
        lms = {5: pyhsslms.lms_sha256_m32_h5, 10: pyhsslms.lms_sha256_m32_h10, 15: pyhsslms.lms_sha256_m32_h15,
               20: pyhsslms.lms_sha256_m32_h20, 25: pyhsslms.lms_sha256_m32_h25}
        if lms_height not in lms:
            raise KeyFileError('the LMS tree height is 5, 10, 15, 20 or 25')
        if not 1 <= levels <= 8:
            raise KeyFileError('HSS takes 1 to 8 levels')
        return cls(pyhsslms.HssPrivateKey(levels=levels, lms_type=lms[lms_height],
                                          lmots_type=pyhsslms.lmots_sha256_n32_w8))

    @classmethod
    def load(cls, path, data):
        import pyhsslms
        try:
            body = data.decode('ascii').strip()
        except UnicodeDecodeError:
            raise KeyFileError(f'{path}: an HSS-LMS private key file holds ASCII text only') from None
        if not (body.startswith(HSS_ARMOUR[0]) and body.endswith(HSS_ARMOUR[1])):
            raise KeyFileError(f'{path}: not an HSS-LMS private key')
        try:
            raw = base64.b64decode(''.join(body[len(HSS_ARMOUR[0]):-len(HSS_ARMOUR[1])].split()), validate=True)
        except ValueError:
            raise KeyFileError(f'{path}: an HSS-LMS private key file whose body is not base64') from None
        # One name for the file, so a symbolic link and its target take the same lock, and the new
        # state replaces the file rather than the link
        try:
            key = pyhsslms.HssPrivateKey.deserialize(raw)
        except Exception as e:          # pyhsslms raises its own errors, and struct or index errors
            raise KeyFileError(f'{path}: not a valid HSS-LMS private key state ({e})') from None
        return cls(key, os.path.realpath(path))

    def save(self):
        """Replace the key file with the current state: a new private file (mode 0600, a unique
        name, so concurrent writers never share it), flushed, renamed over the old one, and the
        rename flushed too. The caller holds _locked(self.path)."""
        write_private_file(self.path, self.state_text())

    def state_text(self):
        """The key file: the signing state, base64 in the HSS-LMS armour."""
        b64 = base64.b64encode(self.key.serialize()).decode()
        return '\n'.join([HSS_ARMOUR[0]] + [b64[i:i + 64] for i in range(0, len(b64), 64)]
                         + [HSS_ARMOUR[1], '']).encode('ascii')

    def sign(self, message):
        if self.path is None:
            raise KeyFileError('an HSS-LMS key signs only from a file, which records its state')
        with _locked(self.path):
            # The state in memory may be stale: another process may have signed since this key was
            # loaded. Sign only from what the file says now.
            try:
                current = HssKey.load(self.path, open(self.path, 'rb').read()).key
            except OSError as e:
                raise KeyFileError(f'{self.path}: {e.strerror}') from None
            if os.stat(self.path).st_nlink > 1:
                # a hard link is a second name with its own lock file, and the rename that saves
                # the state leaves the other name holding the old one: both would sign alike
                raise KeyFileError(f'{self.path}: the HSS-LMS key file has another hard link; keep one name only')
            if current.publicKey().serialize() != self.key.publicKey().serialize():
                raise KeyFileError(f'{self.path}: the file now holds another HSS-LMS key than the one loaded')
            self.key = current
            if self.key.is_exhausted():
                raise KeyFileError(f'{self.path}: the HSS-LMS key has no signatures left')
            sig = self.key.sign(message)
            self.save()                 # before the signature leaves this function
        return sig

    def remaining(self):
        return self.key.remaining()

    def public_key(self):
        return self.key.publicKey()


def hss_public(data):
    """An HSS public key from its 60-byte (or longer) serialization."""
    import pyhsslms
    try:
        return pyhsslms.HssPublicKey.deserialize(bytes(data))
    except Exception as e:
        raise KeyFileError(f'not an HSS-LMS public key ({e})') from None


def is_hss_public(key):
    return type(key).__name__ == 'HssPublicKey'


# ---------- loading ----------

def load_any(path):
    """The key in a file: a cryptography key object, an HssKey, or raw bytes."""
    try:
        data = open(path, 'rb').read()
    except OSError as e:
        raise KeyFileError(f'{path}: {e.strerror}') from None
    if data.lstrip().startswith(HSS_ARMOUR[0].encode()):
        return HssKey.load(path, data)
    if data.lstrip().startswith(HMAC_ARMOUR[0].encode()):
        return _load_hmac(path, data)
    if data.lstrip().startswith(KW_ARMOUR[0].encode()):
        secret = _armoured(path, data, KW_ARMOUR, 'AES-KW secret')
        if len(secret) not in (16, 32):
            raise KeyFileError(f'{path}: an AES-KW secret is 16 bytes (A128KW) or 32 bytes (A256KW)')
        return KwSecret(secret)
    if data.lstrip().startswith(b'-----BEGIN'):
        try:
            key = serialization.load_pem_private_key(data, password=None)
        except (ValueError, TypeError):
            try:
                key = serialization.load_pem_public_key(data)
            except ValueError:
                raise KeyFileError(f'{path}: a PEM file, but not an unencrypted private or public key') from None
        # every command loads its keys here, so a key on another curve is refused once, for all
        return _check_curve(key, path)
    return data


def _armoured(path, data, armour, what):
    """The bytes inside an armoured secret file."""
    body = data.decode('ascii', errors='replace').strip()
    if not body.endswith(armour[1]):
        raise KeyFileError(f'{path}: not an {what} file')
    try:
        return base64.b64decode(''.join(body[len(armour[0]):-len(armour[1])].split()), validate=True)
    except ValueError:
        raise KeyFileError(f'{path}: an {what} file whose body is not base64') from None


def _load_hmac(path, data):
    secret = _armoured(path, data, HMAC_ARMOUR, 'HMAC-256 secret')
    if len(secret) < 32:
        raise KeyFileError(f'{path}: an HMAC-256 secret is at least 32 bytes (RFC 9053 section 3.1)')
    return HmacSecret(secret)


def p256_point(data, where='the key'):
    """The P-256 public key in a 65-byte uncompressed point, refused when the point is not on the
    curve: a point of another 256-bit curve, such as secp256k1, has the same shape."""
    try:
        return ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), bytes(data))
    except ValueError:
        raise KeyFileError(f'{where}: 65 bytes that are not a point on P-256') from None


def p384_point(data, where='the key'):
    """The P-384 public key in a 97-byte uncompressed point, refused when it is not on the curve."""
    try:
        return ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP384R1(), bytes(data))
    except ValueError:
        raise KeyFileError(f'{where}: 97 bytes that are not a point on P-384') from None


def ec_point(data, where='the key'):
    """The public key in a raw uncompressed point of either curve, or None for another shape."""
    if len(data) == 65 and data[0] == 0x04:
        return p256_point(data, where)
    if len(data) == 97 and data[0] == 0x04:
        return p384_point(data, where)
    return None


def is_ec(key):
    return isinstance(key, (ec.EllipticCurvePrivateKey, ec.EllipticCurvePublicKey))


def is_p256(key):
    return is_ec(key) and isinstance(key.curve, ec.SECP256R1)


def is_p384(key):
    return is_ec(key) and isinstance(key.curve, ec.SECP384R1)


def _check_curve(key, path):
    """P-256 and P-384 are the only elliptic curves here: each signs (ESP256; ESP384 or ES384) and
    agrees payload keys (ECDH-ES). A key on another curve would make an anchor the
    device cannot use, or a 65-byte one that looks like a P-256 point and is not (secp256k1), and
    fail in the device without saying why."""
    if is_ec(key) and not (is_p256(key) or is_p384(key)):
        raise KeyFileError(f'{path}: an EC key on {key.curve.name}; esp-suit uses P-256 (secp256r1) '
                           'and P-384 (secp384r1) only')
    return key


def load_private(path):
    """An EC private key: P-256, the original signing and decryption key type, or P-384."""
    key = load_any(path)
    if not isinstance(key, ec.EllipticCurvePrivateKey):
        raise KeyFileError(f'{path}: the manifest key must be EC P-256 or P-384, not {type(key).__name__}')
    return _check_curve(key, path)


def load_public(path):
    """An EC public key from a PEM private key, a PEM public key, or an anchor file: the 65-byte
    P-256 or the 97-byte P-384 point."""
    key = load_any(path)
    if isinstance(key, bytes):
        point = ec_point(key, path)
        if point is None:
            raise KeyFileError(f'{path}: not a PEM key, a 65-byte P-256 point or a 97-byte P-384 point')
        return point
    if isinstance(key, ec.EllipticCurvePrivateKey):
        key = key.public_key()
    if not isinstance(key, ec.EllipticCurvePublicKey):
        raise KeyFileError(f'{path}: the key is not an EC key')
    return _check_curve(key, path)


def public_of(key):
    """The public half of a loaded key, or the key itself when it has none (a public or secret key)."""
    if isinstance(key, (ec.EllipticCurvePrivateKey, ed25519.Ed25519PrivateKey, x25519.X25519PrivateKey, HssKey)):
        return key.public_key()
    return key


def kind_of(key):
    """The KINDS name of a loaded key, public or private. Raw bytes say only how long they are."""
    if is_ec(key):
        return 'p256' if is_p256(key) else 'p384' if is_p384(key) else f'EC {key.curve.name}'
    if isinstance(key, (ed25519.Ed25519PrivateKey, ed25519.Ed25519PublicKey)):
        return 'ed25519'
    if isinstance(key, (x25519.X25519PrivateKey, x25519.X25519PublicKey)):
        return 'x25519'
    if isinstance(key, HssKey) or is_hss_public(key):
        return 'hss-lms'
    if isinstance(key, bytes):
        return f'{len(key)} raw bytes'
    return type(key).__name__


# ---------- interpreting a key for one algorithm ----------

def as_p256_public(key):
    if isinstance(key, bytes) and len(key) == 65 and key[0] == 0x04:
        return p256_point(key)
    key = public_of(key)
    return key if isinstance(key, ec.EllipticCurvePublicKey) and isinstance(key.curve, ec.SECP256R1) else None


def as_p384_public(key):
    if isinstance(key, bytes) and len(key) == 97 and key[0] == 0x04:
        return p384_point(key)
    key = public_of(key)
    return key if isinstance(key, ec.EllipticCurvePublicKey) and isinstance(key.curve, ec.SECP384R1) else None


def as_ed25519_public(key):
    if isinstance(key, bytes) and len(key) == 32:
        return ed25519.Ed25519PublicKey.from_public_bytes(key)
    key = public_of(key)
    return key if isinstance(key, ed25519.Ed25519PublicKey) else None


def as_hss_public(key):
    if isinstance(key, bytes) and len(key) >= 60:
        try:
            return hss_public(key)
        except KeyFileError:
            return None
    key = public_of(key)
    return key if is_hss_public(key) else None


def as_secret(key):
    """An HMAC 256/256 secret, at least 32 bytes (RFC 9053 section 3.1): only an HmacSecret.

    Plain bytes are refused even at the API: a 32-byte Ed25519 or X25519 anchor is plain bytes,
    and a MAC checked with a public value is one anyone can forge.
    """
    return key if isinstance(key, HmacSecret) and len(key) >= 32 else None


def as_x25519_public(key):
    if isinstance(key, bytes) and len(key) == 32:
        return x25519.X25519PublicKey.from_public_bytes(key)
    key = public_of(key)
    return key if isinstance(key, x25519.X25519PublicKey) else None


def _raw(key):
    """Plain bytes, a raw scalar: an HmacSecret or KwSecret is bytes too, but a shared secret,
    never a device key."""
    return type(key) is bytes


def as_x25519_private(key):
    if _raw(key) and len(key) == 32:
        return x25519.X25519PrivateKey.from_private_bytes(key)
    return key if isinstance(key, x25519.X25519PrivateKey) else None


def as_p256_private(key):
    if _raw(key) and len(key) == 32:
        try:
            return ec.derive_private_key(int.from_bytes(key, 'big'), ec.SECP256R1())
        except ValueError:
            return None                 # zero, or not below the group order: no private key
    return key if isinstance(key, ec.EllipticCurvePrivateKey) and is_p256(key) else None


def as_p384_private(key):
    """A P-384 private key, from a loaded key or its 48-byte scalar (keygen --scalar)."""
    if _raw(key) and len(key) == 48:
        try:
            return ec.derive_private_key(int.from_bytes(key, 'big'), ec.SECP384R1())
        except ValueError:
            return None                 # zero, or not below the group order
    return key if isinstance(key, ec.EllipticCurvePrivateKey) and is_p384(key) else None


# ---------- what the device embeds ----------

def anchor(public_key):
    """The public key bytes the device embeds: the 65-byte P-256 or 97-byte P-384 point, the 32-byte
    Ed25519 or X25519 key, or the HSS public key."""
    public_key = public_of(public_key)
    if is_ec(public_key) and not (is_p256(public_key) or is_p384(public_key)):
        raise KeyFileError(f'no anchor for an EC key on {public_key.curve.name}: '
                           'the device takes P-256 and P-384 only')
    if isinstance(public_key, ec.EllipticCurvePublicKey):
        return public_key.public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    if isinstance(public_key, (ed25519.Ed25519PublicKey, x25519.X25519PublicKey)):
        return public_key.public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    if is_hss_public(public_key):
        return public_key.serialize()
    if isinstance(public_key, bytes):
        raise KeyFileError('a raw key file has no public half: it is a shared secret, or already an anchor')
    raise KeyFileError(f'no anchor for a {type(public_key).__name__}')


def scalar(private_key):
    """The private key a device embeds to decrypt a payload: the 32-byte P-256 or 48-byte P-384
    scalar, big endian, or the raw 32-byte X25519 private key.

    Only a payload decryption key is ever embedded this way, never a signing key: a signing key
    belongs on the build machine. Anyone who can read the firmware can read a key embedded in it.
    """
    if isinstance(private_key, x25519.X25519PrivateKey):
        return private_key.private_bytes(serialization.Encoding.Raw, serialization.PrivateFormat.Raw,
                                         serialization.NoEncryption())
    if isinstance(private_key, ec.EllipticCurvePrivateKey) and (is_p256(private_key) or is_p384(private_key)):
        return private_key.private_numbers().private_value.to_bytes(private_key.curve.key_size // 8, 'big')
    raise KeyFileError('only a P-256, P-384 or X25519 key has a decryption scalar to embed')


_C_KEYWORDS = frozenset('''auto break case char const continue default do double else enum extern float for
goto if inline int long register restrict return short signed sizeof static struct switch typedef union
unsigned void volatile while _Alignas _Alignof _Atomic _Bool _Complex _Generic _Imaginary _Noreturn
_Static_assert _Thread_local alignas alignof bool constexpr false nullptr static_assert thread_local
true typeof typeof_unqual _BitInt _Decimal32 _Decimal64 _Decimal128'''.split())


def is_c_identifier(name):
    """True for a name C accepts for an array: an identifier that is no keyword (C23 included) and
    none the standard reserves for the implementation in every scope (C23 section 6.4.2.1 and 7.1.3:
    "__" or "_" and a capital start), where every later keyword such as _BitInt is added."""
    return (bool(re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', name)) and name not in _C_KEYWORDS
            and not re.match(r'_[A-Z_]', name))


def c_array(name, data, per_line=13):
    if not is_c_identifier(name):
        raise ValueError(f'{name!r} is not a C identifier')
    rows = [', '.join(f'0x{b:02x}' for b in data[i:i + per_line]) for i in range(0, len(data), per_line)]
    return f'static const uint8_t {name}[{len(data)}] = {{\n' + ''.join(f'    {r},\n' for r in rows) + '};\n'
