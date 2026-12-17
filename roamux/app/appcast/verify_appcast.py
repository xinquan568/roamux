# SPDX-License-Identifier: Apache-2.0
"""Staging validation (roam-34, K2; roam-286): before publishing, prove the DRAFT
release's DOWNLOADED appcast + artifact verify against the committed SUPublicEDKey
— with the PUBLIC key only.

Ed25519 verification needs only the 32-byte public key. Sparkle's CLI verifier has
no public-key-only mode (it takes a private key from the keychain or a file), so
until roam-286 this step imported the production PRIVATE key into the runner's
login keychain to perform a public-key operation, with a bash EXIT trap as the only
cleanup (grill C1/M42). Now: the pure-Python reference verifier (ed25519_ref —
interoperable with Sparkle's canonical signatures, as the committed fixture guard
in test_sparkle_fixture.py, regenerate_fixture.py's parity self-check and the live
alpha.9 check show), no external tool, no keychain, no private key. In-app
verification stays Sparkle's own.

Checks, in this order — any failure stops the release before publish:
  1. SUPublicEDKey present in the plist and 32 bytes of base64;
  2. the appcast has an enclosure carrying a non-empty sparkle:edSignature of
     64 bytes of base64;
  3. the enclosure's `length` is present, an integer, and byte-exact against the
     downloaded artifact;
  4. the signature verifies over the downloaded artifact bytes.
"""

import argparse
import base64
import binascii
import pathlib
import plistlib
import posixpath
import stat
import sys
import xml.etree.ElementTree as ET
import zipfile

import ed25519_ref as ed  # same directory: on sys.path both as a script and under the tests

SPARKLE_NS = "http://www.andymatuschak.org/xml-namespaces/sparkle"
BUNDLE_INFO_PLIST_MEMBER = "Roamux.app/Contents/Info.plist"
MAX_BUNDLE_PLIST_BYTES = 1_048_576
# roam-290: the designated single chained-rotation transition release and the pinned
# pre-rotation production public key that signs it (so existing alpha.10 installs verify
# alpha.11 pre-extraction under SUVerifyUpdateBeforeExtraction while alpha.11 embeds the
# rotated SUPublicEDKey for subsequent releases).
TRANSITION_VERSION = "0.0.1-alpha.11"
PREVIOUS_PRODUCTION_PUBLIC_KEY = "VhHW37r/RYqzm5WITbR9sUN9a8PJjqs3p4Gx0bQ8zz4="


class StagingValidationError(Exception):
    """A staging check failed; the message is the reason printed as ::error::."""


def _load_plist_dict(plist_path, what):
    path = pathlib.Path(plist_path)
    if not path.is_file():
        raise StagingValidationError(f"{what} missing: {path}")
    try:
        with open(path, "rb") as f:
            entries = plistlib.load(f)
    except Exception as e:  # noqa: BLE001
        raise StagingValidationError(f"failed to parse {what} ({path}): {e}") from None
    if not isinstance(entries, dict):
        raise StagingValidationError(f"{what} root is not a dictionary: {path}")
    return entries


def public_key_from_plist(plist_path):
    entries = _load_plist_dict(plist_path, "public-key plist")
    key = entries.get("SUPublicEDKey")
    if not isinstance(key, str) or not key:
        raise StagingValidationError(f"SUPublicEDKey missing from {plist_path}")
    return key


def _decode(value, nbytes, what):
    try:
        raw = base64.b64decode(value, validate=True)
    except (binascii.Error, ValueError):
        raw = None
    if raw is None or len(raw) != nbytes:
        raise StagingValidationError(f"{what} is not {nbytes} bytes of base64")
    return raw


def enclosure_from_appcast(appcast_path):
    root = ET.fromstring(pathlib.Path(appcast_path).read_bytes())
    enclosure = root.find(".//enclosure")
    if enclosure is None:
        raise StagingValidationError("appcast has no enclosure")
    return enclosure


def _normalize_zip_member(name):
    cleaned = name.replace("\\", "/")
    while cleaned.startswith("/"):
        cleaned = cleaned[1:]
    return posixpath.normpath(cleaned).lower()


