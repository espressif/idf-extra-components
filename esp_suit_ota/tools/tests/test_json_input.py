# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""A release description is JSON, and the tool reads the whole of JSON, and nothing it does not know."""
import copy
import glob
import json
import os

import pytest

from conftest import VECTORS, run_cli
from esp_suit_tool import ids, keys, release

SPEC = {
    'sequence_number': 7,
    'vendor': 'example.com',
    'class': 'my-board-rev2',
    'components': [{'id': ['esp32c5', 'app'], 'file': 'fw.bin', 'uri': '#fw'}],
    'signing': {'keys': ['sign.pem']},
}


@pytest.fixture
def jsondir(tmp_path):
    keys.write_private(keys.generate(), str(tmp_path / 'sign.pem'))
    (tmp_path / 'fw.bin').write_bytes(bytes(range(256)))
    return tmp_path


def build(path):
    return release.build(release.load(str(path)))


# --- what JSON allows -------------------------------------------------------

def test_indented_with_tabs(jsondir):
    (jsondir / 'r.json').write_text(json.dumps(SPEC, indent='\t'))
    assert build(jsondir / 'r.json').info['sequence_number'] == 7


def test_written_on_one_line(jsondir):
    (jsondir / 'r.json').write_text(json.dumps(SPEC, separators=(',', ':')))
    assert build(jsondir / 'r.json').info['sequence_number'] == 7


def test_layout_does_not_change_the_envelope(jsondir):
    (jsondir / 'a.json').write_text(json.dumps(SPEC, indent=4))
    (jsondir / 'b.json').write_text(json.dumps(SPEC, separators=(',', ':')))
    assert build(jsondir / 'a.json').envelope == build(jsondir / 'b.json').envelope


def test_non_ascii_text_in_any_escaping(jsondir):
    """\\uXXXX escapes and raw UTF-8 are the same string, so they give the same envelope."""
    spec = dict(SPEC, text={'de': {'update-description': 'Grüße'}})
    (jsondir / 'escaped.json').write_text(json.dumps(spec, ensure_ascii=True))
    (jsondir / 'raw.json').write_text(json.dumps(spec, ensure_ascii=False), encoding='utf-8')
    assert build(jsondir / 'escaped.json').envelope == build(jsondir / 'raw.json').envelope


def test_a_class_name_that_looks_like_a_word(jsondir):
    """A YAML 1.1 parser read no as False and hashed an empty string. JSON cannot."""
    for word in ('no', 'yes', 'on', 'off', 'null', 'true'):
        (jsondir / 'r.json').write_text(json.dumps(dict(SPEC, **{'class': word})))
        want = ids.class_uuid(ids.vendor_uuid('example.com'), word).bytes.hex()
        assert build(jsondir / 'r.json').info['class_id'] == want


def test_a_number_as_a_class_is_refused(jsondir):
    (jsondir / 'r.json').write_text(json.dumps(dict(SPEC, **{'class': 1.20})))
    with pytest.raises(release.ReleaseError, match='"class" in the release description is text, not'):
        release.load(str(jsondir / 'r.json'))


# --- what JSON refuses ------------------------------------------------------

def test_a_syntax_error_names_json(jsondir):
    (jsondir / 'broken.json').write_text('{ "sequence_number": 7, }')
    with pytest.raises(release.ReleaseError, match='not valid JSON'):
        release.load(str(jsondir / 'broken.json'))


def test_a_comment_is_a_syntax_error(jsondir):
    """JSON has no comments. The error says so rather than dropping the line."""
    (jsondir / 'c.json').write_text('{\n  // the app\n  "class": "c"\n}')
    with pytest.raises(release.ReleaseError, match='not valid JSON'):
        release.load(str(jsondir / 'c.json'))


def test_a_top_level_list_is_not_a_release(jsondir):
    (jsondir / 'r.json').write_text('["just", "a list"]')
    with pytest.raises(release.ReleaseError, match='not a release description'):
        release.load(str(jsondir / 'r.json'))


def test_a_missing_file_is_reported(jsondir):
    with pytest.raises(release.ReleaseError, match='cannot read'):
        release.load(str(jsondir / 'gone.json'))


# --- YAML is gone -----------------------------------------------------------

def test_a_yaml_file_is_refused_with_a_hint(jsondir):
    (jsondir / 'r.yml').write_text('sequence_number: 7\nvendor: example.com\n')
    with pytest.raises(release.ReleaseError, match='YAML is no longer read'):
        release.load(str(jsondir / 'r.yml'))


