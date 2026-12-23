#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check factory file validation without using a headset's data."""

import json
from pathlib import Path
import runpy
import unittest

check = runpy.run_path(str(Path(__file__).with_name("fetch-camera-libs.py")))["check_calibration"]


class CameraCalibration(unittest.TestCase):
    def setUp(self):
        self.cameras = [{
            "Id": str(index),
            "SensorType": "OV7251",
            "ImageSize": [640, 480],
            "Projection": {"Model": "PinholeSymmetric", "Coefficients": [190, 320, 240]},
            "Distortion": {"Model": "Fisheye62", "Coefficients": [0] * 8},
            "DeviceFromCamera": [1, 0, 0, index / 100, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
        } for index in range(4)]
        self.doc = {"Metadata": {"Source": "Factory"}, "Device": {"SerialNumber": "fixture"},
                    "CameraCalibration": self.cameras}

    def validate(self, serial="fixture"):
        check(json.dumps(self.doc).encode(), serial)

    def test_valid(self):
        self.validate()

    def test_wrong_device(self):
        self.assertRaises(ValueError, self.validate, "other")

    def test_duplicate(self):
        self.cameras[2]["Id"] = "1"
        self.assertRaises(ValueError, self.validate)

    def test_nonfinite(self):
        self.cameras[3]["Distortion"]["Coefficients"][1] = float("nan")
        self.assertRaises(ValueError, self.validate)

    def test_bad_axes(self):
        for x in (0, -1, 1.2):
            self.cameras[0]["DeviceFromCamera"][0] = x
            self.assertRaises(ValueError, self.validate)


if __name__ == "__main__":
    unittest.main()
