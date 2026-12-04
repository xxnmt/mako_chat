"""Correct an exact age field in a new isolated copy of a v33 memory database."""

import argparse
import sqlite3
from contextlib import closing
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    source = args.source.resolve(strict=True)
    destination = args.destination.resolve()
    before = ("7", "7岁", "七岁", "7 岁", "７岁")
    after = ("11", "11岁", "十一岁", "11 岁", "１１岁")
    with closing(sqlite3.connect(source.as_uri() + "?mode=ro", uri=True)) as original:
        if original.execute("PRAGMA user_version").fetchone() != (33,):
            parser.error("expected a v33 source database")
        with destination.open("xb"):
            pass
        with closing(sqlite3.connect(destination)) as copy:
            original.backup(copy)
            with copy:
                changed = 0
                for previous, current in zip(before, after):
                    changed += copy.execute(
                        "UPDATE character_profile SET value=? "
                        "WHERE subject='mako' AND lower(key) IN ('age','年龄') AND value=?",
                        (current, previous),
                    ).rowcount
                if copy.execute("PRAGMA integrity_check").fetchone() != ("ok",):
                    raise RuntimeError("isolated database integrity check failed")
            print(f"Updated age fields in isolated copy: {changed}")


if __name__ == "__main__":
    main()
