#!/usr/bin/env python3
"""Summarise mooncake store logs produced by the [XXX-...] summary lines.

The point of the periodic summary lines ([EVICT-GATE], [ALLOC-SUM], [EVICT-SUM],
[OFFLOAD-Q], [OFFLOAD-TICK], [SSD-EVICT], [READ-SUM], [SLOW-RPC]) is that a
whole incident window can be analysed from a log file, without depending on a
metrics scrape landing inside that window.

Usage:
    python3 scripts/store_log_report.py master.log [store-0.log ...]
    python3 scripts/store_log_report.py --gaps 10 master.log   # 10s staleness
                                                              # => mark gap

Sections printed:
  1. gate/watermark timeline   (master)   -> was eviction supposed to run?
  2. eviction per-window       (master)   -> did it run, did it reclaim?
  3. offload backlog           (master)   -> pinned DRAM, queue depth
  4. offload tick table        (store)    -> keys/buckets/duty/period
  5. slow RPCs                             -> where it stalled
  6. detected incident windows            -> alloc failures grouped in time
"""

import argparse
import re
import sys
from collections import defaultdict

# glog prefixes lines with a level letter followed by MMDD, then HH:MM:SS.micro:
#   I1213 13:50:03.297017    12 master_service.cpp:5655] [EVICT-GATE] ...
TS_RE = re.compile(r"^[IWEF](\d\d)(\d\d) (\d\d):(\d\d):(\d\d)\.(\d+)")
KV_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=([^\s,]+)")
TAG_RE = re.compile(r"\[([A-Z][A-Z0-9-]*)\]")


def parse_ts(line):
    m = TS_RE.match(line)
    if not m:
        return None
    _, _, hh, mm, ss, micro = m.groups()
    return f"{hh}:{mm}:{ss}.{micro[:3]}"


def kv(line):
    return dict(KV_RE.findall(line))


def tag(line):
    m = TAG_RE.search(line)
    return m.group(1) if m else None


def collect(paths):
    """tag -> list[(ts, kv, raw_line)]"""
    buckets = defaultdict(list)
    for path in paths:
        try:
            with open(path, errors="replace") as fh:
                for line in fh:
                    t = tag(line)
                    if t is None:
                        continue
                    # Only the summary families we know about.
                    if not t.startswith(("EVICT", "ALLOC", "OFFLOAD", "SSD",
                                         "READ", "SLOW", "PROMO", "PUT",
                                         "HB")):
                        continue
                    ts = parse_ts(line)
                    if ts is None:
                        continue
                    buckets[t].append((ts, kv(line), line.rstrip()))
        except OSError as exc:
            print(f"!! cannot open {path}: {exc}", file=sys.stderr)
            continue
    return buckets


def table(title, columns, rows, limit=None):
    print(f"\n=== {title} ===")
    if not rows:
        print("  (no lines)")
        return
    if limit:
        rows = rows[-limit:]
    widths = [len(c) for c in columns]
    for row in rows:
        for i, cell in enumerate(row):
            widths[i] = max(widths[i], len(str(cell)))
    print("  " + "  ".join(c.ljust(widths[i]) for i, c in enumerate(columns)))
    for row in rows:
        print("  " + "  ".join(str(c).ljust(widths[i])
                               for i, c in enumerate(row)))


