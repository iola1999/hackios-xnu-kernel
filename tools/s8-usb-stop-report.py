#!/usr/bin/env python3
"""Decode saved, read-only annibale DWC3 observations. No device transport."""
import argparse
import json
from pathlib import Path


# Addresses are offsets from the DWC3 core at 0x0a600000, not its wrapper.
REGISTERS = {
    "gsnpsid": 0xC120, "dctl": 0xC704, "dsts": 0xC70C,
    "gevntadrlo0": 0xC400, "gevntadrhi0": 0xC404, "gevntsiz0": 0xC408, "gevntcount0": 0xC40C,
}
MAX_CAPTURE = 16384


def uint(value, bits):
    if type(value) is str:
        value = int(value, 16 if value.startswith("0x") else 10)
    if type(value) is not int or not 0 <= value < 1 << bits:
        raise ValueError(f"expected a {bits}-bit unsigned integer")
    return value


def exact_keys(value, fields):
    if not isinstance(value, dict) or value.keys() != set(fields):
        raise ValueError(f"expected fields: {', '.join(fields)}")


def sample(record):
    exact_keys(record, ("tick", *REGISTERS))
    data = {key: uint(record[key], 32) for key in REGISTERS}
    # DWC3 signature protects interpretation of gated/absent MMIO and other IP.
    if data["gsnpsid"] >> 16 != 0x5533 or any(x == 0xFFFFFFFF for x in data.values()):
        raise ValueError("invalid DWC3 signature or unreadable registers")
    running = bool(data["dctl"] & (1 << 31))
    halted = bool(data["dsts"] & (1 << 22))
    ring0 = {
        "address": f'0x{data["gevntadrhi0"]:08x}{data["gevntadrlo0"]:08x}',
        "size": data["gevntsiz0"] & 0xFFFF,
        "masked": bool(data["gevntsiz0"] & (1 << 31)),
        "pending_bytes": data["gevntcount0"] & 0xFFFC,
    }
    return {"tick": uint(record["tick"], 64), "raw": data, "run_stop": running,
            "halted": halted, "event_ring0": ring0}


def report(capture):
    exact_keys(capture, ("board", "stop_status", "before", "after"))
    if capture["board"] != "annibale":
        raise ValueError("only annibale captures are supported")
    before = sample(capture["before"])
    if not isinstance(capture["after"], list) or len(capture["after"]) > 2:
        raise ValueError("expected 0–2 post-Stop samples")
    after = [sample(s) for s in capture["after"]]
    status = capture["stop_status"]
    if status is not None:
        status = uint(status, 64)
    elif after:
        raise ValueError("post-Stop samples require a recorded firmware return")
    ticks = [before["tick"], *(s["tick"] for s in after)]
    if any(a >= b for a, b in zip(ticks, ticks[1:])):
        raise ValueError("capture ticks must strictly increase")
    if any(s["raw"]["gsnpsid"] != before["raw"]["gsnpsid"] for s in after):
        raise ValueError("DWC3 core ID changed within capture")

    observations = []
    if status is None:
        observations.append("firmware-return-unobserved")
    elif status & (1 << 63):
        observations.append("firmware-return-error")
    elif status:
        observations.append("firmware-return-warning")
    else:
        observations.append("firmware-return-success")
    if not before["run_stop"] or before["halted"]:
        observations.append("running-baseline-not-observed")
    if len(after) != 2:
        observations.append("post-stop-samples-incomplete")
    if after:
        if any(s["run_stop"] for s in after):
            observations.append("run-stop-still-set")
        if len(after) == 2 and all(s["halted"] and not s["run_stop"] for s in after):
            observations.append("halted-observed")
        else:
            observations.append("halt-not-confirmed")
        if any(s["event_ring0"]["pending_bytes"] for s in after):
            observations.append("event-ring0-pending")
        if any(not s["event_ring0"]["masked"] for s in after):
            observations.append("event-ring0-interrupt-not-masked")
        if len(after) == 2 and after[0]["event_ring0"] != after[1]["event_ring0"]:
            observations.append("event-ring0-changed-between-samples")
    return {"board": "annibale", "stop_status": status, "before": before, "after": after,
            "observations": observations, "irq_ownership": "unverified", "smmu_ownership": "unverified",
            "dma_release": "unverified", "recovery": "unverified"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path, help="local JSON capture; no live reads")
    args = parser.parse_args()
    try:
        with args.capture.open("rb") as stream:
            payload = stream.read(MAX_CAPTURE + 1)
        if len(payload) > MAX_CAPTURE:
            raise ValueError("capture exceeds 16 KiB")
        result = report(json.loads(payload))
    except (OSError, ValueError, RecursionError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
