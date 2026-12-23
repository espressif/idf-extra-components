#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Unlicense OR CC0-1.0
"""Generate the compliance vectors of the esp_suit_ota test app.

Each vector is one envelope that follows draft-ietf-suit-manifest-38 except for the one thing its
name says, and the error code the device must return for it. Everything is signed with the key
published in the draft's Appendix B, using deterministic ECDSA, so the output is reproducible:
tools/tests/test_test_app_vectors.py checks that the committed files match a fresh run.

Writes compliance.bin (every envelope and payload, back to back) and compliance_vectors.c (the
index the C tests read). Run it after changing a vector:  python gen_vectors.py
"""
import hashlib
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..', 'tools'))

from cryptography.hazmat.primitives.asymmetric import ec  # noqa: E402

from esp_suit_tool import codes as C  # noqa: E402
from esp_suit_tool import ids, keys  # noqa: E402
from esp_suit_tool.cbor import Raw, Tag, dumps, head  # noqa: E402
from esp_suit_tool.envelope import Signer, authentication, bstr_digest, digest, envelope  # noqa: E402

SPEC_KEY = keys.load_private(os.path.join(HERE, 'spec_private.pem'))
OTHER_KEY = ec.derive_private_key(0x5EED0F7E57DA7A5EED0F7E57DA7A5EED0F7E57DA7A5EED0F7E57DA7A5EED0F7, ec.SECP256R1())
# the device's payload decryption key, and the ephemeral key of the encrypted vectors.
# Both are fixed so the vectors are reproducible. test_common.c holds the same device scalar.
DEVICE_KEY = ec.derive_private_key(0xD3F1CE00D3F1CE00D3F1CE00D3F1CE00D3F1CE00D3F1CE00D3F1CE00D3F1CE, ec.SECP256R1())
EPHEMERAL = ec.derive_private_key(0x0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A1B0E9E3A, ec.SECP256R1())
VENDOR = bytes.fromhex('fa6b4a53d5ad5fdfbe9de663e4d41ffe')     # Appendix B: UUIDv5(DNS, "arm.com")
CLASS = bytes.fromhex('1492af1425695e48bf429b2d51f2ab45')      # Appendix B class
DEVICE = bytes(range(0x10, 0x20))
PEN = 41381
CIDS = [[b'\x00'], [b'\x01'], [b'\x02']]
URL = 'https://test.local/'
MANIFEST_URL = URL + 'manifest.suit'


def _payload(i, n):
    return bytes((i * 31 + k * 7 + (k >> 8)) & 0xff for k in range(n))


P = [_payload(0, 200), _payload(1, 120), _payload(2, 80)]
SMALL = _payload(3, 32)


# ---------- building blocks ----------

def ident(i=0, data=None, **extra):
    """Identity and image parameters of component i."""
    d = P[i] if data is None else data
    p = {C.P_VENDOR: VENDOR, C.P_CLASS: CLASS, C.P_DIGEST: dumps(digest(d)), C.P_SIZE: len(d)}
    p.update(extra)
    return {k: v for k, v in p.items() if v is not None}


CHECKS = [C.COND_VENDOR, C.REP_ALL, C.COND_CLASS, C.REP_ALL]


def shared(n=1, params=None, checks=None):
    seq = []
    for i in range(n):
        if n > 1:
            seq += [C.SET_INDEX, i]
        seq += [C.OVERRIDE, params[i] if params else ident(i)]
    if n > 1:
        seq += [C.SET_INDEX, True]
    return seq + (CHECKS if checks is None else checks)


def fetch(i=0, uri=None):
    return [C.OVERRIDE, {C.P_URI: uri or f'#p{i}'}, C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL]


def install(n=1, uris=None):
    seq = []
    for i in range(n):
        if n > 1:
            seq += [C.SET_INDEX, i]
        seq += fetch(i, uris[i] if uris else None)
    return seq


def validate(n=1):
    return ([C.SET_INDEX, True] if n > 1 else []) + [C.COND_IMAGE_MATCH, C.REP_ALL]


def common(n=1, shared_seq=None, comps=None):
    return dumps({C.COMMON_COMPONENTS: comps if comps is not None else CIDS[:n],
                  C.COMMON_SHARED: dumps(shared(n) if shared_seq is None else shared_seq)})


def manifest(n=1, seq=1, shared_seq=None, install_seq=None, validate_seq=None, comps=None, members=None):
    """The manifest map. members adds or replaces members by key; a value of None removes one."""
    m = {C.MAN_VERSION: 1, C.MAN_SEQUENCE: seq, C.MAN_COMMON: common(n, shared_seq, comps),
         C.MAN_VALIDATE: dumps(validate(n) if validate_seq is None else validate_seq),
         C.MAN_INSTALL: dumps(install(n) if install_seq is None else install_seq)}
    for k, v in (members or {}).items():
        if v is None:
            m.pop(k, None)
        else:
            m[k] = v
    return m


def make(m=None, n=1, integrated=None, severed=None, extra=None, signers=None, man_bytes=None, auth=None,
         tagged=True):
    mb = man_bytes if man_bytes is not None else dumps(manifest(n) if m is None else m)
    a = auth if auth is not None else authentication(mb, signers or [Signer(SPEC_KEY)])
    integ = {f'#p{i}': P[i] for i in range(n)} if integrated is None else integrated
    return envelope(a, mb, severed, integ, extra, tagged)


def raw_map(pairs):
    """A map with entries in exactly the given order, duplicates allowed."""
    return Raw(head(5, len(pairs)) + b''.join(dumps(k) + dumps(v) for k, v in pairs))


def raw_envelope(pairs, tag=True):
    body = raw_map(pairs)
    return (head(6, C.ENVELOPE_TAG) if tag else b'') + bytes(body)


def sign1_block(alg, payload_field=None, tagged=True, tag=C.COSE_SIGN1_TAG, sig=bytes(64)):
    protected = dumps({1: alg})
    arr = [protected, {}, payload_field, sig]
    return dumps(Tag(tag, arr) if tagged else arr)


def with_blocks(mb, blocks):
    d = dumps(bstr_digest(mb))
    return dumps([d] + blocks)


# ---------- the vectors ----------

VECTORS = []          # (name, rule, expect, data, flags)
PAYLOADS = []         # (uri, data) served by the test transport
F_TRANSPORT, F_MANUAL = 1, 2


def vec(name, rule, expect, data, flags=0):
    VECTORS.append((name, rule, expect, bytes(data), flags))


