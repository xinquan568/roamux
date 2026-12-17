# SPDX-License-Identifier: Apache-2.0
"""roam-289 (grill M17, plist half): the Sparkle keys merged into the app's
Info.plist. `SUVerifyUpdateBeforeExtraction` must be the plist BOOLEAN true —
Sparkle 2 defaults it to NO and then runs the zip/dmg parsers on
unauthenticated bytes; the key needs EdDSA-signed enclosures (K3) and Sparkle
≥ 2.7.3 (vendored 2.9.4). Roamux requires the plist BOOLEAN form (<true/>) as
the one canonical representation — hence the type check (Sparkle itself would
also accept a YES string). check_sparkle_bundle.py (the manual flag-on smoke gate;
no CI caller) enforces the same on the merged bundle — this pins the source
plist for CI and pins that the bundle script still names the key."""

import base64
import pathlib
import plistlib
import re
import shutil
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[3]
PLIST = ROOT / "roamux" / "app" / "sparkle-Info.plist"
TRANSITION_PLIST = ROOT / "roamux" / "app" / "sparkle-rotation-signing-key.plist"
BUNDLE_CHECK = ROOT / "roamux" / "build" / "check_sparkle_bundle.py"
sys.path.insert(0, str(ROOT / "roamux" / "app" / "appcast"))
sys.path.insert(0, str(ROOT / "roamux" / "build"))
import release_version  # noqa: E402
import verify_appcast  # noqa: E402


class SparklePlistTest(unittest.TestCase):
    def setUp(self):
        with open(PLIST, "rb") as f:
            self.plist = plistlib.load(f)

    def test_verify_update_before_extraction_is_boolean_true(self):
        value = self.plist.get("SUVerifyUpdateBeforeExtraction")
        self.assertIs(value, True,
                      "SUVerifyUpdateBeforeExtraction must be <true/> (a plist boolean) — "
                      f"got {value!r}")

    def test_existing_keys_keep_their_contract(self):
        self.assertIs(self.plist.get("SUEnableAutomaticChecks"), True)
        self.assertEqual(86400, self.plist.get("SUScheduledCheckInterval"))
        self.assertTrue(self.plist["SUFeedURL"].endswith("/releases/latest/download/appcast.xml"))
        self.assertEqual(32, len(base64.b64decode(self.plist["SUPublicEDKey"], validate=True)))

    def test_bundle_check_names_the_key(self):
        # Structural coupling only: the manual gate must keep asserting the key
        # (its boolean enforcement is proven by running it, not here).
        self.assertRegex(BUNDLE_CHECK.read_text(),
                         re.compile(r'SUVerifyUpdateBeforeExtraction'))

    def test_repo_transition_plist_policy_matches_version(self):
        # roam-290: PR-lint enforcement of the designated single transition release
        # (0.0.1-alpha.11). Transition plist is required ONLY when ROAMUX_VERSION is
        # 0.0.1-alpha.11 and forbidden for every other version, catching stale or missing
        # rotation config before a tag is ever cut.
        version = release_version.read_source_version()
        verify_appcast.validate_transition_plist_policy(
            version=version,
            prod_plist_path=PLIST,
            transition_plist_path=TRANSITION_PLIST if TRANSITION_PLIST.exists() else None,
        )


EXPECTED_TRANSITION_VERSION = "0.0.1-alpha.11"
EXPECTED_PREVIOUS_PUBLIC_KEY = "VhHW37r/RYqzm5WITbR9sUN9a8PJjqs3p4Gx0bQ8zz4="


class SparkleTransitionPolicyUnitTest(unittest.TestCase):
    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-trans-policy-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        self.old_b64 = EXPECTED_PREVIOUS_PUBLIC_KEY
        self.new_b64 = base64.b64encode(b"\x42" * 32).decode()
        self.prod_old = self.tmp / "prod-old.plist"
        self.prod_new = self.tmp / "prod-new.plist"
        self.trans = self.tmp / "transition.plist"
        with open(self.prod_old, "wb") as f:
            plistlib.dump({"SUPublicEDKey": self.old_b64}, f)
        with open(self.prod_new, "wb") as f:
            plistlib.dump({"SUPublicEDKey": self.new_b64}, f)
        with open(self.trans, "wb") as f:
            plistlib.dump({
                "SUPublicEDKey": self.old_b64,
                "ROAMUXTransitionVersion": EXPECTED_TRANSITION_VERSION,
            }, f)

    def test_pinned_transition_constants_match_independent_expectations(self):
        # roam-290 (E8-07): independently pin the designated transition version and pre-rotation
        # production key so mutating verify_appcast constants cannot silently pass tests.
        self.assertEqual(verify_appcast.TRANSITION_VERSION, EXPECTED_TRANSITION_VERSION)
        self.assertEqual(verify_appcast.PREVIOUS_PRODUCTION_PUBLIC_KEY, EXPECTED_PREVIOUS_PUBLIC_KEY)

    def test_normal_version_without_transition_file_passes(self):
        verify_appcast.validate_transition_plist_policy("0.0.1", self.prod_new, None)

    def test_normal_version_with_stale_transition_file_fails(self):
        with self.assertRaises(verify_appcast.StagingValidationError):
            verify_appcast.validate_transition_plist_policy("0.0.1", self.prod_new, self.trans)

    def test_alpha11_without_transition_file_fails(self):
        with self.assertRaises(verify_appcast.StagingValidationError):
            verify_appcast.validate_transition_plist_policy(
                EXPECTED_TRANSITION_VERSION, self.prod_new, None)

    def test_noncanonical_alpha011_alias_is_rejected(self):
        # roam-290 (E8-04): leading-zero alias cannot bypass rotation policy.
        for alias in ("0.0.1-alpha.011", "00.0.1-alpha.11", "0.00.1-alpha.11"):
            with self.subTest(alias=alias):
                with self.assertRaises(verify_appcast.StagingValidationError):
                    verify_appcast.validate_transition_plist_policy(alias, self.prod_old, None)

    def test_alpha11_with_unrotated_prod_key_fails(self):
        with self.assertRaises(verify_appcast.StagingValidationError):
            verify_appcast.validate_transition_plist_policy(
                EXPECTED_TRANSITION_VERSION, self.prod_old, self.trans)

    def test_alpha11_with_valid_transition_and_rotated_key_passes(self):
        verify_appcast.validate_transition_plist_policy(
            EXPECTED_TRANSITION_VERSION, self.prod_new, self.trans)


if __name__ == "__main__":
    unittest.main()
