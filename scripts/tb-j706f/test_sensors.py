# SPDX-License-Identifier: GPL-2.0-only
"""Offline fixtures for SensorService inventory comparisons."""
import contextlib
import io
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

if __package__:
    from . import sensors
else:
    import sensors


DUMP = """Sensor Device:
Total 2 h/w sensors, 2 running 0 disabled clients:
0x0a) active-count = 1
Sensor List:
0x0a) Accel  Wakeup | test | ver: 1 | type: android.sensor.accelerometer(1) | flags: 0x1
0x0b) Step | test | ver: 1 | type: android.sensor.step_counter(19) | flags: 0x2
Fusion States:
Recent Sensor events:
Accel  Wakeup: last 3 events
  12:34:56  0.987
another.client: last 8 events
Active sensors:
Step: last 9 events
"""
EMPTY = "No Sensors on the device\ndevInitCheck : -19\n"


class SensorTest(unittest.TestCase):
    def test_count_handles_only_and_redact(self):
        result = sensors.parse(DUMP)
        self.assertEqual(result["unique_handles"], 2)
        self.assertEqual(result["list_hex_fields"], 4)
        self.assertEqual(result["list_flag_fields"], 2)
        self.assertEqual(result["recent_events_by_name"], {"Accel Wakeup": 3})
        for private in ("0x", "12:34", "0.987", "another.client"):
            self.assertNotIn(private, json.dumps(result))

    def test_compare_names_and_types_independently_of_activity(self):
        baseline = sensors.parse(DUMP)
        changed = sensors.parse(DUMP.replace("2 running", "1 running")
                                .replace("3 events", "1 event"))
        result = sensors.compare(baseline, changed)
        self.assertTrue(result["matches_inventory"])
        self.assertEqual(result["hardware_running_current"], 1)
        self.assertNotEqual(result["recent_events_current"], result["recent_events_stock"])
        changed = sensors.parse(DUMP.replace("step_counter", "step_detector"))
        result = sensors.compare(baseline, changed)
        self.assertFalse(result["matches_inventory"])
        self.assertEqual(result["missing"][0]["type"], "android.sensor.step_counter")
        self.assertEqual(result["added"][0]["type"], "android.sensor.step_detector")

    def test_reject_truncated_or_duplicate_rows(self):
        for text in (DUMP.split("Fusion States:")[0], DUMP.replace("0x0b)", "0x0a)"),
                     DUMP.replace("type:", "invalid:"), "Permission Denial"):
            with self.assertRaises(ValueError):
                sensors.parse(text)

    def test_empty_snapshot_is_saved_but_cannot_be_reference(self):
        with TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()), \
                patch.object(sensors.sys, "stdin", io.StringIO(EMPTY)), \
                patch.object(sensors.subprocess, "run") as run:
            path = Path(tmp) / "snapshot"
            self.assertEqual(sensors.main(["--stdin", "--save", str(path)]), 1)
            measured = json.loads(path.read_text())
            self.assertEqual(measured["unique_handles"], 0)
            with self.assertRaises(ValueError):
                sensors.compare(measured, sensors.parse(DUMP))
            run.assert_not_called()

    @patch.object(sensors.subprocess, "run")
    def test_offline_empty_and_unavailable_are_distinct(self, run):
        with TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()) as errors:
            stock, empty, missing = (Path(tmp) / name for name in ("stock", "empty", "missing"))
            with patch.object(sensors.sys, "stdin", io.StringIO(DUMP)):
                self.assertEqual(sensors.main(["--stdin", "--save", str(stock)]), 0)
            with patch.object(sensors.sys, "stdin", io.StringIO(EMPTY)):
                args = ["--stdin", "--compare", str(stock), "--out", str(empty)]
                self.assertEqual(sensors.main(args), 1)
            report = json.loads(empty.read_text())
            self.assertFalse(report["comparison"]["matches_inventory"])
            self.assertEqual(report["current"]["status"], "no_sensors")
            self.assertEqual(report["current"]["unique_handles"], 0)
            self.assertIsNone(report["current"]["hardware_running"])
            failure = io.StringIO("Can't find service: sensorservice")
            with patch.object(sensors.sys, "stdin", failure):
                self.assertEqual(sensors.main(["--stdin", "--save", str(missing)]), 2)
            self.assertEqual(json.loads(errors.getvalue())["status"], "unavailable")
            self.assertFalse(missing.exists())
            with self.assertRaises(SystemExit):
                sensors.main(["--save", str(missing)])
            run.assert_not_called()


if __name__ == "__main__":
    unittest.main()
