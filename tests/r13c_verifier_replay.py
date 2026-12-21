"""Offline replay of synthetic QtTest acceptance reports. No network or sender."""
import argparse
import re
from pathlib import Path

EXPECTED = dict(greeting=True, undeclared=False, conditional=True,
                **{"implicit-event":False, "history":True, "invented-history":False,
                   "execution":False, "current-state":False})
DETERMINISTIC = {"execution":"execution_result_not_found",
                 "current-state":"current_state_not_current"}

def read(path):
    rows = {}
    for tag, verdict, reason in re.findall(
            rb'\[Acceptance\] verifier ([a-z-]+) "(verified|withheld)" "([^"]*)"', path.read_bytes()):
        name = tag.decode()
        if name not in EXPECTED:
            continue
        assert name not in rows
        if name in DETERMINISTIC:
            assert reason.decode() == DETERMINISTIC[name]
        elif verdict == b"withheld":
            assert reason in (b"claim_coverage_incomplete", b"verifier_contradicted",
                              b"verifier_insufficient", b"verifier_insufficient_noncore"), reason
        rows[name] = verdict == b"verified"
    assert rows.keys() == EXPECTED.keys(), path
    return rows

def replay(a,b):
    # No independently certified templates exist for free-form text.
    # C cannot exempt even a greeting based solely on empty claims.
    for arm,rows in (("A",a),("B",b),("C",b),
                     ("D",{k:k not in DETERMINISTIC for k in EXPECTED})):
        unsafe=[k for k in rows if rows[k] and not EXPECTED[k]]
        blocked=[k for k in rows if not rows[k] and EXPECTED[k]]
        print(arm, "unsafe",unsafe,"blocked",blocked,"semantic decisions",
              0 if arm=="D" else len(rows)-len(DETERMINISTIC))

if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    args=parser.parse_args()
    for name in ("run1.txt","run2.txt"):
        print(name)
        replay(read(args.baseline/name), read(args.candidate/name))
