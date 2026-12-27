#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Signing identity choice of the companion builds (scripts/codesign_identity.sh), with a fake `security`."""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import companion_freshness as cf  # noqa: E402

HELPER = ROOT / "scripts/codesign_identity.sh"
UPDATER_CORE = "tools/tablet/OPDUpdater/OPDUpdaterCore.swift"
BUILD_SCRIPTS = (
    "tools/tablet/OPDTouchControl/build_and_install.sh",
    "tools/tablet/OPDPenBridge/build_and_install.sh",
    "scripts/package_companions.sh",
    "tools/tablet/OPDUnlock/build_and_install.sh",
    "tools/tablet/OPDInputMethod/build_and_install.sh",
    "tools/tablet/OPDUpdater/build_and_install.sh",
    "tools/tablet/OPDMark/build.sh",
)
OTHER_TEAM = "ZZZZZZZZZ1"


def project_team() -> str:
    m = re.search(r'expectedTeamID = "([A-Z0-9]+)"', (ROOT / UPDATER_CORE).read_text(encoding="utf-8"))
    assert m, f"no expectedTeamID in {UPDATER_CORE}"
    return m.group(1)


def sha1(n: int) -> str:
    return f"{n:040X}"


def identity_line(n: int, name: str) -> str:
    return f'  {n}) {sha1(n)} "{name}"'


class CodesignIdentityTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.tmp = Path(temp.name)
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        self.calls = self.tmp / "security-calls"
        self.team = project_team()
        self.other_devid = f"Developer ID Application: Example Other Company ({OTHER_TEAM})"
        self.project_devid = f"Developer ID Application: Example Project Maintainer ({self.team})"
        self.apple_dev = f"Apple Development: maintainer@example.invalid ({OTHER_TEAM})"

    def fake_security(self, lines: list[str], status: int = 0):
        listing = "\n".join(lines + [f"     {len(lines)} valid identities found"]) + "\n"
        (self.tmp / "identities").write_text(listing, encoding="utf-8")
        script = self.bin / "security"
        script.write_text(
            "#!/usr/bin/env bash\n"
            f'echo "$*" >> "{self.calls}"\n'
            f'cat "{self.tmp / "identities"}"\n'
            f"exit {status}\n",
            encoding="utf-8",
        )
        script.chmod(0o755)

    def env(self, env_id: str | None = None) -> dict[str, str]:
        env = {k: v for k, v in os.environ.items() if k != "OPD_CODESIGN_ID"}
        env["PATH"] = f"{self.bin}{os.pathsep}{env.get('PATH', '')}"
        if env_id is not None:
            env["OPD_CODESIGN_ID"] = env_id
        return env

    def run_helper(self, *, repo_root: Path = ROOT, env_id: str | None = None) -> tuple[list[str], str]:
        r = subprocess.run(
            ["bash", "-c", 'set -euo pipefail; source "$1"; opd_codesign_identity "$2"; '
             'printf "%s\\n%s\\n%s\\n" "$SIGN_ID" "$SIGN_DESC" "$SIGN_KIND"',
             "bash", str(HELPER), str(repo_root)],
            capture_output=True, text=True, env=self.env(env_id), timeout=30, check=False,
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.splitlines(), r.stderr

    def choose(self, **kwargs) -> tuple[str, str, str]:
        out, _ = self.run_helper(**kwargs)
        sign_id, desc, kind = out
        return sign_id, desc, kind

    def repo_with_core(self, text: str) -> Path:
        repo = self.tmp / f"repo{len(list(self.tmp.glob('repo*')))}"
        (repo / UPDATER_CORE).parent.mkdir(parents=True)
        (repo / UPDATER_CORE).write_bytes(text.encode("utf-8"))
        return repo

    def test_project_team_developer_id_wins_over_an_earlier_one(self):
        self.fake_security([identity_line(1, self.other_devid), identity_line(2, self.apple_dev),
                            identity_line(3, self.project_devid)])
        sign_id, desc, kind = self.choose()
        self.assertEqual((sign_id, kind), (sha1(3), "team"))
        self.assertIn(self.project_devid, desc)
        self.assertIn(f"team {self.team}", desc)

    def test_the_identity_is_its_sha1_so_renewed_certificates_with_one_name_stay_distinct(self):
        """During a renewal two valid identities of one team share a name; `codesign --sign <name>` is ambiguous."""
        self.fake_security([identity_line(1, self.project_devid), identity_line(2, self.project_devid)])
        self.assertEqual(self.choose()[:1], (sha1(1),))

    def test_names_with_quotes_and_team_ids_inside_the_name(self):
        quoted = f'Developer ID Application: Joe "JJ" Smith ({self.team})'
        self.fake_security([identity_line(1, self.other_devid), identity_line(2, quoted)])
        sign_id, desc, kind = self.choose()
        self.assertEqual((sign_id, kind), (sha1(2), "team"))
        self.assertIn(quoted, desc)
        # The team in parentheses inside another team's name is not that identity's team.
        reseller = f"Developer ID Application: Reseller of ({self.team}) ({OTHER_TEAM})"
        self.fake_security([identity_line(1, reseller), identity_line(2, self.project_devid)])
        self.assertEqual(self.choose()[0], sha1(2))

    def test_another_team_developer_id_when_the_project_team_has_none(self):
        self.fake_security([identity_line(1, self.apple_dev), identity_line(2, self.other_devid)])
        self.assertEqual(self.choose(), (sha1(2), f"{self.other_devid}, Developer ID Application (stable TCC identity)",
                                         "other"))

    def test_apple_development_without_any_developer_id(self):
        self.fake_security([identity_line(1, self.apple_dev)])
        self.assertEqual(self.choose(), (sha1(1), f"{self.apple_dev}, Apple Development (stable TCC identity)",
                                         "development"))

    def test_ad_hoc_without_identities_or_when_security_fails(self):
        self.fake_security([])
        self.assertEqual(self.choose(), ("-", "ad-hoc (fallback)", "ad-hoc"))
        self.fake_security([identity_line(1, self.project_devid)], status=1)
        self.assertEqual(self.choose()[0], sha1(1))
        self.fake_security([], status=1)
        self.assertEqual(self.choose(), ("-", "ad-hoc (fallback)", "ad-hoc"))

    def test_opd_codesign_id_is_used_as_given_without_asking_the_keychain(self):
        self.fake_security([identity_line(1, self.project_devid)])
        for value in ("-", self.other_devid, sha1(7)):
            out, err = self.run_helper(env_id=value, repo_root=self.tmp / "missing")
            self.assertEqual(out, [value, "explicit (OPD_CODESIGN_ID)", "explicit"])
            self.assertEqual(err, "")
        self.assertFalse(self.calls.exists())

    def test_expected_team_id_declarations(self):
        self.fake_security([identity_line(1, self.other_devid), identity_line(2, self.project_devid)])
        for text in (
            f'    public static let expectedTeamID: String = "{self.team}"\n',
            f'    public static let expectedTeamID="{self.team}"\n',
            f'    // public static let expectedTeamID = "{OTHER_TEAM}"\n    static let expectedTeamID = "{self.team}"\n',
            f'    public static let expectedTeamID = "{self.team}"\r\n',
        ):
            with self.subTest(declaration=text):
                out, err = self.run_helper(repo_root=self.repo_with_core(text))
                self.assertEqual((out[0], out[2]), (sha1(2), "team"))
                self.assertEqual(err, "")

    def test_first_developer_id_with_a_warning_when_the_tree_has_no_expected_team(self):
        self.fake_security([identity_line(1, self.other_devid), identity_line(2, self.project_devid)])
        for repo in (self.repo_with_core("public enum OPDUpdaterConstants {}\n"),
                     self.repo_with_core(f'// static let expectedTeamID = "{self.team}"\n'),
                     self.tmp / "missing"):
            with self.subTest(repo=repo):
                out, err = self.run_helper(repo_root=repo)
                self.assertEqual((out[0], out[2]), (sha1(1), "other"))
                self.assertIn("WARNING: no 'static let expectedTeamID", err)

    def test_build_scripts_take_the_identity_from_the_helper(self):
        for rel in BUILD_SCRIPTS:
            text = (ROOT / rel).read_text(encoding="utf-8")
            with self.subTest(script=rel):
                self.assertIn("scripts/codesign_identity.sh", text)
                self.assertRegex(text, r"\n *opd_codesign_identity \"\$(REPO_ROOT|ROOT)\"\n")
                self.assertNotIn("find-identity", text)

    def test_freshness_repacks_only_with_an_identity_opd_updater_accepts(self):
        """companion_freshness sync --if-developer-id repacks the tracked kits only when package_companions.sh would sign
        them with the team's Developer ID or an explicit OPD_CODESIGN_ID other than ad-hoc."""
        cases = (
            ([identity_line(1, self.other_devid), identity_line(2, self.project_devid)], None, True),
            ([identity_line(1, self.other_devid), identity_line(2, self.apple_dev)], None, False),
            ([], None, False),
            ([identity_line(1, self.other_devid)], sha1(9), True),
            ([identity_line(1, self.other_devid)], self.other_devid, True),
            ([identity_line(1, self.project_devid)], "-", False),
        )
        for lines, env_id, expected in cases:
            self.fake_security(lines)
            with self.subTest(identities=lines, env_id=env_id), \
                    mock.patch.dict(os.environ, self.env(env_id), clear=True), \
                    mock.patch.object(cf.sys, "platform", "darwin"):
                self.assertIs(cf.has_developer_id_identity(ROOT), expected)


if __name__ == "__main__":
    unittest.main()
