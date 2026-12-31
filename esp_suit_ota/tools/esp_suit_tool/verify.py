# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Check an envelope the way the device will, before it is published."""
from __future__ import annotations

from dataclasses import dataclass, field

from . import codes, cose, ids
from .cbor import DecodeError, Tag, dumps, is_deterministic, loads
from .encrypt import EncryptError, content_alg, decrypt_payload, describe, parse_info
from .envelope import hash_bytes
from .ids import describe_vendor


@dataclass
class Check:
    name: str
    ok: bool | None                     # None: not checked
    detail: str = ''


def _supported(alg):
    return isinstance(alg, int) and alg in codes.DIGEST_BYTES


def _hash_hex(alg, data):
    """The hex digest of data with a SUIT digest algorithm, or None for an algorithm not supported."""
    return hash_bytes(data, alg).hex() if _supported(alg) else None


def _alg_name(alg):
    names = {v: k for k, v in codes.DIGEST_ALGS.items()}
    return names[alg] if _supported(alg) else f'digest algorithm {alg!r} (not SHA-256 or SHA-384)'


def _digest_matches(dg, data):
    """True when the decoded SUIT_Digest dg is a supported algorithm and covers data."""
    return isinstance(dg, list) and len(dg) == 2 and _supported(dg[0]) and dg[1] == hash_bytes(data, dg[0])


@dataclass
class Report:
    checks: list = field(default_factory=list)
    components: list = field(default_factory=list)   # {'id', 'uri', 'size', 'digest'} per component
    sequence_number: int | None = None
    fetches: list = field(default_factory=list)    # every URI a fetch directive reads, in order
    profile: str | None = None          # the draft-ietf-suit-mti profile the envelope fits, if any
    profile_text: str = ''              # the same for people, with the reason when there is none
    digest_algs: set = field(default_factory=set)   # every digest algorithm the manifest uses

    @property
    def ok(self):
        return all(c.ok is not False for c in self.checks) and any(c.ok for c in self.checks)

    def add(self, name, ok, detail=''):
        self.checks.append(Check(name, ok, detail))
        return ok

    def failed(self):
        return [c for c in self.checks if c.ok is False]

    def __str__(self):
        mark = {True: 'ok  ', False: 'FAIL', None: 'skip'}
        return '\n'.join(f'{mark[c.ok]}  {c.name}' + (f': {c.detail}' if c.detail else '') for c in self.checks)


SLOTS = 'slots'


def _copy_params(params):
    """params with its own dicts: the values (bytes, ints, tags) are never changed in place, only
    the per-component maps and their SLOTS views."""
    return [{k: ({n: dict(v) for n, v in val.items()} if k == SLOTS else val) for k, val in p.items()}
            for p in params]


def _params(comps, sequences, events=None):
    """Parameters per component after running the given command sequences in order.

    Every try-each branch is followed. A branch that sets component-slot (section 7.7, A/B
    images) keeps what it sets after that in params[j][SLOTS][slot], so each slot is seen with its
    own digest and URI instead of the last branch overwriting the first.

    When events is a list, every fetch and copy is appended to it with the parameters in force at
    that moment: {'cmd', 'comp', 'slot', 'params', 'order'}. A component such as the staging
    component of an encrypted release is fetched into several times with other parameters each
    time, so its final parameters alone do not say what each fetch expects.
    """
    params = [dict() for _ in comps]

    def snapshot(cmd, j, slot):
        base = {k: v for k, v in params[j].items() if k != SLOTS}
        if slot is not None:
            views = [(slot, {**base, **params[j].get(SLOTS, {}).get(slot, {})})]
        elif SLOTS in params[j]:
            views = [(n, {**base, **v}) for n, v in params[j][SLOTS].items()]
        else:
            views = [(None, base)]
        for n, view in views:
            events.append({'cmd': cmd, 'comp': j, 'slot': n, 'params': view, 'order': len(events)})

    def run(seq_bytes, index, slot=None, inline=False):
        # slot: the component-slot each component has in this branch. It is a parameter of one
        # component, so a branch that selects a slot of one component and then sets parameters
        # of another (the staging component of an encrypted A/B release) keeps them apart.
        # A run-sequence (inline) shares it: a slot selected inside is still selected after it.
        slot = slot if inline else dict(slot or {})
        seq = loads(seq_bytes)
        for i in range(0, len(seq) - 1, 2):
            cmd, arg = seq[i], seq[i + 1]
            if cmd == codes.SET_INDEX:
                index = list(range(len(comps))) if arg is True else (arg if isinstance(arg, list) else [arg])
            elif cmd == codes.OVERRIDE:
                for j in index:
                    if 0 <= j < len(params):
                        if codes.P_SLOT in arg:
                            slot[j] = arg[codes.P_SLOT]
                        if slot.get(j) is None:
                            params[j].update(arg)
                            # no slot known here, but a try-each before may have selected one: the
                            # device then holds that slot's parameters, so the override reaches
                            # every slot view too, or a stale URI or digest would win over it
                            for view in params[j].get(SLOTS, {}).values():
                                view.update(arg)
                        else:
                            params[j].setdefault(SLOTS, {}).setdefault(slot[j], {}).update(arg)
            elif cmd in (codes.FETCH, codes.COPY, codes.WRITE) and events is not None:
                for j in index:
                    if 0 <= j < len(params):
                        snapshot({codes.FETCH: 'fetch', codes.COPY: 'copy', codes.WRITE: 'write'}[cmd], j,
                                 slot.get(j))
            elif cmd == codes.TRY_EACH:
                # branches are alternatives: each starts from the parameters before the try-each.
                # Afterwards a parameter stays only where every branch leaves it the same; one that
                # depends on the branch is unknown to the commands after it. What a branch sets for
                # a component-slot stays apart under SLOTS, so each slot keeps its own. The index a
                # branch leaves applies after it (the audit refuses branches that leave different ones).
                before = _copy_params(params)
                ends, exits = [], []
                for branch in arg:
                    params[:] = _copy_params(before)
                    exits.append(run(branch, index, slot) if branch is not None else index)
                    ends.append(params[:])
                for j in range(len(params)):
                    merged = {k: v for k, v in ends[0][j].items() if k != SLOTS and
                              all(k in e[j] and e[j][k] == v for e in ends[1:])} if ends else dict(before[j])
                    # a slot's view is what the branches that change it set (every branch carries the
                    # views from before the try-each); where two of them set one parameter
                    # differently, the device may take either, so it is unknown
                    old = before[j].get(SLOTS, {}) if ends else {}
                    views = {}
                    for e in ends:
                        for n, view in e[j].get(SLOTS, {}).items():
                            if view != old.get(n):
                                views.setdefault(n, []).append(view)
                    slots = dict(old)
                    slots.update({n: {k: v for k, v in vs[0].items() if all(k in w and w[k] == v for w in vs[1:])}
                                  for n, vs in views.items()})
                    if slots:
                        merged[SLOTS] = slots
                    params[j] = merged
                if exits and all(e == exits[0] for e in exits):
                    index = exits[0]
            elif cmd == codes.RUN_SEQUENCE:
                index = run(arg, index, slot, inline=True)
        return index

    for seq in sequences:
        run(seq, [0])
    return params


