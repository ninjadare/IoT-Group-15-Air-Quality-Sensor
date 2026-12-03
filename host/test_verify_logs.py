#!/usr/bin/env python3
"""Self-test for verify_logs.py (security review finding 1), no hardware needed.

Simulates a signed base station (P-256 key, same line + sig format as guard_atecc.h), logs it
with logger.py's own HourlyLog, pins the key in a temporary trusted-keys file, then replays the
reviewers' attack and a few others. Each attack recomputes the whole hash chain afterwards, as
a real forger would, so only the signatures / counters can catch it.

    host/.venv/bin/python host/test_verify_logs.py
"""
import contextlib
import hashlib
import io
import json
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import verify_logs as V                                               # noqa: E402
from logger import HourlyLog, classify, now_iso                      # noqa: E402
from cryptography.hazmat.primitives import hashes                    # noqa: E402
from cryptography.hazmat.primitives.asymmetric import ec, utils      # noqa: E402

KEY = ec.generate_private_key(ec.SECP256R1())
PUB = KEY.public_key().public_numbers()
PUB_HEX = PUB.x.to_bytes(32, "big").hex() + PUB.y.to_bytes(32, "big").hex()
KID = hashlib.sha256(bytes.fromhex(PUB_HEX)).hexdigest()[:8]


def sig_line(line, key=KEY, kid=KID):
    d = hashlib.sha256(line.encode()).digest()
    r, s = utils.decode_dss_signature(key.sign(d, ec.ECDSA(utils.Prehashed(hashes.SHA256()))))
    return json.dumps({"type": "sig", "kid": kid, "sha256": d.hex(), "alg": "ES256",
                       "sig": r.to_bytes(32, "big").hex() + s.to_bytes(32, "big").hex()}, separators=(",", ":"))


def base_output():
    """Serial lines of a short session: boot, readings, a CRITICAL episode, heartbeats."""
    out, rx = [], 0
    def signed(o):
        line = json.dumps(o, separators=(",", ":"))
        out.extend([line, sig_line(line)])
    signed({"type": "boot", "fw": "test", "reset_reason": "power_on", "log_sign": {"on": True, "source": "soft", "kid": KID}})
    out.append(json.dumps({"type": "pubkey", "alg": "ES256", "source": "soft", "kid": KID, "pubkey": PUB_HEX}))
    voc = [90, 95, 160, 340, 120, 95]
    state = "NO_DATA"
    for i, v in enumerate(voc):
        ms = 10000 * (i + 1) - 500
        new = "CRITICAL" if v >= 300 else "WARNING" if v >= 150 else "NORMAL"
        if new != state:
            signed({"type": "state", "from": state, "to": new, "metric": "voc_index", "value": v, "source": "lora", "fan": new != "NORMAL"})
            state = new
        rx += 1
        signed({"type": "rx", "rx_ms": ms, "rssi": -40, "snr": 9, "len": 120, "auth": True, "boot": 7, "state": state,
                "fan": state != "NORMAL", "payload": {"node": "01", "seq": i, "voc_index": v, "sensor": "sgp41", "status": "ok"}})
        signed({"type": "heartbeat", "uptime_ms": 10000 * (i + 1), "rx_count": rx, "state": state})
    return out


def write_run(root, lines):
    log = HourlyLog(root)
    for line in lines:
        msg = json.loads(line)
        kind, reading = classify(msg)
        rec = {"timestamp": now_iso(), "raw": line}
        rec["reading" if reading is not None else "msg"] = reading if reading is not None else msg
        log.write(kind, rec)
    return log.dir


def run_verify(run, *args):
    buf = io.StringIO()
    sys.argv = ["verify_logs.py", str(run), *args]
    with contextlib.redirect_stdout(buf):
        rc = V.main()
    return rc, buf.getvalue()


