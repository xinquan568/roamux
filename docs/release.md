<!-- SPDX-License-Identifier: Apache-2.0 -->
# Cutting a release

The release pipeline (`.github/workflows/release.yml`, roam-290 / grill C1 steps 6–7) splits a `v*`
tag cut into **two isolated jobs** so signing secrets and repository write permissions never exist on
the shared self-hosted builder:

1. **`build` (`runs-on: [self-hosted, macos, chromium-builder]`, `permissions: { contents: read }`,
   no `environment:`, no `secrets.*`)**: validates the ref, machine-env data contract, AC power,
   `tag == VERSION`, and same-version re-cut gate; vendors Sparkle (R16); reconciles, rebrands, and
   compiles universal2 `Roamux.app`; runs the icon and framework-rpath gates; packages unsigned
   `Roamux.dmg` and `Roamux.zip`; uploads them as the intermediate workflow artifact
   `roamux-macos-universal2-unsigned` (`retention-days: 7`); and restores the canonical overlay
   symlink in its final `if: always()` step.
2. **`sign-and-publish` (`runs-on: macos-26`, `needs: build`, `environment: release`,
   `permissions: { contents: write }`, `concurrency: roamux-release-publish`)**: the **sole** job
   bound to `environment: release` and holding signing secrets. After maintainer deployment approval,
   it repeats the ref, `tag == VERSION`, and same-version re-cut gates; runs `signing_mode.py`
   (failing closed if Apple Developer ID secrets are set — isolated hosted Apple signing is deferred
   to `#90`, and untrusted builder-supplied `Chromium Packaging/` Python is never transferred or
   executed here); downloads the same-run `roamux-macos-universal2-unsigned` artifact into an
   isolated `$RUNNER_TEMP` directory and validates that it contains the exact regular-file pair
   `{Roamux.dmg, Roamux.zip}`; vendors Sparkle (`bin/sign_update`, R16 SHA-256 verified); signs both
   artifacts with `SPARKLE_ED_PRIVATE_KEY` (sole step, `umask 077`, `EXIT` trap) and writes
   `appcast.xml` into a fresh trusted output directory; creates a draft (failing closed if any
   published release or stale draft already exists for the tag — automatic `DELETE` is disabled
   because GitHub's release delete API has no atomic draft-only precondition); downloads
   `appcast.xml` and `Roamux.zip` strictly by asset ID from that exact draft; runs public-key-only
   staging validation (signature + bundled `Roamux.app/Contents/Info.plist` continuity + enforced
   single-transition rotation policy); publishes with conditional `make_latest`; uploads final
   `roamux-macos-universal2`; and runs `keychain_cleanup.sh` in `if: always()`.

**Residual trust limitation.** Isolating signing onto hosted `macos-26` removes the private key from
the shared builder, but `sign-and-publish` still signs application bytes compiled on the shared
builder. Public-key bundle-plist validation verifies update metadata (`SUPublicEDKey` and boolean
`SUVerifyUpdateBeforeExtraction`) inside the archive; it does not attest the integrity of the
compiled executable itself.

## Protocol

1. **Bump `roamux/build/VERSION` in a PR first** (`ROAMUX_VERSION=<marketing version>`, e.g.
   `0.0.1-alpha.11`). The value is compiled into the binary and rides the appcast (roam-156).
2. **Tag the merge commit** with `v<VERSION>` and push the tag. `build` starts immediately on the
   self-hosted builder (queued on `roamux-shared-base`) with read-only permissions and zero secrets,
   and runs the fail-fast gates before compiling.
3. **Approve the `release` environment deployment for `sign-and-publish` within 7 days** (the
   `roamux-macos-universal2-unsigned` artifact retention window; if the artifact expires before
   approval, re-run the full workflow to rebuild rather than retrying `sign-and-publish` alone).
   Before clicking approve, complete the **Pre-approval verification** below.

Tags under `refs/tags/v*` are immutable at the platform level: the `release-tags` ruleset forbids
deletion and non-fast-forward updates, with no bypass actors.

## Pre-approval verification & legacy workflow policy (roam-290)

GitHub executes the workflow file from the selected tag on manual `workflow_dispatch`, and **reruns
of historical workflow runs retain their original commit and ref** while reading **current**
environment secrets when the job starts. Pre-split tags (`v0.0.1-alpha.10` and earlier) still define
the legacy self-hosted `build-sign-package` job bound to `environment: release` and
`secrets.SPARKLE_ED_PRIVATE_KEY`. A tag's version number alone does not prove workflow safety.

Before approving **any** `release` environment deployment:

- Confirm the run's commit includes the two-job split (`build` + hosted `macos-26`
  `sign-and-publish`) and that the pending deployment is for **`sign-and-publish`** (never
  `build-sign-package`).