# every condition, and the directives whose argument is a SUIT_Rep_Policy in the manifest CDDL
_POLICY_CMDS = frozenset(codes.CONDITIONS + (codes.FETCH, codes.COPY, codes.WRITE, codes.SWAP, codes.INVOKE))


def _audit(n_comps, named_sequences, dependencies=()):
    """Problems in the command sequences that a signature does not catch, as a dict of check name to
    a list of reasons. named_sequences is [(name, sequence bytes)] in the order a device runs them.
    dependencies are the indexes suit-dependencies gives dependency manifests
    (draft-ietf-suit-trust-domains), which set-component-index may select besides the components.

    - every command is one of draft-ietf-suit-manifest (an unknown one makes the device abort), every
      sequence holds command and argument pairs, and every command is an integer. A command of a
      SUIT extension draft (update-management, trust-domains) is listed under 'extensions' instead:
      it is valid SUIT, but neither this tool nor esp_suit_ota runs it;
    - the shared sequence checks the vendor and the class identifier, each after its parameter is
      set: without that, any device takes the update. Once is enough: they identify the device, and
      the draft's own multi-component examples (Appendix B, Examples 4 and 5) check them on
      component 0 only;
    - every fetch and every copy into a component is followed by condition-image-match on it before
      its sequence ends: without that, a changed payload is installed. In a try-each, a branch that
      fetches must check in the branch, or the check must follow the try-each.
    - encrypted payloads, draft-ietf-suit-firmware-encryption: encryption-info is never in force
      for a fetch (section 4: decryption happens on copy or write only). A copy that decrypts
      settles the fetch of its source component, and needs no image-match of its own when the
      ciphertext was checked before it (Figure 15) or the cipher is AEAD, whose tag checks it
      (section 7.1.3, and Figure 16: "not required"). Otherwise, with AES-CTR, image-match must
      follow the copy (Figure 14).
    """
    # 'pairs' is the structural part of 'commands': a sequence that is no list of command and
    # argument pairs cannot be shown faithfully, which inspect treats apart from a policy finding
    problems = {'commands': [], 'pairs': [], 'extensions': [], 'identity': [], 'image-match': [], 'encryption': []}
    enc, src = {}, {}                   # encryption-info and source-component in force, per component
    verified = set()                    # components image-matched since they were last written
    checked = {codes.COND_VENDOR: set(), codes.COND_CLASS: set()}
    have = {codes.COND_VENDOR: set(), codes.COND_CLASS: set()}
    digested = set()                    # components with an image-digest in force
    param_of = {codes.COND_VENDOR: codes.P_VENDOR, codes.COND_CLASS: codes.P_CLASS}
    writes = []                         # (component, what) for every fetch, copy, write and swap, in order

    def bad(reason):
        """A sequence that breaks the CDDL: no device runs it, and inspect cannot show it faithfully."""
        problems['commands'].append(reason)
        problems['pairs'].append(reason)

    def components(arg, index):
        if arg is True:
            return list(range(n_comps))
        if isinstance(arg, list) and arg and all(isinstance(x, int) and not isinstance(x, bool) for x in arg):
            chosen = arg
        elif isinstance(arg, int) and not isinstance(arg, bool):
            chosen = [arg]
        else:
            bad(f'set-component-index takes an index, a list of them or true, not {arg!r}')
            return index
        # an index past the components and dependencies selects nothing: a device aborts on it,
        # and checks made under it must not count for a real component
        outside = [x for x in chosen if not 0 <= x < n_comps and x not in dependencies]
        if outside:
            bad(f'set-component-index {outside[0]} names no component (the manifest has {n_comps}' +
                (f', and dependencies at {sorted(dependencies)})' if dependencies else ')'))
            return []                   # nothing selected: what follows counts for no component
        return chosen

    def walk(name, seq_bytes, index, pending, shared, optional=False, in_run=False):
        """pending: {component: 'fetch' or 'copy'} written and not yet checked. Returns it, and the
        component index the sequence ends on: the draft does not restore the index after a nested
        sequence, so the commands after one run with the index it left."""
        seq = loads(seq_bytes)
        if not isinstance(seq, list) or len(seq) % 2 or not seq:
            # SUIT_Command_Sequence is [+ ...]: an empty one breaks the CDDL too
            bad(f'{name}: not a list of command and argument pairs'
                + (f' ({len(seq)} items)' if isinstance(seq, list) else ''))
            return pending, index
        pending = dict(pending)
        soft = False                    # suit-parameter-soft-failure starts false in a run-sequence
        for cmd, arg in zip(seq[::2], seq[1::2]):
            if isinstance(cmd, int) and not isinstance(cmd, bool) and cmd in codes.EXTENSION_CMDS:
                what, draft = codes.EXTENSION_CMDS[cmd]
                problems['extensions'].append(f'{name}: {what} ({cmd}) of {draft}')
                if cmd == codes.COND_DEPENDENCY_INTEGRITY:
                    for j in index:
                        if j in dependencies:    # checks the digest of a fetched dependency manifest only
                            pending.pop(j, None)
                            verified.add(j)
                continue
            if not isinstance(cmd, int) or isinstance(cmd, bool) or cmd not in codes.CMD_NAMES:
                problems['commands'].append(f'{name}: command {cmd!r} is not one of draft-ietf-suit-manifest '
                                            'or a SUIT extension draft; a device aborts on it')
                continue
            if cmd in _POLICY_CMDS and not (isinstance(arg, int) and not isinstance(arg, bool) and 0 <= arg <= 15):
                # SUIT_Rep_Policy is a uint with only bits 0 to 3 defined: a condition with another
                # argument is malformed, and must not count as a check
                problems['commands'].append(f'{name}: {codes.CMD_NAMES[cmd]} takes a reporting policy from 0 to 15, '
                                            f'not {arg!r}')
                continue
            if shared and cmd in (codes.FETCH, codes.COPY, codes.WRITE, codes.SWAP, codes.INVOKE):
                # SUIT_Shared_Commands holds conditions, set-component-index, override, run-sequence
                # and try-each only (section 8.4.6)
                bad(f'{name}: {codes.CMD_NAMES[cmd]} is not a command of the shared sequence')
                continue
            # a run-sequence with soft-failure true halts and carries on after a failed condition
            # (sections 8.4.8.15 and 8.4.10.8): an abort there stops only the run-sequence
            caught = optional or (in_run and soft)
            if cmd == codes.COND_ABORT and not caught:
                # outside a try-each branch, nothing catches the failure: the whole update aborts
                problems['commands'].append(f'{name}: condition-abort on a path that always runs, so a device '
                                            'aborts every time it gets here')
            if cmd == codes.TRY_EACH and not caught and isinstance(arg, list) and arg and \
                    all(isinstance(b, bytes) and _aborts(b) for b in arg):
                problems['commands'].append(f'{name}: every try-each branch runs condition-abort, so the '
                                            'try-each always fails and a device aborts')
            if cmd == codes.SET_INDEX:
                index = components(arg, index)
            elif cmd == codes.OVERRIDE and not isinstance(arg, dict):
                problems['commands'].append(f'{name}: override-parameters takes a map of parameters, not {arg!r}')
            elif cmd == codes.OVERRIDE and not arg:
                bad(f'{name}: override-parameters with no parameter (the CDDL takes one or more)')
            elif cmd == codes.OVERRIDE and _param_problems(arg):
                problems['commands'] += [f'{name}: {p}' for p in _param_problems(arg)]
            elif cmd == codes.OVERRIDE:
                if codes.P_SOFT_FAILURE in arg:
                    soft = arg[codes.P_SOFT_FAILURE] is True
                    if not optional and not in_run:
                        problems['commands'].append(
                            f'{name}: soft-failure set outside a try-each or run-sequence, where a device '
                            'aborts (section 8.4.8.15)')
                for c, p in param_of.items():
                    if p in arg:
                        have[c].update(index)
                for j in index:
                    if codes.P_DIGEST in arg:
                        digested.add(j)
                    if codes.P_ENCRYPTION_INFO in arg:
                        enc[j] = arg[codes.P_ENCRYPTION_INFO]
                    if codes.P_SOURCE in arg:
                        src[j] = arg[codes.P_SOURCE]
            elif cmd in checked and shared and in_run and soft:
                # a run-sequence with soft-failure true halts on a failed condition and the device
                # carries on after it (section 8.4.8.15): such a check stops nothing
                problems['identity'].append(f'{name}: {codes.CMD_NAMES[cmd]} with soft-failure set, so a '
                                            'device carries on when it fails')
            elif cmd in checked and shared:
                for j in index:
                    if j in have[cmd]:
                        checked[cmd].add(j)
            elif cmd == codes.FETCH:
                for j in index:
                    if enc.get(j) is not None:
                        problems['encryption'].append(
                            f'{name}: encryption-info is set for the fetch into component {j}; the encryption '
                            'draft decrypts on copy or write only (section 4), so a device stores the '
                            'ciphertext unchanged')
                    pending[j] = 'fetch'
                    writes.append((j, 'fetch'))
                    verified.discard(j)
            elif cmd == codes.SWAP:
                # section 8.4.10.9: like copy, in both directions, so each side holds content that
                # must be image-matched
                for j in index:
                    s = src.get(j)
                    if isinstance(s, bool) or not isinstance(s, int) or not (0 <= s < n_comps or s in dependencies):
                        problems['commands'].append(f'{name}: swap of component {j} with source-component '
                                                    f'{s!r}, which names no component')
                        s = None
                    for c in (j, s):
                        if c is not None:
                            pending[c] = 'swap'
                            writes.append((c, 'swap'))
                            verified.discard(c)
            elif cmd == codes.INVOKE:
                for j in index:
                    if j in pending:
                        problems['image-match'].append(f'{name}: invoke of component {j} before the '
                                                       f'{pending[j]} into it is image-matched')
            elif cmd == codes.COPY:
                for j in index:
                    s = src.get(j)
                    if isinstance(s, bool) or not isinstance(s, int) or not (0 <= s < n_comps or s in dependencies):
                        problems['commands'].append(f'{name}: copy into component {j} with source-component '
                                                    f'{s!r}, which names no component')
                    writes.append((j, 'copy'))
                    verified.discard(j)
                    if enc.get(j) is None:
                        pending[j] = 'copy'
                        continue
                    # a decrypting copy: its source holds the ciphertext
                    s = src.get(j)
                    if pending.get(s) == 'fetch':
                        pending.pop(s)           # the check after decryption covers that fetch (Figure 14)
                        checked_before = False
                    else:
                        # Figure 15 only when the ciphertext was image-matched: a source nothing
                        # checked (never fetched here, say) is no better than an unchecked fetch
                        checked_before = s in verified
                    if checked_before or _aead(enc[j]):
                        pending.pop(j, None)     # checked before decryption, or an AEAD tag
                    else:
                        pending[j] = 'decrypting copy'
            elif cmd == codes.WRITE:
                # content from the manifest; with encryption-info it is decrypted as it is written
                # (encryption draft section 4), and an AEAD tag checks that plaintext
                for j in index:
                    verified.discard(j)
                    writes.append((j, 'write'))
                    if enc.get(j) is not None and _aead(enc[j]):
                        pending.pop(j, None)
                    else:
                        pending[j] = 'write' if enc.get(j) is None else 'decrypting write'
            elif cmd == codes.COND_IMAGE_MATCH:
                # with no image-digest in force there is nothing to match: a size alone does not
                # check the bytes, so it neither settles a write nor counts as a check of the source.
                # Under soft-failure in a run-sequence a mismatch does not stop the update: no check.
                if in_run and soft:
                    continue
                for j in index:
                    if j in digested:
                        pending.pop(j, None)
                        verified.add(j)
            elif cmd == codes.TRY_EACH:
                if not (isinstance(arg, list) and len(arg) >= 2 and all(isinstance(b, bytes) for b in arg[:-1])
                        and (isinstance(arg[-1], bytes) or arg[-1] is None)):
                    # section 8.4.10.2: [2* bstr .cbor SUIT_Command_Sequence, ?nil]
                    bad(f'{name}: try-each takes two or more sequences, and at most one nil, last')
                    continue
                # Any branch may be the one that runs: a branch whose condition fails gives way to the
                # next, and a null branch always succeeds. So an identity check counts only when
                # every branch makes it, while a write left unchecked on any branch stays pending.
                after, exits = {}, []
                before = {cond: set(done) for cond, done in checked.items()}
                have_before = {cond: set(h) for cond, h in have.items()}
                have_common = None
                # parameters are per branch too: what one branch sets is not in force on another
                enc_before, src_before, digested_before = dict(enc), dict(src), set(digested)
                ends = []
                verified_before, verified_after = set(verified), None
                common = None
                # a branch's writes are not undone when a later condition of it fails: the next branch
                # runs with that content in place, so it starts with every earlier branch's writes
                # pending (section 8.4.10.2), unless it writes and checks them again
                # A branch guarded by a slot (override component-slot n, then condition-component-slot)
                # never runs after one guarded by another slot that got far enough to write: that
                # slot was the one in force, so its guard fails.
                carried = []                # (slot guard or None, {component: what})
                for n, b in enumerate(arg):
                    mark = len(writes)
                    guard = _slot_guard(b)
                    carry = {}
                    for g, w in carried:
                        if g is None or guard is None or g == guard:
                            carry.update(w)
                    for cond in checked:
                        checked[cond] = set(before[cond])
                        have[cond] = set(have_before[cond])
                    enc.clear()
                    enc.update(enc_before)
                    src.clear()
                    src.update(src_before)
                    digested.clear()
                    digested.update(digested_before)
                    verified.clear()
                    verified.update(verified_before)
                    if b is None:
                        after.update(pending)
                        after.update(carry)
                        exits.append(index)
                    elif isinstance(b, bytes):
                        left, end = walk(f'{name} try-each branch {n}', b, index, {**pending, **carry}, shared, True)
                        after.update(left)
                        exits.append(end)
                    else:
                        problems['commands'].append(f'{name}: try-each branch {n} is not a sequence')
                    ends.append((dict(enc), dict(src), set(digested)))
                    # a parameter set on one branch only is not in force after the try-each
                    have_common = {c: set(have[c]) for c in have} if have_common is None else \
                        {c: have_common[c] & have[c] for c in have}
                    added = {cond: checked[cond] - before[cond] for cond in checked}
                    common = added if common is None else {cond: common[cond] & added[cond] for cond in checked}
                    verified_after = set(verified) if verified_after is None else verified_after & verified
                    carried.append((guard, dict(writes[mark:])))
                for cond in checked:
                    checked[cond] = before[cond] | common[cond]
                    have[cond] = have_common[cond]
                # afterwards, what every branch leaves the same; a value that depends on the branch
                # is unknown, so it gives no credit
                for state, cur in ((0, enc), (1, src)):
                    cur.clear()
                    keys_ = set.intersection(*(set(e[state]) for e in ends)) if ends else set()
                    cur.update({k: ends[0][state][k] for k in keys_
                                if all(e[state][k] == ends[0][state][k] for e in ends)})
                digested.clear()
                digested.update(set.intersection(*(e[2] for e in ends)) if ends else set())
                verified.clear()
                verified.update(verified_after)       # image-matched on every path
                pending = after
                if any(e != exits[0] for e in exits):
                    # which branch ran decides the index for every command after the try-each
                    problems['commands'].append(f'{name}: the try-each branches end on different component '
                                                f'indexes ({", ".join(str(e) for e in exits)}), so the commands '
                                                'after it cannot be checked against one component')
                elif exits:
                    index = exits[0]
            elif cmd == codes.RUN_SEQUENCE:
                if isinstance(arg, bytes):
                    pending, index = walk(f'{name} run-sequence', arg, index, pending, shared, optional, True)
                else:
                    problems['commands'].append(f'{name}: run-sequence takes a sequence')
        return pending, index

    no_shared = not any(name == 'shared-sequence' for name, _ in named_sequences)
    if no_shared:
        problems['identity'].append('the manifest has no shared sequence (it is optional in the CDDL), so '
                                    'nothing checks the vendor and class identifiers and any device would '
                                    'take this update')
    carried = {}
    for name, seq_bytes in named_sequences:
        first = loads(seq_bytes)
        if n_comps > 1 and isinstance(first, list) and first and first[0] != codes.SET_INDEX:
            # section 6.3: with more than one component, each command sequence begins with it
            problems['commands'].append(f'{name}: the manifest has {n_comps} components, so the sequence must '
                                        'begin with set-component-index')
        # install follows payload-fetch on the device, so a fetch payload-fetch leaves unchecked may
        # be settled in install: the image-match after its decrypting copy (encryption draft
        # Figure 14). It is reported only if install leaves it unchecked too.
        start = carried if name == 'install' else {}
        left, _ = walk(name, seq_bytes, [0], start, name == 'shared-sequence')
        if name == 'payload-fetch' and any(n == 'install' for n, _ in named_sequences):
            carried = left
            continue
        for j, what in sorted(left.items()):
            problems['image-match'].append(f'{name}: the {what} into component {j} is not followed by '
                                           'condition-image-match')
    for cond, label in ((codes.COND_VENDOR, 'vendor'), (codes.COND_CLASS, 'class')):
        if not checked[cond] and not no_shared:
            problems['identity'].append(f'the shared sequence never checks a {label} identifier '
                                        f'(condition-{label}-identifier after the {label}-id parameter is set), '
                                        'so any device would take this update')
    return problems