def rechain(run):
    """What a forger does after editing: recompute every prev_hash so the chain is 'intact'."""
    for kind in ("readings", "events"):
        prev = V.genesis(run.name, kind)
        for f in sorted(run.glob(f"hour_*/{kind}.json")):
            out = []
            for line in f.read_text().splitlines():
                rec = json.loads(line)
                rec["prev_hash"] = prev
                line = json.dumps(rec, separators=(",", ":"))
                prev = hashlib.sha256(line.encode()).hexdigest()
                out.append(line)
            f.write_text("\n".join(out) + "\n")


def edit(run, kind, fn):
    f = sorted(run.glob(f"hour_*/{kind}.json"))[0]
    lines = [json.loads(l) for l in f.read_text().splitlines()]
    lines = fn(lines)
    f.write_text("\n".join(json.dumps(r, separators=(",", ":")) for r in lines) + "\n")
    rechain(run)


def critical_to_normal(recs):
    for r in recs:
        if '"to":"CRITICAL"' in r["raw"]:
            r["raw"] = r["raw"].replace('"to":"CRITICAL"', '"to":"NORMAL"')
            r["msg"] = json.loads(r["raw"])
    return recs


def critical_to_normal_resigned(recs):
    """Edit + re-sign with the forger's own key, and announce that key in a pubkey line."""
    fk = ec.generate_private_key(ec.SECP256R1())
    n = fk.public_key().public_numbers()
    fhex = n.x.to_bytes(32, "big").hex() + n.y.to_bytes(32, "big").hex()
    fkid = hashlib.sha256(bytes.fromhex(fhex)).hexdigest()[:8]
    out = []
    for r in recs:
        if r.get("msg", {}).get("type") == "pubkey":
            r["raw"] = r["raw"].replace(PUB_HEX, fhex).replace(KID, fkid)
            r["msg"] = json.loads(r["raw"])
        elif r.get("msg", {}).get("type") == "sig":
            continue
        elif '"to":"CRITICAL"' in r["raw"]:
            r["raw"] = r["raw"].replace('"to":"CRITICAL"', '"to":"NORMAL"')
            r["msg"] = json.loads(r["raw"])
        out.append(r)
        if r.get("msg", {}).get("type") in V.SIGNED_TYPES:
            s = sig_line(r["raw"], fk, fkid)
            out.append({"timestamp": r["timestamp"], "raw": s, "msg": json.loads(s)})
    return out


def delete_critical_reading(recs):
    return [r for r in recs if r.get("reading", {}).get("voc_index") != 340]


def edit_parsed_copy_only(recs):
    for r in recs:
        if r.get("reading", {}).get("voc_index") == 340:
            r["reading"]["voc_index"] = 99
    return recs


def main():
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        V.TRUSTED = Path(tmp) / "trusted_log_keys.json"
        V.REPO = Path(tmp)
        lines = base_output()

        def fresh():
            return write_run(Path(tmp) / "logs", lines)

        run = fresh()
        rc, out = run_verify(run)
        print(f"{'ok ' if rc == 1 else 'BAD'} unpinned key is not trusted -> exit {rc}")
        failures += rc != 1
        rc, out = run_verify(run, "--pin")
        print(f"{'ok ' if rc == 0 else 'BAD'} --pin trusts the announced key -> exit {rc}")
        failures += rc != 0

        cases = [
            ("untouched run verifies", None, None, 0),
            ("CRITICAL -> NORMAL edit + rechained (Team 14's attack)", "events", critical_to_normal, 1),
            ("same edit, re-signed with the forger's own key + pubkey line", "events", critical_to_normal_resigned, 1),
            ("CRITICAL reading deleted + rechained", "readings", delete_critical_reading, 1),
            ("only the parsed copy edited + rechained", "readings", edit_parsed_copy_only, 1),
        ]
        for name, kind, fn, want in cases:
            import time; time.sleep(1.1)      # new run folder name (second resolution)
            run = fresh()
            if fn:
                edit(run, kind, fn)
            rc, out = run_verify(run)
            ok = rc == want
            failures += not ok
            why = next((l.strip() for l in out.splitlines() if l.strip().startswith("->")), "")
            print(f"{'ok ' if ok else 'BAD'} {name} -> exit {rc}  {why[:110]}")
    print("ALL PASSED" if not failures else f"{failures} FAILED")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
