# SPDX-License-Identifier: Apache-2.0
"""Hermetic CI-workflow invariants (roam-5, plan §12.6) — no Chromium checkout, no external deps.

These encode the tier-1 + release posture structurally, so every future workflow edit is gated:
  1. No workflow uses `pull_request_target` (the fork-secrets foot-gun).
  2. ci.yml has the stable `lint` job and it references no secrets (fork/tier-1 boundary is
     structural: fork isolation is GitHub's platform guarantee, preserved by structure).
  3. Chromium-dependent jobs are explicitly marked (ROAMUX_CHROMIUM_DEPENDENT) and gated: in ci.yml
     on BOTH the capability variable AND the non-fork condition (R15 — fork PRs stay tier-1 even
     after a capable runner exists); in nightly.yml on the capability variable.
  4. release.yml binds `environment: release` and triggers only on v* tags / manual dispatch.
  5. nightly.yml is scheduled.
  6. release.yml resolves machine-specific paths from the runner machine-env file contract
     (~/roamux-runner/.env: ROAMUX_CHROMIUM_SRC / ROAMUX_DEPOT_TOOLS) — the file is required and
     sourced unconditionally, every value is validated fail-loud, and no workspace-relative
     Chromium path may appear (roam-108).
  7. release.yml declares an explicit, generous job timeout — without one, GitHub's default 6h cap
     applies (self-hosted runners included) and a cold universal2 build is service-cancelled
     mid-compile (roam-110; run 29195822447 died at exactly 6h00m).
  8. release.yml creates the universal out dir (out/Release) before invoking Chromium's
     universalizer — the upstream script os.mkdir()s its output bundle and requires the parent to
     exist; a fresh builder has neither (roam-112; run 29214000668 died post-compile).
  9. release.yml passes GN args by import(), never newline-flattened — a tr-flattened commented
     args file is ONE line whose first '#' comments out every arg, so slices silently build pure
     GN defaults (wrong arch, debug, component, no Sparkle); and it canary-checks the args took
     effect after gn gen plus asserts each slice's arch after compile (roam-114; run 29218872385).
  10. release.yml gates the assembled bundle's dyld resolution — every @rpath dependency of the
      framework must resolve via its own LC_RPATHs to a file inside the bundle (roam-121; the
      v0.0.1-alpha.1 install aborted at first launch on an unresolvable Sparkle rpath).
  11. release.yml stamps the tag-derived version into the renamed bundle (rename_bundle
      --bundle-version from GITHUB_REF_NAME) so the installed CFBundleVersion and the appcast
      sparkle:version share one comparable scheme (roam-120; Chromium's 7827.x otherwise outranks
      every tag version and Sparkle never offers an update).  12. release.yml's publish leg is re-cut-safe — any prior release for the tag is deleted before
      drafting, the fresh draft is tracked by id, and publish PATCHes that id (never edit-by-tag,
      which republished the stale release while the fixed draft stayed invisible; roam-124,
      run 29261520357).  13. ci.yml's Conventional-Commits check enumerates PR commits with --no-merges — GitHub's
      "Update branch" button injects a merge commit whose subject is not Conventional, and the
      check's contract is each AUTHORED commit, never platform merges (roam-134).  14. release.yml derives the stamped CFBundleVersion and the appcast sparkle:version from the tag
      via release_version.py (numeric, Sparkle-orderable) — never the raw tag string, which
      Sparkle's comparator cannot order across pre-releases (roam-141).
  15. release.yml runs the rebrand channel (rebrand_strings.py, roam-132) AFTER apply_patches.py
      and BEFORE the grit/resource compile (autoninja), followed by a post-substitution
      validation gate — a representative product string is rebranded, legal attribution stays
      "Chromium", and the channel is idempotent (--check clean) — or the release fails.
  16. release.yml reconciles the shared warm base through the runhook's --reconcile mode
      (roam-341; formerly reset --hard HEAD + clean -fd -e /roamux, roam-175) — the stack
      simulator matches only prefixes of the current stack, so a base left at a superseded
      stack (any patch-rewriting/deleting change since the last release) or carrying a prior
      release's rebrand mutations would otherwise fail — or silently contaminate — the build.
  17. nightly.yml's hosted suite opts into the disk-image mount (REQUIRE_DMG_MOUNT=1, roam-261).
      The mount is off the push path and off the required `lint` gate, so its only homes are
      tier-2 and this scheduled hosted run — and tier-2 is conditional on the capability var
      and unreachable for fork PRs (R15). Without this opt-in the one test covering the shipped
      Roamux.dmg's symlink/exec-bit preservation would depend on a single conditional job.
  18. The three self-hosted jobs (ci targeted-suite-selfhosted, nightly-selfhosted, release
      build-sign-package) each declare the job-level concurrency group `roamux-shared-base`
      (cancel-in-progress: false, queue: max): they reset, re-patch and re-point the SAME shared
      warm base, and until roam-279 their serialization was an accident of having one runner. No
      workflow-level group and no hosted job may be serialized (grill H5).
  19. release.yml validates ROAMUX_CANONICAL_OVERLAY in the machine-env step and ends with an
      always() step that restores the base's overlay symlink to it — refusing to link into a real
      directory and verifying with readlink; the restore step's three exit paths AND the
      machine-env step's guards/export are executed by tests, from scripts extracted out of the
      workflow (grill H6; tier2_job.sh already restores via its EXIT trap, release never did).
  20. Every self-hosted job declares timeout-minutes above GitHub's silent 6h default — a cold
      tier-2 exceeds it (nightly run 29827734729 was service-cancelled at exactly 6h00m on
      2026-07-21, roam-110's tier-2 twin); invariant 7 generalized (grill M9).
  21. The REQUIRED targeted-suite-selfhosted check is never skipped by the capability switch: an
      empty ROAMUX_CI_CHROMIUM_RUNNER selects a hosted runner (runs-on expression) and the job's
      first step fails red there. Branch protection treats a skipped required check as satisfied
      ("successful, skipped, or neutral"), so the old if:-gate was a vacuous pass. Forks stay
      skipped by the trust predicate (R15); nightly keeps its arm (not a required check)
      (roam-281 / grill H7).
  22. The Sparkle PRIVATE key never enters a keychain and touches exactly one release step: no
      workflow calls generate_keys (Sparkle's keychain import) or `security import`; the secret is
      bound to the sign step only, which sets umask 077 before writing the key file; staging
      validation verifies the downloaded appcast with the committed SUPublicEDKey through the pure
      Python reference verifier (no subprocess); the always() cleanup deletes the legacy
      roamux-release-verify keychain account, ACCOUNT-scoped (the service name is shared with the
      operator's own keys); and the machine-env file is parsed as strict KEY=value data, never
      sourced (roam-286 / grill C1 steps 3-5, M42, L11).
  23. Signing isolation (roam-290 / grill C1 steps 6-7): release.yml is split into two jobs —
      self-hosted `build` (contents: read, NO environment, NO secrets, produces unsigned ZIP + DMG
      and uploads `roamux-macos-universal2-unsigned`) and hosted `macos-26` `sign-and-publish`
      (`needs: build`, sole holder of `environment: release`, `contents: write`, and all signing
      secrets; dedicated `roamux-release-publish` concurrency; fails closed on Apple signed mode
      until #90 without executing builder-supplied signing code; validates exact handoff contents
      and isolates generated appcast output; binds draft/asset download/publish strictly by ID
      without ever deleting a published release; verifies bundle Info.plist continuity and enforces
      the single 0.0.1-alpha.11 key-rotation transition policy).
"""

import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

WORKFLOWS = pathlib.Path(__file__).resolve().parents[3] / ".github" / "workflows"

CAPABILITY_VAR = "ROAMUX_CI_CHROMIUM_RUNNER"
# roam-281: the required tier-2 job selects its runner by expression — the fixed label triple when
# the capability switch is non-empty, a hosted runner when it is empty (where the first step fails
# red). Pinned exactly; `self-hosted` must stay on the runs-on line for the enumeration helpers.
# roam-367: the one hosted macOS image label every hosted job uses (macOS 14 images were retired
# from GitHub Actions on 2026-11-02 and every macos-14 job was cancelled before its first step).
# An explicit version, not `macos-latest`, so an image move is a deliberate diff, made here and in
# the workflows together.
HOSTED_MACOS_LABEL = "macos-26"
RETIRED_MACOS_LABELS = ("macos-10.15", "macos-11", "macos-12", "macos-13", "macos-14")
SELFHOSTED_RUNS_ON_EXPR = ("${{ vars.ROAMUX_CI_CHROMIUM_RUNNER != '' && "
                           "fromJSON('[\"self-hosted\", \"macos\", \"chromium-builder\"]') || "
                           f"'{HOSTED_MACOS_LABEL}' }}}}")
MARKER = "ROAMUX_CHROMIUM_DEPENDENT"
FORK_CONDITION = "head.repo.fork"


def _read(name):
    path = WORKFLOWS / name
    if not path.exists():
        return None
    return path.read_text()


def _job_block(text, job_id):
    """The lines of one named job, independent of where it sits in the mapping.

    A new top-level job key (two-space indent, ends with ':') closes the block —
    the same rule _marked_job_blocks uses."""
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


def _marked_job_blocks(text):
    """Split a workflow into chunks per marked (Chromium-dependent) job, marker line included."""
    blocks, current, capturing = [], [], False
    for line in text.splitlines():
        if MARKER in line:
            if capturing and current:
                blocks.append("\n".join(current))
            current, capturing = [line], True
            continue
        if capturing:
            # A new top-level job key (two-space indent, ends with ':') closes the block.
            if line.startswith("  ") and not line.startswith("   ") and line.rstrip().endswith(":"):
                blocks.append("\n".join(current))
                current, capturing = [], False
            else:
                current.append(line)
    if capturing and current:
        blocks.append("\n".join(current))
    return blocks


_CJK_GATE_LOCALES = "ko,zh-CN,ja,zh-TW,zh-HK"


def _locale_verifier_line(lines):
    """Index of the release.yml line that INVOKES the roam-284 locale verifier:
    a shell command whose argv[0] is python3, whose script is rebrand_strings.py,
    and whose arguments contain the exact tokens ``--check`` and
    ``--verify-locales`` followed by the exact five-locale list. Comments, echoed
    commands and lookalike locale lists do not qualify."""
    import shlex
    for i, line in enumerate(lines):
        # Shell-aware split: '#' comments are dropped, and the argv ends at the
        # first command separator (; | || && & ( ) < >) so an echoed or chained
        # lookalike after the real command cannot satisfy the pin.
        try:
            lex = shlex.shlex(line.strip().rstrip("\\"), posix=True, punctuation_chars=True)
            lex.whitespace_split = True
            lex.commenters = "#"
            tokens = list(lex)
        except ValueError:
            continue
        argv = []
        for tok in tokens:
            if tok and all(c in ";|&()<>" for c in tok):
                break
            argv.append(tok)
        if not argv or argv[0] != "python3" or len(argv) < 2:
            continue
        if not argv[1].endswith("/rebrand_strings.py") and argv[1] != "rebrand_strings.py":
            continue
        if "--check" not in argv or "--verify-locales" not in argv:
            continue
        k = argv.index("--verify-locales")
        if k + 1 < len(argv) and argv[k + 1] == _CJK_GATE_LOCALES:
            return i
    return None