def test_the_tool_imports_no_yaml_library():
    import subprocess
    import sys
    code = ('import sys; import esp_suit_tool.cli; '
            "print([m for m in sys.modules if 'yaml' in m.lower()])")
    out = subprocess.run([sys.executable, '-c', code], capture_output=True, text=True,
                         cwd=release.__file__.rsplit('/esp_suit_tool/', 1)[0])
    assert out.stdout.strip() == '[]', out.stdout + out.stderr


# --- the summary never overwrites the description ---------------------------

def test_the_description_survives_its_own_build(jsondir):
    """The summary is release.info.json, because release.json is the description."""
    (jsondir / 'r.json').write_text(json.dumps(SPEC, indent=2))
    r = run_cli('create', 'r.json', cwd=jsondir)
    assert r.returncode == 0, r.stderr
    assert json.loads((jsondir / 'r.json').read_text()) == SPEC
    assert json.loads((jsondir / 'r.info.json').read_text())['sequence_number'] == 7
    assert (jsondir / 'r.suit').exists()


def test_an_info_path_that_is_the_description_is_refused(jsondir):
    (jsondir / 'r.json').write_text(json.dumps(SPEC, indent=2))
    r = run_cli('create', 'r.json', '--info', 'r.json', cwd=jsondir)
    assert r.returncode == 2 and 'release description itself' in r.stderr
    assert json.loads((jsondir / 'r.json').read_text()) == SPEC


# --- unknown keys and wrong types: refused before anything is signed ---------
#
# Review finding: a typo such as "encryptoin" shipped the release in the clear, "id": "app" became
# three one-byte parts, and quoted "false" switched an option on.


def _spec(**changes):
    """SPEC with changes; a value of DROP removes the key. Keys with dots reach into objects."""
    spec = copy.deepcopy(SPEC)
    for dotted, value in changes.items():
        *path, last = dotted.split('.')
        obj = spec
        for p in path:
            obj = obj[int(p)] if p.isdigit() else obj[p]
        key = int(last) if last.isdigit() else last
        if value is DROP:
            obj.pop(key, None)
        else:
            obj[key] = value
    return spec


DROP = object()


def _refused(jsondir, spec, reason):
    (jsondir / 'r.json').write_text(json.dumps(spec))
    with pytest.raises(release.ReleaseError, match=reason):
        release.load(str(jsondir / 'r.json'))


def _with_device(jsondir):
    (jsondir / 'dev.bin').write_bytes(keys.anchor(keys.generate().public_key()))


@pytest.mark.parametrize('spec, reason', [
    (dict(SPEC, encryptoin={'recipient': 'dev.bin'}), 'unknown key "encryptoin" in the release description; '
                                                      'did you mean "encryption"'),
    (dict(SPEC, sequence=3), 'unknown key "sequence"; '.replace('; ', ' in the release description; ')),
    (_spec(**{'components.0.skip_if_instaled': True}), 'unknown key "skip_if_instaled" in component 1; '
                                                       'did you mean "skip_if_installed"'),
    (_spec(**{'signing.kyes': ['sign.pem']}), 'unknown key "kyes" in "signing"; did you mean "keys"'),
    (_spec(encryption={'recpient': 'dev.bin'}), 'unknown key "recpient" in "encryption"; did you mean "recipient"'),
    (_spec(components=[{'id': ['a'], 'slots': [{'file': 'fw.bin', 'urii': 'a'}, {'file': 'fw.bin', 'uri': 'b'}]}]),
     'unknown key "urii" in component 1 slot 0; did you mean "uri"'),
    (dict(SPEC, zzzzzz=1), 'unknown key "zzzzzz" in the release description; use one of'),
])
def test_an_unknown_key_is_refused_with_a_hint(jsondir, spec, reason):
    _with_device(jsondir)
    _refused(jsondir, spec, reason)


@pytest.mark.parametrize('key', ['skip_if_installed', 'invoke', 'id', 'text', 'fetch_args', 'encrypt', 'slots'])
def test_a_component_key_inside_a_slot_is_refused(jsondir, key):
    slot = {'file': 'fw.bin', 'uri': 'a', key: True}
    _refused(jsondir, _spec(components=[{'id': ['a'], 'slots': [slot, {'file': 'fw.bin', 'uri': 'b'}]}]),
             f'"{key}" in component 1 slot 0 belongs on the component')