def _slot_guard(seq_bytes):
    """The slot a try-each branch requires before anything else, when it begins with
    override-parameters {component-slot: n} and condition-component-slot; otherwise None."""
    try:
        seq = loads(seq_bytes) if isinstance(seq_bytes, bytes) else None
    except (DecodeError, ValueError):
        return None
    if isinstance(seq, list) and len(seq) >= 4 and seq[0] == codes.OVERRIDE and isinstance(seq[1], dict) \
            and codes.P_SLOT in seq[1] and seq[2] == codes.COND_SLOT:
        slot = seq[1][codes.P_SLOT]
        return slot if isinstance(slot, int) and not isinstance(slot, bool) else None
    return None


def _aborts(seq_bytes, depth=0):
    """True when the sequence always fails: it reaches condition-abort, at its own level or in a
    run-sequence (soft-failure false) or a try-each every branch of which always fails."""
    try:
        seq = loads(seq_bytes)
    except (DecodeError, ValueError):
        return False
    if not isinstance(seq, list) or depth > 64:
        return False
    soft = False
    for cmd, arg in zip(seq[::2], seq[1::2]):
        if cmd == codes.OVERRIDE and isinstance(arg, dict) and codes.P_SOFT_FAILURE in arg:
            soft = arg[codes.P_SOFT_FAILURE] is True
        if cmd == codes.COND_ABORT:
            return True
        if cmd == codes.RUN_SEQUENCE and isinstance(arg, bytes) and _aborts(arg, depth + 1) and not soft:
            return True
        if cmd == codes.TRY_EACH and isinstance(arg, list) and arg and \
                all(isinstance(b, bytes) and _aborts(b, depth + 1) for b in arg):
            return True
    return False


