#!/usr/bin/env python3
"""Exercise the offline S8 report with synthetic register observations."""
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "s8-usb-stop-report.py"
report = runpy.run_path(str(SCRIPT))["report"]


def regs(tick, dctl=0, dsts=0x400000, count=0, size=0x80001000):
    return {"tick": tick, "gsnpsid": "0x5533300a", "dctl": dctl, "dsts": dsts,
            "gevntadrlo0": 0x1234000, "gevntadrhi0": 3, "gevntsiz0": size, "gevntcount0": count}


def capture(*samples, status=0):
    return {"board": "annibale", "stop_status": status,
            "before": regs(10, dctl=0x80000000, dsts=0), "after": list(samples)}


class ReportTests(unittest.TestCase):
    def test_success_does_not_imply_halt(self):
        result = report(capture(regs(20, dctl=0x80000000, dsts=0), regs(30, dsts=0)))
        self.assertIn("firmware-return-success", result["observations"])
        self.assertIn("run-stop-still-set", result["observations"])
        self.assertIn("halt-not-confirmed", result["observations"])
        self.assertNotIn("halted-observed", result["observations"])

    def test_halted_with_events(self):
        result = report(capture(regs(20, count=0x8000000C), regs(30, size=0x1000)))
        self.assertEqual(result["after"][0]["event_ring0"], {
            "address": "0x0000000301234000", "size": 4096, "masked": True, "pending_bytes": 12,
        })
        self.assertIn("halted-observed", result["observations"])
        self.assertIn("event-ring0-pending", result["observations"])
        self.assertIn("event-ring0-interrupt-not-masked", result["observations"])
        self.assertIn("event-ring0-changed-between-samples", result["observations"])

    def test_stable_halt_lacks_ownership(self):
        result = report(capture(regs(20), regs(30)))
        self.assertEqual(result["observations"], ["firmware-return-success", "halted-observed"])
        for key in ("irq_ownership", "smmu_ownership", "dma_release", "recovery"):
            self.assertEqual(result[key], "unverified")
        self.assertNotIn("takeover_ready", result)

    def test_missing_samples_and_errors(self):
        self.assertIn("firmware-return-unobserved", report(capture(status=None))["observations"])
        self.assertIn("firmware-return-error", report(capture(status="0x8000000000000007"))["observations"])
        self.assertIn("firmware-return-warning", report(capture(status=1))["observations"])
        single = report(capture(regs(20)))["observations"]
        self.assertIn("post-stop-samples-incomplete", single)
        self.assertNotIn("halted-observed", single)
        with self.assertRaises(ValueError):
            report(capture(regs(20), status=None))

    def test_reject_invalid_registers_and_phase(self):
        for sample in (regs(10), dict(regs(20), gsnpsid=0), dict(regs(20), gsnpsid=0x5533300B),
                       dict(regs(20), dsts=0xFFFFFFFF),
                       dict(regs(20), dctl=True), dict(regs(20), gevntcount0=1 << 32)):
            with self.subTest(sample=sample), self.assertRaises(ValueError):
                report(capture(sample))
        for invalid in (dict(capture(), board="pagani"), dict(capture(), irq_ownership="released")):
            with self.assertRaises(ValueError):
                report(invalid)

    def test_cli_saved_capture_and_size_limit(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "capture.json"
            path.write_text(json.dumps(capture(regs(20), regs(30))))
            command = [sys.executable, str(SCRIPT), str(path)]
            output = subprocess.run(command, check=True, capture_output=True, text=True, timeout=5)
            self.assertEqual(json.loads(output.stdout)["smmu_ownership"], "unverified")
            path.write_bytes(b" " * 16385)
            output = subprocess.run(command, capture_output=True, text=True, timeout=5)
            self.assertEqual(output.returncode, 2)
            self.assertIn("capture exceeds 16 KiB", output.stderr)


if __name__ == "__main__":
    unittest.main()