def good():
    # baselines: each exercises REQUIRED functionality and must complete
    vec('good_one_component', '8.4: version, sequence, common, shared, install, validate', 'READY', make())
    vec('good_three_components', '6.5: integer index and True; 8.4.10.1', 'READY', make(manifest(3), n=3))
    vec('good_index_array', '6.5: an array index is REQUIRED with 3 or more components', 'READY',
        make(manifest(3, validate_seq=[C.SET_INDEX, [0, 2], C.COND_IMAGE_MATCH, C.REP_ALL,
                                       C.SET_INDEX, 1, C.COND_IMAGE_MATCH, C.REP_ALL]), n=3))
    vec('good_es256', '8.3 and suit-mti: ES256 (-7)', 'READY', make(signers=[Signer(SPEC_KEY, C.ES256)]))
    vec('good_esp256', '8.3 and suit-mti: ESP256 (-9)', 'READY', make(signers=[Signer(SPEC_KEY, C.ESP256)]))
    vec('good_untrusted_then_trusted_block', '8.3: one block from a trusted key is enough', 'READY',
        make(signers=[Signer(OTHER_KEY), Signer(SPEC_KEY)]))
    vec('good_trusted_then_untrusted_block', '8.3: one block from a trusted key is enough', 'READY',
        make(signers=[Signer(SPEC_KEY), Signer(OTHER_KEY)]))
    ins = dumps(install())
    vec('good_severed_install', '8.6: a severed install sequence, digest in the manifest', 'READY',
        make(manifest(members={C.MAN_INSTALL: bstr_digest(ins)}), severed={C.ENV_INSTALL: ins}))
    text = dumps({'en': {C.TEXT_UPDATE_DESCRIPTION: 'compliance'}})
    vec('good_severed_text', '8.6: a severed text section', 'READY',
        make(manifest(members={C.MAN_TEXT: bstr_digest(text)}), severed={C.ENV_TEXT: text}))
    vec('good_inline_text', '8.4.4: text inside the manifest', 'READY', make(manifest(members={C.MAN_TEXT: text})))
    vec('good_reference_uri', '8.4.3: reference URI is metadata', 'READY', make(manifest(members={C.MAN_REFERENCE_URI: URL + 'r.suit'})))
    vec('good_invoke_sequence_present', '6.1: an updater does not run the invoke procedure', 'READY',
        make(manifest(members={C.MAN_INVOKE: dumps([C.INVOKE, C.REP_ALL])})))
    vec('good_run_sequence', '8.4.10.8: run-sequence', 'READY',
        make(manifest(install_seq=[C.OVERRIDE, {C.P_URI: '#p0'},
                                   C.RUN_SEQUENCE, dumps([C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL])])))
    vec('good_try_each_second_branch', '8.4.10.2: a failed branch moves to the next', 'READY',
        make(manifest(install_seq=[C.OVERRIDE, {C.P_URI: '#p0'},
                                   C.TRY_EACH, [dumps([C.COND_ABORT, C.REP_ALL]),
                                                dumps([C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL])]])))
    vec('good_strict_order', '8.4.8.14: strict-order parameter', 'READY',
        make(manifest(install_seq=[C.OVERRIDE, {C.P_STRICT_ORDER: True}] + install())))
    vec('good_vendor_pen', '8.4.8.3: vendor as cbor-pen #6.112', 'READY',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_VENDOR: ids.pen(PEN)}]))))
    vec('good_device_identifier', '8.4.8.5 and 8.4.9.1: device identifier', 'READY',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_DEVICE: DEVICE}],
                                        CHECKS + [C.COND_DEVICE, C.REP_ALL]))))
    vec('good_envelope_extension', '8.2: $$SUIT_Envelope_Extensions are skipped', 'READY',
        make(extra={99: b'extension'}))
    vec('good_extra_integrated_payload', '7.5: a payload no component asks for is skipped', 'READY',
        make(integrated={'#p0': P[0], '#zz': b'unused'}))
    vec('good_prefetched_full_uri', '7.5: an intermediary encloses a payload under its URI', 'READY',
        make(manifest(install_seq=fetch(0, URL + 'p0.bin')), integrated={URL + 'p0.bin': P[0]}))
    vec('good_transport_fetch', '8.4.10.4: fetch from a URI', 'READY',
        make(manifest(install_seq=fetch(0, URL + 'p0.bin')), integrated={}), F_TRANSPORT)
    vec('good_transport_relative_uri', '8.4.8.10: a relative URI resolves against the manifest', 'READY',
        make(manifest(install_seq=fetch(0, 'p0.bin')), integrated={}), F_TRANSPORT)
    vec('good_transport_three', '8.4.10.4: three fetches in order', 'READY',
        make(manifest(3, install_seq=install(3, [URL + f'p{i}.bin' for i in range(3)])), n=3, integrated={}),
        F_TRANSPORT)
    for i in range(3):
        PAYLOADS.append((URL + f'p{i}.bin', P[i]))
    vec('good_empty_payload', '8.4.8.7: an image size of 0 is a valid image', 'READY',
        make(manifest(shared_seq=shared(1, [ident(0, b'')])), integrated={'#p0': b''}))
    vec('good_transport_empty_payload', '8.4.10.4: a fetched resource of 0 bytes', 'READY',
        make(manifest(shared_seq=shared(1, [ident(0, b'')]), install_seq=fetch(0, URL + 'empty.bin')),
             integrated={}), F_TRANSPORT)
    PAYLOADS.append((URL + 'empty.bin', b''))


def conformance():
    # section 8.5 tables 9 to 11: each REQUIRED item fails when its check does not hold
    other = bytes(16)
    vec('vendor_mismatch', '8.4.9.1: vendor identifier', 'CONDITION',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_VENDOR: other}]))))
    vec('class_mismatch', '8.4.9.1: class identifier', 'CONDITION',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_CLASS: other}]))))
    p = ident(0)
    del p[C.P_VENDOR]
    vec('vendor_parameter_missing', '8.4.9: a condition without its parameter fails', 'CONDITION',
        make(manifest(shared_seq=shared(1, [p]))))
    p = ident(0)
    del p[C.P_SIZE]
    vec('image_size_missing', '8.4.8.7: image size is REQUIRED', 'SIZE', make(manifest(shared_seq=shared(1, [p]))))
    p = ident(0)
    del p[C.P_DIGEST]
    vec('image_digest_missing', '8.4.8.6: image digest is REQUIRED', 'CONDITION',
        make(manifest(shared_seq=shared(1, [p]))))
    vec('uri_missing', '8.4.10.4: fetch needs a URI', 'CONDITION',
        make(manifest(install_seq=[C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL])))
    vec('image_digest_mismatch', '8.4.9.2: image match', 'DIGEST', make(integrated={'#p0': bytes(len(P[0]))}))
    vec('image_size_mismatch', '8.4.8.7: payload longer than its image size', 'SIZE',
        make(integrated={'#p0': P[0] + b'\x00'}))
    vec('vendor_pen_tag_110', '8.4.8.3: cbor-pen is tag 112, not 110', 'FORMAT',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_VENDOR: Tag(110, ids.pen(PEN).value)}]))))
    vec('vendor_pen_non_minimal_arc', 'RFC 9090: an arc never starts with 0x80', 'FORMAT',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_VENDOR: Tag(C.PEN_TAG, b'\x80' + ids.pen(PEN).value)}]))))
    v = ids.pen(PEN).value
    vec('vendor_pen_unterminated_arc', 'RFC 9090: the last byte of an arc has the high bit clear', 'FORMAT',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_VENDOR: Tag(C.PEN_TAG, v[:-1] + bytes([v[-1] | 0x80]))}]))))
    vec('vendor_pen_mismatch', '8.4.8.3: a PEN this device does not accept', 'CONDITION',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_VENDOR: ids.pen(9)}]))))
    vec('device_mismatch', '8.4.9.1: device identifier', 'CONDITION',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_DEVICE: other}], CHECKS + [C.COND_DEVICE, C.REP_ALL]))))
    vec('set_index_out_of_range', '6.5: index beyond the component list', 'UNSUPPORTED',
        make(manifest(3, install_seq=[C.SET_INDEX, 3] + fetch(0)), n=3))
    vec('several_components_without_set_index', '6.3: every sequence MUST begin with set-component-index', 'UNSUPPORTED',
        make(manifest(2, install_seq=fetch(0) + [C.SET_INDEX, 1] + fetch(1)), n=2))
    vec('try_each_exhausted', '8.4.10.2: every branch failed', 'CONDITION',
        make(manifest(install_seq=[C.TRY_EACH, [dumps([C.COND_ABORT, C.REP_ALL]), dumps([C.COND_ABORT, C.REP_ALL])]])))
    vec('condition_abort', '8.4.9.5: abort always fails', 'CONDITION',
        make(manifest(install_seq=[C.COND_ABORT, C.REP_ALL] + install())))
    vec('shared_without_class_check', '6.3: the shared sequence SHOULD check vendor and class', 'UNSUPPORTED',
        make(manifest(shared_seq=shared(1, checks=[C.COND_VENDOR, C.REP_ALL]))))
    vec('fetch_in_shared_sequence', '6.3: the shared sequence holds no directives with effects', 'UNSUPPORTED',
        make(manifest(shared_seq=shared(1) + [C.OVERRIDE, {C.P_URI: '#p0'}, C.FETCH, C.REP_FAIL])))
    # commit reports a failed image match as DIGEST
    vec('soft_failure_then_validate', '8.4.8.15: soft failure ends the run-sequence, validate then fails', 'DIGEST',
        make(manifest(install_seq=[C.RUN_SEQUENCE, dumps([C.OVERRIDE, {C.P_SOFT_FAILURE: True}, C.COND_ABORT, C.REP_ALL]
                                                         + install())])))
    vec('soft_failure_top_level', '8.4.8.15: soft-failure is valid only in try-each and run-sequence', 'FORMAT',
        make(manifest(install_seq=[C.OVERRIDE, {C.P_SOFT_FAILURE: True}, C.COND_ABORT, C.REP_ALL] + install())))
    vec('soft_failure_top_level_shared', '8.4.8.15: not in the shared sequence either', 'FORMAT',
        make(manifest(shared_seq=[C.OVERRIDE, ident(0) | {C.P_SOFT_FAILURE: True}] + CHECKS)))
    # an identity check is final: soft-failure around it must not install a release for another product
    vec('vendor_mismatch_in_soft_run_sequence', '8.4.9.1: a vendor mismatch is not softened', 'CONDITION',
        make(manifest(install_seq=[C.OVERRIDE, {C.P_VENDOR: other},
                                   C.RUN_SEQUENCE, dumps([C.OVERRIDE, {C.P_SOFT_FAILURE: True},
                                                          C.COND_VENDOR, C.REP_ALL])] + install())))
    vec('class_mismatch_in_soft_run_sequence', '8.4.9.1: a class mismatch is not softened', 'CONDITION',
        make(manifest(install_seq=[C.OVERRIDE, {C.P_CLASS: other},
                                   C.RUN_SEQUENCE, dumps([C.OVERRIDE, {C.P_SOFT_FAILURE: True},
                                                          C.COND_CLASS, C.REP_ALL])] + install())))
    # a run-sequence inside a try-each branch is still a run-sequence: its soft-failure softens nothing
    vec('vendor_mismatch_in_soft_run_sequence_in_try_each', '8.4.9.1: not softened inside a try-each either',
        'CONDITION',
        make(manifest(install_seq=[C.TRY_EACH, [dumps([C.OVERRIDE, {C.P_VENDOR: other},
                                                       C.RUN_SEQUENCE, dumps([C.OVERRIDE, {C.P_SOFT_FAILURE: True},
                                                                              C.COND_VENDOR, C.REP_ALL])]),
                                                dumps([C.COND_ABORT, C.REP_ALL])]] + install())))
    # only a vendor check that passed counts as the one the shared sequence must make
    vec('shared_vendor_check_only_failed', '6.3: the vendor check must be made, and pass', 'UNSUPPORTED',
        make(manifest(shared_seq=[C.OVERRIDE, ident(0),
                                  C.TRY_EACH, [dumps([C.OVERRIDE, {C.P_VENDOR: other}, C.COND_VENDOR, C.REP_ALL]),
                                               dumps([C.COND_CLASS, C.REP_ALL])],
                                  C.COND_CLASS, C.REP_ALL])))
    vec('nested_try_each_inner_exhausted', '8.4.10.2: an exhausted inner try-each fails only its branch', 'READY',
        make(manifest(install_seq=[C.TRY_EACH, [dumps([C.TRY_EACH, [dumps([C.COND_ABORT, C.REP_ALL]),
                                                                    dumps([C.COND_ABORT, C.REP_ALL])]]),
                                                dumps([C.COND_CLASS, C.REP_ALL])]] + install())))
    vec('slot_condition_on_data_target', '8.4.9.6: a target that is not an OTA slot has only slot 0', 'CONDITION',
        make(manifest(install_seq=[C.OVERRIDE, {C.P_SLOT: 1}, C.COND_SLOT, C.REP_ALL] + install())))
    vec('image_match_after_fetch_other_digest', '8.4.9.2: image-match uses the digest set at that point',
        'CONDITION',
        make(manifest(install_seq=install() + [C.OVERRIDE, {C.P_DIGEST: dumps(digest(P[1]))},
                                                C.COND_IMAGE_MATCH, C.REP_ALL])))
    vec('good_class_try_each_second_branch', '8.4.10.2: try-each still picks between identities', 'READY',
        make(manifest(install_seq=[C.TRY_EACH, [dumps([C.OVERRIDE, {C.P_CLASS: other}, C.COND_CLASS, C.REP_ALL]),
                                                dumps([C.OVERRIDE, {C.P_CLASS: CLASS}, C.COND_CLASS, C.REP_ALL])]]
                                   + install())))


