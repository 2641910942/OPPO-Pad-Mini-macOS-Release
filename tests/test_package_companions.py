#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-side release packaging tests with synthetic kit build commands."""
from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FILES = (
    "LICENSE", "THIRD_PARTY_NOTICES.md", "efi/LICENSE", "efi/UniXNU.efi",
    "efi/DarwinBoot.efi", "efi/unixnu.toml.template",
    "companion/OPDTouchControl.app.tar.zst", "companion/OPDCamera-kit.tar.zst",
    "companion/OPDUnlock-kit.tar.zst", "companion/opd-hw-check.tar.zst",
    "companion/OPDPenBridge-kit.tar.zst",
)
TOUCH = FILES[6]
UNLOCK = FILES[8]


class CompanionPackagingTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.repo = Path(temp.name)
        self.releases = self.repo / "releases"
        for rel in ("scripts/package_companions.sh", "scripts/codesign_identity.sh",
                    "tools/tablet/OPDUpdater/OPDUpdaterCore.swift"):
            self.write(rel, (ROOT / rel).read_text(encoding="utf-8"))
        self.write("bin/zstd", '#!/usr/bin/env bash\ncat > "${@: -1}"\n', executable=True)
        # The keychain is never read: a fake `security` lists no signing identity unless a test lists some.
        self.write("bin/security", "#!/usr/bin/env bash\necho '     0 valid identities found'\n", executable=True)
        self.write("tools/tablet/OPDTouchControl/build_and_install.sh",
                   'mkdir -p "$1/OPDTouchControl.app"\nprintf "fresh app" > "$1/OPDTouchControl.app/fixture"\n')
        self.write("tools/tablet/OPDUnlock/build_and_install.sh",
                   'if [[ "${FAIL_UNLOCK:-}" == 1 ]]; then exit 9; fi\n'
                   'mkdir -p "$1/OPDUnlockPlugin.bundle"\ntouch "$1/opd-unlockd" "$1/opd-unlock-ctl"\n')
        for name in ("org.unixnu.opd-unlockd.plist", "restore_authdb.sh"):
            self.write(f"tools/tablet/OPDUnlock/{name}", "fixture\n")
        for name in FILES:
            self.write(f"releases/{name}", f"previous {name}\n")
        self.write("releases/SHA256SUMS.txt", self.expected_sums())

    def write(self, name, content, executable=False):
        path = self.repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8", newline="\n")
        if executable:
            path.chmod(0o755)

    def expected_sums(self):
        return "".join(f"{hashlib.sha256((self.releases / rel).read_bytes()).hexdigest()}  {rel}\n" for rel in FILES)

    def pack(self, *, fail_unlock=False, only="touchcontrol,unlock", env_id="-"):
        env = {k: v for k, v in os.environ.items() if k != "OPD_CODESIGN_ID"}
        if env_id is not None:
            env["OPD_CODESIGN_ID"] = env_id
        return subprocess.run(
            ["bash", "-c", f'export PATH="$PWD/bin:$PATH"; exec bash scripts/package_companions.sh --only {only}'],
            cwd=self.repo, env={**env, "FAIL_UNLOCK": "1" if fail_unlock else ""},
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30,
        )

    def snapshot(self):
        return {name: (self.releases / name).read_bytes() for name in (*FILES, "SHA256SUMS.txt")
                if (self.releases / name).is_file()}

    def test_failed_later_build_preserves_all_published_files(self):
        before = self.snapshot()
        result = self.pack(fail_unlock=True)
        self.assertEqual(result.returncode, 9, result.stdout + result.stderr)
        self.assertEqual(self.snapshot(), before)

    def test_failed_checksum_preserves_preexisting_publication(self):
        (self.releases / "efi/LICENSE").unlink()
        before = self.snapshot()
        result = self.pack()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.snapshot(), before)

    def test_success_replaces_only_selected_kits_and_updates_checksums(self):
        before = self.snapshot()
        result = self.pack()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        after = self.snapshot()
        for name in FILES:
            if name in (TOUCH, UNLOCK):
                self.assertNotEqual(after[name], before[name])
            else:
                self.assertEqual(after[name], before[name])
        with tarfile.open(self.releases / TOUCH) as tf:
            self.assertIn("OPDTouchControl.app/fixture", tf.getnames())
        checksums = {
            line[66:]: line[:64] for line in after["SHA256SUMS.txt"].decode().splitlines()
            if not line.startswith("#")
        }
        self.assertEqual(checksums, {name: hashlib.sha256(after[name]).hexdigest() for name in FILES})
        self.assertEqual(list(self.releases.glob(".opd-companions.*")), [])

    def fake_hw_check_build(self, *identities):
        """Fake `security` listing the given identity names (SHA-1 1, 2, ...), and codesign/xcrun/clang for opd-hw-check;
        codesign logs the identity it is given."""
        lines = "".join(f"echo '  {n}) {str(n) * 40} \"{name}\"'\n" for n, name in enumerate(identities, 1))
        self.write("bin/security", f"#!/usr/bin/env bash\n{lines}echo '     {len(identities)} valid identities found'\n",
                   executable=True)
        self.signed = self.repo / "codesign.log"
        self.write("bin/codesign", f'#!/usr/bin/env bash\nprintf "%s\\n" "$3" >> "{self.signed}"\n', executable=True)
        self.write("bin/xcrun", "#!/usr/bin/env bash\necho /nonexistent-sdk\n", executable=True)
        self.write("bin/clang", '#!/usr/bin/env bash\nwhile [[ $# -gt 0 ]]; do [[ "$1" == -o ]] && : > "$2"; shift; done\n',
                   executable=True)
        self.write("tools/tablet/opd-hw-check.c", "int main(void) { return 0; }\n")

    def project_identity(self):
        team = re.search(r'expectedTeamID = "([A-Z0-9]+)"',
                         (ROOT / "tools/tablet/OPDUpdater/OPDUpdaterCore.swift").read_text(encoding="utf-8")).group(1)
        return f"Developer ID Application: Example Project Maintainer ({team})"

    def test_hw_check_is_signed_with_the_team_opd_updater_accepts(self):
        """With Developer IDs of two teams in the keychain, the kit is signed with the identity of expectedTeamID in
        OPDUpdaterCore.swift (by its SHA-1), not with the one listed first."""
        self.fake_hw_check_build("Developer ID Application: Example Other Company (ZZZZZZZZZ1)", self.project_identity())
        result = self.pack(only="hwcheck", env_id=None)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.signed.read_text(encoding="utf-8").splitlines(), ["2" * 40])

    def test_release_kits_are_not_signed_by_another_team(self):
        """Without the team's Developer ID, package_companions.sh stops before building rather than sign the kits with
        another team's identity, which opd-updater refuses; an explicit OPD_CODESIGN_ID is used as given."""
        self.fake_hw_check_build("Developer ID Application: Example Other Company (ZZZZZZZZZ1)",
                                 "Apple Development: maintainer@example.invalid (ZZZZZZZZZ1)")
        before = self.snapshot()
        self.assert_refused()
        self.assertEqual(self.snapshot(), before)

        result = self.pack(only="hwcheck", env_id="1" * 40)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.signed.read_text(encoding="utf-8").splitlines(), ["1" * 40])

    def assert_refused(self):
        result = self.pack(only="hwcheck", env_id=None)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("ERROR: not signing release kits", result.stderr)
        self.assertIn("OPD_CODESIGN_ID", result.stderr)
        self.assertFalse(self.signed.exists())

    def test_release_kits_are_not_signed_with_a_development_identity_or_ad_hoc_by_default(self):
        """An Apple Development identity alone, or an empty keychain, stops the packaging: opd-updater refuses both.
        Ad-hoc kits are built only when OPD_CODESIGN_ID is "-"."""
        before = self.snapshot()
        self.fake_hw_check_build("Apple Development: maintainer@example.invalid (ZZZZZZZZZ1)")
        self.assert_refused()
        self.fake_hw_check_build()
        self.assert_refused()
        self.assertEqual(self.snapshot(), before)

        result = self.pack(only="hwcheck", env_id="-")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.signed.read_text(encoding="utf-8").splitlines(), ["-"])

if __name__ == "__main__":
    unittest.main()
