#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/collab_guard.py and collaboration workflows."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import check_pr_hygiene as hygiene  # noqa: E402
import collab_guard as cg  # noqa: E402


class TestClaimCommandParsing(unittest.TestCase):
    def test_claim_unclaimed_issue(self) -> None:
        res = cg.evaluate_claim_comment(
            {
                "body": "/claim 正在排查 BT 监督超时，预计今晚开 Draft PR",
                "author": "devA",
                "author_association": "CONTRIBUTOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 266,
                "assignees": [],
                "labels": ["bug", "area:bluetooth"],
            }
        )
        self.assertTrue(res["handled"])
        self.assertEqual(res["action"], "claim")
        self.assertEqual(res["assignees_to_add"], ["devA"])
        self.assertEqual(res["labels_to_add"], [cg.LABEL_IN_PROGRESS])
        self.assertEqual(res["labels_to_remove"], [])
        self.assertEqual(res["new_marker_claimer"], "devA")
        self.assertEqual(res["new_marker_claimers"], ["devA"])
        self.assertEqual(res["new_marker_mode"], "in-progress")
        self.assertIn("Refs #266", res["comment"])
        self.assertIn(cg.CLAIM_STATE_MARKER_PREFIX, res["comment"])

    def test_claim_allowed_on_auto_triaged_issue_without_status_label(self) -> None:
        """Auto-assigned domain owners (issue-triage.yml) without status:* must NOT block /claim."""
        res = cg.evaluate_claim_comment(
            {
                "body": "/claim 我来跟进这个 Vulkan 窗口黑屏问题",
                "author": "devB",
                "author_association": "CONTRIBUTOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 267,
                "assignees": ["Songyt1110"],
                "labels": ["bug", "area:gpu"],
            }
        )
        self.assertTrue(res["handled"])
        self.assertEqual(res["action"], "claim")
        self.assertEqual(res["assignees_to_add"], ["devB"])
        self.assertEqual(res["labels_to_add"], [cg.LABEL_IN_PROGRESS])
        self.assertEqual(res["new_marker_claimers"], ["devB"])
        self.assertIn("@Songyt1110", res["comment"])

        # Once devB claimed it (status:in-progress + marker_claimers=['devB']), devC is blocked
        blocked = cg.evaluate_claim_comment(
            {
                "body": "/claim",
                "author": "devC",
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 267,
                "assignees": ["Songyt1110", "devB"],
                "labels": ["bug", "area:gpu", cg.LABEL_IN_PROGRESS],
                "marker_claimers": ["devB"],
                "marker_mode": "in-progress",
            }
        )
        self.assertEqual(blocked["action"], "conflict")
        self.assertIn("@devB", blocked["comment"])

        # When devB unclaims, status:in-progress is cleared and Songyt1110 remains as triage owner
        unclaimed = cg.evaluate_claim_comment(
            {
                "body": "/unclaim",
                "author": "devB",
                "author_association": "CONTRIBUTOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 267,
                "assignees": ["Songyt1110", "devB"],
                "labels": ["bug", "area:gpu", cg.LABEL_IN_PROGRESS],
                "marker_claimers": ["devB"],
                "marker_mode": "in-progress",
            }
        )
        self.assertEqual(unclaimed["action"], "unclaim")
        self.assertEqual(unclaimed["assignees_to_remove"], ["devB"])
        self.assertEqual(unclaimed["labels_to_remove"], [cg.LABEL_IN_PROGRESS])
        self.assertEqual(unclaimed["new_marker_claimers"], [])

    def test_manual_ui_reassignment_prunes_unassigned_claimer_but_keeps_external(self) -> None:
        # 1) devA claimed & was assigned on GitHub, then maintainer reassigned devA -> devB in UI
        res_b = cg.evaluate_claim_comment(
            {
                "body": "/unclaim",
                "author": "devB",
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 210,
                "assignees": ["devB"],
                "labels": [cg.LABEL_IN_PROGRESS],
                "marker_claimers": ["devA"],
                "marker_assigned_claimers": ["devA"],
                "marker_mode": "in-progress",
            }
        )
        # devA is pruned because devA was in assigned_claimers but removed from assignees -> devB is true holder
        self.assertEqual(res_b["action"], "unclaim")
        self.assertEqual(res_b["assignees_to_remove"], ["devB"])
        self.assertEqual(res_b["labels_to_remove"], [cg.LABEL_IN_PROGRESS])

        # Removed devA can no longer /unclaim devB's issue
        res_a_denied = cg.evaluate_claim_comment(
            {
                "body": "/unclaim",
                "author": "devA",
                "author_association": "CONTRIBUTOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 210,
                "assignees": ["devB"],
                "labels": [cg.LABEL_IN_PROGRESS],
                "marker_claimers": ["devA"],
                "marker_assigned_claimers": ["devA"],
                "marker_mode": "in-progress",
            }
        )
        self.assertEqual(res_a_denied["action"], "denied_unclaim")

        # 2) External contributor (NOT in marker_assigned_claimers) stays protected even with triage assignee
        res_ext = cg.evaluate_claim_comment(
            {
                "body": "/claim",
                "author": "devC",
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 211,
                "assignees": ["Songyt1110"],
                "labels": [cg.LABEL_IN_PROGRESS],
                "marker_claimers": ["extUser"],
                "marker_assigned_claimers": [],
                "marker_mode": "in-progress",
            }
        )
        self.assertEqual(res_ext["action"], "conflict")
        self.assertIn("@extUser", res_ext["comment"])

        # 3) stamp_assigned_claimers_in_comment stamps only live GitHub assignees
        raw_comment = f"{cg.format_claim_state_marker(['extUser', 'devA'], 'in-progress')}\nhello"
        stamped = cg.stamp_assigned_claimers_in_comment(raw_comment, ["devA", "Songyt1110"])
        parsed = cg.extract_claim_state_from_comments(
            [{"author": "github-actions[bot]", "user_type": "Bot", "body": stamped}]
        )
        self.assertEqual(
            parsed,
            {"claimers": ["extUser", "devA"], "claimer": "extUser", "assigned_claimers": ["devA"], "mode": "in-progress"},
        )

    def test_stale_marker_ignored_when_status_labels_cleared_in_ui(self) -> None:
        """Manual UI unassign + label removal must not leave a ghost claim blocking future /claim."""
        res = cg.evaluate_claim_comment(
            {
                "body": "/claim",
                "author": "devNew",
                "author_association": "CONTRIBUTOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 201,
                "assignees": [],
                "labels": ["bug"],  # no status:* label!
                "marker_claimers": ["ghostUser"],
                "marker_mode": "in-progress",
            }
        )
        self.assertEqual(res["action"], "claim")
        self.assertEqual(res["assignees_to_add"], ["devNew"])
        self.assertEqual(res["new_marker_claimers"], ["devNew"])

    def test_co_holder_claim_preserves_existing_external_marker(self) -> None:
        res = cg.evaluate_claim_comment(
            {
                "body": "/claim 同步改为开发中",
                "author": "devB",
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 202,
                "assignees": ["devB"],
                "labels": [cg.LABEL_INVESTIGATING],
                "marker_claimers": ["extA", "devB"],
                "marker_mode": "investigating",
            }
        )
        self.assertEqual(res["action"], "claim")
        self.assertEqual(res["new_marker_claimers"], ["extA", "devB"])
        self.assertEqual(res["labels_to_add"], [cg.LABEL_IN_PROGRESS])
        self.assertEqual(res["labels_to_remove"], [cg.LABEL_INVESTIGATING])

    def test_manual_ui_co_holders_preserved_on_promote_and_partial_unclaim(self) -> None:
        # Manual UI claim: two assignees + status:investigating, no prior bot marker
        promoted = cg.evaluate_claim_comment(
            {
                "body": "/claim 开始写补丁",
                "author": "devA",
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 203,
                "assignees": ["devA", "devB"],
                "labels": [cg.LABEL_INVESTIGATING],
            }
        )
        self.assertEqual(promoted["action"], "claim")
        self.assertEqual(promoted["new_marker_claimers"], ["devA", "devB"])
        self.assertEqual(promoted["new_marker_mode"], "in-progress")

        # Partial self-unclaim on manual-UI co-holder issue preserves devB in marker & non-empty mode
        partial_self = cg.evaluate_claim_comment(
            {
                "body": "/unclaim",
                "author": "devA",
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 203,
                "assignees": ["devA", "devB"],
                "labels": [cg.LABEL_IN_PROGRESS],
            }
        )
        self.assertEqual(partial_self["action"], "unclaim")
        self.assertEqual(partial_self["assignees_to_remove"], ["devA"])
        self.assertEqual(partial_self["labels_to_remove"], [])
        self.assertEqual(partial_self["new_marker_claimers"], ["devB"])
        self.assertEqual(partial_self["new_marker_mode"], "in-progress")

        # Partial maintainer unclaim on manual-UI co-holder issue preserves devB in marker & mode
        partial_maint = cg.evaluate_claim_comment(
            {
                "body": "/unclaim @devA",
                "author": "GuangYiDing",
                "author_association": "OWNER",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 203,
                "assignees": ["devA", "devB"],
                "labels": [cg.LABEL_INVESTIGATING],
            }
        )
        self.assertEqual(partial_maint["action"], "unclaim")
        self.assertEqual(partial_maint["assignees_to_remove"], ["devA"])
        self.assertEqual(partial_maint["labels_to_remove"], [])
        self.assertEqual(partial_maint["new_marker_claimers"], ["devB"])
        self.assertEqual(partial_maint["new_marker_mode"], "investigating")

    def test_investigate_then_promote_to_claim(self) -> None:
        inv = cg.evaluate_claim_comment(
            {
                "body": "/investigate 先逆向一下固件事件",
                "author": "devA",
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 269,
                "assignees": [],
                "labels": [],
            }
        )
        self.assertEqual(inv["action"], "investigate")
        self.assertEqual(inv["labels_to_add"], [cg.LABEL_INVESTIGATING])
        self.assertEqual(inv["labels_to_remove"], [])

        promoted = cg.evaluate_claim_comment(
            {
                "body": "/claim 已定位根因，开始写补丁",
                "author": "DevA",  # case-insensitive match
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 269,
                "assignees": ["devA"],
                "labels": [cg.LABEL_INVESTIGATING],
                "marker_claimers": ["devA"],
                "marker_mode": "investigating",
            }
        )
        self.assertEqual(promoted["action"], "claim")
        self.assertEqual(promoted["assignees_to_add"], [])
        self.assertEqual(promoted["labels_to_add"], [cg.LABEL_IN_PROGRESS])
        self.assertEqual(promoted["labels_to_remove"], [cg.LABEL_INVESTIGATING])

    def test_conflict_blocks_stealing_from_manual_claim_or_external_marker(self) -> None:
        # 1) Manually assigned + status:in-progress (no bot marker)
        res1 = cg.evaluate_claim_comment(
            {
                "body": "/claim 我来改这个",
                "author": "devB",
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 267,
                "assignees": ["Songyt1110"],
                "labels": [cg.LABEL_IN_PROGRESS],
            }
        )
        self.assertTrue(res1["handled"])
        self.assertEqual(res1["action"], "conflict")
        self.assertEqual(res1["assignees_to_add"], [])
        self.assertEqual(res1["labels_to_add"], [])
        self.assertIn("@Songyt1110", res1["comment"])

        # 2) Held via external-contributor claim marker (no GitHub assignee)
        res2 = cg.evaluate_claim_comment(
            {
                "body": "/investigate",
                "author": "devC",
                "author_association": "NONE",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 268,
                "assignees": [],
                "labels": [cg.LABEL_IN_PROGRESS],
                "marker_claimers": ["externalDev"],
                "marker_mode": "in-progress",
            }
        )
        self.assertEqual(res2["action"], "conflict")
        self.assertIn("@externalDev", res2["comment"])

    def test_unclaim_punctuation_and_authorization_guards(self) -> None:
        # Non-maintainer CANNOT strip orphan status:* labels on unassigned issues
        denied_orphan = cg.evaluate_claim_comment(
            {
                "body": "/unclaim",
                "author": "randomUser",
                "author_association": "NONE",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 100,
                "assignees": [],
                "labels": [cg.LABEL_IN_PROGRESS],
            }
        )
        self.assertEqual(denied_orphan["action"], "denied_unclaim")
        self.assertEqual(denied_orphan["labels_to_remove"], [])

        # Maintainer CAN clear orphan status:* labels on unassigned issues
        cleared_orphan = cg.evaluate_claim_comment(
            {
                "body": "/unclaim",
                "author": "GuangYiDing",
                "author_association": "OWNER",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 100,
                "assignees": [],
                "labels": [cg.LABEL_IN_PROGRESS],
            }
        )
        self.assertEqual(cleared_orphan["action"], "unclaim")
        self.assertEqual(cleared_orphan["labels_to_remove"], [cg.LABEL_IN_PROGRESS])

        # Trailing CJK/ASCII punctuation after @target MUST still target @devA (never self-unclaim!)
        cjk_punct = cg.evaluate_claim_comment(
            {
                "body": "/unclaim @devA，超过7天无进展",
                "author": "GuangYiDing",
                "author_association": "OWNER",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 100,
                "assignees": ["GuangYiDing", "devA"],
                "labels": [cg.LABEL_IN_PROGRESS],
                "marker_claimers": ["GuangYiDing", "devA"],
            }
        )
        self.assertEqual(cjk_punct["action"], "unclaim")
        self.assertEqual(cjk_punct["assignees_to_remove"], ["devA"])
        self.assertEqual(cjk_punct["new_marker_claimers"], ["GuangYiDing"])

        # Malformed @target must NOT silently fall through to self-unclaim
        bad_target = cg.evaluate_claim_comment(
            {
                "body": "/unclaim @@@bad!!",
                "author": "GuangYiDing",
                "author_association": "OWNER",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 100,
                "assignees": ["GuangYiDing"],
                "labels": [cg.LABEL_IN_PROGRESS],
            }
        )
        self.assertEqual(bad_target["action"], "invalid_target")
        self.assertEqual(bad_target["assignees_to_remove"], [])

        # External user cannot unclaim someone else
        denied = cg.evaluate_claim_comment(
            {
                "body": "/unclaim @devA, stale",
                "author": "randomUser",
                "author_association": "NONE",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 100,
                "assignees": ["devA"],
                "labels": [cg.LABEL_IN_PROGRESS],
            }
        )
        self.assertEqual(denied["action"], "denied_unclaim")
        self.assertEqual(denied["assignees_to_remove"], [])

        # Maintainer bare /unclaim asks for explicit @user to avoid accidents
        need_target = cg.evaluate_claim_comment(
            {
                "body": "/unclaim",
                "author": "GuangYiDing",
                "author_association": "OWNER",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 100,
                "assignees": ["devA"],
                "labels": [cg.LABEL_IN_PROGRESS],
            }
        )
        self.assertEqual(need_target["action"], "need_explicit_target")
        self.assertEqual(need_target["assignees_to_remove"], [])

    def test_strip_code_and_quotes_handles_inline_triple_backticks_and_nested_lang(self) -> None:
        # 1) Single-line inline triple backtick must NOT swallow a real /claim on next line
        inline_then_claim = cg.evaluate_claim_comment(
            {
                "body": "```/claim```\n/claim 真正认领",
                "author": "devA",
                "author_association": "CONTRIBUTOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 55,
                "assignees": [],
                "labels": [],
            }
        )
        self.assertTrue(inline_then_claim["handled"])
        self.assertEqual(inline_then_claim["action"], "claim")

        # 2) ```python inside an open fenced block must NOT close the fence early
        nested_fence = cg.evaluate_claim_comment(
            {
                "body": "```markdown\n```python\n/claim\n```\n普通说明",
                "author": "devA",
                "author_association": "CONTRIBUTOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 56,
                "assignees": [],
                "labels": [],
            }
        )
        self.assertFalse(nested_fence["handled"])

    def test_ignores_quoted_fenced_bot_pr_closed_and_none_list_items(self) -> None:
        quoted = cg.evaluate_claim_comment(
            {
                "body": "> 请评论 /claim 认领\n```\n/claim\n```\n普通回复",
                "author": "devA",
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 10,
                "assignees": [None],
                "labels": [None],
            }
        )
        self.assertFalse(quoted["handled"])

        # None items in assignees/labels must never turn into literal "None"
        clean_claim = cg.evaluate_claim_comment(
            {
                "body": "/claim",
                "author": "devA",
                "author_association": "CONTRIBUTOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": "not-a-number",
                "assignees": [None, ""],
                "labels": [None],
            }
        )
        self.assertEqual(clean_claim["action"], "claim")
        self.assertNotIn("Refs #0", clean_claim["comment"])
        self.assertIn("Refs #<Issue编号>", clean_claim["comment"])

        # Bot comment must NOT trigger
        bot = cg.evaluate_claim_comment(
            {
                "body": "/claim",
                "author": "github-actions[bot]",
                "author_association": "NONE",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 10,
                "assignees": [],
                "labels": [],
            }
        )
        self.assertFalse(bot["handled"])

        # PR comment returns ignored_pr
        pr_res = cg.evaluate_claim_comment(
            {
                "body": "/claim",
                "author": "devA",
                "author_association": "COLLABORATOR",
                "is_pull_request": True,
                "issue_state": "open",
                "issue_number": 280,
                "assignees": [],
                "labels": [],
            }
        )
        self.assertEqual(pr_res["action"], "ignored_pr")

        # Closed issue returns ignored_closed
        closed_res = cg.evaluate_claim_comment(
            {
                "body": "/claim",
                "author": "devA",
                "author_association": "COLLABORATOR",
                "is_pull_request": False,
                "issue_state": "closed",
                "issue_number": 12,
                "assignees": [],
                "labels": [],
            }
        )
        self.assertEqual(closed_res["action"], "ignored_closed")

    def test_extract_claim_state_trusts_only_github_actions_bot(self) -> None:
        m1 = cg.format_claim_state_marker(["alice"], "in-progress")
        m2 = cg.format_claim_state_marker(["bob"], "investigating")
        spoof_human = cg.format_claim_state_marker(["mallory"], "in-progress")
        spoof_other_bot = cg.format_claim_state_marker(["thirdparty"], "in-progress")
        state = cg.extract_claim_state_from_comments(
            [
                {"author": "github-actions[bot]", "user_type": "Bot", "body": f"{m1}\nclaimed"},
                {"author": "github-actions[bot]", "user_type": "Bot", "body": f"{m2}\ninvestigating"},
                {"author": "mallory", "user_type": "User", "body": f"{spoof_human}\nspoofed!"},
                {"author": "some-other[bot]", "user_type": "Bot", "body": f"{spoof_other_bot}\nspoofed!"},
            ]
        )
        self.assertEqual(
            state,
            {"claimers": ["bob"], "claimer": "bob", "assigned_claimers": [], "mode": "investigating"},
        )

    def test_sanitizes_markdown_html_backslashes_mentions_and_truncates_safely(self) -> None:
        res = cg.evaluate_claim_comment(
            {
                "body": "/claim <script>alert(1)</script> `[evil](https://x)` a \\| b ping @victim",
                "author": "devA",
                "author_association": "CONTRIBUTOR",
                "is_pull_request": False,
                "issue_state": "open",
                "issue_number": 50,
                "assignees": [],
                "labels": [],
            }
        )
        self.assertNotIn("<script>", res["comment"])
        self.assertIn("&lt;script&gt;", res["comment"])
        self.assertNotIn("[evil]", res["comment"])
        # Backslash escaped before pipe so literal `\|` cannot break GFM table cells
        self.assertIn("a \\\\\\| b", res["comment"])
        # @mention neutralized in untrusted note
        self.assertNotIn("ping @victim", res["comment"])
        # Truncation happens before escaping, so entities are never split mid-token
        trunc = cg._sanitize_md_inline("<" * 20, max_len=10)
        self.assertTrue(trunc.endswith("..."))
        self.assertEqual(trunc.count("&lt;"), 7)
        # Bare string passed to _clean_str_list must not split into characters
        self.assertEqual(cg._clean_str_list("devA"), [])


