#!/usr/bin/env python3
"""Check a logger run for tampering (STRIDE R, security review finding 1).

1. Hash chain: every record's "prev_hash" must equal SHA-256 of the previous line of the same
   kind (readings / events), across hour_00 ... hour_NN. Reports the first broken line.
   On its own this only catches clumsy edits: there is no secret in it, so someone who edits a
   line can recompute every hash after it. That is what the signatures are for.
2. Signatures: the base station signs every important line it prints (boot, rx, state, fan,
   reject, alert, mode, cloud status, heartbeat, summary) with ES256 and prints a {"type":"sig"}
   line after it. Signatures are checked ONLY against the public keys pinned in
   host/trusted_log_keys.json (committed to git), never against a key found in the log, so a
   forger can't swap in their own key. Every line of a signed type must carry a valid signature
   from a pinned key; a missing one fails the run.
3. Derived fields: the logger stores a parsed copy of each line ("msg" / "reading") next to the
   signed raw text; they must match the raw line.
4. Base-station counters (signed heartbeats, every 10 s): consecutive heartbeats from the same
   boot must be <= 25 s apart (a bigger gap = signed lines removed), and the rx_count they report
   must match the number of rx lines logged between them (a removed or invented reading shows up).

Limits: cutting lines off the very END of a run isn't detectable (nothing signed follows them);
the PC timestamps aren't signed (the base's own uptime ms in each line is); a signing key read
out of a stolen base station (software key, NVS not encrypted) could sign forgeries. See
docs/security.md.

Usage:
    host/.venv/bin/python host/verify_logs.py                   # newest run in logs/
    host/.venv/bin/python host/verify_logs.py logs/run_2026...  # a specific run
    host/.venv/bin/python host/verify_logs.py --pin             # trust the key(s) this run's base
                                                                # announced (do once, on a run you
                                                                # watched yourself, then commit)
    host/.venv/bin/python host/verify_logs.py --allow-unsigned  # runs from before log signing
Exit code 0 = intact, 1 = tampering / bad or missing signature found, 2 = bad input.
"""
import argparse
import hashlib
import json
import sys
from bisect import bisect_left, bisect_right
from datetime import date, datetime
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
TRUSTED = Path(__file__).resolve().parent / "trusted_log_keys.json"

# Line types the base station prints through printSigned()/emitLine() (base-station/include/guard_atecc.h).
SIGNED_TYPES = {"boot", "rx", "state", "fan", "reject", "alert", "mode", "cloud", "heartbeat", "summary"}
HEARTBEAT_MAX_GAP_MS = 25000   # heartbeat every 10 s; allow one lost line + slack


def genesis(run_name, kind):
    return hashlib.sha256(f"{run_name}/{kind}".encode()).hexdigest()


def needs_sig(m):
    if not isinstance(m, dict) or m.get("type") not in SIGNED_TYPES:
        return False
    return not (m["type"] == "cloud" and m.get("event") == "config")   # config line is printed unsigned


def parse_raw(raw):
    if not isinstance(raw, str) or not raw.lstrip().startswith("{"):
        return None
    try:
        return json.loads(raw)
    except json.JSONDecodeError:
        return None


def check_chain(run: Path, kind: str):
    prev = genesis(run.name, kind)
    n, records = 0, []
    for hour in sorted(run.glob("hour_*")):
        f = hour / f"{kind}.json"
        if not f.exists():
            continue
        for i, line in enumerate(f.read_text(encoding="utf-8").splitlines(), 1):
            where = f"{f.relative_to(run)}:{i}"
            try:
                rec = json.loads(line)
            except json.JSONDecodeError:
                return False, n, f"{where}: not valid JSON (edited?)", records
            if rec.get("prev_hash") != prev:
                return False, n, f"{where}: prev_hash mismatch (this line or the one before it was edited, inserted or removed)", records
            prev = hashlib.sha256(line.encode()).hexdigest()
            records.append((where, kind, rec))
            n += 1
    return True, n, None, records


