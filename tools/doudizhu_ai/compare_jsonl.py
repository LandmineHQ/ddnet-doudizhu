"""Paired head-to-head statistical comparison between benchmark JSONL runs (e.g. v2 vs v1)."""

from __future__ import annotations

import argparse
import json
import math
import pathlib


def mcnemar_exact(a: int, b: int) -> float:
    n = a + b
    if n == 0:
        return 1.0
    low = min(a, b)
    log_sum = -1e300
    for k in range(low + 1):
        lc = sum(math.log(n - i) - math.log(i + 1) for i in range(k))
        lt = lc - n * math.log(2.0)
        if log_sum < -1e299:
            log_sum = lt
        else:
            m = max(log_sum, lt)
            log_sum = m + math.log(math.exp(log_sum - m) + math.exp(lt - m))
    return min(1.0, 2.0 * math.exp(log_sum))


def load_by_deploy(path: pathlib.Path):
    out = {"E": {}, "A": {}}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        rec = json.loads(line)
        dep = rec["deployment"]
        if dep in out:
            out[dep][rec["deal"]] = rec
    return out


def summarize(name: str, pairs) -> None:
    n = len(pairs)
    if n == 0:
        print(f"  {name}: n=0")
        return
    w1 = sum(1 for a, _ in pairs if a["camp_won"])
    w2 = sum(1 for _, b in pairs if b["camp_won"])
    o1 = sum(1 for a, b in pairs if a["camp_won"] and not b["camp_won"])
    o2 = sum(1 for a, b in pairs if not a["camp_won"] and b["camp_won"])
    deltas = [a["delta"][a["rotating_seat"]] - b["delta"][b["rotating_seat"]] for a, b in pairs]
    d1 = sum(a["delta"][a["rotating_seat"]] for a, _ in pairs) / n
    d2 = sum(b["delta"][b["rotating_seat"]] for _, b in pairs) / n
    mean = sum(deltas) / n
    var = sum((x - mean) ** 2 for x in deltas) / max(1, n - 1)
    se = math.sqrt(var / n)
    lo, hi = mean - 1.959964 * se, mean + 1.959964 * se
    p = mcnemar_exact(o1, o2)
    print(
        f"  {name}: n={n} first={w1}/{n} ({100 * w1 / n:.2f}%) second={w2}/{n} ({100 * w2 / n:.2f}%) "
        f"diff={100 * (w1 - w2) / n:+.2f}pp disc={o1}:{o2} p={p:.6f} "
        f"delta_first={d1:+.2f} delta_second={d2:+.2f} delta_diff={mean:+.2f} CI95=[{lo:+.2f},{hi:+.2f}]"
    )


def main() -> None:
    ap = argparse.ArgumentParser(description="Compare two benchmark JSONL files on shared deals.")
    ap.add_argument("first", type=pathlib.Path, help="First benchmark JSONL (e.g. v2)")
    ap.add_argument("second", type=pathlib.Path, help="Second benchmark JSONL (e.g. v1)")
    ap.add_argument("label", nargs="?", default=None, help="Optional display label")
    args = ap.parse_args()

    label = args.label or f"{args.first.stem} vs {args.second.stem}"
    d1 = load_by_deploy(args.first)
    d2 = load_by_deploy(args.second)
    deals = sorted(set(d1["E"].keys()) & set(d2["E"].keys()))
    a_mismatch = sum(
        1
        for k in deals
        if k in d1["A"] and k in d2["A"] and d1["A"][k]["delta"] != d2["A"][k]["delta"]
    )
    print(f"=== Paired Comparison: {label} (deals={len(deals)}, A_baseline_mismatches={a_mismatch}) ===")
    all_pairs = [(d1["E"][k], d2["E"][k]) for k in deals]
    same_ll = [(a, b) for a, b in all_pairs if a["landlord"] == b["landlord"]]
    diff_ll = [(a, b) for a, b in all_pairs if a["landlord"] != b["landlord"]]
    summarize("ALL", all_pairs)
    summarize("SAME_LL", same_ll)
    summarize("DIFF_LL", diff_ll)


if __name__ == "__main__":
    main()