class WorkflowInvariantsTest(unittest.TestCase):
    def test_no_pull_request_target_anywhere(self):
        self.assertTrue(WORKFLOWS.is_dir(), f"missing {WORKFLOWS}")
        for wf in sorted(WORKFLOWS.glob("*.yml")):
            self.assertNotIn("pull_request_target", wf.read_text(),
                             f"{wf.name} uses the pull_request_target foot-gun")

    def test_ci_lint_job_exists_and_references_no_secrets(self):
        text = _read("ci.yml")
        self.assertIsNotNone(text, "ci.yml missing")
        self.assertIn("\n  lint:", text, "the stable `lint` job is load-bearing (required check)")
        # The tier-1 boundary is structural: nothing in ci.yml may reference secrets at all.
        self.assertNotIn("secrets.", text,
                         "ci.yml runs for fork PRs — it must reference no secrets")

    @staticmethod
    def _runs_on_selfhosted(block):
        return any("runs-on:" in l and "self-hosted" in l for l in block.splitlines())

    def _selfhosted_blocks(self, text):
        return [b for b in _marked_job_blocks(text) if self._runs_on_selfhosted(b)]

    def _hosted_blocks(self, text):
        return [b for b in _marked_job_blocks(text) if not self._runs_on_selfhosted(b)]

    def test_ci_hosted_announce_job_is_fork_aware(self):
        text = _read("ci.yml")
        self.assertIsNotNone(text, "ci.yml missing")
        blocks = self._hosted_blocks(text)
        self.assertTrue(blocks, "ci.yml must keep the hosted announce job (visible tier-2 status)")
        for block in blocks:
            self.assertIn(CAPABILITY_VAR, block, "announce job must reflect the capability state")
            self.assertIn(FORK_CONDITION, block, "announce job must be fork-aware (R15)")
            code = "\n".join(l for l in block.splitlines() if not l.strip().startswith("#"))
            fork_branch = code.find('if [ "$IS_FORK" = "true" ]')
            self.assertNotEqual(fork_branch, -1, "announce run body must branch on IS_FORK first")
            self.assertNotIn("exit 1", code,
                             "the announce job never fails — tier-2 work happens on self-hosted")

    def test_ci_selfhosted_job_has_exact_trust_predicate(self):
        # roam-36 (S5-1): the tier-2 predicate enumerates its arms exactly — protected-main pushes
        # and same-repo (non-fork) PRs. A broad non-PR catch-all must never appear.
        text = _read("ci.yml")
        self.assertIsNotNone(text, "ci.yml missing")
        blocks = self._selfhosted_blocks(text)
        self.assertTrue(blocks, "ci.yml must contain the self-hosted targeted-suite job (roam-36)")
        for block in blocks:
            # roam-281 (grill H7): the label triple is pinned INSIDE the runner-selection expression
            # — the fixed triple when the capability switch is non-empty, a hosted runner when it is
            # empty, so the required check can go red instead of being skipped. `self-hosted` stays
            # on the runs-on line, which is what every enumeration helper keys on.
            runs_on = next((l for l in block.splitlines() if l.strip().startswith("runs-on:")), "")
            self.assertIn(SELFHOSTED_RUNS_ON_EXPR, runs_on,
                          "self-hosted job must select the exact label triple by expression, with "
                          "a hosted fallback when the switch is empty (roam-281)")
            self.assertIn(CAPABILITY_VAR, block, "missing the capability variable")
            if_line = next((l for l in block.splitlines() if l.strip().startswith("if:")), "")
            self.assertNotIn(CAPABILITY_VAR, if_line,
                             "the capability switch must NOT skip the required job — a skipped "
                             "required check is a vacuous pass (roam-281 / H7)")
            self.assertIn("github.event_name == 'push' && github.ref == 'refs/heads/main'", block,
                          "missing the protected-main push arm")
            self.assertIn("github.event.pull_request.head.repo.fork == false", block,
                          "missing the same-repo (non-fork) PR arm (R15)")
            self.assertNotIn("event_name != 'pull_request'", block,
                             "broad non-PR catch-all is forbidden (S5-1)")

    def test_nightly_selfhosted_job_has_exact_trust_predicate(self):
        text = _read("nightly.yml")
        self.assertIsNotNone(text, "nightly.yml missing")
        blocks = self._selfhosted_blocks(text)
        self.assertTrue(blocks, "nightly.yml must contain the self-hosted nightly job (roam-36)")
        for block in blocks:
            self.assertIn("[self-hosted, macos, chromium-builder]", block,
                          "self-hosted job must pin the exact label triple")
            self.assertIn(CAPABILITY_VAR, block, "missing the capability-variable arm")
            self.assertIn("github.event_name == 'schedule'", block, "missing the schedule arm")
            self.assertIn("github.event_name == 'workflow_dispatch' && github.ref == 'refs/heads/main'",
                          block, "manual dispatch must be main-only")
            self.assertNotIn("event_name != 'pull_request'", block,
                             "broad non-PR catch-all is forbidden (S5-1)")

    def test_half_provisioned_placeholders_are_retired(self):
        for name in ("ci.yml", "nightly.yml"):
            text = _read(name)
            self.assertIsNotNone(text, f"{name} missing")
            self.assertNotIn("not wired yet", text,
                             f"{name}: roam-5's loud placeholder must be retired by roam-36")

    def test_nightly_scheduled_and_gated(self):
        text = _read("nightly.yml")
        self.assertIsNotNone(text, "nightly.yml missing")
        self.assertIn("schedule:", text, "nightly must be scheduled")
        blocks = _marked_job_blocks(text)
        self.assertTrue(blocks, "nightly.yml must mark its Chromium-dependent work")
        for block in blocks:
            self.assertIn(CAPABILITY_VAR, block,
                          "nightly Chromium work lacks the capability gate")

    def test_nightly_hosted_suite_opts_into_the_dmg_mount(self):
        # Invariant 17 (roam-261). The hosted nightly run is the mount's only
        # home that is NOT conditional on vars.ROAMUX_CI_CHROMIUM_RUNNER, so
        # dropping this opt-in would quietly reduce coverage of the shipped
        # Roamux.dmg to a single conditional job.
        text = _read("nightly.yml")
        self.assertIsNotNone(text, "nightly.yml missing")
        block = _job_block(text, "hermetic-suite")
        self.assertIsNotNone(block, "nightly.yml has no hermetic-suite job")
        # Assert ONE logical run command carries both — asserting the two
        # strings independently would pass with the opt-in parked on an
        # unrelated step, where the unittest process never sees it. Job order
        # is irrelevant because the block is keyed by name, not position.
        runs = [l for l in block.replace("\\\n", " ").splitlines()
                if "unittest discover" in l]
        self.assertEqual(1, len(runs), f"expected 1 discovery run, got {runs}")
        self.assertIn("REQUIRE_DMG_MOUNT=1", runs[0],
                      "nightly's hosted suite must opt into the disk-image "
                      "mount on the discovery command itself (roam-261)")

    def test_release_binds_environment_and_tag_triggers_only(self):
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        build = _job_block(text, RELEASE_BUILD_JOB)
        sign = _job_block(text, RELEASE_SIGN_JOB)
        self.assertIsNotNone(build, f"release.yml missing {RELEASE_BUILD_JOB} job")
        self.assertIsNotNone(sign, f"release.yml missing {RELEASE_SIGN_JOB} job")
        self.assertNotIn("environment:", build,
                         "self-hosted build job must NOT bind environment: release (roam-290)")
        self.assertRegex(sign, r"(?m)^    environment:\s*release\s*$",
                         "hosted sign-and-publish job must bind the protected release Environment")
        # Structural on:-block parsing (S8-2): triggers are ONLY push.tags v* + workflow_dispatch.
        lines = text.splitlines()
        on_start = next(i for i, l in enumerate(lines) if l.rstrip() == "on:")
        on_block = []
        for line in lines[on_start + 1:]:
            if line.strip() and not line.startswith(" "):
                break  # next top-level key ends the on: block
            on_block.append(line)
        on_text = "\n".join(on_block)
        triggers = [l.strip().rstrip(":") for l in on_block
                    if l.startswith("  ") and not l.startswith("   ") and l.strip().endswith(":")]
        self.assertEqual(sorted(triggers), ["push", "workflow_dispatch"],
                         f"release triggers must be exactly push+workflow_dispatch, got {triggers}")
        self.assertIn("tags:", on_text, "release push trigger must be tag-scoped")
        self.assertNotIn("branches", on_text, "release must not trigger on branch pushes")
        tag_patterns = [l.strip().lstrip("- ").strip('"') for l in on_block if l.strip().startswith("- ")]
        self.assertEqual(tag_patterns, ["v*"], f"release tags must be exactly v*, got {tag_patterns}")

    def test_release_reconciles_base_before_runhook(self):
        # roam-175 (invariant 16): the runhook's stack simulator matches only prefixes
        # of the CURRENT stack, so release must reconcile the shared base first. Since
        # roam-341 that reconcile is the runhook's own --reconcile mode (git read-tree
        # --reset -u to "HEAD + the stack", clean -fd -e /roamux, index back to HEAD),
        # which leaves byte-identical patched files untouched; the workflow must NOT
        # reset or clean the base itself any more — a `reset --hard` reintroduced here
        # would rewrite every patched file and restore the wholesale re-invalidation.
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        build = _job_block(text, RELEASE_BUILD_JOB)
        sign = _job_block(text, RELEASE_SIGN_JOB)
        self.assertIsNotNone(build); self.assertIsNotNone(sign)
        code = "\n".join(l for l in build.splitlines() if not l.lstrip().startswith("#"))
        runhook = [l for l in code.splitlines() if "apply_patches.py" in l]
        self.assertEqual(len(runhook), 1, "release.yml build job: exactly one runhook invocation")
        self.assertIn("--reconcile", runhook[0], "release.yml: the runhook must run in --reconcile mode")
        self.assertLess(code.find("apply_patches.py"), code.find("rebrand_strings.py"),
                        "reconcile + runhook must precede the rebrand")
        self.assertNotIn("reset --hard", code, "release.yml: the shell must not reset the base (roam-341)")
        self.assertNotIn("clean -fd", code, "release.yml: the shell must not clean the base (roam-341)")
        self.assertNotIn("clean -fdx", text, "clean -x would nuke the warm out dirs")
        self.assertNotIn("clean -ffd", text, "clean -ff would enter submodules")
        self.assertNotIn("apply_patches.py", sign, "hosted sign-and-publish must never touch a Chromium base")
        self.assertNotIn("rebrand_strings.py", sign, "hosted sign-and-publish must never run rebrand")

    def test_release_resolves_chromium_src_from_machine_env(self):
        # roam-108: machine paths come from the runner machine-env file contract
        # (~/roamux-runner/.env), required + read and parsed unconditionally (never sourced,
        # roam-286), fail-loud — never a
        # workspace-relative Chromium path (actions/checkout git-cleans the workspace, so a
        # checkout inside it cannot durably exist on the v1 personal-machine builder).
        text = _job_block(_read("release.yml") or "", RELEASE_BUILD_JOB)
        self.assertIsNotNone(text, "release.yml build job missing")
        self.assertNotIn("${{ github.workspace }}/chromium", text,
                         "CHROMIUM_SRC must not be workspace-relative (roam-108)")
        self.assertIn('env_file="${HOME}/roamux-runner/.env"', text,
                      "the machine-env file contract must be pinned to the runbook path")
        lines = text.splitlines()
        self.assertTrue(any("-f" in l and "env_file" in l for l in lines),
                        "the .env existence check must be explicit")
        self.assertTrue(any("::error::" in l and "env_file" in l for l in lines),
                        "the missing-file case must fail loudly")
        self.assertNotIn('. "${env_file}"', text,
                         "roam-286: the machine-env file is parsed as data, never sourced")
        self.assertIn("=~ $pat", text, "roam-286: the strict KEY=value parser must be present")
        self.assertIn('done < "${env_file}"', text,
                      "roam-286: the parser reads the .env file line by line")
        self.assertFalse(any("ROAMUX_CHROMIUM_SRC:-" in l and "env_file" in l for l in lines),
                         "sourcing must be unconditional, not guarded on an injected variable")
        self.assertTrue(any("::error::" in l and "ROAMUX_CHROMIUM_SRC" in l for l in lines),
                        "missing/invalid ROAMUX_CHROMIUM_SRC must fail loudly")
        self.assertTrue(any("CHROMIUM_SRC=" in l and "GITHUB_ENV" in l for l in lines),
                        "the resolved CHROMIUM_SRC must be exported via GITHUB_ENV")

    def test_release_puts_depot_tools_on_path(self):
        # roam-108: gn/autoninja need depot_tools; the workflow must put ROAMUX_DEPOT_TOOLS on
        # PATH mechanically (tier2_job.sh:14 is the sibling consumer) and fail loudly without it.
        text = _job_block(_read("release.yml") or "", RELEASE_BUILD_JOB)
        self.assertIsNotNone(text, "release.yml build job missing")
        lines = text.splitlines()
        self.assertTrue(any("::error::" in l and "ROAMUX_DEPOT_TOOLS" in l for l in lines),
                        "missing/invalid ROAMUX_DEPOT_TOOLS must fail loudly")
        self.assertTrue(any("ROAMUX_DEPOT_TOOLS" in l and "GITHUB_PATH" in l for l in lines),
                        "depot_tools must reach later steps via GITHUB_PATH")

    def test_release_job_declares_generous_timeout(self):
        # roam-110: with no explicit timeout-minutes, GitHub's default 6h job cap applies on
        # self-hosted runners too, and a cold universal2 build is service-cancelled mid-compile
        # (run 29195822447 died at exactly 6h00m). Pin an explicit, generous bound on build and
        # an explicit bound on hosted sign-and-publish.
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        build = _job_block(text, RELEASE_BUILD_JOB)
        sign = _job_block(text, RELEASE_SIGN_JOB)
        self.assertIsNotNone(build); self.assertIsNotNone(sign)
        b_to = _job_scalar(build, "timeout-minutes")
        self.assertIsNotNone(b_to, "build must declare timeout-minutes explicitly "
                             "(GitHub's silent default is 6h — too short for a cold build)")
        self.assertRegex(b_to, r"^\d+$")
        self.assertGreaterEqual(int(b_to), 720,
                                "release build timeout must comfortably exceed the 6h default")
        s_to = _job_scalar(sign, "timeout-minutes")
        self.assertIsNotNone(s_to, "sign-and-publish must declare timeout-minutes explicitly")
        self.assertRegex(s_to, r"^\d+$")
        self.assertGreaterEqual(int(s_to), 15)

    def test_release_creates_universal_out_dir_before_universalizer(self):
        # roam-112: chrome/installer/mac/universalizer.py os.mkdir()s its output bundle path, so
        # its PARENT (out/Release) must exist; a fresh builder has neither, and run 29214000668
        # died with FileNotFoundError after both arch slices had built successfully. The workflow
        # must create the dir before the invocation (workflow-side fix — the upstream script is
        # not ours to edit in place).
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        lines = text.splitlines()
        mk = next((i for i, l in enumerate(lines)
                   if "mkdir -p" in l and "/out/Release\"" in l), None)
        self.assertIsNotNone(
            mk, "the universal out dir must be created (mkdir -p .../out/Release)")
        uni = next((i for i, l in enumerate(lines) if "universalizer.py" in l), None)
        self.assertIsNotNone(uni, "universalizer invocation missing from release.yml")
        self.assertLess(mk, uni, "out/Release must be created BEFORE the universalizer runs")

    def test_release_gn_args_are_imported_not_flattened(self):
        # roam-114: tr-flattening a commented GN args file yields ONE line whose first '#'
        # comments out every argument INCLUDING the appended target_cpu — run 29218872385 built
        # both slices as arm64 debug component builds with Sparkle off, undetected until lipo
        # refused to merge two same-arch binaries hours later. The args must be import()ed
        # (newlines survive), canary-checked right after gn gen (fail in seconds, not hours),
        # and each slice's arch asserted after compile.
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        self.assertNotIn("tr '\\n' ' '", text,
                         "GN args must never be newline-flattened — a leading comment swallows "
                         "the whole flattened line")
        lines = text.splitlines()
        self.assertTrue(any("import(" in l and "release.gn" in l for l in lines),
                        "gn gen must import() the release args file from the source tree")
        self.assertTrue(any("is_official_build" in l for l in lines),
                        "args canary missing: is_official_build must be verified after gn gen")
        self.assertTrue(any("lipo -archs" in l and "Release-${cpu}" in l for l in lines),
                        "per-slice arch assert missing: each slice must prove its target_cpu")

    def test_release_gates_framework_rpath(self):
        # roam-121: an unresolvable @rpath dependency on the framework aborts the
        # installed app at first launch (dyld: "no LC_RPATH's found"); the pipeline
        # must gate dyld resolution right after bundle assembly, not on a user's Mac.
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        self.assertIn("check_framework_rpath.py", text,
                      "the framework rpath gate must run in the release pipeline")

    def test_release_stamps_tag_version_into_bundle(self):
        # roam-120: Sparkle compares appcast sparkle:version against the installed
        # CFBundleVersion; without the tag stamp, Chromium's 7827.x outranks every
        # tag version and no update is ever offered. (roam-141: the stamped value is
        # now the numeric encoding release_version.py derives from GITHUB_REF_NAME.)
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        lines = text.splitlines()
        self.assertTrue(any("rename_bundle.py" in l and "--bundle-version" in l
                            for l in lines),
                        "rename_bundle must stamp a tag-derived CFBundleVersion")
        self.assertTrue(any("release_version.py" in l and "GITHUB_REF_NAME" in l
                            for l in lines),
                        "the stamped version must derive from the pushed tag")

    def test_release_publish_is_recut_safe(self):
        # roam-124 / roam-290 (E8-01): automatic DELETE is disabled because GitHub's DELETE API
        # has no atomic draft-only precondition (a draft could be published between list and
        # delete). Both pre-create and post-create passes reject any published release, stale
        # drafts fail closed for manual operator removal, assets are downloaded strictly by asset
        # ID from RELEASE_ID, and publish PATCHes that exact id (never gh release edit).
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        self.assertNotIn("gh release edit", text,
                         "publish must address the release by id, never by tag")
        code = "\n".join(l for l in text.splitlines() if not l.lstrip().startswith("#"))
        self.assertNotIn("-X DELETE", code,
                         "release.yml must never automatically DELETE a release (E8-01: no atomic draft-only precondition)")
        self.assertNotIn("--method DELETE", code)
        sign = _job_block(text, RELEASE_SIGN_JOB)
        self.assertIsNotNone(sign, f"release.yml missing {RELEASE_SIGN_JOB} job")
        lines = sign.splitlines()
        self.assertTrue(any("RELEASE_ID" in l and "GITHUB_ENV" in l for l in lines),
                        "the draft id must be captured for the publish step")
        # roam-285 (M2): the latest mark is CONDITIONAL (release_version.py --at-least);
        # the K2 feed contract is still expressed through make_latest on the by-id PATCH.
        self.assertTrue(any('make_latest="$ml"' in l for l in lines),
                        "publish must mark latest conditionally (K2 feed contract, roam-285)")
        # roam-126: captured release_id must be numerically guarded.
        self.assertTrue(any("*[!0-9]*" in l for l in lines),
                        "the captured release id must be numerically guarded")
        # roam-290 (P5-02): staging must download assets by asset ID from release_id, not by tag.
        self.assertNotIn("gh release download", sign,
                         "staging must download assets by asset ID from release_id, never by tag")
        self.assertIn("releases/${release_id}/assets", sign,
                      "staging must resolve asset IDs from the created draft release_id")

    def test_ci_commit_check_skips_merge_commits(self):
        # roam-134: GitHub's Update-branch button injects "Merge branch 'main' into ..."
        # commits; the Conventional-Commits check must enumerate authored commits only.
        text = _read("ci.yml")
        self.assertIsNotNone(text, "ci.yml missing")
        lines = text.splitlines()
        rev_list_lines = [l for l in lines if "rev-list" in l]
        self.assertTrue(rev_list_lines, "the commit check must enumerate via rev-list")
        for l in rev_list_lines:
            self.assertIn("--no-merges", l,
                          "rev-list must skip merge commits (Update-branch friction)")

    @staticmethod
    def _reconstruct_shell_commands(script):
        cmds, cur = [], []
        for line in script.splitlines():
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            cur.append(s)
            if not s.endswith("\\"):
                cmds.append(" ".join(c.rstrip("\\").strip() for c in cur))
                cur = []
        if cur:
            cmds.append(" ".join(c.rstrip("\\").strip() for c in cur))
        return cmds

    @classmethod
    def _assert_numeric_appcast_version(cls, sign_step_script):
        cmds = cls._reconstruct_shell_commands(sign_step_script)
        producers = [c for c in cmds
                     if 'appcast_ver=' in c and "release_version.py" in c
                     and '--tag "${TAG}"' in c and "--field bundle" in c]
        assert len(producers) == 1, f"expected 1 numeric appcast_ver producer, got {producers}"
        gen = [c for c in cmds if "generate_appcast.py" in c]
        assert len(gen) == 1, f"expected 1 generate_appcast.py invocation, got {gen}"
        assert '--version "${appcast_ver}"' in gen[0], (
            f"generate_appcast.py must pass numeric --version \"${{appcast_ver}}\", got: {gen[0]}"
        )
        assert "TAG#v" not in gen[0], "appcast must never pass raw TAG#v (roam-141)"

    def test_release_versions_are_numeric_via_release_version(self):
        # roam-141 / roam-290 (E8-05): Sparkle only orders numeric versions; both the stamped
        # CFBundleVersion (build) and the multi-line generate_appcast.py --version argument
        # (sign-and-publish) must come from release_version.py --field bundle, never raw TAG#v.
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        build_lines = (_job_block(text, RELEASE_BUILD_JOB) or "").splitlines()
        self.assertTrue(any("release_version.py" in l and "--field bundle" in l for l in build_lines),
                        "the stamped bundle version must be derived numerically")
        self.assertFalse(any("--bundle-version" in l and "GITHUB_REF_NAME#v" in l for l in build_lines),
                         "rename_bundle must not stamp the raw tag string (roam-141)")
        sign_steps = _release_job_steps(RELEASE_SIGN_JOB)
        sign_i = _release_step_index(sign_steps, f"name: {SIGN_STEP_NAME}")
        self.assertIsNotNone(sign_i)
        script = _step_run_script(sign_steps[sign_i]) or ""
        self._assert_numeric_appcast_version(script)
        # Regression (E8-05): replacing --version "${appcast_ver}" with "${TAG#v}" on a continued
        # line must fail the check.
        mutated = script.replace('--version "${appcast_ver}"', '--version "${TAG#v}"')
        self.assertNotEqual(mutated, script)
        with self.assertRaises(AssertionError):
            self._assert_numeric_appcast_version(mutated)

    def test_release_runs_rebrand_channel_and_gate_in_order(self):
        # roam-132: the rebrand channel is a governed build step. It must run AFTER
        # apply_patches.py (patches land first) and BEFORE the grit/resource compile
        # (autoninja bakes the .pak strings), and be followed by a validation gate that
        # proves a product string rebranded, legal attribution survived, and the pass is
        # idempotent (--check clean). Ordering + gate are pinned structurally.
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        lines = text.splitlines()

        def _first(pred):
            return next((i for i, l in enumerate(lines) if pred(l)), None)

        apply_i = _first(lambda l: "apply_patches.py" in l)
        rebrand_i = _first(lambda l: "rebrand_strings.py" in l and "--check" not in l)
        compile_i = _first(lambda l: "autoninja -C" in l)  # the compile command, not a comment
        self.assertIsNotNone(rebrand_i, "release.yml must invoke the rebrand channel "
                                        "(rebrand_strings.py)")
        self.assertIsNotNone(apply_i, "apply_patches.py invocation missing")
        self.assertIsNotNone(compile_i, "autoninja (resource compile) missing")
        self.assertLess(apply_i, rebrand_i,
                        "rebrand must run AFTER apply_patches.py")
        self.assertLess(rebrand_i, compile_i,
                        "rebrand must run BEFORE the grit/resource compile (autoninja)")

        # Post-substitution validation gate.
        check_i = _first(lambda l: "rebrand_strings.py" in l and "--check" in l)
        self.assertIsNotNone(check_i, "the rebrand gate must assert idempotency via --check")
        self.assertLess(rebrand_i, check_i, "the --check gate runs after the rebrand pass")
        self.assertLess(check_i, compile_i, "the rebrand gate must pass before the compile")
        self.assertTrue(any("The Chromium Authors" in l for l in lines),
                        "the gate must assert legal attribution stays 'Chromium'")
        self.assertTrue(any("::error::rebrand gate" in l for l in lines),
                        "the rebrand gate must fail the release loudly (::error::)")
        # roam-284: the CJK locale verifier — a python3 INVOCATION (not a comment,
        # not an echo) of rebrand_strings.py whose argv carries --check and the
        # exact five-locale token, after the plain --check gate, before the compile.
        verify_i = _locale_verifier_line(lines)
        self.assertIsNotNone(verify_i, "release.yml must run the locale verifier: python3 "
                                       "rebrand_strings.py --check --verify-locales "
                                       f"{_CJK_GATE_LOCALES} (roam-284)")
        self.assertLess(check_i, verify_i, "the locale verifier runs after the plain --check gate")
        self.assertLess(verify_i, compile_i, "the locale verifier must pass before the compile")

    def test_locale_verifier_pin_rejects_lookalikes(self):
        # The pin's negative space (roam-284 review F4): a printed command, a
        # commented one, a wrong/malformed locale list or a missing --check must NOT
        # satisfy it — otherwise the pin proves nothing about the release gate.
        lines = _read("release.yml").splitlines()
        i = _locale_verifier_line(lines)
        self.assertIsNotNone(i)
        good = lines[i]
        for bad in (
            good.replace("python3", "echo python3", 1),
            good.replace("python3", "# python3", 1),
            good.replace("zh-HK", "zh-HK-TYPO"),
            good.replace("ko,zh-CN,ja,zh-TW,zh-HK", "ko,zh-CN,ja,zh-TW"),
            good.replace("--check ", ""),
            good.replace("--verify-locales ko,zh-CN,ja,zh-TW,zh-HK", "--verify-locales"),
            # Shell-structure lookalikes (review iteration 1): the locale argument
            # must reach python3, not an echo after a separator or a comment.
            good.replace("--check --verify-locales", "--check ; echo --verify-locales"),
            good.replace("--check --verify-locales", "--check && echo --verify-locales"),
            good.replace("--check --verify-locales", "--check | echo --verify-locales"),
            good.replace("--check --verify-locales", "--check # --verify-locales"),
            good.replace("--check --verify-locales", "--check; echo --verify-locales"),
        ):
            with self.subTest(bad=bad.strip()[:60]):
                self.assertNotEqual(bad, good)
                mutated = lines[:i] + [bad] + lines[i + 1:]
                self.assertIsNone(_locale_verifier_line(mutated))

    def test_release_isolated_hosted_job_refuses_apple_signed_mode_and_builder_signing_code(self):
        # roam-290 (C1 trust boundary, superseding pre-split roam-97 workflow pins):
        # Apple signing secrets may never touch the self-hosted builder, and untrusted
        # builder-produced Chromium Packaging/ Python must NEVER be transferred to or imported by
        # the hosted secrets-bearing sign-and-publish job. Until #90 provides trusted hosted Apple
        # signing tooling, sign-and-publish resolves signing_mode.py (preserving partial-secret
        # fail-fast) and fails closed on `signed`. sign_roamux.py + test_release_signing.py stay
        # intact for #90.
        text = _read("release.yml")
        self.assertIsNotNone(text, "release.yml missing")
        code = "\n".join(l for l in text.splitlines() if not l.lstrip().startswith("#"))
        self.assertNotIn("--mode signed", code,
                         "release.yml must not run sign_roamux.py --mode signed across the untrusted builder boundary (roam-290)")
        self.assertNotIn("Chromium Packaging", code,
                         "builder-produced Chromium Packaging/ Python must never cross into release.yml signing")
        self.assertNotIn("ROAMUX_CHROMIUM_OUT", code,
                         "hosted sign-and-publish must not point at builder Chromium build outputs")
        sign = _job_block(text, RELEASE_SIGN_JOB)
        self.assertIsNotNone(sign)
        self.assertIn("signing_mode.py", sign,
                      "hosted sign-and-publish must still run signing_mode.py (partial-secret fail-fast)")

    def test_workflows_carry_spdx(self):
        for wf in sorted(WORKFLOWS.glob("*.yml")):
            head = "\n".join(wf.read_text().splitlines()[:3])
            self.assertIn("SPDX-License-Identifier: Apache-2.0", head,
                          f"{wf.name} missing SPDX header")