def unsupported():
    # section 6.1 as revised in -38: unsupported functionality is never ignored
    vec('directive_copy_without_source', '8.4.10.5: copy needs source-component', 'UNSUPPORTED',
        make(manifest(install_seq=[C.COPY, C.REP_ALL] + install())))
    for name, cmd in (('directive_write', C.WRITE), ('directive_swap', C.SWAP),
                      ('directive_invoke', C.INVOKE), ('condition_check_content', C.COND_CHECK_CONTENT),
                      ('unknown_command_99', 99), ('custom_command_negative', -300)):
        vec(name, '6.1: an unsupported command MUST abort', 'UNSUPPORTED',
            make(manifest(install_seq=[cmd, C.REP_ALL] + install())))
    vec('unknown_command_with_soft_failure', '6.1 (-38): abort regardless of soft-failure', 'UNSUPPORTED',
        make(manifest(install_seq=[C.RUN_SEQUENCE, dumps([C.OVERRIDE, {C.P_SOFT_FAILURE: True}, 99, C.REP_ALL])]
                      + install())))
    vec('unknown_command_in_try_each', '6.1 (-38): abort, do not try the next branch', 'UNSUPPORTED',
        make(manifest(install_seq=[C.OVERRIDE, {C.P_URI: '#p0'},
                                   C.TRY_EACH, [dumps([99, C.REP_ALL]),
                                                dumps([C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL])]])))
    vec('unknown_parameter_99', '6.1: an unsupported parameter', 'UNSUPPORTED',
        make(manifest(install_seq=[C.OVERRIDE, {99: 1}] + install())))
    vec('custom_parameter_negative', '6.1: an unsupported custom parameter', 'UNSUPPORTED',
        make(manifest(install_seq=[C.OVERRIDE, {-300: 1}] + install())))
    vec('unknown_manifest_member', '6.1: an unknown manifest member', 'UNSUPPORTED', make(manifest(members={99: 1})))
    vec('common_dependencies', '6.1: dependencies are not supported', 'UNSUPPORTED',
        make(manifest(members={C.MAN_COMMON: dumps({1: {}, C.COMMON_COMPONENTS: CIDS[:1],
                                                       C.COMMON_SHARED: dumps(shared())})})))
    vec('manifest_without_update_procedure', '6: no install or payload-fetch', 'UNSUPPORTED',
        make(manifest(members={C.MAN_INSTALL: None})))


def setup():
    # section 6.1: processor setup
    vec('manifest_version_2', '6.1: unsupported manifest version', 'UNSUPPORTED', make(manifest(members={C.MAN_VERSION: 2})))
    vec('component_without_target', '6.1: unsupported component identifier', 'MAP',
        make(manifest(comps=[[b'\x09']])))
    vec('duplicate_component', '8.4.5: component identifiers are unique', 'MAP',
        make(manifest(2, comps=[CIDS[0], CIDS[0]]), n=2))
    vec('components_empty', '8.4.5: at least one component', 'FORMAT', make(manifest(comps=[])))


