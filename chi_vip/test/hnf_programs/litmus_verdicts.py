#!/usr/bin/env python3
"""herd's RVWMO verdict on every built litmus test, for run_litmus.sh.

    litmus_verdicts.py > verdicts.txt      lines "<harts> <name> <verdict>"

For each chi_vip/build/hnf_programs/rv{2,3,4}/litmus_<name>.elf (build_rv.sh
<harts> litmus <count>), the verdict herd gives its source in
sw/litmus-tests-riscv/model-results/herd.logs:

  allowed     RVWMO allows the outcome the test looks for: seeing it (a
              "witness") is no fault
  forbidden   RVWMO forbids it: seeing it is a violation
  unknown     herd's logs do not have the test: judge a witness by hand
  ambiguous   herd's logs disagree with themselves
  mixed       a mixed-size test, which port.py does not support

herd's "Observation <test> Never|Sometimes|Always" is about the condition's
proposition: for exists and ~exists the outcome sought is the proposition
holding, so Never means forbidden; for forall it is the proposition failing,
so Always means forbidden.
"""
import glob
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.normpath(os.path.join(HERE, '..', '..', '..'))
LOGS = os.path.join(TOP, 'sw/litmus-tests-riscv/model-results/herd.logs')
SRC = os.path.join(TOP, 'sw/litmus-tests-riscv/tests/non-mixed-size')
BUILD = os.path.join(TOP, 'chi_vip/build/hnf_programs')


def san(n):
    """A test's name as port.py names its C file."""
    return re.sub(r'[^A-Za-z0-9_]', '_', n)


def main():
    kind, obs, cur = {}, {}, None
    for line in open(LOGS):
        m = re.match(r'Test (\S+)', line)
        if m:
            cur = m.group(1)
        m = re.match(r'Condition\s+(~exists|exists|forall)', line)
        if m:
            kind[cur] = m.group(1)
        m = re.match(r'Observation (\S+) (Never|Sometimes|Always)', line)
        if m:
            obs[m.group(1)] = m.group(2)
    herd = {}
    for t, o in obs.items():
        forbidden = (o == 'Always') if kind.get(t, 'exists') == 'forall' else (o == 'Never')
        herd.setdefault(san(t), []).append('forbidden' if forbidden else 'allowed')
    src = {san(os.path.basename(f)[:-len('.litmus')])
           for f in glob.glob(SRC + '/**/*.litmus', recursive=True)}
    count = {}
    for h in (2, 3, 4):
        for e in sorted(glob.glob(f'{BUILD}/rv{h}/litmus_*.elf')):
            n = os.path.basename(e)[len('litmus_'):-len('.elf')]
            if n not in src:
                v = 'mixed'
            elif n not in herd:
                v = 'unknown'
            elif len(set(herd[n])) > 1:
                v = 'ambiguous'
            else:
                v = herd[n][0]
            print(h, n, v)
            count[(h, v)] = count.get((h, v), 0) + 1
    for k in sorted(count):
        print(f'rv{k[0]} {k[1]}: {count[k]}', file=sys.stderr)


if __name__ == '__main__':
    main()