- Confirm the `release-tags` ruleset and the `release` environment required-reviewer rule are active
  (never bypass protection rules).
- **Never approve:** manual dispatches on pre-split tags (`v0.0.1-alpha.10` and earlier), reruns of
  historical pre-split workflow runs, or newly created tags pointing to pre-split commits.
- Before rotating `SPARKLE_ED_PRIVATE_KEY`, cancel or reject every pending `release` deployment from
  any pre-split workflow run so the rotated key can never be delivered to the shared builder.

## A published version is immutable (roam-285, grill H4)

`CFBundleVersion` (and the appcast's `sparkle:version`) is a pure function of the tag
(`release_version.py`: `0.0.1-alpha.9` → `0.0.1.1.9`). Re-cutting an already-published tag would
stamp the **same** version onto a **different** binary; Sparkle only offers strictly greater
versions, so every user already on the first build would be stranded on it. Therefore:

- The step **Refuse a same-version re-cut** runs in `build` (right after `tag == VERSION`, before
  Sparkle vendoring and the hours-long compile) and again in `sign-and-publish` (serialized under
  `roamux-release-publish`, after deployment approval). It fails when a release for the tag is
  already **published** or when the tag push was forced. Absence is decided only from GitHub's error
  body carrying status `404`; every other lookup failure fails closed.
- **A hotfix is a new `VERSION` and a new tag.** There is no same-version path.

## `latest` follows version order (roam-285, grill M2)

The Sparkle feed is `https://github.com/xinquan568/roamux/releases/latest/download/appcast.xml`, and
the appcast is single-item, so whatever GitHub calls `latest` is what the whole fleet is offered.
The publish step (serialized by `roamux-release-publish`) marks a release `latest` only when its
version orders at or above the current latest release's (`release_version.py --tag <TAG> --at-least
<LATEST_TAG>`, on the numeric encoding); an older tag is published with `make_latest=false` and a
warning. `latest` here is GitHub's newest **published, non-prerelease** release — Roamux alphas
qualify because the job publishes with `prerelease=false`; when none exists yet the new release
becomes latest. A lookup failure, a malformed body, or an unorderable tag stops the job before the
publish PATCH.

## Interrupted cuts and stale drafts (roam-290)

`sign-and-publish` inspects paginated `/releases` fail-closed (validating non-empty JSON pages and
record schemas) before and after creating a draft:

- **Automatic `DELETE` is disabled:** GitHub's `DELETE /releases/{id}` endpoint has no atomic
  draft-only precondition, so deleting by ID after a list snapshot could race with publication. If
  **any published** release or **any stale draft** exists for `TAG`, the step fails closed naming
  the release ID(s). For a stale draft left by an interrupted cut, confirm it is still a draft and
  delete it manually before retrying.
- After `gh release create --draft`, the step verifies **zero published releases** and **exactly
  one** draft exist for `TAG`, downloads `appcast.xml` and `Roamux.zip` strictly by **asset ID**
  from that `RELEASE_ID`, runs staging validation, and publishes that exact `RELEASE_ID`.

A cut that failed **after** publish is, by design, not retryable under the same version.

## Rehearsal obligation

Never dispatch `v0.0.1-alpha.10` or earlier pre-split tags (their workflow binds `environment:
release` on the shared builder). Instead, after **`v0.0.1-alpha.11`** (or a later post-split
release) is published, dispatch the release workflow on that published post-split tag once: expect
rapid rejection in the self-hosted `build` job's re-cut gate **before** `sign-and-publish` is ever
reached or deployment approval is requested — no Sparkle vendoring, no build, no draft, no asset,
and the `always()` overlay-restore step still runs.

## Key hygiene (roam-286 & roam-290, grill C1 steps 3–7 / M42 / L11)

- `SPARKLE_ED_PRIVATE_KEY` exists **only** in the hosted `macos-26` `sign-and-publish` job's single
  step "Sign updates + generate appcast (every mode)" as a `0600` file under `$RUNNER_TEMP`, created
  under `umask 077`, removed by an `EXIT` trap and again explicitly. It never enters any keychain
  and never reaches the self-hosted builder.
- Staging validation ("Create DRAFT release + staging-validate the DOWNLOADED assets") holds no
  signing secrets and verifies the downloaded `appcast.xml` + `Roamux.zip` with the **committed
  public key only** through the pure-Python reference verifier (`roamux/app/appcast/verify_appcast.py`,
  no subprocesses, no keychain). After signature verification succeeds, `--verify-bundle-plist`
  inspects `Roamux.app/Contents/Info.plist` inside the downloaded ZIP (in memory, bounded read) to
  confirm the shipped bundle embeds the committed `SUPublicEDKey` and boolean
  `SUVerifyUpdateBeforeExtraction = <true/>`.
- The builder's machine-env file (`~/roamux-runner/.env`) is parsed as strict `KEY=value` data and
  never sourced (format contract in `docs/ci/self-hosted-runner.md`).
- `keychain_cleanup.sh` runs in `sign-and-publish` (`if: always()`) for temporary hosted signing
  state; it **cannot** touch the self-hosted builder's login keychain (retired manually below).

## Sparkle EdDSA key-rotation runbook (roam-290)

Because `roamux/app/sparkle-Info.plist` sets `SUVerifyUpdateBeforeExtraction = <true/>` (roam-289)
and Roamux ships unsigned (no Developer-ID disk image fallback), existing installs verify the
archive's EdDSA signature **before** extraction. Rotation **must** chain through the single
designated transition release (**`v0.0.1-alpha.11`**):

1. **Mint and independently verify the new keypair off the shared builder.**
   - On a separate trusted machine (never `roamux-builder-1`), generate a new Ed25519 Sparkle keypair
     and export its private and public keys.
   - Independently verify both the **old** keypair (matching committed `SUPublicEDKey`
     `VhHW37r/RYqzm5WITbR9sUN9a8PJjqs3p4Gx0bQ8zz4=`) and the **new** keypair on a throwaway payload
     before tagging.
   - Cancel or reject any pending pre-split `release` deployments in GitHub Actions.
2. **Cut the transition release (`v0.0.1-alpha.11` — old signing key, new bundled public key).**
   - Keep `SPARKLE_ED_PRIVATE_KEY` in the GitHub `release` environment set to the **old** private
     key.
   - In the `0.0.1-alpha.11` release PR:
     - Bump `roamux/build/VERSION` to `0.0.1-alpha.11`.
     - Replace `SUPublicEDKey` in `roamux/app/sparkle-Info.plist` with the **new** public key.
     - Commit `roamux/app/sparkle-rotation-signing-key.plist` carrying:
       - `ROAMUXTransitionVersion` = `0.0.1-alpha.11`
       - `SUPublicEDKey` = `VhHW37r/RYqzm5WITbR9sUN9a8PJjqs3p4Gx0bQ8zz4=` (the pinned old key)
   - Both `ci/lint` (`test_sparkle_plist.py`) and hosted staging validation (`verify_appcast.py`)
     mechanically enforce that `0.0.1-alpha.11` carries this transition plist, signs with the old
     key, and ships a bundle carrying the rotated new key + boolean `SUVerifyUpdateBeforeExtraction`.
   - Tag `v0.0.1-alpha.11`, complete pre-approval verification, approve `sign-and-publish`, and
     confirm:
     - `v0.0.1-alpha.11` is published as GitHub `latest`.
     - A live `v0.0.1-alpha.10` installation discovers, verifies, installs, and relaunches onto
       `v0.0.1-alpha.11`.
   - Run the post-split **Rehearsal obligation** once on `v0.0.1-alpha.11` (expect rejection in
     `build` before hosted approval).
3. **Adoption window & authenticated recovery for missed-transition clients.**
   - `SUFeedURL` points at the single-item `/releases/latest/download/appcast.xml` feed
     (`SUScheduledCheckInterval = 86400`). Once the subsequent new-key release becomes `latest`,
     clients still on `alpha.10` will no longer be offered `alpha.11` and cannot verify the new-key
     archive automatically.
   - Hold `v0.0.1-alpha.11` as `latest` for a minimum adoption window (**at least 48–72 hours**
     spanning multiple daily check cycles, or until every personal installation is confirmed on
     `alpha.11`) and do **not** promote any competing release to `latest` during that window.
   - **Authenticated manual recovery route** if an `alpha.10` installation missed the window:
     download `Roamux.zip` and `appcast.xml` from the `v0.0.1-alpha.11` release tag, extract
     trusted copies of the `v0.0.1-alpha.11` tag's `roamux/app/sparkle-Info.plist` (rotated key)
     and `roamux/app/sparkle-rotation-signing-key.plist` (previous key
     `VhHW37r/RYqzm5WITbR9sUN9a8PJjqs3p4Gx0bQ8zz4=`, since post-rotation `main` removes the
     transition plist), and verify **before** extracting or replacing `/Applications/Roamux.app`:
     ```sh
     git show v0.0.1-alpha.11:roamux/app/sparkle-Info.plist > /tmp/alpha11-sparkle-Info.plist
     git show v0.0.1-alpha.11:roamux/app/sparkle-rotation-signing-key.plist > /tmp/alpha11-transition.plist
     python3 roamux/app/appcast/verify_appcast.py \
       --appcast /tmp/appcast.xml \
       --artifact /tmp/Roamux.zip \
       --public-key-plist /tmp/alpha11-sparkle-Info.plist \
       --verify-bundle-plist \
       --version 0.0.1-alpha.11 \
       --transition-signing-key-plist /tmp/alpha11-transition.plist
     ```
     Proceed to install `Roamux.app` from `/tmp/Roamux.zip` **only** when `verify_appcast.py` exits
     `0` (confirming both the old-key archive signature and the bundled rotated `SUPublicEDKey` +
     boolean `SUVerifyUpdateBeforeExtraction`). Note: `Roamux.dmg` is not listed in `appcast.xml`
     and carries no appcast signature; do not treat an unverified DMG download as an authenticated
     recovery path unless equivalent signed evidence is published.
   - **Abort on failure:** if either update hop (`alpha.10 → alpha.11` or `alpha.11 → next`) fails,
     stop the rotation immediately; any fix requires bumping `roamux/build/VERSION` and cutting a new
     tag (never a same-version re-cut).
4. **Cut the post-transition release (new signing key, no transition plist).**
   - Delete `roamux/app/sparkle-rotation-signing-key.plist` in the next `VERSION`-bump PR (`ci/lint`
     and `verify_appcast.py` fail closed if the transition plist remains for any version other than
     `0.0.1-alpha.11`).
   - Update `SPARKLE_ED_PRIVATE_KEY` in the GitHub `release` environment to the **new** private key.
   - Tag, verify, approve `sign-and-publish`, and confirm a live `v0.0.1-alpha.11` installation
     auto-updates onto the new-key release.
5. **Retire the legacy key on the shared builder and record evidence.**
   - Confirm the old private key is backed up off the builder (if needed for recovery), then audit
     **both** accounts in the builder's login keychain (`~/Library/Keychains/login.keychain-db`):
     ```sh
     security find-generic-password -s "https://sparkle-project.org" -a "roamex-production" ~/Library/Keychains/login.keychain-db
     security find-generic-password -s "https://sparkle-project.org" -a "roamux-release-verify" ~/Library/Keychains/login.keychain-db
     ```
   - Delete `roamex-production` (and `roamux-release-verify` if ever present) scoped explicitly to
     service, account, and `login.keychain-db`:
     ```sh
     security delete-generic-password -s "https://sparkle-project.org" -a "roamex-production" ~/Library/Keychains/login.keychain-db
     ```
   - Re-run both `find-generic-password` queries to confirm both return "could not be found".
   - Record the live `alpha.11` / new-key release URLs, upgrade verification, and builder keychain
     retirement on the release tracking issue (`roam-301` / milestone checklist).

## Locale rebrand gate (roam-284)

The rebrand channel (`roamux/build/rebrand_strings.py`) rewrites user-visible
"Chromium" to "Roamux" in the GRIT string sources and their locale `.xtb`
translations. Until roam-284 its token used Python's Unicode `\b`, which treats
Hangul, Han and kana as word characters, so a product mention glued to a particle
or a neighbouring word (`Chromium을`, `从Chromium中`, the normal shape in Korean and
Chinese) never matched and shipped as "Chromium" in those locales. The token now
uses ASCII word classes at both ends, and the release `build` job runs a second gate
after the idempotency `--check`:

```
rebrand_strings.py --chromium-src "$CHROMIUM_SRC" --check --verify-locales ko,zh-CN,ja,zh-TW,zh-HK
```

It scans the compiled translations of the five CJK locales for a brand token
immediately adjacent to a CJK code point. Protected forms are exempt because the
channel must leave them alone: `ChromiumOS` / `Chromium OS`, `Chromium Authors`,
`Chromium open source`, and tokens glued to an ASCII identifier character. A hit
fails the cut naming the `.xtb` file and the message id. Tier-2 proves the same
"0 survivors" on every push: `test_rebrand_strings.py` runs the channel in memory
over a pristine `git show` snapshot of the real string units and asserts zero
CJK-adjacent survivors per locale (nothing under the checkout is written).
