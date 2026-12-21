# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""`esp-suit create` rebuilds draft-ietf-suit-manifest-38 Appendix B Examples 0 to 3 from release.json.

test_appendix_b_rebuild.py writes each manifest by hand in Python. Here the input is what a user
writes: tests/vectors/appendix_b_exampleN.json, a release description that goes through the same
code path as any release (read, check, build). Every byte of the published envelope must come out
the same, except the randomized ECDSA signature, which is covered the same two ways: the published
COSE_Sign1 put into the rebuilt envelope must give the published file exactly, and the tool's own
signature with the published key must verify.

The examples cover the release shapes the builder writes:

  0  secure boot: the image is checked and invoked, nothing is installed      (section 7.2)
  1  download and install                                                      (section 7.3)
  2  download, install and secure boot, severed install, release and component text
  3  A/B images: the digest and the URI depend on the slot                     (section 7.7)

The draft's digests are sample patterns, not hashes of real files, so the release files give each
image by "digest" and "size" instead of "file". Examples 4 (copy and load through external
storage) and 5 (two images with vendor and class on the first only) use layouts the builder does
not write; test_appendix_b_rebuild.py rebuilds those.
"""
import json
import os

import pytest

from conftest import VECTORS, run_cli
from esp_suit_tool import cbor, codes, release, verify
from esp_suit_tool.cbor import Tag, dumps
from esp_suit_tool.envelope import bstr_digest

EXAMPLES = range(4)


def spec_path(i):
    return os.path.join(VECTORS, f'appendix_b_example{i}.json')


def build(i):
    return release.build(release.load(spec_path(i)))


def members(env_bytes):
    return cbor.loads(env_bytes).value


def with_published_signature(rebuilt, published):
    """The rebuilt envelope with its COSE_Sign1 replaced by the published one."""
    env = members(rebuilt)
    auth = cbor.loads(env[codes.ENV_AUTH])
    env[codes.ENV_AUTH] = dumps([auth[0]] + cbor.loads(members(published)[codes.ENV_AUTH])[1:])
    return dumps(Tag(codes.ENVELOPE_TAG, env))


@pytest.mark.parametrize('i', EXAMPLES)
def test_manifest_is_rebuilt_byte_for_byte(appendix_b, i):
    assert build(i).manifest == members(appendix_b[i])[codes.ENV_MANIFEST]


@pytest.mark.parametrize('i', EXAMPLES)
def test_severed_members_are_rebuilt_byte_for_byte(appendix_b, i):
    ours, theirs = members(build(i).envelope), members(appendix_b[i])
    assert {k: ours[k] for k in codes.SEVERABLE if k in ours} == {k: theirs[k] for k in codes.SEVERABLE if k in theirs}


@pytest.mark.parametrize('i', EXAMPLES)
def test_envelope_members_are_the_same(appendix_b, i):
    assert set(members(build(i).envelope)) == set(members(appendix_b[i]))


@pytest.mark.parametrize('i', EXAMPLES)
def test_manifest_digest_matches_the_authentication_wrapper(appendix_b, i):
    published_auth = cbor.loads(members(appendix_b[i])[codes.ENV_AUTH])
    assert dumps(bstr_digest(build(i).manifest)) == published_auth[0]


@pytest.mark.parametrize('i', EXAMPLES)
def test_envelope_with_the_published_signature_is_identical(appendix_b, i):
    assert with_published_signature(build(i).envelope, appendix_b[i]) == appendix_b[i]


@pytest.mark.parametrize('i', EXAMPLES)
def test_the_tool_signature_verifies(appendix_b, spec_pub, i):
    ours = build(i).envelope
    report = verify(ours, [spec_pub])
    assert report.ok, str(report)
    assert report.sequence_number == i
    assert len(ours) == len(appendix_b[i])
    assert sum(a != b for a, b in zip(ours, appendix_b[i])) <= 64      # only inside the signature


@pytest.mark.parametrize('i', EXAMPLES)
def test_create_on_the_command_line_writes_the_same_envelope(appendix_b, tmp_path, i):
    out = tmp_path / f'example{i}.suit'
    r = run_cli('create', spec_path(i), '-o', out)
    assert r.returncode == 0, r.stderr
    assert with_published_signature(out.read_bytes(), appendix_b[i]) == appendix_b[i]
    info = json.loads((tmp_path / f'example{i}.info.json').read_text())
    assert info['sequence_number'] == i
    assert info['class_id'] == '1492af1425695e48bf429b2d51f2ab45'


def test_example_0_installs_nothing_and_invokes(appendix_b):
    man = cbor.loads(build(0).manifest)
    assert codes.MAN_INSTALL not in man
    assert cbor.loads(man[codes.MAN_INVOKE]) == [codes.INVOKE, codes.REP_FAIL]


def test_example_2_component_text_is_keyed_by_the_component(appendix_b):
    text = cbor.loads(members(build(2).envelope)[codes.ENV_TEXT])
    assert text['en-US'][(b'\x00',)] == {3: 'arm.com', 5: 'This component is a demonstration. The digest is a '
                                                          'sample pattern, not a real one.'}


def test_example_3_is_reported_slot_by_slot(appendix_b, spec_pub):
    """verify follows each try-each branch that sets component-slot, so both slots are seen."""
    report = verify(appendix_b[3], [spec_pub])
    assert report.ok, str(report)
    assert [(c['slot'], c['uri'], c['size']) for c in report.components] == [
        (0, 'http://example.com/file1.bin', 34768), (1, 'http://example.com/file2.bin', 76834)]
    assert report.components[0]['digest'].startswith('00112233')
    assert report.components[1]['digest'].startswith('01234567')


def test_example_3_info_lists_the_slots():
    info = build(3).info['components'][0]
    assert [s['uri'] for s in info['slots']] == ['http://example.com/file1.bin', 'http://example.com/file2.bin']
