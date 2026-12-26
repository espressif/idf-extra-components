# Release description in JSON

A release description tells `esp-suit create` what goes into one release. It is a JSON file, and
JSON is the only format the tool reads.

**Paths inside the file are relative to the file itself**, not to the directory you run the command
from.

A build writes two files. `release.json` gives you `release.suit`, the envelope the device
fetches, and `release.info.json`, a summary of what went into it. The summary is never written
over the description.

JSON has no comments, so everything here is explained in the text rather than beside the lines.
[A complete file with everything in it](#a-complete-file-with-everything-in-it) is a working
sample to start from.

## The smallest file that works

```json
{
  "sequence_number": 1,
  "vendor": "example.com",
  "class": "my-board-rev2",
  "components": [
    { "id": ["esp32c5", "app"], "file": "build/app.bin", "uri": "app.bin" }
  ],
  "signing": { "keys": ["keys/manifest.pem"] }
}
```

```
esp-suit create release.json
```

- `sequence_number` must be higher than the one already installed, or the device refuses the
  release.
- `vendor` and `class` must be the same two strings you gave to `esp-suit ids`, or the device
  answers `ESP_ERR_SUIT_OTA_CONDITION`.
- The last part of a component identifier, `app` here, names the target on the device.
- `uri` is where the device fetches the payload. A relative one resolves against the URL of the
  manifest.

## Carry the payload inside the envelope

Start the URI with `#` and the payload travels inside `release.suit` instead of being fetched
separately. That costs one network connection instead of two.

```json
"components": [
  { "id": ["esp32c5", "app"], "file": "build/app.bin", "uri": "#app" }
]
```

## Update more than one component

```json
"components": [
  { "id": ["esp32c5", "app"], "file": "build/app.bin", "uri": "app.bin" },
  { "id": ["esp32c5", "f1"],  "file": "f1.bin",        "uri": "f1.bin" },
  { "id": ["esp32c5", "cfg"], "file": "cfg.bin",       "uri": "#cfg" }
]
```

- At most 16 components, and no identifier twice.
- If the firmware puts two targets in one group, a release must update all of them or none, or
  the device answers `ESP_ERR_SUIT_OTA_GROUP`.

## Skip a component that is already installed

```json
"components": [
  { "id": ["esp32c5", "app"], "file": "build/app.bin", "uri": "app.bin",
    "skip_if_installed": true }
]
```

The device hashes what it already has and skips the download when it matches.

## Install into A/B slots

Give a component one entry per slot instead of `file` and `uri`. The device installs the slot it
is not running from, and fetches that slot's payload:

```json
"components": [
  { "id": ["esp32c5", "app"],
    "slots": [
      { "file": "build/app_a.bin", "uri": "app_a.bin" },
      { "file": "build/app_b.bin", "uri": "app_b.bin" }
    ] }
]
```

- This is the standard A/B layout of the SUIT manifest draft, section 7.7: a try-each with one
  branch per slot, each setting `component-slot`, checking it, then setting that slot's digest,
  size and URI. It is Appendix B Example 3.
- Each slot is its own payload: it may be encrypted, carried in the envelope with `#name`, or given
  by `digest` and `size`. `skip_if_installed` and `fetch_args` sit on the component and apply to
  every slot.
- The firmware side of slot selection is a separate step; check that your device supports it
  before you ship a slotted release.

## Give the digest instead of the file

When the payload is built or hosted somewhere else, give its SHA-256 (or SHA-384, with
`"digest": "SHA-384"` at the top level) and size instead of the file. The tool never reads it:

```json
"components": [
  { "id": ["esp32c5", "app"], "uri": "https://cdn.example.com/app.bin",
    "digest": "3f2a...64 hex digits...", "size": 1048576 }
]
```

- The digest and size describe the image that lands on the device, as with `file`.
- With `"digest": "SHA-384"` at the top level, the component's digest is 96 hex digits.
- Such a component cannot be SUIT-encrypted (there are no bytes to encrypt) or carried in the
  envelope. In a release with an `encryption` block, give it `"encrypt": false`.
- Without `uri`, nothing is installed. That describes an image the device already has, which it
  only checks, or checks and runs, as below.

## Check and run an image (secure boot)

`"invoke": true` adds the component to the invoke sequence, so the device runs it once it is
validated. With a digest and no `uri`, the release only checks the image already in place and
boots it, which is the secure boot template, Appendix B Example 0:

```json
"components": [
  { "id": ["esp32c5", "app"], "digest": "3f2a...", "size": 1048576, "invoke": true }
]
```

## Sign with more than one key

Every key adds a signature block, and a device accepts the release if it can verify any one of
them. This is how you rotate a signing key without leaving devices behind.

```json
"signing": {
  "keys": ["keys/old.pem", "keys/new.pem"],
  "alg": "ESP256",
  "kid": "mfg01"
}
```

## Sign with P-384

A P-384 key (`esp-suit keygen keys/manifest_p384.pem --type p384`) signs ESP384 by default. Set
`"alg": "ES384"` for devices built with libcsuit, Arm's suit-tool or Nordic's suit-generator,
which know only the older identifier:

```json
"signing": { "keys": ["keys/manifest_p384.pem"], "alg": "ES384" },
"digest": "SHA-384"
```

- `"digest"` is `"SHA-256"` (the default) or `"SHA-384"`, and applies to every digest in the
  manifest. It is independent of the key: P-256 can sign a SHA-384 manifest, and P-384 a SHA-256
  one.
- No registered draft-ietf-suit-mti profile uses P-384 or SHA-384. With a P-384 device key as
  well, a release fits one of esp-suit's private profiles, as below; otherwise it fits none.

## Encrypt the payloads

The device needs `CONFIG_ESP_SUIT_OTA_ENCRYPTED_PAYLOAD` and its own private key. Name the
device's public key here.

```json
"encryption": {
  "recipient": "keys/device_pub.bin",
  "content": "A128GCM"
}
```

- A fresh content key is made for every release and wrapped for that device, so no key is reused.
- `"content": "A128GCM"` is the `suit-sha256-esp256-ecdh-a128gcm` profile, and `"A128CTR"` the
  `suit-sha256-esp256-ecdh-a128ctr` profile.
- The device key may also be P-384 (PEM, or the 97-byte anchor from `keygen --type p384`), for
  ECDH-ES on P-384. Signed with P-384 too, that is one of esp-suit's private profiles below.
- Every payload the device fetches by URI is encrypted, so its ciphertext is a new file that
  exists only in this build. `esp-suit create` writes those files to `release.payloads/`, one per
  URI, and you host that directory, not the original payload files. A device that is handed the
  plaintext fails its digest check.
- Check the result, payload files included, with
  `esp-suit verify release.suit --key keys/anchor.bin --recipient-key keys/device.pem --payload-dir release.payloads`.
  Without `--recipient-key`, verify still checks each hosted file against the digest of its
  ciphertext, and reports the plaintext check as skipped.

### How the device receives an encrypted payload

A fetch never decrypts. As in the encryption draft (section 4, Figures 14 and 15), the manifest
has one more component, the staging component, and installs each encrypted payload in two steps:

1. Fetch the ciphertext into the staging component and check it against the digest and size of
   the ciphertext. Nothing unverified is decrypted, which matters most for AES-CTR, a cipher with
   no integrity of its own. When any encrypted component has `fetch_args`, every staged fetch
   sets its own, empty when it has none: parameters are never removed, so those of one fetch
   would otherwise go out with the next.
2. Copy it from the staging component into its own component. The copy decrypts, and the result
   is checked against the digest and size of the plaintext.

The staging component is the last in the manifest, named `["staging"]` unless the release says
otherwise. The device decides where it lives: a dedicated partition, or any area large enough for
the largest ciphertext. Every encrypted component and every slot uses the same one, one after
another.

```json
"staging": ["esp32c5", "staging"]
```

- `staging` is used only when something is encrypted; in a release with nothing encrypted it is
  refused.
- It cannot be the identifier of one of the components.
- The boot-time validate sequence leaves it out: it holds nothing once the update is installed.
- It is not the device's image, so the vendor and class are checked on the real components only,
  as in the draft's Appendix B. Those checks, and validate, set one component index at a time:
  a list of indexes is valid SUIT, but some parsers (libcsuit) refuse it.
- `release.info.json` lists `fetched_sha256` and `fetched_size` beside the plaintext `sha256` and
  `size` of each encrypted payload, and the staging identifier.

## Pick an algorithm profile

draft-ietf-suit-mti defines six profiles. Name one, and the tool fills in the algorithms it uses
and refuses a key or an `encryption` block that does not fit:

```json
"profile": "suit-sha256-ed25519-ecdh-chacha-poly",
"encryption": { "recipient": "keys/device_x25519_pub.bin" },
"signing": { "keys": ["keys/manifest_ed25519.pem"] }
```

The HMAC and HSS/LMS profiles wrap the content key with a key the device already holds, named
with `kek` instead of `recipient`:

```json
"profile": "suit-sha256-hsslms-a256kw-a256ctr",
"encryption": { "kek": "keys/device.aes256kw" },
"signing": { "keys": ["keys/manifest.hss"] }
```

The [tool README](../README.md#algorithm-profiles) lists the keys each profile takes.

### esp-suit's private P-384 profiles

`esp-sha256-esp384-ecdh-a128ctr` and `esp-sha256-esp384-ecdh-a128gcm` are the two ESP256 profiles
with P-384 for both the signing key and the device key. **They are esp-suit's own: not
draft-ietf-suit-mti profiles, and not in the IANA registry.** A device built for the registered
profiles does not accept them. The tool names them like any profile and marks them private in
every report:

```json
"profile": "esp-sha256-esp384-ecdh-a128gcm",
"encryption": { "recipient": "keys/device_p384_pub.bin" },
"signing": { "keys": ["keys/manifest_p384.pem"] }
```

They take ESP384 only (not ES384), and SHA-256 digests.

## Leave one component unencrypted

```json
"components": [
  { "id": ["esp32c5", "app"], "file": "build/app.bin", "uri": "app.bin" },
  { "id": ["esp32c5", "cfg"], "file": "cfg.bin", "uri": "cfg.bin", "encrypt": false }
],
"encryption": { "recipient": "keys/device_pub.bin" }
```

## Carry a pre-encrypted image

An image that is already encrypted, such as one made by `esp_encrypted_img`, is a payload like any
other. The tool carries its bytes unchanged, the digest covers those encrypted bytes, and the
application on the device decrypts them.

```json
"components": [
  { "id": ["esp32c5", "app_pre_enc"], "file": "build/app_pre_enc.bin", "uri": "app_pre_enc.bin" }
]
```

- With an `encryption` block in the same release, add `"encrypt": false` to this component to
  keep it out of SUIT encryption, or leave it in and the image is encrypted twice: SUIT decrypts
  its layer and hands the device the pre-encrypted image.
- `--payload-dir www` writes it, with every other fetched payload, into one directory to host.

## Add a description and a reference URI

```json
"reference_uri": "https://ota.example.com/release.suit",
"text": {
  "en": {
    "update-description": "1.2.3: fixes the sensor timeout",
    "manifest-description": "nightly build"
  }
}
```

A component can carry its own text, which goes into the same language map under its identifier:

```json
{ "id": ["esp32c5", "app"], "file": "build/app.bin", "uri": "app.bin",
  "text": { "en": { "vendor-domain": "example.com", "component-description": "main application" } } }
```

Each language is a tag such as `en`, `en-US` or `zh-Hant` (the draft's `tag38-ltag`: letters,
then `-` and letters or digits). `en_US` or an empty tag is refused.

Release text fields: `manifest-description`, `update-description`, `manifest-json-source`,
`manifest-yaml-source`. Component text fields: `vendor-name`, `model-name`, `vendor-domain`,
`model-info`, `component-description`, `component-version` (the manifest draft, section 8.4.4),
and `version-required`, `current-version` (draft-ietf-suit-update-management, sections 3.3 and
3.4). Any other field name is refused.

The text is severed by default, which means it can be stripped before the envelope reaches a
device without breaking the signature. `esp-suit create --inline-text` keeps it inside the
manifest instead. `"sever_install": true`, like `esp-suit create --sever-install`, carries the
install sequence outside the manifest too.

Non-ASCII text may be written either way. `"Grüße"` and `"Grüße"` in a UTF-8 file are
the same string and give the same envelope.

## Take the sequence number from the time

`sequence_number` is required: it is the anti-rollback counter, and a release file without one is
refused. Give a whole number for every release you publish, one above the last.

For development builds the time can stand in for it, but only when you ask:

```json
"sequence_number": "auto-utc"
```

- It is seconds since 1970, taken from `SOURCE_DATE_EPOCH` when that is set, as reproducible
  builds set it, and from the build machine's clock otherwise. `create` prints which:
  `sequence 1700000000 (auto-utc from SOURCE_DATE_EPOCH)`.
- With `SOURCE_DATE_EPOCH`, the same release file builds the same envelope every time.
- From the clock, two builds in the same second get the same number, and the device installs only
  the first. A clock set ahead is worse: the devices store that number, and refuse every normal
  release until the real date passes it. Prefer explicit numbers for anything that ships.
- Pair it with `esp-suit create --build-dir build` so a release can never fall below the floor
  compiled into the firmware.
- `SOURCE_DATE_EPOCH` is usually the time of the last commit. A fix built later from an older
  branch then gets a lower number than a release already out, and devices refuse it. With
  `auto-utc`, pass the last published number as `esp-suit create --min-seq N`, and the tool
  refuses a release below it.

## A complete file with everything in it

```json
{
  "sequence_number": 42,
  "vendor": "example.com",
  "class": "my-board-rev2",
  "reference_uri": "https://ota.example.com/release.suit",
  "sever_install": false,
  "text": { "en": { "update-description": "1.2.3: fixes the sensor timeout" } },
  "components": [
    { "id": ["esp32c5", "app"],
      "slots": [ { "file": "build/app_a.bin", "uri": "app_a.bin" },
                 { "file": "build/app_b.bin", "uri": "app_b.bin" } ],
      "skip_if_installed": true, "invoke": true,
      "text": { "en": { "component-description": "main application" } } },
    { "id": ["esp32c5", "cfg"], "file": "cfg.bin", "uri": "#cfg", "encrypt": false },
    { "id": ["esp32c5", "model"], "uri": "https://cdn.example.com/model.bin",
      "digest": "3f2a...64 hex digits...", "size": 524288, "encrypt": false }
  ],
  "encryption": {
    "recipient": "keys/device_pub.bin",
    "content": "A128GCM",
    "key_wrap": "A128KW",
    "salt": 16
  },
  "signing": {
    "keys": ["keys/manifest.pem"],
    "alg": "ESP256"
  }
}
```

## Every key

**Top level**

| Key | Type | Required | Meaning |
|---|---|---|---|
| `sequence_number` | whole number from 0 to 2^64 - 1, or `"auto-utc"` | yes | Anti-rollback counter. Must exceed the installed one. `"auto-utc"` takes `SOURCE_DATE_EPOCH` or the clock. |
| `vendor` | string | yes, unless `vendor_pen` | Domain hashed into the vendor identifier. |
| `vendor_pen` | number | yes, unless `vendor` | Private enterprise number, sent as cbor-pen. |
| `class` | string | yes, unless `class_id` | Class name hashed into the class identifier. |
| `class_id` | hex string, 16 bytes | yes, unless `class` | The class identifier itself, for a class UUID made some other way. Dashes are ignored. |
| `components` | array | yes | What the release updates. At most 16. |
| `signing` | object | yes, unless `--key` is passed | Who signs the manifest. |
| `encryption` | object | no | Turns on payload encryption for every component. |
| `profile` | string | no | One of the six draft-ietf-suit-mti profiles, or one of esp-suit's two private P-384 profiles (`esp-sha256-esp384-ecdh-a128ctr`, `-a128gcm`; not draft-ietf-suit-mti, not IANA). Fills in and checks the algorithms. |
| `digest` | `"SHA-256"`, `"SHA-384"` | no, default `"SHA-256"` | The digest algorithm of every digest in the manifest. Every profile uses SHA-256. |
| `reference_uri` | string | no | Where this manifest lives. Metadata only. |
| `text` | object of language to fields | no | Human readable description. |
| `sever_install` | boolean | no, default false | Carry the install sequence outside the manifest. |
| `staging` | array, as `id` | no, default `["staging"]` | Encrypted releases only: the component each ciphertext is fetched into and checked in, before a copy decrypts it into its own component. |

**Inside a component**

| Key | Type | Required | Meaning |
|---|---|---|---|
| `id` | array of strings, or `{"hex": "..."}` for raw bytes | yes | Component identifier. The last part names the target. |
| `file` | string | yes, unless `digest` or `slots` | The payload, read when the release is built. |
| `digest`, `size` | 64 hex digits (96 with `"digest": "SHA-384"`), number | instead of `file` | Digest and size of the image, when the tool does not read it. |
| `uri` | string | yes with `file`; optional with `digest` | Where the device fetches it. A leading `#` carries it in the envelope. Without it nothing is installed. Components may share a URI only with the same contents, unencrypted. |
| `slots` | array of two or more objects | instead of `file`/`digest` and `uri` | A/B: each object takes `file` or `digest` and `size`, and `uri`. |
| `invoke` | boolean | no, default false | Run the component after validation. |
| `text` | object of language to fields | no | Text about this component. |
| `skip_if_installed` | boolean | no, default false | Skip when the installed image already matches. |
| `encrypt` | boolean | no, default true | Set false to leave this one in the clear. |
| `prefetch` | boolean | no, default false | Carry the payload in the envelope under its full URI. |
| `fetch_args` | string | no | Opaque argument handed to the transport. |

**Inside `signing`**

| Key | Type | Required | Meaning |
|---|---|---|---|
| `keys` | array of strings | yes, unless `key` | One signature or MAC block per key. |
| `key` | string | yes, unless `keys` | A single signing key. |
| `alg` | `"ESP256"`, `"ES256"`, `"ESP384"`, `"ES384"`, `"Ed25519"`, `"HSS-LMS"`, `"HMAC-256"` | no, default from the key (ESP384 for P-384, HMAC-256 for an HMAC secret file) | Signature or MAC algorithm. An HMAC secret is the armoured file `keygen --type hmac` writes; a raw key file is never taken as one, because a public anchor is a raw file too. |
| `kid` | string | no | Key identifier written into the signature header. |

**Inside `encryption`**

| Key | Type | Required | Meaning |
|---|---|---|---|
| `recipient` | string | yes, unless `kek` | ECDH-ES: the device's public key, P-256 (PEM or 65-byte point), P-384 (PEM or 97-byte point) or X25519 (PEM or 32 bytes). |
| `kek` | string | yes, unless `recipient` | AES-KW alone: the key wrap key the device shares, the armoured file `keygen --type aes128kw` or `aes256kw` writes (16 or 32 bytes; a raw file is refused). |
| `content` | `"A128GCM"`, `"A128CTR"`, `"A256GCM"`, `"A256CTR"`, `"ChaCha20/Poly1305"` | no, default `"A128GCM"` or the profile's | Payload cipher. |
| `key_wrap` | `"A128KW"` or `"A256KW"` | no, default `"A128KW"`; with `kek`, from its length | Protects the content key. |
| `kid` | string | no | Identifies the recipient key. |
| `salt` | number, 0 to 64 | no, default 0 | Bytes of random salt for the key derivation. |

## The draft's examples as release files

`tests/vectors/appendix_b_example0.json` to `appendix_b_example3.json` are the release
descriptions of draft-ietf-suit-manifest-38 Appendix B Examples 0 to 3: secure boot, download,
download with secure boot and severed members, and A/B images. `esp-suit create` builds each one
into the draft's published envelope, byte for byte apart from the randomized signature. They are
signed with the draft's published test key, so read them as examples of the format, never as a
release to ship.

The draft's component identifier is the single byte `0x00`, written `{"hex": "00"}`, and its
class identifier is not hashed from a name, so those files give `"class_id"` directly.

## What the tool checks in the file

**Every key and every value is checked before anything is signed.** A key the tables above do not
list is refused, with the nearest one it might have meant: `"encryptoin"` gives
`unknown key "encryptoin" in the release description; did you mean "encryption"?`, rather than a
release that silently ships in the clear. Each value must have the type the tables give:

- Text is quoted. `"uri": 5` or `"class": 1.20` is refused.
- A URI (`uri`, `reference_uri`) is an RFC 3986 URI reference: a space, `<`, a quote or a
  non-ASCII letter must be percent-encoded (`my%20app.bin`), and `%` must start such an escape.
  `"a b<>.bin"` is refused rather than signed into the manifest as is.
- An option is `true` or `false`. `"skip_if_installed": "false"` is refused, since a quoted word
  would otherwise switch the option on.
- A number is a whole number. `"sequence_number": 1.9`, `"7"` or `true` is refused, and so is a
  value below 0 or above 2^64 - 1.
- An identifier (`id`, `staging`) is a non-empty list. `"id": "app"` is refused rather than split
  into three one-letter parts.
- `null` means "not given" for `encryption`, `text` and `reference_uri` only, and is refused
  anywhere else. An empty `"encryption": {}` is refused.
- A key that starts with `_` is a comment, anywhere, and is not signed:
  `"_note": "built by CI for 1.2.3"`. JSON itself has no comments.

**A class name is text, even when it looks like something else.** `"class": "no"` and
`"class": "1.20"` are names. Write `"class": 1.20` without the quotes and the tool refuses the
file, because a number would hash to an identifier nobody meant.

## When something goes wrong

| Message | Cause |
|---|---|
| `both use '...' with different contents` | Two components (or slots) give one URI different files. One URI is one file on the server and one entry in the envelope, so one digest could never match. Give each its own URI. |
| `both use '...', and it is encrypted` | Each encrypted payload gets its own ciphertext, so encrypted components never share a URI. |
| `not valid JSON` | A syntax error. The message gives the line and column. A comment is a syntax error; use a `"_note"` key instead. |
| `unknown key "..." in ...; did you mean "..."?` | A misspelled or misplaced key. The message names the object it is in. |
| `"..." in ... is text, not ...` (or true or false, a whole number, a list, an object) | A value of the wrong type. |
| `"..." in component N slot M belongs on the component` | `skip_if_installed`, `invoke`, `text`, `fetch_args`, `encrypt` or `id` inside a slot. |
| `"encryption" is empty` | `"encryption": {}`. Name the device key, or leave the block out. |
| `give "vendor" ... or "vendor_pen" ..., not both` | Both forms of the vendor are present. |
| `give "keys" ... or "key" ... in "signing", not both` | Both forms of the signing key are present. |
| `YAML is no longer read` | The file is named `.yml` or `.yaml`. Write the description in JSON. |
| `not a release description` | The file parsed, but the top level is not an object. |
| `release description has no "components"` | A missing or misspelled top-level key. |
| `"class" must be text` | A class or vendor given as a number rather than a string. |
| `component N has no "uri"` | A component with a `file` is missing its `uri`, or has no `id` or `file`. |
| `give "file", or "digest" and "size", not both` | A component names its payload two ways. |
| `"slots" is a list of two or more objects` | A slotted component needs at least two slots. |
| `cannot read FILE` | A component names a payload file that is not there. |
| `sequence number N is below the floor M` | `--min-seq` or `--build-dir` refused it. |
| `"sequence_number" is required` | The release file has no sequence number. Give one, or `"auto-utc"`. |
| `SOURCE_DATE_EPOCH is '...'` | With `"auto-utc"`, `SOURCE_DATE_EPOCH` is set but is not a whole number of seconds. |
| `component [...] is listed twice` | Two components share an identifier. |
| `the encryption block needs "recipient"` | The encryption block has no recipient key. |
| `encryption needs the payload "file"` | A component given by digest in an encrypted release. Add `"encrypt": false`. |
| `"staging" ... is also the identifier of a component` | Pick a staging identifier no component uses. |
| `"staging" is where encrypted payloads are fetched to, and nothing is encrypted` | Remove `staging`, or encrypt something. |
| `a payload carried in the envelope needs its "file"` | A `#` URI or `prefetch` on a component given by digest. |
| `skip_if_installed needs a "uri"` | Nothing would be installed to skip. |
| `... is not a URI (RFC 3986)` | Percent-encode the character it names, or fix the `%` escape. |
| `... is not a language tag` | Use a tag such as `en` or `en-US` as the key of a text block. |
| `give every slot a "uri", or none of them` | Slots disagree on whether anything is installed. |
| `unknown field "..."` | A text field name not in the lists above. |
| `give "class" ... or "class_id" ..., not both` | Both forms of the class are present. |
| `the key "..." appears twice` | A key repeated in one object. JSON parsers keep the last silently, so the tool refuses. |
| `no signing key` | No `signing.keys`, no `signing.key` and no `--key`. |
| `a raw key file signs nothing` | A raw key file under `signing.keys`, such as an anchor. Give the private key to sign, or the HMAC secret file `keygen --type hmac` writes. |
