#!/usr/bin/env python3
"""Check a logger run for tampering (STRIDE R).

1. Hash chain: every record's "prev_hash" must equal SHA-256 of the previous line of the same
   kind (readings / events), across hour_00 ... hour_NN. Reports the first broken line.
2. ATECC608A signatures (once the chip is provisioned): every {"type":"sig"} line must name the
   SHA-256 of a line the base station printed and carry a valid ES256 signature from the
   public key in the {"type":"pubkey"} line (or --pubkey).

Limits: deleting lines from the END of the newest file is not detectable from the chain alone
(nothing follows them); signed heartbeats/sig lines narrow that window once signing is on.

Usage:
    host/.venv/bin/python host/verify_logs.py                   # newest run in logs/
    host/.venv/bin/python host/verify_logs.py logs/run_2026...  # a specific run
    host/.venv/bin/python host/verify_logs.py --pubkey <128 hex X||Y>
Exit code 0 = intact, 1 = tampering / bad signature found, 2 = bad input.
"""
import argparse
import hashlib
import json
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent


def genesis(run_name, kind):
    return hashlib.sha256(f"{run_name}/{kind}".encode()).hexdigest()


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
            records.append((where, rec))
            n += 1
    return True, n, None, records


def verify_sig(point: bytes, digest: bytes, sig: bytes) -> bool:
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec, utils
    key = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), point)
    der = utils.encode_dss_signature(int.from_bytes(sig[:32], "big"), int.from_bytes(sig[32:], "big"))
    try:
        key.verify(der, digest, ec.ECDSA(utils.Prehashed(hashes.SHA256())))
        return True
    except InvalidSignature:
        return False


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run", nargs="?", help="run folder (default: newest logs/run_*)")
    ap.add_argument("--pubkey", help="ATECC public key, 128 hex chars (X||Y); default: from the log")
    a = ap.parse_args()

    run = Path(a.run) if a.run else max((REPO / "logs").glob("run_*"), default=None)
    if not run or not run.is_dir():
        print("no run folder found")
        return 2
    print(f"run: {run}")

    ok_all, all_records = True, []
    for kind in ("readings", "events"):
        ok, n, err, recs = check_chain(run, kind)
        all_records += recs
        print(f"  {kind:8s} chain: {'OK' if ok else 'BROKEN'}  ({n} lines verified)" + (f"\n    -> {err}" if err else ""))
        ok_all &= ok

    # Signatures
    lines_by_hash = {hashlib.sha256(r["raw"].encode()).hexdigest(): (w, r["raw"]) for w, r in all_records if "raw" in r}
    pub = a.pubkey
    if not pub:
        for _, r in all_records:
            m = r.get("msg") or {}
            if m.get("type") == "pubkey":
                pub = m["pubkey"]
    sigs = [(w, r["msg"]) for w, r in all_records if (r.get("msg") or {}).get("type") == "sig"]
    if not sigs:
        print("  signatures: none in this run (ATECC608A not provisioned yet -> logs are hash-chained only)")
    elif not pub:
        print(f"  signatures: {len(sigs)} found but no public key (pass --pubkey)")
        ok_all = False
    else:
        point = b"\x04" + bytes.fromhex(pub)
        good = bad = 0
        for w, m in sigs:
            d = m.get("sha256", "")
            if d not in lines_by_hash or not m.get("sig") or not verify_sig(point, bytes.fromhex(d), bytes.fromhex(m["sig"])):
                bad += 1
                print(f"    INVALID signature at {w} (signed line missing, altered, or forged)")
            else:
                good += 1
        print(f"  signatures: {good} valid, {bad} invalid (pubkey {pub[:16]}...)")
        ok_all &= bad == 0

    print("RESULT: intact" if ok_all else "RESULT: TAMPERING DETECTED")
    return 0 if ok_all else 1


if __name__ == "__main__":
    sys.exit(main())