def verify_bundle_plist(artifact_path, expected_public_key_bytes):
    """Inspect Roamux.app/Contents/Info.plist inside a verified ZIP archive (stdlib only,
    no filesystem extraction) and assert its SUPublicEDKey matches expected_public_key_bytes
    and SUVerifyUpdateBeforeExtraction is strictly boolean True."""
    target_norm = BUNDLE_INFO_PLIST_MEMBER.lower()
    try:
        zf = zipfile.ZipFile(pathlib.Path(artifact_path), "r")
    except zipfile.BadZipFile:
        raise StagingValidationError(
            f"artifact is not a valid ZIP archive: {artifact_path}") from None
    with zf:
        candidates = []
        for info in zf.infolist():
            if info.filename == BUNDLE_INFO_PLIST_MEMBER or _normalize_zip_member(info.filename) == target_norm:
                candidates.append(info)
        if not candidates:
            raise StagingValidationError(
                f"bundle archive is missing {BUNDLE_INFO_PLIST_MEMBER}")
        if len(candidates) > 1:
            names = ", ".join(repr(c.filename) for c in candidates)
            raise StagingValidationError(
                f"bundle archive has duplicate or ambiguous {BUNDLE_INFO_PLIST_MEMBER} entries: {names}")
        info = candidates[0]
        if info.filename != BUNDLE_INFO_PLIST_MEMBER:
            raise StagingValidationError(
                f"bundle Info.plist path must be exactly {BUNDLE_INFO_PLIST_MEMBER!r}, "
                f"got {info.filename!r}")
        mode = (info.external_attr >> 16) & 0o170000
        if mode != 0:
            if not stat.S_ISREG(mode):
                raise StagingValidationError(
                    f"{BUNDLE_INFO_PLIST_MEMBER} in archive is not a regular file (mode={oct(mode)})")
        elif info.is_dir():
            raise StagingValidationError(
                f"{BUNDLE_INFO_PLIST_MEMBER} in archive is a directory, not a regular file")
        with zf.open(info, "r") as f:
            raw = f.read(MAX_BUNDLE_PLIST_BYTES + 1)
        if len(raw) > MAX_BUNDLE_PLIST_BYTES:
            raise StagingValidationError(
                f"{BUNDLE_INFO_PLIST_MEMBER} decompressed size exceeds {MAX_BUNDLE_PLIST_BYTES} bytes")
    try:
        entries = plistlib.loads(raw)
    except Exception as e:  # noqa: BLE001
        raise StagingValidationError(
            f"failed to parse {BUNDLE_INFO_PLIST_MEMBER} from bundle archive: {e}") from None
    if not isinstance(entries, dict):
        raise StagingValidationError(
            f"{BUNDLE_INFO_PLIST_MEMBER} root is not a dictionary")
    key_b64 = entries.get("SUPublicEDKey")
    if not isinstance(key_b64, str) or not key_b64:
        raise StagingValidationError(
            f"SUPublicEDKey missing from bundled {BUNDLE_INFO_PLIST_MEMBER}")
    bundled_key = _decode(key_b64, 32, "bundled SUPublicEDKey")
    if bundled_key != expected_public_key_bytes:
        raise StagingValidationError(
            f"bundled {BUNDLE_INFO_PLIST_MEMBER} SUPublicEDKey does not match committed sparkle-Info.plist")
    if entries.get("SUVerifyUpdateBeforeExtraction") is not True:
        raise StagingValidationError(
            f"bundled {BUNDLE_INFO_PLIST_MEMBER} must set SUVerifyUpdateBeforeExtraction to boolean true")


def validate_transition_plist_policy(version, prod_plist_path, transition_plist_path,
                                     expected_previous_public_key_b64=None):
    """Enforce the roam-290 single-transition policy independently of file presence.

    Returns (signing_public_key_bytes, bundled_public_key_bytes).
    - When version == TRANSITION_VERSION: transition_plist_path is REQUIRED, its
      ROAMUXTransitionVersion must match TRANSITION_VERSION, its SUPublicEDKey must decode to
      the pinned previous production key bytes, and prod_plist_path's SUPublicEDKey must decode
      to DIFFERENT 32 bytes (proving rotation occurred, immune to non-canonical base64 aliases).
    - When version != TRANSITION_VERSION: transition_plist_path is FORBIDDEN, and both signing
      and bundled keys are prod_plist_path's SUPublicEDKey.
    """
    bundled_key = _decode(public_key_from_plist(prod_plist_path), 32, "SUPublicEDKey")
    if version is None:
        if transition_plist_path is not None:
            raise StagingValidationError(
                "--transition-signing-key-plist requires --version")
        return bundled_key, bundled_key

    if version == TRANSITION_VERSION:
        if transition_plist_path is None:
            raise StagingValidationError(
                f"transition release {TRANSITION_VERSION} requires --transition-signing-key-plist "
                "(old signing key) while sparkle-Info.plist carries the rotated SUPublicEDKey")
        trans = _load_plist_dict(transition_plist_path, "transition signing-key plist")
        tver = trans.get("ROAMUXTransitionVersion")
        if tver != TRANSITION_VERSION:
            raise StagingValidationError(
                f"transition plist ROAMUXTransitionVersion must be {TRANSITION_VERSION!r}, got {tver!r}")
        tkey_b64 = trans.get("SUPublicEDKey")
        if not isinstance(tkey_b64, str) or not tkey_b64:
            raise StagingValidationError("SUPublicEDKey missing from transition signing-key plist")
        signing_key = _decode(tkey_b64, 32, "transition SUPublicEDKey")
        expected_prev = _decode(
            expected_previous_public_key_b64 or PREVIOUS_PRODUCTION_PUBLIC_KEY,
            32, "expected previous SUPublicEDKey")
        if signing_key != expected_prev:
            raise StagingValidationError(
                "transition signing key does not match the pinned previous production public key")
        if bundled_key == signing_key:
            raise StagingValidationError(
                "sparkle-Info.plist SUPublicEDKey must differ from the previous key during "
                f"{TRANSITION_VERSION} key rotation")
        return signing_key, bundled_key

    if transition_plist_path is not None:
        raise StagingValidationError(
            f"--transition-signing-key-plist is forbidden for version {version!r} "
            f"(allowed only for {TRANSITION_VERSION!r})")
    return bundled_key, bundled_key