def _uint(v):
    return isinstance(v, int) and not isinstance(v, bool) and v >= 0


def _bstr16(v):
    return isinstance(v, bytes) and len(v) == 16


def _digest(v):
    try:
        d = loads(v) if isinstance(v, bytes) else None
    except (DecodeError, ValueError):
        return False
    return isinstance(d, list) and len(d) == 2 and isinstance(d[0], int) and not isinstance(d[0], bool) \
        and isinstance(d[1], bytes)


def _pen_in_range(v):
    """A well-formed cbor-pen whose number fits the device's uint32_t."""
    n = ids.pen_number(v)
    return n is not None and n <= ids.MAX_PEN


# draft-ietf-suit-manifest section 8.4.8 and the encryption draft: the type each parameter takes.
# A parameter this tool does not know is left alone (an extension may define it).
_PARAM_TYPES = {
    codes.P_VENDOR: (f'a 16-byte UUID or a tagged enterprise number (one non-empty RFC 9090 arc, '
                     f'at most {ids.MAX_PEN}, the uint32_t the device keeps)',
                     lambda v: _bstr16(v) or _pen_in_range(v)),
    codes.P_CLASS: ('a 16-byte UUID', _bstr16),
    codes.P_DEVICE: ('a 16-byte UUID', _bstr16),
    codes.P_DIGEST: ('a bstr holding a SUIT_Digest [algorithm, bytes]', _digest),
    codes.P_SLOT: ('a uint', _uint),
    codes.P_SIZE: ('a uint', _uint),
    codes.P_SOURCE: ('a uint', _uint),
    codes.P_STRICT_ORDER: ('a bool', lambda v: isinstance(v, bool)),
    codes.P_SOFT_FAILURE: ('a bool', lambda v: isinstance(v, bool)),
    codes.P_URI: ('a tstr', lambda v: isinstance(v, str)),
    codes.P_CONTENT: ('a bstr', lambda v: isinstance(v, bytes)),
    codes.P_INVOKE_ARGS: ('a bstr', lambda v: isinstance(v, bytes)),
    codes.P_FETCH_ARGS: ('a bstr', lambda v: isinstance(v, bytes)),
    codes.P_ENCRYPTION_INFO: ('a bstr', lambda v: isinstance(v, bytes)),
}


