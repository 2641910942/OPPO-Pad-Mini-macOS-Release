#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/sync_ai_model_policy.py and .github/ai_model_policy.json."""
from __future__ import annotations

import io
import json
import sys
import tempfile
import unittest
import urllib.error
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import sync_ai_model_policy as samp  # noqa: E402


SAMPLE_AA_PRIMARY_PAYLOAD = {
    "status": 200,
    "index_version": "AA Intelligence Index v4",
    "data": [
        # Anthropic: Opus 5.6 appears in Max, High, Medium, Non-reasoning -> must collapse into ONE flagship!
        {
            "name": "Claude Opus 5.6 (Max)",
            "slug": "claude-opus-5-6-max",
            "model_creator": {"name": "Anthropic", "slug": "anthropic"},
            "evaluations": {"artificial_analysis_intelligence_index": 82.4},
        },
        {
            "name": "Claude Opus 5.6 (High)",
            "slug": "claude-opus-5-6-high",
            "model_creator": {"name": "Anthropic", "slug": "anthropic"},
            "evaluations": {"artificial_analysis_intelligence_index": 80.1},
        },
        {
            "name": "Claude Opus 5.6 (Medium)",
            "slug": "claude-opus-5-6-medium",
            "model_creator": {"name": "Anthropic", "slug": "anthropic"},
            "evaluations": {"artificial_analysis_intelligence_index": 74.0},
        },
        {
            "name": "Claude Opus 5.6 (Non-reasoning)",
            "slug": "claude-opus-5-6-non-reasoning",
            "model_creator": {"name": "Anthropic", "slug": "anthropic"},
            "evaluations": {"artificial_analysis_intelligence_index": 68.0},
        },
        # Anthropic sub-flagship
        {
            "name": "Claude Fable 5.2 (Max)",
            "slug": "claude-fable-5-2-max",
            "model_creator": {"name": "Anthropic", "slug": "anthropic"},
            "evaluations": {"artificial_analysis_intelligence_index": 77.2},
        },
        # Anthropic lightweight -> MUST be excluded even if score were high
        {
            "name": "Claude Haiku 5.2 (High)",
            "slug": "claude-haiku-5-2-high",
            "model_creator": {"name": "Anthropic", "slug": "anthropic"},
            "evaluations": {"artificial_analysis_intelligence_index": 79.9},
        },
        # Anthropic family with ONLY Medium + unsuffixed -> MUST NOT qualify (explicit effort exists without high+)
        {
            "name": "Claude Legacy 5.0",
            "slug": "claude-legacy-5-0",
            "model_creator": {"name": "Anthropic", "slug": "anthropic"},
            "evaluations": {"artificial_analysis_intelligence_index": 79.5},
        },
        {
            "name": "Claude Legacy 5.0 (Medium)",
            "slug": "claude-legacy-5-0-medium",
            "model_creator": {"name": "Anthropic", "slug": "anthropic"},
            "evaluations": {"artificial_analysis_intelligence_index": 79.0},
        },
        # OpenAI
        {
            "name": "GPT-6.3 Astra (xhigh)",
            "slug": "gpt-6-3-astra-xhigh",
            "model_creator": {"name": "OpenAI", "slug": "openai"},
            "evaluations": {"artificial_analysis_intelligence_index": 83.5},
        },
        {
            "name": "GPT-6.3 Astra (High)",
            "slug": "gpt-6-3-astra-high",
            "model_creator": {"name": "OpenAI", "slug": "openai"},
            "evaluations": {"artificial_analysis_intelligence_index": 81.0},
        },
        {
            "name": "GPT-6.2 Astra (High)",
            "slug": "gpt-6-2-astra-high",
            "model_creator": {"name": "OpenAI", "slug": "openai"},
            "evaluations": {"artificial_analysis_intelligence_index": 76.8},
        },
        {
            "name": "GPT-6.3 Mini (High)",
            "slug": "gpt-6-3-mini-high",
            "model_creator": {"name": "OpenAI", "slug": "openai"},
            "evaluations": {"artificial_analysis_intelligence_index": 78.9},
        },
        {
            "name": "GPT-6.3 Nano (High)",
            "slug": "gpt-6-3-nano-high",
            "model_creator": {"name": "OpenAI", "slug": "openai"},
            "evaluations": {"artificial_analysis_intelligence_index": 77.5},
        },
        {
            "name": "GPT-6.3 Spark (High)",
            "slug": "gpt-6-3-spark-high",
            "model_creator": {"name": "OpenAI", "slug": "openai"},
            "evaluations": {"artificial_analysis_intelligence_index": 77.1},
        },
        # Google
        {
            "name": "Gemini 4 Neon Preview (03-25) (High)",
            "slug": "gemini-4-neon-preview-03-25-high",
            "model_creator": {"name": "Google", "slug": "google"},
            "evaluations": {"artificial_analysis_intelligence_index": 81.2},
        },
        {
            "name": "Gemini 4 Carbon (High)",
            "slug": "gemini-4-carbon-high",
            "model_creator": {"name": "Google", "slug": "google"},
            "evaluations": {"artificial_analysis_intelligence_index": 75.4},
        },
        {
            "name": "Gemini 4 Flash-Lite (High)",
            "slug": "gemini-4-flash-lite-high",
            "model_creator": {"name": "Google", "slug": "google"},
            "evaluations": {"artificial_analysis_intelligence_index": 78.0},
        },
        # Non-Big-3 creator -> must be ignored
        {
            "name": "DeepSeek-R2 (Max)",
            "slug": "deepseek-r2-max",
            "model_creator": {"name": "DeepSeek", "slug": "deepseek"},
            "evaluations": {"artificial_analysis_intelligence_index": 85.0},
        },
    ],
}


