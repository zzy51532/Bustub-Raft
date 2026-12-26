#!/usr/bin/env python3
"""Deterministic order-event model and sharding helper for the e-commerce demo.

Python 3 standard library only.

The CSV schema matches the table verified against the real bustub-replica /
bustub-sql-client binaries (see artifacts/ecommerce-startup/sql_precheck/):

    event_id,order_id,order_kind,channel,amount

Conventions
-----------
* event_id   : 1..N, unique, ascending in plan.csv and in every shard.
* order_kind : 1 normal, 2 flash, 3 presale, 4 bulk, 5 refund.
* channel    : 1 App, 2 小程序, 3 网页, 4 客服后台.
* amount     : integer cents; positive for orders, negative for refunds.

Only this generator enforces referential / business rules (non-refund
order_id == event_id; a refund points at an earlier non-refund order and its
absolute amount stays below that order's amount).  The database table has no
foreign keys and no CHECK constraints, and the verified SQL subset has no
generic transaction/constraint behaviour that would make bad inserts safe:
the precheck showed a duplicate PRIMARY KEY insert fences the node.

Subcommands
-----------
generate --out-dir DIR [--seed 20261226] [--profile smoke]
    Write plan.csv + expected_ledger.json (byte-identical for the same seed).
shard --plan PLAN.csv --shards N --out-dir DIR
    Validate the plan and split it into shard_00.csv.. (1 <= N <= 16).
verify --plan PLAN.csv [--ledger expected_ledger.json]
    Re-check model invariants and, optionally, compare with a ledger.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import random
import re
import sys
from dataclasses import dataclass
from pathlib import Path

HEADER = ("event_id", "order_id", "order_kind", "channel", "amount")
DEFAULT_SEED = 20261226
DEFAULT_PROFILE = "smoke"
LEDGER_SCHEMA = "ecommerce-order-ledger/1"
SHARD_MANIFEST_SCHEMA = "ecommerce-order-shards/1"
MAX_SHARDS = 16

REFUND_KIND = 5
KIND_NAMES = {1: "normal", 2: "flash", 3: "presale", 4: "bulk", 5: "refund"}
CHANNEL_NAMES = {1: "App", 2: "小程序", 3: "网页", 4: "客服后台"}
CHANNEL_IDS = (1, 2, 3, 4)

# Refund is a deterministic partial refund: percentage of the original amount,
# rounded down, always at least 1 cent and strictly below the original amount.
REFUND_PCTS = (20, 25, 30, 35, 40, 50)

# Positive order rules per kind: fixed count, integer-cent range, channel weights.
POSITIVE_KIND_RULES = {
    1: {"count": 20, "min_amount": 2000, "max_amount": 9999, "channel_weights": (35, 25, 25, 15)},
    2: {"count": 160, "min_amount": 500, "max_amount": 4999, "channel_weights": (45, 35, 15, 5)},
    3: {"count": 10, "min_amount": 10000, "max_amount": 39999, "channel_weights": (25, 15, 40, 20)},
    4: {"count": 10, "min_amount": 30000, "max_amount": 99999, "channel_weights": (15, 10, 40, 35)},
}

# Profiles are fixed-count mixtures.  Only "smoke" is defined today.
PROFILES = {
    "smoke": {
        "total": 220,
        "counts": {1: 20, 2: 160, 3: 10, 4: 10, 5: 20},
    },
}

INT_RE = re.compile(r"-?[0-9]+")
STALE_SHARD_RE = re.compile(r"^shard_[0-9]{2,}\.csv$")


class ModelError(ValueError):
    """Raised for invalid CLI input, malformed plans or failed validation."""


@dataclass(frozen=True)
class OrderEvent:
    event_id: int
    order_id: int
    order_kind: int
    channel: int
    amount: int

    def csv_row(self):
        return (self.event_id, self.order_id, self.order_kind, self.channel, self.amount)


# ── Deterministic generation ────────────────────────────────────────────────
def _profile_spec(profile):
    if profile not in PROFILES:
        known = ", ".join(sorted(PROFILES))
        raise ModelError(f"unknown profile {profile!r}; supported: {known}")
    spec = PROFILES[profile]
    counts = spec["counts"]
    if set(counts) != set(KIND_NAMES):
        raise ModelError(f"profile {profile!r} must define counts for kinds 1..5")
    if any(not isinstance(n, int) or n < 0 for n in counts.values()):
        raise ModelError(f"profile {profile!r} counts must be non-negative integers")
    if spec["total"] != sum(counts.values()):
        raise ModelError(f"profile {profile!r} total does not equal the sum of kind counts")
    for kind, rule in POSITIVE_KIND_RULES.items():
        if counts[kind] != rule["count"]:
            raise ModelError(f"profile {profile!r} kind {kind} count does not match POSITIVE_KIND_RULES")
    refund_count = counts[REFUND_KIND]
    non_refund_count = spec["total"] - refund_count
    if refund_count > non_refund_count:
        raise ModelError(f"profile {profile!r} needs at least as many non-refund rows as refund rows")
    return spec


def generate_rows(profile=DEFAULT_PROFILE, seed=DEFAULT_SEED):
    """Return the profile's rows sorted by event_id ascending.

    Seeded mixing:
      1. Pick `refund_count` refund event positions from (refund_count+1)..total,
         so every refund has at least `refund_count` earlier non-refund rows.
      2. Shuffle the fixed multiset of non-refund kinds over the remaining
         positions.
      3. For each non-refund row, seeded channel (weighted by kind) and amount.
      4. For refunds in ascending event_id order, seeded choice among unused
         earlier non-refund orders, seeded percentage, and the original order's
         channel.
    """
    spec = _profile_spec(profile)
    counts = spec["counts"]
    total = spec["total"]
    refund_count = counts[REFUND_KIND]
    rng = random.Random(seed)

    # Positions 1..refund_count are always non-refund, which guarantees a pool
    # of earlier, unused non-refund orders for every refund.
    refund_positions = sorted(rng.sample(range(refund_count + 1, total + 1), refund_count))
    refund_set = set(refund_positions)
    non_refund_positions = [event_id for event_id in range(1, total + 1) if event_id not in refund_set]

    kind_pool = [kind for kind in sorted(POSITIVE_KIND_RULES) for _ in range(counts[kind])]
    rng.shuffle(kind_pool)
    kind_by_event = dict(zip(non_refund_positions, kind_pool))

    rows = {}
    for event_id in non_refund_positions:
        kind = kind_by_event[event_id]
        rule = POSITIVE_KIND_RULES[kind]
        channel = rng.choices(CHANNEL_IDS, weights=rule["channel_weights"], k=1)[0]
        amount = rng.randint(rule["min_amount"], rule["max_amount"])
        rows[event_id] = OrderEvent(event_id, event_id, kind, channel, amount)

    used_targets = set()
    for event_id in refund_positions:
        eligible = [pos for pos in non_refund_positions if pos < event_id and pos not in used_targets]
        if not eligible:
            raise ModelError(f"internal error: no earlier non-refund order for refund at event {event_id}")
        target_event_id = rng.choice(eligible)
        used_targets.add(target_event_id)
        original = rows[target_event_id]
        pct = rng.choice(REFUND_PCTS)
        refund_abs = max(1, (original.amount * pct) // 100)
        if refund_abs >= original.amount:
            refund_abs = original.amount - 1
        if refund_abs <= 0:
            raise ModelError(f"internal error: non-positive refund for event {event_id}")
        rows[event_id] = OrderEvent(event_id, original.order_id, REFUND_KIND, original.channel, -refund_abs)

    return [rows[event_id] for event_id in sorted(rows)]


def build_ledger(rows, profile, seed):
    """Compute the deterministic expected ledger from rows."""
    by_kind = {
        str(kind): {"name": KIND_NAMES[kind], "count": 0, "amount": 0}
        for kind in sorted(KIND_NAMES)
    }
    by_channel = {
        str(channel): {"name": CHANNEL_NAMES[channel], "count": 0, "amount": 0}
        for channel in sorted(CHANNEL_NAMES)
    }

    gross_amount = 0
    refund_amount = 0
    net_amount = 0
    event_id_sum = 0
    order_id_sum = 0
    refund_count = 0

    for row in rows:
        net_amount += row.amount
        event_id_sum += row.event_id
        order_id_sum += row.order_id
        if row.order_kind == REFUND_KIND:
            refund_amount += row.amount
            refund_count += 1
        else:
            gross_amount += row.amount

        kind_bucket = by_kind[str(row.order_kind)]
        kind_bucket["count"] += 1
        kind_bucket["amount"] += row.amount
        channel_bucket = by_channel[str(row.channel)]
        channel_bucket["count"] += 1
        channel_bucket["amount"] += row.amount

    if net_amount != gross_amount + refund_amount:
        raise ModelError("internal error: net_amount != gross_amount + refund_amount")

    return {
        "schema": LEDGER_SCHEMA,
        "profile": profile,
        "seed": seed,
        "row_count": len(rows),
        "refund_count": refund_count,
        "totals": {
            "count": len(rows),
            "gross_amount": gross_amount,
            # Signed sum of refund rows (negative); net = gross + refund_amount.
            "refund_amount": refund_amount,
            "net_amount": net_amount,
            "event_id_sum": event_id_sum,
            "order_id_sum": order_id_sum,
        },
        "by_kind": by_kind,
        "by_channel": by_channel,
    }


# ── CSV / JSON I/O ──────────────────────────────────────────────────────────
def write_plan_csv(path, rows):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="") as fh:
        writer = csv.writer(fh, lineterminator="\n")
        writer.writerow(HEADER)
        for row in rows:
            writer.writerow(row.csv_row())


def write_json_lf(path, obj):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(obj, ensure_ascii=False, indent=2) + "\n"
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)


def load_plan_csv(path):
    """Load and structurally validate a plan/shard CSV.

    Checks: exact header, five integer columns per row, at most five columns,
    and unique event_id.  Does not require sortedness or model semantics.
    """
    path = Path(path)
    try:
        fh = open(path, "r", encoding="utf-8", newline="")
    except OSError as exc:
        raise ModelError(f"cannot read plan {path}: {exc}") from exc

    rows = []
    first_line = {}
    with fh:
        reader = csv.reader(fh)
        try:
            header = next(reader)
        except StopIteration as exc:
            raise ModelError(f"{path}: empty file, missing header") from exc
        if tuple(header) != HEADER:
            raise ModelError(
                f"{path}: bad header: expected {','.join(HEADER)!r}, got {','.join(header)!r}"
            )
        for line_no, record in enumerate(reader, start=2):
            if len(record) != len(HEADER):
                raise ModelError(f"{path}:{line_no}: expected {len(HEADER)} columns, got {len(record)}")
            values = []
            for name, text in zip(HEADER, record):
                if not INT_RE.fullmatch(text):
                    raise ModelError(f"{path}:{line_no}: column {name} is not an integer: {text!r}")
                values.append(int(text))
            row = OrderEvent(*values)
            if row.event_id in first_line:
                raise ModelError(
                    f"{path}:{line_no}: duplicate event_id {row.event_id} (first seen at line {first_line[row.event_id]})"
                )
            first_line[row.event_id] = line_no
            rows.append(row)
    return rows


def load_ledger_json(path):
    path = Path(path)
    try:
        with open(path, "r", encoding="utf-8") as fh:
            doc = json.load(fh)
    except (OSError, json.JSONDecodeError) as exc:
        raise ModelError(f"cannot read ledger {path}: {exc}") from exc
    if not isinstance(doc, dict):
        raise ModelError(f"{path}: ledger must be a JSON object")
    return doc


# ── Validation / verification ───────────────────────────────────────────────
def validate_plan_semantics(rows):
    """Validate the model invariants on rows sorted by event_id.

    This is stricter than schema-only validation in `shard` and is used by
    `verify`: event_id = 1..N, ascending; kinds/channels in range; positive
    non-refund amounts with order_id == event_id; refunds negative, pointing at
    an earlier non-refund order, and the total refunded per order never exceeds
    that order's original amount.
    """
    if not rows:
        raise ModelError("plan has no data rows")
    if [row.event_id for row in rows] != list(range(1, len(rows) + 1)):
        raise ModelError("event_id values must be 1..N in strictly ascending order")

    original_amounts = {}
    refunded_amounts = {}
    for row in rows:
        where = f"event_id {row.event_id}"
        if row.order_kind not in KIND_NAMES:
            raise ModelError(f"{where}: order_kind {row.order_kind} is not in 1..5")
        if row.channel not in CHANNEL_NAMES:
            raise ModelError(f"{where}: channel {row.channel} is not in 1..4")
        if row.order_kind == REFUND_KIND:
            if row.amount >= 0:
                raise ModelError(f"{where}: refund amount must be negative, got {row.amount}")
            if row.order_id not in original_amounts:
                raise ModelError(f"{where}: refund references order_id {row.order_id}, which is not an earlier non-refund order")
            if row.order_id >= row.event_id:
                raise ModelError(f"{where}: refund must reference an earlier order, got order_id {row.order_id}")
            refunded_amounts[row.order_id] = refunded_amounts.get(row.order_id, 0) + (-row.amount)
        else:
            if row.amount <= 0:
                raise ModelError(f"{where}: non-refund amount must be positive, got {row.amount}")
            if row.order_id != row.event_id:
                raise ModelError(f"{where}: non-refund order_id must equal event_id, got {row.order_id}")
            original_amounts[row.order_id] = row.amount

    for order_id, refunded in sorted(refunded_amounts.items()):
        original = original_amounts[order_id]
        if refunded > original:
            raise ModelError(
                f"order_id {order_id}: refunded total {refunded} exceeds original amount {original}"
            )


def shard_rows(rows, shards):
    """Partition rows in sorted event_id order into contiguous, balanced shards."""
    ordered = sorted(rows, key=lambda row: row.event_id)
    base, extra = divmod(len(ordered), shards)
    chunks = []
    start = 0
    for index in range(shards):
        size = base + (1 if index < extra else 0)
        chunks.append(ordered[start:start + size])
        start += size
    return chunks


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for block in iter(lambda: fh.read(65536), b""):
            digest.update(block)
    return digest.hexdigest()


def compare_ledgers(actual, expected):
    """Return a list of human-readable mismatches between two ledgers.

    `expected` is typically loaded from expected_ledger.json; `actual` is
    recomputed from a plan CSV.
    """
    mismatches = []

    def check(label, want, got):
        if want != got:
            mismatches.append(f"{label}: expected {want!r}, actual {got!r}")

    for key in ("schema", "profile", "seed", "row_count", "refund_count"):
        if key in expected:
            check(key, expected[key], actual.get(key))

    expected_totals = expected.get("totals")
    if not isinstance(expected_totals, dict):
        mismatches.append("totals: expected a JSON object")
        expected_totals = {}
    required_totals = ("count", "gross_amount", "refund_amount", "net_amount", "event_id_sum", "order_id_sum")
    for key in sorted(set(required_totals) | set(expected_totals)):
        if key not in actual["totals"]:
            mismatches.append(f"totals.{key}: not produced by this model")
        elif key not in expected_totals:
            mismatches.append(f"totals.{key}: missing from expected ledger")
        else:
            check(f"totals.{key}", expected_totals[key], actual["totals"][key])

    for group in ("by_kind", "by_channel"):
        expected_group = expected.get(group)
        if not isinstance(expected_group, dict):
            mismatches.append(f"{group}: expected a JSON object")
            continue
        actual_group = actual[group]
        if set(expected_group) != set(actual_group):
            mismatches.append(
                f"{group}: expected keys {sorted(expected_group)}, actual keys {sorted(actual_group)}"
            )
        for key in sorted(set(expected_group) & set(actual_group)):
            expected_entry = expected_group[key]
            actual_entry = actual_group[key]
            if not isinstance(expected_entry, dict):
                mismatches.append(f"{group}.{key}: expected a JSON object")
                continue
            for field in ("count", "amount"):
                if field not in expected_entry:
                    mismatches.append(f"{group}.{key}.{field}: missing from expected ledger")
                else:
                    check(f"{group}.{key}.{field}", expected_entry[field], actual_entry[field])

    return mismatches


# ── Subcommands ─────────────────────────────────────────────────────────────
def cmd_generate(args):
    rows = generate_rows(args.profile, args.seed)
    validate_plan_semantics(rows)
    ledger = build_ledger(rows, args.profile, args.seed)

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    plan_path = out_dir / "plan.csv"
    ledger_path = out_dir / "expected_ledger.json"
    write_plan_csv(plan_path, rows)
    write_json_lf(ledger_path, ledger)

    totals = ledger["totals"]
    print(f"generated profile={args.profile} seed={args.seed} rows={len(rows)}")
    print(f"plan={plan_path}")
    print(f"ledger={ledger_path}")
    print(
        "totals: count={count} gross_amount={gross_amount} refund_amount={refund_amount} "
        "net_amount={net_amount} event_id_sum={event_id_sum} order_id_sum={order_id_sum}".format(**totals)
    )
    return 0


def cmd_shard(args):
    if not 1 <= args.shards <= MAX_SHARDS:
        raise ModelError(f"--shards must be between 1 and {MAX_SHARDS}, got {args.shards}")
    rows = load_plan_csv(args.plan)
    chunks = shard_rows(rows, args.shards)

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    removed_stale = 0
    for old in sorted(out_dir.iterdir()):
        if old.is_file() and STALE_SHARD_RE.match(old.name):
            old.unlink()
            removed_stale += 1

    files = []
    for index, chunk in enumerate(chunks):
        name = f"shard_{index:02d}.csv"
        shard_path = out_dir / name
        write_plan_csv(shard_path, chunk)
        files.append(
            {
                "name": name,
                "rows": len(chunk),
                "first_event_id": chunk[0].event_id if chunk else None,
                "last_event_id": chunk[-1].event_id if chunk else None,
                "sha256": sha256_file(shard_path),
            }
        )

    sizes = [len(chunk) for chunk in chunks]
    manifest = {
        "schema": SHARD_MANIFEST_SCHEMA,
        "shard_count": args.shards,
        "total_rows": len(rows),
        "row_count_min": min(sizes) if sizes else 0,
        "row_count_max": max(sizes) if sizes else 0,
        "files": files,
    }
    manifest_path = out_dir / "shard_manifest.json"
    write_json_lf(manifest_path, manifest)

    print(
        f"sharded {len(rows)} rows into {args.shards} shards "
        f"(min_rows={manifest['row_count_min']} max_rows={manifest['row_count_max']}) -> {out_dir}"
    )
    if removed_stale:
        print(f"removed_stale_shards={removed_stale}")
    print(f"manifest={manifest_path}")
    return 0


def cmd_verify(args):
    rows = load_plan_csv(args.plan)
    validate_plan_semantics(rows)
    ledger_profile = DEFAULT_PROFILE
    ledger_seed = None
    expected = None
    if args.ledger:
        expected = load_ledger_json(args.ledger)
        ledger_profile = expected.get("profile", ledger_profile)
        ledger_seed = expected.get("seed")
    actual = build_ledger(rows, ledger_profile, ledger_seed)
    totals = actual["totals"]

    if expected is not None:
        mismatches = compare_ledgers(actual, expected)
        if mismatches:
            print(f"verify FAILED: {len(mismatches)} mismatch(es) against {args.ledger}", file=sys.stderr)
            for item in mismatches:
                print(f"  - {item}", file=sys.stderr)
            return 1
        print(f"verify OK: {args.plan} matches {args.ledger}")

    print(
        "rows={row_count} totals: count={count} gross_amount={gross_amount} refund_amount={refund_amount} "
        "net_amount={net_amount} event_id_sum={event_id_sum} order_id_sum={order_id_sum}".format(
            row_count=actual["row_count"], **totals
        )
    )
    return 0


def build_parser():
    parser = argparse.ArgumentParser(
        prog="ecommerce_order_model.py",
        description="Deterministic order-event plan generator, sharder and verifier (stdlib only).",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    gen = sub.add_parser("generate", help="generate plan.csv and expected_ledger.json")
    gen.add_argument("--out-dir", required=True, help="output directory")
    gen.add_argument("--seed", type=int, default=DEFAULT_SEED, help=f"integer seed (default {DEFAULT_SEED})")
    gen.add_argument(
        "--profile",
        default=DEFAULT_PROFILE,
        choices=sorted(PROFILES),
        help=f"event profile (default {DEFAULT_PROFILE})",
    )
    gen.set_defaults(func=cmd_generate)

    shard = sub.add_parser("shard", help="split a validated plan into balanced shard_XX.csv files")
    shard.add_argument("--plan", required=True, help="input plan CSV")
    shard.add_argument("--shards", required=True, type=int, help=f"shard count, 1..{MAX_SHARDS}")
    shard.add_argument("--out-dir", required=True, help="output directory")
    shard.set_defaults(func=cmd_shard)

    verify = sub.add_parser("verify", help="validate model invariants and optionally compare with a ledger")
    verify.add_argument("--plan", required=True, help="plan CSV to verify")
    verify.add_argument("--ledger", help="expected_ledger.json to compare against")
    verify.set_defaults(func=cmd_verify)
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except ModelError as exc:
        print(f"ecommerce_order_model: error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