if __name__ == "__main__":
    unittest.main()


def _runs_on_is_selfhosted(lines):
    """True when a job's `runs-on:` names the self-hosted label, whether inline
    (`runs-on: [self-hosted, ...]`) or as a multiline label list."""
    live = [l for l in lines if not l.strip().startswith("#")]
    for i, line in enumerate(live):
        if not line.strip().startswith("runs-on:"):
            continue
        rest = line.split("runs-on:", 1)[1].strip()
        if rest:
            return "self-hosted" in rest
        indent = len(line) - len(line.lstrip())
        for cont in live[i + 1:]:
            if not cont.strip():
                continue
            if len(cont) - len(cont.lstrip()) <= indent:
                break
            if "self-hosted" in cont:
                return True
        return False
    return False


def _executable_text(body):
    """Drop echoed text so a log line cannot masquerade as an invocation:
    `run: echo "bash .../require_ac_power.sh"` prints a command, it does not run
    one. Deliberately narrow — truncating at `echo` rather than stripping all
    quoted text, because real commands legitimately carry quoted arguments
    (e.g. "${CHROMIUM_SRC}/.../universalizer.py"). Erring toward truncation is
    safe here: it can only cause a missing-protection failure, never a false
    pass. Comments are stripped by the caller."""
    out = []
    for line in body.splitlines():
        m = re.search(r"(?:^|[\s|&;(])echo(?:\s|$)", line)
        out.append(line[:m.start()] if m else line)
    return "\n".join(out)


# An INVOCATION, not a mention: `caffeinate` must be followed by flags and a
# command, and the gate must actually be run. A bare substring anywhere in the
# job (a comment stripped earlier, a log line, an unrelated wrapped command)
# must not count as protection.
_RE_TIER2 = re.compile(r"(?:^|[\s|])bash\s+\S*tier2_job\.sh\b", re.M)
_RE_GATE = re.compile(r"(?:^|[\s|])bash\s+\S*require_ac_power\.sh\b", re.M)
_RE_CAFFEINATE = re.compile(r"(?:^|[\s|])caffeinate\s+-\S+\s+\S", re.M)


class SelfHostedPowerProtectionTest(unittest.TestCase):
    """roam-258: every self-hosted job must be power-protected.

    The builder idle-sleeps after ~1 minute on battery, which kills long jobs with NO failing step
    and looks nearly identical to a builder network drop. Protection means BOTH: a fail-fast
    pre-flight so a battery start is refused in seconds, and a caffeinate assertion over the long
    commands so an unplug mid-run is survivable. Enumeration is deliberately independent of the
    ROAMUX_CHROMIUM_DEPENDENT marker — release.yml's job carries no such marker, so a
    marker-based scan would silently skip the longest job of the three.
    """

    GATE = "require_ac_power.sh"

    def _selfhosted_jobs(self):
        """{(workflow, job_name): job_text} for every job whose runs-on is self-hosted.
        Hoisted to the module-level _selfhosted_jobs() by roam-279 (its invariants
        enumerate the same three jobs); the parse is unchanged."""
        return _selfhosted_jobs()

    def test_enumeration_finds_the_known_selfhosted_jobs(self):
        # Non-vacuous: a broken parser must fail here rather than pass the
        # coverage test below by finding nothing.
        found = {(w, j) for (w, j) in self._selfhosted_jobs()}
        for expected in (("ci.yml", "targeted-suite-selfhosted"),
                         ("nightly.yml", "nightly-selfhosted"),
                         ("release.yml", RELEASE_BUILD_JOB)):
            self.assertIn(expected, found, f"parser missed {expected}; found {sorted(found)}")

    def test_every_selfhosted_job_is_power_protected(self):
        for (wf, job), text in self._selfhosted_jobs().items():
            with self.subTest(f"{wf}:{job}"):
                body = _executable_text("\n".join(
                    l for l in text.splitlines()
                    if not l.strip().startswith("#")))
                if _RE_TIER2.search(body):
                    # Protection is proven behaviourally in test_tier2_job.py
                    # (re-exec under caffeinate + the gate before any side effect).
                    continue
                # Otherwise the job must carry BOTH halves itself, as real
                # invocations — a bare occurrence could wrap something
                # incidental while the actual long body stays exposed.
                self.assertRegex(body, _RE_GATE,
                                 f"{wf}:{job} does not INVOKE the power pre-flight")
                self.assertRegex(body, _RE_CAFFEINATE,
                                 f"{wf}:{job} does not wrap a command in caffeinate")

    def test_release_long_builds_are_caffeinated(self):
        build = _job_block((WORKFLOWS / "release.yml").read_text(), RELEASE_BUILD_JOB)
        self.assertIsNotNone(build, "release.yml missing build job")
        body = _executable_text("\n".join(
            l for l in build.splitlines() if not l.strip().startswith("#")))
        for cmd in ("autoninja", "universalizer.py"):
            idx = body.find(cmd)
            self.assertGreater(idx, 0, f"{cmd} not found")
            line_start = body.rfind("\n", 0, idx) + 1
            self.assertIn("caffeinate", body[line_start:idx],
                          f"the long `{cmd}` invocation must be wrapped in caffeinate")

    @staticmethod
    def _assert_power_gate_immediately_follows_checkout(job_text):
        steps = _job_steps(job_text)
        idx = [i for i, st in enumerate(steps) if "actions/checkout" in st]
        assert idx, "release build job must check out the overlay"
        assert idx[-1] + 1 < len(steps), "no step after checkout"
        after = _executable_text(steps[idx[-1] + 1])
        assert _RE_GATE.search(after), (
            "the power gate must be the FIRST step after checkout, "
            f"but that step is: {after.splitlines()[0].strip()}"
        )

    def test_release_power_gate_is_the_first_step_after_checkout(self):
        # The frozen invariant, job-scoped to `build` and using _job_steps so an unnamed
        # `- run:` step inserted between checkout and the AC gate cannot slip past (roam-290/P5-03).
        build = _job_block((WORKFLOWS / "release.yml").read_text(), RELEASE_BUILD_JOB)
        self.assertIsNotNone(build, "release.yml missing build job")
        self._assert_power_gate_immediately_follows_checkout(build)

    def test_power_gate_check_rejects_intervening_unnamed_step(self):
        build = _job_block((WORKFLOWS / "release.yml").read_text(), RELEASE_BUILD_JOB)
        self.assertIsNotNone(build)
        mutated = build.replace(
            "        uses: actions/checkout@v4\n",
            "        uses: actions/checkout@v4\n      - run: echo sneaky\n",
            1,
        )
        self.assertNotEqual(mutated, build)
        with self.assertRaises(AssertionError):
            self._assert_power_gate_immediately_follows_checkout(mutated)

    def test_release_power_gate_precedes_the_expensive_steps(self):
        build = _job_block((WORKFLOWS / "release.yml").read_text(), RELEASE_BUILD_JOB)
        self.assertIsNotNone(build, "release.yml missing build job")
        body = "\n".join(l for l in build.splitlines()
                          if not l.strip().startswith("#"))
        gate = body.find(self.GATE)
        self.assertGreater(gate, 0, "release.yml build job must run the power pre-flight")
        for expensive in ("fetch_sparkle.py", "apply_patches.py", "autoninja",
                          "universalizer.py"):
            at = body.find(expensive)
            self.assertGreater(at, 0, f"{expensive} vanished from release.yml build job")
            self.assertLess(gate, at, f"the power gate must precede `{expensive}`")


# ---------------------------------------------------------------------------------------------
# roam-279 (grill H5 / H6 / M9-timeout). Three self-hosted jobs reset, re-patch and re-point the
# SAME shared warm base; the invariants below make their mutual exclusion, the release symlink
# restore and an explicit job timeout structural instead of an accident of having one runner.

SHARED_BASE_GROUP = "roamux-shared-base"
# Queue depth the group declares. "max" keeps every waiting job (up to 100) instead of GitHub's
# default single pending slot, where a NEWER arrival cancels the older pending job — with tier-2 a
# required check, a busy day would turn into re-run duty. This is the single knob of the documented
# fallback: set it to None if GitHub ever rejects `queue:` at job level and the assertion flips to
# "no queue key" (the runner doc and the acceptance wording change with it — roam-279 plan §5).
SHARED_BASE_QUEUE = "max"
# Strictly above GitHub's silent 6h (360 min) default, which applies to self-hosted runners too:
# a cold tier-2 exceeds it (nightly run 29827734729 was service-cancelled at exactly 6h00m on
# 2026-07-21 — the tier-2 twin of roam-110's release case).
SELFHOSTED_TIMEOUT_FLOOR = 420
RELEASE_BUILD_JOB = "build"
RELEASE_SIGN_JOB = "sign-and-publish"
RELEASE_PUBLISH_GROUP = "roamux-release-publish"
UNSIGNED_ARTIFACT_NAME = "roamux-macos-universal2-unsigned"
FINAL_ARTIFACT_NAME = "roamux-macos-universal2"
APPLE_SIGNING_SECRETS = (
    "ROAMUX_DEVELOPER_ID_CERT_P12",
    "ROAMUX_DEVELOPER_ID_CERT_PASSWORD",
    "ROAMUX_NOTARY_KEY_ID",
    "ROAMUX_NOTARY_ISSUER_ID",
    "ROAMUX_NOTARY_PRIVATE_KEY",
)
KNOWN_SELFHOSTED_JOBS = (("ci.yml", "targeted-suite-selfhosted"),
                         ("nightly.yml", "nightly-selfhosted"),
                         ("release.yml", RELEASE_BUILD_JOB))
KNOWN_HOSTED_JOBS = (("ci.yml", "lint"), ("ci.yml", "governance"), ("ci.yml", "targeted-suite"),
                     ("nightly.yml", "hermetic-suite"), ("issue-link.yml", "check-issue-link"),
                     ("release.yml", RELEASE_SIGN_JOB))
RELEASE_PUBLISH_HOSTED_JOBS = {("release.yml", RELEASE_SIGN_JOB)}


def _jobs(text):
    """{job_name: job_text} for every job of one workflow, in file order. A job key is exactly
    two-space indented and ends with ':'; everything up to the next job key is its text
    (comment lines included — consumers strip what they must)."""
    jobs, name, buf, in_jobs = {}, None, [], False
    for line in text.splitlines():
        if line.startswith("jobs:"):
            in_jobs = True
            continue
        if not in_jobs:
            continue
        stripped = line.strip()
        if (line.startswith("  ") and not line.startswith("   ")
                and stripped.endswith(":") and not stripped.startswith("#")):
            if name is not None:
                jobs[name] = "\n".join(buf)
            name, buf = stripped[:-1], []
        elif name is not None:
            buf.append(line)
    if name is not None:
        jobs[name] = "\n".join(buf)
    return jobs


def _all_jobs():
    """{(workflow, job_name): job_text} across every workflow file."""
    out = {}
    for wf in sorted(list(WORKFLOWS.glob("*.yml")) + list(WORKFLOWS.glob("*.yaml"))):
        for name, text in _jobs(wf.read_text()).items():
            out[(wf.name, name)] = text
    return out


def _selfhosted_jobs():
    """{(workflow, job_name): job_text} for every job whose runs-on DECLARATION is self-hosted.
    Parsed structurally — `targeted-suite` merely echoes "self-hosted" in a log line and is
    hosted — for inline `[a, b]` and multiline `- a` label lists alike."""
    return {k: t for k, t in _all_jobs().items() if _runs_on_is_selfhosted(t.splitlines())}


class HostedMacosImageTest(unittest.TestCase):
    """roam-367: every hosted macOS job names the one supported image label; none names a
    retired one. A retired label does not fail the job, it cancels it with zero steps, so a
    stale pin shows up only as instant red on the next PR."""

    # Any hosted macOS image label: versioned (macos-26), aliases (macos-latest, macos-26-large)
    # and Xcode-named images (xcode-27). The self-hosted triple's bare `macos` does not match.
    LABEL_RE = re.compile(r"(?<![\w-])(?:macos-[0-9a-z][0-9a-z.\-]*|xcode-[0-9][0-9.]*)(?![\w.-])")

    @staticmethod
    def _runs_on_declaration(job_text):
        """The whole `runs-on:` declaration: its line plus any deeper-indented continuation
        lines (a multiline label list or a mapping such as `group:`/`labels:`)."""
        lines = job_text.splitlines()
        for i, line in enumerate(lines):
            if line.strip().startswith("runs-on:"):
                indent = len(line) - len(line.lstrip())
                block = [line]
                for nxt in lines[i + 1:]:
                    if nxt.strip() and (len(nxt) - len(nxt.lstrip())) <= indent:
                        break
                    block.append(nxt)
                return "\n".join(l.split("#", 1)[0] for l in block)
        return ""

    @classmethod
    def _labels_in(cls, job_text):
        return cls.LABEL_RE.findall(cls._runs_on_declaration(job_text))

    def _macos_labels(self):
        found = {}
        for key, text in _all_jobs().items():
            for label in self._labels_in(text):
                found.setdefault(label, []).append(key)
        return found

    def test_label_scan_sees_every_declaration_form(self):
        cases = {
            "scalar": ("    runs-on: macos-14\n    steps:\n", ["macos-14"]),
            "alias": ("    runs-on: macos-latest\n    steps:\n", ["macos-latest"]),
            "xcode image": ("    runs-on: xcode-27\n    steps:\n", ["xcode-27"]),
            "multiline list": ("    runs-on:\n      - macos-14\n    steps:\n", ["macos-14"]),
            "inline list": ("    runs-on: [macos-15, macos-26]\n    steps:\n", ["macos-15", "macos-26"]),
            "self-hosted triple": ("    runs-on: [self-hosted, macos, chromium-builder]\n", []),
            "comment only": ("    runs-on: [self-hosted, macos]  # was macos-14\n", []),
            "not runs-on": ("    runs-on: ubuntu-latest\n    steps:\n      - name: roamux-macos-universal2\n", []),
        }
        for name, (job, expected) in cases.items():
            with self.subTest(name):
                self.assertEqual(self._labels_in(job), expected)

    def test_no_retired_hosted_macos_label(self):
        labels = self._macos_labels()
        stale = {l: jobs for l, jobs in labels.items() if l in RETIRED_MACOS_LABELS}
        self.assertEqual(stale, {}, "retired hosted macOS image label(s) in runs-on")

    def test_every_hosted_macos_job_uses_the_pinned_label(self):
        labels = self._macos_labels()
        self.assertTrue(labels, "expected at least one hosted macOS job")
        self.assertEqual(sorted(labels), [HOSTED_MACOS_LABEL],
                         f"hosted macOS jobs must all use {HOSTED_MACOS_LABEL}: {labels}")


def _job_key_block(job_text, key):
    """The lines of one 4-space-indented mapping key inside a job (key line included), or None.
    Comment lines are skipped; the block ends at the first line indented 4 spaces or less."""
    lines = job_text.splitlines()
    for i, line in enumerate(lines):
        if line.rstrip() == f"    {key}:":
            block = [line]
            for cont in lines[i + 1:]:
                if not cont.strip() or cont.strip().startswith("#"):
                    continue
                if len(cont) - len(cont.lstrip()) <= 4:
                    break
                block.append(cont)
            return "\n".join(block)
    return None


def _job_has_key(job_text, key):
    """True when a job declares `key` at job level in ANY form — scalar (`    key: value`), inline
    mapping (`    key: { … }`) or block (`    key:` + indented lines). A commented-out line never
    counts. The hosted-job guard needs this breadth: a scalar `concurrency: <name>` serializes a
    job exactly as the block form does."""
    return re.search(rf"(?m)^    {re.escape(key)}:(?:\s|$)", job_text) is not None


def _job_scalar(job_text, key):
    """The value of a 4-space-indented scalar key (`    key: value`) inside a job, or None."""
    m = re.search(rf"^    {re.escape(key)}:[ \t]*([^#\n]+?)[ \t]*(?:#.*)?$", job_text, re.M)
    return m.group(1) if m else None


def _top_level_key_block(text, key):
    """Lines of a 0-space-indented top-level mapping key (e.g. `permissions:`), or None."""
    lines = text.splitlines()
    for i, line in enumerate(lines):
        if line.rstrip() == f"{key}:":
            block = [line]
            for cont in lines[i + 1:]:
                if not cont.strip() or cont.strip().startswith("#"):
                    continue
                if not cont[0].isspace():
                    break
                block.append(cont)
            return "\n".join(block)
    return None


def _release_job_block(job_id):
    return _job_block((WORKFLOWS / "release.yml").read_text(), job_id)


def _release_job_steps(job_id):
    """Job-scoped step blocks for one named job in release.yml (comment lines removed)."""
    block = _release_job_block(job_id)
    return _job_steps(block) if block is not None else []


def _release_steps():
    """All step blocks across release.yml (comment lines removed). Prefer _release_job_steps(job)
    for job-scoped invariants; kept for whole-file uniqueness checks."""
    return _job_steps((WORKFLOWS / "release.yml").read_text())


def _step_run_script(step_text):
    """The dedented body of a step's `run: |` block, or None when the step has none."""
    lines = step_text.splitlines()
    for i, line in enumerate(lines):
        if re.match(r"^\s*run:\s*\|\s*$", line):
            indent = len(line) - len(line.lstrip())
            body = []
            for cont in lines[i + 1:]:
                if cont.strip() and len(cont) - len(cont.lstrip()) <= indent:
                    break
                body.append(cont)
            nonblank = [l for l in body if l.strip()]
            if not nonblank:
                return None
            cut = min(len(l) - len(l.lstrip()) for l in nonblank)
            return "\n".join(l[cut:] if l.strip() else "" for l in body) + "\n"
    return None