class _FakeHttpResponse:
    def __init__(self, payload: object) -> None:
        self._raw = json.dumps(payload).encode("utf-8")

    def read(self) -> bytes:
        return self._raw

    def __enter__(self) -> "_FakeHttpResponse":
        return self

    def __exit__(self, exc_type, exc, tb) -> bool:
        return False


class SyncAiModelPolicyTests(unittest.TestCase):
    def test_seed_policy_json_is_valid(self) -> None:
        seed_path = ROOT / ".github/ai_model_policy.json"
        self.assertTrue(seed_path.is_file(), "Missing .github/ai_model_policy.json")
        seed = json.loads(seed_path.read_text(encoding="utf-8"))
        samp.validate_policy(seed)
        self.assertEqual(set(seed["creators"].keys()), {"Anthropic", "OpenAI", "Google"})
        for creator in samp.ALLOWED_CREATORS:
            fams = seed["creators"][creator]["families"]
            self.assertGreaterEqual(len(fams), 1, creator)
            self.assertLessEqual(len(fams), 2, creator)

    def test_family_dedup_and_exclusions(self) -> None:
        policy, pruned = samp.build_policy_snapshot(
            SAMPLE_AA_PRIMARY_PAYLOAD,
            today="2026-12-30",
        )
        self.assertEqual(pruned, [])

        # Anthropic: Opus 5.6 (Max + High) collapses to slot #1; Fable 5.2 takes slot #2.
        # Haiku 5.2 (lightweight) and Legacy 5.0 (only Medium + unsuffixed) are excluded!
        anth = policy["creators"]["Anthropic"]["families"]
        self.assertEqual([f["family_id"] for f in anth], ["claude-opus-5-6", "claude-fable-5-2"])
        self.assertEqual([f["tier"] for f in anth], ["flagship", "sub-flagship"])
        self.assertEqual(anth[0]["score"], 82.4)
        self.assertIn("claude-opus-5-6-max", anth[0]["aa_slugs"])
        self.assertIn("claude-opus-5-6-high", anth[0]["aa_slugs"])
        self.assertNotIn("claude-opus-5-6-medium", anth[0]["aa_slugs"])
        self.assertNotIn("claude-opus-5-6-non-reasoning", anth[0]["aa_slugs"])

        # OpenAI: Mini/Nano/Spark excluded -> GPT-6.3 Astra & GPT-6.2 Astra
        oai = policy["creators"]["OpenAI"]["families"]
        self.assertEqual([f["family_id"] for f in oai], ["gpt-6-3-astra", "gpt-6-2-astra"])
        self.assertIn("gpt-6.3", oai[0]["aliases"])

        # Google: Flash-Lite excluded; Preview/date stripped -> Gemini 4 Neon & Gemini 4 Carbon
        goog = policy["creators"]["Google"]["families"]
        self.assertEqual([f["family_id"] for f in goog], ["gemini-4-neon", "gemini-4-carbon"])
        self.assertEqual(goog[0]["display_name"], "Gemini 4 Neon")

    def test_manual_overrides_preserved_and_expired_pruned(self) -> None:
        existing = {
            "manual_overrides": [
                {
                    "creator": "Anthropic",
                    "tier": "flagship",
                    "family_id": "keep-me",
                    "display_name": "Claude Keep 5.0",
                    "aliases": ["claude keep 5.0"],
                    "expires_at": "2027-01-15",
                },
                {
                    "creator": "OpenAI",
                    "tier": "flagship",
                    "family_id": "no-expiry",
                    "display_name": "GPT Permanent",
                    "aliases": ["gpt permanent"],
                },
                {
                    "creator": "Google",
                    "tier": "flagship",
                    "family_id": "expired-one",
                    "display_name": "Gemini Expired",
                    "aliases": ["gemini expired"],
                    "expires_at": "2026-12-01",
                },
            ]
        }
        policy, pruned = samp.build_policy_snapshot(
            SAMPLE_AA_PRIMARY_PAYLOAD,
            existing_policy=existing,
            today="2026-12-30",
        )
        kept_ids = [ov["family_id"] for ov in policy["manual_overrides"]]
        pruned_ids = [ov["family_id"] for ov in pruned]
        self.assertEqual(kept_ids, ["keep-me", "no-expiry"])
        self.assertEqual(pruned_ids, ["expired-one"])

    def test_free_tier_403_fallback_on_coding_agents(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_path = Path(td) / "policy.json"
            summary_path = Path(td) / "summary.md"

            def fake_urlopen(req, timeout=30):
                url = req.full_url
                self.assertEqual(req.headers.get("X-api-key"), "test-free-key")
                if "agents/coding" in url:
                    raise urllib.error.HTTPError(
                        url, 403, "Forbidden", hdrs=None, fp=io.BytesIO(b'{"error":"pro only"}')
                    )
                return _FakeHttpResponse(SAMPLE_AA_PRIMARY_PAYLOAD)

            with mock.patch.dict("os.environ", {"ARTIFICIAL_ANALYSIS_API_KEY": "test-free-key"}, clear=False):
                with mock.patch("urllib.request.urlopen", side_effect=fake_urlopen):
                    rc = samp.main(
                        [
                            "--out",
                            str(out_path),
                            "--summary-out",
                            str(summary_path),
                            "--try-coding-agents",
                            "--today",
                            "2026-12-30",
                        ]
                    )
            self.assertEqual(rc, 0)
            self.assertTrue(out_path.is_file())
            summary = summary_path.read_text(encoding="utf-8")
            self.assertIn("HTTP 403", summary)
            self.assertIn("Claude Opus 5.6", summary)

    def test_pro_tier_coding_agents_union_merge(self) -> None:
        coding_payload = {
            "data": [
                {
                    "name": "Claude Opus 5.6 (Max)",
                    "slug": "claude-opus-5-6-coding-agent",
                    "model_creator": {"name": "Anthropic"},
                    "evaluations": {"coding_agent_index": 91.5},
                },
                {
                    "name": "Claude CodePro 5.5 (High)",
                    "slug": "claude-codepro-5-5-high",
                    "model_creator": {"name": "Anthropic"},
                    "evaluations": {"coding_agent_index": 89.0},
                },
            ]
        }
        policy, _ = samp.build_policy_snapshot(
            SAMPLE_AA_PRIMARY_PAYLOAD,
            coding_agents_payload=coding_payload,
            today="2026-12-30",
        )
        # Check coding-only candidate keeps score=None (never mislabeled as Intelligence Score)
        # and Slot 1 symmetrically merges coding aa_slugs
        anth = policy["creators"]["Anthropic"]["families"]
        self.assertEqual([f["family_id"] for f in anth], ["claude-opus-5-6", "claude-codepro-5-5"])
        self.assertEqual(anth[0]["score"], 82.4)
        self.assertEqual(anth[0]["coding_score"], 91.5)
        self.assertIn("claude-opus-5-6-coding-agent", anth[0]["aa_slugs"])
        self.assertIsNone(anth[1]["score"])
        self.assertEqual(anth[1]["coding_score"], 89.0)
        summary = samp.render_sync_summary(None, policy, changed=True, coding_agents_status="merged")
        self.assertIn("| `—` | `89.0` |", summary)

    def test_coding_agents_gap_guard_drops_weak_coding_only_candidate(self) -> None:
        coding_payload = {
            "data": [
                {
                    "name": "Claude Opus 5.6 (Max)",
                    "slug": "claude-opus-5-6-max",
                    "model_creator": {"name": "Anthropic"},
                    "evaluations": {"coding_agent_index": 95.0},
                },
                {
                    "name": "Claude WeakCoder 4.0 (High)",
                    "slug": "claude-weakcoder-4-0-high",
                    "model_creator": {"name": "Anthropic"},
                    "evaluations": {"coding_agent_index": 70.0},
                },
            ]
        }
        policy, _ = samp.build_policy_snapshot(
            SAMPLE_AA_PRIMARY_PAYLOAD,
            coding_agents_payload=coding_payload,
            today="2026-12-30",
        )
        anth = policy["creators"]["Anthropic"]["families"]
        # WeakCoder (95 - 70 = 25 > 15 gap) must be skipped so Fable 5.2 retains slot #2
        self.assertEqual([f["family_id"] for f in anth], ["claude-opus-5-6", "claude-fable-5-2"])

    def test_pagination_merges_multiple_pages_and_stops_on_duplicate_page(self) -> None:
        page1 = {
            "intelligence_index_version": 5.1,
            "pagination": {"page": 1, "total_pages": 2, "has_more": True},
            "data": [
                {
                    "id": "a1",
                    "name": "Claude Opus 5.6 (Max)",
                    "slug": "claude-opus-5-6-max",
                    "model_creator": {"name": "Anthropic"},
                    "evaluations": {"artificial_analysis_intelligence_index": 82.4},
                },
                {
                    "id": "o1",
                    "name": "GPT-6.3 Astra (xhigh)",
                    "slug": "gpt-6-3-astra-xhigh",
                    "model_creator": {"name": "OpenAI"},
                    "evaluations": {"artificial_analysis_intelligence_index": 83.5},
                },
            ],
        }
        page2 = {
            "pagination": {"page": 2, "total_pages": 2, "has_more": False},
            "data": [
                {
                    "id": "g1",
                    "name": "Gemini 4 Neon (High)",
                    "slug": "gemini-4-neon-high",
                    "model_creator": {"name": "Google"},
                    "evaluations": {"artificial_analysis_intelligence_index": 81.2},
                },
            ],
        }
        seen_urls = []

        def fake_urlopen(req, timeout=30):
            seen_urls.append(req.full_url)
            if "page=2" in req.full_url:
                return _FakeHttpResponse(page2)
            return _FakeHttpResponse(page1)

        with tempfile.TemporaryDirectory() as td:
            out_path = Path(td) / "policy.json"
            with mock.patch.dict("os.environ", {"ARTIFICIAL_ANALYSIS_API_KEY": "k"}, clear=False):
                with mock.patch("urllib.request.urlopen", side_effect=fake_urlopen):
                    rc = samp.main(["--out", str(out_path), "--today", "2026-12-30"])
            self.assertEqual(rc, 0)
            self.assertEqual(len(seen_urls), 2)
            self.assertIn("page=2", seen_urls[1])
            saved = json.loads(out_path.read_text(encoding="utf-8"))
            self.assertEqual(saved["index_version"], "Artificial Analysis Intelligence Index v5.1")
            self.assertEqual(saved["creators"]["Google"]["families"][0]["family_id"], "gemini-4-neon")

        # Null has_more must not shadow total_pages
        self.assertTrue(samp._has_next_page({"pagination": {"has_more": None, "total_pages": 2}}, 1))
        self.assertFalse(samp._has_next_page({"pagination": {"has_more": None, "total_pages": 2}}, 2))

        # Duplicate-page loop guard: server claims has_more=True forever with same entries
        stuck_calls = []

        def fake_stuck_urlopen(req, timeout=30):
            stuck_calls.append(req.full_url)
            return _FakeHttpResponse(page1)

        with mock.patch("urllib.request.urlopen", side_effect=fake_stuck_urlopen):
            merged = samp._fetch_all_pages(samp.DEFAULT_API_ENDPOINT, "k", max_pages=10)
        self.assertEqual(len(stuck_calls), 2)  # Stops immediately after page 2 yields 0 new items
        self.assertEqual(len(merged["data"]), 2)

    def test_adaptive_reasoning_and_medium_effort_suffix_handling(self) -> None:
        payload = {
            "intelligence_index_version": 5.2,
            "data": [
                # Anthropic: Adaptive Reasoning paired with Non-reasoning -> Adaptive Reasoning must survive!
                {
                    "name": "Claude Opus 5.6 (Adaptive Reasoning)",
                    "slug": "claude-opus-5-6-adaptive",
                    "model_creator": {"name": "Anthropic"},
                    "evaluations": {"artificial_analysis_intelligence_index": 82.0},
                },
                {
                    "name": "Claude Opus 5.6 (Non-reasoning)",
                    "slug": "claude-opus-5-6-non-reasoning",
                    "model_creator": {"name": "Anthropic"},
                    "evaluations": {"artificial_analysis_intelligence_index": 70.0},
                },
                # OpenAI: Non-parenthesized "Medium Effort" must be excluded; "High Effort" stripped cleanly
                {
                    "name": "GPT-6.4 High Effort",
                    "slug": "gpt-6-4-high-effort",
                    "model_creator": {"name": "OpenAI"},
                    "evaluations": {"artificial_analysis_intelligence_index": 83.0},
                },
                {
                    "name": "GPT-6.4 Medium Effort",
                    "slug": "gpt-6-4-medium-effort",
                    "model_creator": {"name": "OpenAI"},
                    "evaluations": {"artificial_analysis_intelligence_index": 88.0},
                },
                {
                    "name": "GPT-6.1 Medium Effort",
                    "slug": "gpt-6-1-medium-effort",
                    "model_creator": {"name": "OpenAI"},
                    "evaluations": {"artificial_analysis_intelligence_index": 80.0},
                },
                # Google: Thinking paired with No Thinking -> Thinking must survive!
                {
                    "name": "Gemini 4 Neon (Thinking)",
                    "slug": "gemini-4-neon-thinking",
                    "model_creator": {"name": "Google"},
                    "evaluations": {"artificial_analysis_intelligence_index": 81.5},
                },
                {
                    "name": "Gemini 4 Neon (No Thinking)",
                    "slug": "gemini-4-neon-no-thinking",
                    "model_creator": {"name": "Google"},
                    "evaluations": {"artificial_analysis_intelligence_index": 72.0},
                },
            ],
        }
        policy, _ = samp.build_policy_snapshot(payload, today="2026-12-30")
        self.assertEqual(policy["index_version"], "Artificial Analysis Intelligence Index v5.2")
        self.assertEqual([f["family_id"] for f in policy["creators"]["Anthropic"]["families"]], ["claude-opus-5-6"])
        oai = policy["creators"]["OpenAI"]["families"]
        self.assertEqual([f["family_id"] for f in oai], ["gpt-6-4"])
        self.assertEqual(oai[0]["display_name"], "GPT-6.4")
        self.assertEqual(oai[0]["score"], 83.0)
        self.assertEqual([f["family_id"] for f in policy["creators"]["Google"]["families"]], ["gemini-4-neon"])

        # Explicit disallowed effort MUST override generic (Adaptive Reasoning) / (Thinking) across name + slug
        self.assertEqual(
            samp.parse_effort_from_model("Claude Opus 4.6 (Adaptive Reasoning) (Medium)", "claude-opus-4-6-adaptive-medium"),
            ("medium", "disallowed"),
        )
        self.assertEqual(
            samp.parse_effort_from_model("Claude Opus 4.6 (Adaptive Reasoning)", "claude-opus-4-6-adaptive-medium"),
            ("medium", "disallowed"),
        )
        self.assertEqual(
            samp.parse_effort_from_model("Claude 3.7 Sonnet (Thinking) (Low)", "claude-3-7-sonnet-thinking-low"),
            ("low", "disallowed"),
        )
        # Live AA quirks: `(Max, Default Fallback)` must classify as `max` (NOT disallowed `default`),
        # and `(Persistent)` must collapse into the parent model family rather than taking slot 2.
        self.assertEqual(
            samp.parse_effort_from_model("Claude Opus 5.6 (Max, Default Fallback)", "claude-opus-5-6"),
            ("max", "allowed"),
        )
        self.assertEqual(
            samp.normalize_base_family("Claude Opus 5.6 (Max, Default Fallback)", "claude-opus-5-6"),
            ("claude-opus-5-6", "Claude Opus 5.6"),
        )
        self.assertEqual(
            samp.normalize_base_family("GPT-6.3 Astra (Persistent)", "gpt-6-3-astra-persistent"),
            ("gpt-6-3-astra", "GPT-6.3 Astra"),
        )

    def test_invalid_today_and_malformed_expires_at_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            in_path = Path(td) / "aa.json"
            out_path = Path(td) / "policy.json"
            in_path.write_text(json.dumps(SAMPLE_AA_PRIMARY_PAYLOAD), encoding="utf-8")
            rc = samp.main(["--input-json", str(in_path), "--out", str(out_path), "--today", "2026-02-30"])
            self.assertEqual(rc, 2)

        bad_existing = {
            "manual_overrides": [
                {
                    "creator": "Anthropic",
                    "family_id": "bad-date",
                    "display_name": "Bad Date",
                    "aliases": ["bad date"],
                    "expires_at": "2026-02-30",
                }
            ]
        }
        with self.assertRaises(ValueError):
            samp.build_policy_snapshot(SAMPLE_AA_PRIMARY_PAYLOAD, existing_policy=bad_existing, today="2026-12-30")

        # Symmetric coding_score validation rejects invalid non-null coding_score
        valid_pol, _ = samp.build_policy_snapshot(SAMPLE_AA_PRIMARY_PAYLOAD, today="2026-12-30")
        valid_pol["creators"]["Anthropic"]["families"][0]["coding_score"] = "not-a-number"
        with self.assertRaises(ValueError):
            samp.validate_policy(valid_pol)

    def test_fail_closed_does_not_overwrite_existing_policy(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_path = Path(td) / "policy.json"
            bad_input = Path(td) / "bad.json"
            sentinel = '{"sentinel": true, "keep": "intact"}\n'
            out_path.write_text(sentinel, encoding="utf-8")
            # Missing Google entirely -> must fail validation and leave out_path untouched!
            bad_input.write_text(
                json.dumps(
                    {
                        "data": [
                            {
                                "name": "Claude Opus 5.6 (Max)",
                                "slug": "claude-opus-5-6-max",
                                "model_creator": {"name": "Anthropic"},
                                "evaluations": {"artificial_analysis_intelligence_index": 82.0},
                            },
                            {
                                "name": "GPT-6.3 Astra (xhigh)",
                                "slug": "gpt-6-3-astra-xhigh",
                                "model_creator": {"name": "OpenAI"},
                                "evaluations": {"artificial_analysis_intelligence_index": 83.0},
                            },
                        ]
                    }
                ),
                encoding="utf-8",
            )
            rc = samp.main(["--input-json", str(bad_input), "--out", str(out_path), "--today", "2026-12-30"])
            self.assertNotEqual(rc, 0)
            self.assertEqual(out_path.read_text(encoding="utf-8"), sentinel)

    def test_only_update_on_change_preserves_snapshot_date_and_check_diff(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            in_path = Path(td) / "aa.json"
            out_path = Path(td) / "policy.json"
            status_path = Path(td) / "status.json"
            in_path.write_text(json.dumps(SAMPLE_AA_PRIMARY_PAYLOAD), encoding="utf-8")

            # First write on 2026-12-20
            rc1 = samp.main(
                ["--input-json", str(in_path), "--out", str(out_path), "--today", "2026-12-20"]
            )
            self.assertEqual(rc1, 0)
            first_bytes = out_path.read_text(encoding="utf-8")
            self.assertIn('"snapshot_date": "2026-12-20"', first_bytes)

            # Second run on 2026-12-30 with identical data + --only-update-on-change -> must NOT churn snapshot_date
            rc2 = samp.main(
                [
                    "--input-json",
                    str(in_path),
                    "--out",
                    str(out_path),
                    "--today",
                    "2026-12-30",
                    "--only-update-on-change",
                    "--json-out",
                    str(status_path),
                ]
            )
            self.assertEqual(rc2, 0)
            self.assertEqual(out_path.read_text(encoding="utf-8"), first_bytes)
            st = json.loads(status_path.read_text(encoding="utf-8"))
            self.assertFalse(st["changed"])
            self.assertFalse(st["wrote"])

            # --check-diff returns 0 when unchanged
            rc_diff0 = samp.main(
                ["--input-json", str(in_path), "--out", str(out_path), "--today", "2026-12-30", "--check-diff"]
            )
            self.assertEqual(rc_diff0, 0)

            # Modify score + index_version -> --check-diff returns EXIT_DIFF_DETECTED (3) without modifying file
            changed_payload = json.loads(json.dumps(SAMPLE_AA_PRIMARY_PAYLOAD))
            changed_payload["index_version"] = "AA Intelligence Index v5"
            changed_payload["data"][0]["evaluations"]["artificial_analysis_intelligence_index"] = 84.0
            in_path.write_text(json.dumps(changed_payload), encoding="utf-8")
            summary_path = Path(td) / "diff_summary.md"

            rc_diff = samp.main(
                [
                    "--input-json",
                    str(in_path),
                    "--out",
                    str(out_path),
                    "--today",
                    "2026-12-30",
                    "--check-diff",
                    "--summary-out",
                    str(summary_path),
                ]
            )
            self.assertEqual(rc_diff, samp.EXIT_DIFF_DETECTED)
            self.assertEqual(out_path.read_text(encoding="utf-8"), first_bytes)
            summary_txt = summary_path.read_text(encoding="utf-8")
            self.assertIn("Index Version", summary_txt)
            self.assertIn("AA Intelligence Index v5", summary_txt)

            # Now sync with --only-update-on-change -> updates both score and snapshot_date
            rc3 = samp.main(
                [
                    "--input-json",
                    str(in_path),
                    "--out",
                    str(out_path),
                    "--today",
                    "2026-12-30",
                    "--only-update-on-change",
                ]
            )
            self.assertEqual(rc3, 0)
            updated = json.loads(out_path.read_text(encoding="utf-8"))
            self.assertEqual(updated["snapshot_date"], "2026-12-30")
            self.assertEqual(updated["creators"]["Anthropic"]["families"][0]["score"], 84.0)


if __name__ == "__main__":
    unittest.main()