def _param_problems(params):
    """Why the map given to override-parameters breaks the manifest CDDL: every key is an int, and
    each known parameter has its type. A device refuses such a manifest, so verify must not pass it."""
    out = []
    for k, v in params.items():
        if not isinstance(k, int) or isinstance(k, bool):
            out.append(f'parameter key {k!r} is not an int')
        elif k in _PARAM_TYPES and not _PARAM_TYPES[k][1](v):
            out.append(f'{codes.PARAM_NAMES.get(k, k)} is {v!r}, not {_PARAM_TYPES[k][0]}')
    return out


def _aead(info):
    """True when the SUIT_Encryption_Info info encrypts with an AEAD cipher (AES-GCM,
    ChaCha20/Poly1305), whose tag checks the payload as it is decrypted."""
    try:
        return content_alg(info) in codes.AEAD_ALGS
    except (EncryptError, DecodeError, ValueError, TypeError, KeyError, IndexError, AttributeError):
        return False


def _sequence_encoding(name, data, bad):
    """Check a command sequence and every bstr .cbor inside it: try-each, run-sequence, image digests."""
    if not is_deterministic(data):
        bad.append(name)
        return
    seq = loads(data)
    if not isinstance(seq, list):
        bad.append(name)
        return
    for i in range(0, len(seq) - 1, 2):
        cmd, arg = seq[i], seq[i + 1]
        if cmd == codes.TRY_EACH and isinstance(arg, list):
            for n, b in enumerate(arg):
                if isinstance(b, bytes):
                    _sequence_encoding(f'{name} try-each branch {n}', b, bad)
        elif cmd == codes.RUN_SEQUENCE and isinstance(arg, bytes):
            _sequence_encoding(f'{name} run-sequence', arg, bad)
        elif cmd == codes.OVERRIDE and isinstance(arg, dict) and isinstance(arg.get(codes.P_DIGEST), bytes):
            if not is_deterministic(arg[codes.P_DIGEST]):
                bad.append(f'{name} image-digest')


def _profile(r, blocks):
    """Name the draft-ietf-suit-mti profile the authentication blocks and encrypted payloads fit."""
    from .release import profile_of, profile_text      # release imports verify's siblings, not verify
    try:
        algs = {cose.block_alg(loads(b)) for b in blocks}
        encs = [describe(c['encryption_info']) for c in r.components if c['encryption_info'] is not None]
    except (EncryptError, DecodeError, ValueError):
        return
    # every profile digests with SHA-256: any other algorithm anywhere in the manifest leaves none
    others = sorted(r.digest_algs - {codes.SHA256}, key=str)
    digest_alg = others[0] if others else codes.SHA256
    r.profile = profile_of(algs, encs, digest_alg)
    r.profile_text = profile_text(algs, encs, digest_alg)


def verify(env_bytes, public_keys=(), payloads=None, vendor=None, class_id=None, recipient_private=None,
           mac_keys=(), skip_signature=False):
    """Report on env_bytes. payloads maps a URI to the bytes the device will fetch from it.

    public_keys check COSE_Sign1 blocks; mac_keys, the HMAC secrets, check COSE_Mac0 blocks. They
    are kept apart so that a public key is never tried as an HMAC secret. With neither, the
    signature check fails, so .ok always means a trusted key verified the envelope, unless
    skip_signature asks for everything else alone (the check is then left unchecked).

    Never raises on a malformed envelope: whatever cannot be decoded is a failed check.
    """
    r = Report()
    try:
        _verify(r, env_bytes, public_keys, payloads, vendor, class_id, recipient_private, mac_keys, skip_signature)
    except (DecodeError, ValueError, TypeError, KeyError, IndexError, AttributeError) as e:
        r.add('structure', False, f'malformed: {e}')
    except RecursionError:
        # sequences nest inside bstrs, so each CBOR item stays shallow while the walk goes deep
        r.add('structure', False, 'malformed: command sequences nested too deeply')
    return r