WRONG_TYPES = [
    ({'components.0.id': 'app'}, '"id" of component 1 is a non-empty list'),
    ({'components.0.id': 5}, '"id" of component 1 is a non-empty list'),
    ({'components.0.id': []}, '"id" of component 1 is a non-empty list'),
    ({'components.0.uri': 5}, '"uri" in component 1 is text, not a whole number'),
    ({'components.0.file': ['fw.bin']}, '"file" in component 1 is text, not a list'),
    ({'components.0.fetch_args': 5}, '"fetch_args" in component 1 is text'),
    ({'components.0.size': '10', 'components.0.file': DROP, 'components.0.digest': '00' * 32},
     '"size" in component 1 is a whole number, not text'),
    ({'components.0.size': 1.5, 'components.0.file': DROP, 'components.0.digest': '00' * 32},
     '"size" in component 1 is a whole number, not a fractional number'),
    ({'components.0.size': True, 'components.0.file': DROP, 'components.0.digest': '00' * 32},
     '"size" in component 1 is a whole number, not true/false'),
    ({'components.0.digest': 5, 'components.0.file': DROP, 'components.0.size': 1}, '"digest" in component 1 is text'),
    ({'components.0.text': 'hello'}, '"text" in component 1 is an object'),
    ({'components.0.slots': {'a': 1}}, '"slots" in component 1 is a list'),
    ({'components': {'id': ['a']}}, '"components" in the release description is a list'),
    ({'components': None}, '"components" in the release description is a list, not null'),
    ({'reference_uri': 5}, '"reference_uri" in the release description is text, not a whole number'),
    ({'vendor': 5}, '"vendor" in the release description is text'),
    ({'class': True}, '"class" in the release description is text, not true/false'),
    ({'class_id': 5, 'class': DROP}, '"class_id" in the release description is text'),
    ({'profile': 1}, '"profile" in the release description is text'),
    ({'signing': ['sign.pem']}, '"signing" in the release description is an object, not a list'),
    ({'signing.keys': 'sign.pem'}, '"keys" in "signing" is a list, not text'),
    ({'signing.keys': [5]}, '"keys" in "signing" is a list of key file names'),
    ({'signing.kid': 5}, '"kid" in "signing" is text'),
    ({'signing.alg': -9}, '"alg" in "signing" is text'),
    ({'signing.key': 'sign.pem'}, 'give "keys" .* or "key" .* in "signing", not both'),
    ({'text': 'notes'}, '"text" in the release description is an object, not text'),
    ({'text': {'en': {'update-description': 5}}}, '"update-description" is text, not a whole number'),
    ({'encryption': 'dev.bin'}, '"encryption" in the release description is an object, not text'),
    ({'encryption': {}}, '"encryption" is empty'),
    ({'encryption': {'recipient': 5}}, '"recipient" in "encryption" is text'),
    ({'encryption': {'recipient': 'dev.bin', 'salt': '16'}}, '"salt" in "encryption" is a whole number, not text'),
    ({'encryption': {'recipient': 'dev.bin', 'salt': 1.5}}, '"salt" in "encryption" is a whole number'),
    ({'encryption': {'recipient': 'dev.bin', 'content': 1}}, '"content" in "encryption" is text'),
    ({'vendor_pen': 'abc', 'vendor': DROP}, '"vendor_pen" in the release description is a whole number, not text'),
    ({'vendor_pen': True, 'vendor': DROP}, '"vendor_pen" in the release description is a whole number, not true'),
    ({'vendor_pen': -1, 'vendor': DROP}, '"vendor_pen" in the release description is between 0 and 4294967295'),
    ({'vendor_pen': 2 ** 32, 'vendor': DROP}, '"vendor_pen" in the release description is between 0 and 4294967295'),
    ({'vendor_pen': 41381}, 'give "vendor" .* or "vendor_pen" .*, not both'),
    ({'sever_install': 'yes'}, '"sever_install" in the release description is true or false, not text'),
    ({'staging': 'staging'}, '"staging" is a non-empty list'),
    ({'components.0': 'app.bin'}, 'component 1 is an object of keys and values, not text'),
]


@pytest.mark.parametrize('changes, reason', WRONG_TYPES)
def test_a_value_of_the_wrong_type_is_refused(jsondir, changes, reason):
    _with_device(jsondir)
    _refused(jsondir, _spec(**changes), reason)


