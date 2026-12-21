"""The off-link forwarding requirement stays covered by the firmware ztest
(VS-HS-04).

``tests/unit/nat_route`` is the regression test: a ztest app with the
``unit`` tag, run by ``make test-all`` on native_sim.  This check runs in the
same default suite and fails if that app disappears, loses its tag, stops
driving the DHCP bind path, or gains an expected-failure marker.

See ``docs/08-test-plan.md`` (verification basis and regression guarantees).
"""

import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[3]
ZTEST_DIR = ROOT / "tests" / "unit" / "nat_route"
TESTCASE = ZTEST_DIR / "testcase.yaml"
CMAKE = ZTEST_DIR / "CMakeLists.txt"
PRJ = ZTEST_DIR / "prj.conf"
SOURCE = ZTEST_DIR / "src" / "main.c"
WIFI_SOURCE = ROOT / "src" / "net" / "wifi_sta.c"
DOC = "docs/08-test-plan.md"

BIND_CASE = "test_bind_installs_default_router_with_lease"
OFF_LINK_CASE = "test_offlink_datagram_reaches_the_gateway"
ON_LINK_CASE = "test_onlink_datagram_reaches_the_wan"
LINK_DOWN_CASE = "test_link_down_removes_the_router"


class ZtestRegressionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for path in (TESTCASE, CMAKE, PRJ, SOURCE, WIFI_SOURCE):
            if not path.is_file():
                raise AssertionError("missing %s" % path)
        cls.testcase = TESTCASE.read_text(encoding="utf-8")
        cls.cmake = CMAKE.read_text(encoding="utf-8")
        cls.prj = PRJ.read_text(encoding="utf-8")
        cls.source = SOURCE.read_text(encoding="utf-8")
        cls.wifi = WIFI_SOURCE.read_text(encoding="utf-8")

    def test_app_is_a_unit_test_with_forwarding(self):
        self.assertIn("esp_ppp.nat_route_forward", self.testcase)
        self.assertIn("- unit", self.testcase)
        self.assertIn("native_sim/native/64", self.testcase)
        self.assertIn("CONFIG_NET_IPV4_FORWARDING=y", self.prj)
        self.assertIn(
            "wifi_sta.c",
            self.cmake,
            "the ztest must compile the Wi-Fi bind code it drives",
        )

    def test_all_cases_exist_without_a_skip_marker(self):
        for case in (BIND_CASE, OFF_LINK_CASE, ON_LINK_CASE, LINK_DOWN_CASE):
            self.assertIn(case, self.source)
        self.assertIn(DOC, self.source)
        self.assertNotIn(
            "ztest_test_skip()",
            self.source,
            "the fix landed; no expected-failure marker may remain",
        )

    def test_fix_lives_in_the_wifi_bind_path(self):
        self.assertIn("net_if_ipv4_set_gw(", self.wifi)
        self.assertIn("net_if_ipv4_router_add(", self.wifi)
        self.assertIn("NET_EVENT_IPV4_DHCP_BOUND", self.wifi)
        self.assertIn("NET_EVENT_WIFI_DISCONNECT_RESULT", self.wifi)
        self.assertIn("net_if_ipv4_router_rm(", self.wifi)


if __name__ == "__main__":
    unittest.main()