class TestPrOverlapDetection(unittest.TestCase):
    def test_detects_cross_dev_overlap_and_sanitizes_pipes_and_urls(self) -> None:
        current = {
            "number": 300,
            "author": "devB",
            "title": "fix(wifi): ring guard",
            "draft": True,
            "files": [
                "board/opd2515/package/Opd2515Wifi.cpp",
                "board/opd2515/package/Opd2515WifiProto.h",
                "scripts/preflight_audit.py",
                "docs/LESSONS_LEARNED.md",
                None,
            ],
        }
        others = [
            {
                "number": 300,
                "author": "devB",
                "title": "self",
                "draft": True,
                "html_url": "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/300",
                "files": ["board/opd2515/package/Opd2515Wifi.cpp"],
            },
            {
                "number": 299,
                "author": "DevB",
                "title": "stacked PR by same author",
                "draft": False,
                "html_url": "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/299",
                "files": ["board/opd2515/package/Opd2515Wifi.cpp"],
            },
            {
                "number": 298,
                "author": "devC",
                "title": "test(audio): register new host test",
                "draft": False,
                "html_url": "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/298",
                "files": ["scripts/preflight_audit.py", "docs/LESSONS_LEARNED.md"],
            },
            {
                "number": 280,
                "author": "Songyt1110",
                "title": "fix(wifi): 60Hz | 120Hz ring guard",
                "draft": False,
                "html_url": "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/280",
                "files": [
                    "board/opd2515/package/Opd2515Wifi.cpp",
                    "board/opd2515/package/Opd2515WifiProto.h",
                ],
            },
            # Duplicate pagination entry for #280 must be deduplicated
            {
                "number": 280,
                "author": "Songyt1110",
                "title": "fix(wifi): 60Hz | 120Hz ring guard",
                "draft": False,
                "html_url": "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/280",
                "files": [
                    "board/opd2515/package/Opd2515Wifi.cpp",
                    "board/opd2515/package/Opd2515WifiProto.h",
                ],
            },
            {
                "number": 285,
                "author": "Aminark",
                "title": "wip(wifi): <img src=x> [link](http://evil)",
                "draft": True,
                "html_url": "https://evil.example/pull/1)(https://bad",
                "files": ["board/opd2515/package/Opd2515Wifi.cpp"],
            },
        ]

        res = cg.detect_pr_overlaps(current, others)
        self.assertTrue(res["has_overlap"])
        self.assertEqual(res["overlap_count"], 2)
        self.assertEqual([o["number"] for o in res["overlaps"]], [280, 285])

        md = cg.render_overlap_comment(res)
        self.assertIn(cg.OVERLAP_COMMENT_MARKER, md)
        self.assertIn("60Hz \\| 120Hz", md)
        self.assertNotIn("<img", md)
        self.assertNotIn("[link]", md)
        self.assertNotIn("evil.example", md)
        self.assertTrue(md.endswith("\n"))

        res_inc = cg.detect_pr_overlaps(current, others, include_same_author=True)
        self.assertEqual([o["number"] for o in res_inc["overlaps"]], [280, 285, 299])

    def test_render_resolved_overlap_comment_has_trailing_newline(self) -> None:
        res = cg.detect_pr_overlaps(
            {"number": 301, "author": "devA", "title": "t", "draft": False, "files": ["a.py"]},
            [{"number": 302, "author": "devB", "title": "t2", "draft": False, "files": ["b.py"]}],
        )
        self.assertFalse(res["has_overlap"])
        md = cg.render_overlap_comment(res)
        self.assertIn(cg.OVERLAP_COMMENT_MARKER, md)
        self.assertIn("已解除", md)
        self.assertTrue(md.endswith("\n"))

    def test_cli_roundtrip_both_subcommands(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            meta = tdp / "meta.json"
            comments = tdp / "comments.json"
            out = tdp / "out.json"
            meta.write_text(
                json.dumps(
                    {
                        "body": "/claim",
                        "author": "dev2",
                        "author_association": "NONE",
                        "is_pull_request": False,
                        "issue_state": "open",
                        "issue_number": 99,
                        "assignees": [],
                        "labels": [cg.LABEL_IN_PROGRESS],
                    }
                ),
                encoding="utf-8",
            )
            comments.write_text(
                json.dumps(
                    [
                        {
                            "author": "github-actions[bot]",
                            "user_type": "Bot",
                            "body": cg.format_claim_state_marker(["dev1"], "in-progress"),
                        }
                    ]
                ),
                encoding="utf-8",
            )
            subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "scripts/collab_guard.py"),
                    "parse-claim",
                    "--meta",
                    str(meta),
                    "--comments",
                    str(comments),
                    "--json-out",
                    str(out),
                ],
                check=True,
            )
            parsed = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(parsed["action"], "conflict")

            cur = tdp / "cur.json"
            oth = tdp / "oth.json"
            ov_out = tdp / "ov.json"
            ov_md = tdp / "ov.md"
            cur.write_text(
                json.dumps({"number": 10, "author": "a", "title": "t", "draft": False, "files": ["x.cpp"]}),
                encoding="utf-8",
            )
            oth.write_text(
                json.dumps(
                    [
                        {
                            "number": 11,
                            "author": "b",
                            "title": "t2",
                            "draft": True,
                            "html_url": "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/11",
                            "files": ["x.cpp"],
                        }
                    ]
                ),
                encoding="utf-8",
            )
            subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "scripts/collab_guard.py"),
                    "check-overlap",
                    "--current-pr",
                    str(cur),
                    "--other-prs",
                    str(oth),
                    "--json-out",
                    str(ov_out),
                    "--comment-out",
                    str(ov_md),
                ],
                check=True,
            )
            self.assertTrue(json.loads(ov_out.read_text(encoding="utf-8"))["has_overlap"])
            self.assertIn(cg.OVERLAP_COMMENT_MARKER, ov_md.read_text(encoding="utf-8"))

            # Verify stamp-marker CLI subcommand roundtrip
            stamp_md = tdp / "stamp.md"
            stamp_assignees = tdp / "assignees.json"
            stamp_md.write_text(
                f"{cg.format_claim_state_marker(['extUser', 'devA'], 'in-progress')}\nbody\n",
                encoding="utf-8",
            )
            stamp_assignees.write_text(json.dumps(["devA", "Songyt1110"]), encoding="utf-8")
            subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "scripts/collab_guard.py"),
                    "stamp-marker",
                    "--comment",
                    str(stamp_md),
                    "--assignees",
                    str(stamp_assignees),
                ],
                check=True,
            )
            stamped_state = cg.extract_claim_state_from_comments(
                [{"author": "github-actions[bot]", "user_type": "Bot", "body": stamp_md.read_text(encoding="utf-8")}]
            )
            self.assertEqual(stamped_state["assigned_claimers"], ["devA"])

    def test_workflow_security_and_hygiene_gate_c_invariants(self) -> None:
        wf = ROOT / ".github/workflows/issue-claim.yml"
        self.assertTrue(wf.is_file(), "Missing .github/workflows/issue-claim.yml")
        text = wf.read_text(encoding="utf-8")
        non_comment = "\n".join(ln for ln in text.splitlines() if not ln.lstrip().startswith("#"))
        self.assertIn("issue_comment:", non_comment)
        self.assertIn("ref: ${{ github.event.repository.default_branch }}", non_comment)
        self.assertIn("persist-credentials: false", non_comment)
        # Never interpolate untrusted comment body into run: or script: blocks
        self.assertNotRegex(non_comment, r"(?:run|script):[\s\S]*\$\{\{\s*github\.event\.comment\.body\s*\}\}")
        self.assertIn("scripts/collab_guard.py", non_comment)
        # removeLabel must only ignore 404, rethrowing non-404 API errors
        self.assertIn("err.status !== 404", non_comment)
        # Unified rollback scope must track & restore labels + requested assignees across Steps 1-3
        self.assertIn("stamp-marker", non_comment)
        self.assertIn("addedLabels", non_comment)
        self.assertIn("removedAssignees", non_comment)
        self.assertIn("requestedAdd", non_comment)
        self.assertIn("requestedRemove", non_comment)
        # Ensure rollback catch occurs AFTER createComment (wrapping Steps 1-3, not only createComment)
        self.assertLess(non_comment.index("Step 1:"), non_comment.index("createComment"))
        self.assertLess(non_comment.index("createComment"), non_comment.index("removedAssignees.length > 0"))

        # pr-policy.yml overlap job must have isolated concurrency, bot check, previous_filename, and truncation accounting
        pr_wf = (ROOT / ".github/workflows/pr-policy.yml").read_text(encoding="utf-8")
        self.assertIn("group: pr-policy-${{ github.event.pull_request.number }}", pr_wf)
        self.assertIn("group: pr-overlap-${{ github.event.pull_request.number }}", pr_wf)
        self.assertIn("previous_filename", pr_wf)
        self.assertIn("github-actions[bot]", pr_wf)
        self.assertIn("allCandidates.length - candidateOthers.length", pr_wf)
        self.assertIn("skippedOthers === 0", pr_wf)
        self.assertIn("scripts/collab_guard.py", pr_wf)

        # check_pr_hygiene.py must trigger Gate C on issue-claim.yml-only PRs & mark collab_guard.py high-risk
        self.assertTrue(hygiene._needs_gate_c([("M", ".github/workflows/issue-claim.yml")]))
        self.assertIn("scripts/collab_guard.py", hygiene.HIGH_RISK_PATHS)


if __name__ == "__main__":
    unittest.main()