def envelope_rules():
    m = manifest()
    mb = dumps(m)
    good_auth = authentication(mb, [Signer(SPEC_KEY)])
    vec('no_authentication_wrapper', '8.3: the wrapper is REQUIRED', 'AUTH',
        raw_envelope([(C.ENV_MANIFEST, mb), ('#p0', P[0])]))
    vec('manifest_before_authentication', '8.3: the wrapper MUST come before the manifest', 'AUTH',
        raw_envelope([(C.ENV_MANIFEST, mb), (C.ENV_AUTH, good_auth), ('#p0', P[0])]))
    vec('manifest_digest_mismatch', '8.3: digest of the bstr-wrapped manifest', 'AUTH',
        make(auth=authentication(mb, [Signer(SPEC_KEY)], digest_override=[C.SHA256, bytes(32)])))
    vec('manifest_digest_sha512', 'suit-mti: digest algorithm outside the profile', 'UNSUPPORTED',
        make(auth=authentication(mb, [Signer(SPEC_KEY)],
                                 digest_override=[-44, hashlib.sha512(dumps(mb)).digest()])))
    vec('signature_untrusted_key', '8.3: no block from a trusted key', 'AUTH', make(signers=[Signer(OTHER_KEY)]))
    vec('signature_algorithm_eddsa', 'suit-mti: EdDSA is not in this profile', 'UNSUPPORTED',
        make(auth=with_blocks(mb, [sign1_block(-8)])))
    vec('signature_block_untagged', '8.3: COSE_Sign1_Tagged', 'AUTH',
        make(auth=with_blocks(mb, [sign1_block(C.ESP256, tagged=False)])))
    vec('signature_block_mac0', '8.3: a COSE_Mac0 block is not supported', 'UNSUPPORTED',
        make(auth=with_blocks(mb, [sign1_block(C.ESP256, tag=17)])))
    vec('signature_embedded_payload', '8.3 (-38): the payload field is nil', 'AUTH',
        make(auth=with_blocks(mb, [sign1_block(C.ESP256, payload_field=dumps(bstr_digest(mb)))])))
    vec('authentication_without_blocks', '8.3: at least one block', 'AUTH',
        make(auth=dumps([dumps(bstr_digest(mb))])))
    one = bytes(good_auth)
    vec('authentication_claims_more_blocks', 'Appendix A: bstr .cbor SUIT_Authentication, array length', 'AUTH',
        make(auth=bytes([one[0] + 1]) + one[1:]))
    vec('authentication_bytes_after_blocks', 'Appendix A: bstr .cbor holds one item', 'AUTH', make(auth=one + b'\x00'))
    ins = dumps(install())
    vec('severed_install_missing', '8.6: a declared severed member must be present', 'SEVERED',
        make(manifest(members={C.MAN_INSTALL: bstr_digest(ins)})))
    vec('severed_install_wrong_digest', '8.6: severed member digest', 'SEVERED',
        make(manifest(members={C.MAN_INSTALL: [C.SHA256, bytes(32)]}),
             severed={C.ENV_INSTALL: ins}))
    vec('severed_install_not_declared', '8.6: only declared members are severable', 'SEVERED',
        make(severed={C.ENV_INSTALL: ins}))
    text = dumps({'en': {C.TEXT_UPDATE_DESCRIPTION: 'x'}})
    vec('severed_text_wrong_digest', '8.6: severed text digest', 'SEVERED',
        make(manifest(members={C.MAN_TEXT: [C.SHA256, bytes(32)]}), severed={C.ENV_TEXT: text}))
    vec('integrated_key_without_fragment_marker', '7.5: the key is the URI; "p0" is not "#p0"', 'INCOMPLETE',
        make(integrated={'p0': P[0]}))
    vec('integrated_payload_missing', '7.5: the payload the manifest fetches is absent', 'INCOMPLETE',
        make(integrated={}))
    vec('envelope_tag_108', 'Appendix A: the envelope tag is 107', 'FORMAT',
        b'\xd8\x6c' + make()[2:])


def cbor_profile():
    # section 8.1: every map in canonical order; RFC 8949 4.2.1 deterministic encoding
    env = make()
    body = env[2:]
    vec('envelope_indefinite_map', 'RFC 8949 4.2.1: definite lengths only', 'FORMAT',
        b'\xd8\x6b\xbf' + body[1:] + b'\xff')
    vec('envelope_key_not_shortest', 'RFC 8949 4.2.1: shortest integers', 'FORMAT',
        b'\xd8\x6b' + body[:1] + b'\x18\x02' + body[2:])
    m = manifest()
    mb = dumps(m)
    auth = authentication(mb, [Signer(SPEC_KEY)])
    vec('envelope_duplicate_key', 'RFC 8949 5.6: no duplicate keys', 'FORMAT',
        raw_envelope([(C.ENV_AUTH, auth), (C.ENV_MANIFEST, mb), (C.ENV_MANIFEST, mb), ('#p0', P[0])]))
    vec('envelope_bytes_after_end', 'RFC 8949: one data item', 'FORMAT', env + b'\x00')
    vec('envelope_tag_twice', 'Appendix A: one envelope tag', 'FORMAT', b'\xd8\x6b' + env)

    def resigned(name, rule, man_bytes):
        vec(name, rule, 'FORMAT', make(man_bytes=man_bytes))

    resigned('manifest_integer_not_shortest', 'RFC 8949 4.2.1: shortest integers',
             mb.replace(b'\x02\x01', b'\x02\x18\x01', 1))
    resigned('manifest_float', 'RFC 8949 4.2.1 and Appendix A: no floats',
             dumps(m | {C.MAN_SEQUENCE: Raw(bytes.fromhex('fb3ff0000000000000'))}))
    ordered = sorted(m.items(), key=lambda kv: dumps(kv[0]))
    resigned('manifest_keys_out_of_order', '8.1: canonical map order',
             bytes(raw_map([ordered[1], ordered[0]] + ordered[2:])))
    resigned('manifest_duplicate_key', 'RFC 8949 5.6: no duplicate keys',
             bytes(raw_map(ordered[:2] + [ordered[1]] + ordered[2:])))
    resigned('manifest_bstr_trailing_byte', 'Appendix A: bstr .cbor holds one item', mb + b'\x00')
    shared_indef = b'\x9f' + dumps(shared())[1:] + b'\xff'
    resigned('shared_sequence_indefinite', 'RFC 8949 4.2.1: definite lengths only',
             dumps(m | {C.MAN_COMMON: dumps({C.COMMON_COMPONENTS: CIDS[:1], C.COMMON_SHARED: shared_indef})}))
    p = ident(0)
    items = sorted(p.items())
    resigned('parameters_duplicate_key', 'RFC 8949 5.6: no duplicate keys',
             dumps(manifest(shared_seq=[C.OVERRIDE, raw_map(items[:3] + [items[2]] + items[3:])] + CHECKS)))
    resigned('parameters_out_of_order', '8.1: canonical map order',
             dumps(manifest(shared_seq=[C.OVERRIDE, raw_map([items[1], items[0]] + items[2:])] + CHECKS)))


def manual():
    # driven by dedicated C tests, not by the table runner
    small = make(manifest(shared_seq=shared(1, [ident(0, SMALL)])), integrated={'#p0': SMALL})
    vec('robust_small', 'robustness: truncation and single-byte changes', 'READY', small, F_MANUAL)
    # a partition pair: unlike a RAM sink, its installed image can be read back and recognized
    blob = _payload(4, 512)
    pair = [[b'host', b'blob']]
    m = manifest(comps=pair, shared_seq=shared(1, [ident(0, blob)]))
    vec('partition_pair', 'default mapping to a declared pair', 'READY', make(m, integrated={'#p0': blob}), F_MANUAL)
    for seq in (9, 10, 11):
        m = manifest(seq=seq, comps=pair, shared_seq=shared(1, [ident(0, blob)]),
                     install_seq=[C.OVERRIDE, {C.P_URI: '#p0'},
                                  C.TRY_EACH, [dumps([C.COND_IMAGE_MATCH, C.REP_ALL]),
                                               dumps([C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL])]])
        vec(f'sequence_{seq}', '6.1: rollback protection', 'READY', make(m, integrated={'#p0': blob}), F_MANUAL)
    # image-match alone recognizes the installed image: it must hash all of it, not 0 bytes
    m = manifest(seq=12, comps=pair, shared_seq=shared(1, [ident(0, blob)]),
                 install_seq=[C.COND_IMAGE_MATCH, C.REP_ALL])
    vec('image_match_installed', '8.4.9.2: image match against the installed image', 'READY',
        make(m, integrated={}), F_MANUAL)