@pytest.mark.parametrize('changes', [c for c, _ in WRONG_TYPES])
def test_a_wrong_type_never_shows_a_traceback(jsondir, changes):
    """Through the command line every one of them is a one-line error and exit status 2."""
    _with_device(jsondir)
    (jsondir / 'r.json').write_text(json.dumps(_spec(**changes)))
    r = run_cli('create', 'r.json', cwd=jsondir)
    assert r.returncode == 2 and r.stderr.startswith('esp-suit:') and 'Traceback' not in r.stderr, r.stderr
    assert not (jsondir / 'r.suit').exists()


@pytest.mark.parametrize('key', ['skip_if_installed', 'invoke', 'encrypt', 'prefetch'])
@pytest.mark.parametrize('value', ['false', 'true', 0, 1, None])
def test_a_component_option_is_true_or_false_only(jsondir, key, value):
    _refused(jsondir, _spec(**{f'components.0.{key}': value}), f'"{key}" in component 1 is true or false')


def test_a_slot_prefetch_is_true_or_false_only(jsondir):
    _refused(jsondir, _spec(components=[{'id': ['a'], 'slots': [{'file': 'fw.bin', 'uri': 'a', 'prefetch': 'false'},
                                                                {'file': 'fw.bin', 'uri': 'b'}]}]),
             '"prefetch" in component 1 slot 0 is true or false, not text')


@pytest.mark.parametrize('value, reason', [
    (1.9, 'a whole number or "auto-utc", not a fractional number'),
    (7.0, 'a whole number or "auto-utc", not a fractional number'),
    (True, 'not true/false'),
    ('7', 'not text'),
    ('abc', 'not text'),
    (None, 'not null'),
    (-1, 'between 0 and'),
    (2 ** 64, 'between 0 and'),
])
def test_a_bad_sequence_number_is_refused(jsondir, value, reason):
    _refused(jsondir, _spec(sequence_number=value), reason)


@pytest.mark.parametrize('value', [0, 2 ** 64 - 1, 'auto-utc'])
def test_the_whole_sequence_number_range_is_accepted(jsondir, value):
    (jsondir / 'r.json').write_text(json.dumps(_spec(sequence_number=value)))
    seq = build(jsondir / 'r.json').info['sequence_number']
    assert seq == value if value != 'auto-utc' else seq > 1_700_000_000


def test_null_means_absent_for_encryption_text_and_reference_uri(jsondir):
    (jsondir / 'r.json').write_text(json.dumps(_spec(encryption=None, text=None, reference_uri=None)))
    built = build(jsondir / 'r.json')
    assert built.info['components'][0]['encrypted'] is False and built.info['profile'] is None


@pytest.mark.parametrize('changes', [{'vendor': None}, {'components.0.uri': None}, {'signing.kid': None},
                                     {'components.0.skip_if_installed': None}])
def test_null_is_refused_anywhere_else(jsondir, changes):
    _refused(jsondir, _spec(**changes), 'not null')


def test_keys_starting_with_an_underscore_are_comments(jsondir):
    spec = _spec(**{'_comment': 'release 1.2.3, built by CI', 'components.0._note': 'the app',
                    'signing._who': 'release manager'})
    spec['text'] = {'_note': 'languages below', 'en': {'_todo': 'translate', 'update-description': 'fixes'}}
    (jsondir / 'r.json').write_text(json.dumps(spec))
    with_comments = build(jsondir / 'r.json')
    (jsondir / 'r.json').write_text(json.dumps(_spec(text={'en': {'update-description': 'fixes'}})))
    assert with_comments.manifest == build(jsondir / 'r.json').manifest, 'comments change nothing signed'


def test_a_typo_never_ships_a_release_in_the_clear(jsondir):
    """The finding itself, through the command line: no envelope is written."""
    _with_device(jsondir)
    (jsondir / 'r.json').write_text(json.dumps(dict(SPEC, encryptoin={'recipient': 'dev.bin'})))
    r = run_cli('create', 'r.json', cwd=jsondir)
    assert r.returncode == 2 and 'did you mean "encryption"' in r.stderr
    assert not (jsondir / 'r.suit').exists()


def test_every_release_file_in_the_repository_is_still_accepted(jsondir):
    """The Appendix B examples and the release files in the docs pass the stricter checks."""
    for path in sorted(glob.glob(os.path.join(VECTORS, '*.json'))):
        release.check_spec(json.load(open(path)))
    docs = os.path.join(os.path.dirname(VECTORS), '..', 'docs', 'release_json.md')
    text = open(docs).read()
    blocks = [b.split('```', 1)[0] for b in text.split('```json\n')[1:]]
    whole = [json.loads(b) for b in blocks if b.lstrip().startswith('{') and '...' not in b and '"components"' in b]
    assert whole, 'the docs hold at least one complete release file'
    for spec in whole:
        release.check_spec(spec)


