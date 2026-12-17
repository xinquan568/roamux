# SPDX-License-Identifier: Apache-2.0
"""roam-34: release.yml update-leg invariants — the write scope, the
every-mode Sparkle gate, and the draft-create -> staging-validate -> publish
ordering with --latest. Text-level (no YAML dep, matching the repo's other
workflow-invariant tests)."""

import pathlib
import unittest

RELEASE = (pathlib.Path(__file__).resolve().parents[3] / ".github" /
           "workflows" / "release.yml")


def _job_block(text, job_id):
    lines, block, capturing = text.splitlines(), [], False
    for line in lines:
        if line.rstrip() == f"  {job_id}:":
            capturing = True
            continue
        if capturing:
            if (line.startswith("  ") and not line.startswith("   ")
                    and line.rstrip().endswith(":")):
                break
            block.append(line)
    return "\n".join(block) if block else None


class ReleaseUpdateLegTest(unittest.TestCase):
    def setUp(self):
        self.text = RELEASE.read_text()
        self.build = _job_block(self.text, "build")
        self.sign = _job_block(self.text, "sign-and-publish")

    def test_has_contents_write_permission_on_hosted_sign_job_only(self):
        self.assertIsNotNone(self.build, "release.yml missing build job")
        self.assertIsNotNone(self.sign, "release.yml missing sign-and-publish job")
        self.assertIn("contents: write", self.sign)
        self.assertNotIn("contents: write", self.build,
                         "self-hosted build job must not hold contents: write (roam-290)")

    def test_sign_step_is_not_gated_on_apple_mode(self):
        # K3: the Sparkle sign/appcast leg lives in sign-and-publish and must NOT be
        # conditioned on steps.mode == signed.
        self.assertIsNotNone(self.sign, "release.yml missing sign-and-publish job")
        self.assertNotIn("SPARKLE_ED_PRIVATE_KEY", self.build or "")
        i = self.sign.index("Sign updates + generate appcast")
        block = self.sign[i:i + 400]
        self.assertNotIn("mode == 'signed'", block)
        self.assertIn("SPARKLE_ED_PRIVATE_KEY", block)

    def test_draft_before_validate_before_publish_ordering(self):
        self.assertIsNotNone(self.sign, "release.yml missing sign-and-publish job")
        i_draft = self.sign.index("--draft --prerelease=false")
        i_validate = self.sign.index("verify_appcast.py")
        i_publish = self.sign.index('make_latest="$ml"')   # roam-285: conditional latest
        self.assertLess(i_draft, i_validate,
                        "draft must be created before staging validation")
        self.assertLess(i_validate, i_publish,
                        "staging validation must precede publish")

    def test_publish_marks_latest(self):
        # roam-124: publish is id-addressed (gh api PATCH), so the K2 latest-feed
        # contract is expressed through make_latest, never edit-by-tag --latest.
        # roam-285 (grill M2): the value is CONDITIONAL — true only when the tag's
        # version is at least the current latest release's (release_version.py
        # --at-least); an unconditional literal would re-point /releases/latest
        # (the appcast feed) backwards when an older tag is published.
        self.assertIsNotNone(self.sign, "release.yml missing sign-and-publish job")
        self.assertIn('make_latest="$ml"', self.sign)
        self.assertIn('release_version.py --tag "${TAG}" --at-least', self.sign)
        # Global whole-workflow prohibition preserved across both jobs.
        self.assertNotIn("make_latest=true", self.text)


if __name__ == "__main__":
    unittest.main()