def encrypted():
    """draft-ietf-suit-firmware-encryption, the two ES-DH profiles the component implements.

    Every value here is fixed so the output is reproducible: the device key, the ephemeral key,
    the content key and the IV. A real release generates all four fresh for every build.
    """
    from esp_suit_tool.encrypt import encrypt_payload                      # noqa: E402

    def enc(data, alg, cek, iv, salt=None):
        return encrypt_payload(data, DEVICE_KEY.public_key(), alg, C.A128KW, None, iv, cek,
                               EPHEMERAL, salt)

    def one(name, rule, expect, alg, cek, iv, damage=None, info_swap=None, salt=None):
        out = enc(P[0], alg, cek, iv, salt)
        ct = bytearray(out.ciphertext)
        if damage is not None:
            ct[damage] ^= 0x01
        info = info_swap if info_swap is not None else out.info
        m = manifest(install_seq=[C.OVERRIDE, {C.P_URI: '#p0', C.P_ENCRYPTION_INFO: info},
                                  C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL],
                     shared_seq=shared(1, [ident(0) | {C.P_SIZE: len(ct)}]))
        vec(name, rule, expect, make(m, integrated={'#p0': bytes(ct)}))

    gcm_cek = bytes.fromhex('261DE6165070FB8951EC5D7B92A065FE')
    gcm_iv = bytes.fromhex('F14AAB9D81D51F7AD943FE87')
    ctr_cek = bytes.fromhex('00112233445566778899AABBCCDDEEFF')
    ctr_iv = bytes.fromhex('DAE613B2E0DC55F4322BE38BDBA9DC68')

    one('good_encrypted_gcm', '5.2: ES-DH recipient, A128GCM content', 'READY', C.A128GCM, gcm_cek, gcm_iv)
    one('good_encrypted_ctr', '6.2: ES-DH recipient, A128CTR content', 'READY', C.A128CTR, ctr_cek, ctr_iv)
    one('encrypted_gcm_tag_changed', '11: an AEAD tag that does not match', 'DECRYPT',
        C.A128GCM, gcm_cek, gcm_iv, damage=-1)
    one('encrypted_gcm_body_changed', '11: a ciphertext byte changed under the tag', 'DECRYPT',
        C.A128GCM, gcm_cek, gcm_iv, damage=0)
    one('encrypted_ctr_body_changed', '8: AES-CTR has no tag, so the image digest catches it', 'DIGEST',
        C.A128CTR, ctr_cek, ctr_iv, damage=0)

    def by_url(name, rule, expect, alg, cek, iv, damage=None):
        out = enc(P[0], alg, cek, iv)
        ct = bytearray(out.ciphertext)
        if damage is not None:
            ct[damage] ^= 0x01
        uri = URL + name + '.bin'
        m = manifest(install_seq=[C.OVERRIDE, {C.P_URI: uri, C.P_ENCRYPTION_INFO: out.info},
                                  C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL],
                     shared_seq=shared(1, [ident(0) | {C.P_SIZE: len(ct)}]))
        vec(name, rule, expect, make(m, integrated={}), F_TRANSPORT)
        PAYLOADS.append((uri, bytes(ct)))

    by_url('good_encrypted_gcm_by_url', '5.2: A128GCM fetched by URI, tag at the end of the resource', 'READY',
           C.A128GCM, gcm_cek, gcm_iv)
    by_url('good_encrypted_ctr_by_url', '6.2: A128CTR fetched by URI', 'READY', C.A128CTR, ctr_cek, ctr_iv)
    by_url('encrypted_gcm_by_url_tag_changed', '11: a changed tag on a fetched resource', 'DECRYPT',
           C.A128GCM, gcm_cek, gcm_iv, damage=-1)

    one('good_encrypted_salted_kdf', '5.2.4: a salt in the recipient header is passed to the KDF',
        'READY', C.A128GCM, gcm_cek, gcm_iv, salt=bytes.fromhex('0F1E2D3C4B5A69788796A5B4C3D2E1F0'))

    other = ec.derive_private_key(0x51F3E5D0C9B7A5931F3E5D0C9B7A5931F3E5D0C9B7A5931F3E5D0C9B7A59, ec.SECP256R1())
    away = encrypt_payload(P[0], other.public_key(), C.A128GCM, C.A128KW, None, gcm_iv, gcm_cek, EPHEMERAL)
    one('encrypted_for_another_device', '5.2: no recipient wraps a key for this device', 'DECRYPT',
        C.A128GCM, gcm_cek, gcm_iv, info_swap=away.info)


def copies():
    """suit-directive-copy (8.4.10.5), and copy with decryption from a staging component
    (draft-ietf-suit-firmware-encryption section 4), laid out as esp-suit build lays it out:
    the staging component is the last one, holds the ciphertext checked against its own digest,
    and the copy decrypts it into the real component, whose plaintext digest is then checked."""
    from esp_suit_tool.encrypt import encrypt_payload                      # noqa: E402

    gcm_cek = bytes.fromhex('261DE6165070FB8951EC5D7B92A065FE')
    gcm_iv = bytes.fromhex('F14AAB9D81D51F7AD943FE87')
    ctr_iv = bytes.fromhex('DAE613B2E0DC55F4322BE38BDBA9DC68')

    def enc(i, alg=C.A128GCM, iv=gcm_iv):
        return encrypt_payload(P[i], DEVICE_KEY.public_key(), alg, C.A128KW, None, iv, gcm_cek, EPHEMERAL)

    def staged(i, st, ct, info, uri=None, st_digest=None, extra=None):
        fetch_p = {C.P_URI: uri or f'#c{i}', C.P_DIGEST: dumps(digest(st_digest if st_digest is not None else ct)),
                   C.P_SIZE: len(ct)}
        copy_p = {C.P_SOURCE: st}
        if info is not None:
            copy_p[C.P_ENCRYPTION_INFO] = info
        copy_p.update(extra or {})
        return [C.SET_INDEX, st, C.OVERRIDE, fetch_p, C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL,
                C.SET_INDEX, i, C.OVERRIDE, copy_p, C.COPY, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL]

    def release(n, install_seq, params=None):
        """n real components and the staging one after them, which the vendor checks leave out."""
        seq = []
        for i in range(n):
            seq += [C.SET_INDEX, i, C.OVERRIDE, params[i] if params else ident(i)]
        for i in range(n):
            seq += [C.SET_INDEX, i] + CHECKS
        val = [x for i in range(n) for x in (C.SET_INDEX, i, C.COND_IMAGE_MATCH, C.REP_ALL)]
        return manifest(comps=CIDS[:n + 1], shared_seq=seq, install_seq=install_seq, validate_seq=val)

    g = enc(0)
    ct = g.ciphertext
    vec('good_copy_decrypt_gcm', 'encryption 4: fetch into staging, copy with decryption (A128GCM)', 'READY',
        make(release(1, staged(0, 1, ct, g.info)), integrated={'#c0': ct}))
    c = enc(0, C.A128CTR, ctr_iv)
    vec('good_copy_decrypt_ctr', 'encryption 4: copy with decryption (A128CTR)', 'READY',
        make(release(1, staged(0, 1, c.ciphertext, c.info)), integrated={'#c0': c.ciphertext}))
    g1 = enc(1)
    vec('good_copy_decrypt_two_components', 'encryption 4: one staging component, used once per payload', 'READY',
        make(release(2, staged(0, 2, ct, g.info) + staged(1, 2, g1.ciphertext, g1.info)),
             integrated={'#c0': ct, '#c1': g1.ciphertext}))
    vec('good_copy_plain', '8.4.10.5: copy from another component, no encryption', 'READY',
        make(release(1, staged(0, 1, P[0], None)), integrated={'#c0': P[0]}))
    uri = URL + 'copy_decrypt_gcm.bin'
    vec('good_copy_decrypt_gcm_by_url', 'encryption 4: the staged ciphertext fetched by URI', 'READY',
        make(release(1, staged(0, 1, ct, g.info, uri=uri)), integrated={}), F_TRANSPORT)
    PAYLOADS.append((uri, ct))

    bad = bytearray(ct)
    bad[0] ^= 1
    vec('copy_staged_ciphertext_changed', 'encryption 4: the ciphertext is checked in staging first', 'DIGEST',
        make(release(1, staged(0, 1, ct, g.info)), integrated={'#c0': bytes(bad)}))
    tag = bytearray(ct)
    tag[-1] ^= 1
    vec('copy_decrypt_tag_changed', '11: the tag is checked by the copy', 'DECRYPT',
        make(release(1, staged(0, 1, bytes(tag), g.info)), integrated={'#c0': bytes(tag)}))
    wrong = [ident(0) | {C.P_DIGEST: dumps(digest(P[1]))}]
    vec('copy_plaintext_digest_wrong', '8.4.9.2: the plaintext digest of the copy', 'DIGEST',
        make(release(1, staged(0, 1, ct, g.info), params=wrong), integrated={'#c0': ct}))
    vec('copy_size_mismatch', '8.4.8.6: image-size of the copied image', 'SIZE',
        make(release(1, staged(0, 1, ct, g.info), params=[ident(0) | {C.P_SIZE: len(P[0]) + 1}]),
             integrated={'#c0': ct}))
    away = encrypt_payload(P[0], OTHER_KEY.public_key(), C.A128GCM, C.A128KW, None, gcm_iv, gcm_cek, EPHEMERAL)
    vec('copy_decrypt_for_another_device', '5.2: refused before anything is fetched', 'DECRYPT',
        make(release(1, staged(0, 1, away.ciphertext, away.info)), integrated={'#c0': away.ciphertext}))
    vec('copy_source_is_itself', '8.4.10.5: the source is another component', 'UNSUPPORTED',
        make(release(1, staged(0, 1, ct, g.info, extra={C.P_SOURCE: 0})), integrated={'#c0': ct}))
    vec('copy_source_out_of_range', '8.4.10.5: the source is a component of the manifest', 'UNSUPPORTED',
        make(release(1, staged(0, 1, ct, g.info, extra={C.P_SOURCE: 5})), integrated={'#c0': ct}))
    no_fetch = [C.SET_INDEX, 0, C.OVERRIDE, {C.P_SOURCE: 1, C.P_ENCRYPTION_INFO: g.info},
                C.COPY, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL]
    vec('copy_source_never_fetched', '8.4.10.5: the source holds nothing to copy', 'UNSUPPORTED',
        make(release(1, no_fetch), integrated={}))
    twice = staged(0, 1, ct, g.info)[:8] + staged(0, 1, ct, g.info)
    vec('fetch_twice_before_copy', 'a fetch into staging is copied before the next one', 'UNSUPPORTED',
        make(release(1, twice), integrated={'#c0': ct}))
    enc_src = [C.SET_INDEX, 1, C.OVERRIDE, {C.P_URI: '#c0', C.P_DIGEST: dumps(digest(P[0])), C.P_SIZE: len(ct),
                                           C.P_ENCRYPTION_INFO: g.info},
               C.FETCH, C.REP_FAIL, C.SET_INDEX, 0, C.OVERRIDE, {C.P_SOURCE: 1}, C.COPY, C.REP_FAIL]
    vec('copy_from_decrypted_fetch', 'only a resource fetched as it is can be copied', 'UNSUPPORTED',
        make(release(1, enc_src), integrated={'#c0': ct}))


