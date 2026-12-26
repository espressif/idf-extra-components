# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""The tool rebuilds the six envelopes of draft-ietf-suit-manifest-38 Appendix B.

Each manifest below is transcribed from the draft's diagnostic notation and encoded with the
tool's own CBOR encoder, digest and envelope code. Every byte of the published envelope must come
out the same, with one exception: the ECDSA signature. The draft's signatures are randomized, so
no tool can reproduce them. Two tests cover that gap. The published COSE_Sign1 is put into the
rebuilt envelope, which must then equal the published file exactly, and a fresh signature made with
the published key over the rebuilt manifest must verify.

The release builder behind `esp-suit create` is also checked against Example 1 here, from a
Component in Python. test_appendix_b_rebuild_json.py builds Examples 0 to 3 from release.json.
"""
import pytest

from esp_suit_tool import cbor, codes, ids, release, verify
from esp_suit_tool.cbor import Tag, dumps
from esp_suit_tool.envelope import Signer, authentication, bstr_digest, envelope

VENDOR = ids.vendor_uuid('arm.com').bytes
CLASS = bytes.fromhex('1492af1425695e48bf429b2d51f2ab45')
DIGEST_A = bytes.fromhex('00112233445566778899aabbccddeeff0123456789abcdeffedcba9876543210')
DIGEST_B = bytes.fromhex('0123456789abcdeffedcba987654321000112233445566778899aabbccddeeff')
SIZE_A, SIZE_B = 34768, 76834

TEXT_2 = {
    'en-US': {
        1: '## Example 2: Simultaneous Download, Installation, Secure Boot, Severed Fields\n\n'
           '    This example covers the following templates:\n    \n'
           '    * Compatibility Check ({{template-compatibility-check}})\n'
           '    * Secure Boot ({{template-secure-boot}})\n'
           '    * Firmware Download ({{firmware-download-template}})\n    \n'
           '    This example also demonstrates severable elements ({{ovr-severable}}), '
           'and text ({{manifest-digest-text}}).',
        (b'\x00',): {3: 'arm.com',
                     5: 'This component is a demonstration. The digest is a sample pattern, not a real one.'},
    },
}


def image(d, size=None):
    """image-digest, and image-size when given, as override parameters."""
    p = {codes.P_DIGEST: dumps([codes.SHA256, d])}
    if size is not None:
        p[codes.P_SIZE] = size
    return p


def compatibility(more=None):
    """Vendor and class identifiers, plus whatever else the example sets with them."""
    p = {codes.P_VENDOR: VENDOR, codes.P_CLASS: CLASS}
    p.update(more or {})
    return p


CHECK_IDS = [codes.COND_VENDOR, codes.REP_ALL, codes.COND_CLASS, codes.REP_ALL]
FETCH = [codes.FETCH, codes.REP_FAIL, codes.COND_IMAGE_MATCH, codes.REP_ALL]
MATCH = [codes.COND_IMAGE_MATCH, codes.REP_ALL]


def common(components, shared):
    return dumps({codes.COMMON_COMPONENTS: components, codes.COMMON_SHARED: dumps(shared)})


def single_shared():
    return [codes.OVERRIDE, compatibility(image(DIGEST_A, SIZE_A))] + CHECK_IDS


def example_0():
    """Secure boot (section 7.2)."""
    return {codes.MAN_VERSION: 1, codes.MAN_SEQUENCE: 0,
            codes.MAN_COMMON: common([[b'\x00']], single_shared()),
            codes.MAN_VALIDATE: dumps(MATCH),
            codes.MAN_INVOKE: dumps([codes.INVOKE, codes.REP_FAIL])}, {}


def example_1():
    """Simultaneous download and installation of the payload (section 7.3)."""
    return {codes.MAN_VERSION: 1, codes.MAN_SEQUENCE: 1,
            codes.MAN_COMMON: common([[b'\x00']], single_shared()),
            codes.MAN_VALIDATE: dumps(MATCH),
            codes.MAN_INSTALL: dumps([codes.OVERRIDE, {codes.P_URI: 'http://example.com/file.bin'}] + FETCH)}, {}


def example_2():
    """Example 1 plus secure boot, a reference URI, and a severed install sequence and text."""
    install = dumps([codes.OVERRIDE, {codes.P_URI: 'http://example.com/very/long/path/to/file/file.bin'}] + FETCH)
    text = dumps(TEXT_2)
    return {codes.MAN_VERSION: 1, codes.MAN_SEQUENCE: 2,
            codes.MAN_COMMON: common([[b'\x00']], single_shared()),
            codes.MAN_REFERENCE_URI: 'https://git.io/JJYoj',
            codes.MAN_VALIDATE: dumps(MATCH),
            codes.MAN_INVOKE: dumps([codes.INVOKE, codes.REP_FAIL]),
            codes.MAN_INSTALL: bstr_digest(install),
            codes.MAN_TEXT: bstr_digest(text)}, {codes.ENV_INSTALL: install, codes.ENV_TEXT: text}


def slot_branch(slot, then):
    return dumps([codes.OVERRIDE, {codes.P_SLOT: slot}, codes.COND_SLOT, 5, codes.OVERRIDE, then])


def example_3():
    """A/B images (section 7.7): the digest and the URI depend on the slot."""
    shared = [codes.OVERRIDE, compatibility(),
              codes.TRY_EACH, [slot_branch(0, image(DIGEST_A, SIZE_A)), slot_branch(1, image(DIGEST_B, SIZE_B))]
              ] + CHECK_IDS
    install = [codes.TRY_EACH, [slot_branch(0, {codes.P_URI: 'http://example.com/file1.bin'}),
                                slot_branch(1, {codes.P_URI: 'http://example.com/file2.bin'})]] + FETCH
    return {codes.MAN_VERSION: 1, codes.MAN_SEQUENCE: 3,
            codes.MAN_COMMON: common([[b'\x00']], shared),
            codes.MAN_VALIDATE: dumps(MATCH),
            codes.MAN_INSTALL: dumps(install)}, {}


def example_4():
    """Load from external storage (section 7.7): fetch, copy into place, load, run."""
    shared = [codes.SET_INDEX, 0, codes.OVERRIDE, compatibility(image(DIGEST_A, SIZE_A))] + CHECK_IDS
    load = [codes.SET_INDEX, 2,
            codes.OVERRIDE, {**image(DIGEST_B, SIZE_B), codes.P_SOURCE: 0},
            codes.COPY, codes.REP_FAIL] + MATCH
    fetch = [codes.SET_INDEX, 1,
             codes.OVERRIDE, {**image(DIGEST_A), codes.P_URI: 'http://example.com/file.bin'}] + FETCH
    install = [codes.SET_INDEX, 0, codes.OVERRIDE, {codes.P_SOURCE: 1}, codes.COPY, codes.REP_FAIL] + MATCH
    return {codes.MAN_VERSION: 1, codes.MAN_SEQUENCE: 4,
            codes.MAN_COMMON: common([[b'\x00'], [b'\x02'], [b'\x01']], shared),
            codes.MAN_VALIDATE: dumps([codes.SET_INDEX, 0] + MATCH),
            codes.MAN_LOAD: dumps(load),
            codes.MAN_INVOKE: dumps([codes.SET_INDEX, 2, codes.INVOKE, codes.REP_FAIL]),
            codes.MAN_PAYLOAD_FETCH: dumps(fetch),
            codes.MAN_INSTALL: dumps(install)}, {}


def example_5():
    """Two images (section 7.8)."""
    shared = ([codes.SET_INDEX, 0, codes.OVERRIDE, compatibility(image(DIGEST_A, SIZE_A))] + CHECK_IDS
              + [codes.SET_INDEX, 1, codes.OVERRIDE, image(DIGEST_B, SIZE_B)])
    install = ([codes.SET_INDEX, 0, codes.OVERRIDE, {codes.P_URI: 'http://example.com/file1.bin'}] + FETCH
               + [codes.SET_INDEX, 1, codes.OVERRIDE, {codes.P_URI: 'http://example.com/file2.bin'}] + FETCH)
    return {codes.MAN_VERSION: 1, codes.MAN_SEQUENCE: 5,
            codes.MAN_COMMON: common([[b'\x00'], [b'\x01']], shared),
            codes.MAN_VALIDATE: dumps([codes.SET_INDEX, 0] + MATCH + [codes.SET_INDEX, 1] + MATCH),
            codes.MAN_INVOKE: dumps([codes.SET_INDEX, 0, codes.INVOKE, codes.REP_FAIL]),
            codes.MAN_INSTALL: dumps(install)}, {}


EXAMPLES = [example_0, example_1, example_2, example_3, example_4, example_5]


def published(appendix_b, i):
    """(envelope map, the published authentication wrapper as a list)."""
    env = cbor.loads(appendix_b[i]).value
    return env, cbor.loads(env[codes.ENV_AUTH])


def rebuild(i):
    manifest, severed = EXAMPLES[i]()
    return dumps(manifest), severed


@pytest.mark.parametrize('i', range(6))
def test_manifest_is_rebuilt_byte_for_byte(appendix_b, i):
    env, _ = published(appendix_b, i)
    manifest, _ = rebuild(i)
    assert manifest == env[codes.ENV_MANIFEST]


@pytest.mark.parametrize('i', range(6))
def test_severed_members_are_rebuilt_byte_for_byte(appendix_b, i):
    env, _ = published(appendix_b, i)
    _, severed = rebuild(i)
    assert severed == {k: env[k] for k in codes.SEVERABLE if k in env}


@pytest.mark.parametrize('i', range(6))
def test_manifest_digest_matches_the_authentication_wrapper(appendix_b, i):
    _, auth = published(appendix_b, i)
    manifest, _ = rebuild(i)
    assert dumps(bstr_digest(manifest)) == auth[0]


@pytest.mark.parametrize('i', range(6))
def test_envelope_with_the_published_signature_is_identical(appendix_b, i):
    _, auth = published(appendix_b, i)
    manifest, severed = rebuild(i)
    wrapper = dumps([dumps(bstr_digest(manifest))] + auth[1:])
    assert envelope(wrapper, manifest, severed) == appendix_b[i]


@pytest.mark.parametrize('i', range(6))
def test_a_fresh_signature_with_the_published_key_verifies(appendix_b, spec_key, spec_pub, i):
    manifest, severed = rebuild(i)
    ours = envelope(authentication(manifest, [Signer(spec_key, codes.ES256)]), manifest, severed)
    report = verify(ours, [spec_pub])
    assert report.ok, str(report)
    assert report.sequence_number == i
    # same length, and different only inside the 64-byte signature
    assert len(ours) == len(appendix_b[i])
    assert sum(a != b for a, b in zip(ours, appendix_b[i])) <= 64


def test_release_builder_writes_example_1(appendix_b, spec_key):
    """`esp-suit create` builds this manifest from a component. The draft's digest is a sample
    pattern rather than the hash of a real file, so the component gives it instead of a file.
    test_appendix_b_rebuild_json.py builds Examples 0 to 3 the same way from release.json."""
    comp = release.Component(id=[b'\x00'], data=b'', uri='http://example.com/file.bin',
                             image_digest=DIGEST_A, image_size=SIZE_A)
    r = release.Release(sequence_number=1, vendor=VENDOR, class_id=CLASS, components=[comp],
                        signers=[Signer(spec_key, codes.ES256)])
    built = release.build(r)
    env, auth = published(appendix_b, 1)
    assert built.manifest == env[codes.ENV_MANIFEST]
    rebuilt = cbor.loads(built.envelope).value
    rebuilt[codes.ENV_AUTH] = dumps([auth[0]] + auth[1:])     # the published signature in place of ours
    assert dumps(Tag(codes.ENVELOPE_TAG, rebuilt)) == appendix_b[1]
