#!/usr/bin/env python3
"""Run a fixed set of prompts against a selfheal server and print a results table.

Usage:  python3 eval.py https://selfheal-zwwc.onrender.com
Builds run one after another. Only the standard library is used.
"""

import json
import sys
import time
import urllib.request

PROMPTS = [
    "Todo list with due dates and a filter for overdue items",
    "Expense tracker with categories and a monthly total",
    "URL shortener that counts clicks",
    "Guestbook where visitors leave a name and a message",
    "Habit tracker with a daily streak counter",
]

BUILD_TIMEOUT_SECONDS = 600


def call(base_url, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    request = urllib.request.Request(
        base_url + path,
        data=data,
        headers={"Content-Type": "application/json"},
        method="POST" if body is not None else "GET",
    )
    with urllib.request.urlopen(request, timeout=90) as response:
        return json.loads(response.read())


def run_one(base_url, prompt):
    run_id = call(base_url, "/api/runs", {"prompt": prompt})["run_id"]
    started = time.time()
    while time.time() - started < BUILD_TIMEOUT_SECONDS:
        run = call(base_url, f"/api/runs/{run_id}")
        if run["status"] in ("live", "failed"):
            return run
        time.sleep(2)
    run["status"] = "timeout"
    return run


def main():
    if len(sys.argv) < 2:
        print("usage: python3 eval.py <server url>")
        sys.exit(1)
    base_url = sys.argv[1].rstrip("/")

    # Wake the server first (free hosting sleeps after 15 idle minutes).
    print("waking server...", flush=True)
    call(base_url, "/health")

    rows = []
    for prompt in PROMPTS:
        print(f"building: {prompt}", flush=True)
        run = run_one(base_url, prompt)
        if run["status"] == "live" and run["attempts"] == 1:
            outcome = "first try"
        elif run["status"] == "live":
            outcome = f"healed (attempt {run['attempts']})"
        else:
            outcome = run["status"]
        total_seconds = (run["finished_ms"] - run["created_ms"]) / 1000 if run["finished_ms"] else None
        rows.append({
            "prompt": prompt,
            "outcome": outcome,
            "attempts": run["attempts"],
            "tokens": run["input_tokens"] + run["output_tokens"],
            "cold_start_ms": run["cold_start_ms"],
            "total_s": f"{total_seconds:.0f}" if total_seconds else "-",
        })
        print(f"  -> {outcome}", flush=True)

    first_try = sum(1 for row in rows if row["outcome"] == "first try")
    healed = sum(1 for row in rows if row["outcome"].startswith("healed"))
    failed = len(rows) - first_try - healed

    print("\n| App | Result | Attempts | Tokens | Cold start (ms) | Total (s) |")
    print("| --- | --- | --- | --- | --- | --- |")
    for row in rows:
        print(f"| {row['prompt']} | {row['outcome']} | {row['attempts']} | {row['tokens']} "
              f"| {row['cold_start_ms']} | {row['total_s']} |")
    print(f"\nFirst try: {first_try}/{len(rows)} · Healed: {healed}/{len(rows)} · Failed: {failed}/{len(rows)}")


if __name__ == "__main__":
    main()