def parse_rules():
    """Framing and parsing rules fixed after the PR 978 review."""
    m = manifest()
    mb = dumps(m)
    auth = authentication(mb, [Signer(SPEC_KEY)])

    # suit_frame.c: an envelope must be tagged #6.107                                   -> FORMAT
    vec('envelope_untagged', 'Appendix A: SUIT_start names only SUIT_Envelope_Tagged', 'FORMAT', make()[2:])

    # suit_frame.c: authentication wrapper and an unknown entry, but no manifest          -> FORMAT
    # (was SEVERED: "install sequence not available")
    vec('envelope_without_manifest', '8.2: the manifest is REQUIRED', 'FORMAT',
        raw_envelope([(C.ENV_AUTH, auth), (99, 0)]))

    # suit_frame.c skip_step: the last entry is unknown and ends on a head-only item: the
    # envelope must end at once, not wait for one more byte                              -> READY
    for name, value in (('envelope_last_entry_array_of_int', [1]), ('envelope_last_entry_tagged_int', Tag(1, 5))):
        uri = URL + name + '.bin'
        mu = manifest(install_seq=fetch(0, uri))
        mub = dumps(mu)
        vec(name, '8.2: unknown envelope members are skipped', 'READY',
            raw_envelope([(C.ENV_AUTH, authentication(mub, [Signer(SPEC_KEY)])), (C.ENV_MANIFEST, mub), (99, value)]),
            F_TRANSPORT)
        PAYLOADS.append((uri, P[0]))

    # suit_frame.c: text keys in RFC 8949 4.2.1 order, never repeated
    m2 = manifest(2, install_seq=install(2))
    m2b = dumps(m2)
    auth2 = authentication(m2b, [Signer(SPEC_KEY)])
    vec('integrated_keys_out_of_order', '8.1: canonical map order (same length, bytewise)', 'FORMAT',   # -> FORMAT
        raw_envelope([(C.ENV_AUTH, auth2), (C.ENV_MANIFEST, m2b), ('#p1', P[1]), ('#p0', P[0])]))
    vec('integrated_key_repeated', 'RFC 8949 5.6: no duplicate keys', 'FORMAT',                       # -> FORMAT
        raw_envelope([(C.ENV_AUTH, auth2), (C.ENV_MANIFEST, m2b), ('#p0', P[0]), ('#p0', P[0]), ('#p1', P[1])]))
    m3 = manifest(2, install_seq=install(2, uris=['#p0', '#pp1']))
    m3b = dumps(m3)
    auth3 = authentication(m3b, [Signer(SPEC_KEY)])
    vec('integrated_key_longer_first', '8.1: canonical map order (shorter key first)', 'FORMAT',       # -> FORMAT
        raw_envelope([(C.ENV_AUTH, auth3), (C.ENV_MANIFEST, m3b), ('#pp1', P[1]), ('#p0', P[0])]))
    vec('good_integrated_keys_by_length', '8.1: canonical map order', 'READY',                         # -> READY
        raw_envelope([(C.ENV_AUTH, auth3), (C.ENV_MANIFEST, m3b), ('#p0', P[0]), ('#pp1', P[1])]))

    # suit_frame.c: an integrated payload under a key longer than the build keeps, that no
    # component needs, is skipped instead of failing the campaign                        -> READY
    vec('integrated_unneeded_long_key', '7.5: payloads the manifest does not fetch are ignored', 'READY',
        raw_envelope([(C.ENV_AUTH, auth), (C.ENV_MANIFEST, mb), ('#p0', P[0]), ('#' + 'x' * 80, b'abc')]))

    # suit_manifest.c: the load and invoke sequences are one well-formed array            -> FORMAT
    for key, name in ((C.MAN_LOAD, 'load'), (C.MAN_INVOKE, 'invoke')):
        vec(f'{name}_sequence_trailing_byte', 'Appendix A: bstr .cbor holds one item', 'FORMAT',
            make(man_bytes=dumps(manifest(members={key: dumps([]) + b'\x00'}))))
        vec(f'{name}_sequence_truncated', 'Appendix A: bstr .cbor SUIT_Command_Sequence', 'FORMAT',
            make(man_bytes=dumps(manifest(members={key: b'\x82\x01'}))))

    # suit_cose.c: a "crit" protected parameter is refused (RFC 9052 3.1), before the
    # signature is checked                                                              -> UNSUPPORTED
    blk = dumps(Tag(C.COSE_SIGN1_TAG, [dumps({1: C.ESP256, 2: [99]}), {}, None, bytes(64)]))
    vec('signature_crit_header', 'RFC 9052 3.1: unknown critical header parameters', 'UNSUPPORTED',
        make(auth=with_blocks(mb, [blk])))
    # suit_cose.c: bytes after the protected header map                                 -> AUTH
    blk = dumps(Tag(C.COSE_SIGN1_TAG, [dumps({1: C.ESP256}) + b'\x00', {}, None, bytes(64)]))
    vec('signature_protected_trailing_byte', 'RFC 9052 3: the protected header is one map', 'AUTH',
        make(auth=with_blocks(mb, [blk])))
    # suit_cose.c: a label twice in the protected or unprotected header                 -> AUTH
    blk = dumps(Tag(C.COSE_SIGN1_TAG, [b'\xa2\x01\x28\x01\x26', {}, None, bytes(64)]))
    vec('signature_protected_duplicate_alg', 'RFC 8949 5.6: a map key appears once', 'AUTH',
        make(auth=with_blocks(mb, [blk])))
    blk = dumps(Tag(C.COSE_SIGN1_TAG, [dumps({1: C.ESP256}), Raw(b'\xa2\x04\x41\x00\x04\x41\x01'), None,
                                       bytes(64)]))
    vec('signature_unprotected_duplicate_kid', 'RFC 8949 5.6: a map key appears once', 'AUTH',
        make(auth=with_blocks(mb, [blk])))
    # suit_cose.c: with a protected kid the unprotected header is still checked         -> AUTH
    blk = dumps(Tag(C.COSE_SIGN1_TAG, [dumps({1: C.ESP256, 4: b'k'}), {4: b'k'}, None, bytes(64)]))
    # suit_exec.c: the SUIT_Digest in the digest parameter is one item                   -> FORMAT
    vec('digest_parameter_trailing_byte', 'Appendix A: bstr .cbor SUIT_Digest holds one item', 'FORMAT',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_DIGEST: dumps(digest(P[0])) + b'\x00'}]))))
    # suit_exec.c: a nested run-sequence holds one command array and nothing after it    -> FORMAT
    vec('run_sequence_trailing_byte', 'Appendix A: bstr .cbor SUIT_Command_Sequence holds one item', 'FORMAT',
        make(manifest(install_seq=[C.OVERRIDE, {C.P_URI: '#p0'},
                                   C.RUN_SEQUENCE, dumps([C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL])
                                   + b'\x00'])))
    # suit_exec.c: a try-each branch that fetched and then stopped softly is taken back  -> READY
    vec('good_try_each_abandoned_branch_fetch', '8.4.10.2: the next branch runs as if the failed one had not',
        'READY',
        make(manifest(install_seq=[C.TRY_EACH, [dumps([C.OVERRIDE, {C.P_URI: '#p0'}, C.FETCH, C.REP_FAIL,
                                                       C.COND_ABORT, C.REP_ALL]),
                                                dumps(fetch(0))]])))
    # suit_exec.c: parameters an abandoned try-each branch set do not reach later commands -> READY
    vec('good_try_each_abandoned_branch_params', '8.4.10.2: the next branch runs as if the failed one had not',
        'READY',
        make(manifest(install_seq=[C.TRY_EACH, [dumps([C.OVERRIDE, {C.P_DIGEST: dumps(digest(P[1]))},
                                                       C.COND_ABORT, C.REP_ALL]),
                                                dumps([C.COND_CLASS, C.REP_ALL])]] + install())))
    # suit_exec.c: identity checks of an abandoned try-each branch do not count            -> UNSUPPORTED
    vec('try_each_identity_checks_abandoned', '6.2: the checks run in the branch that is taken', 'UNSUPPORTED',
        make(manifest(shared_seq=[C.OVERRIDE, ident(0),
                                  C.TRY_EACH, [dumps(CHECKS + [C.COND_ABORT, C.REP_ALL]),
                                               dumps([C.OVERRIDE, {C.P_SIZE: len(P[0])}])]])))
    # suit_manifest.c: every entry of the text map is read, after the one that matched   -> FORMAT
    vec('text_map_malformed_after_match', 'Appendix A: SUIT_Text_Map is well formed', 'FORMAT',
        make(manifest(members={C.MAN_TEXT: b'\xa2' + dumps('en') + dumps({C.TEXT_UPDATE_DESCRIPTION: 'x'})
                               + dumps('fr') + b'\x1c'})))
    vec('text_lmap_duplicate_key', 'RFC 8949 5.6: a map key appears once', 'FORMAT',
        make(manifest(members={C.MAN_TEXT: b'\xa1' + dumps('en') + b'\xa2\x02' + dumps('ok') + b'\x02\xf6'})))
    vec('signature_kid_in_both_headers', 'RFC 9052 3: a label in one header bucket only', 'AUTH',
        make(auth=with_blocks(mb, [blk])))
    blk = dumps(Tag(C.COSE_SIGN1_TAG, [dumps({1: C.ESP256, 4: b'k'}), {2: [99]}, None, bytes(64)]))
    vec('signature_crit_unprotected_with_kid', 'RFC 9052 3.1: crit is protected only', 'AUTH',
        make(auth=with_blocks(mb, [blk])))