def _verify(r, env_bytes, public_keys, payloads, vendor, class_id, recipient_private=None, mac_keys=(),
            skip_signature=False):
    top = loads(env_bytes)
    tagged = isinstance(top, Tag) and top.tag == codes.ENVELOPE_TAG
    r.add('envelope tag 107', tagged, '' if tagged else 'a SUIT envelope is #6.107(map)')
    env = top.value if isinstance(top, Tag) else top
    if not isinstance(env, dict):
        r.add('envelope is a map', False)
        return
    if not r.add('deterministic CBOR', is_deterministic(env_bytes),
                 'RFC 8949 4.2.1: shortest heads, definite lengths, sorted keys, no duplicates'):
        return
    missing = [k for k in (codes.ENV_AUTH, codes.ENV_MANIFEST) if k not in env]
    if not r.add('authentication wrapper and manifest present', not missing,
                 f'missing {missing}' if missing else ''):
        return

    # authentication
    auth = loads(env[codes.ENV_AUTH])
    if not (isinstance(auth, list) and len(auth) >= 2 and all(isinstance(b, bytes) for b in auth)):
        r.add('authentication wrapper', False, 'needs a digest and at least one COSE_Sign1 or COSE_Mac0')
        return
    d = loads(auth[0])
    alg = d[0] if isinstance(d, list) and len(d) == 2 else None
    r.digest_algs.add(alg if isinstance(alg, int) else None)
    r.add('manifest digest', _digest_matches(d, dumps(env[codes.ENV_MANIFEST])),
          f'{_alg_name(alg)} over the bstr-wrapped manifest')
    if public_keys or mac_keys:
        good = []
        for n, b in enumerate(auth[1:]):
            try:
                k = cose.verify_block(loads(b), auth[0], public_keys, mac_keys)
                good.append(f'block {n} with key {k}')
            except (cose.CoseError, DecodeError, ValueError) as e:
                r.add(f'signature block {n}', None, str(e))
        r.add('signature', bool(good), ', '.join(good) if good else 'no block verifies with a given key')
    else:
        r.add('signature', None if skip_signature else False,
              'no key given' + ('' if skip_signature else ': nothing shows who made this envelope'))
    # with or without a key, each block must be well formed: --skip-signature skips the cryptography
    bad_blocks = []
    for n, b in enumerate(auth[1:]):
        try:
            cose.check_block(loads(b))
        except (cose.CoseError, DecodeError, ValueError) as e:
            bad_blocks.append(f'block {n}: {e}')
    r.add('authentication blocks', not bad_blocks, '; '.join(bad_blocks))

    # manifest
    manifest = loads(env[codes.ENV_MANIFEST])
    nested = [('manifest', env[codes.ENV_MANIFEST]), ('authentication wrapper', env[codes.ENV_AUTH]),
              ('digest', auth[0])] + [(f'signature block {n}', b) for n, b in enumerate(auth[1:])]
    nested += [('common', manifest.get(codes.MAN_COMMON))]
    members = (codes.MAN_VALIDATE, codes.MAN_LOAD, codes.MAN_INVOKE, codes.MAN_PAYLOAD_FETCH, codes.MAN_INSTALL,
               codes.MAN_TEXT)
    nested += [(codes.MAN_NAMES[k], manifest[k]) for k in members if isinstance(manifest.get(k), bytes)]
    bad = [n for n, v in nested if v is not None and not is_deterministic(v)]
    if 'common' not in bad and isinstance(manifest.get(codes.MAN_COMMON), bytes):
        shared = loads(manifest[codes.MAN_COMMON]).get(codes.COMMON_SHARED)
        if isinstance(shared, bytes):
            _sequence_encoding('shared-sequence', shared, bad)
    for k in (codes.MAN_VALIDATE, codes.MAN_LOAD, codes.MAN_INVOKE, codes.MAN_PAYLOAD_FETCH, codes.MAN_INSTALL):
        seq_bytes = manifest.get(k) if isinstance(manifest.get(k), bytes) else (
            env.get(k) if isinstance(manifest.get(k), list) and isinstance(env.get(k), bytes) else None)
        if seq_bytes is not None and codes.MAN_NAMES[k] not in bad:
            _sequence_encoding(codes.MAN_NAMES[k], seq_bytes, bad)
    r.add('deterministic CBOR inside the members', not bad, ', '.join(bad))
    version = manifest.get(codes.MAN_VERSION)
    r.add('manifest version 1', isinstance(version, int) and not isinstance(version, bool) and version == 1)
    seq = manifest.get(codes.MAN_SEQUENCE)
    # a uint64: CBOR true is not one, though Python takes a bool for an int
    seq_ok = isinstance(seq, int) and not isinstance(seq, bool) and 0 <= seq < 2 ** 64
    r.sequence_number = seq if seq_ok else None
    r.add('sequence number', seq_ok, str(seq))
    ref = manifest.get(codes.MAN_REFERENCE_URI)
    if ref is not None and not isinstance(ref, str):
        r.add('reference URI', False, f'reference-uri {ref!r} is not a text string (tstr in the manifest CDDL)')

    # severed members: declared by digest in the manifest, carried in the envelope
    for k in codes.SEVERABLE:
        in_man, in_env = manifest.get(k), env.get(k)
        name = codes.ENV_NAMES[k]
        if isinstance(in_man, list):
            if in_env is None:
                r.add(f'severed {name}', False, 'the manifest holds its digest but the envelope does not carry it')
            else:
                r.digest_algs.add(in_man[0] if len(in_man) == 2 and isinstance(in_man[0], int) else None)
                r.add(f'severed {name}', isinstance(in_env, bytes) and
                      _digest_matches(in_man, dumps(in_env)) and is_deterministic(in_env),
                      'digest of the bstr-wrapped section')
        elif in_env is not None:
            r.add(f'severed {name}', False, 'the envelope carries it but the manifest did not sever it')
    # envelope keys are ints (members) or text strings (integrated payloads); CBOR true is no int
    odd = [k for k in env if isinstance(k, bool) or not isinstance(k, (int, str))]
    if odd:
        r.add('envelope keys', False, f'{odd[0]!r} is neither a member number nor an integrated payload URI')
        return
    extra = [k for k in env if isinstance(k, int) and k not in (codes.ENV_AUTH, codes.ENV_MANIFEST) + codes.SEVERABLE]
    if extra:
        r.add('envelope extensions', None, f'unknown members {extra} will be skipped by the device')

    # components: identity and payloads
    # a member that is present is an inline bstr, or a severed digest for a severable one: any
    # other value is not the optional member left out, it breaks the manifest CDDL
    wrong = [codes.MAN_NAMES.get(k, k) for k in (codes.MAN_PAYLOAD_FETCH, codes.MAN_INSTALL, codes.MAN_VALIDATE,
                                                 codes.MAN_LOAD, codes.MAN_INVOKE, codes.MAN_TEXT)
             if k in manifest and not isinstance(manifest[k], bytes)
             and not (k in codes.SEVERABLE and isinstance(manifest[k], list))]
    if wrong:
        r.add('manifest members', False, f'{", ".join(wrong)}: neither a byte string nor a severed digest')
        return

    def sequence(k, severable):
        """A manifest sequence, inline or severed into the envelope, or None."""
        v = manifest.get(k)
        if isinstance(v, bytes):
            return v
        return env.get(k) if severable and isinstance(v, list) and isinstance(env.get(k), bytes) else None

    try:
        common = loads(manifest[codes.MAN_COMMON])
        comps = common.get(codes.COMMON_COMPONENTS, [])
        # SUIT_Components is a non-empty array of identifiers, each a non-empty array of bstrs
        if not (isinstance(comps, list) and comps and all(isinstance(c, list) and c and
                                                          all(isinstance(x, bytes) for x in c) for c in comps)):
            r.add('components', False, 'suit-components is a non-empty array of component identifiers, each a '
                  f'non-empty array of byte strings, not {comps!r}'[:300])
            return
        # the shared sequence is optional in the CDDL (the encryption draft's section 9 examples
        # have none); _audit reports that nothing then checks the device identity
        run_order = [('shared-sequence', common.get(codes.COMMON_SHARED))]
        run_order += [(codes.MAN_NAMES[k], sequence(k, k in codes.SEVERABLE))
                      for k in (codes.MAN_PAYLOAD_FETCH, codes.MAN_INSTALL, codes.MAN_VALIDATE, codes.MAN_LOAD,
                                codes.MAN_INVOKE)]
        run_order = [(n, b) for n, b in run_order if b is not None]
        deps = common.get(codes.COMMON_DEPENDENCIES)
        # suit-dependencies maps component indexes (uint) to their metadata, the trust domains
        # draft; a dependency may take an index past suit-components (encryption draft 9.4 uses
        # 1 with one component), but a negative or boolean key is no index at all, and would let
        # the audit take a set-component-index to it as a real component
        if deps is not None and not (isinstance(deps, dict) and deps and all(
                isinstance(k, int) and not isinstance(k, bool) and 0 <= k < len(comps) + len(deps) for k in deps)):
            r.add('dependencies', False, 'suit-dependencies is a non-empty map keyed by component indexes, '
                  f'uints below the number of components and dependencies, not {deps!r}'[:300])
            return
        problems = _audit(len(comps), run_order, set(deps or ()))
        if problems['pairs']:
            r.add('command structure', False, '; '.join(problems['pairs']))
        r.add('commands of draft-ietf-suit-manifest only', not problems['commands'], '; '.join(problems['commands']))
        if problems['extensions']:
            r.add('extension commands', None, 'not checked, and not run by esp_suit_ota: ' +
                  '; '.join(problems['extensions']))
        r.add('vendor and class identifiers checked', not problems['identity'],
              '; '.join(problems['identity']))
        r.add('image-match after every fetch and copy', not problems['image-match'],
              '; '.join(problems['image-match']))
        r.add('decryption on copy or write only', not problems['encryption'], '; '.join(problems['encryption']))
        # what the device fetches: payload-fetch, then install (Appendix B Example 4 fetches in the first)
        events = []
        # load sets parameters too (Appendix B Example 4 gives component 3 its digest and size there)
        params = _params(comps, [b for n, b in run_order
                                 if n in ('shared-sequence', 'payload-fetch', 'install', 'validate', 'load',
                                          'invoke')], events)
    except (DecodeError, ValueError, TypeError, KeyError, IndexError) as e:
        r.add('command sequences', False, f'cannot follow them: {e}')
        return
    in_force = [e['params'] for e in events]
    for base in params:
        in_force += [base] + list(base.get(SLOTS, {}).values())
    bad_uri = [p[codes.P_URI] for p in in_force if not isinstance(p.get(codes.P_URI, ''), str)]
    if bad_uri:
        r.add('URIs are text', False, f'uri {bad_uri[0]!r} is not a text string (tstr in the manifest CDDL)')
        return
    dependencies = isinstance(common, dict) and codes.COMMON_DEPENDENCIES in common
    # a component that a decrypting copy reads from holds ciphertext on its way to another one
    sources = {e['params'].get(codes.P_SOURCE) for e in events
               if e['cmd'] == 'copy' and e['params'].get(codes.P_ENCRYPTION_INFO) is not None}
    index = []                          # the manifest component of each entry of r.components
    for j, (cid, base) in enumerate(zip(comps, params)):
        for slot, p in (sorted(base[SLOTS].items(), key=str) if SLOTS in base else [(None, base)]):
            p = {**{k: v for k, v in base.items() if k != SLOTS}, **p}
            dg = loads(p[codes.P_DIGEST]) if isinstance(p.get(codes.P_DIGEST), bytes) else None
            if dg:
                r.digest_algs.add(dg[0] if isinstance(dg[0], int) else None)
            r.components.append({'id': [x.decode(errors='replace') for x in cid], 'uri': p.get(codes.P_URI),
                                 'size': p.get(codes.P_SIZE), 'digest': dg[1].hex() if dg else None,
                                 'digest_alg': dg[0] if dg else None,
                                 'encryption_info': p.get(codes.P_ENCRYPTION_INFO),
                                 **({'slot': slot} if slot is not None else {}),
                                 **({'staging': True} if j in sources else {})})
            index.append(j)
    # every encryption-info the sequences set, checked with no key: a device refuses a malformed
    # one (an unknown crit header, say) before it decrypts anything
    infos = {}
    overrides = []                      # every override-parameters map, on every branch and slot

    def scan(name, seq_bytes):
        seq = loads(seq_bytes)          # the audit above has decoded every sequence already
        if not isinstance(seq, list):
            return
        for cmd, arg in zip(seq[::2], seq[1::2]):
            if cmd == codes.OVERRIDE and isinstance(arg, dict):
                overrides.append(arg)
            if cmd == codes.OVERRIDE and isinstance(arg, dict) and codes.P_ENCRYPTION_INFO in arg:
                info = arg[codes.P_ENCRYPTION_INFO]
                infos.setdefault(info if isinstance(info, bytes) else repr(info), (name, info))
            elif cmd == codes.TRY_EACH and isinstance(arg, list):
                for n, branch in enumerate(arg):
                    if isinstance(branch, bytes):
                        scan(f'{name} try-each branch {n}', branch)
            elif cmd == codes.RUN_SEQUENCE and isinstance(arg, bytes):
                scan(f'{name} run-sequence', arg)

    for name, seq_bytes in run_order:
        scan(name, seq_bytes)
    malformed_info, bad_info = [], []
    for name, info in infos.values():
        if not isinstance(info, bytes):
            malformed_info.append(f'{name}: encryption info is not a byte string')
            continue
        # a malformed one is a broken structure (inspect refuses it); a well-formed one with an
        # algorithm this tool does not support can still be inspected
        try:
            parse_info(info, structure_only=True)
        except EncryptError as e:
            malformed_info.append(f'{name}: {e}')
            continue
        try:
            parse_info(info)
        except EncryptError as e:
            bad_info.append(f'{name}: {e}')
    if malformed_info:
        r.add('encryption info structure', False, '; '.join(malformed_info))
    elif infos:
        r.add('encryption info', not bad_info, '; '.join(bad_info))
    # every image-digest names a digest algorithm of the manifest and has its length, whether or
    # not its payload is given here to check
    bad_digest = []
    for o in overrides:
        if isinstance(o.get(codes.P_DIGEST), bytes):
            dg = loads(o[codes.P_DIGEST])
            alg = dg[0] if isinstance(dg, list) and len(dg) == 2 else None
            if isinstance(alg, bool) or alg not in codes.DIGEST_BYTES:
                bad_digest.append(f'algorithm {alg!r} is not {", ".join(codes.DIGEST_ALGS)}')
            elif not isinstance(dg[1], bytes) or len(dg[1]) != codes.DIGEST_BYTES[alg]:
                bad_digest.append(f'a {_alg_name(alg)} digest of {len(dg[1]) if isinstance(dg[1], bytes) else "no"} '
                                  f'bytes, not {codes.DIGEST_BYTES[alg]}')
    if bad_digest:
        r.add('image digests', False, '; '.join(dict.fromkeys(bad_digest)))
    # a staging component fetched into several times keeps only the last digest in its parameters,
    # so every fetch, copy and write counts for the profile
    for e in events:
        dg = loads(e['params'][codes.P_DIGEST]) if isinstance(e['params'].get(codes.P_DIGEST), bytes) else None
        if isinstance(dg, list) and dg:
            r.digest_algs.add(dg[0] if isinstance(dg[0], int) and not isinstance(dg[0], bool) else None)
    _profile(r, auth[1:])

    def identity(name, key, want, describe):
        """want against every value the manifest sets for key, on every try-each branch and slot:
        any branch may be the one that runs. The draft's multi-component examples set vendor and
        class on one component only, so a component without it is not a mismatch."""
        got = [o[key] for o in overrides if key in o]
        if not got:
            r.add(name, False, f'the manifest sets no {name}')
            return
        mismatched = [g for g in got if g != want]     # a list: a null in the manifest is a mismatch too
        if not mismatched:
            r.add(name, True, describe(want))
            return
        wrong = mismatched[0]
        kind = ''
        if key == codes.P_VENDOR and isinstance(wrong, Tag) != isinstance(want, Tag):
            kind = (' (the manifest names its vendor by an enterprise number: check it with --pen)'
                    if isinstance(wrong, Tag) else
                    ' (the manifest names its vendor by a UUID: check it with --vendor)')
        r.add(name, False, f'the manifest has {describe(wrong)}, expected {describe(want)}{kind}')

    if vendor is not None:
        identity('vendor identifier', codes.P_VENDOR, vendor, describe_vendor)
    if class_id is not None:
        identity('class identifier', codes.P_CLASS, class_id, describe_vendor)

    def check_payload(label, data, comp):
        """A payload whose URI no fetch uses, against the digest and size of the component that
        names it. An encrypted payload is always fetched, then copied, so it is checked through
        its fetch (check_fetched) and never here."""
        alg = comp['digest_alg']
        got = _hash_hex(alg, data)
        # image-size is optional: the digest alone is the check when it is left out
        ok = comp['size'] in (None, len(data)) and got is not None and comp['digest'] == got
        r.add(label, ok, f'{len(data)} bytes' if ok else
              f'{len(data)} bytes {_alg_name(alg)} {str(got)[:16]}..., '
              f'manifest says {comp["size"]} bytes {str(comp["digest"])[:16]}...')

    def place(j, slot):
        return f'component {j + 1}' + (f', slot {slot}' if slot is not None else '')

    no_uri = [e for e in events if e['cmd'] == 'fetch' and e['params'].get(codes.P_URI) is None]
    if no_uri:
        # directive-fetch takes its resource from the uri parameter (section 8.4.10.4): with none
        # in force the device has nothing to fetch, and an image-match after it proves nothing
        r.add('every fetch has a URI', False, 'no uri is in force at the fetch into ' +
              ', '.join(dict.fromkeys(place(e['comp'], e['slot']) for e in no_uri)))
    fetches = [e for e in events if e['cmd'] == 'fetch' and e['params'].get(codes.P_URI) is not None]
    # each decrypting copy belongs to the latest fetch into its source component before it
    decrypts = {}
    for c in events:
        src = c['params'].get(codes.P_SOURCE)
        if c['cmd'] != 'copy' or c['params'].get(codes.P_ENCRYPTION_INFO) is None or src is None:
            continue
        before = [f for f in fetches if f['comp'] == src and f['order'] < c['order']]
        if before:
            decrypts.setdefault(before[-1]['order'], []).append(c)
    r.fetches = list(dict.fromkeys(f['params'][codes.P_URI] for f in fetches))

    def expect(p):
        """(size, digest algorithm, hex digest) in force in the parameters p."""
        dg = loads(p[codes.P_DIGEST]) if isinstance(p.get(codes.P_DIGEST), bytes) else None
        if not (isinstance(dg, list) and len(dg) == 2):
            return p.get(codes.P_SIZE), None, None
        return p.get(codes.P_SIZE), dg[0], dg[1].hex()

    def check_fetched(label, data, fetch):
        """The fetched bytes against the digest and size in force at the fetch, then, for every copy
        that decrypts them, the plaintext against the digest and size of the copy's component."""
        p = fetch['params']
        if p.get(codes.P_ENCRYPTION_INFO) is not None:
            r.add(label, None, 'not checked: encryption-info is set for its fetch (see "decryption on copy '
                               'or write only")')
            return
        size, alg, digest = expect(p)
        copies = decrypts.get(fetch['order'], [])
        if not copies or digest is not None:
            got = _hash_hex(alg if alg is not None else codes.SHA256, data)
            # image-size is optional (Appendix B Example 4 fetches with a digest alone)
            ok = (size is None or size == len(data)) and got is not None and digest == got
            name = _alg_name(alg if alg is not None else codes.SHA256)
            said = (f'{size} bytes ' if size is not None else '') + f'{name} {str(digest)[:16]}...'
            r.add(label, ok, f'{len(data)} bytes' + (' fetched, encrypted' if copies else '') if ok else
                  f'{len(data)} bytes {name} {str(got)[:16]}..., manifest says {said}')
            if not ok:
                return
        elif size is not None and size != len(data):
            r.add(label, False, f'{len(data)} bytes fetched, the manifest says {size}')
            return
        for c in copies:
            name = f'{label} decrypted'
            if recipient_private is None:
                r.add(name, None, 'pass --recipient-key to check the plaintext digest')
                continue
            try:
                plain = decrypt_payload(data, c['params'][codes.P_ENCRYPTION_INFO], recipient_private)
            except EncryptError as e:
                r.add(name, False, str(e))
                continue
            size, alg, digest = expect(c['params'])
            got = _hash_hex(alg, plain)
            ok = size in (None, len(plain)) and got is not None and digest == got
            r.add(name, ok, f'{len(plain)} bytes after decryption' if ok else
                  f'decrypts to {len(plain)} bytes {_alg_name(alg)} {str(got)[:16]}..., manifest says {size} bytes '
                  f'{str(digest)[:16]}...')

    def fetched_by(f):
        """Who a fetch is for, as people count components (from 1): a fetch into the staging
        component is for the component its decrypting copy writes."""
        copies = decrypts.get(f['order'], [])
        return ', '.join(dict.fromkeys(place(c['comp'], c['slot']) for c in copies)) if copies \
            else place(f['comp'], f['slot'])

    def check(label, uri, data):
        """data against every fetch, or else every component, that uses uri: one URI may serve
        several components, and each must expect these bytes. When it does, each result names its
        component, so a mismatch says which one."""
        matching = [f for f in fetches if f['params'][codes.P_URI] == uri]
        if matching:
            for f in matching:
                check_fetched(f'{label} ({fetched_by(f)})' if len(matching) > 1 else label, data, f)
            return
        comps_ = [(j, c) for j, c in enumerate(r.components) if c['uri'] == uri]
        if not comps_ and dependencies:
            r.add(label, None, 'not checked: no component has this URI, and the manifest has dependencies '
                               f'({codes.TRUST_DOMAINS}), which may use it')
            return
        if not comps_:
            r.add(label, False, 'no component has this URI' +
                  (', the device would ignore it' if label.startswith('integrated') else ''))
        for j, c in comps_:
            check_payload(f'{label} ({place(index[j], c.get("slot"))})' if len(comps_) > 1 else label, data, c)

    for key, data in env.items():
        if isinstance(key, str):
            if not isinstance(data, bytes):
                # SUIT_Integrated_Payload is a bstr: an array of numbers would hash like one
                r.add(f'integrated "{key}"', False,
                      f'an integrated payload is a byte string, not {type(data).__name__}')
                continue
            check(f'integrated "{key}"', key, data)
    named = dict.fromkeys(r.fetches + [c['uri'] for c in r.components if c['uri'] is not None])
    for uri in named:
        if uri.startswith('#') and uri not in env:
            r.add(f'integrated "{uri}"', False, 'a fragment URI names a payload inside the envelope, and it is absent')
    for uri, data in (payloads or {}).items():
        check(f'payload "{uri}"', uri, data)
    # directive-write stores the content parameter (decrypted first when encryption-info is set):
    # it is a payload in the manifest itself, checked against the digest and size in force
    for w in (e for e in events if e['cmd'] == 'write'):
        p = w['params']
        label = f'written content ({place(w["comp"], w["slot"])})'
        data = p.get(codes.P_CONTENT)
        if not isinstance(data, bytes):
            r.add(label, False, 'directive-write with no content parameter (a bstr) in force')
            continue
        if p.get(codes.P_ENCRYPTION_INFO) is not None:
            if recipient_private is None:
                r.add(label, None, 'encrypted: pass --recipient-key to check the plaintext digest')
                continue
            try:
                data = decrypt_payload(data, p[codes.P_ENCRYPTION_INFO], recipient_private)
            except EncryptError as e:
                r.add(label, False, str(e))
                continue
        size, alg, digest = expect(p)
        if digest is None:
            r.add(label, False, 'no image-digest is in force at the write, so nothing checks what it stores')
            continue
        got = _hash_hex(alg, data)
        ok = (size is None or size == len(data)) and got is not None and got == digest
        r.add(label, ok, f'{len(data)} bytes' if ok else
              f'{len(data)} bytes {_alg_name(alg)} {str(got)[:16]}..., manifest says '
              f'{"" if size is None else f"{size} bytes "}{str(digest)[:16]}...')
