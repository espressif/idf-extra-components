# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""esp-suit: make the keys, identifiers and signed SUIT envelopes the esp_suit_ota component consumes.

  esp-suit keygen  manifest.pem --anchor anchor_p256.bin   new signing key and the device's trust anchor
  esp-suit anchor  manifest.pem -o anchor_p256.bin         trust anchor of an existing key
  esp-suit ids     --vendor espressif.com --class my-board  vendor and class UUIDs as a C header
  esp-suit create  release.json                            signed envelope from a release description
  esp-suit verify  release.suit --key anchor_p256.bin      check it the way the device will
  esp-suit inspect release.suit                            print it with every field named

An encrypted release needs a second key pair, the device's own. Make it with keygen as well,
name its public half under "encryption.recipient" in the release description, and build the
private half into the firmware:

  esp-suit keygen  device.pem --anchor device_pub.bin      the device's payload decryption key

Every profile of draft-ietf-suit-mti is supported; keygen --type makes the keys each one needs:

  suit-sha256-esp256-ecdh-a128ctr / -a128gcm    p256 signing key, p256 device key
  suit-sha256-ed25519-ecdh-a128ctr / -chacha-poly  ed25519 signing key, x25519 device key
  suit-sha256-hmac-a128kw-a128ctr               hmac secret, aes128kw device key
  suit-sha256-hsslms-a256kw-a256ctr             hss-lms signing key, aes256kw device key