# --- the sequence number is never a silent default ---------------------------
#
# Review finding: without "sequence_number" the tool took the clock, so builds were not
# reproducible, two builds in one second clashed, and a clock set ahead would raise the devices'
# anti-rollback floor until the real date caught up. It is required now; "auto-utc" is an
# explicit choice, and takes SOURCE_DATE_EPOCH before the clock.

def _create(cwd, *args, epoch=None):
    import subprocess
    import sys
    from conftest import TOOLS
    env = {k: v for k, v in os.environ.items() if k != 'SOURCE_DATE_EPOCH'}
    if epoch is not None:
        env['SOURCE_DATE_EPOCH'] = epoch
    return subprocess.run([sys.executable, os.path.join(TOOLS, 'esp_suit.py'), 'create', *args],
                          cwd=cwd, env=env, capture_output=True, text=True)


def test_a_missing_sequence_number_is_refused(jsondir):
    _refused(jsondir, _spec(sequence_number=DROP), '"sequence_number" is required')
    r = _create(jsondir, 'r.json')
    assert r.returncode == 2 and 'anti-rollback counter' in r.stderr
    assert not (jsondir / 'r.suit').exists()


def test_auto_utc_takes_source_date_epoch_and_builds_reproducibly(jsondir):
    (jsondir / 'r.json').write_text(json.dumps(_spec(sequence_number='auto-utc')))
    outputs = []
    for name in ('a.suit', 'b.suit'):
        r = _create(jsondir, 'r.json', '-o', name, epoch='1700000000')
        assert r.returncode == 0, r.stderr
        assert 'sequence 1700000000 (auto-utc from SOURCE_DATE_EPOCH)' in r.stdout
        outputs.append((jsondir / name).read_bytes())
    assert outputs[0] == outputs[1], 'the same description and SOURCE_DATE_EPOCH give the same envelope'


def test_auto_utc_without_source_date_epoch_says_it_used_the_clock(jsondir):
    (jsondir / 'r.json').write_text(json.dumps(_spec(sequence_number='auto-utc')))
    r = _create(jsondir, 'r.json')
    assert r.returncode == 0 and '(auto-utc from the system clock)' in r.stdout


def test_an_explicit_number_ignores_source_date_epoch(jsondir):
    (jsondir / 'r.json').write_text(json.dumps(SPEC))
    r = _create(jsondir, 'r.json', epoch='1700000000')
    assert r.returncode == 0 and 'sequence 7,' in r.stdout and 'auto-utc' not in r.stdout


@pytest.mark.parametrize('epoch', ['abc', '-1', '1.5', '', '1e9', str(2 ** 64)])
def test_a_bad_source_date_epoch_is_refused(jsondir, epoch):
    (jsondir / 'r.json').write_text(json.dumps(_spec(sequence_number='auto-utc')))
    r = _create(jsondir, 'r.json', epoch=epoch)
    assert r.returncode == 2 and 'SOURCE_DATE_EPOCH' in r.stderr, r.stderr
    assert not (jsondir / 'r.suit').exists()


def test_auto_utc_still_respects_the_floor(jsondir):
    (jsondir / 'r.json').write_text(json.dumps(_spec(sequence_number='auto-utc')))
    r = _create(jsondir, 'r.json', '--min-seq', '1700000001', epoch='1700000000')
    assert r.returncode == 2 and 'below the floor' in r.stderr


@pytest.mark.parametrize('ident, said', [
    ('app', 'is a non-empty list of identifier parts, not text'),
    ([], 'is a non-empty list of identifier parts, not an empty list'),
    (['a', 5], 'an identifier part is text or {"hex": "..."}, not a whole number'),
    (['a', None], 'an identifier part is text or {"hex": "..."}, not null'),
    (['a', ['x']], 'an identifier part is text or {"hex": "..."}, not a list'),
    (['a', True], 'an identifier part is text or {"hex": "..."}, not true/false'),
])
def test_component_id_messages_use_json_names(ident, said):
    """Copilot review: "id": "app" was taken as the parts a, p, p. Messages name JSON types."""
    from esp_suit_tool import release
    spec = {'sequence_number': 1, 'vendor': 'e.com', 'class': 'c',
            'components': [{'id': ident, 'digest': '00' * 32, 'size': 1}], 'signing': {'keys': ['k.pem']}}
    with pytest.raises(release.ReleaseError) as e:
        release.check_spec(spec)
        release.from_spec(spec, '.')
    assert said in str(e.value)