def encryption_rules():
    """COSE_Encrypt rules fixed after the PR 978 review."""
    from esp_suit_tool.cbor import loads                                   # noqa: E402
    from esp_suit_tool.encrypt import _cose_key, encrypt_payload                   # noqa: E402

    gcm_cek = bytes.fromhex('261DE6165070FB8951EC5D7B92A065FE')
    gcm_iv = bytes.fromhex('F14AAB9D81D51F7AD943FE87')
    ctr_cek = bytes.fromhex('00112233445566778899AABBCCDDEEFF')
    ctr_iv = bytes.fromhex('DAE613B2E0DC55F4322BE38BDBA9DC68')

    def build(alg, cek, iv, salt=None):
        out = encrypt_payload(P[0], DEVICE_KEY.public_key(), alg, C.A128KW, None, iv, cek, EPHEMERAL, salt)
        return bytes(out.ciphertext), loads(out.info)       # Tag(96, [prot, unprot, None, recipients])

    def emit(name, rule, expect, ct, info):
        info_bytes = info if isinstance(info, (bytes, bytearray)) else dumps(info)
        m = manifest(install_seq=[C.OVERRIDE, {C.P_URI: '#p0', C.P_ENCRYPTION_INFO: bytes(info_bytes)},
                                  C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL],
                     shared_seq=shared(1, [ident(0) | {C.P_SIZE: len(ct)}]))
        vec(name, rule, expect, make(m, integrated={'#p0': ct}))

    # the algorithm in both buckets: neither may override the other                    -> FORMAT
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[1][C.HDR_ALG] = C.A128CTR
    emit('encryption_alg_in_both_headers', 'RFC 9052 3: a label in one header bucket only', 'FORMAT', ct, info)

    # AES-GCM must bind its algorithm in the protected header                           -> FORMAT
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[0] = b''
    info.value[1][C.HDR_ALG] = C.A128GCM
    emit('encryption_gcm_alg_unprotected', 'RFC 9052 5.3: the AEAD protected header carries alg', 'FORMAT', ct, info)

    # a malformed protected header                                                       -> FORMAT
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[0] = b'\xa1\x01'
    emit('encryption_protected_malformed', 'RFC 9052 3: the protected header is a map', 'FORMAT', ct, info)

    # "crit" in the COSE_Encrypt protected header                                       -> UNSUPPORTED
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[0] = dumps({C.HDR_ALG: C.A128GCM, C.HDR_CRIT: [99]})
    emit('encryption_crit_header', 'RFC 9052 3.1: unknown critical header parameters', 'UNSUPPORTED', ct, info)

    # a recipient of another profile first, ours second: ours is still found            -> READY
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    foreign = [dumps({C.HDR_ALG: -25}), {C.HDR_EPHEMERAL_KEY: _cose_key(EPHEMERAL.public_key())}, b'']
    info.value[3] = [foreign] + info.value[3]
    emit('good_encryption_foreign_recipient_first', '5.2: only our recipient yields a key', 'READY', ct, info)

    # every recipient of a profile this device does not support                         -> UNSUPPORTED
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[3] = [foreign]
    emit('encryption_only_foreign_recipients', '5.2: no recipient this device can process', 'UNSUPPORTED', ct, info)

    # a malformed recipient after ours                                                   -> FORMAT
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[3] = info.value[3] + [Raw(b'\x1c')]
    emit('encryption_malformed_recipient_after_ours', 'RFC 8949: every recipient well formed', 'FORMAT', ct, info)

    # a recipient after ours that is CBOR but not a COSE_recipient                       -> FORMAT
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[3] = info.value[3] + [[1]]
    emit('encryption_misshapen_recipient_after_ours', 'RFC 9052 5.1: every recipient is a COSE_recipient', 'FORMAT',
         ct, info)

    # a recipient of another profile before ours that is not a COSE_recipient            -> FORMAT
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[3] = [[dumps({C.HDR_ALG: -25}), 5, b'']] + info.value[3]
    emit('encryption_misshapen_foreign_recipient_first', 'RFC 9052 5.1: every recipient is a COSE_recipient',
         'FORMAT', ct, info)

    # bytes after the COSE_Encrypt                                                       -> FORMAT
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    emit('encryption_info_trailing_byte', 'Appendix A: bstr .cbor holds one item', 'FORMAT', ct, dumps(info) + b'\x00')

    # the salt in both the protected and the unprotected recipient header                -> FORMAT
    salt = bytes.fromhex('0F1E2D3C4B5A69788796A5B4C3D2E1F0')
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv, salt)
    info.value[3][0][1][C.HDR_SALT] = salt
    emit('encryption_salt_in_both_headers', 'RFC 9052 3: a label in one header bucket only', 'FORMAT', ct, info)

    # a label twice in a header map: the protected and unprotected COSE_Encrypt headers and the
    # recipient protected header                                                         -> FORMAT
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[0] = b'\xa2\x01\x01\x01\x01'
    emit('encryption_protected_duplicate_alg', 'RFC 8949 5.6: a map key appears once', 'FORMAT', ct, info)
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[1] = Raw(b'\xa2\x05\x4c' + gcm_iv + b'\x05\x4c' + gcm_iv)
    emit('encryption_unprotected_duplicate_iv', 'RFC 8949 5.6: a map key appears once', 'FORMAT', ct, info)
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[3][0][0] = b'\xa2\x01\x38\x1c\x01\x38\x1c'
    emit('encryption_recipient_duplicate_alg', 'RFC 8949 5.6: a map key appears once', 'FORMAT', ct, info)

    # a wrapped key of one 64-bit block (RFC 3394 needs at least two)                   -> FORMAT
    ct, info = build(C.A128GCM, gcm_cek, gcm_iv)
    info.value[3][0][2] = info.value[3][0][2][:16]
    emit('encryption_wrapped_key_one_block', 'RFC 3394 2: n >= 2', 'FORMAT', ct, info)


