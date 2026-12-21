"""The LED policy contract stays aligned across overlay, lint, docs, and
acceptance rows (VS-HS-04).

The committed overlay enables the optional status LED by default on the
provisional GPIO10 active-high pin (docs/10-operations-and-diagnostics.md).
A local overlay may disable or remove it.  These tests protect the file
contract and the T6/T6b acceptance rows; they do not prove hardware
behaviour.
"""

import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[3]
OVERLAY = ROOT / "boards" / "esp32s3_devkitc_procpu.overlay"
LINT = ROOT / "scripts" / "lint-contract.sh"
README = ROOT / "README.md"
ACCEPTANCE = ROOT / "docs" / "09-acceptance-procedure.md"


class LedPolicyContractTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for path in (OVERLAY, LINT, README, ACCEPTANCE):
            if not path.is_file():
                raise AssertionError("missing %s" % path)
        cls.overlay = OVERLAY.read_text(encoding="utf-8")
        cls.lint = LINT.read_text(encoding="utf-8")
        cls.readme = README.read_text(encoding="utf-8")
        cls.acceptance = ACCEPTANCE.read_text(encoding="utf-8")

    def test_overlay_keeps_default_enabled_provisional_led(self):
        self.assertIn("esp-ppp-led = &esp_ppp_led;", self.overlay)
        match = re.search(
            r"esp_ppp_led:\s*led_0\s*\{(?P<body>.*?)\};",
            self.overlay, re.DOTALL)
        self.assertIsNotNone(match, "missing esp_ppp_led node")
        body = match.group("body")
        self.assertIn('status = "okay";', body)
        self.assertIn("GPIO_ACTIVE_HIGH", body)
        self.assertIn("PROVISIONAL pin: verify against board docs", body)
        self.assertIn("enabled by default", body)
        self.assertIn("local overlay", body)
        self.assertNotIn("Optional LED: enable in a local overlay when wired.",
                         self.overlay)

    def test_lint_script_removes_disabled_led_contract(self):
        self.assertNotIn("must stay disabled", self.lint)
        self.assertNotIn("LED is off in the build overlay", self.lint)
        self.assertNotIn("# overlay=", self.lint)
        self.assertNotIn("/esp_ppp_led[[:space:]]*:", self.lint)
        self.assertIn("GPIO_ACTIVE_", self.lint)
        self.assertIn("PASS contract lint", self.lint)

    def test_readme_documents_default_enabled_and_local_disable(self):
        self.assertIn("committed overlay enables it by default", self.readme)
        self.assertIn("provisional GPIO10", self.readme)
        self.assertIn("local overlay", self.readme)
        self.assertIn('status = "disabled"', self.readme)
        self.assertIn("no-ops", self.readme)

    def test_acceptance_t6_rows_match_led_policy(self):
        t6 = [line for line in self.acceptance.splitlines()
              if line.startswith("| T6 |")]
        t6b = [line for line in self.acceptance.splitlines()
               if line.startswith("| T6b |")]
        self.assertEqual(len(t6), 1)
        self.assertEqual(len(t6b), 1)
        self.assertIn("deleted or disabled", t6[0])
        self.assertIn("local overlay", t6[0])
        self.assertIn("Default committed overlay", t6b[0])
        self.assertIn('status = "okay"', t6b[0])
        self.assertIn("provisional GPIO10", t6b[0])
        self.assertIn("Verify GPIO10 against board docs", self.acceptance)


if __name__ == "__main__":
    unittest.main()
