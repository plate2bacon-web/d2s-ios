#!/usr/bin/env python3
"""Host unit tests for Scion-style Galaxy Note10+ (d2s) partition & identity safety guards."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import d2s_flash_guard as g


def sample_d2s_map() -> dict[str, str]:
    return {
        "efs": "/dev/block/sda3",
        "sec_efs": "/dev/block/sda4",
        "cpefs": "/dev/block/sda5",
        "up_param": "/dev/block/sda8",
        "boot": "/dev/block/sda15",
        "recovery": "/dev/block/sda16",
        "radio": "/dev/block/sda17",
        "dtb": "/dev/block/sda18",
        "dtbo": "/dev/block/sda19",
        "system": "/dev/block/sda26",
        "vendor": "/dev/block/sda27",
        "userdata": "/dev/block/sda32",
        "iosroot": "/dev/block/sda33",
    }


class TestD2SFlashGuard(unittest.TestCase):
    def test_valid_n975f_identity(self):
        ok, _ = g.validate_device_identity({
            "ro.product.model": "SM-N975F",
            "ro.product.device": "d2s",
            "ro.boot.bootloader": "N975FXXS8HWI1",
        })
        self.assertTrue(ok)

    def test_refuses_snapdragon_note10plus(self):
        ok, msg = g.validate_device_identity({
            "ro.product.model": "SM-N975U",
            "ro.product.device": "d2q",
            "ro.boot.bootloader": "N975USQS8GWH1",
        })
        self.assertFalse(ok)
        self.assertIn("N975F", msg)

    def test_refuses_other_exynos_phone(self):
        ok, _ = g.validate_device_identity({
            "ro.product.model": "SM-G960F",
            "ro.product.device": "starlte",
            "ro.boot.bootloader": "G960FXXUHFVG4",
        })
        self.assertFalse(ok)

    def test_allows_only_boot_and_iosroot(self):
        mp = sample_d2s_map()
        ok_b, dev_b, _ = g.validate_partition_map(mp, "boot")
        self.assertTrue(ok_b)
        self.assertEqual(dev_b, "/dev/block/sda15")

        ok_r, dev_r, _ = g.validate_partition_map(mp, "iosroot")
        self.assertTrue(ok_r)
        self.assertEqual(dev_r, "/dev/block/sda33")

    def test_refuses_every_protected_partition_by_name(self):
        mp = sample_d2s_map()
        for bad in ("efs", "sec_efs", "cpefs", "recovery", "radio", "userdata", "system", "dtb", "up_param"):
            ok, _, msg = g.validate_partition_map(mp, bad)
            self.assertFalse(ok, f"Failed to refuse {bad}")
            self.assertIn("REFUSED", msg)

    def test_refuses_bent_symlink_aliasing_protected_device(self):
        # Even if 'boot' symlink were bent to point at EFS or RECOVERY block device, guard MUST refuse!
        mp = sample_d2s_map()
        mp["boot"] = mp["efs"]
        ok, _, msg = g.validate_partition_map(mp, "boot")
        self.assertFalse(ok)
        self.assertIn("aliases", msg)

        mp2 = sample_d2s_map()
        mp2["iosroot"] = mp2["userdata"]
        ok2, _, msg2 = g.validate_partition_map(mp2, "iosroot")
        self.assertFalse(ok2)
        self.assertIn("aliases", msg2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