def verify_enclosure(appcast_path, artifact_path, plist_path, *,
                     verify_bundle_plist=False,
                     transition_signing_key_plist=None,
                     version=None,
                     expected_previous_public_key_b64=None):
    """Raise StagingValidationError unless the appcast's edSignature verifies over
    the artifact bytes (signature-first) and, when requested, the bundled Info.plist
    satisfies key continuity and SUVerifyUpdateBeforeExtraction. Returns artifact size."""
    signing_key, bundled_key = validate_transition_plist_policy(
        version=version,
        prod_plist_path=plist_path,
        transition_plist_path=transition_signing_key_plist,
        expected_previous_public_key_b64=expected_previous_public_key_b64,
    )
    if (transition_signing_key_plist is not None or version == TRANSITION_VERSION) and not verify_bundle_plist:
        raise StagingValidationError(
            "transition release validation requires --verify-bundle-plist to prove the shipped "
            "application embeds the rotated SUPublicEDKey")

    enclosure = enclosure_from_appcast(appcast_path)
    signature_b64 = enclosure.get(f"{{{SPARKLE_NS}}}edSignature")
    if not signature_b64:
        raise StagingValidationError("enclosure has no sparkle:edSignature")
    signature = _decode(signature_b64, 64, "edSignature")
    length = enclosure.get("length")
    if length is None:
        raise StagingValidationError("enclosure length attribute missing")
    try:
        length = int(length)
    except ValueError:
        raise StagingValidationError(f"enclosure length is not an integer: {length!r}") from None
    data = pathlib.Path(artifact_path).read_bytes()
    if length != len(data):
        raise StagingValidationError(f"enclosure length {length} != artifact size {len(data)}")
    # Signature-first: authenticate the archive bytes BEFORE inspecting any ZIP contents.
    if not ed.verify(data, signature, signing_key):
        raise StagingValidationError("edSignature does not verify against SUPublicEDKey")
    if verify_bundle_plist:
        globals()["verify_bundle_plist"](artifact_path, bundled_key)
    return len(data)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Verify a Sparkle appcast enclosure against the committed public key.")
    parser.add_argument("--appcast", required=True, type=pathlib.Path)
    parser.add_argument("--artifact", required=True, type=pathlib.Path)
    parser.add_argument("--public-key-plist", required=True, type=pathlib.Path,
                        help="Info.plist fragment carrying SUPublicEDKey (base64)")
    parser.add_argument("--verify-bundle-plist", action="store_true",
                        help="after signature verification, assert Roamux.app/Contents/Info.plist "
                             "inside the ZIP matches --public-key-plist and sets "
                             "SUVerifyUpdateBeforeExtraction=<true/>")
    parser.add_argument("--transition-signing-key-plist", type=pathlib.Path, default=None,
                        help="committed previous-key plist (allowed and required ONLY for the "
                             f"{TRANSITION_VERSION} chained rotation release)")
    parser.add_argument("--version", default=None,
                        help="release marketing version from roamux/build/VERSION "
                             "(enforces single-transition rotation policy)")
    args = parser.parse_args(argv)
    try:
        size = verify_enclosure(
            args.appcast,
            args.artifact,
            args.public_key_plist,
            verify_bundle_plist=args.verify_bundle_plist,
            transition_signing_key_plist=args.transition_signing_key_plist,
            version=args.version,
        )
    except StagingValidationError as e:
        print(f"::error::staging validation FAILED — {e}", file=sys.stderr)
        return 1
    mode_note = "transition old-key sig + rotated bundle plist" if args.transition_signing_key_plist else "public key only"
    print(f"[ok] staging validation passed — appcast edSignature verifies against "
          f"SUPublicEDKey over {size} bytes ({mode_note}; ed25519 reference "
          f"verifier, no keychain)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