def as_float(value, default=None):
    try:
        return float(value)
    except (TypeError, ValueError):
        return default


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("logs", nargs="+")
    ap.add_argument("--gaps", type=float, default=None,
                    help="seconds of staleness between consecutive EVICT-GATE "
                         "lines that should be reported as a gap")
    ap.add_argument("--limit", type=int, default=40,
                    help="max rows per table (default 40, tail)")
    args = ap.parse_args()

    data = collect(args.logs)

    # 1. gate timeline
    rows = []
    for ts, f, _ in data.get("EVICT-GATE", []):
        rows.append([ts, f.get("used"), f.get("alloc"), f.get("cap"),
                     f.get("seg_used_max"), f.get("need_evict"),
                     f.get("q_limit")])
    table("EVICT-GATE (gate inputs, 5s)", ["ts", "used", "alloc", "cap",
                                          "seg_max", "need_evict", "q_limit"],
          rows, args.limit)

    if args.gaps is not None and len(data.get("EVICT-GATE", [])) > 1:
        def secs(ts):
            hh, mm, rest = ts.split(":")
            ss, ms = rest.split(".")
            return int(hh) * 3600 + int(mm) * 60 + int(ss) + int(ms) / 1000.0
        gaps = []
        prev = None
        for ts, _, _ in data["EVICT-GATE"]:
            cur = secs(ts)
            if prev is not None and cur - prev > args.gaps:
                gaps.append((ts, round(cur - prev, 1)))
            prev = cur
        if gaps:
            print(f"\n=== EVICT-GATE gaps > {args.gaps}s (eviction thread "
                  f"not cycling / clock skew) ===")
            for ts, gap in gaps:
                print(f"  {ts}  gap={gap}s")

    # 2. eviction per window / per cycle
    rows = []
    for ts, f, _ in data.get("EVICT-SUM", []):
        rows.append([ts, f.get("cycles"), f.get("evicted"), f.get("freed"),
                     f.get("offload_queued"), f.get("push_skip"),
                     f.get("force_drop"), f.get("offload_expired"),
                     f.get("released_discarded")])
    table("EVICT-SUM (5s eviction window)", ["ts", "cycles", "evicted", "freed",
                                             "offload_q", "push_skip",
                                             "force_drop", "offload_exp",
                                             "rel_discard"],
          rows, args.limit)

    # Get outcome split: the line that says whether a dropped hit rate means
    # "served from SSD instead of DRAM" (slow hit) or "not present at all".
    rows = []
    for ts, f, _ in data.get("GET-SUM", []):
        rows.append([ts, f.get("reqs"), f.get("valid"), f.get("mem_hit"),
                     f.get("file_hit"), f.get("other_hit"),
                     f.get("not_found"), f.get("mem_rate"),
                     f.get("file_rate"), f.get("hit_rate")])
    table("GET-SUM (get outcomes; file_hit = slow SSD hit)",
          ["ts", "reqs", "valid", "mem_hit", "file_hit", "other",
           "not_found", "mem_rate", "file_rate", "hit_rate"], rows,
          args.limit)

    # Capacity / residence window: W_dram (fast/slow boundary) + the store-side
    # FIFO horizon from [SSD-EVICT].
    rows = []
    for ts, f, _ in data.get("CAP-SUM", []):
        rows.append([ts, f.get("dram_used"), f.get("dram_cap"),
                     f.get("dram_used_ratio"), f.get("ssd_used"),
                     f.get("ssd_quota"), f.get("alloc_bps"),
                     f.get("W_dram_s")])
    table("CAP-SUM (residence window inputs)", ["ts", "dram_used", "dram_cap",
                                                "dram_ratio", "ssd_used",
                                                "ssd_quota", "alloc_bps",
                                                "W_dram_s"], rows,
          args.limit)

    rows = []
    for ts, f, _ in data.get("EVICT-RESULT", []):
        rows.append([ts, f.get("evicted_count"), f.get("used_before"),
                     f.get("used_after"), f.get("freed"), f.get("offload_q"),
                     f.get("push_skip"), f.get("dur_ms")])
    table("EVICT-RESULT (per cycle)", ["ts", "evicted", "used_before",
                                       "used_after", "freed", "offload_q",
                                       "push_skip", "dur_ms"], rows,
          args.limit)

    # 3. backlog
    rows = []
    for ts, f, _ in data.get("OFFLOAD-Q", []):
        rows.append([ts, f.get("clients"), f.get("pending_hb"),
                     f.get("pending_hb_max"), f.get("pinned"),
                     f.get("pinned_max"), f.get("promo_depth"),
                     f.get("promo_depth_max"),
                     f.get("offload_disabled_clients")])
    table("OFFLOAD-Q (pending since last heartbeat / pinned DRAM)", ["ts",
                                                                    "clients",
                                                                    "pending",
                                                                    "pend_max",
                                                                    "pinned",
                                                                    "pin_max",
                                                                    "promo",
                                                                    "promo_max",
                                                                    "disabled"],
          rows, args.limit)

    # promotion admission gates, per window (the "is promotion keeping up" line)
    rows = []
    for ts, f, _ in data.get("PROMO-SUM", []):
        rows.append([ts, f.get("admitted"), f.get("completed"),
                     f.get("failed"), f.get("expired"), f.get("rej_freq"),
                     f.get("rej_wm"), f.get("rej_cap"), f.get("in_flight"),
                     f.get("bytes")])
    table("PROMO-SUM (5s promotion window)",
          ["ts", "admitted", "completed", "failed", "expired", "rej_freq",
           "rej_wm", "rej_cap", "in_flight", "bytes"], rows, args.limit)

    rows = []
    for ts, f, _ in data.get("PUT-SUM", []):
        rows.append([ts, f.get("items"), f.get("replicas"),
                     f.get("replica_avg"), f.get("promo_alloc")])
    table("PUT-SUM (5s put window; replica_avg = effective replica_num)",
          ["ts", "items", "replicas", "replica_avg", "promo_alloc"], rows,
          args.limit)

    rows = []
    for ts, f, _ in data.get("HB-SUM", []):
        rows.append([ts, f.get("n"), f.get("empty"), f.get("cycle_us_avg"),
                     f.get("cycle_us_max"), f.get("rpc_us_avg"),
                     f.get("offload_us_avg"), f.get("promo_us_avg"),
                     f.get("promo_pulled"), f.get("other_us_avg")])
    table("HB-SUM (5s heartbeat loop phases)", ["ts", "n", "empty",
                                                "cycle_avg", "cycle_max",
                                                "rpc_avg", "offload_avg",
                                                "promo_avg", "pulled",
                                                "other_avg"], rows,
          args.limit)

    # 4. offload tick
    rows = []
    for ts, f, _ in data.get("OFFLOAD-TICK", []):
        rows.append([ts, f.get("keys"), f.get("buckets"), f.get("bytes"),
                     f.get("write_us"), f.get("bucket_work_us"),
                     f.get("para"), f.get("period_us"), f.get("duty"),
                     f.get("bw_buckets"), f.get("open_us"),
                     f.get("writev_us"), f.get("sync_us"),
                     f.get("sync_pct"), f.get("bw_us_max"),
                     f.get("mb_per_s"),
                     f.get("build_us"), f.get("meta_us"),
                     f.get("evict_rpc_us"), f.get("notify_rpc_us"),
                     f.get("commit_us"), f.get("evict_us"),
                     f.get("other_us"), f.get("hb_interval_s")])
    table("OFFLOAD-TICK (per offload-bearing tick; open/writev/sync = write "
          "syscall phases, build/meta/rpc/commit = non-IO phases)",
          ["ts", "keys", "buckets", "bytes", "write_us", "work_us", "para",
           "period_us", "duty", "bw_bkts", "open_us", "writev_us",
           "sync_us", "sync_%", "bw_us_max", "MB/s",
           "build_us", "meta_us", "evict_rpc", "notify_rpc",
           "commit_us", "evict_us", "other_us", "hb_s"], rows,
          args.limit)

    rows = []
    for ts, f, _ in data.get("SSD-EVICT", []):
        rows.append([ts, f.get("evict_checks"), f.get("prepared_buckets"),
                     f.get("prepared_keys"), f.get("deleted_buckets"),
                     f.get("evict_us"), f.get("ssd_used"),
                     f.get("ssd_quota"), f.get("ssd_free"),
                     f.get("write_mb_s"), f.get("horizon_s")])
    table("SSD-EVICT (per tick; horizon_s = quota / write rate)",
          ["ts", "checks", "prep_buckets", "prep_keys", "deleted",
           "evict_us", "ssd_used", "ssd_quota", "ssd_free", "write_MB/s",
           "horizon_s"], rows, args.limit)

    rows = []
    for ts, f, _ in data.get("READ-SUM", []):
        rows.append([ts, f.get("window_ms"), f.get("calls"), f.get("keys"),
                     f.get("buckets"), f.get("bytes"),
                     f.get("single_key_bucket_ratio"), f.get("read_us_max"),
                     f.get("agg_thr_mb_s"),
                     f.get("rp_calls"), f.get("rp_queue_us_avg"),
                     f.get("rp_alloc_us_avg"), f.get("rp_lock_us_avg"),
                     f.get("rp_plan_us_avg"), f.get("rp_total_us_avg"),
                     f.get("rp_total_us_max"),
                     f.get("rp_open_us_avg"), f.get("rp_pread_us_avg"),
                     f.get("rp_merge_us_avg")])
    table("READ-SUM (windowed reads + per-call read-path phases)", ["ts",
                                        "window_ms", "calls", "keys", "buckets",
                                        "bytes", "1key_ratio", "us_max",
                                        "agg_mb_s", "rp_calls", "rp_queue_avg",
                                        "rp_alloc_avg", "rp_lock_avg",
                                        "rp_plan_avg", "rp_total_avg",
                                        "rp_total_max", "rp_open_avg",
                                        "rp_pread_avg", "rp_merge_avg"], rows,
          args.limit)

    # 5. slow RPCs
    rows = []
    for ts, f, _ in data.get("SLOW-RPC", []):
        rows.append([ts, f.get("op"), f.get("latency_us")])
    rows.sort(key=lambda r: -int(as_float(r[2], 0) or 0))
    table("SLOW-RPC (top by latency)", ["ts", "op", "latency_us"], rows,
          args.limit)

    # 6. incident windows: ALLOC-SUM with fail>0
    incidents = []
    for ts, f, _ in data.get("ALLOC-SUM", []):
        fail = int(as_float(f.get("fail"), 0) or 0)
        if fail > 0:
            incidents.append((ts, fail, f.get("fail_class"),
                              f.get("fail_req_max"), f.get("free_min"),
                              f.get("largest_max")))
    print("\n=== incident windows (ALLOC-SUM with fail>0) ===")
    if not incidents:
        print("  (none)")
    else:
        for ts, fail, cls, req_max, free_min, largest in incidents:
            print(f"  {ts}  fail={fail} class={cls} req_max={req_max} "
                  f"free_min={free_min} largest_max={largest}")
        worst = max(incidents, key=lambda x: x[1])
        print(f"  peak: {worst[0]} fail={worst[1]} class={worst[2]}")


if __name__ == "__main__":
    main()
