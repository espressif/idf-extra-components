# esp-suit

`esp-suit` is the host tool of the `esp_suit_ota` ESP-IDF component, this `esp_suit_ota` installs firmware and data from a signed [SUIT](https://datatracker.ietf.org/doc/draft-ietf-suit-manifest/) manifest.
One manifest can update the app and several data partitions together.

The tool makes the keys and identifiers the firmware is built with, turns a short JSON description
into a signed envelope the device can install, encrypts payloads for a device, and checks an
envelope the way the device will before you publish it.

Everything it writes is standard SUIT (draft-ietf-suit-manifest-38, -firmware-encryption-26 and
-mti-23), **with no Espressif-specific fields**.

## Installation

```
pip install -e esp_suit_ota/tools
```

The tool needs Python 3.13 or later, and three packages: `cbor2`,
`cryptography`, and `pyhsslms` for HSS/LMS signatures. You can also run it without installing:

```
python esp_suit_ota/tools/esp_suit.py <command> ...
```

| Command | What it does |
|---|---|
| `keygen` | Make a key: signing (P-256, P-384, Ed25519, HSS/LMS), MAC, or a device's decryption key |
| `anchor` | Print or write the public key the firmware embeds |
| `ids` | Make the vendor and class identifiers as a C header |
| `create` | Build a signed envelope from a release description |
| `verify` | Check an envelope, and its payloads, the way the device will |
| `inspect` | Print an envelope with every field named |

## Make a signing key

This writes a P-256 private key with mode 0600, and the 65-byte trust anchor that the firmware
embeds and checks every manifest against.

```
esp-suit keygen keys/manifest.pem --anchor main/keys/anchor_p256.bin
```

- The private key stays on your build machine. The anchor is public and goes into the firmware.
- `--force` replaces an existing key file. Without it an existing file is an error.

> **WARNING:** a signing key lets anyone who holds it install firmware on your devices. Keep it
> off shared machines and out of the repository.

## Algorithm profiles

The tool writes all six profiles of
[draft-ietf-suit-mti-23](https://datatracker.ietf.org/doc/draft-ietf-suit-mti/), which section 3
makes mandatory for a manifest author. A device needs only the profiles it implements.

| Profile | Signing key (`--type`) | Device key (`--type`) | Release description |
|---|---|---|---|
| `suit-sha256-hmac-a128kw-a128ctr` | `hmac`, a shared secret | `aes128kw` | `"encryption": {"kek": ...}` |
| `suit-sha256-esp256-ecdh-a128ctr` | `p256` | `p256` | `"encryption": {"recipient": ..., "content": "A128CTR"}` |
| `suit-sha256-ed25519-ecdh-a128ctr` | `ed25519` | `x25519` | `"encryption": {"recipient": ..., "content": "A128CTR"}` |
| `suit-sha256-esp256-ecdh-a128gcm` | `p256` | `p256` | `"encryption": {"recipient": ...}` |
| `suit-sha256-ed25519-ecdh-chacha-poly` | `ed25519` | `x25519` | `"encryption": {"recipient": ..., "content": "ChaCha20/Poly1305"}` |
| `suit-sha256-hsslms-a256kw-a256ctr` | `hss-lms` | `aes256kw` | `"encryption": {"kek": ...}` |

- Put `"profile": "<name>"` in the release description, or pass `--profile`. The tool then fills in
  the algorithms the profile uses, and refuses a key or an `encryption` block that does not fit.
- `create`, `verify` and `inspect --json` name the profile an envelope fits, or say it fits none.
- An HMAC secret and an AES key wrap key are shared with the device: the same secret is built
  into the firmware, so anyone who reads that firmware can make or decrypt releases for it.
- An HMAC secret is the armoured file `keygen --type hmac` writes (`-----BEGIN SUIT HMAC-256
  SECRET-----`). The tool never takes a raw file as one, because a public anchor is a raw file
  too (a 32-byte Ed25519 or X25519 anchor cannot be told from a secret), and a MAC made with a
  public key could be made by anyone. `verify` takes the secret with `--mac-key`, never with
  `--key`.

### esp-suit private profiles (P-384)

> **NOTE:** these two profiles are esp-suit's own. They are **not** draft-ietf-suit-mti profiles
> and are **not** in the IANA "COSE SUIT Algorithm Profiles" registry, which holds the six above
> and takes a new entry only through an RFC. The `esp-` prefix keeps them from passing for
> registered ones. A device built for the registered profiles does not accept them: its firmware
> must verify ECDSA P-384 and do ECDH on P-384.

Each is the ESP256 profile of the same name with P-384 in both places: ESP384 signing and
ECDH-ES on P-384.

| Profile | Signing key (`--type`) | Device key (`--type`) | Release description |
|---|---|---|---|
| `esp-sha256-esp384-ecdh-a128ctr` | `p384` | `p384` | `"encryption": {"recipient": ..., "content": "A128CTR"}` |
| `esp-sha256-esp384-ecdh-a128gcm` | `p384` | `p384` | `"encryption": {"recipient": ...}` |

- `"profile"` and `--profile` take these names like the registered ones, and the tool checks every
  algorithm in the same way.
- `create`, `verify` and `inspect --json` name a release that fits one, and always add
  `esp-suit private: not a draft-ietf-suit-mti profile, not in the IANA registry`.
- A release that mixes curves, P-384 signing with a P-256 device key or the other way round, fits
  no profile.

### Outside the profiles: P-384 signing and SHA-384 digests

- A P-384 key signs ESP384 (RFC 9864) by default. `"alg": "ES384"` or `--alg ES384` signs the
  older ES384 (RFC 9053), which IANA marks deprecated but which libcsuit, Arm's suit-tool and
  Nordic's suit-generator use. Both are ECDSA on P-384 with SHA-384, with a 96-byte signature.
- `"digest": "SHA-384"` in the release description digests with SHA-384 instead of SHA-256. It
  applies to every digest in the manifest: the manifest digest, severed members, images and
  fetched ciphertext. `verify` takes each digest's algorithm from the envelope.
- Every profile, registered or private, digests with SHA-256, so a SHA-384 release fits none.
  ES384 fits none either: the private profiles sign ESP384.

### Recommended: post-quantum signatures (HSS/LMS)

draft-ietf-suit-mti-23 recommends that devices implement `suit-sha256-hsslms-a256kw-a256ctr`, the
post-quantum profile. Follow that recommendation for a new product when its firmware supports
HSS/LMS:

```
esp-suit keygen keys/manifest.hss --type hss-lms --anchor main/keys/anchor_hss.bin
esp-suit keygen keys/device.aes256kw --type aes256kw
```

```json
"profile": "suit-sha256-hsslms-a256kw-a256ctr",
"encryption": { "kek": "keys/device.aes256kw" },
"signing": { "keys": ["keys/manifest.hss"] }
```

Use the ESP256 or Ed25519 profiles when the firmware does not yet support HSS/LMS, or when
signature size matters more than long-term security.

> **WARNING:** an HSS/LMS key is stateful. Every signature rewrites the key file, and a copy, or a
> key restored from a backup, signs with one-time keys already used, which gives the key away.
> Keep exactly one copy and sign on one machine.
>
> Several `create` runs on one machine may share the key: each signature takes an exclusive lock
> on `<key>.lock` (left beside the key, do not delete it), reads the state again, and writes the
> new state to disk before the signature is used. Keep the key on a local disk, since a network
> file system may not honour the lock.

## Make a key of another kind

```
esp-suit keygen keys/manifest_p384.pem --type p384 --anchor main/keys/anchor_p384.bin
esp-suit keygen keys/manifest_ed.pem --type ed25519 --anchor main/keys/anchor_ed25519.bin
esp-suit keygen keys/manifest.hss --type hss-lms --anchor main/keys/anchor_hss.bin
esp-suit keygen keys/manifest.hmac --type hmac --device-secret main/keys/hmac_secret.bin
```

- `--type hss-lms` makes a two-level HSS key with LMS trees of height 10, which signs 2**20 times.
  `--hss-levels` and `--lms-height` change that. Height 10 takes about ten seconds to generate,
  and about as long again every time `create` loads the key.
- `--type p384` writes a P-384 private key and a 97-byte anchor. It is outside the registered
  profiles: see [esp-suit private profiles](#esp-suit-private-profiles-p-384).
- `--type hmac` writes the secret armoured, with mode 0600; `--device-secret` also writes its raw
  32 bytes for the firmware (keep that file out of public builds; the tool never reads it as a
  secret). `aes128kw` and `aes256kw` write the key wrap key armoured the same way, and take
  `--device-secret` for its raw 16 or 32 bytes: a raw file is never read as a key wrap key, since
  a 32-byte Ed25519 or X25519 anchor would pass for one. None has an anchor.

## Make a device key for encrypted payloads

A device that decrypts payloads needs a key pair of its own, separate from the signing key. Run
`keygen` a second time, and add `--scalar` to write the 32-byte private scalar the firmware embeds:

```
esp-suit keygen keys/device.pem --anchor keys/device_pub.bin --scalar keys/device_key.bin
```

The release description names one file from each pair: the signing private key, and the device
public key.

```json
{
  "components": [
    { "id": ["esp32c5", "app"], "file": "build/app.bin", "uri": "app.bin" }
  ],
  "encryption": { "recipient": "keys/device_pub.bin", "content": "A128GCM" },
  "signing": { "keys": ["keys/manifest.pem"] }
}
```

Two files go into the firmware: `main/keys/anchor_p256.bin` verifies the signature, and
`keys/device_key.bin` decrypts the payload. `keys/device.pem` stays on your machine, for
`esp-suit verify`.

For the Ed25519 profiles the device key is X25519, made with `--type x25519`, and `--scalar`
writes its raw 32-byte private key. For the private P-384 profiles the device key is P-384, made
with `--type p384`: its anchor is 97 bytes and `--scalar` writes a 48-byte scalar. For the HMAC and HSS/LMS profiles there is no key pair: make a
key wrap key with `--type aes128kw` or `aes256kw`, name it under `"encryption": {"kek": ...}`,
and build the same file into the device.

## Get the trust anchor of an existing key

```
esp-suit anchor keys/manifest.pem -o main/keys/anchor_p256.bin
esp-suit anchor keys/manifest.pem --c-array suit_anchor
```

- It accepts a private or public key of any kind and gives the bytes the device embeds: the
  65-byte P-256 point, the 97-byte P-384 point, the 32-byte Ed25519 or X25519 key, or the 60-byte
  HSS public key.
- P-256 (secp256r1) and P-384 (secp384r1) are the only elliptic curves: every command refuses an
  EC key on another curve (P-521, secp256k1, ...), and a 65- or 97-byte point that is not on
  P-256 or P-384.
- With neither option it prints the anchor as hex.

## Make the vendor and class identifiers

The device checks these before it writes anything, so the firmware and every release must agree on
them. This writes them as a C header.

```
esp-suit ids --vendor example.com --class my-board-rev2 -o main/suit_identity.h
```

- The vendor identifier is UUIDv5 of the domain, and the class identifier is UUIDv5 of the class
  name under it (draft section 8.4.8.2). The same two strings always give the same identifiers.
- `--pen 41381` replaces `--vendor` for a private enterprise number.
- Choose the class name per product and hardware revision, not per firmware version.
- A class identifier made some other way can be given to `create` as `"class_id"` (16 bytes in
  hex) instead of `"class"`.

## Make a release

This reads the release description, signs the manifest, and writes the envelope the device fetches
together with a JSON summary of what went into it.

```
esp-suit create release.json
```

- It writes `release.suit` and `release.info.json` beside the description. `-o` and `--info`
  change those.
- It verifies the envelope before writing anything, and writes the envelope, the summary and the
  payload files only when every check has passed: all of them, or none, so an earlier release in
  the same place is never left half-replaced. It refuses to write over one of its own inputs (the
  release description, a key, a payload file) or to write two outputs to one name, case ignored.
- `--key PEM` overrides `signing.keys`, and may be given more than once.
- `--alg` selects the signature or MAC algorithm. By default the key decides: ESP256 for P-256,
  ESP384 for P-384, Ed25519 or HSS-LMS. `--alg ES256` signs P-256 as ES256, and `--alg ES384`
  signs P-384 as ES384. An HMAC secret file makes HMAC-256 MACs; a raw file signs nothing,
  since it could also be a public key.
- `--profile NAME` builds to one of the six profiles, or one of the two esp-suit private
  profiles, and checks the release against it.
- `--min-seq N` and `--build-dir DIR` refuse a sequence number below `N`, or below
  `CONFIG_ESP_SUIT_OTA_INITIAL_SEQ` of that ESP-IDF build, read from its `sdkconfig`. Prefer
  `--build-dir`.
- `--sever-install` and `--inline-text` move the install sequence and the text out of or into the
  manifest. Both are optional.
- `--payload-dir DIR` writes every payload the device fetches by URI into `DIR`, laid out by URI,
  exactly as the device must receive it. Host that directory next to `release.suit`. A component
  given by digest has no file to write, and is left out.

### Encrypted payloads are new files

With an `encryption` block, every payload fetched by URI is encrypted with a content key made for
this release only. Its ciphertext exists nowhere else, so `create` always writes it, to
`release.payloads/` unless `--payload-dir` names another directory:

```
$ esp-suit create release.json
wrote release.suit (612 bytes, sequence 7, 1 component) and release.info.json
wrote release.payloads/app.bin (1601856 bytes, encrypted)
host the files in release.payloads where the device resolves each URI
```

Host `release.payloads/app.bin`, not `build/app.bin`. A device that is handed the plaintext fails
its digest check. A payload carried inside the envelope (a `#` URI) needs no file.

The device never decrypts while it fetches. As in the encryption draft (section 4, Figures 14 and
15), each encrypted payload is fetched into a staging component and checked against the digest
of its ciphertext, then copied, decrypting, into its own component and checked against the digest
of its plaintext. The staging component is `["staging"]` unless `"staging"` in the release names
another; see [docs/release_json.md](docs/release_json.md).

## Check a release before publishing it

This runs the device's own checks on your machine, and exits non-zero if any of them fails.

```
esp-suit verify release.suit --key main/keys/anchor_p256.bin \
    --vendor example.com --class my-board-rev2 --payload-dir release.payloads
```

- Give `--key` the anchor file, so you check with exactly the bytes the device holds. `--key`
  checks signatures only. For the HMAC profile, give the secret with `--mac-key` instead: it
  checks MACs only, and takes only the secret file, never a raw one. Without either, verify fails; pass
  `--skip-signature` to check everything else on purpose, and the report says the signature was
  not checked.
- Beyond the signature, verify fails a manifest that a device would take but should not:
  - a command that no SUIT draft defines, or a malformed command sequence, which a device aborts
    on. A command of an extension draft (draft-ietf-suit-update-management, -trust-domains) is
    listed as `skip`: it is valid SUIT, but neither the tool nor esp_suit_ota runs it;
  - a manifest with no shared sequence, or a shared sequence that never checks the vendor and the
    class identifier, so any device would take the update;
  - a fetch or a copy into a component that is not followed by `condition-image-match` on it, so a
    changed payload would be installed. For an encrypted payload the rules of the encryption
    draft (section 7) apply: a copy that decrypts needs no check of its own when the ciphertext
    was checked before it (Figure 15) or the cipher is AEAD (AES-GCM, ChaCha20/Poly1305), and
    a check after the copy covers the fetch of the ciphertext too (Figure 14);
  - `encryption-info` set for a fetch: the draft decrypts on copy or write only;
  - a signature block whose `crit` header names a header the tool does not understand
    (RFC 9052, section 3.1), whatever its signature.
- A COSE_Sign1 with EdDSA (-8), as older manifests are signed, is checked with an Ed25519 key.
  `create` signs Ed25519 (-19) only.
- `--vendor DOMAIN` or `--pen NUMBER` checks the vendor identifier, whichever form the release
  used (`vendor` or `vendor_pen`). `--class NAME` checks the class identifier hashed under that
  vendor, so it needs one of them; `--class-id HEX` checks a class UUID given as such, as in the
  draft's examples (`--vendor arm.com --class-id 1492af14-2569-5e48-bf42-9b2d51f2ab45`).
- `--payload URI=FILE` checks one payload that is fetched rather than carried in the envelope. The
  URI must match the component's `uri` field exactly.
- `--payload-dir DIR` checks every fetched payload in a directory that `create` wrote. A payload
  missing from `DIR` fails, since the device could not fetch it; `--skip-missing` makes that a
  note, for a payload given by `digest` that is hosted elsewhere. `--payload URI=FILE` names the
  file for one URI and takes precedence. Without either option, each fetched payload is listed as
  not checked.
- `--recipient-key FILE` is the device's private key (P-256, P-384 or X25519, as PEM or as the
  `--scalar` file), or the shared key wrap key, which lets verify decrypt an encrypted payload and check its digest.
- Every line is marked `ok`, `FAIL` or `skip`, with the reason beside it.
- A slotted component is checked slot by slot: each slot's payload against that slot's digest
  and size. The summary line reads, for example, `1 component (2 A/B slots)`.

## Look inside an envelope

```
esp-suit inspect release.suit
esp-suit inspect release.suit --json
```

- The first form prints the envelope in CBOR diagnostic notation with every field named, which is
  the quickest way to see why a device rejected something.
- `--json` prints the size, the sequence number, the profile and the component list, for
  scripts. A slotted component appears once per slot, with a `slot` field.
- A file that is not CBOR, not a SUIT envelope, or a malformed one, is refused with the reason
  and exit status 2.

## The release description

A release description is JSON. The guide starts with the smallest file that works, adds one section
per thing you may want, and ends with every key listed:
[Release description in JSON](docs/release_json.md).

## References

- [draft-ietf-suit-manifest](https://datatracker.ietf.org/doc/draft-ietf-suit-manifest/), the
  manifest format. The tool follows revision 38.
- [draft-ietf-suit-mti](https://datatracker.ietf.org/doc/draft-ietf-suit-mti/), the algorithm
  profiles. The tool follows revision 23. The two `esp-` profiles are esp-suit's own, not from it.
- [RFC 9864](https://www.rfc-editor.org/rfc/rfc9864), the fully specified ECDSA algorithms
  ESP256 and ESP384.
- [RFC 8778](https://www.rfc-editor.org/rfc/rfc8778) and [RFC 8554](https://www.rfc-editor.org/rfc/rfc8554),
  HSS/LMS signatures in COSE.
- [draft-ietf-suit-firmware-encryption](https://datatracker.ietf.org/doc/draft-ietf-suit-firmware-encryption/),
  encrypted payloads.
- [RFC 9052](https://www.rfc-editor.org/rfc/rfc9052) and
  [RFC 9053](https://www.rfc-editor.org/rfc/rfc9053), COSE.
- [RFC 8949](https://www.rfc-editor.org/rfc/rfc8949), the CBOR encoding the tool emits.
