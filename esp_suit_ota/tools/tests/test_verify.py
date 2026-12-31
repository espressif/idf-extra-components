# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""verify() catches each way an envelope can be wrong, and names the check that failed."""
import cbor2
import pytest

from esp_suit_tool import cbor, codes, ids, keys, release, verify
from esp_suit_tool.envelope import Signer, authentication, envelope


@pytest.fixture
def built(workdir):
    return release.build(release.load(str(workdir / 'release.json')))


def _env(b):
    return cbor.loads(b).value


def _failed(r):
    return {c.name for c in r.failed()}


def _resign(spec_key, man_bytes, env, over=None):
    """Rebuild an envelope from parts, signing whatever manifest bytes are given."""
    rest = {k: v for k, v in env.items() if k not in (codes.ENV_AUTH, codes.ENV_MANIFEST)}
    rest.update(over or {})
    return envelope(authentication(man_bytes, [Signer(spec_key)]), man_bytes, extra=rest)


def test_good(built, spec_pub):
    assert verify(built.envelope, [spec_pub]).ok


def test_flipped_signature_byte(built, spec_pub):
    env = _env(built.envelope)
    auth = cbor.loads(env[codes.ENV_AUTH])
    block = cbor.loads(auth[1])
    block.value[3] = bytes([block.value[3][0] ^ 1]) + block.value[3][1:]
    env[codes.ENV_AUTH] = cbor.dumps([auth[0], cbor.dumps(block)])
    assert 'signature' in _failed(verify(cbor.dumps(cbor.Tag(107, env)), [spec_pub]))


def test_manifest_changed_after_signing(built, spec_pub):
    env = _env(built.envelope)
    man = cbor.loads(env[codes.ENV_MANIFEST])
    man[codes.MAN_SEQUENCE] = 8
    env[codes.ENV_MANIFEST] = cbor.dumps(man)
    assert 'manifest digest' in _failed(verify(cbor.dumps(cbor.Tag(107, env)), [spec_pub]))


def test_severed_section_missing(built, spec_pub):
    env = _env(built.envelope)
    del env[codes.ENV_TEXT]
    assert 'severed text' in _failed(verify(cbor.dumps(cbor.Tag(107, env)), [spec_pub]))


def test_severed_section_changed(built, spec_pub):
    env = _env(built.envelope)
    env[codes.ENV_TEXT] = cbor.dumps({'en': {2: 'other text'}})
    assert 'severed text' in _failed(verify(cbor.dumps(cbor.Tag(107, env)), [spec_pub]))


def test_severed_section_not_declared(built, spec_key, spec_pub):
    env = _env(built.envelope)
    out = _resign(spec_key, env[codes.ENV_MANIFEST], env, {codes.ENV_INSTALL: cbor.dumps([])})
    assert 'severed install' in _failed(verify(out, [spec_pub]))


def test_integrated_payload_changed(built, spec_pub):
    env = _env(built.envelope)
    env['#cfg'] = b'X' + env['#cfg'][1:]
    assert 'integrated "#cfg"' in _failed(verify(cbor.dumps(cbor.Tag(107, env)), [spec_pub]))


def test_an_integrated_payload_that_is_not_a_byte_string_fails(built, spec_pub):
    """An array of numbers hashed like the bytes it lists, so it passed the digest and size checks."""
    env = _env(built.envelope)
    env['#cfg'] = list(env['#cfg'])
    r = verify(cbor.dumps(cbor.Tag(107, env)), [spec_pub])
    assert 'integrated "#cfg"' in _failed(r) and 'is a byte string, not list' in str(r)


def test_integrated_payload_nobody_asked_for(built, spec_pub):
    env = _env(built.envelope)
    env['#nobody'] = b'1234'
    assert 'integrated "#nobody"' in _failed(verify(cbor.dumps(cbor.Tag(107, env)), [spec_pub]))


def test_fragment_without_marker_is_another_uri(built, spec_pub):
    """Section 7.5: the key is the URI. "cfg" does not name the "#cfg" component."""
    env = _env(built.envelope)
    env['cfg'] = env.pop('#cfg')
    assert 'integrated "cfg"' in _failed(verify(cbor.dumps(cbor.Tag(107, env)), [spec_pub]))


def test_untagged_envelope(built, spec_pub):
    env = _env(built.envelope)
    assert 'envelope tag 107' in _failed(verify(cbor.dumps(env), [spec_pub]))


def test_length_first_key_order_is_not_deterministic(built, spec_pub):
    env = _env(built.envelope)
    env[1000] = b''                       # bytewise 1000 (19 03e8) sorts before "a" (61 61),
    env['a'] = b''                        # length-first puts the shorter "a" first
    data = cbor2.dumps(cbor2.CBORTag(107, env), canonical=True)
    assert 'deterministic CBOR' in _failed(verify(data, [spec_pub]))


def test_non_shortest_head_inside_the_manifest(built, spec_key, spec_pub):
    env = _env(built.envelope)
    man = cbor.loads(env[codes.ENV_MANIFEST])
    raw = cbor.dumps(man)
    raw = raw.replace(b'\x02\x07', b'\x02\x18\x07', 1)    # sequence number 7 as 18 07
    assert 'deterministic CBOR inside the members' in _failed(verify(_resign(spec_key, raw, env), [spec_pub]))


def test_missing_manifest(built):
    env = _env(built.envelope)
    del env[codes.ENV_MANIFEST]
    assert 'authentication wrapper and manifest present' in _failed(verify(cbor.dumps(cbor.Tag(107, env))))


def test_payload_files(built, workdir, spec_pub):
    app = (workdir / 'app.bin').read_bytes()
    assert verify(built.envelope, [spec_pub], payloads={'app.bin': app}).ok
    assert 'payload "app.bin"' in _failed(verify(built.envelope, [spec_pub], payloads={'app.bin': app[:-1]}))
    assert 'payload "x.bin"' in _failed(verify(built.envelope, [spec_pub], payloads={'x.bin': app}))


def test_identity(built, spec_pub):
    v = ids.vendor_uuid('espressif.com')
    assert verify(built.envelope, [spec_pub], vendor=v.bytes, class_id=ids.class_uuid(v, 'tool-test').bytes).ok
    r = verify(built.envelope, [spec_pub], vendor=v.bytes, class_id=ids.class_uuid(v, 'other').bytes)
    assert _failed(r) == {'class identifier'}


def test_a_report_with_nothing_checked_is_not_ok():
    assert not verify(b'\xff').ok


def test_components_listed(built):
    r = verify(built.envelope)
    assert [c['uri'] for c in r.components] == ['app.bin', '#cfg']
    assert r.components[1]['size'] == 106


# ---------- what a signature does not catch (review finding) ----------
#
# verify passed a manifest that never checked vendor or class, one that installed without an
# image-match, and one with a command the device does not know. Each fails now.

C = codes


def _with_sequences(built, spec_key, shared=None, install=None, validate=None, extra=None):
    """The release re-signed with the given sequences (lists of commands) in place of its own."""
    env = _env(built.envelope)
    man = cbor.loads(env[C.ENV_MANIFEST])
    if shared is not None:
        common = cbor.loads(man[C.MAN_COMMON])
        common[C.COMMON_SHARED] = cbor.dumps(shared)
        man[C.MAN_COMMON] = cbor.dumps(common)
    for key, seq in ((C.MAN_INSTALL, install), (C.MAN_VALIDATE, validate)):
        if seq is not None:
            man[key] = cbor.dumps(seq)
    man.update(extra or {})
    return _resign(spec_key, cbor.dumps(man), env)


def _shared(built):
    man = cbor.loads(_env(built.envelope)[C.ENV_MANIFEST])
    return cbor.loads(cbor.loads(man[C.MAN_COMMON])[C.COMMON_SHARED])


def _install(built):
    return cbor.loads(cbor.loads(_env(built.envelope)[C.ENV_MANIFEST])[C.MAN_INSTALL])


def _without(seq, *cmds):
    out = []
    for cmd, arg in zip(seq[::2], seq[1::2]):
        if cmd not in cmds:
            out += [cmd, arg]
    return out


def test_every_release_create_makes_passes_the_sequence_checks(built, spec_pub):
    r = verify(built.envelope, [spec_pub])
    for name in ('commands of draft-ietf-suit-manifest only', 'vendor and class identifiers checked',
                 'image-match after every fetch and copy'):
        assert any(c.name == name and c.ok for c in r.checks), name


@pytest.mark.parametrize('drop, missing', [((C.COND_VENDOR,), 'vendor'), ((C.COND_CLASS,), 'class'),
                                           ((C.COND_VENDOR, C.COND_CLASS), 'vendor')])
def test_a_manifest_that_never_checks_vendor_or_class_fails(built, spec_key, spec_pub, drop, missing):
    out = _with_sequences(built, spec_key, shared=_without(_shared(built), *drop))
    r = verify(out, [spec_pub])
    assert not r.ok and 'vendor and class identifiers checked' in _failed(r)
    assert f'never checks a {missing} identifier' in str(r)


def test_a_vendor_check_before_the_vendor_is_set_does_not_count(built, spec_key, spec_pub):
    shared = [C.COND_VENDOR, C.REP_ALL, C.COND_CLASS, C.REP_ALL] + _without(_shared(built), C.COND_VENDOR, C.COND_CLASS)
    r = verify(_with_sequences(built, spec_key, shared=shared), [spec_pub])
    assert 'vendor and class identifiers checked' in _failed(r)


def test_a_vendor_check_outside_the_shared_sequence_does_not_count(built, spec_key, spec_pub):
    install = [C.SET_INDEX, 0, C.COND_VENDOR, C.REP_ALL, C.COND_CLASS, C.REP_ALL] + _install(built)
    out = _with_sequences(built, spec_key, shared=_without(_shared(built), C.COND_VENDOR, C.COND_CLASS),
                          install=install)
    assert 'vendor and class identifiers checked' in _failed(verify(out, [spec_pub]))


