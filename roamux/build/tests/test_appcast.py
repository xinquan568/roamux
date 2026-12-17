# SPDX-License-Identifier: Apache-2.0
"""Hermetic tests for the roam-34 update leg — no production key, no gh, no
Sparkle keychain. Covers appcast generation + signature verification (dev
key), the sign_update output parser, the every-mode EdDSA key requirement
(K3), and the draft/publish invariants (K2)."""

import base64
import hashlib
import pathlib
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import warnings
import xml.etree.ElementTree as ET
import zipfile
import zlib

APPCAST = (pathlib.Path(__file__).resolve().parent.parent.parent / "app" /
           "appcast")
RELEASE_DIR = (pathlib.Path(__file__).resolve().parent.parent.parent / "app" /
               "release")
sys.path.insert(0, str(APPCAST))
sys.path.insert(0, str(RELEASE_DIR))
import ed25519_ref as ed  # noqa: E402  (pure Ed25519 sign+verify, test only)
import generate_appcast  # noqa: E402
import package_roamux  # noqa: E402
import release_flow  # noqa: E402
import sign_update_wrapper  # noqa: E402
import verify_appcast  # noqa: E402

TEST_SEED = bytes.fromhex(
    "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")
TEST_SEED_NEW = bytes.fromhex(
    "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb")

SPARKLE_NS = "http://www.andymatuschak.org/xml-namespaces/sparkle"


class AppcastGenerationTest(unittest.TestCase):
    def setUp(self):
        self.pub = ed.publickey(TEST_SEED)
        self.pub_b64 = base64.b64encode(self.pub).decode()
        self.artifact = b"ROAMUX-UPDATE-99.0.0-universal2-" + b"z" * 200
        self.sig_b64 = base64.b64encode(
            ed.signature(self.artifact, TEST_SEED, self.pub)).decode()
        self.url = ("https://github.com/xinquan568/roamux/releases/download/"
                    "v99.0.0/Roamux.zip")

    def test_appcast_is_well_formed_and_signature_verifies(self):
        xml = generate_appcast.generate_appcast(
            version="99.0.0", short_version="99.0-rc.1", enclosure_url=self.url,
            artifact_bytes=self.artifact, ed_signature=self.sig_b64,
            pub_date="Thu, 01 Jan 2026 00:00:00 +0000")
        root = ET.fromstring(xml)
        # roam-93: the Sparkle channel title carries the product brand.
        self.assertEqual(root.find(".//channel/title").text, "Roamux")
        enc = root.find(".//enclosure")
        self.assertEqual(enc.get("url"), self.url)
        self.assertEqual(int(enc.get("length")), len(self.artifact))
        self.assertEqual(enc.get(f"{{{SPARKLE_NS}}}edSignature"), self.sig_b64)
        self.assertEqual(
            root.find(f".//{{{SPARKLE_NS}}}version").text, "99.0.0")
        # roam-141: the numeric version is what Sparkle compares; the human
        # short version rides shortVersionString + the item title (dialog text).
        self.assertEqual(
            root.find(f".//{{{SPARKLE_NS}}}shortVersionString").text, "99.0-rc.1")
        self.assertEqual(root.find(".//item/title").text, "99.0-rc.1")
        # The committed signature verifies against the dev public key.
        self.assertTrue(_verify(self.artifact, self.sig_b64, self.pub_b64))

    def test_enclosure_url_is_artifact_not_feed(self):
        xml = generate_appcast.generate_appcast(
            version="99.0.0", short_version="99.0-rc.1", enclosure_url=self.url,
            artifact_bytes=self.artifact, ed_signature=self.sig_b64,
            pub_date="Thu, 01 Jan 2026 00:00:00 +0000")
        url = ET.fromstring(xml).find(".//enclosure").get("url")
        self.assertTrue(url.endswith((".zip", ".dmg")), url)
        self.assertFalse(url.endswith("appcast.xml"), url)

    def test_length_is_byte_exact(self):
        xml = generate_appcast.generate_appcast(
            version="1.0", short_version="1.0", enclosure_url=self.url,
            artifact_bytes=b"abc", ed_signature=self.sig_b64,
            pub_date="x")
        self.assertEqual(
            int(ET.fromstring(xml).find(".//enclosure").get("length")), 3)


FIXTURE_DIR = pathlib.Path(__file__).resolve().parents[2] / "test" / "data" / "sparkle"
PROD_PLIST = pathlib.Path(__file__).resolve().parents[2] / "app" / "sparkle-Info.plist"
VERIFY_CLI = APPCAST / "verify_appcast.py"
SIG_ATTR = "sparkle:edSignature"


def _write_plist(path, entries):
    with open(path, "wb") as f:
        plistlib.dump(entries, f)


def _appcast_variant(tmp, name, mutate):
    """The committed fixture appcast with one textual mutation applied (never the fixture itself)."""
    text = (FIXTURE_DIR / "appcast.xml").read_text()
    out = tmp / name
    out.write_text(mutate(text))
    return out