# --- review round 2: values the manifest CDDL would refuse ------------------

@pytest.mark.parametrize('lang', ['en_US', '', '1en', 'ninechars', 'en-'])
@pytest.mark.parametrize('where', ['release', 'component'])
def test_a_language_tag_outside_tag38_ltag_is_refused(jsondir, lang, where):
    """Draft section 8.4.4: text is keyed by tag38-ltag. "en_US" or "" used to build an envelope
    that fails the manifest CDDL."""
    spec = copy.deepcopy(SPEC)
    if where == 'release':
        spec['text'] = {lang: {'update-description': 'fixes'}}
    else:
        spec['components'][0]['text'] = {lang: {'component-description': 'app'}}
    (jsondir / 'r.json').write_text(json.dumps(spec))
    with pytest.raises(release.ReleaseError, match='is not a language tag'):
        build(jsondir / 'r.json')


def test_ordinary_language_tags_are_accepted(jsondir):
    spec = dict(SPEC, text={'en': {'update-description': 'a'}, 'en-US': {'update-description': 'b'},
                            'zh-Hant': {'update-description': 'c'}})
    (jsondir / 'r.json').write_text(json.dumps(spec))
    build(jsondir / 'r.json')


@pytest.mark.parametrize('uri, why', [('a b.bin', "' ' must be percent-encoded"),
                                      ('a<b>.bin', "'<' must be percent-encoded"),
                                      ('fw\u00e9.bin', "must be percent-encoded"),
                                      ('fw%zz.bin', '"%" must start a %XX escape'),
                                      ('', 'an empty URI'),
                                      ('a#b#c', 'more than one "#"'),
                                      ('http://[not-ip]/fw.bin', 'does not appear to be an IPv4 or IPv6 address'),
                                      ('http://host:abc/fw.bin', 'Port could not be cast'),
                                      ('http://host/fw[.bin', 'only enclose an IP literal host'),
                                      ('fw.bin#a]', 'only enclose an IP literal host'),
                                      ('1abc:fw.bin', 'cannot have ":" in its first segment')])
@pytest.mark.parametrize('where', ['uri', 'reference_uri'])
def test_a_uri_outside_rfc_3986_is_refused(jsondir, uri, why, where):
    spec = copy.deepcopy(SPEC)
    if where == 'uri':
        spec['components'][0]['uri'] = uri
    else:
        spec['reference_uri'] = uri
    (jsondir / 'r.json').write_text(json.dumps(spec))
    with pytest.raises(release.ReleaseError, match='is not a URI') as e:
        build(jsondir / 'r.json')
    assert why in str(e.value)


@pytest.mark.parametrize('uri', ['https://ota.example.com/fw.bin?v=1&x=%20', 'coaps://[2001:db8::1]/fw', '#fw',
                                 'fw/app%20v2.bin', "ble://f1.bin;a=(1)!*'", './1abc:fw.bin', 'fw/a:b.bin'])
def test_ordinary_uris_are_accepted(jsondir, uri):
    spec = copy.deepcopy(SPEC)
    spec['components'][0]['uri'] = uri
    (jsondir / 'r.json').write_text(json.dumps(spec))
    build(jsondir / 'r.json')


def test_a_component_prefetch_applies_to_each_slot(jsondir):
    """prefetch was accepted beside "slots" and then ignored, so the slots were fetched instead."""
    from esp_suit_tool import cbor
    spec = _spec(components=[{'id': ['a'], 'prefetch': True,
                              'slots': [{'file': 'fw.bin', 'uri': 'a.bin'}, {'file': 'fw.bin', 'uri': 'b.bin'}]}])
    (jsondir / 'r.json').write_text(json.dumps(spec))
    env = cbor.loads(build(jsondir / 'r.json').envelope).value
    assert 'a.bin' in env and 'b.bin' in env


def test_a_release_file_that_is_not_utf8_is_a_release_error(tmp_path):
    (tmp_path / 'r.json').write_bytes(b'{"sequence_number": 1, "class": "\xff"}')
    with pytest.raises(release.ReleaseError, match='not UTF-8'):
        release.read_spec(str(tmp_path / 'r.json'))