def test_a_fetch_without_an_image_match_fails(built, spec_key, spec_pub):
    install = [C.SET_INDEX, 1, C.OVERRIDE, {C.P_URI: '#cfg'}, C.FETCH, C.REP_FAIL]
    r = verify(_with_sequences(built, spec_key, install=install), [spec_pub])
    assert 'image-match after every fetch and copy' in _failed(r)
    assert 'install: the fetch into component 1 is not followed by condition-image-match' in str(r)


def test_a_copy_without_an_image_match_fails(built, spec_key, spec_pub):
    install = [C.SET_INDEX, 1, C.OVERRIDE, {C.P_URI: '#cfg'}, C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL,
               C.SET_INDEX, 0, C.OVERRIDE, {C.P_SOURCE: 1}, C.COPY, C.REP_FAIL]
    r = verify(_with_sequences(built, spec_key, install=install), [spec_pub])
    assert 'the copy into component 0 is not followed by condition-image-match' in str(r)


def test_an_image_match_on_another_component_does_not_count(built, spec_key, spec_pub):
    install = [C.SET_INDEX, 1, C.OVERRIDE, {C.P_URI: '#cfg'}, C.FETCH, C.REP_FAIL,
               C.SET_INDEX, 0, C.COND_IMAGE_MATCH, C.REP_ALL]
    assert 'image-match after every fetch and copy' in _failed(verify(_with_sequences(built, spec_key,
                                                                                      install=install), [spec_pub]))


def test_try_each_branches(built, spec_key, spec_pub):
    """A branch that fetches must check, in the branch or after the try-each; a branch that only
    checks, or a null branch, leaves nothing to check."""
    fetch = cbor.dumps([C.FETCH, C.REP_FAIL])
    fetch_checked = cbor.dumps([C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL])
    only_check = cbor.dumps([C.COND_IMAGE_MATCH, C.REP_ALL])
    head = [C.SET_INDEX, 1, C.OVERRIDE, {C.P_URI: '#cfg'}]
    cases = [
        (head + [C.TRY_EACH, [only_check, fetch_checked]], True),
        (head + [C.TRY_EACH, [only_check, fetch], C.COND_IMAGE_MATCH, C.REP_ALL], True),
        # the check can fail and give way to the nil branch, the fetched content still in place
        (head + [C.TRY_EACH, [fetch_checked, None]], False),
        (head + [C.TRY_EACH, [fetch_checked, None], C.COND_IMAGE_MATCH, C.REP_ALL], True),
        (head + [C.TRY_EACH, [only_check, fetch]], False),
        (head + [C.RUN_SEQUENCE, fetch], False),
        (head + [C.RUN_SEQUENCE, fetch, C.COND_IMAGE_MATCH, C.REP_ALL], True),
    ]
    for install, good in cases:
        r = verify(_with_sequences(built, spec_key, install=install), [spec_pub])
        assert ('image-match after every fetch and copy' not in _failed(r)) is good, (install, str(r))


@pytest.mark.parametrize('bad, reason', [
    ([C.COND_IMAGE_MATCH, C.REP_ALL, 99, 0], 'command 99 is not one of draft-ietf-suit-manifest'),
    ([C.COND_IMAGE_MATCH, C.REP_ALL, -1, 0], 'command -1 is not one of'),
    ([C.COND_IMAGE_MATCH, C.REP_ALL, 'fetch', 0], "command 'fetch' is not one of"),
    ([C.COND_IMAGE_MATCH, C.REP_ALL, True, 0], 'command True is not one of'),
    ([C.COND_IMAGE_MATCH, C.REP_ALL, C.INVOKE], 'not a list of command and argument pairs (3 items)'),
    ([C.SET_INDEX, 'x', C.COND_IMAGE_MATCH, C.REP_ALL], 'set-component-index takes an index'),
    ([C.SET_INDEX, 9, C.COND_IMAGE_MATCH, C.REP_ALL], 'set-component-index 9 names no component'),
    ([C.SET_INDEX, [0, 9], C.COND_IMAGE_MATCH, C.REP_ALL], 'set-component-index 9 names no component'),
    ([C.COND_IMAGE_MATCH, 16], 'takes a reporting policy from 0 to 15, not 16'),
    ([C.COND_IMAGE_MATCH, True], 'takes a reporting policy from 0 to 15, not True'),
    ([C.INVOKE, -1], 'takes a reporting policy from 0 to 15, not -1'),
    ([C.TRY_EACH, 5], 'try-each takes two or more sequences'),
    ([C.OVERRIDE, 5, C.COND_IMAGE_MATCH, C.REP_ALL], 'override-parameters takes a map of parameters, not 5'),
    ([C.RUN_SEQUENCE, 5], 'run-sequence takes a sequence'),
])
def test_an_unknown_or_malformed_command_fails(built, spec_key, spec_pub, bad, reason):
    r = verify(_with_sequences(built, spec_key, validate=bad), [spec_pub])
    assert not r.ok and 'commands of draft-ietf-suit-manifest only' in _failed(r)
    assert reason in str(r)


def test_a_manifest_version_of_true_fails(built, spec_key, spec_pub):
    """CBOR true equals 1 in Python, and passed as manifest version 1."""
    r = verify(_with_sequences(built, spec_key, extra={C.MAN_VERSION: True}), [spec_pub])
    assert 'manifest version 1' in _failed(r)


def test_a_sequence_number_of_true_fails(built, spec_key, spec_pub):
    """CBOR true is no uint, though Python takes a bool for an int."""
    r = verify(_with_sequences(built, spec_key, extra={C.MAN_SEQUENCE: True}), [spec_pub])
    assert 'sequence number' in _failed(r) and r.sequence_number is None


def test_an_unknown_command_inside_a_branch_fails(built, spec_key, spec_pub):
    install = _install(built)
    install += [C.TRY_EACH, [cbor.dumps([77, 0]), None]]
    r = verify(_with_sequences(built, spec_key, install=install), [spec_pub])
    assert 'install try-each branch 0: command 77' in str(r)


def test_appendix_b_example_4_payload_fetch_is_followed(appendix_b, spec_pub):
    """Example 4 fetches in its payload-fetch sequence; verify now checks a payload for that URI
    against the digest given there, instead of finding no component for it (Copilot review)."""
    data = appendix_b[4]
    r = verify(data, [spec_pub], {'http://example.com/file.bin': b'not the image'})
    assert [c.name for c in r.failed()] == ['payload "http://example.com/file.bin"']
    assert 'manifest says SHA-256 0011223344556677' in str(r)
    assert 'http://example.com/file.bin' in r.fetches


def test_every_published_example_passes_the_sequence_checks(appendix_b, spec_pub):
    for n, data in enumerate(appendix_b):
        r = verify(data, [spec_pub])
        assert r.ok, f'example {n}:\n{r}'


# ---------- a URI that several components use is checked for each of them (Copilot review) ----------
#
# verify checked a payload against the first component with its URI only, so an envelope whose
# second component expected other bytes passed. create now refuses such a release, so these
# envelopes are built with that check switched off, as another tool might build them.

def _one_uri_two_components(workdir, monkeypatch, uri, second='cfg.bin'):
    import json
    monkeypatch.setattr(release, '_one_resource_per_uri', lambda components: None)
    spec = json.loads((workdir / 'release.json').read_text())
    spec['components'] = [{'id': ['a'], 'file': 'app.bin', 'uri': uri},
                          {'id': ['b'], 'file': second, 'uri': uri}]
    (workdir / 'shared.json').write_text(json.dumps(spec))
    return release.build(release.load(str(workdir / 'shared.json'))).envelope


from esp_suit_tool.verify import verify as verify_envelope  # noqa: E402  (the module name is taken above)


def _lines(r, word):
    return [(c.name, c.ok) for c in r.checks if word in c.name]


def test_an_integrated_uri_with_two_contents_fails_and_names_the_component(workdir, monkeypatch, spec_pub):
    r = verify_envelope(_one_uri_two_components(workdir, monkeypatch, '#x'), [spec_pub])
    assert not r.ok
    # the envelope holds one "#x", the bytes of component 2: component 1 is the one that cannot match
    assert _lines(r, 'integrated') == [('integrated "#x" (component 1)', False),
                                       ('integrated "#x" (component 2)', True)]


def test_a_fetched_uri_is_checked_for_every_component(workdir, monkeypatch, spec_pub):
    env = _one_uri_two_components(workdir, monkeypatch, 'x.bin')
    for given, results in (('app.bin', [True, False]), ('cfg.bin', [False, True])):
        r = verify_envelope(env, [spec_pub], {'x.bin': (workdir / given).read_bytes()})
        assert not r.ok
        assert _lines(r, 'payload') == [('payload "x.bin" (component 1)', results[0]),
                                        ('payload "x.bin" (component 2)', results[1])]


def test_a_shared_uri_with_one_content_passes_for_both(workdir, monkeypatch, spec_pub):
    (workdir / 'copy.bin').write_bytes((workdir / 'app.bin').read_bytes())
    env = _one_uri_two_components(workdir, monkeypatch, 'x.bin', second='copy.bin')
    r = verify_envelope(env, [spec_pub], {'x.bin': (workdir / 'app.bin').read_bytes()})
    assert r.ok, r
    assert [ok for _, ok in _lines(r, 'payload')] == [True, True]


def test_a_uri_used_once_keeps_its_plain_label(built, workdir, spec_pub):
    r = verify_envelope(built.envelope, [spec_pub], {'app.bin': (workdir / 'app.bin').read_bytes()})
    assert ('payload "app.bin"', True) in _lines(r, 'payload')
    assert ('integrated "#cfg"', True) in _lines(r, 'integrated')