def _replace_sig(text, new_value):
    return re.sub(rf'{SIG_ATTR}="[^"]*"', f'{SIG_ATTR}="{new_value}"', text)


class VerifyAppcastPublicKeyTest(unittest.TestCase):
    """roam-286 (grill C1 steps 3-5 / M42): staging validation verifies the DOWNLOADED appcast +
    artifact with the committed SUPublicEDKey ONLY — no keychain, no private key, no external
    tool. Driven by the committed Sparkle-signed fixture (roamux/test/data/sparkle: signatures made
    by Sparkle's own sign_update, guarded by test_sparkle_fixture.py), so a pass here is a pass
    against real Sparkle output."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-verify-appcast-"))
        cls.pub_b64 = (FIXTURE_DIR / "test_public_ed_key.b64").read_text().strip()
        cls.plist = cls.tmp / "test-Info.plist"
        _write_plist(cls.plist, {"SUPublicEDKey": cls.pub_b64})
        cls.artifact = FIXTURE_DIR / "Roamux-99.0.0.zip"
        cls.appcast = FIXTURE_DIR / "appcast.xml"

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def _refused(self, appcast=None, artifact=None, plist=None):
        with self.assertRaises(verify_appcast.StagingValidationError) as cm:
            verify_appcast.verify_enclosure(appcast or self.appcast, artifact or self.artifact,
                                            plist or self.plist)
        return str(cm.exception)

    def test_fixture_verifies_with_the_public_key_only(self):
        verify_appcast.verify_enclosure(self.appcast, self.artifact, self.plist)  # no raise

    def test_tampered_appcast_is_rejected(self):
        self.assertIn("does not verify", self._refused(appcast=FIXTURE_DIR / "appcast-tampered.xml"))

    def test_unsigned_appcast_is_rejected(self):
        msg = self._refused(appcast=FIXTURE_DIR / "appcast-unsigned.xml")
        self.assertIn("edSignature", msg)
        self.assertNotIn("does not verify", msg)

    def test_wrong_key_is_rejected(self):
        # The production SUPublicEDKey did not sign the fixture: valid signature, wrong key.
        self.assertIn("does not verify", self._refused(plist=PROD_PLIST))

    def test_truncated_artifact_fails_on_length_before_any_signature_math(self):
        trunc = self.tmp / "truncated.zip"
        trunc.write_bytes(self.artifact.read_bytes()[:-1])
        msg = self._refused(artifact=trunc)
        self.assertIn("length", msg)
        self.assertNotIn("does not verify", msg)

    def test_plist_without_key_is_rejected(self):
        plist = self.tmp / "nokey-Info.plist"
        _write_plist(plist, {"SUFeedURL": "https://example.invalid/appcast.xml"})
        self.assertIn("SUPublicEDKey", self._refused(plist=plist))

    def test_failure_branch_matrix(self):
        sig63 = base64.b64encode(b"\x01" * 63).decode()
        key31 = base64.b64encode(b"\x02" * 31).decode()
        bad_key = self.tmp / "badkey-Info.plist"
        _write_plist(bad_key, {"SUPublicEDKey": "!!!not-base64!!!"})
        short_key = self.tmp / "shortkey-Info.plist"
        _write_plist(short_key, {"SUPublicEDKey": key31})
        cases = [
            ("key_not_base64", dict(plist=bad_key), "SUPublicEDKey is not 32 bytes of base64"),
            ("key_31_bytes", dict(plist=short_key), "SUPublicEDKey is not 32 bytes of base64"),
            ("sig_not_base64", dict(appcast=_appcast_variant(self.tmp, "sig_b64.xml",
             lambda s: _replace_sig(s, "!!!not-base64!!!"))), "edSignature is not 64 bytes of base64"),
            ("sig_63_bytes", dict(appcast=_appcast_variant(self.tmp, "sig63.xml",
             lambda s: _replace_sig(s, sig63))), "edSignature is not 64 bytes of base64"),
            ("sig_empty", dict(appcast=_appcast_variant(self.tmp, "sigempty.xml",
             lambda s: _replace_sig(s, ""))), "enclosure has no sparkle:edSignature"),
            ("no_enclosure", dict(appcast=_appcast_variant(self.tmp, "noenc.xml",
             lambda s: re.sub(r"<enclosure.*?/>", "", s, flags=re.S))), "appcast has no enclosure"),
            ("length_missing", dict(appcast=_appcast_variant(self.tmp, "nolen.xml",
             lambda s: s.replace('length="900"', ""))), "enclosure length attribute missing"),
            ("length_non_integer", dict(appcast=_appcast_variant(self.tmp, "lenabc.xml",
             lambda s: s.replace('length="900"', 'length="abc"'))), "enclosure length is not an integer"),
            ("length_off_by_one", dict(appcast=_appcast_variant(self.tmp, "len899.xml",
             lambda s: s.replace('length="900"', 'length="899"'))), "enclosure length 899 != artifact size 900"),
        ]
        self.assertEqual(9, len(cases))
        for name, kwargs, reason in cases:
            with self.subTest(case=name):
                self.assertIn(reason, self._refused(**kwargs))

    # --- CLI (the shape release.yml invokes) ---
    def _cli(self, *extra, appcast=None, artifact=None, plist=None):
        return subprocess.run([sys.executable, str(VERIFY_CLI),
                               "--appcast", str(appcast or self.appcast),
                               "--artifact", str(artifact or self.artifact),
                               "--public-key-plist", str(plist or self.plist), *extra],
                              capture_output=True, text=True, timeout=120)

    def test_cli_success(self):
        r = self._cli()
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assertIn("[ok]", r.stdout)
        self.assertIn("public key only", r.stdout)

    def test_cli_tampered(self):
        r = self._cli(appcast=FIXTURE_DIR / "appcast-tampered.xml")
        self.assertEqual(1, r.returncode, r.stdout + r.stderr)
        self.assertIn("::error::", r.stderr)
        self.assertIn("does not verify", r.stderr)

    def test_cli_malformed_input(self):
        sig63 = base64.b64encode(b"\x01" * 63).decode()
        bad = _appcast_variant(self.tmp, "cli_sig63.xml", lambda s: _replace_sig(s, sig63))
        r = self._cli(appcast=bad)
        self.assertEqual(1, r.returncode, r.stdout + r.stderr)
        self.assertIn("::error::", r.stderr)
        self.assertIn("edSignature is not 64 bytes of base64", r.stderr)

    def test_cli_rejects_the_removed_keychain_flags(self):
        # The old shape (--sparkle-bin-dir/--account = keychain-backed verification) must fail
        # loudly as UNRECOGNIZED, so an un-migrated workflow cannot silently keep the import path.
        for flag in ("--account", "--sparkle-bin-dir"):
            with self.subTest(flag=flag):
                r = self._cli(flag, "x")
                self.assertEqual(2, r.returncode, r.stdout + r.stderr)
                self.assertIn(f"unrecognized arguments: {flag}", r.stderr)


class Ed25519StrictnessTest(unittest.TestCase):
    """roam-286: the reference verifier is now the release job's staging verifier, so it enforces
    RFC 8032 §5.1.7 decoding: S < l, canonical y (< q), and no x = 0 with the sign bit set. Every
    canonical Sparkle signature still verifies (test_sparkle_fixture.py guards the committed ones)."""

    @classmethod
    def setUpClass(cls):
        cls.artifact = (FIXTURE_DIR / "Roamux-99.0.0.zip").read_bytes()
        cls.pub = base64.b64decode((FIXTURE_DIR / "test_public_ed_key.b64").read_text().strip())
        enc = ET.parse(FIXTURE_DIR / "appcast.xml").getroot().find(".//enclosure")
        cls.sig = base64.b64decode(enc.get(f"{{{SPARKLE_NS}}}edSignature"))

    def test_untouched_fixture_signature_verifies(self):
        self.assertTrue(ed.verify(self.artifact, self.sig, self.pub))

    def test_signature_with_s_plus_l_is_rejected(self):
        S = int.from_bytes(self.sig[32:], "little")
        self.assertLess(S, ed.l, "Sparkle emits canonical scalars")
        malleated = self.sig[:32] + (S + ed.l).to_bytes(32, "little")
        self.assertFalse(ed.verify(self.artifact, malleated, self.pub))

    def test_decodepoint_rejects_non_canonical_y(self):
        with self.assertRaises(ValueError):
            ed.decodepoint((ed.q + 1).to_bytes(32, "little"))

    def test_decodepoint_rejects_zero_x_with_sign_bit(self):
        with self.assertRaises(ValueError):
            ed.decodepoint(((1 << 255) | 1).to_bytes(32, "little"))

    def test_decodepoint_accepts_the_canonical_identity(self):
        self.assertEqual([0, 1], list(ed.decodepoint((1).to_bytes(32, "little"))))


class SignUpdateParserTest(unittest.TestCase):
    def test_parses_the_real_2_9_4_output_shape(self):
        line = ('sparkle:edSignature="EVX9lDb2cyDxWQg5BoOMWV1WxzS8bMVfyKSFQ'
                'zBPPr0hFBJruAkq5Y6sNoWjL60ROVzc4lQhahA0dmbjNMJpAA==" '
                'length="19"')
        got = sign_update_wrapper.parse_sign_update_output(line)
        self.assertEqual(got["length"], 19)
        self.assertTrue(got["signature"].endswith("=="))

    def test_malformed_output_raises(self):
        with self.assertRaises(ValueError):
            sign_update_wrapper.parse_sign_update_output("not a signature line")


class EveryModeKeyRequirementTest(unittest.TestCase):
    def test_present_key_returns_path(self):
        self.assertEqual(
            release_flow.require_sparkle_key({"SPARKLE_ED_PRIVATE_KEY": "k"}),
            "k")

    def test_missing_key_hard_fails_in_any_mode(self):
        # K3: no "publish an unsigned-by-Sparkle update" path.
        with self.assertRaises(release_flow.MissingSparkleKeyError):
            release_flow.require_sparkle_key({})


class DraftPublishInvariantTest(unittest.TestCase):
    def test_refuses_prerelease_publish(self):
        with self.assertRaises(release_flow.NotPublishableError):
            release_flow.assert_publishable(is_prerelease=True,
                                            staging_validated=True)

    def test_refuses_publish_before_staging_validation(self):
        with self.assertRaises(release_flow.NotPublishableError):
            release_flow.assert_publishable(is_prerelease=False,
                                            staging_validated=False)

    def test_allows_publish_when_release_and_validated(self):
        release_flow.assert_publishable(is_prerelease=False,
                                        staging_validated=True)

    def test_plan_release_urls(self):
        plan = release_flow.plan_release("v99.0.0", "Roamux.zip")
        self.assertIn("/releases/download/v99.0.0/appcast.xml",
                      plan["staging_feed_url"])
        self.assertTrue(plan["production_feed_url"].endswith(
            "/releases/latest/download/appcast.xml"))
        self.assertTrue(plan["enclosure_url"].endswith(
            "/releases/download/v99.0.0/Roamux.zip"))


def _verify(data, sig_b64, pub_b64):
    return ed.verify(data, base64.b64decode(sig_b64),
                     base64.b64decode(pub_b64))


class VerifyAppcastBundleAndTransitionTest(unittest.TestCase):
    """roam-290: bundle Info.plist continuity verification and enforced single-transition
    (0.0.1-alpha.11) Sparkle key rotation policy — pure-Python stdlib, signature-first,
    zero subprocesses."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-verify-bundle-"))
        cls.old_pub = ed.publickey(TEST_SEED)
        cls.old_pub_b64 = base64.b64encode(cls.old_pub).decode()
        cls.new_pub = ed.publickey(TEST_SEED_NEW)
        cls.new_pub_b64 = base64.b64encode(cls.new_pub).decode()
        cls.old_plist = cls.tmp / "old-sparkle-Info.plist"
        _write_plist(cls.old_plist, {
            "SUPublicEDKey": cls.old_pub_b64,
            "SUVerifyUpdateBeforeExtraction": True,
        })
        cls.new_plist = cls.tmp / "new-sparkle-Info.plist"
        _write_plist(cls.new_plist, {
            "SUPublicEDKey": cls.new_pub_b64,
            "SUVerifyUpdateBeforeExtraction": True,
        })
        cls.transition_plist = cls.tmp / "transition-signing-key.plist"
        _write_plist(cls.transition_plist, {
            "SUPublicEDKey": cls.old_pub_b64,
            "ROAMUXTransitionVersion": verify_appcast.TRANSITION_VERSION,
        })

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def _sign_artifact(self, artifact_path, seed, pub, name):
        data = artifact_path.read_bytes()
        sig_b64 = base64.b64encode(ed.signature(data, seed, pub)).decode()
        xml = generate_appcast.generate_appcast(
            version="0.0.1.1.11", short_version="0.0.1-alpha.11",
            enclosure_url="https://github.com/xinquan568/roamux/releases/download/v0.0.1-alpha.11/Roamux.zip",
            artifact_bytes=data, ed_signature=sig_b64,
            pub_date="Thu, 01 Jan 2026 00:00:00 +0000")
        appcast = self.tmp / name
        appcast.write_text(xml)
        return appcast

    def _make_bundle_zip(self, name, plist_bytes, member_name="Roamux.app/Contents/Info.plist",
                         external_attr=None, extra_members=(), compression=zipfile.ZIP_DEFLATED):
        zpath = self.tmp / name
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", UserWarning)
            with zipfile.ZipFile(zpath, "w", compression=compression) as zf:
                if plist_bytes is not None:
                    if external_attr is None:
                        zf.writestr(member_name, plist_bytes)
                    else:
                        zi = zipfile.ZipInfo(member_name)
                        zi.compress_type = compression
                        zi.external_attr = external_attr
                        zf.writestr(zi, plist_bytes)
                for mname, mbytes, mattr in extra_members:
                    if mattr is None:
                        zf.writestr(mname, mbytes)
                    else:
                        zi = zipfile.ZipInfo(mname)
                        zi.compress_type = compression
                        zi.external_attr = mattr
                        zf.writestr(zi, mbytes)
        return zpath

    def _make_forged_size_bomb_zip(self, name, valid_plist_bytes):
        """roam-290 (E8-02): build a ZIP whose deflate stream decompresses to >1 MiB
        (valid_plist_bytes + trailing padding), while central/local headers forge file_size and CRC
        to describe ONLY the valid plist prefix — defeating ZipExtFile.read(limit) truncation."""
        bomb_payload = valid_plist_bytes + (b" " * (verify_appcast.MAX_BUNDLE_PLIST_BYTES + 4096))
        zpath = self._make_bundle_zip(name, bomb_payload, compression=zipfile.ZIP_DEFLATED)
        raw = bytearray(zpath.read_bytes())
        real_crc = zlib.crc32(bomb_payload) & 0xFFFFFFFF
        real_usize = len(bomb_payload)
        fake_crc = zlib.crc32(valid_plist_bytes) & 0xFFFFFFFF
        fake_usize = len(valid_plist_bytes)
        # Patch both local header (offset 14: crc, 22: usize) and central dir entry.
        self.assertEqual(raw[0:4], b"PK\x03\x04")
        struct.pack_into("<I", raw, 14, fake_crc)
        struct.pack_into("<I", raw, 22, fake_usize)
        cd = raw.index(b"PK\x01\x02")
        self.assertEqual(struct.unpack_from("<I", raw, cd + 16)[0], real_crc)
        self.assertEqual(struct.unpack_from("<I", raw, cd + 24)[0], real_usize)
        struct.pack_into("<I", raw, cd + 16, fake_crc)
        struct.pack_into("<I", raw, cd + 24, fake_usize)
        zpath.write_bytes(bytes(raw))
        return zpath

    def _make_nul_filename_zip(self, name, plist_bytes):
        """roam-290 (E8-03): construct a ZIP whose raw member filename contains an embedded NUL
        ('Roamux.app/Contents/Info.plist\\x00.evil'), which Python's ZipInfo truncates at NUL."""
        placeholder = "Roamux.app/Contents/Info.plistXevil"
        zpath = self._make_bundle_zip(name, plist_bytes, member_name=placeholder)
        raw = zpath.read_bytes().replace(placeholder.encode("ascii"),
                                         b"Roamux.app/Contents/Info.plist\x00evil")
        zpath.write_bytes(raw)
        return zpath

    def _plist_bytes(self, entries, fmt=plistlib.FMT_XML):
        return plistlib.dumps(entries, fmt=fmt)

    def _refused(self, **kwargs):
        with self.assertRaises(verify_appcast.StagingValidationError) as cm:
            verify_appcast.verify_enclosure(**kwargs)
        return str(cm.exception)

    def test_normal_bundle_plist_passes_xml_binary_and_absent_mode(self):
        for label, fmt, attr in (
            ("xml_absent_mode", plistlib.FMT_XML, None),
            ("binary_reg_mode", plistlib.FMT_BINARY, (0o100644 << 16)),
        ):
            with self.subTest(label=label):
                pb = self._plist_bytes({
                    "SUPublicEDKey": self.new_pub_b64,
                    "SUVerifyUpdateBeforeExtraction": True,
                }, fmt=fmt)
                zp = self._make_bundle_zip(f"ok-{label}.zip", pb, external_attr=attr)
                ac = self._sign_artifact(zp, TEST_SEED_NEW, self.new_pub, f"ok-{label}.xml")
                size = verify_appcast.verify_enclosure(
                    ac, zp, self.new_plist, verify_bundle_plist=True, version="0.0.1")
                self.assertEqual(size, zp.stat().st_size)

    def test_invalid_signature_fails_before_opening_zip(self):
        corrupt = self.tmp / "not-a-zip.zip"
        corrupt.write_bytes(b"THIS IS NOT A ZIP ARCHIVE AT ALL")
        # Sign different bytes so length matches but signature is invalid.
        ac = self._sign_artifact(corrupt, TEST_SEED, self.old_pub, "bad-sig-not-zip.xml")
        msg = self._refused(
            appcast_path=ac, artifact_path=corrupt, plist_path=self.new_plist,
            verify_bundle_plist=True, version="0.0.1")
        self.assertIn("does not verify", msg)
        self.assertNotIn("ZIP", msg)

    def test_bundle_plist_failure_matrix(self):
        good_plist = self._plist_bytes({
            "SUPublicEDKey": self.new_pub_b64,
            "SUVerifyUpdateBeforeExtraction": True,
        })
        not_zip = self.tmp / "signed-not-zip.zip"
        not_zip.write_bytes(b"not a zip file")
        oversized = b"<plist>" + (b"A" * (verify_appcast.MAX_BUNDLE_PLIST_BYTES + 16)) + b"</plist>"
        cases = [
            ("malformed_zip", not_zip, "valid ZIP"),
            ("missing_plist", self._make_bundle_zip("no-plist.zip", None,
             extra_members=[("Roamux.app/Contents/MacOS/Roamux", b"bin", None)]), "Info.plist"),
            ("duplicate_plist", self._make_bundle_zip("dup-plist.zip", good_plist,
             extra_members=[("Roamux.app/Contents/Info.plist", good_plist, None)]), "duplicate"),
            ("dot_slash_alias", self._make_bundle_zip("dotslash.zip", good_plist,
             member_name="./Roamux.app/Contents/Info.plist"), "Info.plist"),
            ("leading_slash_alias", self._make_bundle_zip("slash.zip", good_plist,
             member_name="/Roamux.app/Contents/Info.plist"), "Info.plist"),
            ("case_alias", self._make_bundle_zip("casealias.zip", good_plist,
             member_name="Roamux.app/Contents/info.plist"), "Info.plist"),
            ("symlink_plist", self._make_bundle_zip("sym.zip", b"/etc/passwd",
             external_attr=(0o120777 << 16)), "regular file"),
            ("oversized_decompressed", self._make_bundle_zip("big.zip", oversized), "exceeds"),
            ("forged_size_bomb", self._make_forged_size_bomb_zip("forged-bomb.zip", good_plist), "exceeds"),
            ("unsupported_bzip2", self._make_bundle_zip("bzip2.zip", good_plist,
             compression=zipfile.ZIP_BZIP2), "compression method"),
            ("nul_in_filename", self._make_nul_filename_zip("nul-name.zip", good_plist), "NUL"),
            ("symlinked_contents_ancestor", self._make_bundle_zip("sym-ancestor.zip", good_plist,
             extra_members=[("Roamux.app/Contents", b"/tmp/evil", (0o120777 << 16))]), "ancestor"),
            ("symlinked_app_ancestor", self._make_bundle_zip("sym-app.zip", good_plist,
             extra_members=[("Roamux.app", b"/tmp/evil", (0o120777 << 16))]), "ancestor"),
            ("non_dict_root", self._make_bundle_zip("list-root.zip",
             plistlib.dumps(["not", "a", "dict"])), "dictionary"),
            ("corrupt_plist_bytes", self._make_bundle_zip("corrupt-plist.zip", b"<<<not plist>>>"), "parse"),
            ("mismatched_key", self._make_bundle_zip("wrong-key.zip", self._plist_bytes({
                "SUPublicEDKey": self.old_pub_b64, "SUVerifyUpdateBeforeExtraction": True})), "match"),
            ("missing_verify_before_extract", self._make_bundle_zip("no-vbe.zip", self._plist_bytes({
                "SUPublicEDKey": self.new_pub_b64})), "SUVerifyUpdateBeforeExtraction"),
            ("false_verify_before_extract", self._make_bundle_zip("false-vbe.zip", self._plist_bytes({
                "SUPublicEDKey": self.new_pub_b64, "SUVerifyUpdateBeforeExtraction": False})),
             "SUVerifyUpdateBeforeExtraction"),
            ("string_yes_verify_before_extract", self._make_bundle_zip("yes-vbe.zip", self._plist_bytes({
                "SUPublicEDKey": self.new_pub_b64, "SUVerifyUpdateBeforeExtraction": "YES"})),
             "SUVerifyUpdateBeforeExtraction"),
        ]
        for name, zp, needle in cases:
            with self.subTest(case=name):
                ac = self._sign_artifact(zp, TEST_SEED_NEW, self.new_pub, f"mat-{name}.xml")
                msg = self._refused(
                    appcast_path=ac, artifact_path=zp, plist_path=self.new_plist,
                    verify_bundle_plist=True, version="0.0.1")
                self.assertIn(needle, msg, f"{name}: got {msg!r}")

    @unittest.skipUnless(sys.platform == "darwin", "package_zip uses macOS ditto")
    def test_macos_ditto_package_zip_integration(self):
        for fmt_name, fmt in (("xml", plistlib.FMT_XML), ("binary", plistlib.FMT_BINARY)):
            with self.subTest(fmt=fmt_name):
                stage = pathlib.Path(tempfile.mkdtemp(prefix=f"roamux-ditto-{fmt_name}-"))
                self.addCleanup(shutil.rmtree, stage, ignore_errors=True)
                app = stage / "Roamux.app"
                fw_ver = app / "Contents" / "Frameworks" / "Sparkle.framework" / "Versions" / "B"
                fw_ver.mkdir(parents=True)
                (fw_ver / "Sparkle").write_bytes(b"fake-macho")
                fw = app / "Contents" / "Frameworks" / "Sparkle.framework"
                (fw / "Versions" / "Current").symlink_to("B")
                (fw / "Sparkle").symlink_to("Versions/Current/Sparkle")
                (app / "Contents" / "Resources").mkdir(parents=True)
                utf8_file = app / "Contents" / "Resources" / "café.txt"
                utf8_file.write_text("roamux")
                # Attach an extended attribute so ditto --sequesterRsrc writes __MACOSX metadata.
                subprocess.run(["xattr", "-w", "com.roamux.test", "1", str(utf8_file)], check=True)
                info_plist = app / "Contents" / "Info.plist"
                with open(info_plist, "wb") as f:
                    plistlib.dump({
                        "CFBundleName": "Roamux",
                        "SUPublicEDKey": self.new_pub_b64,
                        "SUVerifyUpdateBeforeExtraction": True,
                    }, f, fmt=fmt)
                out_zip = stage / "Roamux.zip"
                package_roamux.package_zip(app, out_zip)
                ac = self._sign_artifact(out_zip, TEST_SEED_NEW, self.new_pub, f"ditto-{fmt_name}.xml")
                verify_appcast.verify_enclosure(
                    ac, out_zip, self.new_plist, verify_bundle_plist=True, version="0.0.1")
                r = subprocess.run(
                    [sys.executable, str(VERIFY_CLI), "--appcast", str(ac), "--artifact", str(out_zip),
                     "--public-key-plist", str(self.new_plist), "--verify-bundle-plist",
                     "--version", "0.0.1"],
                    capture_output=True, text=True, timeout=60)
                self.assertEqual(0, r.returncode, r.stdout + r.stderr)

    def test_transition_release_valid_old_sig_new_bundle_passes(self):
        pb = self._plist_bytes({
            "SUPublicEDKey": self.new_pub_b64,
            "SUVerifyUpdateBeforeExtraction": True,
        })
        zp = self._make_bundle_zip("trans-ok.zip", pb)
        ac = self._sign_artifact(zp, TEST_SEED, self.old_pub, "trans-ok.xml")
        size = verify_appcast.verify_enclosure(
            ac, zp, self.new_plist, verify_bundle_plist=True,
            transition_signing_key_plist=self.transition_plist,
            version=verify_appcast.TRANSITION_VERSION,
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertEqual(size, zp.stat().st_size)

    def test_transition_policy_enforcement_matrix(self):
        new_bundle_zip = self._make_bundle_zip("t-new-bundle.zip", self._plist_bytes({
            "SUPublicEDKey": self.new_pub_b64, "SUVerifyUpdateBeforeExtraction": True}))
        old_bundle_zip = self._make_bundle_zip("t-old-bundle.zip", self._plist_bytes({
            "SUPublicEDKey": self.old_pub_b64, "SUVerifyUpdateBeforeExtraction": True}))
        ac_old_sig_new_bundle = self._sign_artifact(new_bundle_zip, TEST_SEED, self.old_pub, "t-old-sig-new.xml")
        ac_new_sig_new_bundle = self._sign_artifact(new_bundle_zip, TEST_SEED_NEW, self.new_pub, "t-new-sig-new.xml")
        ac_old_sig_old_bundle = self._sign_artifact(old_bundle_zip, TEST_SEED, self.old_pub, "t-old-sig-old.xml")

        # 1) alpha.11 without transition plist -> refused (blocks unrotated & premature swap).
        msg = self._refused(
            appcast_path=ac_new_sig_new_bundle, artifact_path=new_bundle_zip, plist_path=self.new_plist,
            verify_bundle_plist=True, version=verify_appcast.TRANSITION_VERSION,
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("requires", msg)

        # 2) alpha.11 with transition plist but verify_bundle_plist=False -> refused.
        msg = self._refused(
            appcast_path=ac_old_sig_new_bundle, artifact_path=new_bundle_zip, plist_path=self.new_plist,
            verify_bundle_plist=False, transition_signing_key_plist=self.transition_plist,
            version=verify_appcast.TRANSITION_VERSION,
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("verify-bundle-plist", msg)

        # 3) Non-transition version (0.0.1) with transition plist whose version was bumped -> refused (replay!).
        replayed = self.tmp / "replayed-transition.plist"
        _write_plist(replayed, {"SUPublicEDKey": self.old_pub_b64, "ROAMUXTransitionVersion": "0.0.1"})
        msg = self._refused(
            appcast_path=ac_old_sig_new_bundle, artifact_path=new_bundle_zip, plist_path=self.new_plist,
            verify_bundle_plist=True, transition_signing_key_plist=replayed, version="0.0.1",
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("forbidden", msg)

        # 4) Transition plist passed without --version -> refused.
        msg = self._refused(
            appcast_path=ac_old_sig_new_bundle, artifact_path=new_bundle_zip, plist_path=self.new_plist,
            verify_bundle_plist=True, transition_signing_key_plist=self.transition_plist,
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("--version", msg)

        # 5) Missing transition plist file -> refused.
        msg = self._refused(
            appcast_path=ac_old_sig_new_bundle, artifact_path=new_bundle_zip, plist_path=self.new_plist,
            verify_bundle_plist=True, transition_signing_key_plist=self.tmp / "missing.plist",
            version=verify_appcast.TRANSITION_VERSION,
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("missing", msg)

        # 6) Stale ROAMUXTransitionVersion inside transition plist -> refused.
        wrong_ver = self.tmp / "wrong-ver-transition.plist"
        _write_plist(wrong_ver, {"SUPublicEDKey": self.old_pub_b64, "ROAMUXTransitionVersion": "0.0.1-alpha.10"})
        msg = self._refused(
            appcast_path=ac_old_sig_new_bundle, artifact_path=new_bundle_zip, plist_path=self.new_plist,
            verify_bundle_plist=True, transition_signing_key_plist=wrong_ver,
            version=verify_appcast.TRANSITION_VERSION,
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("ROAMUXTransitionVersion", msg)

        # 7) Transition signing key != pinned previous key -> refused.
        wrong_prev = self.tmp / "wrong-prev.plist"
        _write_plist(wrong_prev, {
            "SUPublicEDKey": self.new_pub_b64,
            "ROAMUXTransitionVersion": verify_appcast.TRANSITION_VERSION,
        })
        msg = self._refused(
            appcast_path=ac_old_sig_new_bundle, artifact_path=new_bundle_zip, plist_path=self.new_plist,
            verify_bundle_plist=True, transition_signing_key_plist=wrong_prev,
            version=verify_appcast.TRANSITION_VERSION,
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("previous", msg)

        # 8) Equivalent Base64 encoding of identical old key bytes in new plist -> refused (decoded-byte compare).
        # Insert a non-canonical base64 textual equivalent (same 32 decoded bytes, different non-zero padding bits).
        # Standard base64 for 32 bytes ends with '=' (43 chars + '='); flipping the unused 4 low bits of char 42
        # yields a distinct string that strict base64.b64decode still decodes to the exact same 32 bytes.
        alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
        idx = alphabet.index(self.old_pub_b64[42])
        alt_char = alphabet[idx ^ 1]
        alias_old_b64 = self.old_pub_b64[:42] + alt_char + "="
        self.assertNotEqual(alias_old_b64, self.old_pub_b64)
        self.assertEqual(base64.b64decode(alias_old_b64, validate=True), self.old_pub)
        alias_plist = self.tmp / "alias-old.plist"
        _write_plist(alias_plist, {"SUPublicEDKey": alias_old_b64, "SUVerifyUpdateBeforeExtraction": True})
        msg = self._refused(
            appcast_path=ac_old_sig_old_bundle, artifact_path=old_bundle_zip, plist_path=alias_plist,
            verify_bundle_plist=True, transition_signing_key_plist=self.transition_plist,
            version=verify_appcast.TRANSITION_VERSION,
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("differ", msg)

        # 9) Archive signed by NEW key instead of OLD key during transition -> refused.
        msg = self._refused(
            appcast_path=ac_new_sig_new_bundle, artifact_path=new_bundle_zip, plist_path=self.new_plist,
            verify_bundle_plist=True, transition_signing_key_plist=self.transition_plist,
            version=verify_appcast.TRANSITION_VERSION,
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("does not verify", msg)

        # 10) Archive signed by OLD key, but shipped bundle still carries OLD key -> refused.
        msg = self._refused(
            appcast_path=ac_old_sig_old_bundle, artifact_path=old_bundle_zip, plist_path=self.new_plist,
            verify_bundle_plist=True, transition_signing_key_plist=self.transition_plist,
            version=verify_appcast.TRANSITION_VERSION,
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("match", msg)

        # 11) Noncanonical version alias (0.0.1-alpha.011) -> refused (cannot bypass rotation policy, E8-04).
        msg = self._refused(
            appcast_path=ac_old_sig_old_bundle, artifact_path=old_bundle_zip, plist_path=self.old_plist,
            verify_bundle_plist=True, version="0.0.1-alpha.011",
            expected_previous_public_key_b64=self.old_pub_b64)
        self.assertIn("noncanonical", msg)

    def test_cli_enforces_transition_policy(self):
        pb = self._plist_bytes({"SUPublicEDKey": self.new_pub_b64, "SUVerifyUpdateBeforeExtraction": True})
        zp = self._make_bundle_zip("cli-pol.zip", pb)
        ac = self._sign_artifact(zp, TEST_SEED_NEW, self.new_pub, "cli-pol.xml")
        # alpha.11 without --transition-signing-key-plist fails closed via CLI.
        r = subprocess.run(
            [sys.executable, str(VERIFY_CLI), "--appcast", str(ac), "--artifact", str(zp),
             "--public-key-plist", str(self.new_plist), "--verify-bundle-plist",
             "--version", verify_appcast.TRANSITION_VERSION],
            capture_output=True, text=True, timeout=60)
        self.assertEqual(1, r.returncode, r.stdout + r.stderr)
        self.assertIn("::error::", r.stderr)
        # 0.0.1 with --transition-signing-key-plist fails closed via CLI.
        r = subprocess.run(
            [sys.executable, str(VERIFY_CLI), "--appcast", str(ac), "--artifact", str(zp),
             "--public-key-plist", str(self.new_plist), "--verify-bundle-plist",
             "--version", "0.0.1", "--transition-signing-key-plist", str(self.transition_plist)],
            capture_output=True, text=True, timeout=60)
        self.assertEqual(1, r.returncode, r.stdout + r.stderr)
        self.assertIn("::error::", r.stderr)


if __name__ == "__main__":
    unittest.main()
