"""Summarise the bot action lines of one Dou Dizhu server run.

Read only: parses `bot action;` rows out of a server log and prints the search
statistics used in docs/doudizhu/BOT_AI.zh-CN.md. It does not touch the run
directory or start anything.
"""

from __future__ import annotations

import re
import statistics
import sys

PATTERN = re.compile(
    r"bot action; seat=(\d+) state=(\w+) think_ticks=(\d+) level=(\w+) type=([\w-]+) "
    r"worlds=(\d+) candidates=(\d+) sims=(\d+) depth=(\d+) nodes=(\d+) rejected=(\d+) fallback=(\d+)"
)


def main(path: str) -> int:
    text = open(path, encoding="utf-8", errors="replace").read()
    rows = [match for match in (PATTERN.search(line) for line in text.splitlines()) if match]
    if not rows:
        print("no bot action lines found")
        return 1

    by_state: dict[str, int] = {}
    for match in rows:
        by_state[match.group(2)] = by_state.get(match.group(2), 0) + 1

    print(f"file: {path}")
    print(f"bot actions: {len(rows)}")
    print(f"by state: {by_state}")
    print(f"levels: {sorted({match.group(4) for match in rows})}")
    print(f"think ticks: {sorted({match.group(3) for match in rows}, key=int)}")
    print(f"bot seated: {len(re.findall(r'bot seated', text))} "
          f"levels={sorted(set(re.findall(r'bot seated; seat=[0-9]+ level=([a-z]+)', text)))}")
    print(f"bot action rejected: {len(re.findall(r'bot action rejected', text))}")
    print(f"bot search fallback: {len(re.findall(r'bot search fallback', text))}")
    print(f"hand finished: {len(re.findall(r'hand finished', text))}")
    print(f"seat assigned: {len(re.findall(r'seat assigned', text))}")
    print(f"seat released: {len(re.findall(r'seat released', text))}")
    print(f"input pass: {len(re.findall(r'input pass', text))}")

    playing = [match for match in rows if match.group(2) == "playing"]
    other = [match for match in rows if match.group(2) != "playing"]
    print(f"\nplaying actions: {len(playing)}")
    if not playing:
        return 0

    columns = {
        "worlds": 6,
        "candidates": 7,
        "sims": 8,
        "depth": 9,
        "nodes": 10,
        "rejected_worlds": 11,
        "fallback": 12,
    }
    for name, index in columns.items():
        values = [int(match.group(index)) for match in playing]
        print(
            f"  {name}: min={min(values)} max={max(values)} "
            f"mean={statistics.fmean(values):.1f} median={statistics.median(values)}"
        )
        if name in ("worlds", "sims", "nodes"):
            print(f"    zero entries: {sum(1 for value in values if value == 0)}")
    print(f"  types: {sorted({match.group(5) for match in playing})}")

    print(f"\nnon-playing actions: {len(other)}")
    print(f"  types: {sorted({match.group(5) for match in other})}")
    nonzero = sum(
        1 for match in other
        if int(match.group(6)) or int(match.group(8)) or int(match.group(10))
    )
    print(f"  with non-zero worlds/sims/nodes: {nonzero} (expected 0: the bid phases share the heuristic)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1]))