# ---------- review round 2 (AdityaHPatwardhan, PR 947) ----------

from esp_suit_tool.verify import _audit  # noqa: E402


def _vector(name):
    import os
    return open(os.path.join(os.path.dirname(__file__), 'vectors', name), 'rb').read()


@pytest.mark.parametrize('n, key', [(1, 'mac'), (2, 'mac'), (3, 'encryption_example_es_public.pem'),
                                    (4, 'encryption_example_9_4_public.pem')])
def test_encryption_draft_section_9_examples_are_followed(n, key):
    """draft-ietf-suit-firmware-encryption-26 section 9, all four examples. They have no shared
    sequence (optional in the CDDL), which used to stop verify before any command was followed.
    Now every check passes but the identity one: nothing in them checks a vendor or a class.
    Example 9.2 is Figure 14 (fetch, decrypting copy, then image-match), 9.4 uses trust-domains
    dependency commands, reported as extensions rather than failures."""
    import os
    from esp_suit_tool import keys
    data = _vector(f'encryption_example_9_{n}.suit')
    if key == 'mac':
        r = verify(data, mac_keys=[keys.HmacSecret(b'a' * 32)])  # the draft's HMAC secret 'aaa...'
    else:
        r = verify(data, [keys.load_public(os.path.join(os.path.dirname(__file__), 'vectors', key))])
    assert _failed(r) == {'vendor and class identifiers checked'}, str(r)
    assert 'no shared sequence' in next(c.detail for c in r.checks if c.ok is False)
    assert next(c for c in r.checks if c.name == 'signature').ok
    extensions = [c for c in r.checks if c.name == 'extension commands']
    assert bool(extensions) == (n == 4) and all(c.ok is None for c in extensions)


def _sign1_with(spec_key, digest, protected, unprotected=None):
    """A COSE_Sign1 over digest with any protected header map, signed ESP256 with spec_key."""
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature
    from esp_suit_tool import cose
    prot = cbor.dumps(protected)
    r_, s_ = decode_dss_signature(spec_key.sign(cose.sig_structure(prot, digest), ec.ECDSA(hashes.SHA256())))
    return cbor.dumps(cbor.Tag(codes.COSE_SIGN1_TAG, [prot, unprotected or {}, None,
                                                      r_.to_bytes(32, 'big') + s_.to_bytes(32, 'big')]))


@pytest.mark.parametrize('protected, unprotected, ok', [
    ({1: codes.ESP256, 2: [4], 4: b'k'}, {}, True),          # crit names kid, which is understood
    ({1: codes.ESP256, 2: [99], 99: 1}, {}, False),           # a header this tool does not implement
    ({1: codes.ESP256, 2: []}, {}, False),                    # crit is a non-empty array
    ({1: codes.ESP256, 2: [4]}, {}, False),                   # crit names a header that is absent
    ({1: codes.ESP256}, {2: [4], 4: b'k'}, False),            # crit belongs in the protected bucket
    ({1: codes.ESP256, 2: [4]}, {4: b'k'}, False),            # so do the headers it names
])
def test_crit_is_enforced(built, spec_key, spec_pub, protected, unprotected, ok):
    """RFC 9052 section 3.1: a block whose crit names a header the recipient does not understand is
    refused, whatever its signature. An unknown critical header used to give "ok signature"."""
    env = _env(built.envelope)
    digest = cbor.loads(env[codes.ENV_AUTH])[0]
    auth = cbor.dumps([digest, _sign1_with(spec_key, digest, protected, unprotected)])
    r = verify(cbor.dumps(cbor.Tag(codes.ENVELOPE_TAG, {**env, codes.ENV_AUTH: auth})), [spec_pub])
    assert next(c for c in r.checks if c.name == 'signature').ok is ok
    if not ok:
        assert 'crit' in next(c.detail for c in r.checks if c.name == 'signature block 0')


def test_eddsa_minus_8_verifies_with_an_ed25519_key(built):
    """Older manifests sign with EdDSA (-8), which RFC 9864 replaces with Ed25519 (-19). verify
    checks it with an Ed25519 key; create never makes it, and it fits no draft-ietf-suit-mti profile."""
    from cryptography.hazmat.primitives.asymmetric import ed25519
    from esp_suit_tool import cose
    key = ed25519.Ed25519PrivateKey.generate()
    env = _env(built.envelope)
    digest = cbor.loads(env[codes.ENV_AUTH])[0]
    prot = cbor.dumps({1: codes.EDDSA})
    block = cbor.Tag(codes.COSE_SIGN1_TAG, [prot, {}, None, key.sign(cose.sig_structure(prot, digest))])
    data = cbor.dumps(cbor.Tag(codes.ENVELOPE_TAG, {**env, codes.ENV_AUTH: cbor.dumps([digest, cbor.dumps(block)])}))
    r = verify(data, [key.public_key()])
    assert r.ok and r.profile is None, str(r)
    assert not verify(data, [ed25519.Ed25519PrivateKey.generate().public_key()]).ok


@pytest.mark.parametrize('cmd, expect', [(29, 'extension'),                    # directive-wait
                                         (28, 'extension'),                    # condition-version
                                         (99, 'fail')])
def test_extension_commands_are_reported_apart_from_unknown_ones(built, spec_key, cmd, expect):
    """A command of update-management or trust-domains is valid SUIT that esp_suit_ota does not run:
    it is listed as skipped. A command no draft defines still fails, since a device aborts on it."""
    env = _env(built.envelope)
    man = cbor.loads(env[codes.ENV_MANIFEST])
    man[codes.MAN_INSTALL] = cbor.dumps(cbor.loads(man[codes.MAN_INSTALL]) + [cmd, 15])
    r = verify(_resign(spec_key, cbor.dumps(man), env))
    ext = [c for c in r.checks if c.name == 'extension commands']
    if expect == 'extension':
        assert ext and ext[0].ok is None and codes.EXTENSION_CMDS[cmd][0] in ext[0].detail
        assert 'commands of draft-ietf-suit-manifest only' not in _failed(r)
    else:
        assert not ext and 'commands of draft-ietf-suit-manifest only' in _failed(r)


def _info(content):
    if content is None:
        return b'not a COSE_Encrypt'     # unreadable: not taken for AEAD, so it needs a check
    from cryptography.hazmat.primitives.asymmetric import ec
    from esp_suit_tool.encrypt import encrypt_payload
    return encrypt_payload(b'x' * 32, ec.generate_private_key(ec.SECP256R1()).public_key(), content).info


def _identity_checks():
    params = {codes.P_VENDOR: b'v' * 16, codes.P_CLASS: b'c' * 16,
              codes.P_DIGEST: cbor.dumps([codes.SHA256, bytes(32)])}
    return cbor.dumps([codes.SET_INDEX, True, codes.OVERRIDE, params, codes.COND_VENDOR, 15, codes.COND_CLASS, 15])