class SharedBaseConcurrencyTest(unittest.TestCase):
    """Invariant 18 (roam-279 / H5): the three self-hosted jobs are mutually exclusive BY
    DECLARATION — one job-level concurrency group shared across all three workflows — and nothing
    else is serialized (a workflow-level group would queue every PR's hosted lint behind a
    50-minute tier-2 and expose it to the pending-queue rule)."""

    def test_enumeration_finds_the_known_selfhosted_jobs(self):
        # Non-vacuous: a broken parser must fail here, not pass the coverage tests by finding nothing.
        found = set(_selfhosted_jobs())
        for expected in KNOWN_SELFHOSTED_JOBS:
            self.assertIn(expected, found, f"parser missed {expected}; found {sorted(found)}")

    def test_every_selfhosted_job_joins_the_shared_base_group(self):
        for (wf, job), text in sorted(_selfhosted_jobs().items()):
            with self.subTest(f"{wf}:{job}"):
                block = _job_key_block(text, "concurrency")
                self.assertIsNotNone(block, f"{wf}:{job} declares no job-level concurrency — it "
                                            "mutates the shared base and must join the "
                                            f"{SHARED_BASE_GROUP} group (roam-279 / H5)")
                self.assertRegex(block, rf"(?m)^\s+group:\s*{re.escape(SHARED_BASE_GROUP)}\s*$",
                                 f"{wf}:{job} must use the shared group name")
                self.assertRegex(block, r"(?m)^\s+cancel-in-progress:\s*false\s*$",
                                 f"{wf}:{job}: a running build must never be killed by a newcomer")
                if SHARED_BASE_QUEUE is None:
                    self.assertNotRegex(block, r"(?m)^\s+queue:",
                                        f"{wf}:{job}: the fallback configuration declares no queue key")
                else:
                    self.assertRegex(block, rf"(?m)^\s+queue:\s*{re.escape(SHARED_BASE_QUEUE)}\s*$",
                                     f"{wf}:{job}: waiting jobs must queue (queue: {SHARED_BASE_QUEUE}) "
                                     "instead of cancelling the older pending job")

    def test_all_selfhosted_jobs_share_one_group(self):
        groups = set()
        for text in _selfhosted_jobs().values():
            block = _job_key_block(text, "concurrency") or ""
            m = re.search(r"(?m)^\s+group:\s*(\S+)\s*$", block)
            if m:
                groups.add(m.group(1))
        self.assertEqual(groups, {SHARED_BASE_GROUP},
                         "mutual exclusion needs ONE group name across all three workflows; "
                         f"got {sorted(groups)}")

    def test_no_workflow_level_concurrency(self):
        for wf in sorted(WORKFLOWS.glob("*.yml")):
            top = [l for l in wf.read_text().splitlines()
                   if l and not l[0].isspace() and not l.startswith("#")]
            self.assertFalse(any(l.split(":")[0] == "concurrency" for l in top),
                             f"{wf.name}: a workflow-level concurrency group would serialize the "
                             "hosted jobs too — declare it per self-hosted job")

    def test_hosted_jobs_are_not_serialized(self):
        selfhosted = set(_selfhosted_jobs())
        hosted = {k: t for k, t in _all_jobs().items() if k not in selfhosted}
        for expected in KNOWN_HOSTED_JOBS:  # non-vacuous
            self.assertIn(expected, hosted, f"parser missed hosted job {expected}")
        for (wf, job), text in sorted(hosted.items()):
            with self.subTest(f"{wf}:{job}"):
                # No hosted job touches the shared base, so none may join roamux-shared-base.
                code = "\n".join(l for l in text.splitlines() if not l.lstrip().startswith("#"))
                self.assertNotIn(SHARED_BASE_GROUP, code,
                                 f"{wf}:{job} is hosted and must never join {SHARED_BASE_GROUP}")
                if (wf, job) in RELEASE_PUBLISH_HOSTED_JOBS:
                    # roam-290 (P5-02): release publication must be serialized in its own
                    # dedicated group so overlapping cuts cannot race on draft cleanup or latest.
                    block = _job_key_block(text, "concurrency")
                    self.assertIsNotNone(block, f"{wf}:{job} must serialize publication via {RELEASE_PUBLISH_GROUP}")
                    self.assertRegex(block, rf"(?m)^\s+group:\s*{re.escape(RELEASE_PUBLISH_GROUP)}\s*$")
                    self.assertRegex(block, r"(?m)^\s+cancel-in-progress:\s*false\s*$")
                    self.assertRegex(block, rf"(?m)^\s+queue:\s*{re.escape(SHARED_BASE_QUEUE)}\s*$")
                else:
                    self.assertFalse(_job_has_key(text, "concurrency"),
                                     f"{wf}:{job} is hosted and touches no shared base or release publish — "
                                     "it must not be serialized (in any concurrency form)")

    def test_job_level_concurrency_is_detected_in_every_form(self):
        # Regression for the hosted guard (Step-8 review): a scalar or an inline mapping is a
        # valid declaration that serializes a hosted job exactly as the block form does, and the
        # block-only parser let both through.
        for label, snippet in (
            ("scalar", "    runs-on: macos-14\n    concurrency: roamux-shared-base\n    steps:\n"),
            ("inline", "    runs-on: macos-14\n    concurrency: { group: roamux-shared-base, "
                       "cancel-in-progress: false }\n    steps:\n"),
            ("block", "    runs-on: macos-14\n    concurrency:\n      group: roamux-shared-base\n"
                      "    steps:\n"),
        ):
            with self.subTest(label):
                self.assertTrue(_job_has_key(snippet, "concurrency"), f"{label} form not detected")
        for label, snippet in (
            ("comment", "    runs-on: macos-14\n    # concurrency: roamux-shared-base\n    steps:\n"),
            ("nested", "    runs-on: macos-14\n    with:\n      concurrency: 3\n    steps:\n"),
            ("prefix", "    concurrency-note: x\n    steps:\n"),
        ):
            with self.subTest(label):
                self.assertFalse(_job_has_key(snippet, "concurrency"), f"{label} must not count")


class ReleaseOverlayRestoreTest(unittest.TestCase):
    """Invariant 19 (roam-279 / H6), structural: release re-points the shared base's overlay
    symlink at its own checkout; it must validate the canonical restore target up front and
    restore it in a FINAL always() step, whatever happened in between."""

    def test_machine_env_validates_and_exports_canonical_overlay(self):
        # Scoped to the self-hosted `build` job's machine-env step EXECUTABLE script.
        steps = _release_job_steps(RELEASE_BUILD_JOB)
        env_i = next((i for i, st in enumerate(steps)
                      if 'env_file="${HOME}/roamux-runner/.env"' in st), None)
        self.assertIsNotNone(env_i, "release.yml build job has no machine-env step (roam-108)?")
        script = _step_run_script(steps[env_i])
        self.assertIsNotNone(script, "the machine-env step must carry an inline `run: |` script")
        guards = (r'-z "\$\{ROAMUX_CANONICAL_OVERLAY:-\}"',
                  r'! -d "\$\{ROAMUX_CANONICAL_OVERLAY\}"')
        for guard in guards:
            m = re.search(rf"(?ms)^if \[ {guard} \]; then\n(.*?)^fi$", script)
            self.assertIsNotNone(m, f"machine-env step lacks the executable guard `if [ {guard} ]` "
                                    "(tier2_job.sh:36 already requires the variable)")
            body = m.group(1)
            self.assertIn("::error::", body, "the guard must fail loudly")
            self.assertIn("ROAMUX_CANONICAL_OVERLAY", body, "the error must name the variable")
            self.assertRegex(body, r"\bexit 1\b", "the guard must exit non-zero")
        self.assertRegex(script,
                         r'(?m)^echo "CANONICAL_OVERLAY=\$\{ROAMUX_CANONICAL_OVERLAY\}" >> "\$GITHUB_ENV"$',
                         "the validated restore target must be exported via GITHUB_ENV as an "
                         "executable statement — the final step reads CANONICAL_OVERLAY from it")
        export_at = script.find('echo "CANONICAL_OVERLAY=')
        for guard in guards:
            self.assertLess(script.find(guard.replace("\\", "")), export_at,
                            "both guards must run BEFORE the export")
        flip_i = next((i for i, st in enumerate(steps) if 'ln -sfn "$(pwd)/roamux"' in st), None)
        self.assertIsNotNone(flip_i, "release.yml build job no longer flips the overlay symlink?")
        self.assertLess(env_i, flip_i, "the restore target must be validated BEFORE the flip")

    def test_final_step_always_restores_the_canonical_overlay(self):
        steps = _release_job_steps(RELEASE_BUILD_JOB)
        self.assertTrue(steps, "release.yml build job has no steps?")
        flip = next((i for i, st in enumerate(steps) if 'ln -sfn "$(pwd)/roamux"' in st), None)
        self.assertIsNotNone(flip, "release.yml build job no longer flips the overlay symlink?")
        last = steps[-1]
        self.assertRegex(last, r"(?m)^\s*if:\s*always\(\)\s*$",
                         "the LAST step of build must be the always() restore — "
                         f"got: {last.splitlines()[0].strip()}")
        script = _step_run_script(last)
        self.assertIsNotNone(script, "the restore step must carry an inline `run: |` script")
        ln = 'ln -sfn "${CANONICAL_OVERLAY}"'
        self.assertEqual(script.count(ln), 1, "exactly one restore link, after both guards")
        self.assertIn("${CHROMIUM_SRC}/roamux", script,
                      "the restore must target the base's overlay path")
        at = script.find(ln)
        self.assertIn("-L", script[:at], "test for a symlink BEFORE linking — ln -sfn into a real "
                                        "directory creates <dir>/roamux and reports success (M9)")
        self.assertIn("readlink", script[at:], "verify the restore with readlink AFTER linking")
        self.assertLess(flip, len(steps) - 1, "the flip must precede the restore")


class ReleaseOverlayRestoreBehaviourTest(unittest.TestCase):
    """Invariant 19, EXECUTED: the restore script is extracted from release.yml (never a copy,
    so the test cannot drift from the workflow) and run under /bin/bash — macOS ships 3.2 and the
    hosted `lint` job runs these tests — against temp-dir fixtures, one per exit path of the
    step's contract: P1 unresolved env → notice, exit 0, nothing touched; P2 a real directory at
    the link path → error, exit 1, nothing created inside it; P3 restore → exit 0 and readlink
    equality. Same fixture style as test_tier2_job.py's power-gate tests."""

    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-restore-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        self.src = self.tmp / "chromium" / "src"
        self.src.mkdir(parents=True)
        self.canonical = self.tmp / "codes" / "roamux" / "roamux"
        self.canonical.mkdir(parents=True)
        steps = _release_job_steps(RELEASE_BUILD_JOB)
        self.script = _step_run_script(steps[-1]) if steps else None

    def _run(self, **env):
        self.assertIsNotNone(self.script,
                             "release.yml has no final `run: |` restore step to execute")
        e = {"PATH": "/usr/bin:/bin", "HOME": str(self.tmp)}
        e.update(env)
        return subprocess.run(["/bin/bash", "-c", self.script], capture_output=True, text=True,
                              env=e, cwd=str(self.tmp), timeout=30)

    def test_unresolved_env_is_a_notice_and_a_noop(self):
        for label, env in (("both unset", {}),
                           ("both empty", {"CHROMIUM_SRC": "", "CANONICAL_OVERLAY": ""}),
                           ("target unset", {"CHROMIUM_SRC": str(self.src)})):
            with self.subTest(label):
                r = self._run(**env)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertIn("::notice::", r.stdout + r.stderr)
                link = self.src / "roamux"
                self.assertFalse(link.exists() or link.is_symlink(),
                                 "nothing may be linked when the env step never resolved")

    def test_real_directory_is_refused_without_linking(self):
        real = self.src / "roamux"
        real.mkdir()
        (real / "marker").write_text("keep me\n")
        r = self._run(CHROMIUM_SRC=str(self.src), CANONICAL_OVERLAY=str(self.canonical))
        self.assertNotEqual(r.returncode, 0, "a real directory at the link path must fail the step")
        self.assertIn("::error::", r.stdout + r.stderr)
        self.assertTrue(real.is_dir() and not real.is_symlink(), "the directory must be left alone")
        self.assertFalse((real / "roamux").exists(),
                         "ln -sfn into a real directory would create roamux/roamux")
        self.assertTrue((real / "marker").exists())

    def test_stale_symlink_is_repointed_and_verified(self):
        stale = self.tmp / "_work" / "roamux" / "roamux"
        stale.mkdir(parents=True)
        link = self.src / "roamux"
        link.symlink_to(stale)
        r = self._run(CHROMIUM_SRC=str(self.src), CANONICAL_OVERLAY=str(self.canonical))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue(link.is_symlink())
        self.assertEqual(os.readlink(link), str(self.canonical))
        self.assertIn(str(self.canonical), r.stdout, "the restored target must be logged")
        # A dangling link (the previous job's workspace was reclaimed) is the same case.
        shutil.rmtree(stale)
        link.unlink()
        link.symlink_to(stale)
        r = self._run(CHROMIUM_SRC=str(self.src), CANONICAL_OVERLAY=str(self.canonical))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(os.readlink(link), str(self.canonical))
        # No link at all (a fresh base): created, not skipped.
        link.unlink()
        r = self._run(CHROMIUM_SRC=str(self.src), CANONICAL_OVERLAY=str(self.canonical))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(os.readlink(link), str(self.canonical))