def coverage_rules():
    """Rules that had no vector before the 2026-12 coverage audit."""
    from esp_suit_tool.cbor import loads                                   # noqa: E402
    from esp_suit_tool.encrypt import encrypt_payload                       # noqa: E402

    m = manifest()
    mb = dumps(m)

    # COSE_Sign1 (RFC 9052 4.2, SUIT 8.3)
    blk = dumps(Tag(C.COSE_SIGN1_TAG, [dumps({}), {}, None, bytes(64)]))
    vec('signature_alg_missing', 'RFC 9052 4.2: the signer states its algorithm', 'AUTH',
        make(auth=with_blocks(mb, [blk])))
    vec('signature_length_63', 'RFC 9053 2.1: an ECDSA P-256 signature is 64 bytes', 'AUTH',
        make(auth=with_blocks(mb, [sign1_block(C.ESP256, sig=bytes(63))])))
    vec('manifest_digest_short', '8.3: the manifest digest is a SHA-256 of 32 bytes', 'AUTH',
        make(auth=dumps([dumps([C.SHA256, bytes(31)]), sign1_block(C.ESP256)])))

    # SUIT parameters and commands
    vec('digest_algorithm_sha384', '8.4.8.6: this device implements SHA-256 only', 'UNSUPPORTED',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_DIGEST: dumps([C.SHA384, bytes(48)])}]))))
    vec('vendor_uuid_15_bytes', '8.4.8.3: an RFC 4122 UUID is 16 bytes', 'FORMAT',
        make(manifest(shared_seq=shared(1, [ident(0) | {C.P_VENDOR: bytes(15)}]))))
    vec('good_try_each_nil_last', '8.4.10.2: a nil last branch does nothing', 'READY',
        make(manifest(install_seq=[C.TRY_EACH, [dumps([C.COND_ABORT, C.REP_ALL]), None]] + install())))
    deep = install()
    for _ in range(5):                         # one deeper than CONFIG_ESP_SUIT_OTA_MAX_NESTING (4)
        deep = [C.RUN_SEQUENCE, dumps(deep)]
    vec('nesting_too_deep', '8.4.10.3: nesting beyond what the device supports', 'UNSUPPORTED',
        make(manifest(install_seq=deep)))

    # deterministic CBOR (RFC 8949 4.2.1)
    env = make()
    vec('envelope_tag_not_shortest', 'RFC 8949 4.2.1: shortest tag numbers', 'FORMAT',
        b'\xd9\x00\x6b' + env[2:])
    common_bstr = m[C.MAN_COMMON]
    ordered = sorted(m.items(), key=lambda kv: dumps(kv[0]))
    long_head = [(k, Raw(b'\x59' + len(v).to_bytes(2, 'big') + v) if k == C.MAN_COMMON else v) for k, v in ordered]
    assert len(common_bstr) < 256
    vec('manifest_bstr_length_not_shortest', 'RFC 8949 4.2.1: shortest lengths', 'FORMAT',
        make(man_bytes=bytes(raw_map(long_head))))
    vec('manifest_half_float', 'RFC 8949 4.2.1 and Appendix A: no floats', 'FORMAT',
        make(man_bytes=dumps(m | {C.MAN_SEQUENCE: Raw(bytes.fromhex('f93c00'))})))

    # COSE_Encrypt (draft-ietf-suit-firmware-encryption, RFC 9052 5)
    gcm_iv = bytes.fromhex('F14AAB9D81D51F7AD943FE87')

    def build(alg, cek, iv):
        out = encrypt_payload(P[0], DEVICE_KEY.public_key(), alg, C.A128KW, None, iv, cek, EPHEMERAL, None)
        return bytes(out.ciphertext), loads(out.info)

    def emit(name, rule, expect, ct, info):
        info_bytes = info if isinstance(info, (bytes, bytearray)) else dumps(info)
        mm = manifest(install_seq=[C.OVERRIDE, {C.P_URI: '#p0', C.P_ENCRYPTION_INFO: bytes(info_bytes)},
                                   C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL],
                      shared_seq=shared(1, [ident(0) | {C.P_SIZE: len(ct)}]))
        vec(name, rule, expect, make(mm, integrated={'#p0': ct}))

    ct, info = build(C.A256GCM, bytes(range(32)), gcm_iv)
    emit('good_encryption_a256gcm', 'RFC 9053 4.1: A256GCM', 'READY', ct, info)
    ct, info = build(C.A128GCM, bytes(range(16)), gcm_iv)
    info.value[1][C.HDR_IV] = gcm_iv[:11]
    emit('encryption_iv_11_bytes', 'RFC 9053 4.1: the AES-GCM IV is 12 bytes', 'FORMAT', ct, info)
    ct, info = build(C.A128GCM, bytes(range(16)), gcm_iv)
    info.value[2] = b'attached'
    emit('encryption_attached_ciphertext', '5.1: the payload ciphertext is detached (nil)', 'FORMAT', ct, info)
    ct, info = build(C.A128GCM, bytes(range(16)), gcm_iv)
    key = info.value[3][0][1][C.HDR_EPHEMERAL_KEY]
    key[-3] = key[-3][:-1] + bytes([key[-3][-1] ^ 1])          # y no longer on the curve
    emit('encryption_ephemeral_off_curve', 'RFC 9053 7.1.1: the ephemeral key is a point on P-256', 'DECRYPT',
         ct, info)


def generate():
    for part in (good, conformance, unsupported, setup, envelope_rules, cbor_profile, encrypted, copies, parse_rules,
                 encryption_rules, coverage_rules, manual):
        part()
    names = [v[0] for v in VECTORS]
    assert len(names) == len(set(names)), 'duplicate vector name'
    blob = b''
    index = []
    for name, rule, expect, data, flags in VECTORS:
        index.append((name, rule, expect, len(blob), len(data), flags))
        blob += data
    pindex = []
    for uri, data in PAYLOADS:
        pindex.append((uri, len(blob), len(data)))
        blob += data
    err = {'READY': 'ESP_SUIT_OTA_READY'}

    def c_str(s):
        return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'
    lines = ['/*', ' * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD', ' *',
             ' * SPDX-License-Identifier: Unlicense OR CC0-1.0', ' */',
             '/* Generated by gen_vectors.py from compliance.bin. Do not edit. */',
             '#include "compliance_vectors.h"', '',
             f'const uint8_t suit_cvec_device_id[16] = {{ {", ".join(f"0x{b:02x}" for b in DEVICE)} }};',
             f'const uint32_t suit_cvec_pen = {PEN};', '',
             'const suit_cvec_t suit_cvecs[] = {']
    for name, rule, expect, off, ln, flags in index:
        code = err.get(expect, f'ESP_ERR_SUIT_OTA_{expect}')
        fl = ' | '.join(f for f, b in (('CVEC_TRANSPORT', 1), ('CVEC_MANUAL', 2)) if flags & b) or '0'
        lines.append(f'    {{ {c_str(name)}, {c_str(rule)}, {off}, {ln}, {code}, {fl} }},')
    lines += ['};', 'const size_t suit_cvecs_count = sizeof(suit_cvecs) / sizeof(suit_cvecs[0]);', '',
              'const suit_cpayload_t suit_cpayloads[] = {']
    for uri, off, ln in pindex:
        lines.append(f'    {{ {c_str(uri)}, {off}, {ln} }},')
    lines += ['};', 'const size_t suit_cpayloads_count = sizeof(suit_cpayloads) / sizeof(suit_cpayloads[0]);', '']
    return blob, '\n'.join(lines)


def main():
    blob, source = generate()
    check = '--check' in sys.argv
    out = {'compliance.bin': blob, 'compliance_vectors.c': source.encode()}
    stale = [n for n, data in out.items()
             if not os.path.exists(os.path.join(HERE, n)) or open(os.path.join(HERE, n), 'rb').read() != data]
    if check:
        print('stale: ' + ', '.join(stale) if stale else 'up to date')
        return 1 if stale else 0
    for n, data in out.items():
        open(os.path.join(HERE, n), 'wb').write(data)
    print(f'{len(VECTORS)} vectors, {len(PAYLOADS)} payloads, {len(blob)} bytes')
    return 0


if __name__ == '__main__':
    sys.exit(main())