def verify_sig(pub_hex: str, digest: bytes, sig: bytes) -> bool:
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec, utils
    key = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), b"\x04" + bytes.fromhex(pub_hex))
    der = utils.encode_dss_signature(int.from_bytes(sig[:32], "big"), int.from_bytes(sig[32:], "big"))
    try:
        key.verify(der, digest, ec.ECDSA(utils.Prehashed(hashes.SHA256())))
        return True
    except InvalidSignature:
        return False


def kid_of(pub_hex):
    return hashlib.sha256(bytes.fromhex(pub_hex)).hexdigest()[:8]


def load_trusted():
    if not TRUSTED.exists():
        return {}
    keys = json.loads(TRUSTED.read_text(encoding="utf-8")).get("keys", [])
    return {kid_of(k["pubkey"]): k for k in keys}


def pin_keys(records):
    trusted = load_trusted()
    found = {}
    for where, _, r in records:
        m = parse_raw(r.get("raw"))
        if isinstance(m, dict) and m.get("type") == "pubkey" and m.get("pubkey"):
            found[kid_of(m["pubkey"])] = (where, m)
    if not found:
        print("  --pin: no {\"type\":\"pubkey\"} line in this run (did the logger see the base station boot?)")
        return 2
    data = json.loads(TRUSTED.read_text(encoding="utf-8")) if TRUSTED.exists() else {"keys": []}
    for kid, (where, m) in found.items():
        if kid in trusted:
            print(f"  --pin: key {kid} ({m.get('source')}) already trusted")
            continue
        data["keys"].append({"kid": kid, "source": m.get("source", "atecc"), "atecc_serial": m.get("atecc_serial"),
                             "pubkey": m["pubkey"], "pinned": date.today().isoformat(), "from": where})
        print(f"  --pin: trusted key {kid} ({m.get('source', 'atecc')}) from {where}")
    TRUSTED.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    print(f"  wrote {TRUSTED.relative_to(REPO)}: commit it, so the key is fixed in git history")
    return 0


def check_derived(records, problems):
    """The parsed copies the logger stores next to "raw" must match it (they aren't signed)."""
    try:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        from logger import classify
    except Exception:   # pyserial missing etc.: compare only the msg copies
        classify = None
    for where, _, r in records:
        m = parse_raw(r.get("raw"))
        if "msg" in r and r["msg"] != m:
            problems.append(f"{where}: parsed copy (msg) differs from the raw line")
        if "reading" in r and classify is not None and m is not None and classify(m)[1] != r["reading"]:
            problems.append(f"{where}: parsed copy (reading) differs from the raw line")


def check_heartbeats(records, problems):
    """Signed heartbeats: no big gaps, and rx_count matches the rx lines logged in between."""
    events = [(pc_time(r["timestamp"]), parse_raw(r.get("raw")), where) for where, kind, r in records if kind == "events"]
    rx = sorted((pc_time(r["timestamp"]), m["rx_ms"]) for _, kind, r in records if kind == "readings"
                for m in [parse_raw(r.get("raw"))]
                if isinstance(m, dict) and m.get("type") == "rx" and not m.get("simulated") and "rx_ms" in m)
    rx_t = [t for t, _ in rx]
    prev = None
    for ts, m, where in events:
        if not isinstance(m, dict):
            continue
        if m.get("type") == "boot":
            prev = None
            continue
        if m.get("type") != "heartbeat":
            continue
        if not all(isinstance(m.get(k), int) for k in ("uptime_ms", "rx_count")):
            problems.append(f"{where}: heartbeat line corrupted (serial noise?), skipped in the heartbeat check")
            continue
        if prev is not None:
            pts, pm, pwhere = prev
            gap = m["uptime_ms"] - pm["uptime_ms"]
            if gap < 0:
                prev = None   # base rebooted without the logger seeing the boot line
            else:
                if gap > HEARTBEAT_MAX_GAP_MS:
                    problems.append(f"{pwhere} -> {where}: no signed heartbeat for {gap / 1000:.0f} s (lines removed?)")
                # rx_ms and uptime_ms are the same boot's millis(); the PC time window only keeps
                # rx lines of other boots (millis() restarts at 0) out of the count.
                lo, hi = bisect_left(rx_t, pts - 2.0), bisect_right(rx_t, ts + 2.0)
                n = sum(1 for _, ms in rx[lo:hi] if pm["uptime_ms"] < ms <= m["uptime_ms"])
                want = m.get("rx_count", 0) - pm.get("rx_count", 0)
                if n != want:
                    problems.append(f"{pwhere} -> {where}: base counted {want} received packet(s), log has {n} rx line(s)")
        prev = (ts, m, where)