class ReleaseMachineEnvBehaviourTest(unittest.TestCase):
    """Invariant 19, EXECUTED for the machine-env half: the step's script (extracted from
    release.yml) must refuse a .env without ROAMUX_CANONICAL_OVERLAY, refuse a non-directory,
    and export CANONICAL_OVERLAY next to CHROMIUM_SRC when valid — otherwise the restore step
    would find nothing to restore to and skip via P1 after the flip (Step-8 review)."""

    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-machine-env-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        steps = _release_job_steps(RELEASE_BUILD_JOB)
        env_step = next((st for st in steps if 'env_file="${HOME}/roamux-runner/.env"' in st), None)
        self.script = _step_run_script(env_step) if env_step else None
        self.home = self.tmp / "home"
        (self.home / "roamux-runner").mkdir(parents=True)
        self.src = self.tmp / "chromium" / "src"
        self.src.mkdir(parents=True)
        self.depot = self.tmp / "depot_tools"
        self.depot.mkdir()
        self.canonical = self.tmp / "codes" / "roamux" / "roamux"
        self.canonical.mkdir(parents=True)
        self.github_env = self.tmp / "github_env"
        self.github_path = self.tmp / "github_path"

    def _base_env(self):
        return [f"ROAMUX_CHROMIUM_SRC={self.src}", f"ROAMUX_DEPOT_TOOLS={self.depot}"]

    def _run(self, env_lines):
        self.assertIsNotNone(self.script,
                             "release.yml has no machine-env `run: |` step to execute")
        (self.home / "roamux-runner" / ".env").write_text("".join(l + "\n" for l in env_lines))
        self.github_env.write_text("")
        self.github_path.write_text("")
        e = {"PATH": "/usr/bin:/bin", "HOME": str(self.home),
             "GITHUB_ENV": str(self.github_env), "GITHUB_PATH": str(self.github_path)}
        return subprocess.run(["/bin/bash", "-c", self.script], capture_output=True, text=True,
                              env=e, cwd=str(self.tmp), timeout=30)

    def test_missing_canonical_overlay_fails_loudly_before_export(self):
        r = self._run(self._base_env())
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        out = r.stdout + r.stderr
        self.assertIn("::error::", out)
        self.assertIn("ROAMUX_CANONICAL_OVERLAY", out)
        self.assertNotIn("CANONICAL_OVERLAY=", self.github_env.read_text(),
                         "nothing may be exported when the .env contract is unsatisfied")

    def test_non_directory_canonical_overlay_fails_loudly(self):
        r = self._run(self._base_env() + [f"ROAMUX_CANONICAL_OVERLAY={self.tmp}/does-not-exist"])
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        out = r.stdout + r.stderr
        self.assertIn("::error::", out)
        self.assertIn("ROAMUX_CANONICAL_OVERLAY", out)
        self.assertNotIn("CANONICAL_OVERLAY=", self.github_env.read_text())

    def test_valid_env_exports_canonical_overlay_and_chromium_src(self):
        r = self._run(self._base_env() + [f"ROAMUX_CANONICAL_OVERLAY={self.canonical}"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        exported = self.github_env.read_text()
        self.assertIn(f"CANONICAL_OVERLAY={self.canonical}\n", exported,
                      "the restore step reads CANONICAL_OVERLAY from GITHUB_ENV")
        self.assertIn(f"CHROMIUM_SRC={self.src}\n", exported)
        self.assertIn(str(self.depot), self.github_path.read_text())

    # --- roam-286 (grill C1 step 4): the .env file is DATA. It used to be sourced (`set -a; . file`),
    # i.e. executed as shell inside the secrets-bearing job. The parser accepts only KEY=value lines
    # from a safe charset, blank lines and # comments; exports only the three contract keys.
    def _valid(self):
        return self._base_env() + [f"ROAMUX_CANONICAL_OVERLAY={self.canonical}"]

    def _assert_refused(self, r, lineno):
        out = r.stdout + r.stderr
        self.assertNotEqual(r.returncode, 0, out)
        self.assertIn("::error::", out)
        self.assertIn(f".env:{lineno}:", out, "the refusal must name the offending line")
        self.assertNotIn("CHROMIUM_SRC=", self.github_env.read_text(),
                         "nothing may be exported when the .env file is refused")

    def test_command_line_in_env_is_refused_and_never_executed(self):
        marker = self.home / "pwned"
        r = self._run(self._valid() + [f"touch {marker}"])
        self._assert_refused(r, 4)
        self.assertFalse(marker.exists(), "the .env line was EXECUTED — the file is still sourced")

    def test_command_substitution_value_is_refused_and_never_executed(self):
        marker = self.home / "pwned-subst"
        r = self._run(self._base_env() + [f"ROAMUX_CANONICAL_OVERLAY=$(touch {marker}; echo {self.canonical})"])
        self._assert_refused(r, 3)
        self.assertFalse(marker.exists(), "the value was EXPANDED — the file is still sourced")

    def test_quoted_value_is_refused(self):
        r = self._run(self._base_env() + [f'ROAMUX_CANONICAL_OVERLAY="{self.canonical}"'])
        self._assert_refused(r, 3)

    def test_export_prefix_is_refused(self):
        r = self._run(self._base_env() + [f"export ROAMUX_CANONICAL_OVERLAY={self.canonical}"])
        self._assert_refused(r, 3)

    def test_crlf_line_is_refused(self):
        r = self._run(self._base_env() + [f"ROAMUX_CANONICAL_OVERLAY={self.canonical}\r"])
        self._assert_refused(r, 3)

    def test_comments_blank_lines_and_extra_keys_are_tolerated_but_not_exported(self):
        # The live builder file carries unrelated variables (the actions-runner reads the same file
        # as its own env file); they must neither fail the job nor reach GITHUB_ENV.
        r = self._run(["# machine env (runbook)", ""] + self._base_env()
                      + ["LANG=en_US.UTF-8", "JAVA_HOME=/opt/java/current",
                         f"ROAMUX_CANONICAL_OVERLAY={self.canonical}"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        exported = self.github_env.read_text()
        self.assertIn(f"CANONICAL_OVERLAY={self.canonical}\n", exported)
        self.assertIn(f"CHROMIUM_SRC={self.src}\n", exported)
        self.assertNotIn("LANG", exported)
        self.assertNotIn("JAVA_HOME", exported)


class SelfHostedTimeoutTest(unittest.TestCase):
    """Invariant 20 (roam-279 / M9): every self-hosted job declares timeout-minutes above
    GitHub's silent 6h default. Generalizes invariant 7 (release only) to the two tier-2 jobs,
    whose cold rebuild was service-cancelled at exactly 6h00m with no failing step of its own."""

    def test_every_selfhosted_job_declares_timeout(self):
        jobs = _selfhosted_jobs()
        for expected in KNOWN_SELFHOSTED_JOBS:  # non-vacuous
            self.assertIn(expected, set(jobs), f"parser missed {expected}")
        for (wf, job), text in sorted(jobs.items()):
            with self.subTest(f"{wf}:{job}"):
                value = _job_scalar(text, "timeout-minutes")
                self.assertIsNotNone(value, f"{wf}:{job} relies on GitHub's silent 6h default "
                                            "(nightly run 29827734729 died at exactly 6h00m)")
                self.assertRegex(value, r"^\d+$",
                                 f"{wf}:{job}: timeout-minutes must be a literal integer")
                self.assertGreaterEqual(int(value), SELFHOSTED_TIMEOUT_FLOOR,
                                        f"{wf}:{job}: the bound must exceed the 6h default it replaces")


# ---------------------------------------------------------------------------------------------
# roam-281 (grill H7): the kill switch must be RED, not a skip.


def _job_steps(job_text):
    """A job's step blocks (comment lines dropped), split at EVERY step-sequence entry at the
    steps indentation (`      - <key>:`) — named or not. A splitter that only recognized
    `- name:`/`- uses:` would let an unnamed `- run:`/`- id:` step slip in ahead of the guard
    and still report the guard as first (Step-8 review of roam-281)."""
    steps, cur = [], None
    for line in job_text.splitlines():
        if line.strip().startswith("#"):
            continue
        if re.match(r"^      - [A-Za-z_-]+:", line):
            if cur is not None:
                steps.append("\n".join(cur))
            cur = [line]
        elif cur is not None:
            cur.append(line)
    if cur is not None:
        steps.append("\n".join(cur))
    return steps


class KillSwitchIsRedTest(unittest.TestCase):
    """Invariant 21 (roam-281 / H7). Branch protection on main requires `targeted-suite-selfhosted`;
    GitHub treats a required check in `skipped` status as satisfied. So gating that job on the
    capability variable made an empty variable a vacuous pass. The job must instead run for every
    same-repo event, pick a hosted runner when the variable is empty, and fail red in its first step
    there; the announce job says so; nightly (not a required check) keeps its arm on purpose."""

    JOB = "targeted-suite-selfhosted"

    def _job(self):
        text = _read("ci.yml")
        self.assertIsNotNone(text, "ci.yml missing")
        block = _job_block(text, self.JOB)
        self.assertIsNotNone(block, f"ci.yml has no {self.JOB} job")
        return block

    def test_required_job_is_not_skippable_by_the_switch(self):
        block = self._job()
        if_line = next((l for l in block.splitlines() if l.strip().startswith("if:")), None)
        self.assertIsNotNone(if_line, "the job must keep an explicit trust predicate")
        self.assertNotIn(CAPABILITY_VAR, if_line,
                         "an if:-skipped required check is a vacuous pass — the switch must not gate it")
        self.assertIn("github.event.pull_request.head.repo.fork == false", if_line,
                      "forks must stay excluded by the trust predicate (R15)")
        self.assertIn("github.event_name == 'push' && github.ref == 'refs/heads/main'", if_line)

    def test_runner_falls_back_to_hosted_when_switch_is_empty(self):
        block = self._job()
        runs_on = next((l for l in block.splitlines() if l.strip().startswith("runs-on:")), "")
        self.assertIn(SELFHOSTED_RUNS_ON_EXPR, runs_on,
                      "runs-on must pick the fixed triple when the switch is non-empty and a hosted "
                      "runner when it is empty")
        self.assertIn("self-hosted", runs_on, "the enumeration helpers key on this substring")

    @staticmethod
    def _binds_cap(step_text):
        """The step reads the switch through an env binding, not merely by naming it in text."""
        return re.search(r"^\s+CAP:\s*\$\{\{\s*vars\.ROAMUX_CI_CHROMIUM_RUNNER\s*\}\}\s*$",
                         step_text, re.M) is not None

    def test_first_step_fails_red_when_switch_is_empty(self):
        steps = _job_steps(self._job())
        self.assertGreaterEqual(len(steps), 3, f"expected kill-switch, checkout, tier-2 steps; got {steps}")
        first, rest = steps[0], "\n".join(steps[1:])
        self.assertIn(CAPABILITY_VAR, first, "the FIRST step must read the switch")
        self.assertTrue(self._binds_cap(first),
                        "the first step must BIND CAP to vars.ROAMUX_CI_CHROMIUM_RUNNER — a message that "
                        "merely names the variable would let a missing binding fail every provisioned job")
        self.assertIn("exit 1", first, "the first step must fail when the switch is empty")
        self.assertIn("::error::", first, "the failure must be loud")
        self.assertNotIn("actions/checkout", first)
        self.assertNotIn("tier2_job.sh", first)
        self.assertIn("actions/checkout", rest, "checkout must come AFTER the kill-switch step")
        self.assertIn("tier2_job.sh", rest, "the tier-2 script must come AFTER the kill-switch step")

    def test_job_steps_sees_unnamed_steps_and_the_cap_binding_is_required(self):
        # Regressions for the Step-8 review: (a) an unnamed `- run:` step ahead of the guard must
        # not be invisible to the splitter; (b) a guard without the env binding must not count.
        guard = ("      - name: Kill switch — tier-2 capability must be provisioned\n"
                 "        env:\n          CAP: ${{ vars.ROAMUX_CI_CHROMIUM_RUNNER }}\n"
                 "        run: |\n          [ -n \"$CAP\" ] || exit 1\n")
        job = ("    runs-on: macos-14\n    steps:\n"
               "      - run: echo sneaky\n" + guard +
               "      - uses: actions/checkout@v4\n"
               "      - name: tier-2\n        run: bash roamux/build/ci/tier2_job.sh\n")
        steps = _job_steps(job)
        self.assertEqual(len(steps), 4, steps)
        self.assertTrue(steps[0].lstrip().startswith("- run: echo sneaky"),
                        "an unnamed step must be split out as its own step")
        self.assertFalse(self._binds_cap(steps[0]))
        self.assertTrue(self._binds_cap(steps[1]))
        unbound = guard.replace("          CAP: ${{ vars.ROAMUX_CI_CHROMIUM_RUNNER }}\n", "")
        self.assertFalse(self._binds_cap(unbound),
                         "a guard that only names ROAMUX_CI_CHROMIUM_RUNNER in text must not count as bound")

    def test_kill_switch_step_script_exits_1_when_empty(self):
        # BEHAVIOURAL: the first step's script, extracted from ci.yml (never a copy), run the way
        # GitHub runs a `run:` step (bash -e) with the switch empty and then set.
        first = _job_steps(self._job())[0]
        script = _step_run_script(first)
        self.assertIsNotNone(script, "the kill-switch step must carry an inline `run: |` script")
        tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-killswitch-"))
        self.addCleanup(shutil.rmtree, tmp, ignore_errors=True)
        summary = tmp / "summary"

        def run(cap):
            summary.write_text("")
            e = {"PATH": "/usr/bin:/bin", "CAP": cap, "GITHUB_STEP_SUMMARY": str(summary)}
            return subprocess.run(["/bin/bash", "-e", "-c", script], capture_output=True,
                                  text=True, env=e, timeout=30)

        r = run("")
        out = r.stdout + r.stderr
        self.assertEqual(r.returncode, 1, out)
        self.assertIn("::error::", out)
        self.assertIn(CAPABILITY_VAR, out, "the error must name the variable")
        self.assertIn(CAPABILITY_VAR, summary.read_text(), "the summary must say why the check is red")
        r = run("roamux-builder-1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_announce_names_the_red_consequence(self):
        text = _read("ci.yml")
        block = _job_block(text, "targeted-suite")
        self.assertIsNotNone(block, "ci.yml has no announce job")
        code = "\n".join(l for l in block.splitlines() if not l.strip().startswith("#"))
        self.assertNotIn("SKIPPED: no capable", code,
                         "the announce job must no longer describe the off state as a skip")
        self.assertIn("RED", code, "the announce job must say the required check goes red")
        self.assertIn(CAPABILITY_VAR, code)
        self.assertNotIn("exit 1", code, "the announce job stays informational (never fails)")

    def test_nightly_keeps_its_capability_arm(self):
        # Deliberate asymmetry, pinned so it is not "fixed" by accident: nightly-selfhosted is not a
        # required check, and its schedule/dispatch arms are a different contract.
        text = _read("nightly.yml")
        self.assertIsNotNone(text, "nightly.yml missing")
        block = _job_block(text, "nightly-selfhosted")
        self.assertIsNotNone(block)
        if_line = next((l for l in block.splitlines() if l.strip().startswith("if:")), "")
        self.assertIn(CAPABILITY_VAR, if_line, "nightly keeps the capability arm (not a required check)")


# ---------------------------------------------------------------------------------------------
# roam-283 (grill H17): the tier-2 flake signal and artifacts. Every job that invokes
# tier2_job.sh must (1) publish ONE artifact directory (resolved from RUNNER_TEMP in a step, since
# the runner context is not available in job-level env) between checkout and the script step,
# (2) give the script step `id: tier2`, and (3) run the flake report and the artifact upload
# AFTER it, each guarded by exactly `always() && steps.tier2.outcome != 'skipped'` so the hosted
# kill-switch path (first step red, checkout skipped) runs nothing after the kill switch. Order is
# asserted, not position: unrelated later steps stay allowed.
TIER2_GUARD = "always() && steps.tier2.outcome != 'skipped'"
TIER2_SCRIPT_INVOCATION = "bash roamux/build/ci/tier2_job.sh"
TIER2_REPORT_RUN = ('python3 roamux/build/ci/flake_report.py --artifacts "$ROAMUX_CI_ARTIFACTS" '
                    '--ledger roamux/build/ci/known_flakes.txt --summary "$GITHUB_STEP_SUMMARY"')
TIER2_PUBLISH_SCRIPT = ['d="${RUNNER_TEMP}/tier2-artifacts"', 'mkdir -p "$d"',
                        'echo "ROAMUX_CI_ARTIFACTS=$d" >> "$GITHUB_ENV"']
TIER2_UPLOAD_WITH = {"name": "tier2-artifacts", "path": "${{ env.ROAMUX_CI_ARTIFACTS }}",
                     "if-no-files-found": "warn", "retention-days": "14"}


def _tier2_jobs():
    return {k: t for k, t in _all_jobs().items() if TIER2_SCRIPT_INVOCATION in t}


def _step_scalar(step_text, key):
    """The exact value of a step-level `key: value` line (8-space indent, or the `- key:` head)."""
    m = re.search(rf"^(?:        |      - ){re.escape(key)}:[ \t]*(.*?)[ \t]*$", step_text, re.M)
    return m.group(1) if m else None


def _step_with(step_text):
    """{key: exact value} of the step's `with:` entries (10-space indent)."""
    return {m.group(1): m.group(2) for m in re.finditer(r"^          ([A-Za-z-]+):[ \t]*(.*?)[ \t]*$", step_text, re.M)}


def tier2_artifact_problems(steps):
    """The roam-283 contract, evaluated on a job's step list with EXACT field comparisons. One
    validator for the real workflows and the synthetic regressions, so a weaker check cannot hide
    behind a stronger-looking test. Returns a list of problems (empty = compliant)."""
    problems = []

    def one(needle, label):
        hits = [i for i, s in enumerate(steps) if needle in s]
        if len(hits) != 1:
            problems.append(f"{label}: expected exactly one step containing {needle!r}, found {len(hits)}")
            return None
        return hits[0]

    checkout = one("actions/checkout@", "checkout")
    publish = one("ROAMUX_CI_ARTIFACTS=", "publish")
    tier2 = one(TIER2_SCRIPT_INVOCATION, "tier2")
    report = one("flake_report.py", "report")
    upload = one("actions/upload-artifact@", "upload")
    if None in (checkout, publish, tier2, report, upload):
        return problems
    if not (checkout < publish < tier2 < report < upload):
        problems.append(f"order: checkout({checkout}) < publish({publish}) < tier2({tier2}) < report({report}) < upload({upload}) violated")
    script = _step_run_script(steps[publish]) or ""
    if [l.strip() for l in script.splitlines() if l.strip()] != TIER2_PUBLISH_SCRIPT:
        problems.append(f"publish step script differs from the contract: {script!r}")
    if _step_scalar(steps[tier2], "id") != "tier2":
        problems.append("script step lacks `id: tier2`")
    if _step_scalar(steps[tier2], "run") != TIER2_SCRIPT_INVOCATION:
        problems.append(f"script step run differs: {_step_scalar(steps[tier2], 'run')!r}")
    for label, i in (("report", report), ("upload", upload)):
        if _step_scalar(steps[i], "if") != TIER2_GUARD:
            problems.append(f"{label} step guard differs: {_step_scalar(steps[i], 'if')!r}")
    if _step_scalar(steps[report], "run") != TIER2_REPORT_RUN:
        problems.append(f"report step run differs: {_step_scalar(steps[report], 'run')!r}")
    if _step_scalar(steps[upload], "uses") != "actions/upload-artifact@v4":
        problems.append(f"upload step uses differs: {_step_scalar(steps[upload], 'uses')!r}")
    if _step_with(steps[upload]) != TIER2_UPLOAD_WITH:
        problems.append(f"upload step with-block differs: {_step_with(steps[upload])!r}")
    return problems


class Tier2ArtifactsTest(unittest.TestCase):
    def test_the_known_jobs_invoke_the_script(self):
        self.assertEqual({("ci.yml", "targeted-suite-selfhosted"), ("nightly.yml", "nightly-selfhosted")},
                         set(_tier2_jobs()))

    def test_every_script_invoking_job_meets_the_artifact_contract(self):
        for key, text in _tier2_jobs().items():
            with self.subTest(job=key):
                self.assertEqual([], tier2_artifact_problems(_job_steps(text)))

    GOOD = ("      - uses: actions/checkout@v4\n"
            "      - name: Tier-2 artifact directory\n        run: |\n"
            "          d=\"${RUNNER_TEMP}/tier2-artifacts\"\n          mkdir -p \"$d\"\n"
            "          echo \"ROAMUX_CI_ARTIFACTS=$d\" >> \"$GITHUB_ENV\"\n"
            "      - name: Warm-base incremental build + Roamux suites\n        id: tier2\n        run: bash roamux/build/ci/tier2_job.sh\n"
            f"      - name: Flake report\n        if: {TIER2_GUARD}\n        run: {TIER2_REPORT_RUN}\n"
            f"      - name: Upload tier-2 artifacts\n        if: {TIER2_GUARD}\n        uses: actions/upload-artifact@v4\n"
            "        with:\n          name: tier2-artifacts\n          path: ${{ env.ROAMUX_CI_ARTIFACTS }}\n"
            "          if-no-files-found: warn\n          retention-days: 14\n"
            "      - name: Something later\n        run: echo fine\n")

    def test_synthetic_good_shape_passes_and_later_steps_are_allowed(self):
        self.assertEqual([], tier2_artifact_problems(_job_steps(self.GOOD)))

    def _reject(self, text, needle):
        problems = tier2_artifact_problems(_job_steps(text))
        self.assertTrue(any(needle in p for p in problems), problems)

    def test_synthetic_mutations_are_rejected(self):
        g = self.GOOD
        self._reject(g.replace(f"if: {TIER2_GUARD}\n        run:", "if: always()\n        run:"), "report step guard")
        self._reject(g.replace(f"if: {TIER2_GUARD}", f"if: {TIER2_GUARD} || true"), "guard differs")
        self._reject(g.replace(f"run: {TIER2_REPORT_RUN}", f"run: echo {TIER2_REPORT_RUN}"), "report step run")
        self._reject(g.replace('d="${RUNNER_TEMP}/tier2-artifacts"', 'd="/wrong-path"'), "publish step script")
        self._reject(g.replace("path: ${{ env.ROAMUX_CI_ARTIFACTS }}", "path: /tmp/x"), "with-block")
        self._reject(g.replace("retention-days: 14", "retention-days: 90"), "with-block")
        self._reject(g.replace("        id: tier2\n", ""), "id: tier2")
        steps = _job_steps(g); steps[3], steps[4] = steps[4], steps[3]
        self.assertTrue(any("order" in p for p in tier2_artifact_problems(steps)))
        steps = _job_steps(g); steps[1], steps[2] = steps[2], steps[1]
        self.assertTrue(any("order" in p for p in tier2_artifact_problems(steps)))



# ---------------------------------------------------------------------------------------------
# roam-285 (grill H4 / M2): a published version is immutable, and `latest` follows version order.
#  - A gate step right after the tag==VERSION check refuses the job when a release for the tag is
#    already PUBLISHED (the by-tag endpoint returns published releases only) or the tag push was
#    forced; every lookup failure other than an authoritative 404 body fails closed.
#  - The publish step derives make_latest from release_version.py --at-least against the current
#    latest published non-prerelease release (404 → true); every error path issues no PATCH.
# The invariants are pinned structurally AND by executing the extracted step scripts against a
# fake `gh` (the ReleaseOverlayRestoreBehaviourTest pattern).
RECUT_GATE_NAME = "same-version re-cut"
PUBLISH_STEP_NAME = "Publish (only after staging validation)"
REPO_ROOT = WORKFLOWS.parents[1]


def _release_step_index(steps, needle):
    hits = [i for i, s in enumerate(steps) if needle in s]
    return hits[0] if len(hits) == 1 else None


class ReleaseRecutGateStructureTest(unittest.TestCase):
    def test_release_refuses_same_version_recut_before_sparkle_in_both_jobs(self):
        # roam-285 + roam-290: build runs the gate before Sparkle/hours-long compile (fast fail),
        # and sign-and-publish repeats it after approval wait (inside roamux-release-publish)
        # before signing/drafting.
        for job_id in (RELEASE_BUILD_JOB, RELEASE_SIGN_JOB):
            with self.subTest(job=job_id):
                steps = _release_job_steps(job_id)
                gate = _release_step_index(steps, RECUT_GATE_NAME)
                self.assertIsNotNone(gate, f"release.yml:{job_id} has no step named with {RECUT_GATE_NAME!r}")
                check = _release_step_index(steps, "--check-tag")
                sparkle = _release_step_index(steps, "fetch_sparkle.py")
                self.assertIsNotNone(check); self.assertIsNotNone(sparkle)
                self.assertLess(check, gate, f"{job_id}: the gate must follow the tag==VERSION check")
                self.assertLess(gate, sparkle, f"{job_id}: the gate must precede Sparkle vendoring")
                step = steps[gate]
                self.assertIn("GH_TOKEN: ${{ github.token }}", step)
                self.assertIn("TAG: ${{ github.ref_name }}", step)
                self.assertRegex(step, r"EVENT_FORCED: \$\{\{ .*github\.event\.forced.*\}\}")
                script = _step_run_script(step) or ""
                self.assertIn('releases/tags/${TAG}', script)
                self.assertIn('"404"', script, "absence must be decided by the error body's status field")

    def test_release_publish_make_latest_is_conditional(self):
        text = _read("release.yml")
        self.assertNotIn("make_latest=true", text, "no unconditional latest anywhere in release.yml")
        steps = _release_job_steps(RELEASE_SIGN_JOB)
        publish = _release_step_index(steps, PUBLISH_STEP_NAME)
        self.assertIsNotNone(publish)
        script = _step_run_script(steps[publish]) or ""
        for needle in ('make_latest="$ml"', "releases/latest",
                       'release_version.py --tag "${TAG}" --at-least', '"404"'):
            self.assertIn(needle, script, needle)


FAKE_GH = r"""#!/bin/bash
# Fake `gh` for the roam-285 behavioural tests. Driven by FAKE_GH_SCENARIO; every argv is appended
# NUL-delimited to FAKE_GH_LOG; the call shape is validated; unexpected calls exit 99.
printf '%s\0' "$@" >> "${FAKE_GH_LOG:?}"; printf '\n' >> "${FAKE_GH_LOG}"
[ "$1" = "api" ] || exit 99
# Exact call shapes only. A GET is `api <path>` and NOTHING else — any extra token (a --method or
# -X override, a field, --jq) is an unexpected call (exit 99), so a script that quietly changes the
# HTTP verb cannot be answered with the GET fixture. A PATCH is exactly
# `api -X PATCH repos/<repo>/releases/<id> -F draft=false -F prerelease=false -f make_latest=<v> --jq .html_url`.
if [ "$2" = "-X" ] && [ "$3" = "PATCH" ]; then
  [ $# -eq 12 ] || exit 99
  case "$4" in repos/*/releases/[0-9]*) ;; *) exit 99 ;; esac
  case "${10}" in make_latest=true|make_latest=false) ;; *) exit 99 ;; esac
  [ "$5" = "-F" ] && [ "$6" = "draft=false" ] && [ "$7" = "-F" ] && [ "$8" = "prerelease=false" ] \
    && [ "$9" = "-f" ] && [ "${11}" = "--jq" ] && [ "${12}" = ".html_url" ] || exit 99
  printf '{"html_url":"https://example.invalid/r"}\n'; exit 0
fi
[ $# -eq 2 ] || exit 99
case "$2" in
  repos/*/releases/tags/*|repos/*/releases/latest) ;;
  *) exit 99 ;;
esac
[ -z "${FAKE_GH_EXPECT_PATH:-}" ] || [ "$2" = "$FAKE_GH_EXPECT_PATH" ] || exit 99
err404='{"message":"Not Found","documentation_url":"https://docs.github.com/rest","status":"404"}'
case "${FAKE_GH_SCENARIO:?}" in
  published)      printf '{"id": 364984526, "draft": false, "prerelease": false, "tag_name": "v0.0.1-alpha.9"}\n'; exit 0 ;;
  published_bool_id) printf '{"id": true, "draft": false}\n'; exit 0 ;;
  noisy_published) echo "warning: gh: a stderr diagnostic on success" >&2; printf '{"id": 364984526, "draft": false, "tag_name": "v0.0.1-alpha.9"}\n'; exit 0 ;;
  older_latest)   printf '{"id": 1, "draft": false, "prerelease": false, "tag_name": "v0.0.1-alpha.8"}\n'; exit 0 ;;
  noisy_older_latest) echo "warning: gh: a stderr diagnostic on success" >&2; printf '{"id": 1, "tag_name": "v0.0.1-alpha.8"}\n'; exit 0 ;;
  newer_latest)   printf '{"id": 2, "draft": false, "prerelease": false, "tag_name": "v0.0.1-alpha.10"}\n'; exit 0 ;;
  unparseable_latest) printf '{"id": 3, "tag_name": "v9.9.9-gamma.1"}\n'; exit 0 ;;
  absent)         printf '%s\n' "$err404"; echo "gh: Not Found (HTTP 404)" >&2; exit 1 ;;
  unauthorized)   printf '{"message":"Bad credentials","status":"401"}\n'; echo "gh: Bad credentials (HTTP 401)" >&2; exit 1 ;;
  forbidden)      printf '{"message":"Resource not accessible by integration","status":"403"}\n'; echo "gh: Resource not accessible by integration (HTTP 403)" >&2; exit 1 ;;
  server)         printf '{"message":"Server Error","status":"502"}\n'; echo "gh: Server Error (HTTP 502)" >&2; exit 1 ;;
  server_mentions_404) printf '{"message":"upstream HTTP 404 from cache","status":"500"}\n'; echo "gh: HTTP 500" >&2; exit 1 ;;
  transport)      echo "error connecting to api.github.com" >&2; exit 1 ;;
  malformed)      printf 'not json\n'; exit 0 ;;
  malformed_object_no_tag)   printf '{"id": 1}\n'; exit 0 ;;
  malformed_object_empty_tag) printf '{"id": 1, "tag_name": ""}\n'; exit 0 ;;
  malformed_object_null_tag)  printf '{"id": 1, "tag_name": null}\n'; exit 0 ;;
  malformed_array) printf '[1, 2]\n'; exit 0 ;;
  *) echo "fake gh: unknown scenario ${FAKE_GH_SCENARIO}" >&2; exit 98 ;;
esac
"""


class _ReleaseStepHarness(unittest.TestCase):
    STEP = None
    JOB = RELEASE_SIGN_JOB

    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-rel-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        self.bin = self.tmp / "bin"; self.bin.mkdir()
        gh = self.bin / "gh"; gh.write_text(FAKE_GH); gh.chmod(0o755)
        self.log = self.tmp / "gh.log"
        steps = _release_job_steps(self.JOB)
        i = _release_step_index(steps, self.STEP)
        self.script = _step_run_script(steps[i]) if i is not None else None

    def run_step(self, scenario, **env):
        self.assertIsNotNone(self.script, f"release.yml has no extractable step {self.STEP!r}")
        e = {"PATH": f"{self.bin}:/usr/bin:/bin", "HOME": str(self.tmp), "RUNNER_TEMP": str(self.tmp),
             "GITHUB_REPOSITORY": "xinquan568/roamux", "TAG": "v0.0.1-alpha.9", "GH_TOKEN": "x",
             "FAKE_GH_SCENARIO": scenario, "FAKE_GH_LOG": str(self.log)}
        e.update(env)
        return subprocess.run(["/bin/bash", "-c", self.script], capture_output=True, text=True,
                              env=e, cwd=str(REPO_ROOT), timeout=60)

    def calls(self):
        if not self.log.exists():
            return []
        return [c.split("\0")[:-1] for c in self.log.read_text().split("\n") if c]

    @staticmethod
    def is_patch(call):
        """A PATCH in any argument order (`-X PATCH`, `--method PATCH`, `--method=PATCH`)."""
        return "PATCH" in call or "--method=PATCH" in call

    def gh(self, *args, **env):
        """Invoke the fake directly (probing the fake itself)."""
        e = {"PATH": f"{self.bin}:/usr/bin:/bin", "FAKE_GH_LOG": str(self.log),
             "FAKE_GH_SCENARIO": "published"}
        e.update(env)
        return subprocess.run(["gh", *args], capture_output=True, text=True, env=e, timeout=30)


class ReleaseRecutGateBehaviourTest(_ReleaseStepHarness):
    STEP = RECUT_GATE_NAME

    def run_gate(self, scenario, forced="false"):
        return self.run_step(scenario, EVENT_FORCED=forced,
                             FAKE_GH_EXPECT_PATH="repos/xinquan568/roamux/releases/tags/v0.0.1-alpha.9")

    def test_published_release_refuses(self):
        r = self.run_gate("published")
        self.assertEqual(1, r.returncode, r.stdout + r.stderr)
        self.assertIn("::error::", r.stdout)
        self.assertIn("already PUBLISHED", r.stdout)
        self.assertIn("364984526", r.stdout)

    def test_absent_release_proceeds(self):
        r = self.run_gate("absent")
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assertIn("proceeding", r.stdout)
        self.assertNotIn("::error::", r.stdout)

    def test_forced_tag_push_refuses_without_calling_gh(self):
        r = self.run_gate("published", forced="true")
        self.assertEqual(1, r.returncode)
        self.assertIn("::error::", r.stdout)
        self.assertEqual([], self.calls(), "the forced check must fire before any API call")

    def test_lookup_errors_fail_closed(self):
        for scenario in ("unauthorized", "forbidden", "server", "server_mentions_404", "transport",
                         "malformed", "malformed_array", "published_bool_id"):
            with self.subTest(scenario=scenario):
                self.log.unlink(missing_ok=True)
                r = self.run_gate(scenario)
                self.assertEqual(1, r.returncode, scenario + ": " + r.stdout + r.stderr)
                self.assertIn("::error::", r.stdout, scenario)
                self.assertIn("could not verify", r.stdout, scenario)
                self.assertNotIn("already PUBLISHED", r.stdout, scenario)
                self.assertEqual([["api", "repos/xinquan568/roamux/releases/tags/v0.0.1-alpha.9"]],
                                 self.calls(), scenario + ": exactly one GET, nothing else")

    def test_fake_gh_rejects_method_overrides_and_shape_drift(self):
        # The fake is part of the oracle: a GET with any extra token (a verb override, a field, a
        # --jq) must be an unexpected call, not answered with the GET fixture.
        for extra in (["--method", "DELETE"], ["-X", "DELETE"], ["--method", "PATCH"], ["--jq", ".id"]):
            with self.subTest(extra=extra):
                r = self.gh("api", "repos/xinquan568/roamux/releases/tags/v0.0.1-alpha.9", *extra)
                self.assertEqual(99, r.returncode, r.stdout + r.stderr)
        r = self.gh("api", "repos/xinquan568/roamux/releases/tags/v0.0.1-alpha.9")
        self.assertEqual(0, r.returncode)
        r = self.gh("api", "-X", "PATCH", "repos/xinquan568/roamux/releases/123", "-F", "draft=false",
                    "-F", "prerelease=false", "-f", "make_latest=true", "--jq", ".html_url")
        self.assertEqual(0, r.returncode)
        r = self.gh("api", "-X", "PATCH", "repos/xinquan568/roamux/releases/123", "-f", "make_latest=true")
        self.assertEqual(99, r.returncode, "a PATCH with a different shape is unexpected")

    def test_stderr_noise_on_success_does_not_hide_a_published_release(self):
        r = self.run_gate("noisy_published")
        self.assertEqual(1, r.returncode, r.stdout + r.stderr)
        self.assertIn("already PUBLISHED", r.stdout)


class ReleasePublishLatestBehaviourTest(_ReleaseStepHarness):
    STEP = PUBLISH_STEP_NAME

    def run_publish(self, scenario):
        return self.run_step(scenario, RELEASE_ID="123",
                             FAKE_GH_EXPECT_PATH="repos/xinquan568/roamux/releases/latest")

    def patch_calls(self):
        return [c for c in self.calls() if self.is_patch(c)]

    def test_patch_detection_covers_every_argument_order(self):
        for call in (["api", "-X", "PATCH", "repos/x/releases/1"], ["api", "repos/x/releases/1", "--method", "PATCH"],
                     ["api", "repos/x/releases/1", "--method=PATCH"], ["api", "--method", "PATCH", "repos/x/releases/1"]):
            self.assertTrue(self.is_patch(call), call)
        self.assertFalse(self.is_patch(["api", "repos/x/releases/latest"]))

    def assert_patched_with(self, ml):
        patches = self.patch_calls()
        self.assertEqual(1, len(patches), self.calls())
        self.assertIn("repos/xinquan568/roamux/releases/123", patches[0])
        self.assertIn(f"make_latest={ml}", patches[0])

    def test_older_latest_marks_latest(self):          # a guard: passes before and after roam-285
        r = self.run_publish("older_latest")
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assert_patched_with("true")

    def test_absent_latest_marks_latest(self):         # a guard: passes before and after roam-285
        r = self.run_publish("absent")
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assert_patched_with("true")

    def test_newer_latest_publishes_without_latest_and_warns(self):
        r = self.run_publish("newer_latest")
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assert_patched_with("false")
        self.assertIn("::warning::", r.stdout)

    def test_errors_issue_no_patch(self):
        for scenario in ("unauthorized", "forbidden", "server", "transport", "malformed",
                         "malformed_object_no_tag", "malformed_object_empty_tag",
                         "malformed_object_null_tag", "malformed_array", "unparseable_latest"):
            with self.subTest(scenario=scenario):
                self.log.unlink(missing_ok=True)
                r = self.run_publish(scenario)
                self.assertEqual(1, r.returncode, scenario + ": " + r.stdout + r.stderr)
                self.assertIn("::error::", r.stdout, scenario)
                self.assertEqual([["api", "repos/xinquan568/roamux/releases/latest"]], self.calls(),
                                 scenario + ": exactly the latest GET and nothing else — no PATCH")

    def test_stderr_noise_on_success_keeps_the_verdict(self):
        r = self.run_publish("noisy_older_latest")
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assert_patched_with("true")


# --- roam-286 (invariant 22): Sparkle private-key hygiene in the release job -------------------------
RELEASE_SCRIPTS = REPO_ROOT / "roamux" / "app" / "release"
APPCAST_SCRIPTS = REPO_ROOT / "roamux" / "app" / "appcast"
SIGN_STEP_NAME = "Sign updates + generate appcast (every mode)"
STAGING_STEP_NAME = "Create DRAFT release + staging-validate the DOWNLOADED assets"
LEGACY_VERIFY_ACCOUNT = "roamux-release-verify"
SPARKLE_SERVICE = "https://sparkle-project.org"


class ReleaseSparkleKeyHygieneTest(unittest.TestCase):
    """Invariant 22 (roam-286 / grill C1 steps 3-5, M42, L11): the Sparkle PRIVATE key is exposed to
    exactly one step and never enters a keychain; staging validation needs the committed public key
    only. Before this, the draft/validate step ran Sparkle's generate_keys --account … -f <key> —
    an import of the production signing key into the runner's LOGIN keychain (the same user runs
    every same-repo PR job) with a bash EXIT trap as the only cleanup."""

    def test_no_workflow_imports_key_material_into_a_keychain(self):
        for wf in sorted(WORKFLOWS.glob("*.yml")):
            text = wf.read_text()
            self.assertNotIn("generate_keys", text,
                             f"{wf.name}: generate_keys imports a PRIVATE key into the login keychain")
            self.assertNotIn("security import", text, f"{wf.name}: no workflow imports key material")

    def test_sparkle_secret_is_bound_to_the_sign_step_only(self):
        text = _read("release.yml")
        self.assertEqual(1, text.count("secrets.SPARKLE_ED_PRIVATE_KEY"),
                         "the Sparkle secret must be bound to exactly one step across release.yml")
        build = _release_job_block(RELEASE_BUILD_JOB)
        self.assertIsNotNone(build)
        self.assertNotIn("SPARKLE_ED_PRIVATE_KEY", build,
                         "self-hosted build job must never reference SPARKLE_ED_PRIVATE_KEY")
        holders = [s for s in _release_job_steps(RELEASE_SIGN_JOB) if "secrets.SPARKLE_ED_PRIVATE_KEY" in s]
        self.assertEqual(1, len(holders))
        self.assertIn(f"name: {SIGN_STEP_NAME}", holders[0], "…and that step is the sign step in sign-and-publish")

    def test_sign_step_sets_umask_before_writing_the_key_file(self):
        steps = _release_job_steps(RELEASE_SIGN_JOB)
        i = _release_step_index(steps, f"name: {SIGN_STEP_NAME}")
        self.assertIsNotNone(i, "release.yml sign-and-publish has no sign step?")
        lines = (_step_run_script(steps[i]) or "").splitlines()
        umask = next((n for n, l in enumerate(lines) if l.split("#")[0].strip() == "umask 077"), None)
        write = next((n for n, l in enumerate(lines) if '> "$keyfile"' in l), None)
        self.assertIsNotNone(write, "the sign step no longer writes $keyfile — re-pin")
        self.assertIsNotNone(umask, "umask 077 must precede the key-file write (L11)")
        self.assertLess(umask, write)

    def test_staging_validation_uses_the_committed_public_key_only(self):
        steps = _release_job_steps(RELEASE_SIGN_JOB)
        i = _release_step_index(steps, f"name: {STAGING_STEP_NAME}")
        self.assertIsNotNone(i, "release.yml sign-and-publish has no staging-validation step?")
        step = steps[i]
        script = _step_run_script(step) or ""
        self.assertIn("verify_appcast.py", script)
        self.assertIn("--public-key-plist roamux/app/sparkle-Info.plist", script)
        self.assertIn("--verify-bundle-plist", script)
        self.assertIn("--version", script)
        self.assertIn("sparkle-rotation-signing-key.plist", script)
        for forbidden in ("--account", "--sparkle-bin-dir", "security ", "keychain",
                          "SPARKLE_ED_PRIVATE_KEY", "generate_keys", "keyfile"):
            self.assertNotIn(forbidden, step, f"staging validation must not carry {forbidden!r}")

    def test_verifier_calls_no_external_tool(self):
        src = (APPCAST_SCRIPTS / "verify_appcast.py").read_text()
        for forbidden in ("subprocess", "generate_keys", "--account"):
            self.assertNotIn(forbidden, src, f"verify_appcast.py must not use {forbidden!r}")
        self.assertIn("ed25519_ref", src, "verification goes through the reference verifier")

    def test_cleanup_deletes_the_legacy_verify_account_account_scoped(self):
        text = (RELEASE_SCRIPTS / "keychain_cleanup.sh").read_text()
        dels = [l for l in text.splitlines()
                if "delete-generic-password" in l and not l.strip().startswith("#")]
        self.assertEqual(1, len(dels), "exactly one legacy-account deletion")
        self.assertIn(f'-s "{SPARKLE_SERVICE}"', dels[0])
        self.assertIn(f'-a "{LEGACY_VERIFY_ACCOUNT}"', dels[0])
        self.assertIn("|| true", dels[0], "absent item must not fail the always() step")
        for sh in sorted(RELEASE_SCRIPTS.glob("*.sh")):
            for l in sh.read_text().splitlines():
                if "delete-generic-password" in l and not l.strip().startswith("#"):
                    self.assertIn(" -a ", l, f"{sh.name}: deletion by service alone would match the "
                                             "operator's own Sparkle key — account-scope it")


FAKE_SECURITY = """#!/bin/bash
printf '%s\\0' "$@" >> "${FAKE_SECURITY_LOG:?}"; printf '\\n' >> "$FAKE_SECURITY_LOG"
case "$1" in delete-generic-password) exit 44 ;; esac   # errSecItemNotFound
exit 0
"""


class ReleaseKeychainCleanupBehaviourTest(unittest.TestCase):
    """Invariant 22, EXECUTED: keychain_cleanup.sh (the always() step) removes the legacy
    roamux-release-verify account with an ACCOUNT-scoped call, exits 0 when the item is absent, and
    still removes the temporary signing keychain + work dir. A fake `security` first on PATH
    records argv — no real keychain is ever touched by this test."""

    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-keychain-cleanup-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        fake = self.bin / "security"
        fake.write_text(FAKE_SECURITY)
        fake.chmod(0o755)
        self.log = self.tmp / "security.log"
        self.runner_temp = self.tmp / "runner-temp"
        self.work = self.runner_temp / "roamux-signing"
        self.work.mkdir(parents=True)
        (self.work / "env.sh").write_text("export X=1\n")

    def _run(self, **env):
        e = {"PATH": f"{self.bin}:/usr/bin:/bin", "RUNNER_TEMP": str(self.runner_temp),
             "FAKE_SECURITY_LOG": str(self.log)}
        e.update(env)
        return subprocess.run(["/bin/bash", str(RELEASE_SCRIPTS / "keychain_cleanup.sh")],
                              capture_output=True, text=True, env=e, cwd=str(self.tmp), timeout=30)

    def calls(self):
        if not self.log.exists():
            return []
        return [c.split("\0")[:-1] for c in self.log.read_text().split("\n") if c]

    def test_deletes_the_legacy_account_account_scoped_and_exits_zero_when_absent(self):
        r = self._run()
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        dels = [c for c in self.calls() if c[:1] == ["delete-generic-password"]]
        self.assertEqual([["delete-generic-password", "-s", SPARKLE_SERVICE, "-a", LEGACY_VERIFY_ACCOUNT]],
                         dels)
        self.assertFalse(self.work.exists(), "the signing work dir must still be removed")
        self.assertIn("[ok]", r.stdout)

    def test_signing_keychain_is_still_deleted_when_set(self):
        kc = str(self.tmp / "roamux-signing.keychain-db")
        r = self._run(ROAMUX_SIGNING_KEYCHAIN=kc)
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assertIn(["delete-keychain", kc], self.calls())
        self.assertIn(["delete-generic-password", "-s", SPARKLE_SERVICE, "-a", LEGACY_VERIFY_ACCOUNT],
                      self.calls())


# ---------------------------------------------------------------------------------------------
# roam-292 (grill H1): the scheduled Chromium pin-staleness check lives in its own hosted-only
# workflow (nightly.yml is disabled at the GitHub level; the check must not depend on it). These
# are STRUCTURAL assertions over the text (no YAML parser in the hermetic tooling); GitHub
# validates the file on first run.
class PinStalenessWorkflowTest(unittest.TestCase):
    NAME = "pin-staleness.yml"

    def _text(self):
        text = _read(self.NAME)
        self.assertIsNotNone(text, f"{self.NAME} missing")
        return text

    def test_spdx_header(self):
        self.assertIn("SPDX-License-Identifier: Apache-2.0", "\n".join(self._text().splitlines()[:3]))

    def test_scheduled_and_dispatchable_never_on_pull_request_or_push(self):
        text = self._text()
        self.assertIn("schedule:", text)
        self.assertIn("workflow_dispatch:", text)
        self.assertNotIn("pull_request", text, "a scheduled issue writer must not run on PRs")
        self.assertNotRegex(text, r"(?m)^\s*push:", "a scheduled issue writer must not run on pushes")

    def test_exactly_one_hosted_job(self):
        jobs = _jobs(self._text())
        self.assertEqual(len(jobs), 1, f"expected one job, got {sorted(jobs)}")
        (job,) = jobs.values()
        self.assertNotIn("self-hosted", job, "the staleness check never touches the builder")
        self.assertFalse(_job_has_key(job, "concurrency"))

    def test_job_scoped_permissions_are_exactly_contents_read_and_issues_write(self):
        (job,) = _jobs(self._text()).values()
        block = _job_key_block(job, "permissions")
        self.assertIsNotNone(block, "the job must declare its own permissions")
        perms = sorted(l.strip() for l in block.splitlines()[1:] if l.strip() and not l.strip().startswith("#"))
        self.assertEqual(perms, ["contents: read", "issues: write"])

    def test_invokes_the_tool_with_the_step_summary(self):
        (job,) = _jobs(self._text()).values()
        self.assertIn("roamux/build/ci/pin_staleness.py", job)
        self.assertIn('--summary "$GITHUB_STEP_SUMMARY"', job)
        self.assertIn("GH_TOKEN: ${{ github.token }}", job)

    def test_exactly_one_hosted_job_with_an_explicit_hosted_runner(self):
        (job,) = _jobs(self._text()).values()
        self.assertRegex(job, r"(?m)^    runs-on: ubuntu-latest$", "an explicit hosted runs-on is required")

    @staticmethod
    def _assert_gating(job):
        """The publish decision must be wired end to end: the PUBLISH env carries the repository AND ref
        expression, the shell compares exactly that variable with the string "true", both mode
        assignments exist, and the executed invocation uses the chosen mode."""
        env = re.search(r"(?m)^\s+PUBLISH: \$\{\{ github\.repository == 'xinquan568/roamux' && "
                        r"github\.ref == 'refs/heads/main' \}\}\s*$", job)
        assert env, "PUBLISH env must be exactly the repository-AND-ref expression"
        decision = re.search(r'(?m)^\s+if \[ "\$PUBLISH" = "true" \]; then mode=--publish; else mode=--dry-run; fi\s*$', job)
        assert decision, 'the shell must compare "$PUBLISH" with "true" and set mode to --publish/--dry-run'
        run = re.search(r'(?m)^\s+python3 roamux/build/ci/pin_staleness\.py --summary "\$GITHUB_STEP_SUMMARY" "\$mode"\s*$', job)
        assert run, 'the tool must be invoked with "$mode"'

    def test_publish_only_on_the_canonical_repository_main_branch(self):
        (job,) = _jobs(self._text()).values()
        self._assert_gating(job)

    def test_gating_assertions_fail_on_mutations(self):
        (job,) = _jobs(self._text()).values()
        self._assert_gating(job)  # the real job passes
        mutations = (
            job.replace('if [ "$PUBLISH" = "true" ]', "if true"),
            job.replace('if [ "$PUBLISH" = "true" ]', 'if [ "$PUBLISH" = "false" ]'),
            job.replace("&& github.ref == 'refs/heads/main'", ""),
            job.replace('"$mode"', "--publish"),
        )
        for i, mutated in enumerate(mutations):
            with self.subTest(mutation=i):
                with self.assertRaises(AssertionError):
                    self._assert_gating(mutated)


# ---------------------------------------------------------------------------------------------
# roam-290 (invariant 23, grill C1 steps 6-7): release signing isolation.
# Self-hosted `build` holds zero secrets, no `environment:`, and `contents: read` only; hosted
# `macos-26` `sign-and-publish` is the sole holder of `environment: release`, `contents: write`,
# and all signing secrets, serialized via `roamux-release-publish`.
RESOLVE_MODE_STEP_NAME = '"Resolve signing mode (fail closed on signed until #90)"'
HANDOFF_VALIDATE_STEP_NAME = "Validate unsigned handoff artifacts"
CLEANUP_STEP_NAME = "Remove signing material"
ALLOWED_RELEASE_SECRET_LINES = frozenset({
    "ROAMUX_DEVELOPER_ID_CERT_P12: ${{ secrets.ROAMUX_DEVELOPER_ID_CERT_P12 }}",
    "ROAMUX_DEVELOPER_ID_CERT_PASSWORD: ${{ secrets.ROAMUX_DEVELOPER_ID_CERT_PASSWORD }}",
    "ROAMUX_NOTARY_KEY_ID: ${{ secrets.ROAMUX_NOTARY_KEY_ID }}",
    "ROAMUX_NOTARY_ISSUER_ID: ${{ secrets.ROAMUX_NOTARY_ISSUER_ID }}",
    "ROAMUX_NOTARY_PRIVATE_KEY: ${{ secrets.ROAMUX_NOTARY_PRIVATE_KEY }}",
    "SPARKLE_ED_PRIVATE_KEY: ${{ secrets.SPARKLE_ED_PRIVATE_KEY }}",
})


class ReleaseRecutGateBuildJobBehaviourTest(ReleaseRecutGateBehaviourTest):
    """roam-290: run the exact roam-285 behavioural re-cut gate suite against `build`'s
    fast-fail re-cut step as well (base class exercises `sign-and-publish`)."""
    JOB = RELEASE_BUILD_JOB


class ReleaseSigningIsolationTest(unittest.TestCase):
    """Invariant 23 (roam-290): structural + mutation-tested pins for the two-job split."""

    @staticmethod
    def _permissions_list(block):
        if block is None:
            return []
        return sorted(l.strip() for l in block.splitlines()[1:]
                      if l.strip() and not l.strip().startswith("#"))

    @staticmethod
    def _assert_mandatory_step(step_text, label):
        assert _step_scalar(step_text, "if") is None, f"mandatory step {label} must not carry `if:`"
        assert _step_scalar(step_text, "continue-on-error") is None, (
            f"mandatory step {label} must not carry `continue-on-error:`"
        )

    @classmethod
    def _assert_isolation(cls, text):
        jobs = _jobs(text)
        assert list(jobs.keys()) == [RELEASE_BUILD_JOB, RELEASE_SIGN_JOB], (
            f"release.yml must define exactly [{RELEASE_BUILD_JOB}, {RELEASE_SIGN_JOB}], got {list(jobs)}"
        )
        # Workflow header (before `jobs:`): top-level permissions read-only, zero top-level env/secrets.
        header = text.split("\njobs:", 1)[0]
        header_code = "\n".join(l for l in header.splitlines() if not l.lstrip().startswith("#"))
        assert not re.search(r"\bsecrets\b", header_code), (
            "workflow-level header must never reference `secrets` (would inherit into build)"
        )
        assert _top_level_key_block(text, "env") is None, (
            "release.yml must not declare workflow-level `env:`"
        )
        top_perms = cls._permissions_list(_top_level_key_block(text, "permissions"))
        assert top_perms == ["contents: read"], (
            f"top-level permissions must be strictly ['contents: read'], got {top_perms}"
        )
        build = jobs[RELEASE_BUILD_JOB]
        sign = jobs[RELEASE_SIGN_JOB]
        build_code = "\n".join(l for l in build.splitlines() if not l.lstrip().startswith("#"))
        sign_code = "\n".join(l for l in sign.splitlines() if not l.lstrip().startswith("#"))

        # Whole-workflow secret allowlist (E8-06): ONLY the 6 exact signing-secret bindings may
        # reference `secrets` in ANY expression syntax across the entire file.
        all_code_lines = [l.strip() for l in text.splitlines() if l.strip() and not l.lstrip().startswith("#")]
        secret_lines = [l for l in all_code_lines if re.search(r"\bsecrets\b", l)]
        assert set(secret_lines) == ALLOWED_RELEASE_SECRET_LINES and len(secret_lines) == 6, (
            f"unexpected secret references across release.yml: {secret_lines}"
        )

        # Self-hosted build job: read-only, no environment, zero secrets in any syntax.
        assert _runs_on_is_selfhosted(build.splitlines()), "build must run on the self-hosted builder"
        build_perms = cls._permissions_list(_job_key_block(build, "permissions"))
        assert build_perms == ["contents: read"], f"build permissions must be ['contents: read'], got {build_perms}"
        assert not _job_has_key(build, "environment"), "build must NOT declare environment:"
        assert not re.search(r"\bsecrets\b", build_code), (
            "build must contain zero references to `secrets` (any expression syntax)"
        )
        assert "SPARKLE_ED_PRIVATE_KEY" not in build_code, "build must not reference Sparkle key"
        for s in APPLE_SIGNING_SECRETS:
            assert s not in build_code, f"build must not reference {s}"

        # Hosted sign-and-publish job: macos-26, needs build, sole release environment + write perms.
        assert not _runs_on_is_selfhosted(sign.splitlines()), "sign-and-publish must be hosted"
        assert _job_scalar(sign, "runs-on") == HOSTED_MACOS_LABEL, (
            f"sign-and-publish must run on {HOSTED_MACOS_LABEL}"
        )
        assert _job_scalar(sign, "needs") == RELEASE_BUILD_JOB, (
            f"sign-and-publish must declare `needs: {RELEASE_BUILD_JOB}`"
        )
        assert _job_scalar(sign, "environment") == "release", "sign-and-publish must bind environment: release"
        sign_perms = cls._permissions_list(_job_key_block(sign, "permissions"))
        assert sign_perms == ["contents: write"], f"sign-and-publish permissions must be ['contents: write'], got {sign_perms}"

        # Artifact handoff contract: distinct names, same-run download into runner.temp, isolated appcast output.
        build_steps = _job_steps(build)
        sign_steps = _job_steps(sign)
        # All build steps except the final always() overlay restore must be unconditional & fail-loud.
        for st in build_steps[:-1]:
            cls._assert_mandatory_step(st, st.splitlines()[0].strip())

        up_build = [s for s in build_steps if "actions/upload-artifact@" in s]
        assert len(up_build) == 1, f"build must have exactly one artifact upload, got {len(up_build)}"
        up_w = _step_with(up_build[0])
        assert up_w.get("name") == UNSIGNED_ARTIFACT_NAME, f"build artifact name must be {UNSIGNED_ARTIFACT_NAME}"
        assert up_w.get("if-no-files-found") == "error", "build artifact upload must fail on missing files"
        assert up_w.get("retention-days") == "7", "intermediate artifact retention must be pinned to 7 days"
        assert "Roamux.dmg" in up_build[0] and "Roamux.zip" in up_build[0], "build must upload unsigned DMG + ZIP"
        assert "Chromium Packaging" not in up_build[0], "build must never upload Chromium Packaging"

        # Log unsigned artifact state in build must be unconditional (former steps.mode removed).
        unsigned_log = [s for s in build_steps if "sign_roamux.py --mode unsigned" in s]
        assert len(unsigned_log) == 1, "build must log unsigned artifact state"
        cls._assert_mandatory_step(unsigned_log[0], "Log unsigned artifact state")

        # All sign-and-publish steps except final Remove signing material (which MUST be if: always())
        # must execute unconditionally and propagate failures (E8-06).
        for st in sign_steps[:-1]:
            cls._assert_mandatory_step(st, st.splitlines()[0].strip())
        cleanup = sign_steps[-1]
        assert f"name: {CLEANUP_STEP_NAME}" in cleanup, "last step of sign-and-publish must be Remove signing material"
        assert _step_scalar(cleanup, "if") == "always()", "Remove signing material must carry `if: always()`"
        assert "keychain_cleanup.sh" in cleanup

        dl_sign = [s for s in sign_steps if "actions/download-artifact@" in s]
        assert len(dl_sign) == 1, f"sign-and-publish must have exactly one download-artifact, got {len(dl_sign)}"
        dl_w = _step_with(dl_sign[0])
        assert dl_w.get("name") == UNSIGNED_ARTIFACT_NAME
        assert dl_w.get("path") == "${{ runner.temp }}/unsigned-artifacts"
        assert "run-id" not in dl_w, "download-artifact must consume same-run artifact (no run-id override)"

        up_sign = [s for s in sign_steps if "actions/upload-artifact@" in s]
        assert len(up_sign) == 1, f"sign-and-publish must have exactly one final artifact upload, got {len(up_sign)}"
        up_sw = _step_with(up_sign[0])
        assert up_sw.get("name") == FINAL_ARTIFACT_NAME, f"final artifact name must be {FINAL_ARTIFACT_NAME}"
        assert up_sw.get("name") != up_w.get("name"), "intermediate and final artifact names must differ (upload-artifact v4)"
        assert up_sw.get("if-no-files-found") == "error"

        # Generated appcast.xml must be written to a separate trusted output dir, not unsigned-artifacts.
        sign_i = _release_step_index(sign_steps, f"name: {SIGN_STEP_NAME}")
        assert sign_i is not None
        sign_script = _step_run_script(sign_steps[sign_i]) or ""
        assert "${RUNNER_TEMP}/release-output" in sign_script, (
            "appcast.xml must be generated into a fresh trusted output dir (${RUNNER_TEMP}/release-output)"
        )
        assert "unsigned-artifacts/appcast.xml" not in sign_code

        # Ordering inside sign-and-publish: resolve mode -> download -> validate handoff -> sign -> draft/stage -> publish.
        mode_i = _release_step_index(sign_steps, f"name: {RESOLVE_MODE_STEP_NAME}")
        dl_i = _release_step_index(sign_steps, "actions/download-artifact@")
        val_i = _release_step_index(sign_steps, f"name: {HANDOFF_VALIDATE_STEP_NAME}")
        stage_i = _release_step_index(sign_steps, f"name: {STAGING_STEP_NAME}")
        pub_i = _release_step_index(sign_steps, f"name: {PUBLISH_STEP_NAME}")
        assert None not in (mode_i, dl_i, val_i, sign_i, stage_i, pub_i), (
            f"missing required sign-and-publish steps: mode={mode_i} dl={dl_i} val={val_i} sign={sign_i} stage={stage_i} pub={pub_i}"
        )
        assert mode_i < dl_i < val_i < sign_i < stage_i < pub_i, "sign-and-publish step order violated"

    def test_release_workflow_satisfies_isolation_contract(self):
        self._assert_isolation(_read("release.yml"))

    def test_isolation_contract_rejects_mutations(self):
        good = _read("release.yml")
        self._assert_isolation(good)
        mutations = {
            "top_level_write": good.replace("permissions:\n  contents: read", "permissions:\n  contents: write", 1),
            "top_level_env_secret": good.replace("permissions:\n  contents: read\n",
                                                 "permissions:\n  contents: read\nenv:\n  LEAK: ${{ secrets.SPARKLE_ED_PRIVATE_KEY }}\n", 1),
            "build_environment": good.replace("  build:\n    runs-on:", "  build:\n    environment: release\n    runs-on:", 1),
            "build_secret_dot": good.replace("        run: bash roamux/build/ci/require_ac_power.sh",
                                             "        env:\n          X: ${{ secrets.SPARKLE_ED_PRIVATE_KEY }}\n        run: bash roamux/build/ci/require_ac_power.sh", 1),
            "build_secret_bracket": good.replace("        run: bash roamux/build/ci/require_ac_power.sh",
                                                 "        env:\n          X: ${{ secrets['SPARKLE_ED_PRIVATE_KEY'] }}\n        run: bash roamux/build/ci/require_ac_power.sh", 1),
            "build_secret_tojson": good.replace("        run: bash roamux/build/ci/require_ac_power.sh",
                                                "        env:\n          X: ${{ toJSON(secrets) }}\n        run: bash roamux/build/ci/require_ac_power.sh", 1),
            "sign_extra_bracket_secret": good.replace(
                "          SPARKLE_ED_PRIVATE_KEY: ${{ secrets.SPARKLE_ED_PRIVATE_KEY }}",
                "          SPARKLE_ED_PRIVATE_KEY: ${{ secrets.SPARKLE_ED_PRIVATE_KEY }}\n          EXTRA: ${{ secrets['SPARKLE_ED_PRIVATE_KEY'] }}", 1),
            "apple_guard_if_false": good.replace(
                f"      - name: {RESOLVE_MODE_STEP_NAME}\n        id: mode",
                f"      - name: {RESOLVE_MODE_STEP_NAME}\n        if: false\n        id: mode", 1),
            "apple_guard_continue_on_error": good.replace(
                f"      - name: {RESOLVE_MODE_STEP_NAME}\n        id: mode",
                f"      - name: {RESOLVE_MODE_STEP_NAME}\n        continue-on-error: true\n        id: mode", 1),
            "handoff_validate_if_false": good.replace(
                f"      - name: {HANDOFF_VALIDATE_STEP_NAME}\n        run: |",
                f"      - name: {HANDOFF_VALIDATE_STEP_NAME}\n        if: false\n        run: |", 1),
            "cleanup_missing_always": good.replace(
                f"      - name: {CLEANUP_STEP_NAME}\n        if: always()",
                f"      - name: {CLEANUP_STEP_NAME}", 1),
            "duplicate_artifact_name": good.replace(f"name: {UNSIGNED_ARTIFACT_NAME}", f"name: {FINAL_ARTIFACT_NAME}"),
            "download_run_id": good.replace(
                f"          name: {UNSIGNED_ARTIFACT_NAME}\n          path: ${{{{ runner.temp }}}}/unsigned-artifacts",
                f"          name: {UNSIGNED_ARTIFACT_NAME}\n          run-id: 12345\n          path: ${{{{ runner.temp }}}}/unsigned-artifacts", 1),
            "conditional_unsigned_log": good.replace(
                "      - name: Log unsigned artifact state\n        run:",
                "      - name: Log unsigned artifact state\n        if: steps.mode.outputs.mode == 'unsigned'\n        run:", 1),
        }
        for name, mutated in mutations.items():
            with self.subTest(mutation=name):
                self.assertNotEqual(mutated, good, f"mutation {name} had no effect")
                with self.assertRaises(AssertionError, msg=f"mutation {name} was not rejected"):
                    self._assert_isolation(mutated)


class ReleaseAppleSignedGuardBehaviourTest(unittest.TestCase):
    """roam-290 (P5-04): behavioral execution of sign-and-publish's Resolve signing mode guard."""

    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-apple-guard-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        steps = _release_job_steps(RELEASE_SIGN_JOB)
        i = _release_step_index(steps, f"name: {RESOLVE_MODE_STEP_NAME}")
        self.step = steps[i] if i is not None else None
        self.script = _step_run_script(self.step) if self.step else None
        self.github_output = self.tmp / "github_output"

    def test_binds_all_five_apple_secrets(self):
        self.assertIsNotNone(self.step, f"missing {RESOLVE_MODE_STEP_NAME}")
        for secret in APPLE_SIGNING_SECRETS:
            self.assertRegex(self.step, rf"(?m)^\s+{secret}:\s*\$\{{\{{\s*secrets\.{secret}\s*\}}\}}\s*$",
                             f"Resolve signing mode must bind {secret}")

    def _run(self, env_extra=None, fake_python_body=None):
        self.assertIsNotNone(self.script, "missing executable run script")
        self.github_output.write_text("")
        path = "/usr/bin:/bin"
        if fake_python_body is not None:
            fbin = self.tmp / "bin"; fbin.mkdir(exist_ok=True)
            py = fbin / "python3"; py.write_text(fake_python_body); py.chmod(0o755)
            path = f"{fbin}:{path}"
        else:
            py_dir = str(pathlib.Path(sys.executable).parent)
            path = f"{py_dir}:{path}"
        e = {"PATH": path, "HOME": str(self.tmp), "GITHUB_OUTPUT": str(self.github_output)}
        if env_extra:
            e.update(env_extra)
        return subprocess.run(["/bin/bash", "-c", self.script], capture_output=True, text=True,
                              env=e, cwd=str(REPO_ROOT), timeout=30)

    def test_unsigned_no_secrets_succeeds(self):
        r = self._run()
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assertIn("mode=unsigned\n", self.github_output.read_text())

    def test_partial_secrets_fails_fast(self):
        r = self._run({"ROAMUX_DEVELOPER_ID_CERT_P12": "cert"})
        self.assertNotEqual(0, r.returncode, r.stdout + r.stderr)
        self.assertNotIn("mode=", self.github_output.read_text())

    def test_all_five_secrets_signed_mode_fails_closed(self):
        r = self._run({s: "dummy-val" for s in APPLE_SIGNING_SECRETS})
        self.assertEqual(1, r.returncode, r.stdout + r.stderr)
        self.assertIn("::error::", r.stdout + r.stderr)
        self.assertIn("#90", r.stdout + r.stderr)
        self.assertNotIn("mode=", self.github_output.read_text())

    def test_subprocess_failure_empty_and_unexpected_output_fail_closed(self):
        for label, body in (
            ("exit_2", "#!/bin/bash\nexit 2\n"),
            ("empty_stdout", "#!/bin/bash\nexit 0\n"),
            ("unexpected_stdout", "#!/bin/bash\necho something-else\nexit 0\n"),
        ):
            with self.subTest(case=label):
                r = self._run(fake_python_body=body)
                self.assertNotEqual(0, r.returncode, label + ": " + r.stdout + r.stderr)
                self.assertNotIn("mode=", self.github_output.read_text())


class ReleaseHandoffValidationBehaviourTest(unittest.TestCase):
    """roam-290 (P5-08): behavioral execution of Validate unsigned handoff artifacts."""

    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-handoff-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        steps = _release_job_steps(RELEASE_SIGN_JOB)
        i = _release_step_index(steps, f"name: {HANDOFF_VALIDATE_STEP_NAME}")
        self.script = _step_run_script(steps[i]) if i is not None else None
        self.rtemp = self.tmp / "rtemp"
        self.art = self.rtemp / "unsigned-artifacts"

    def _run(self):
        self.assertIsNotNone(self.script, f"missing {HANDOFF_VALIDATE_STEP_NAME}")
        e = {"PATH": "/usr/bin:/bin", "HOME": str(self.tmp), "RUNNER_TEMP": str(self.rtemp)}
        return subprocess.run(["/bin/bash", "-c", self.script], capture_output=True, text=True,
                              env=e, cwd=str(self.tmp), timeout=30)

    def _seed_valid(self):
        if self.art.exists():
            shutil.rmtree(self.art)
        self.art.mkdir(parents=True)
        (self.art / "Roamux.dmg").write_bytes(b"dmg-bytes")
        (self.art / "Roamux.zip").write_bytes(b"zip-bytes")

    def test_exact_valid_pair_passes(self):
        self._seed_valid()
        r = self._run()
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)

    def test_missing_directory_expired_artifact_fails(self):
        r = self._run()
        self.assertNotEqual(0, r.returncode)
        self.assertIn("::error::", r.stdout + r.stderr)

    def test_missing_empty_symlink_dir_and_unexpected_files_fail_closed(self):
        def _mutate(name):
            self._seed_valid()
            if name == "missing_dmg":
                (self.art / "Roamux.dmg").unlink()
            elif name == "missing_zip":
                (self.art / "Roamux.zip").unlink()
            elif name == "empty_zip":
                (self.art / "Roamux.zip").write_bytes(b"")
            elif name == "symlink_dmg":
                (self.art / "Roamux.dmg").unlink()
                target = self.tmp / "outside.dmg"; target.write_bytes(b"x")
                (self.art / "Roamux.dmg").symlink_to(target)
            elif name == "dir_as_zip":
                (self.art / "Roamux.zip").unlink()
                (self.art / "Roamux.zip").mkdir()
            elif name == "unexpected_sibling":
                (self.art / "evil.py").write_text("print(1)\n")

        for case in ("missing_dmg", "missing_zip", "empty_zip", "symlink_dmg", "dir_as_zip", "unexpected_sibling"):
            with self.subTest(case=case):
                _mutate(case)
                r = self._run()
                self.assertNotEqual(0, r.returncode, case + ": " + r.stdout + r.stderr)
                self.assertIn("::error::", r.stdout + r.stderr)


FAKE_GH_DRAFT = r"""#!/bin/bash
printf '%s\0' "$@" >> "${FAKE_GH_LOG:?}"; printf '\n' >> "${FAKE_GH_LOG}"
state="${FAKE_GH_STATE:?}"
tag="${FAKE_GH_TAG:?}"
if [ "$1" = "api" ]; then
  if [ "$2" = "-X" ] && [ "$3" = "DELETE" ]; then
    echo "unexpected-delete:$4" >> "$state"
    exit 99
  fi
  if [ "$2" = "--paginate" ] && [ "$3" = "repos/xinquan568/roamux/releases" ]; then
    case "${FAKE_GH_SCENARIO:?}" in
      fresh)
        if grep -q '^created$' "$state" 2>/dev/null; then
          printf '[{"id":501,"tag_name":"%s","draft":true}]\n' "$tag"
        else
          printf '[]\n'
        fi ;;
      multipage_fresh)
        if grep -q '^created$' "$state" 2>/dev/null; then
          printf '[{"id":10,"tag_name":"v0.0.1-alpha.9","draft":false}]\n[{"id":501,"tag_name":"%s","draft":true}]\n' "$tag"
        else
          printf '[{"id":10,"tag_name":"v0.0.1-alpha.9","draft":false}]\n[{"id":11,"tag_name":"v0.0.1-alpha.10","draft":false}]\n'
        fi ;;
      stale_draft)
        printf '[{"id":401,"tag_name":"%s","draft":true},{"id":99,"tag_name":"v0.0.1-alpha.10","draft":false}]\n' "$tag" ;;
      intervening_published)
        printf '[{"id":301,"tag_name":"%s","draft":false}]\n' "$tag" ;;
      published_page2)
        printf '[{"id":10,"tag_name":"v0.0.1-alpha.9","draft":false}]\n[{"id":302,"tag_name":"%s","draft":false}]\n' "$tag" ;;
      published_after_create)
        if grep -q '^created$' "$state" 2>/dev/null; then
          printf '[{"id":501,"tag_name":"%s","draft":true},{"id":600,"tag_name":"%s","draft":false}]\n' "$tag" "$tag"
        else
          printf '[]\n'
        fi ;;
      duplicate_drafts_after_create)
        if grep -q '^created$' "$state" 2>/dev/null; then
          printf '[{"id":501,"tag_name":"%s","draft":true},{"id":502,"tag_name":"%s","draft":true}]\n' "$tag" "$tag"
        else
          printf '[]\n'
        fi ;;
      empty_ok) printf '' ;;
      whitespace_ok) printf '   \n\t  ' ;;
      null_element) printf '[null]\n' ;;
      empty_object) printf '[{}]\n' ;;
      list_error)
        echo "gh: HTTP 502" >&2; exit 1 ;;
      *) exit 98 ;;
    esac
    exit 0
  fi
  if [ "$2" = "repos/xinquan568/roamux/releases/501/assets" ]; then
    printf '[{"id":9001,"name":"appcast.xml"},{"id":9002,"name":"Roamux.zip"},{"id":9003,"name":"Roamux.dmg"}]\n'
    exit 0
  fi
  if [ "$2" = "-H" ] && [ "$3" = "Accept: application/octet-stream" ]; then
    case "$4" in
      repos/xinquan568/roamux/releases/assets/9001) printf '<rss>downloaded</rss>'; exit 0 ;;
      repos/xinquan568/roamux/releases/assets/9002) printf 'downloaded-zip-bytes'; exit 0 ;;
    esac
  fi
  exit 99
fi
if [ "$1" = "release" ] && [ "$2" = "create" ]; then
  echo "created" >> "$state"
  exit 0
fi
exit 99
"""


class ReleaseDraftStagingBehaviourTest(unittest.TestCase):
    """roam-290 (P5-02 / E8-01 / E8-07 / E8-08): behavioral execution of Create DRAFT release +
    staging-validate in an isolated repo checkout with controlled VERSION and plists — proves
    published releases and stale drafts are NEVER deleted automatically, malformed/empty listings
    fail closed, multi-page responses are parsed faithfully, both ordinary and transition branches
    pass the exact downloaded staging paths and flags to verify_appcast.py, and verifier failure
    prevents RELEASE_ID export."""

    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="roamux-draft-stage-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        steps = _release_job_steps(RELEASE_SIGN_JOB)
        i = _release_step_index(steps, f"name: {STAGING_STEP_NAME}")
        self.script = _step_run_script(steps[i]) if i is not None else None
        self.bin = self.tmp / "bin"; self.bin.mkdir()
        gh = self.bin / "gh"; gh.write_text(FAKE_GH_DRAFT); gh.chmod(0o755)
        self.verify_log = self.tmp / "verify.log"
        py_wrap = self.bin / "python3"
        py_wrap.write_text(
            f"#!/bin/bash\n"
            f"if [ \"${{1:-}}\" = \"roamux/app/appcast/verify_appcast.py\" ]; then\n"
            f"  printf '%s\\n' \"$@\" > \"{self.verify_log}\"\n"
            f"  exit \"${{FAKE_VERIFY_RC:-0}}\"\n"
            f"fi\n"
            f"exec \"{sys.executable}\" \"$@\"\n"
        )
        py_wrap.chmod(0o755)
        # Controlled synthetic workdir with its own VERSION, release_version.py, and sparkle plists.
        self.repo = self.tmp / "repo"
        (self.repo / "roamux" / "build").mkdir(parents=True)
        (self.repo / "roamux" / "app").mkdir(parents=True)
        shutil.copy2(REPO_ROOT / "roamux" / "build" / "release_version.py",
                     self.repo / "roamux" / "build" / "release_version.py")
        shutil.copy2(REPO_ROOT / "roamux" / "app" / "sparkle-Info.plist",
                     self.repo / "roamux" / "app" / "sparkle-Info.plist")
        self.rtemp = self.tmp / "rtemp"
        (self.rtemp / "unsigned-artifacts").mkdir(parents=True)
        (self.rtemp / "unsigned-artifacts" / "Roamux.dmg").write_bytes(b"local-dmg")
        (self.rtemp / "unsigned-artifacts" / "Roamux.zip").write_bytes(b"local-zip")
        (self.rtemp / "release-output").mkdir(parents=True)
        (self.rtemp / "release-output" / "appcast.xml").write_text("<rss>local</rss>")
        self.github_env = self.tmp / "github_env"
        self.gh_log = self.tmp / "gh.log"
        self.gh_state = self.tmp / "gh.state"

    def _run(self, scenario, *, version="0.0.1", with_transition_plist=False, verify_rc="0"):
        self.assertIsNotNone(self.script, f"missing {STAGING_STEP_NAME}")
        (self.repo / "roamux" / "build" / "VERSION").write_text(f"ROAMUX_VERSION={version}\n")
        trans = self.repo / "roamux" / "app" / "sparkle-rotation-signing-key.plist"
        if with_transition_plist:
            trans.write_text("<plist/>")
        else:
            trans.unlink(missing_ok=True)
        tag = f"v{version}"
        self.github_env.write_text("")
        self.gh_log.unlink(missing_ok=True)
        self.gh_state.unlink(missing_ok=True)
        self.verify_log.unlink(missing_ok=True)
        e = {
            "PATH": f"{self.bin}:/usr/bin:/bin",
            "HOME": str(self.tmp),
            "RUNNER_TEMP": str(self.rtemp),
            "GITHUB_REPOSITORY": "xinquan568/roamux",
            "GITHUB_ENV": str(self.github_env),
            "TAG": tag,
            "GH_TOKEN": "x",
            "FAKE_GH_SCENARIO": scenario,
            "FAKE_GH_TAG": tag,
            "FAKE_GH_LOG": str(self.gh_log),
            "FAKE_GH_STATE": str(self.gh_state),
            "FAKE_VERIFY_RC": verify_rc,
        }
        return subprocess.run(["/bin/bash", "-c", self.script], capture_output=True, text=True,
                              env=e, cwd=str(self.repo), timeout=60)

    def _calls(self):
        if not self.gh_log.exists():
            return []
        return [c.split("\0")[:-1] for c in self.gh_log.read_text().split("\n") if c]

    def test_ordinary_release_passes_exact_downloaded_paths_and_no_transition_flag(self):
        r = self._run("fresh", version="0.0.1", with_transition_plist=False)
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assertIn("RELEASE_ID=501\n", self.github_env.read_text())
        calls = self._calls()
        self.assertFalse(any("DELETE" in c for c in calls))
        self.assertIn(["api", "-H", "Accept: application/octet-stream",
                       "repos/xinquan568/roamux/releases/assets/9001"], calls)
        self.assertIn(["api", "-H", "Accept: application/octet-stream",
                       "repos/xinquan568/roamux/releases/assets/9002"], calls)
        expected_argv = [
            "roamux/app/appcast/verify_appcast.py",
            "--appcast", str(self.rtemp / "roamux-staging" / "appcast.xml"),
            "--artifact", str(self.rtemp / "roamux-staging" / "Roamux.zip"),
            "--public-key-plist", "roamux/app/sparkle-Info.plist",
            "--verify-bundle-plist",
            "--version", "0.0.1",
        ]
        self.assertEqual(expected_argv, self.verify_log.read_text().splitlines())
        # Prove staging downloaded the draft bytes, not the local unsigned-artifacts bytes.
        self.assertEqual(b"downloaded-zip-bytes",
                         (self.rtemp / "roamux-staging" / "Roamux.zip").read_bytes())

    def test_transition_release_passes_exact_transition_plist_and_version(self):
        r = self._run("multipage_fresh", version="0.0.1-alpha.11", with_transition_plist=True)
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assertIn("RELEASE_ID=501\n", self.github_env.read_text())
        expected_argv = [
            "roamux/app/appcast/verify_appcast.py",
            "--appcast", str(self.rtemp / "roamux-staging" / "appcast.xml"),
            "--artifact", str(self.rtemp / "roamux-staging" / "Roamux.zip"),
            "--public-key-plist", "roamux/app/sparkle-Info.plist",
            "--verify-bundle-plist",
            "--version", "0.0.1-alpha.11",
            "--transition-signing-key-plist", "roamux/app/sparkle-rotation-signing-key.plist",
        ]
        self.assertEqual(expected_argv, self.verify_log.read_text().splitlines())

    def test_verifier_failure_prevents_release_id_export(self):
        r = self._run("fresh", version="0.0.1", verify_rc="1")
        self.assertNotEqual(0, r.returncode, r.stdout + r.stderr)
        self.assertEqual("", self.github_env.read_text(),
                         "RELEASE_ID must never be exported when verify_appcast.py fails")

    def test_stale_draft_and_published_releases_refuse_without_delete(self):
        for scenario in ("stale_draft", "intervening_published", "published_page2"):
            with self.subTest(scenario=scenario):
                r = self._run(scenario, version="0.0.1-alpha.11")
                self.assertNotEqual(0, r.returncode, scenario + ": " + r.stdout + r.stderr)
                self.assertIn("::error::", r.stdout + r.stderr)
                calls = self._calls()
                self.assertFalse(any("DELETE" in c for c in calls), f"{scenario}: DELETE is forbidden")
                self.assertFalse(any(c[:2] == ["release", "create"] for c in calls))
                self.assertEqual("", self.github_env.read_text())

    def test_post_create_races_and_malformed_or_empty_listings_fail_closed(self):
        for scenario in ("published_after_create", "duplicate_drafts_after_create",
                         "empty_ok", "whitespace_ok", "null_element", "empty_object", "list_error"):
            with self.subTest(scenario=scenario):
                r = self._run(scenario, version="0.0.1-alpha.11")
                self.assertNotEqual(0, r.returncode, scenario + ": " + r.stdout + r.stderr)
                self.assertIn("::error::", r.stdout + r.stderr)
                self.assertFalse(any("DELETE" in c for c in self._calls()))
                self.assertEqual("", self.github_env.read_text())