Outside the registered profiles, a p384 key signs ESP384 (or ES384, for libcsuit, Arm's suit-tool
and Nordic's suit-generator) and is a device key for ECDH-ES on P-384; "digest": "SHA-384" in the
release digests with SHA-384. esp-suit names two private profiles for P-384, which are not
draft-ietf-suit-mti profiles and not in the IANA registry:

  esp-sha256-esp384-ecdh-a128ctr / -a128gcm      p384 signing key, p384 device key
"""
import argparse
import contextlib
import json
import os
import sys
import unicodedata

from . import codes, ids, keys, release
from .cbor import DecodeError, Tag, loads
from .dump import dump
from .verify import verify


def _fail(msg):
    print(f'esp-suit: {msg}', file=sys.stderr)
    return 2


def _kinds(kinds):
    """'a, b or c' for a list of key kinds, for help texts and messages."""
    return kinds[0] if len(kinds) == 1 else f'{", ".join(kinds[:-1])} or {kinds[-1]}'


KEY_LABEL = {'p256': 'P-256 private key', 'p384': 'P-384 private key',
             'ed25519': 'Ed25519 private key', 'x25519': 'X25519 private key',
             'hss-lms': 'HSS-LMS private key and signing state', 'hmac': 'HMAC-256 secret file (32 bytes)',
             'aes128kw': '16-byte A128KW key wrap key', 'aes256kw': '32-byte A256KW key wrap key'}


def cmd_keygen(a):
    if not a.force:
        # every output, not only the key: --scalar and --device-secret may name another secret
        for p in (a.key, a.anchor, a.scalar, a.device_secret):
            if p is not None and os.path.lexists(p):
                return _fail(f'{p} exists, pass --force to replace it')
    secret = a.type in keys.SECRET_BYTES
    if a.anchor and secret:
        return _fail(f'a {a.type} key is a shared secret with no public half: build the same file into the device')
    if a.scalar and a.type not in keys.DEVICE_KINDS:
        return _fail(f'--scalar is for a payload decryption key: {_kinds(keys.DEVICE_KINDS)}')
    if a.type == 'hss-lms' and not 1 <= a.hss_levels <= 8:
        return _fail('--hss-levels is 1 to 8')       # before 2 ** (levels * height) is ever computed
    if a.device_secret and not secret:
        return _fail(f'--device-secret is the raw shared secret for the device: give it with --type '
                     f'{_kinds(list(keys.SECRET_BYTES))}')
    # Each output is written after the one before it, so two that name one file would leave only
    # the last: "--anchor key.pem" would replace the private key with its public half.
    taken = {}
    # an HSS-LMS key's lock file is left in place on purpose: written over, two signers would lock
    # different files and could both use the same one-time key
    # under both spellings, whatever the type: HssKey.load locks the resolved path, and a key of
    # another type may replace an HSS-LMS key whose lock is in use (--force)
    locks = (a.key + '.lock', os.path.realpath(a.key) + '.lock')
    for p, what in ((a.key, 'the private key'), (locks[0], 'the lock file of the key'),
                    (locks[1], 'the lock file of the key'),
                    (a.anchor, '--anchor'), (a.scalar, '--scalar'), (a.device_secret, '--device-secret')):
        if p is None:
            continue
        k = _file_key(p)
        # samefile also catches a hard link, which resolved names cannot see: with --force the
        # anchor written through it would truncate the key's old inode and every link to it
        same = next((w for q, w in taken.values() if w != what and _same_existing(p, q)), None)
        if (k in taken and taken[k][1] != what) or same:
            return _fail(f'{what} and {taken[k][1] if k in taken else same} name the same file, {p}')
        taken[k] = (p, what)
    if a.type == 'hss-lms':
        print(f'generating an HSS-LMS key with {a.hss_levels} levels of height {a.lms_height} '
              f'({2 ** (a.hss_levels * a.lms_height)} signatures); this can take a while')
    k = keys.generate(a.type, hss_levels=a.hss_levels, lms_height=a.lms_height)
    # every output is made first, then all are written or none: a key replaced while its anchor
    # or device copy failed to follow would leave a device that refuses the new key's releases
    outputs = [(a.key, keys.private_bytes(k), True)]
    if a.anchor:
        point = keys.anchor(keys.public_of(k))
        outputs.append((a.anchor, point, False))
    if a.device_secret:
        outputs.append((a.device_secret, bytes(k), True))
    if a.scalar:
        private = keys.scalar(k)
        outputs.append((a.scalar, private, True))
    if isinstance(k, keys.HssKey):
        k.path = os.path.realpath(a.key)
    # under the lock HssKey.load takes, whatever the new key's type: a create signing with an
    # HSS-LMS key at this path would otherwise save its state over the new key. The lock file
    # sits beside the key, so its folder is made first. It is taken only for an HSS-LMS key, new
    # or old (its lock file is there), so other keys leave no lock file behind.
    real = os.path.realpath(a.key)
    lock_it = a.type == 'hss-lms' or os.path.exists(real + '.lock')
    try:
        os.makedirs(os.path.dirname(real), exist_ok=True)
        with (keys._locked(real) if lock_it else contextlib.nullcontext()):
            # without --force the check above is not enough: another keygen may make the same
            # file after it, so each output is created only if its name is still free
            _write_all(outputs, replace=a.force)
    except FileExistsError as e:
        return _fail(f"{e.filename2 or e.filename} exists, pass --force to replace it")
    if secret:
        print(f'wrote {a.key} ({KEY_LABEL[a.type]}; the device holds the same secret, keep it off public builds)')
    else:
        print(f'wrote {a.key} ({KEY_LABEL[a.type]}, keep it secret)')
    if a.type == 'hss-lms':
        print('note: every signature changes this file; never copy it or restore it from a backup')
    if a.anchor:
        print(f'wrote {a.anchor} ({len(point)}-byte public key for the device)')
    if a.device_secret:
        print(f'wrote {a.device_secret} ({len(k)}-byte raw secret to build into the device; '
              'esp-suit never reads it as a secret)')
    if a.scalar:
        print(f'wrote {a.scalar} ({len(private)}-byte private key; only ever embed a decryption key)')
    return 0


def cmd_anchor(a):
    # samefile compares device and inode, so it also catches a hard link to the key, which realpath
    # cannot see: writing the anchor through it would truncate the private key
    if a.output and (_file_key(a.output) == _file_key(a.key) or
                     (os.path.exists(a.output) and os.path.exists(a.key) and os.path.samefile(a.output, a.key))):
        return _fail(f'-o {a.output} is the key file itself; give the anchor another name')
    # HssKey.load signs under the lock of the resolved key path: a symlink to the key has that one
    if a.output and _file_key(a.output) in (_file_key(a.key + '.lock'), _file_key(os.path.realpath(a.key) + '.lock')):
        # the lock an HSS-LMS signer holds: replaced, another signer could take a new one and sign
        # with the same one-time key
        return _fail(f'-o {a.output} is the lock file of the key; give the anchor another name')
    if a.c_array and not keys.is_c_identifier(a.c_array):
        return _fail(f'--c-array {a.c_array!r} is not a C identifier (letters, digits and _, not starting '
                     'with a digit, and no C keyword)')
    key = keys.load_any(a.key)
    if isinstance(key, (keys.HmacSecret, keys.KwSecret)):
        # a shared secret has no public half: whatever it holds would be printed as an anchor
        return _fail(f'{a.key} is a shared secret, which has no public half: build the same file into the device')
    if isinstance(key, bytes):
        # already raw: a P-256 or P-384 point or an HSS public key is checked and passed on unchanged
        key = keys.ec_point(key, a.key) or keys.as_hss_public(key)
        if key is None:
            return _fail(f'{a.key}: raw bytes that are neither a P-256 or P-384 point nor an HSS-LMS public key. '
                         'A 32-byte Ed25519 or X25519 public key is already its own anchor')
    point = keys.anchor(keys.public_of(key))
    if a.output:
        _write_all([(a.output, point)])
        print(f'wrote {a.output} ({len(point)} bytes)')
    if a.c_array:
        print(keys.c_array(a.c_array, point), end='')
    if not a.output and not a.c_array:
        print(point.hex())
    return 0


def cmd_ids(a):
    if (a.vendor is None) == (a.pen is None):
        return _fail('give exactly one of --vendor and --pen')
    if a.pen is not None and not 0 <= a.pen <= ids.MAX_PEN:
        return _fail(f'--pen {a.pen}: an enterprise number is from 0 to {ids.MAX_PEN} (uint32_t on the device)')
    if a.pen is not None:
        c = ids.pen_class_uuid(a.pen, a.klass)
        header = ids.c_header_pen(a.pen, c, a.klass)
        summary = f'vendor PEN {a.pen}, class {c}'
    else:
        v = ids.vendor_uuid(a.vendor)
        c = ids.class_uuid(v, a.klass)
        header = ids.c_header(v, c, a.vendor, a.klass)
        summary = f'vendor {v}, class {c}'
    if a.output:
        _write_all([(a.output, header.encode())])
        print(f'wrote {a.output}: {summary}')
    else:
        print(header, end='')
    return 0


def _same_file(a, b):
    return os.path.realpath(a) == os.path.realpath(b)


def _file_key(p):
    """One spelling per file, for collisions: resolved, case-folded, since macOS and Windows file
    systems ignore case, and NFC-normalized, since macOS takes the composed and decomposed spellings
    of a name for one file (NFC again after casefold, which can undo it)."""
    return unicodedata.normalize('NFC', unicodedata.normalize('NFC', os.path.realpath(p)).casefold())


def _same_existing(p, q):
    """True when both exist and are one file: a hard link, which no spelling of the names shows."""
    return os.path.exists(p) and os.path.exists(q) and os.path.samefile(p, q)


def _temp_beside(dest, tag, private=False):
    """A new temporary file in the folder of dest, open: (descriptor, path); mode 0600 when private.

    It is written through this descriptor, never opened again by name: in a folder others can
    write, the name could be swapped for a link to another file in between.
    """
    import tempfile
    fd, tmp = tempfile.mkstemp(prefix=f'.{os.path.basename(dest)}.', suffix=tag, dir=os.path.dirname(dest))
    if not private and hasattr(os, 'fchmod'):
        # mkstemp makes the file 0600 and the rename keeps that mode. What is written here (an
        # envelope, its summary, payloads, an anchor) is published: the mode a plain open() gives
        umask = os.umask(0)
        os.umask(umask)
        os.fchmod(fd, 0o666 & ~umask)
    return fd, tmp


def _write_all(files, replace=True):
    """Write every (path, bytes) or (path, bytes, private) or none of them. A private file is
    mode 0600 and flushed to disk before the renames, as keys.write_private_file does.

    With replace=False no target is ever replaced, even by another process that makes it after a
    check: each is created by a link (a rename on Windows) that fails with FileExistsError when the
    name is taken, and the files already created are removed.

    Each file goes to a new temporary file beside its target first. Only when all of them are
    written is each existing target moved aside to a backup and the new file renamed into its
    place. If anything fails, before or during the renames (disk full, a folder that cannot be
    written, Ctrl-C), every target is put back as it was: the files this run created are removed,
    and each backup is renamed back over its target. The backups are deleted once all succeed.
    """
    staged, done = [], []               # (tmp, dest); (dest, backup or None) already replaced
    durable = []                        # private files: their directory entries are flushed too
    try:
        for dest, data, *private in files:
            dest = os.path.abspath(dest)
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            fd, tmp = _temp_beside(dest, '.tmp', bool(private and private[0]))
            staged.append((tmp, dest))
            if private and private[0]:
                durable.append(dest)
            with os.fdopen(fd, 'wb') as f:
                f.write(data)
                if private and private[0]:
                    f.flush()
                    os.fsync(f.fileno())
        for tmp, dest in staged:
            if not replace:
                _create_only(tmp, dest, dest in durable)
                done.append((dest, None))
                continue
            backup = None
            if os.path.lexists(dest):
                fd, backup = _temp_beside(dest, '.bak')
                os.close(fd)                    # a name only: the rename puts the old file there
                try:
                    os.replace(dest, backup)
                except BaseException:
                    os.unlink(backup)           # the placeholder, never filled
                    raise
            done.append((dest, backup))
            if dest in durable:
                keys._replace(tmp, dest)        # write-through on Windows, which has no directory fsync
            else:
                os.replace(tmp, dest)
    except BaseException:
        for dest, backup in reversed(done):
            if backup is None:
                if os.path.lexists(dest):
                    os.unlink(dest)
            else:
                os.replace(backup, dest)
        for tmp, _ in staged:
            if os.path.exists(tmp):
                os.unlink(tmp)
        raise
    for _, backup in done:
        if backup is not None:
            os.unlink(backup)
    for dest in durable:
        keys._fsync_dir(dest)


def _create_only(tmp, dest, durable=False):
    """Move tmp to dest only if dest does not exist, in one step: FileExistsError otherwise."""
    if os.name == 'nt':
        if durable:
            keys._win_move(tmp, dest, replace=False)    # refuses an existing target, write-through
        else:
            os.rename(tmp, dest)        # refuses an existing target on Windows
        return
    os.link(tmp, dest)                  # refuses an existing target, symlink included
    os.unlink(tmp)


def cmd_create(a):
    floor = max(a.min_seq, release.read_floor(a.build_dir))
    r = release.load(a.release, key_paths=a.key, alg=a.alg, min_seq=floor, profile=a.profile)
    out = a.output or os.path.splitext(a.release)[0] + '.suit'
    # The summary is .info.json, not .json, because .json is the release description itself.
    info = a.info or os.path.splitext(out)[0] + '.info.json'
    # Every check that can refuse the release runs before it is signed: an HSS-LMS signature uses
    # up a one-time key, and a release refused afterwards would waste it.
    if _same_file(info, a.release):
        return _fail(f'--info {a.info} is the release description itself')
    if _same_file(out, a.release):
        return _fail(f'the envelope would overwrite the release description {a.release}; '
                     'give another name with -o')
    if _file_key(info) == _file_key(out):
        return _fail(f'the envelope and the summary would be the same file, {out}; give --info another name')
    payloads, target = _payload_files(a, r, out)
    # Nothing written may land on a file the release is read from, or on another file it writes:
    # "uri": "keys/manifest.pem" with --payload-dir . would otherwise overwrite the signing key.
    outputs = [(out, 'the envelope'), (info, 'the summary')]
    outputs += [(d, f'the payload for "{u}"') for d, _, _, u in payloads]
    inputs = [(a.release, 'the release description')] + [(p, 'an input of the release') for p in r.inputs]
    # an HSS-LMS key's lock file is left in place on purpose: written over, two signers would lock
    # different files and could both load, and use, the same one-time key
    inputs += [(s.key.path + '.lock', 'the lock file of an HSS-LMS key') for s in r.signers
               if isinstance(s.key, keys.HssKey) and s.key.path]
    if release.floor_source(a.build_dir):
        inputs.append((release.floor_source(a.build_dir), 'the sdkconfig --build-dir reads'))
    taken = {}
    for p, what in outputs:
        k = _file_key(p)
        linked = next((w for q, w in outputs[:outputs.index((p, what))] if _same_existing(p, q)), None)
        if k in taken or linked:
            return _fail(f'{what} and {taken.get(k, linked)} would both be written to {p}')
        taken[k] = what
    for p, what in inputs:
        k = _file_key(p)
        # samefile too: an output that is a hard link to an input is that input under another name
        linked = next((w for q, w in outputs if _same_existing(p, q)), None)
        if k in taken or linked:
            return _fail(f'{taken.get(k, linked)} would overwrite {what}, {p}')

    built = release.build(r, sever_install=a.sever_install, inline_text=a.inline_text)
    report = verify(built.envelope, [s.verification_key for s in r.signers if not s.is_mac],
                    mac_keys=[s.key for s in r.signers if s.is_mac])
    if not report.ok:
        return _fail('the envelope just built does not verify, so nothing was written:\n' + str(report))
    # every check has passed: write the envelope, its summary and the payloads, all or none
    _write_all([(out, built.envelope), (info, (json.dumps(built.info, indent=2) + '\n').encode())] +
               [(d, data) for d, data, _, _ in payloads])
    seq_note = '' if r.sequence_source == 'given' else f' ({r.sequence_source})'
    print(f'wrote {out} ({len(built.envelope)} bytes, sequence {r.sequence_number}{seq_note}, '
          f'{len(r.components)} component{"s" if len(r.components) != 1 else ""}) and {info}')
    print(f'profile {built.info["profile_text"]}')
    for dest, data, enc, _ in payloads:
        print(f'wrote {dest} ({len(data)} bytes{", encrypted" if enc else ""})')
    if payloads:
        print(f'host the files in {target} where the device resolves each URI')
    return 0


def _payload_files(a, r, out):
    """(destination, bytes, encrypted, uri) for every payload the device fetches by URI, and their
    folder, or an empty list when none are written.

    Always with --payload-dir. Without it, only when a fetched payload is encrypted, because its
    ciphertext exists nowhere else: hosting the plaintext file would make every device fail.
    Refuses two payloads with one file name.
    """
    target = a.payload_dir
    if target is None and any(enc for _, _, enc, _ in release.fetched_payloads(r, with_uri=True, names=False)):
        target = os.path.splitext(out)[0] + '.payloads'
    if target is None:
        return [], None                 # no file is written, so no file name has to fit
    fetched = release.fetched_payloads(r, with_uri=True)
    return [(release.payload_file(target, uri), data, enc, uri) for _, data, enc, uri in fetched], target


def _mac_key(path):
    """An HMAC secret named by --mac-key: only the armoured file keygen --type hmac writes."""
    key = keys.load_any(path)
    if isinstance(key, keys.HmacSecret):
        return key
    if isinstance(key, keys.KwSecret):
        raise keys.KeyFileError(f'{path}: an AES-KW secret, which makes no MAC; give it with --recipient-key')
    if isinstance(key, bytes):
        raise keys.KeyFileError(f'{path}: a raw file is not taken as an HMAC secret, since a public anchor is '
                                'one too; give the secret file keygen --type hmac writes, or an anchor with --key')
    raise keys.KeyFileError(f'{path}: an HMAC secret is the secret file keygen --type hmac writes, '
                            'not a PEM key; give public keys with --key')


def _expected_identity(a):
    """The vendor and class identifiers verify compares against, from --vendor or --pen, and
    --class or --class-id. A class name is hashed under its vendor, so it needs one of those."""
    if a.vendor is not None and a.pen is not None:
        raise release.ReleaseError('give --vendor (a domain) or --pen (an enterprise number), not both')
    if a.klass is not None and a.class_id is not None:
        raise release.ReleaseError('give --class (a name) or --class-id (the 16-byte UUID), not both')
    if a.klass is not None and a.vendor is None and a.pen is None:
        raise release.ReleaseError('--class is hashed under the vendor: give --vendor or --pen with it, '
                                   'or the class UUID itself with --class-id')
    if a.pen is not None and not 0 <= a.pen <= ids.MAX_PEN:
        raise release.ReleaseError(f'--pen is an enterprise number from 0 to {ids.MAX_PEN} (the device keeps a uint32)')
    vendor = klass = None
    if a.vendor is not None:
        vendor = ids.vendor_uuid(a.vendor).bytes
        klass = ids.class_uuid(ids.vendor_uuid(a.vendor), a.klass).bytes if a.klass is not None else None
    elif a.pen is not None:
        vendor = ids.pen(a.pen)
        klass = ids.pen_class_uuid(a.pen, a.klass).bytes if a.klass is not None else None
    if a.class_id is not None:
        klass = release._hex(a.class_id, 16, '--class-id')
    return vendor, klass


def _verify_key(path):
    """A key named by --key: a PEM key (load_any refuses another curve), or a raw anchor, which
    must be a P-256 or P-384 point when it has that shape, not a point of another curve."""
    key = keys.load_any(path)
    if isinstance(key, keys.HmacSecret):
        raise keys.KeyFileError(f'{path}: an HMAC-256 secret; give it with --mac-key')
    if isinstance(key, keys.KwSecret):
        raise keys.KeyFileError(f'{path}: an AES-KW secret, which checks no signature; give it with --recipient-key')
    if isinstance(key, bytes):
        keys.ec_point(key, path)
    return key


def _recipient_key(path):
    """--recipient-key: the device private key (PEM, or a 32-byte P-256 scalar or X25519 key, or a
    48-byte P-384 scalar), or the shared AES key wrap key (16 or 32 bytes). A public key cannot
    decrypt anything."""
    key = keys.load_any(path)
    if isinstance(key, keys.HmacSecret):
        raise keys.KeyFileError(f'{path}: an HMAC-256 secret, which decrypts nothing')
    if isinstance(key, bytes) and len(key) not in (16, 32, 48):
        raise keys.KeyFileError(f'{path}: {len(key)} raw bytes; --recipient-key is the device private key '
                                '(PEM, or a 32- or 48-byte scalar) or the 16- or 32-byte key wrap key')
    if not isinstance(key, bytes) and keys.public_of(key) is key:
        raise keys.KeyFileError(f'{path}: a public key; --recipient-key is the private key that decrypts')
    return key


def cmd_verify(a):
    pubs = [_verify_key(p) for p in a.key or []]
    macs = [_mac_key(p) for p in a.mac_key or []]
    payloads = {}
    for item in a.payload or []:
        if '=' not in item:
            return _fail(f'--payload takes URI=FILE, not {item}')
        uri, path = item.split('=', 1)
        payloads[uri] = open(path, 'rb').read()
    if a.payload_dir is not None and not os.path.isdir(a.payload_dir):
        return _fail(f'--payload-dir {a.payload_dir} is not a folder')
    data = open(a.envelope, 'rb').read()
    first = verify(data, skip_signature=True)
    # every payload the device fetches by URI; one carried in the envelope (#..., or any URI with
    # prefetch) is checked there, so it is not looked for in --payload-dir
    try:
        top = loads(data)
        integrated = {k for k in top.value if isinstance(k, str)} if isinstance(top, Tag) and \
            isinstance(top.value, dict) else set()
    except DecodeError:
        integrated = set()
    fetched = [u for u in dict.fromkeys(first.fetches)
               if u is not None and not u.startswith('#') and u not in integrated]
    unreadable, missing = [], []        # (uri, reason) the folder cannot hold; (uri, file) it lacks
    if a.payload_dir is not None:
        for uri in fetched:
            if uri in payloads:
                continue                # --payload names this one's file
            try:
                f = release.payload_file(a.payload_dir, uri)
            except release.ReleaseError as e:
                unreadable.append((uri, str(e)))
                continue
            if os.path.isfile(f):
                payloads[uri] = open(f, 'rb').read()
            else:
                missing.append((uri, f))
    vendor, klass = _expected_identity(a)
    recipient = _recipient_key(a.recipient_key) if a.recipient_key else None
    unsigned = not pubs and not macs
    # with no key verify fails the signature itself; the line below says how to go on without one
    report = verify(data, pubs, payloads, vendor, klass, recipient, mac_keys=macs, skip_signature=unsigned)
    for uri, why in unreadable:
        report.add(f'payload "{uri}"', False, f'not looked for in {a.payload_dir}: {why}')
    for uri, f in missing:
        # a folder that lacks a payload would pass silently, and the device would then fail to
        # fetch it; only a payload hosted elsewhere is meant to be absent, and --skip-missing says so
        if a.skip_missing:
            report.add(f'payload "{uri}"', None, f'not in {a.payload_dir}, not checked (--skip-missing)')
        else:
            report.add(f'payload "{uri}"', False, f'not in {a.payload_dir} (looked for {f}); '
                                                  'pass --skip-missing if it is hosted elsewhere')
    if a.payload_dir is None:
        for uri in fetched:
            if uri not in payloads:
                report.add(f'payload "{uri}"', None, 'not checked; pass --payload or --payload-dir')
    if unsigned and not a.skip_signature:
        report.add('signature', False, 'no --key or --mac-key given; pass --skip-signature to check '
                                       'everything else without it')
    print(report)
    if report.sequence_number is not None:
        n = len({tuple(c['id']) for c in report.components if not c.get('staging')})
        slots = sum(1 for c in report.components if 'slot' in c)
        print(f'sequence {report.sequence_number}, {n} component{"s" if n != 1 else ""}'
              f'{f" ({slots} A/B slots)" if slots else ""}, '
              f'profile {report.profile_text or "unknown"}')
    if report.ok and unsigned:
        print('note: --skip-signature: the signature was not checked, so this does not show who made it')
    return 0 if report.ok else 1


def _json_bytes(obj):
    """Byte strings, such as the encryption info of a component, as hex in the JSON summary."""
    if isinstance(obj, (bytes, bytearray)):
        return obj.hex()
    raise TypeError(f'{type(obj).__name__} is not JSON serializable')


# verify checks whose failure means the envelope is not one inspect can show faithfully
_STRUCTURE_CHECKS = frozenset({'structure', 'envelope is a map', 'authentication wrapper and manifest present',
                               'authentication wrapper', 'command sequences', 'manifest version 1',
                               'sequence number', 'URIs are text', 'encryption info structure',
                               'authentication blocks', 'manifest members', 'deterministic CBOR',
                               'deterministic CBOR inside the members', 'components', 'reference URI',
                               'envelope keys', 'dependencies', 'command structure'})


def cmd_inspect(a):
    data = open(a.envelope, 'rb').read()
    try:
        top = loads(data)
    except DecodeError as e:
        return _fail(f'{a.envelope} is not CBOR: {e}')
    if not (isinstance(top, Tag) and top.tag == codes.ENVELOPE_TAG and isinstance(top.value, dict)):
        return _fail(f'{a.envelope} is not a SUIT envelope (#6.107 holding a map)')
    r = verify(data, skip_signature=True)   # never raises: whatever is malformed is a failed check

    def malformed(broken):
        return _fail(f'{a.envelope} is a malformed SUIT envelope: ' +
                     '; '.join(f'{c.name}' + (f': {c.detail}' if c.detail else '') for c in broken))

    # An envelope whose structure is broken is refused, text or --json, even where it would print:
    # a script must never take it for a good one with no components. A bad signature, digest or
    # identifier leaves it an envelope, which inspect shows so it can be looked into.
    broken = [c for c in r.checks if c.ok is False and c.name in _STRUCTURE_CHECKS]
    if broken:
        return malformed(broken)
    try:
        text = dump(data)
    except (DecodeError, ValueError, TypeError, KeyError, IndexError, AttributeError, RecursionError):
        # dump decodes as it prints and expects the structure of an envelope. Where verify found
        # the envelope malformed, that is the reason; on one verify accepts, it is a bug in dump,
        # and the traceback stays.
        broken = [c for c in r.checks if c.ok is False]
        if not broken:
            raise
        return malformed(broken)
    if a.json:
        print(json.dumps({'size': len(data), 'sequence_number': r.sequence_number, 'profile': r.profile,
                          'profile_text': r.profile_text,
                          'components': r.components},
                         indent=2, default=_json_bytes))
        return 0
    print(text)
    return 0


def parser():
    ap = argparse.ArgumentParser(prog='esp-suit', description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True, metavar='COMMAND')

    p = sub.add_parser('keygen', help='create a signing, MAC or device key')
    p.add_argument('key', help='private key file to write')
    p.add_argument('--type', choices=keys.KINDS, default='p256',
                   help=f'{_kinds(keys.SIGNING_KINDS)} to sign; {_kinds(keys.MAC_KINDS)} for a MAC; '
                        f'{_kinds(keys.DEVICE_KINDS)} for a device decryption key; '
                        f'{_kinds(keys.KEY_WRAP_KINDS)} for a shared key wrap key (default p256)')
    p.add_argument('--anchor', metavar='FILE', help='also write the public key the device embeds')
    p.add_argument('--scalar', metavar='FILE',
                   help='also write the private key (32 bytes; 48 for p384), to embed as a payload decryption key '
                        f'({", ".join(keys.DEVICE_KINDS)})')
    p.add_argument('--device-secret', metavar='FILE',
                   help=f'with --type {_kinds(list(keys.SECRET_BYTES))}, also write the raw secret the device embeds')
    p.add_argument('--hss-levels', type=int, default=2, help='HSS levels (default 2)')
    p.add_argument('--lms-height', type=int, default=10, choices=(5, 10, 15, 20, 25),
                   help='height of each LMS tree (default 10: 2**20 signatures with 2 levels)')
    p.add_argument('--force', action='store_true', help='replace an existing key file')
    p.set_defaults(func=cmd_keygen)

    p = sub.add_parser('anchor', help='trust anchor of a key, for the device')
    p.add_argument('key', help='private or public key file')
    p.add_argument('-o', '--output', metavar='FILE', help='write the public key bytes to FILE')
    p.add_argument('--c-array', metavar='NAME', help='print a C initializer named NAME')
    p.set_defaults(func=cmd_anchor)

    p = sub.add_parser('ids', help='vendor and class UUIDs as a C header')
    p.add_argument('--vendor', help='vendor domain, for example espressif.com')
    p.add_argument('--pen', type=int, help='vendor private enterprise number, instead of --vendor')
    p.add_argument('--class', dest='klass', required=True, help='class name, for example my-board-rev2')
    p.add_argument('-o', '--output', metavar='FILE', help='write the header to FILE')
    p.set_defaults(func=cmd_ids)

    p = sub.add_parser('create', help='signed envelope from a release description')
    p.add_argument('release', help='release description (JSON)')
    p.add_argument('-o', '--output', metavar='FILE', help='envelope path (default: release name + .suit)')
    p.add_argument('--info', metavar='FILE', help='summary path (default: envelope name + .info.json)')
    p.add_argument('--key', action='append', metavar='FILE', help='signing key, repeatable; replaces signing.keys')
    p.add_argument('--alg', choices=sorted(codes.AUTH_ALGS), help='signature or MAC algorithm (default: from the key)')
    p.add_argument('--profile', choices=list(codes.ALL_PROFILES),
                   help='profile to build and check against: draft-ietf-suit-mti, or esp-suit\'s own '
                        'esp-... P-384 profiles; replaces "profile"')
    p.add_argument('--sever-install', action='store_true', help='carry the install sequence outside the manifest')
    p.add_argument('--inline-text', action='store_true', help='keep the text inside the manifest')
    p.add_argument('--min-seq', type=int, default=0, help='refuse a sequence number below this')
    p.add_argument('--build-dir', help='also refuse one below CONFIG_ESP_SUIT_OTA_INITIAL_SEQ of this build')
    p.add_argument('--payload-dir', metavar='DIR',
                   help='write every payload fetched by URI into DIR, as the device receives it '
                        '(default: <envelope>.payloads when one of them is encrypted)')
    p.set_defaults(func=cmd_create)

    p = sub.add_parser('verify', help='check an envelope the way the device will')
    p.add_argument('envelope')
    p.add_argument('--key', action='append', metavar='FILE',
                   help='trusted public key, repeatable: PEM key, anchor or HSS-LMS public key; '
                        'checks signatures (COSE_Sign1) only')
    p.add_argument('--mac-key', action='append', metavar='FILE',
                   help='HMAC secret, repeatable: checks MACs (COSE_Mac0) only, for the HMAC profile')
    p.add_argument('--skip-signature', action='store_true',
                   help='check everything but the signature; without it, verify needs --key or --mac-key')
    p.add_argument('--payload', action='append', metavar='URI=FILE', help='check a payload the device will fetch')
    p.add_argument('--payload-dir', metavar='DIR',
                   help='check every fetched payload in DIR, as create writes it; one missing there fails')
    p.add_argument('--skip-missing', action='store_true',
                   help='with --payload-dir: a payload missing from DIR (hosted elsewhere) is not a failure')
    p.add_argument('--vendor', help='expected vendor domain')
    p.add_argument('--pen', type=int, help='expected vendor enterprise number, instead of --vendor')
    p.add_argument('--class', dest='klass', help='expected class name (needs --vendor or --pen)')
    p.add_argument('--class-id', metavar='HEX', help='expected class UUID itself, 16 bytes in hex, instead of --class')
    p.add_argument('--recipient-key', metavar='FILE',
                   help=f'device private key ({_kinds(keys.DEVICE_KINDS)}) or key wrap key '
                        f'({_kinds(keys.KEY_WRAP_KINDS)}), to decrypt payloads and check them')
    p.set_defaults(func=cmd_verify)

    p = sub.add_parser('inspect', help='print an envelope with every field named')
    p.add_argument('envelope')
    p.add_argument('--json', action='store_true', help='print the components as JSON instead')
    p.set_defaults(func=cmd_inspect)
    return ap


def main(argv=None):
    a = parser().parse_args(argv)
    try:
        return a.func(a)
    except (release.ReleaseError, keys.KeyFileError, OSError) as e:
        return _fail(str(e))


if __name__ == '__main__':
    sys.exit(main())