def pc_time(s):
    return datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run", nargs="?", help="run folder (default: newest logs/run_*)")
    ap.add_argument("--pin", action="store_true", help="add the signing key(s) announced in this run to host/trusted_log_keys.json")
    ap.add_argument("--allow-unsigned", action="store_true", help="don't fail on unsigned lines (runs from before log signing)")
    a = ap.parse_args()

    run = Path(a.run) if a.run else max((REPO / "logs").glob("run_*"), default=None)
    if not run or not run.is_dir():
        print("no run folder found")
        return 2
    print(f"run: {run}")

    ok_all, records = True, []
    for kind in ("readings", "events"):
        ok, n, err, recs = check_chain(run, kind)
        records += recs
        print(f"  {kind:8s} chain: {'OK' if ok else 'BROKEN'}  ({n} lines verified)" + (f"\n    -> {err}" if err else ""))
        ok_all &= ok

    if a.pin:
        if not ok_all:
            print("  --pin refused: the hash chain is broken, pin from a clean run")
            return 1
        return pin_keys(records)

    trusted = load_trusted()
    problems = []
    check_derived(records, problems)

    # Signatures: a multiset of (sha256 -> valid signatures), each consumed by one signed line.
    sig_ok, bad_sigs, untrusted = {}, 0, set()
    for where, _, r in records:
        m = parse_raw(r.get("raw"))
        if not (isinstance(m, dict) and m.get("type") == "sig"):
            continue
        d, s, kid = m.get("sha256", ""), m.get("sig"), m.get("kid")
        keys = [trusted[kid]] if kid in trusted else ([] if kid else list(trusted.values()))
        if kid and kid not in trusted:
            untrusted.add(kid)
        try:
            valid = bool(s) and any(verify_sig(k["pubkey"], bytes.fromhex(d), bytes.fromhex(s)) for k in keys)
        except (ValueError, TypeError):  # corrupted serial line: not hex -> invalid, don't crash the audit
            valid = False
        if valid:
            sig_ok[d] = sig_ok.get(d, 0) + 1
        else:
            bad_sigs += 1
            problems.append(f"{where}: signature invalid, failed, or from an untrusted key")

    signed = unsigned = 0
    unsigned_where = []
    for where, _, r in records:
        m = parse_raw(r.get("raw"))
        if not needs_sig(m):
            continue
        d = hashlib.sha256(r["raw"].encode()).hexdigest()
        if sig_ok.get(d, 0) > 0:
            sig_ok[d] -= 1
            signed += 1
        else:
            unsigned += 1
            unsigned_where.append(where)

    if not trusted:
        print(f"  signatures: no pinned keys in {TRUSTED.relative_to(REPO)} (run once with --pin on a run you trust)")
    if untrusted:
        print(f"  signatures: key(s) {', '.join(sorted(untrusted))} in this run are NOT pinned")
    print(f"  signatures: {signed} lines signed + valid, {unsigned} unsigned, {bad_sigs} bad signature lines")
    if unsigned:
        msg = f"{unsigned} line(s) that the base station signs have no valid signature, first at {unsigned_where[0]}"
        if a.allow_unsigned:
            print(f"    (ignored, --allow-unsigned) {msg}")
        else:
            problems.append(msg + " (edited, inserted, or from before log signing: then use --allow-unsigned)")

    check_heartbeats(records, problems)

    for p in problems[:30]:
        print(f"    -> {p}")
    if len(problems) > 30:
        print(f"    ... and {len(problems) - 30} more")
    ok_all &= not problems
    print("RESULT: intact" if ok_all else "RESULT: TAMPERING DETECTED (or lines lost; see above)")
    return 0 if ok_all else 1


if __name__ == "__main__":
    sys.exit(main())