@pytest.mark.parametrize('content, check_fetch, check_copy, problem', [
    # Figure 15: the ciphertext is checked before the copy; the copy needs no check of its own
    (codes.A128CTR, True, False, None),
    # Figure 14: the copy is checked after decryption, which also covers the unchecked fetch
    (codes.A128CTR, False, True, None),
    # AES-CTR with no check at all: changed ciphertext would install
    (codes.A128CTR, False, False, 'image-match'),
    # AEAD: the tag checks the payload while decrypting (section 7.2, Figure 16 "not required")
    (codes.A128GCM, False, False, None),
    (codes.CHACHA20_POLY1305, False, False, None),
    (None, False, False, 'image-match'),
])
def test_integrity_of_an_encrypted_payload_follows_the_draft(content, check_fetch, check_copy, problem):
    match = [codes.COND_IMAGE_MATCH, 15]
    install = ([codes.SET_INDEX, 1, codes.OVERRIDE, {codes.P_URI: 'e.bin'}, codes.FETCH, 15] +
               (match if check_fetch else []) +
               [codes.SET_INDEX, 0, codes.OVERRIDE, {codes.P_ENCRYPTION_INFO: _info(content), codes.P_SOURCE: 1},
                codes.COPY, 15] + (match if check_copy else []))
    p = _audit(2, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    assert p['encryption'] == []
    assert (p['image-match'] != []) == (problem == 'image-match'), p['image-match']


def test_encryption_info_on_a_fetch_fails_without_any_payload_given():
    """It used to be reported only when the payload file was passed to verify."""
    install = [codes.OVERRIDE, {codes.P_URI: 'e.bin', codes.P_ENCRYPTION_INFO: _info(codes.A128GCM)},
               codes.FETCH, 15, codes.COND_IMAGE_MATCH, 15]
    p = _audit(1, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    assert p['encryption'] and 'decrypts on copy or write only' in p['encryption'][0]


@pytest.mark.parametrize('arg, counted', [
    (5, False),                         # past the one component: selects nothing
    ([0, 5], False),
    (0, True),
])
def test_checks_under_an_index_that_names_no_component_do_not_count(arg, counted):
    shared = [codes.SET_INDEX, arg, codes.OVERRIDE, {codes.P_VENDOR: b'v' * 16, codes.P_CLASS: b'c' * 16},
              codes.COND_VENDOR, 15, codes.COND_CLASS, 15]
    p = _audit(1, [('shared-sequence', cbor.dumps(shared))])
    assert (p['identity'] == []) is counted, p
    assert (p['commands'] == []) is counted, p


def test_a_dependency_index_is_a_valid_index():
    """draft-ietf-suit-trust-domains: suit-dependencies gives a dependency manifest an index past
    the components (section 9.4 of the encryption draft selects it)."""
    seq = cbor.dumps([codes.SET_INDEX, 1, codes.COND_IMAGE_MATCH, 15])
    assert _audit(1, [('install', seq)])['commands']
    assert not _audit(1, [('install', seq)], {1})['commands']


@pytest.mark.parametrize('branches, missing', [
    ([[codes.COND_VENDOR, 15, codes.COND_CLASS, 15], None], {'vendor', 'class'}),
    ([[codes.COND_VENDOR, 15, codes.COND_CLASS, 15], [codes.COND_VENDOR, 15]], {'class'}),
    ([[codes.COND_VENDOR, 15, codes.COND_CLASS, 15]] * 2, set()),
])
def test_an_identity_check_counts_only_when_every_try_each_branch_makes_it(branches, missing):
    """A branch whose condition fails gives way to the next, and a null branch always succeeds: a
    check in one branch only used to count, though a mismatching device could take the other."""
    shared = [codes.OVERRIDE, {codes.P_VENDOR: b'v' * 16, codes.P_CLASS: b'c' * 16},
              codes.TRY_EACH, [None if b is None else cbor.dumps(b) for b in branches]]
    p = _audit(1, [('shared-sequence', cbor.dumps(shared))])
    assert {w for w in ('vendor', 'class') if any(f'a {w} identifier' in x for x in p['identity'])} == missing


def _with_info_header(data, extra):
    """The section 9.1 envelope with headers added to the protected header of its encryption-info."""
    env = _env(data)
    man = cbor.loads(env[codes.ENV_MANIFEST])
    seq = cbor.loads(man[codes.MAN_INSTALL])
    for arg in seq[1::2]:
        if isinstance(arg, dict) and codes.P_ENCRYPTION_INFO in arg:
            info = cbor.loads(arg[codes.P_ENCRYPTION_INFO])
            info.value[0] = cbor.dumps({**cbor.loads(info.value[0]), **extra})
            arg[codes.P_ENCRYPTION_INFO] = cbor.dumps(info)
    man[codes.MAN_INSTALL] = cbor.dumps(seq)
    return cbor.dumps(cbor.Tag(codes.ENVELOPE_TAG, {**env, codes.ENV_MANIFEST: cbor.dumps(man)}))


def test_encryption_info_is_checked_with_no_decryption_key():
    """Only the decryption path checked the COSE_Encrypt headers: with no key, an unknown critical
    header passed."""
    good = _vector('encryption_example_9_1.suit')
    check = next(c for c in verify(good).checks if c.name == 'encryption info')
    assert check.ok
    check = next(c for c in verify(_with_info_header(good, {2: [99], 99: 1})).checks
                 if c.name == 'encryption info structure')
    assert check.ok is False and 'crit names header 99' in check.detail


@pytest.mark.parametrize('before, content, problem', [
    ([], codes.A128CTR, True),                      # the source was never fetched or checked here
    ([codes.SET_INDEX, 1, codes.COND_IMAGE_MATCH, 15], codes.A128CTR, False),  # Figure 15, an earlier sequence
    ([], codes.A128GCM, False),                     # the AEAD tag checks it
])
def test_a_ctr_copy_from_a_source_nothing_checked_needs_an_image_match(before, content, problem):
    """A decrypting copy passed whenever its source had no unchecked fetch pending, even when nothing
    had ever checked the source: AES-CTR has no tag, so the plaintext went unchecked."""
    copy = [codes.SET_INDEX, 0, codes.OVERRIDE, {codes.P_ENCRYPTION_INFO: _info(content), codes.P_SOURCE: 1},
            codes.COPY, 15]
    p = _audit(2, [('shared-sequence', _identity_checks()), ('payload-fetch', cbor.dumps(before or [])),
                   ('install', cbor.dumps(copy))])
    assert bool(p['image-match']) is problem, p['image-match']


def test_an_image_match_on_one_try_each_branch_does_not_settle_a_ctr_copy():
    checked = cbor.dumps([codes.COND_IMAGE_MATCH, 15])
    install = [codes.SET_INDEX, 1, codes.TRY_EACH, [checked, None],
               codes.SET_INDEX, 0, codes.OVERRIDE, {codes.P_ENCRYPTION_INFO: _info(codes.A128CTR), codes.P_SOURCE: 1},
               codes.COPY, 15]
    p = _audit(2, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    assert p['image-match'], p


def test_inspect_shows_a_command_with_no_argument():
    """dump stepped over the last item of an odd-length sequence, so inspect printed a sequence that
    looked well formed."""
    from esp_suit_tool.dump import sequence
    out = sequence(cbor.dumps([codes.COND_IMAGE_MATCH, 15, codes.INVOKE]), '')
    assert 'malformed: a command with no argument / 23' in out


def test_with_no_key_the_report_is_not_ok_unless_the_signature_is_skipped(built, spec_pub):
    """verify() with no key left the signature unchecked and still reported ok, so a caller gating
    on .ok accepted an envelope nobody had authenticated."""
    r = verify(built.envelope)
    assert not r.ok and next(c for c in r.checks if c.name == 'signature').ok is False
    r = verify(built.envelope, skip_signature=True)
    assert r.ok and next(c for c in r.checks if c.name == 'signature').ok is None
    assert verify(built.envelope, [spec_pub]).ok


def test_a_uri_that_is_not_text_fails_and_does_not_crash_the_cli(built, spec_key, workdir):
    """A non-text URI reached str methods in the command line and raised AttributeError."""
    from conftest import run_cli
    install = [C.SET_INDEX, 1, C.OVERRIDE, {C.P_URI: 5}, C.FETCH, C.REP_FAIL, C.COND_IMAGE_MATCH, C.REP_ALL]
    data = _with_sequences(built, spec_key, install=install)
    r = verify(data, skip_signature=True)
    assert 'URIs are text' in _failed(r) and r.components == []
    (workdir / 'bad.suit').write_bytes(data)
    out = run_cli('verify', 'bad.suit', '--key', 'key.pem', cwd=workdir)
    assert out.returncode == 1 and 'URIs are text' in out.stdout and 'Traceback' not in out.stderr


@pytest.mark.parametrize('nested', [
    lambda seq: [codes.TRY_EACH, [cbor.dumps(seq), cbor.dumps(seq)]],
    lambda seq: [codes.RUN_SEQUENCE, cbor.dumps(seq)],
])
def test_the_index_a_nested_sequence_leaves_applies_after_it(nested):
    """The draft does not restore the component index after a nested sequence. The audit kept the
    index from before it, so a fetch into component 0 was taken for one into 1 and passed."""
    install = [codes.SET_INDEX, 1] + nested([codes.SET_INDEX, 0]) + [
        codes.FETCH, 15, codes.SET_INDEX, 1, codes.COND_IMAGE_MATCH, 15]
    p = _audit(2, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    assert p['image-match'] and 'fetch into component 0' in p['image-match'][0], p


def test_try_each_branches_that_end_on_different_indexes_fail():
    install = [codes.SET_INDEX, 1, codes.TRY_EACH, [cbor.dumps([codes.SET_INDEX, 0]), None],
               codes.COND_IMAGE_MATCH, 15]
    p = _audit(2, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    assert p['commands'] and 'end on different component indexes' in p['commands'][0]


def test_a_null_identifier_does_not_match_the_expected_one(built, spec_key, spec_pub):
    """None meant "no mismatch" in the comparison, so a manifest whose vendor was CBOR null passed
    verify --vendor."""
    shared = _shared(built)
    for arg in shared[1::2]:
        if isinstance(arg, dict) and C.P_VENDOR in arg:
            arg[C.P_VENDOR] = None
    r = verify(_with_sequences(built, spec_key, shared=shared), [spec_pub],
               vendor=ids.vendor_uuid('espressif.com').bytes)
    assert 'vendor identifier' in _failed(r)


def test_cbor_of_something_that_is_not_bytes_is_refused_without_allocating():
    """bytes(10**9) of an int member allocated a gigabyte before verify could call it malformed."""
    with pytest.raises(cbor.DecodeError, match='not int'):
        cbor.loads(10 ** 12)
    r = verify(cbor.dumps(cbor.Tag(codes.ENVELOPE_TAG, {codes.ENV_AUTH: 10 ** 12, codes.ENV_MANIFEST: 10 ** 12})))
    assert not r.ok


@pytest.mark.parametrize('params, problem', [
    ({codes.P_SIZE: '1000'}, 'image-size'),
    ({codes.P_SIZE: True}, 'image-size'),
    ({codes.P_DIGEST: cbor.dumps(5)}, 'image-digest'),
    ({codes.P_CLASS: b'short'}, 'class-id'),
    ({codes.P_URI: b'fw.bin'}, 'uri'),
    ({'x': 1}, "parameter key 'x'"),
])
def test_override_parameters_of_the_wrong_type_fail(params, problem):
    """Any map passed as override-parameters, so an image-size in text let verify pass a manifest a
    device refuses."""
    install = [codes.SET_INDEX, 0, codes.OVERRIDE, params]
    p = _audit(1, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    assert any(problem in x for x in p['commands']), p['commands']


def test_a_write_is_audited_and_its_content_checked(built, spec_key):
    """directive-write was neither an event nor audited: the content it stores went unchecked."""
    import hashlib
    content = b'configuration'

    def write(digest_of, check=True):
        dg = cbor.dumps([codes.SHA256, hashlib.sha256(digest_of).digest()])
        return [C.SET_INDEX, 0, C.OVERRIDE, {C.P_CONTENT: content, C.P_DIGEST: dg, C.P_SIZE: len(content)},
                C.WRITE, 15] + ([C.COND_IMAGE_MATCH, 15] if check else [])

    p = _audit(1, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(write(content, False)))])
    assert p['image-match'] and 'write' in p['image-match'][0], p
    for digest_of, ok in ((content, True), (b'something else', False)):
        r = verify(_with_sequences(built, spec_key, install=write(digest_of)), skip_signature=True)
        check = next(c for c in r.checks if c.name.startswith('written content'))
        assert check.ok is ok, check


def test_every_fetch_counts_for_the_digest_algorithm(built, spec_key):
    """A staging component fetched into twice kept only the last digest, so an earlier SHA-384 fetch
    was left out of the profile."""
    def fetch(alg, n):
        return [C.OVERRIDE, {C.P_DIGEST: cbor.dumps([alg, bytes(n)]), C.P_URI: f'p{n}.bin'}, C.FETCH, 15,
                C.COND_IMAGE_MATCH, 15]
    install = [C.SET_INDEX, 0] + fetch(codes.SHA384, 48) + fetch(codes.SHA256, 32)
    r = verify(_with_sequences(built, spec_key, install=install), skip_signature=True)
    assert codes.SHA384 in r.digest_algs


def _info_without_iv(data):
    env = _env(data)
    man = cbor.loads(env[codes.ENV_MANIFEST])
    seq = cbor.loads(man[codes.MAN_INSTALL])
    for arg in seq[1::2]:
        if isinstance(arg, dict) and codes.P_ENCRYPTION_INFO in arg:
            info = cbor.loads(arg[codes.P_ENCRYPTION_INFO])
            info.value[1] = {k: v for k, v in info.value[1].items() if k != codes.HDR_IV}
            info.value[0] = cbor.dumps({k: v for k, v in cbor.loads(info.value[0]).items() if k != codes.HDR_IV})
            arg[codes.P_ENCRYPTION_INFO] = cbor.dumps(info)
    man[codes.MAN_INSTALL] = cbor.dumps(seq)
    return cbor.dumps(cbor.Tag(codes.ENVELOPE_TAG, {**env, codes.ENV_MANIFEST: cbor.dumps(man)}))


def test_inspect_refuses_malformed_encryption_info_and_shows_an_unsupported_algorithm(tmp_path):
    """inspect succeeded for encryption-info with no IV. One that is well formed but names an
    algorithm this tool does not support is still shown."""
    from conftest import run_cli
    good = _vector('encryption_example_9_1.suit')
    (tmp_path / 'no_iv.suit').write_bytes(_info_without_iv(good))
    (tmp_path / 'other_alg.suit').write_bytes(_with_info_header(good, {1: 99}))
    for args in (['inspect', 'no_iv.suit'], ['inspect', 'no_iv.suit', '--json']):
        r = run_cli(*args, cwd=tmp_path)
        assert r.returncode == 2 and 'encryption info structure' in r.stderr, r.stderr
    assert 'encryption info' in _failed(verify(_with_info_header(good, {1: 99}), skip_signature=True))
    assert run_cli('inspect', 'other_alg.suit', cwd=tmp_path).returncode == 0


def test_payload_dir_needs_only_what_is_fetched(built, spec_key, workdir):
    """Every component URI was required in --payload-dir, also one no fetch uses."""
    from conftest import run_cli
    shared = _shared(built) + [C.SET_INDEX, 0, C.OVERRIDE, {C.P_URI: 'never-fetched.bin'}]
    (workdir / 'u.suit').write_bytes(_with_sequences(built, spec_key, shared=shared,
                                                     install=[C.SET_INDEX, 0, C.COND_IMAGE_MATCH, 15]))
    (workdir / 'www').mkdir()
    r = run_cli('verify', 'u.suit', '--key', 'key.pem', '--payload-dir', 'www', cwd=workdir)
    assert 'never-fetched.bin' not in r.stdout, r.stdout


def test_appendix_b_example_4_load_parameters_reach_the_components(appendix_b, spec_pub):
    """Only shared, payload-fetch and install were replayed, so component 3, which Example 4 gives its
    digest and size in load, was reported with neither."""
    comps = verify(appendix_b[4], [spec_pub]).components
    assert len(comps) == 3 and comps[2]['digest'] is not None and comps[2]['size'] is not None, comps[2]


def test_a_fetch_with_no_uri_fails(built, spec_key):
    """A fetch with no uri in force was dropped from the checks, so fetch then image-match passed
    though the device had nothing to fetch."""
    shared = _shared(built)
    for arg in shared[1::2]:
        if isinstance(arg, dict):
            arg.pop(C.P_URI, None)
    install = [C.SET_INDEX, 0, C.FETCH, 15, C.COND_IMAGE_MATCH, 15]
    r = verify(_with_sequences(built, spec_key, shared=shared, install=install), skip_signature=True)
    assert 'every fetch has a URI' in _failed(r), str(r)


@pytest.mark.parametrize('install, problem', [
    ([codes.SET_INDEX, 0, codes.COND_ABORT, 15], 'condition-abort on a path that always runs'),
    ([codes.SET_INDEX, 0, codes.RUN_SEQUENCE, cbor.dumps([codes.COND_ABORT, 15])], 'condition-abort'),
    ([codes.TRY_EACH, [cbor.dumps([codes.COND_ABORT, 15]), cbor.dumps([codes.COND_ABORT, 15])]],
     'every try-each branch runs condition-abort'),
    ([codes.TRY_EACH, [cbor.dumps([codes.COND_ABORT, 15]), None]], None),     # the null branch succeeds
])
def test_condition_abort_on_a_path_that_must_run_fails(install, problem):
    """condition-abort was only checked for its reporting policy, so a sequence that always aborts passed."""
    p = _audit(1, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    if problem is None:
        assert not p['commands'], p['commands']
    else:
        assert any(problem in x for x in p['commands']), p['commands']


def test_an_identity_on_any_try_each_branch_is_compared(built, spec_key, spec_pub):
    """Values were flattened across try-each branches, so only the last one met --vendor: another
    vendor on an earlier branch passed."""
    vendor = ids.vendor_uuid('espressif.com').bytes
    other = ids.vendor_uuid('example.com').bytes
    shared = _shared(built)
    branches = [cbor.dumps([C.OVERRIDE, {C.P_VENDOR: v}, C.COND_VENDOR, 15]) for v in (other, vendor)]
    shared = shared + [C.SET_INDEX, 0, C.TRY_EACH, branches]
    r = verify(_with_sequences(built, spec_key, shared=shared), [spec_pub], vendor=vendor)
    assert 'vendor identifier' in _failed(r)


def test_an_image_match_with_no_digest_checks_nothing():
    """condition-image-match marked a component checked with only a size in force, so an AES-CTR
    copy from it passed though a same-length change to the ciphertext would go unseen."""
    shared = cbor.dumps([codes.SET_INDEX, True, codes.OVERRIDE, {codes.P_VENDOR: b'v' * 16, codes.P_CLASS: b'c' * 16},
                         codes.COND_VENDOR, 15, codes.COND_CLASS, 15])
    fetch = [codes.SET_INDEX, 1, codes.OVERRIDE, {codes.P_SIZE: 10, codes.P_URI: 'c.bin'}, codes.FETCH, 15,
             codes.COND_IMAGE_MATCH, 15]
    copy = [codes.SET_INDEX, 0, codes.OVERRIDE, {codes.P_ENCRYPTION_INFO: _info(codes.A128CTR), codes.P_SOURCE: 1},
            codes.COPY, 15]
    p = _audit(2, [('shared-sequence', shared), ('payload-fetch', cbor.dumps(fetch)), ('install', cbor.dumps(copy))])
    # the size-only image-match settles nothing, so the copy is no Figure 15 case: it needs its own check
    assert any('decrypting copy into component 0' in x for x in p['image-match']), p['image-match']


def test_deeply_nested_cbor_is_a_failed_check_not_a_crash(tmp_path):
    """Nested arrays raised RecursionError out of verify and the command line."""
    from conftest import run_cli
    deep = b'\x81' * 200000 + b'\x00'
    with pytest.raises(cbor.DecodeError, match='nest'):
        cbor.loads(deep)
    data = cbor.dumps(cbor.Tag(codes.ENVELOPE_TAG, {codes.ENV_AUTH: deep, codes.ENV_MANIFEST: deep}))
    assert not verify(data).ok
    (tmp_path / 'deep.suit').write_bytes(b'\xd8\x6b' + deep)
    r = run_cli('inspect', 'deep.suit', cwd=tmp_path)
    assert r.returncode == 2 and 'Traceback' not in r.stderr, r.stderr


def test_skip_signature_still_checks_the_structure_of_each_block(built, spec_key, workdir):
    """With no key the blocks were never parsed, so --skip-signature and inspect passed a block whose
    crit names a header this tool does not understand."""
    from conftest import run_cli
    env = _env(built.envelope)
    auth = cbor.loads(env[codes.ENV_AUTH])
    bad = [auth[0], _sign1_with(spec_key, auth[0], {1: codes.ESP256, 2: [99], 99: 1})]
    data = cbor.dumps(cbor.Tag(codes.ENVELOPE_TAG, {**env, codes.ENV_AUTH: cbor.dumps(bad)}))
    assert 'authentication blocks' in _failed(verify(data, skip_signature=True))
    assert 'authentication blocks' not in _failed(verify(built.envelope, skip_signature=True))
    (workdir / 'bad.suit').write_bytes(data)
    r = run_cli('inspect', 'bad.suit', cwd=workdir)
    assert r.returncode == 2 and 'authentication blocks' in r.stderr, r.stderr


def test_a_protected_header_that_is_not_deterministic_is_refused():
    """The envelope's deterministic check cannot see inside the protected-header bstr."""
    from esp_suit_tool import cose
    with pytest.raises(cose.CoseError, match='not deterministic'):
        cose.check_headers(b'\xa1\x18\x01\x26', {}, cose.CoseError)    # {1: -7}, the 1 in two bytes
    assert cose.check_headers(b'\xa1\x01\x26', {}, cose.CoseError)[1] == -7


@pytest.mark.parametrize('value', [42, 'text', {1: 2}, [codes.SHA256, bytes(32)]])
def test_a_sequence_member_of_another_type_is_not_taken_as_absent(built, spec_key, value):
    """manifest[install] = 42 fell through as None, so verify passed it as if install were left out.
    A list is a severed digest, which validate (not severable) cannot be."""
    key = codes.MAN_VALIDATE if isinstance(value, list) else codes.MAN_INSTALL
    r = verify(_with_sequences(built, spec_key, extra={key: value}), skip_signature=True)
    assert 'manifest members' in _failed(r), str(r)


def test_an_identity_parameter_set_on_one_branch_only_is_not_in_force_after_it():
    """have was shared by every try-each branch: a parameter one branch set made a later check count,
    though the branch that ran may have set nothing."""
    set_ids = cbor.dumps([codes.OVERRIDE, {codes.P_VENDOR: b'v' * 16, codes.P_CLASS: b'c' * 16}])
    shared = [codes.SET_INDEX, 0, codes.TRY_EACH, [None, set_ids], codes.COND_VENDOR, 15, codes.COND_CLASS, 15]
    p = _audit(1, [('shared-sequence', cbor.dumps(shared))])
    assert p['identity'], p


def test_an_identity_check_with_soft_failure_in_a_run_sequence_does_not_count():
    """soft-failure true in a run-sequence lets a device carry on past a failed vendor check."""
    soft = cbor.dumps([codes.OVERRIDE, {codes.P_SOFT_FAILURE: True}, codes.COND_VENDOR, 15, codes.COND_CLASS, 15])
    hard = cbor.dumps([codes.COND_VENDOR, 15, codes.COND_CLASS, 15])
    for inner, problem in ((soft, True), (hard, False)):
        shared = [codes.SET_INDEX, 0, codes.OVERRIDE, {codes.P_VENDOR: b'v' * 16, codes.P_CLASS: b'c' * 16},
                  codes.RUN_SEQUENCE, inner]
        p = _audit(1, [('shared-sequence', cbor.dumps(shared))])
        assert bool(p['identity']) is problem, p['identity']


def test_a_try_each_that_selects_a_component_moves_the_fetch_there(built, spec_key):
    """The replay dropped the index a try-each branch or a run-sequence left, so the fetch after it
    was taken for one into the old component, with that component's URI and digest."""
    assert len(cbor.loads(cbor.loads(_env(built.envelope)[C.ENV_MANIFEST])[C.MAN_COMMON])[C.COMMON_COMPONENTS]) > 1
    fetch = [C.OVERRIDE, {C.P_URI: 'moved.bin'}, C.FETCH, 15, C.COND_IMAGE_MATCH, 15]
    for select in ([C.TRY_EACH, [cbor.dumps([C.SET_INDEX, 1])]], [C.RUN_SEQUENCE, cbor.dumps([C.SET_INDEX, 1])]):
        r = verify(_with_sequences(built, spec_key, install=[C.SET_INDEX, 0] + select + fetch), skip_signature=True)
        assert [c['uri'] for c in r.components][1] == 'moved.bin', r.components


def test_each_sequence_of_a_multi_component_manifest_begins_with_set_component_index():
    """Section 6.3: with more than one component, each command sequence begins with set-component-index."""
    bad = cbor.dumps([codes.COND_IMAGE_MATCH, 15])
    p = _audit(2, [('shared-sequence', _identity_checks()), ('install', bad)])
    assert any('must begin with set-component-index' in x for x in p['commands']), p['commands']
    assert not _audit(1, [('shared-sequence', _identity_checks()), ('install', bad)])['commands']


@pytest.mark.parametrize('digest, said', [
    (cbor.dumps([-999, bytes(32)]), 'algorithm -999'),
    (cbor.dumps([codes.SHA256, bytes(31)]), 'SHA-256 digest of 31 bytes, not 32'),
])
def test_an_image_digest_is_checked_without_its_payload(built, spec_key, digest, said):
    """An unsupported algorithm or a wrong length passed when the payload was not given to check."""
    install = [C.SET_INDEX, 0, C.OVERRIDE, {C.P_DIGEST: digest}, C.COND_IMAGE_MATCH, 15]
    r = verify(_with_sequences(built, spec_key, install=install), skip_signature=True)
    check = next(c for c in r.checks if c.name == 'image digests')
    assert check.ok is False and said in check.detail, check


def test_sequences_nested_too_deeply_are_a_failed_check(built, spec_key):
    """Each run-sequence wraps the next in a bstr, so CBOR stays shallow while the walk recursed until
    RecursionError escaped verify."""
    seq = [C.COND_IMAGE_MATCH, 15]
    for _ in range(3000):
        seq = [C.RUN_SEQUENCE, cbor.dumps(seq)]
    r = verify(_with_sequences(built, spec_key, install=[C.SET_INDEX, 0] + seq), skip_signature=True)
    assert 'structure' in _failed(r) or 'command sequences' in _failed(r), str(r)[:500]


def test_inspect_refuses_an_envelope_that_is_not_deterministic(workdir):
    """Neither deterministic-CBOR check stopped inspect, which printed and exited 0."""
    from conftest import run_cli
    run_cli('create', 'release.json', cwd=workdir)
    env = _env((workdir / 'release.suit').read_bytes())
    items = b''.join(cbor2.dumps(k) + cbor2.dumps(v) for k, v in env.items())
    (workdir / 'loose.suit').write_bytes(b'\xd8\x6b\xbf' + items + b'\xff')    # an indefinite-length map
    for args in (['inspect', 'loose.suit'], ['inspect', 'loose.suit', '--json']):
        r = run_cli(*args, cwd=workdir)
        assert r.returncode == 2 and 'deterministic CBOR' in r.stderr, r.stderr


def test_dependency_integrity_settles_only_a_dependency():
    """condition-dependency-integrity cleared the pending check of an ordinary component too."""
    install = [codes.SET_INDEX, 0, codes.OVERRIDE, {codes.P_URI: 'a.bin'}, codes.FETCH, 15,
               codes.COND_DEPENDENCY_INTEGRITY, 15]
    p = _audit(1, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    assert any('fetch into component 0' in x for x in p['image-match']), p['image-match']
    p = _audit(1, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))], dependencies={0})
    assert not p['image-match'], p['image-match']


@pytest.mark.parametrize('params', [{}, {codes.P_SOURCE: 5}])
def test_a_copy_needs_a_source_that_names_a_component(params):
    """A copy with no source-component, or one past the last component, passed the audit."""
    install = [codes.SET_INDEX, 0, codes.OVERRIDE, params, codes.COPY, 15, codes.COND_IMAGE_MATCH, 15]
    p = _audit(2, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    assert any('names no component' in x for x in p['commands']), p['commands']


def test_parameters_set_on_one_try_each_branch_do_not_reach_another():
    """enc, src and digested kept what an earlier branch set, so a later branch got credit for an
    AEAD encryption-info it never set, and the copy was let off its image-match."""
    gcm = cbor.dumps([codes.OVERRIDE, {codes.P_ENCRYPTION_INFO: _info(codes.A128GCM), codes.P_SOURCE: 1}])
    plain = cbor.dumps([codes.OVERRIDE, {codes.P_SOURCE: 1}])
    install = [codes.SET_INDEX, 0, codes.TRY_EACH, [gcm, plain], codes.COPY, 15]
    p = _audit(2, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    assert any('copy into component 0' in x for x in p['image-match']), p['image-match']


def test_try_each_branches_that_abort_inside_a_run_sequence_always_fail():
    """_aborts looked at one level, so branches that abort inside a run-sequence passed."""
    nested = cbor.dumps([codes.RUN_SEQUENCE, cbor.dumps([codes.COND_ABORT, 15])])
    install = [codes.SET_INDEX, 0, codes.TRY_EACH, [nested, nested]]
    p = _audit(1, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(install))])
    assert any('every try-each branch runs condition-abort' in x for x in p['commands']), p['commands']
    soft = cbor.dumps([codes.OVERRIDE, {codes.P_SOFT_FAILURE: True}, codes.RUN_SEQUENCE,
                       cbor.dumps([codes.COND_ABORT, 15])])
    p = _audit(1, [('shared-sequence', _identity_checks()),
                   ('install', cbor.dumps([codes.SET_INDEX, 0, codes.TRY_EACH, [soft, soft]]))])
    assert not any('every try-each branch' in x for x in p['commands']), p['commands']


@pytest.mark.parametrize('components', [None, [], [[]], [[b'a'], 'b'], [[b'a', 5]]])
def test_components_must_be_non_empty_identifiers(built, spec_key, components):
    """A missing or empty suit-components, or an empty identifier, passed verify."""
    env = _env(built.envelope)
    man = cbor.loads(env[C.ENV_MANIFEST])
    common = cbor.loads(man[C.MAN_COMMON])
    if components is None:
        del common[C.COMMON_COMPONENTS]
    else:
        common[C.COMMON_COMPONENTS] = components
    man[C.MAN_COMMON] = cbor.dumps(common)
    r = verify(_resign(spec_key, cbor.dumps(man), env), skip_signature=True)
    assert 'components' in _failed(r), str(r)


def test_a_branch_parameter_does_not_reach_the_fetch_after_the_try_each(built, spec_key):
    """try-each branches shared one parameter state, so the fetch after them took the last branch's
    URI as the one in force, though the null branch leaves none."""
    shared = _shared(built)
    for arg in shared[1::2]:
        if isinstance(arg, dict):
            arg.pop(C.P_URI, None)
    install = [C.SET_INDEX, 0, C.TRY_EACH, [None, cbor.dumps([C.OVERRIDE, {C.P_URI: 'only-one-branch.bin'}])],
               C.FETCH, 15, C.COND_IMAGE_MATCH, 15]
    r = verify(_with_sequences(built, spec_key, shared=shared, install=install), skip_signature=True)
    assert 'every fetch has a URI' in _failed(r) and 'only-one-branch.bin' not in r.fetches, str(r)


@pytest.mark.parametrize('ref', [5, b'http://x/', True])
def test_a_reference_uri_that_is_not_text_fails(built, spec_key, ref):
    r = verify(_with_sequences(built, spec_key, extra={C.MAN_REFERENCE_URI: ref}), skip_signature=True)
    assert 'reference URI' in _failed(r)


@pytest.mark.parametrize('protected, unprotected', [({1: codes.ESP256}, {True: b'k'}),
                                                    ({1: codes.ESP256, b'x': 1}, {})])
def test_a_header_label_is_an_int_or_a_text_string(protected, unprotected):
    """A boolean or bstr label passed check_headers, so such a signed block passed verify."""
    from esp_suit_tool import cose
    with pytest.raises(cose.CoseError, match='neither an int nor a text string'):
        cose.check_headers(cbor.dumps(protected), unprotected, cose.CoseError)


def test_a_null_header_label_is_refused():
    """None is a CBOR map key, and next(..., None) took it for "no bad label"."""
    from esp_suit_tool import cose
    with pytest.raises(cose.CoseError, match='header label None'):
        cose.check_headers(cbor.dumps({1: codes.ESP256}), {None: 1}, cose.CoseError)


def test_inspect_escapes_text_strings():
    """Quotes, backslashes and control characters were printed raw, which is no diagnostic notation."""
    from esp_suit_tool import dump
    assert dump._value('a"b\\c\n') == '"a\\"b\\\\c\\n"'
    assert dump._value('é') == '"é"'


@pytest.mark.parametrize('key', [b'x', b''])
def test_an_envelope_key_that_is_neither_int_nor_text_fails(built, key):
    """A bstr key in the envelope map was skipped, and verify stayed ok."""
    env = _env(built.envelope)
    data = cbor2.dumps(cbor2.CBORTag(codes.ENVELOPE_TAG, {**env, key: b''}), canonical=True)
    assert 'envelope keys' in _failed(verify(data, skip_signature=True))


def test_a_fetch_in_payload_fetch_is_settled_by_the_check_after_its_decrypting_copy_in_install():
    """Figure 14 across sections: each section started with nothing pending, so a ciphertext fetched
    in payload-fetch was reported unchecked before install's copy and image-match settled it."""
    fetch = [codes.SET_INDEX, 1, codes.OVERRIDE, {codes.P_URI: 'c.bin'}, codes.FETCH, 15]
    copy = [codes.SET_INDEX, 0, codes.OVERRIDE, {codes.P_ENCRYPTION_INFO: _info(codes.A128CTR), codes.P_SOURCE: 1},
            codes.COPY, 15, codes.COND_IMAGE_MATCH, 15]
    p = _audit(2, [('shared-sequence', _identity_checks()), ('payload-fetch', cbor.dumps(fetch)),
                   ('install', cbor.dumps(copy))])
    assert not p['image-match'], p['image-match']
    p = _audit(2, [('shared-sequence', _identity_checks()), ('payload-fetch', cbor.dumps(fetch)),
                   ('install', cbor.dumps([codes.SET_INDEX, 0]))])
    assert any('fetch into component 1' in x for x in p['image-match']), p['image-match']


def test_an_authentication_block_needs_a_protected_algorithm():
    """check_block accepted a block with no algorithm, which no key can then check."""
    from esp_suit_tool import cose
    for protected in ({}, {1: True}, {1: b'x'}):
        block = cbor.Tag(codes.COSE_SIGN1_TAG, [cbor.dumps(protected) if protected else b'', {}, None, bytes(64)])
        with pytest.raises(cose.CoseError, match='no algorithm'):
            cose.check_block(block)


def test_an_integrated_payload_without_image_size_passes(workdir, spec_pub, monkeypatch):
    keep = release._image_params
    monkeypatch.setattr(release, '_image_params', lambda c: {k: v for k, v in keep(c).items() if k != codes.P_SIZE})
    r = verify(release.build(release.load(str(workdir / 'release.json'))).envelope, [spec_pub])
    assert r.ok, r
    assert ('integrated "#cfg"', True) in [(c.name, c.ok) for c in r.checks if 'integrated' in c.name]


def test_crit_that_names_itself_is_refused():
    """crit is in the understood headers, so crit: [2] passed as a valid list of critical headers."""
    from esp_suit_tool import cose
    for crit in ([codes.HDR_CRIT], [codes.HDR_ALG, codes.HDR_CRIT]):
        with pytest.raises(cose.CoseError, match='crit names itself'):
            cose.check_headers(cbor.dumps({codes.HDR_ALG: codes.ESP256, codes.HDR_CRIT: crit}), {}, cose.CoseError)


def test_verify_never_takes_plain_bytes_as_an_hmac_secret(built):
    """as_secret took any 32 bytes, so an Ed25519 anchor passed as a MAC key checked a MAC anyone
    could make from that public value."""
    from esp_suit_tool.envelope import Signer, authentication, envelope
    anchor = keys.anchor(keys.generate('ed25519').public_key())   # public, 32 bytes
    env = _env(built.envelope)
    man = env[codes.ENV_MANIFEST]
    rest = {k: v for k, v in env.items() if k not in (codes.ENV_AUTH, codes.ENV_MANIFEST)}
    forged = envelope(authentication(man, [Signer(keys.HmacSecret(anchor), codes.HMAC256)]), man, extra=rest)
    assert keys.as_secret(anchor) is None
    assert not verify(forged, mac_keys=[anchor]).ok
    assert verify(forged, mac_keys=[keys.HmacSecret(anchor)]).ok, 'the same bytes as a secret do check'


def test_try_each_branches_that_set_one_slot_differently_leave_it_unknown():
    """Two branches selecting one slot with different URIs: the later one overwrote the earlier, and
    the fetch after the try-each was checked against it alone."""
    from esp_suit_tool.verify import SLOTS, _params
    sel = [codes.OVERRIDE, {codes.P_SLOT: 0}, codes.COND_SLOT, 15]
    seq = [codes.SET_INDEX, 0, codes.TRY_EACH,
           [cbor.dumps(sel + [codes.OVERRIDE, {codes.P_URI: 'a.bin', codes.P_SIZE: 1}]),
            cbor.dumps(sel + [codes.OVERRIDE, {codes.P_URI: 'b.bin', codes.P_SIZE: 1}])]]
    view = _params([[b'a']], [cbor.dumps(seq)])[0][SLOTS][0]
    assert codes.P_URI not in view and view[codes.P_SIZE] == 1, view


def test_mac0_never_takes_plain_bytes():
    """mac0 took any 32 bytes, so a public anchor could be used as the secret by mistake."""
    from esp_suit_tool import cose
    with pytest.raises(cose.CoseError, match='HMAC secret'):
        cose.mac0(b'manifest', b'a' * 32)
    assert cose.mac0(b'manifest', keys.HmacSecret(b'a' * 32)).tag == codes.COSE_MAC0_TAG


def test_an_ephemeral_key_with_its_private_part_is_refused():
    from esp_suit_tool import encrypt
    from esp_suit_tool.encrypt import EncryptError
    point = keys.generate('x25519').public_key().public_bytes_raw()
    ek = {codes.KEY_KTY: codes.KTY_OKP, codes.KEY_CRV: codes.CRV_X25519, codes.KEY_X: point}
    encrypt._ephemeral_point(ek)
    with pytest.raises(EncryptError, match='private part'):
        encrypt._ephemeral_point({**ek, codes.KEY_D: bytes(32)})


@pytest.mark.parametrize('deps', [{-1: {}}, {True: {}}, {b'x': {}}, {}, [1]])
def test_malformed_dependencies_fail(built, spec_key, spec_pub, deps):
    """A key of -1 in suit-dependencies let set-component-index -1 pass for a dependency, and vendor
    and class checks under it count for the identity audit."""
    env = _env(built.envelope)
    man = cbor.loads(env[C.ENV_MANIFEST])
    common = cbor.loads(man[C.MAN_COMMON])
    common[C.COMMON_DEPENDENCIES] = deps
    man[C.MAN_COMMON] = cbor.dumps(common)
    assert 'dependencies' in _failed(verify(_resign(spec_key, cbor.dumps(man), env), [spec_pub]))


def test_a_slot_selected_in_a_run_sequence_stays_selected_after_it():
    """run copied the slot on entry, so an override after a run-sequence that selected slot 1 went to
    the component-wide parameters, and fetches used the slot's stale values."""
    from esp_suit_tool.verify import SLOTS, _params
    seq = [codes.SET_INDEX, 0, codes.RUN_SEQUENCE, cbor.dumps([codes.OVERRIDE, {codes.P_SLOT: 1}]),
           codes.OVERRIDE, {codes.P_URI: 'b.bin'}]
    p = _params([[b'a']], [cbor.dumps(seq)])[0]
    assert p[SLOTS][1][codes.P_URI] == 'b.bin' and codes.P_URI not in p, p


def test_a_payload_fetched_in_invoke_is_checked(built, workdir, spec_key, spec_pub):
    """invoke was audited but left out of the payload checks, so its fetch was never compared."""
    invoke = [C.SET_INDEX, 0, C.OVERRIDE, {C.P_URI: 'late.bin'}, C.FETCH, 15, C.COND_IMAGE_MATCH, 15,
              C.INVOKE, 15]
    data = _with_sequences(built, spec_key, extra={C.MAN_INVOKE: cbor.dumps(invoke)})
    app = (workdir / 'app.bin').read_bytes()
    # before, "no component has this URI" whatever the bytes: now compared with component 1's digest
    for given, ok in ((app, True), (b'wrong', False)):
        r = verify(data, [spec_pub], {'app.bin': app, 'late.bin': given})
        assert [(c.ok, 'no component' in c.detail) for c in r.checks if c.name == 'payload "late.bin"'] == \
            [(ok, False)], r


def test_an_image_match_under_soft_failure_checks_nothing():
    """A failed image-match in a run-sequence with soft-failure true lets the device go on, but it was
    credited as the check of the fetch before it."""
    soft = [codes.OVERRIDE, {codes.P_SOFT_FAILURE: True}, codes.COND_IMAGE_MATCH, 15]
    hard = [codes.COND_IMAGE_MATCH, 15]
    for inner, unchecked in ((soft, True), (hard, False)):
        seq = [codes.OVERRIDE, {codes.P_URI: 'a.bin'}, codes.FETCH, 15, codes.RUN_SEQUENCE, cbor.dumps(inner)]
        p = _audit(1, [('shared-sequence', _identity_checks()), ('install', cbor.dumps(seq))])
        assert any('fetch into component 0' in x for x in p['image-match']) == unchecked, p['image-match']


def test_an_empty_component_index_list_is_refused():
    """all() is true for [], so set-component-index [] passed as a list of indexes."""
    p = _audit(1, [('shared-sequence', _identity_checks()), ('install', cbor.dumps([codes.SET_INDEX, []]))])
    assert any('set-component-index takes' in x for x in p['commands']), p['commands']


@pytest.mark.parametrize('value, ok', [(b'', False), (b'\x80', False), (b'\x81', False), (b'\x80\x01', False),
                                       (b'\x00', True), (b'\x81\x00', True),
                                       (ids.pen(ids.MAX_PEN).value, True), (ids.pen(ids.MAX_PEN + 1).value, False)])
def test_a_vendor_pen_must_be_one_well_formed_arc(value, ok):
    """#6.112(h'') was taken as a vendor identifier; PEN 0 is h'00'."""
    from esp_suit_tool.verify import _PARAM_TYPES
    assert _PARAM_TYPES[codes.P_VENDOR][1](cbor.Tag(codes.PEN_TAG, value)) is ok


def test_an_override_after_a_slot_try_each_reaches_the_selected_slot():
    """A branch selected slot 0 with URI a.bin; a later override to b.bin went only to the component
    map, and the fetch was still checked against a.bin."""
    from esp_suit_tool.verify import _params
    sel = [codes.OVERRIDE, {codes.P_SLOT: 0}, codes.COND_SLOT, 15, codes.OVERRIDE, {codes.P_URI: 'a.bin'}]
    seq = [codes.SET_INDEX, 0, codes.TRY_EACH, [cbor.dumps(sel)],
           codes.OVERRIDE, {codes.P_URI: 'b.bin'}, codes.FETCH, 15]
    events = []
    _params([[b'a']], [cbor.dumps(seq)], events)
    assert [e['params'][codes.P_URI] for e in events if e['cmd'] == 'fetch'] == ['b.bin'], events


def test_crit_naming_partial_iv_is_refused():
    """Partial IV was in the understood set though nothing builds a nonce from it, so crit: [6] passed."""
    from esp_suit_tool import cose
    with pytest.raises(cose.CoseError, match='does not understand'):
        cose.check_headers(cbor.dumps({codes.HDR_ALG: codes.ESP256, codes.HDR_CRIT: [codes.HDR_PARTIAL_IV],
                                       codes.HDR_PARTIAL_IV: b'\x01'}), {}, cose.CoseError)


def test_inspect_writes_null_and_maps_in_diagnostic_notation():
    """CBOR null came out as Python's None, and a map as a Python dict."""
    from esp_suit_tool import dump
    assert dump._value(None) == 'null'
    assert dump._value({1: None, 'a': [True, b'\x01']}) == '{1: null, "a": [true, ' + dump._value(b'\x01') + ']}'


def test_inspect_writes_text_members_in_diagnostic_notation():
    """The text members came out as Python repr: single quotes, and a component ID key as a tuple."""
    from esp_suit_tool import dump
    text = {1: "it's", (b'\x00', b'app'): {3: 'v1'}}
    out = dump._value(text)
    assert out == '{1: "it\'s", [' + dump._value(b'\x00') + ', ' + dump._value(b'app') + ']: {3: "v1"}}'


# ---------- sweep: the command walker against the draft ----------

_D = cbor.dumps
_FETCHED = [codes.OVERRIDE, {codes.P_DIGEST: _D([codes.SHA256, bytes(32)])}, codes.FETCH, 15]


def _walk_install(n, install):
    return _audit(n, [('shared-sequence', _identity_checks()), ('install', _D(install))])


def test_soft_failure_outside_a_try_each_or_run_sequence_fails():
    """Section 8.4.8.15: a device aborts when soft-failure is set anywhere else; verify only noted it."""
    p = _walk_install(1, [codes.OVERRIDE, {codes.P_SOFT_FAILURE: True}] + _FETCHED + [codes.COND_IMAGE_MATCH, 15])
    assert any('soft-failure set outside' in c for c in p['commands']), p


def test_swap_leaves_both_components_to_check():
    """swap was not followed at all, so both components held content nothing checked."""
    p = _walk_install(2, [codes.SET_INDEX, 1, codes.OVERRIDE, {codes.P_SOURCE: 0}, codes.SWAP, 15])
    assert sorted(m.split('component ')[1][0] for m in p['image-match']) == ['0', '1'], p
    digest = {codes.P_DIGEST: _D([codes.SHA256, bytes(32)])}
    p = _walk_install(2, [codes.SET_INDEX, 1, codes.OVERRIDE, {codes.P_SOURCE: 0, **digest}, codes.SWAP, 15,
                          codes.SET_INDEX, True, codes.OVERRIDE, digest, codes.COND_IMAGE_MATCH, 15])
    assert not p['image-match'], p


def test_invoke_before_the_image_match_fails():
    p = _walk_install(1, _FETCHED + [codes.INVOKE, 15, codes.COND_IMAGE_MATCH, 15])
    assert any('invoke of component 0 before the fetch' in m for m in p['image-match']), p


def test_an_abort_inside_a_soft_run_sequence_stops_only_that_sequence():
    """Section 8.4.10.8: a soft run-sequence halts and the device carries on, so it is no abort."""
    soft = _D([codes.OVERRIDE, {codes.P_SOFT_FAILURE: True}, codes.COND_ABORT, 15])
    p = _walk_install(1, _FETCHED + [codes.COND_IMAGE_MATCH, 15, codes.RUN_SEQUENCE, soft])
    assert not p['commands'], p


def test_slot_guarded_branches_carry_no_writes_to_each_other():
    """Only one slot guard can pass, so a later branch never runs after an earlier one has written."""
    def branch(slot):
        return _D([codes.OVERRIDE, {codes.P_SLOT: slot}, codes.COND_SLOT, 15] + _FETCHED + [codes.COND_IMAGE_MATCH, 15])
    other = _D([codes.COND_VENDOR, 15])
    assert not _walk_install(1, [codes.TRY_EACH, [branch(0), branch(1)]])['image-match']
    assert _walk_install(1, [codes.TRY_EACH, [branch(0), other]])['image-match']


@pytest.mark.parametrize('install, reason', [
    ([codes.SET_INDEX, 5, codes.INVOKE, 15], 'names no component'),
    ([codes.SET_INDEX, [], codes.INVOKE, 15], 'set-component-index takes'),
    ([codes.TRY_EACH, [_D([codes.INVOKE, 15])]], 'two or more sequences'),
    ([codes.TRY_EACH, [None, _D([codes.INVOKE, 15])]], 'two or more sequences'),
    ([codes.TRY_EACH, [_D([codes.INVOKE, 15]), None, None]], 'two or more sequences'),
    ([codes.RUN_SEQUENCE, _D([])], 'not a list of command and argument pairs'),
    ([codes.OVERRIDE, {}], 'with no parameter'),
])
def test_a_sequence_that_breaks_the_cddl_is_a_structural_failure(install, reason):
    """These were policy findings only, so inspect printed the envelope and exited 0."""
    p = _walk_install(2, install)
    assert any(reason in m for m in p['pairs']), p


def test_a_directive_in_the_shared_sequence_is_a_structural_failure():
    shared = cbor.loads(_identity_checks()) + _FETCHED
    p = _audit(1, [('shared-sequence', _D(shared))])
    assert any('fetch is not a command of the shared sequence' in m for m in p['pairs']), p


def test_inspect_output_is_diagnostic_notation(built):
    """nil, h'...' shortened strings and an unescaped HMAC 256/256 in a comment are not RFC 8949
    section 8 notation, and the protected header showed its alg alone."""
    from esp_suit_tool import dump
    out = dump.dump(built.envelope)
    assert ' nil' not in out and "...'" not in out
    env = _env(built.envelope)
    sig = cbor.loads(cbor.loads(env[codes.ENV_AUTH])[1]).value[3]
    assert sig.hex() in out                                 # in full
    assert dump._comment('HMAC 256/256') == 'HMAC 256|256'
    assert dump.sequence(_D([codes.TRY_EACH, [_D([codes.INVOKE, 15]), None]]), '').count('null,') == 1
    assert dump._value({1: 'ES256'}) == '{1: "ES256"}'
    assert dump._digest([codes.SHA256, b'\x01']) == "[ -16 / sha-256 /, h'01' ]"
