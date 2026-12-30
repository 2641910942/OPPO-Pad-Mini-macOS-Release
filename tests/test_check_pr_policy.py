#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/check_pr_policy.py and PR policy workflows."""
from __future__ import annotations

import json
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import check_pr_policy as cpp  # noqa: E402

TEST_POLICY = {
    "schema_version": 1,
    "source_url": "https://artificialanalysis.ai/#intelligence",
    "api_endpoint": "https://artificialanalysis.ai/api/v2/language/models/free",
    "index_version": "Test AA Intelligence Index",
    "snapshot_date": "2026-12-30",
    "selection_rules": {
        "allowed_creators": ["Anthropic", "OpenAI", "Google"],
        "max_families_per_creator": 2,
        "min_reasoning_effort": "high",
        "allowed_efforts": [
            "high", "xhigh", "extra-high", "extra_high", "max",
            "extended", "deep-think", "deep think", "ultrathink",
        ],
        "disallowed_efforts": [
            "none", "off", "non-reasoning", "no-reasoning", "minimal",
            "low", "medium", "med", "fast", "auto", "default",
        ],
        "max_score_gap_from_leader": 15.0,
    },
    "creators": {
        "Anthropic": {
            "families": [
                {
                    "tier": "flagship",
                    "family_id": "claude-opus-5-6",
                    "display_name": "Claude Opus 5.6",
                    "score": 82.0,
                    "aliases": ["claude opus 5.6", "claude-opus-5.6", "claude-opus-5-6", "opus 5.6"],
                },
                {
                    "tier": "sub-flagship",
                    "family_id": "claude-fable-5-2",
                    "display_name": "Claude Fable 5.2",
                    "score": 76.0,
                    "aliases": ["claude fable 5.2", "claude-fable-5.2", "claude-fable-5-2", "fable 5.2"],
                },
            ]
        },
        "OpenAI": {
            "families": [
                {
                    "tier": "flagship",
                    "family_id": "gpt-6-3-astra",
                    "display_name": "GPT-6.3 Astra",
                    "score": 83.0,
                    "aliases": ["gpt-6.3 astra", "gpt 6.3 astra", "gpt-6-3-astra", "gpt-6.3"],
                },
                {
                    "tier": "sub-flagship",
                    "family_id": "gpt-6-2-astra",
                    "display_name": "GPT-6.2 Astra",
                    "score": 77.0,
                    "aliases": ["gpt-6.2 astra", "gpt 6.2 astra", "gpt-6-2-astra", "gpt-6.2"],
                },
            ]
        },
        "Google": {
            "families": [
                {
                    "tier": "flagship",
                    "family_id": "gemini-4-neon",
                    "display_name": "Gemini 4 Neon",
                    "score": 81.0,
                    "aliases": ["gemini 4 neon", "gemini-4-neon"],
                },
                {
                    "tier": "sub-flagship",
                    "family_id": "gemini-4-carbon",
                    "display_name": "Gemini 4 Carbon",
                    "score": 75.0,
                    "aliases": ["gemini 4 carbon", "gemini-4-carbon"],
                },
            ]
        },
    },
    "manual_overrides": [
        {
            "creator": "Anthropic",
            "tier": "flagship",
            "family_id": "claude-opus-4-6-transition",
            "display_name": "Claude Opus 4.6",
            "aliases": ["claude opus 4.6", "claude-opus-4.6", "claude-opus-4-6"],
            "expires_at": "2027-06-30",
        }
    ],
}


COMPLIANT_FW_BODY = """
## 变更摘要与根因 / Summary & Root Cause
- 关联 Issue：`Refs #12`
- 核心改动：修复蓝牙容器回退逻辑。

## 验证级别与实证 / Verification
- [x] `partial-hw` — 已在 OPD2515 真机部分验证
- 验证基于的基线 Commit SHA：`596ec68`
- 原厂 ColorOS 固件版本：`OPD2515_16.0.10.500(CN01)`
- Android A/B 槽位与 macOS 启动方式：`Android _b` + `ESP next`

## 专项质量门禁（命中对应类别时必填）

### A. 性能 / 发热 / 功耗 / 掉帧 / 掉线 / 稳定性 PR
- [x] 不适用

### B. macOS UI / 触控 / 虚拟键盘 / 锁屏 PR
- [x] 不适用

### C. 跨 ColorOS 固件版本 / 高通子系统 / `.pins` 相关 PR
- [x] 已在上方如实申报 ColorOS 完整版本、Android A/B 槽位与 macOS 启动槽位

## 提交前强制检查 / Mandatory Checklist
- [x] **已阅读并遵守项目公开工作流**
- [x] **单 PR 单职责**
- [x] **无专有/敏感文件或隐私信息**
- [x] **遵守硬件与内核安全红线**
- [x] **AI 辅助声明 / AI-Assisted Disclosure**
  - 是否使用：`是（AI 已遵循 AGENTS.md，已逐行审阅）`
  - 工具与具体模型名称：`Claude Code (Claude Opus 5.6)`
  - 推理/思考强度 / Reasoning Effort：`high`
"""


def _code_body_with_ai(ai_lines: str, extra_top: str = "") -> str:
    return f"""
## 变更摘要与根因 / Summary & Root Cause
- 关联 Issue：`Refs #99`
{extra_top}

## 验证级别与实证 / Verification
- [x] `host-only`
- 验证基于的基线 Commit SHA：`596ec68`

## 提交前强制检查 / Mandatory Checklist
- [x] 已阅读并遵守项目公开工作流
- [x] 单 PR 单职责
- [x] 无专有/敏感文件或隐私信息
- [x] **AI 辅助声明 / AI-Assisted Disclosure**
{ai_lines}
"""


class CheckPrPolicyTests(unittest.TestCase):
    def test_compliant_firmware_pr_passes(self) -> None:
        res = cpp.evaluate_pr_policy(
            title="fix(bt): try fallback rampatch container on controller rejection",
            body=COMPLIANT_FW_BODY,
            changed_files=[
                "board/opd2515/package/Opd2515Bluetooth.c",
                "board/opd2515/package/Opd2515BtProto.h",
                "tests/bt_host_test.cpp",
            ],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            today="2026-12-30",
        )
        self.assertTrue(res["ok"], res)
        self.assertEqual(res["errors"], [])
        self.assertEqual(res["verify_level"], "partial-hw")
        self.assertEqual(res["ai_policy"]["declared_effort"], "high")

    def test_live_repo_policy_snapshot_smoke(self) -> None:
        """Dynamic smoke test against live .github/ai_model_policy.json so AA updates never break unit tests."""
        live_policy, err = cpp.load_ai_model_policy(repo_root=ROOT)
        self.assertIsNone(err)
        assert live_policy is not None
        for creator in ("Anthropic", "OpenAI", "Google"):
            flagship = live_policy["creators"][creator]["families"][0]["display_name"]
            body = _code_body_with_ai(
                f"  - 是否使用：`是`\n  - 工具与具体模型名称：`CLI ({flagship}, high)`"
            )
            res = cpp.evaluate_pr_policy(
                title="fix(scripts): smoke test live snapshot",
                body=body,
                changed_files=["scripts/check_pr_hygiene.py"],
                repo_root=ROOT,
            )
            self.assertTrue(res["ok"], f"Live flagship {creator}/{flagship} failed: {res}")

        weak_body = _code_body_with_ai(
            "  - 是否使用：`是`\n  - 工具与具体模型名称：`Cursor (DeepSeek-R1, high)`"
        )
        res_bad = cpp.evaluate_pr_policy(
            title="fix(scripts): reject weak model on live snapshot",
            body=weak_body,
            changed_files=["scripts/check_pr_hygiene.py"],
            repo_root=ROOT,
        )
        self.assertFalse(res_bad["ok"])

    def test_compliant_docs_only_pr_without_ai(self) -> None:
        body = """
## 验证级别与实证 / Verification
- [x] `docs-only` — 仅文档改动

## 提交前强制检查 / Mandatory Checklist
- [x] 已阅读并遵守项目公开工作流
- [x] 单 PR 单职责
- [x] 无专有/敏感文件或隐私信息
- [x] **AI 辅助声明 / AI-Assisted Disclosure**
  - 是否使用：`否`
"""
        res = cpp.evaluate_pr_policy(
            title="docs(guide): clarify GBL fastboot instructions",
            body=body,
            changed_files=["README.md", "docs/BUILD_FROM_SOURCE.md"],
            repo_root=ROOT,
        )
        self.assertTrue(res["ok"], res)
        self.assertEqual(res["errors"], [])

    def test_docs_only_rejected_when_code_changed(self) -> None:
        body = """
- [x] `docs-only`
## 提交前强制检查 / Mandatory Checklist
- [x] 1
- [x] 2
- [x] 3
- [x] **AI 辅助声明**
  - 是否使用：`否`
"""
        res = cpp.evaluate_pr_policy(
            title="fix(wifi): tweak timeout",
            body=body,
            changed_files=["board/opd2515/package/Opd2515Wifi.cpp"],
            repo_root=ROOT,
        )
        self.assertFalse(res["ok"])
        self.assertTrue(any("docs-only" in e for e in res["errors"]), res["errors"])

    def test_host_only_forbids_fixes_issue_keyword(self) -> None:
        body = """
- 关联 Issue：Fixes #42
- [x] `host-only`
- 验证基于的基线 Commit SHA：`596ec68`
## 提交前强制检查 / Mandatory Checklist
- [x] 1
- [x] 2
- [x] 3
- [x] **AI 辅助声明**
  - 是否使用：`否`
"""
        res = cpp.evaluate_pr_policy(
            title="fix(tests): add parser bounds test",
            body=body,
            changed_files=["tests/test_check_pr_hygiene.py"],
            repo_root=ROOT,
        )
        self.assertFalse(res["ok"])
        self.assertTrue(any("Fixes #42" in e for e in res["errors"]), res["errors"])

    def test_untouched_ai_placeholder_rejected(self) -> None:
        raw_template = (ROOT / ".github/PULL_REQUEST_TEMPLATE.md").read_text(encoding="utf-8")
        body = raw_template.replace("- [ ] `host-only`", "- [x] `host-only`").replace(
            "- 验证基于的基线 Commit SHA：", "- 验证基于的基线 Commit SHA：`596ec68`"
        )
        res = cpp.evaluate_pr_policy(
            title="fix(scripts): minor tweak",
            body=body,
            changed_files=["scripts/check_pr_hygiene.py"],
            repo_root=ROOT,
        )
        self.assertFalse(res["ok"])
        self.assertTrue(any("AI 辅助声明" in e for e in res["errors"]), res["errors"])

    def test_missing_template_and_conditional_gates_caught(self) -> None:
        body = """
## Summary
Wire idle display sleep to OLED ULPS.
Changes:
- `Opd2515Dpu.cpp`: add idle ULPS hook
- `Opd2515Cam.cpp`: tweak I2C helper
"""
        res = cpp.evaluate_pr_policy(
            title="feat(display): wire idle display sleep to ULPS",
            body=body,
            changed_files=[
                "board/opd2515/package/Opd2515DpuProbe.cpp",
                "tools/tablet/OPDTouchControl/OPDTouchControlApp.swift",
            ],
            repo_root=ROOT,
        )
        self.assertFalse(res["ok"])
        joined_err = "\n".join(res["errors"])
        self.assertIn("验证级别", joined_err)
        self.assertIn("AI 辅助声明", joined_err)
        self.assertIn("### C.", joined_err)
        self.assertIn("### B.", joined_err)
        self.assertIn("### A.", joined_err)
        self.assertIn("ColorOS", joined_err)
        self.assertTrue(any("Opd2515Dpu.cpp" in w for w in res["warnings"]), res["warnings"])

    def test_policy_exempt_label_converts_errors_to_warnings(self) -> None:
        res = cpp.evaluate_pr_policy(
            title="revert: emergency rollback",
            body="Quick revert",
            changed_files=["scripts/check_pr_hygiene.py"],
            labels=["policy:exempt"],
            repo_root=ROOT,
        )
        self.assertTrue(res["ok"])
        self.assertTrue(res["exempted"])
        self.assertEqual(res["errors"], [])
        self.assertTrue(any("policy:exempt" in w for w in res["warnings"]))

    def test_ai_big3_flagship_and_subflagship_high_plus_pass(self) -> None:
        cases = [
            # Inline effort format
            "  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Code (Claude Opus 5.6, high)`",
            "  - 是否使用：`是`\n  - 工具与具体模型名称：`Codex (GPT-6.3 Astra, xhigh)`",
            "  - 是否使用：`是`\n  - 工具与具体模型名称：`Antigravity (Gemini 4 Neon, max)`",
            # Separate effort line format (sub-flagship)
            "  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Code (Claude Fable 5.2)`\n  - 推理/思考强度：`max`",
            "  - 是否使用：`是`\n  - 工具与具体模型名称：`Codex (GPT-6.2 Astra)`\n  - Reasoning Effort: `extra-high`",
            "  - 是否使用：`是`\n  - 工具与具体模型名称：`Antigravity (Gemini 4 Carbon)`\n  - 推理/思考强度：`Deep Think`",
            # Transition manual override (non-expired on 2026-12-30)
            "  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Code (Claude Opus 4.6, high)`",
        ]
        for ai_lines in cases:
            res = cpp.evaluate_pr_policy(
                title="fix(scripts): tighten parser",
                body=_code_body_with_ai(ai_lines),
                changed_files=["scripts/check_pr_hygiene.py"],
                policy_data=TEST_POLICY,
                repo_root=ROOT,
                today="2026-12-30",
            )
            self.assertTrue(res["ok"], f"Failed for case:\n{ai_lines}\nResult: {res}")

    def test_ai_disallowed_non_big3_and_lightweight_models_rejected_with_guidance(self) -> None:
        disallowed_models = [
            "Cursor (DeepSeek-R1, high)",
            "OpenCode (Qwen3-Coder, max)",
            "Claude Code (Claude Haiku 5.0, high)",
            "Codex (GPT-6.3 Mini, xhigh)",
            "Antigravity (Gemini 4 Flash-Lite, high)",
        ]
        for model_str in disallowed_models:
            ai_lines = f"  - 是否使用：`是`\n  - 工具与具体模型名称：`{model_str}`\n  - 推理/思考强度：`high`"
            res = cpp.evaluate_pr_policy(
                title="fix(scripts): tweak helper",
                body=_code_body_with_ai(ai_lines),
                changed_files=["scripts/check_pr_hygiene.py"],
                policy_data=TEST_POLICY,
                repo_root=ROOT,
                today="2026-12-30",
            )
            self.assertFalse(res["ok"], f"Expected rejection for {model_str}")
            self.assertTrue(res["ai_policy"]["model_gate_failed"], model_str)
            md = cpp.render_markdown(res)
            self.assertIn("保证核心功能的质量", md)
            self.assertIn("Claude Opus 5.6", md)
            self.assertIn("GPT-6.3 Astra", md)
            self.assertIn("Gemini 4 Neon", md)
            self.assertIn("Artificial Analysis", md)

    def test_ai_low_medium_or_missing_reasoning_effort_rejected(self) -> None:
        bad_cases = [
            ("  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Code (Claude Opus 5.6)`", None),
            ("  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Code (Claude Opus 5.6, medium)`", "medium"),
            ("  - 是否使用：`是`\n  - 工具与具体模型名称：`Codex (GPT-6.3 Astra)`\n  - 推理/思考强度：`low`", "low"),
            ("  - 是否使用：`是`\n  - 工具与具体模型名称：`Antigravity (Gemini 4 Neon)`\n  - 推理/思考强度：`none`", "none"),
            # Contradiction: inline high + explicit Reasoning Effort: none MUST fail as disallowed `none`!
            ("  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Code (Claude Opus 5.6, high)`\n  - Reasoning Effort: `none`", "none"),
            ("  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Code (Claude Opus 5.6, medium)`\n  - 推理/思考强度：`high`", "medium"),
            # Subscription tier `Claude Max` must NOT be misread as inline effort `max`
            ("  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Max (Claude Opus 5.6)`", None),
        ]
        for ai_lines, expected_eff in bad_cases:
            res = cpp.evaluate_pr_policy(
                title="fix(scripts): tweak helper",
                body=_code_body_with_ai(ai_lines),
                changed_files=["scripts/check_pr_hygiene.py"],
                policy_data=TEST_POLICY,
                repo_root=ROOT,
                today="2026-12-30",
            )
            self.assertFalse(res["ok"], f"Expected failure for:\n{ai_lines}")
            self.assertTrue(res["ai_policy"]["model_gate_failed"], ai_lines)
            self.assertEqual(res["ai_policy"]["declared_effort"], expected_eff, ai_lines)

        # Subscription plan `Claude Max` WITH explicit `high` or `ultra-think` passes
        for ok_ai in (
            "  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Max (Claude Opus 5.6, high)`",
            "  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Code (Claude Opus 5.6, ultra-think)`",
        ):
            res_ok = cpp.evaluate_pr_policy(
                title="fix(scripts): tweak helper",
                body=_code_body_with_ai(ok_ai),
                changed_files=["scripts/check_pr_hygiene.py"],
                policy_data=TEST_POLICY,
                repo_root=ROOT,
                today="2026-12-30",
            )
            self.assertTrue(res_ok["ok"], f"Expected pass for {ok_ai}: {res_ok}")

    def test_bare_tool_names_rejected(self) -> None:
        for tool in (
            "Cursor",
            "Claude Code",
            "Codex",
            "Codex CLI",
            "GitHub Copilot",
            "OpenCode",
            "Antigravity",
            "Claude Code (high)",
        ):
            ai_lines = f"  - 是否使用：`是`\n  - 工具与具体模型名称：`{tool}`\n  - 推理/思考强度：`high`"
            res = cpp.evaluate_pr_policy(
                title="fix(scripts): tweak helper",
                body=_code_body_with_ai(ai_lines),
                changed_files=["scripts/check_pr_hygiene.py"],
                policy_data=TEST_POLICY,
                repo_root=ROOT,
                today="2026-12-30",
            )
            self.assertFalse(res["ok"], f"Bare tool `{tool}` must be rejected")
            self.assertTrue(any("具体模型名称" in e for e in res["errors"]), res["errors"])

    def test_human_no_ai_caught_by_commit_trailer_but_not_prose(self) -> None:
        human_body = _code_body_with_ai("  - 是否使用：`否`")
        # Commit body prose mentioning Claude without trailer -> MUST NOT false positive
        prose_commits = [
            {
                "sha": "1111111abcdef",
                "message": "docs(policy): explain Claude Opus and GPT baseline rules\n\nMentions Claude and Cursor in prose.",
                "author_login": "human-dev",
                "author_email": "human@example.com",
            }
        ]
        res_ok = cpp.evaluate_pr_policy(
            title="fix(scripts): update parser",
            body=human_body,
            changed_files=["scripts/check_pr_hygiene.py"],
            commits=prose_commits,
            policy_data=TEST_POLICY,
            repo_root=ROOT,
        )
        self.assertTrue(res_ok["ok"], res_ok)

        # Explicit Co-Authored-By AI trailer while claiming `否` -> MUST FAIL
        ai_trailer_commits = [
            {
                "sha": "2222222abcdef",
                "message": "fix(wifi): guard ring init\n\nCo-Authored-By: Claude Opus 5.6 <noreply@anthropic.com>",
                "author_login": "human-dev",
            }
        ]
        res_fail = cpp.evaluate_pr_policy(
            title="fix(scripts): update parser",
            body=human_body,
            changed_files=["scripts/check_pr_hygiene.py"],
            commits=ai_trailer_commits,
            policy_data=TEST_POLICY,
            repo_root=ROOT,
        )
        self.assertFalse(res_fail["ok"])
        self.assertTrue(any("2222222" in e and "AI 协作签名" in e for e in res_fail["errors"]), res_fail["errors"])

        # Allowed AI flagship in PR body + human co-author named Alice Small -> MUST NOT false-positive WARN
        ai_body = _code_body_with_ai("  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Code (Claude Opus 5.6, high)`")
        human_coauthor_commits = [
            {
                "sha": "4444444abcdef",
                "message": "fix: tweak\n\nCo-Authored-By: Alice Small <alice@example.com>",
            }
        ]
        res_no_fp = cpp.evaluate_pr_policy(
            title="fix(scripts): update parser",
            body=ai_body,
            changed_files=["scripts/check_pr_hygiene.py"],
            commits=human_coauthor_commits,
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            today="2026-12-30",
        )
        self.assertTrue(res_no_fp["ok"], res_no_fp)
        self.assertEqual(res_no_fp["warnings"], [])

        # Human co-author with first names Claude / Devin must NOT false-fail on `否`
        human_name_commits = [
            {
                "sha": "5555555abcdef",
                "message": "fix(docs): polish wording\n\nCo-Authored-By: Claude Dupont <claude@dupont.fr>\nCo-Authored-By: Devin Smith <devin@example.com>",
                "author_login": "human-dev",
            }
        ]
        res_human_names = cpp.evaluate_pr_policy(
            title="fix(scripts): update parser",
            body=human_body,
            changed_files=["scripts/check_pr_hygiene.py"],
            commits=human_name_commits,
            policy_data=TEST_POLICY,
            repo_root=ROOT,
        )
        self.assertTrue(res_human_names["ok"], res_human_names)

        # GraphQL `gh pr view --json commits` schema (oid, messageHeadline, messageBody, authors)
        graphql_commits = [
            {
                "oid": "6666666abcdef",
                "messageHeadline": "fix(wifi): guard ring init",
                "messageBody": "Co-Authored-By: Claude Opus 5.6 <noreply@anthropic.com>",
                "authors": [{"login": "human-dev", "email": "human@example.com", "name": "Human"}],
            }
        ]
        res_gql_fail = cpp.evaluate_pr_policy(
            title="fix(scripts): update parser",
            body=human_body,
            changed_files=["scripts/check_pr_hygiene.py"],
            commits=graphql_commits,
            policy_data=TEST_POLICY,
            repo_root=ROOT,
        )
        self.assertFalse(res_gql_fail["ok"])
        self.assertTrue(any("6666666" in e for e in res_gql_fail["errors"]), res_gql_fail["errors"])

        # Allowed AI flagship in PR body + lightweight Haiku trailer -> advisory WARN
        haiku_commits = [
            {
                "sha": "3333333abcdef",
                "message": "fix: tweak\n\nCo-Authored-By: Claude Haiku 4.5 <noreply@anthropic.com>",
            }
        ]
        res_warn = cpp.evaluate_pr_policy(
            title="fix(scripts): update parser",
            body=ai_body,
            changed_files=["scripts/check_pr_hygiene.py"],
            commits=haiku_commits,
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            today="2026-12-30",
        )
        self.assertTrue(res_warn["ok"], res_warn)
        self.assertTrue(any("3333333" in w for w in res_warn["warnings"]), res_warn["warnings"])

    def test_docs_only_exempt_unless_fork_pr_referenced(self) -> None:
        docs_body_weak_ai = """
## 验证级别与实证 / Verification
- [x] `docs-only` — 仅文档改动

## 提交前强制检查 / Mandatory Checklist
- [x] 1
- [x] 2
- [x] 3
- [x] **AI 辅助声明 / AI-Assisted Disclosure**
  - 是否使用：`是`
  - 工具与具体模型名称：`OpenCode (DeepSeek-R1)`
  - 推理/思考强度：`low`
"""
        # Pure docs-only PR with non-Big-3 / low-effort model passes
        res_docs = cpp.evaluate_pr_policy(
            title="docs(guide): fix typo",
            body=docs_body_weak_ai,
            changed_files=["README.md", "docs/BOOT_GUIDE.md"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            today="2026-12-30",
        )
        self.assertTrue(res_docs["ok"], res_docs)
        self.assertTrue(res_docs["ai_policy"]["is_pure_docs_only"])

        # Same docs files, but linking a fork code PR -> MUST enforce Big-3 high+ gate!
        docs_with_fork = docs_body_weak_ai + "\n对应 Fork 仓 PR：GuangYiDing/AdrenoMetal#12\n"
        res_fork = cpp.evaluate_pr_policy(
            title="docs(gpu): note AdrenoMetal fix",
            body=docs_with_fork,
            changed_files=["docs/HARDWARE_REFERENCE.md"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            today="2026-12-30",
        )
        self.assertFalse(res_fork["ok"], res_fork)
        self.assertFalse(res_fork["ai_policy"]["is_pure_docs_only"])
        self.assertTrue(res_fork["ai_policy"]["model_gate_failed"])

    def test_ai_model_only_mode_for_fork_reusable_workflow(self) -> None:
        fork_body_ok = """
## Summary
Fix command buffer fence wait in AdrenoMetal.

## AI-Assisted Disclosure
- Used AI: Yes
- Tool & Model: Codex (GPT-6.3 Astra)
- Reasoning Effort: xhigh
"""
        res_ok = cpp.evaluate_pr_policy(
            title="Fix fence wait",
            body=fork_body_ok,
            changed_files=["src/metal_fence.mm"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            ai_model_only=True,
            today="2026-12-30",
        )
        self.assertTrue(res_ok["ok"], res_ok)
        md_ok = cpp.render_markdown(res_ok)
        self.assertIn(cpp.AI_MODEL_COMMENT_MARKER, md_ok)
        self.assertNotIn(cpp.COMMENT_MARKER, md_ok)

        fork_body_bad = """
## Summary
Tweak shader compiler.

## AI-Assisted Disclosure
- Used AI: Yes
- Tool & Model: Cursor (Qwen3-Coder)
- Reasoning Effort: medium
"""
        res_bad = cpp.evaluate_pr_policy(
            title="Tweak shader",
            body=fork_body_bad,
            changed_files=["src/shader.cpp"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            ai_model_only=True,
            today="2026-12-30",
        )
        self.assertFalse(res_bad["ok"])
        md_bad = cpp.render_markdown(res_bad)
        self.assertIn(cpp.AI_MODEL_COMMENT_MARKER, md_bad)
        self.assertIn("保证核心功能的质量", md_bad)

        # policy:exempt works in --ai-model-only mode too
        res_ex = cpp.evaluate_pr_policy(
            title="Tweak shader",
            body=fork_body_bad,
            changed_files=["src/shader.cpp"],
            labels=["policy:exempt"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            ai_model_only=True,
            today="2026-12-30",
        )
        self.assertTrue(res_ex["ok"])
        self.assertTrue(res_ex["exempted"])

    def test_expired_manual_override_is_not_accepted(self) -> None:
        # Claude Opus 4.6 transition override expires 2027-06-30
        body = _code_body_with_ai("  - 是否使用：`是`\n  - 工具与具体模型名称：`Claude Code (Claude Opus 4.6, high)`")
        res_before = cpp.evaluate_pr_policy(
            title="fix(scripts): test",
            body=body,
            changed_files=["scripts/check_pr_hygiene.py"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            today="2027-06-30",
        )
        self.assertTrue(res_before["ok"], res_before)

        res_after = cpp.evaluate_pr_policy(
            title="fix(scripts): test",
            body=body,
            changed_files=["scripts/check_pr_hygiene.py"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            today="2027-07-01",
        )
        self.assertFalse(res_after["ok"], "Expired override must not be accepted")

        # Malformed expires_at in manual_overrides must fail closed (never eternal)
        malformed_policy = json.loads(json.dumps(TEST_POLICY))
        malformed_policy["manual_overrides"][0]["expires_at"] = "2027-02-30"
        res_malformed = cpp.evaluate_pr_policy(
            title="fix(scripts): test",
            body=body,
            changed_files=["scripts/check_pr_hygiene.py"],
            policy_data=malformed_policy,
            repo_root=ROOT,
            today="2026-12-30",
        )
        self.assertFalse(res_malformed["ok"], "Malformed expires_at must fail closed")

    def test_example_paren_stripper_linear_time_and_nested_parens(self) -> None:
        # Adversarial unclosed & deeply nested inputs must stay strictly O(n) (< 0.1s)
        for hostile in (
            "(" * 20000,
            "（" * 20000,
            "(" * 10000 + ")" * 10000,
            "Tool & Model (" + ("a" * 80) + " (e.g. " + ("b" * 80) + ": Codex (GPT-6.3 Astra, xhigh)",
        ):
            t0 = time.monotonic()
            res = cpp._strip_example_parens(hostile)
            elapsed = time.monotonic() - t0
            self.assertLess(elapsed, 0.1, f"_strip_example_parens took {elapsed:.3f}s")
            if hostile.startswith(("(", "（")):
                self.assertEqual(res, hostile)

        # Nested parens inside English & Chinese examples stripped cleanly while preserving value
        en_line = "- Tool & Model (e.g., Claude Code (Claude Opus 5.6), Codex (GPT-6.3 Astra)): Antigravity (Gemini 4 Neon, high)"
        self.assertEqual(cpp._strip_example_parens(en_line), "- Tool & Model : Antigravity (Gemini 4 Neon, high)")

        zh_line = "- 若使用，请注明工具与**具体模型名称**（例如：`Claude Code (Claude Opus 5.6)`、`Codex (GPT-6.3 Astra)`）：`DeepSeek-R1`"
        self.assertEqual(cpp._strip_example_parens(zh_line), "- 若使用，请注明工具与**具体模型名称**：`DeepSeek-R1`")

    def test_inline_styled_yes_no_with_trailing_explanation_and_sync_pr_body(self) -> None:
        # Exact PR body emitted by .github/workflows/sync-ai-models.yml MUST pass with 0 errors
        sync_pr_body = "\n".join(
            [
                "## 变更摘要与根因 / Summary & Root Cause",
                "- 关联 Issue：无（定期自动同步 Artificial Analysis Big-3 模型基线）",
                "- 变更动机与根因：自动同步 `.github/ai_model_policy.json` 与 Artificial Analysis Intelligence Index 最新 Big-3（Anthropic / OpenAI / Google）旗舰与次旗舰模型快照。",
                "",
                "## 验证级别与实证 / Verification",
                "- [x] `host-only` — 已在 GitHub Actions 运行 `test_sync_ai_model_policy.py` 与 `test_check_pr_policy.py` 全部通过",
                "- 验证基于的基线 Commit SHA：`9d66367`",
                "",
                "## 提交前强制检查 / Mandatory Checklist",
                "- [x] **已阅读并遵守项目公开工作流**",
                "- [x] **单 PR 单职责**（仅更新 `.github/ai_model_policy.json`）",
                "- [x] **无专有/敏感文件或隐私信息**",
                "- [x] **AI 辅助声明 / AI-Assisted Disclosure**",
                "  - 是否使用：`否`（由确定性脚本 `scripts/sync_ai_model_policy.py` 自动生成）",
            ]
        )
        res_sync = cpp.evaluate_pr_policy(
            title="chore(policy): sync Artificial Analysis Big-3 AI model baseline",
            body=sync_pr_body,
            changed_files=[".github/ai_model_policy.json"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
        )
        self.assertTrue(res_sync["ok"], res_sync)
        self.assertEqual(res_sync["errors"], [])
        self.assertFalse(res_sync["ai_policy"]["ai_used"])

        # Inline-styled `否` / `No` with trailing explanation in both Chinese & English
        for no_line in (
            "  - 是否使用：`否`（纯人工手写）",
            "  - 是否使用：**否**（未用 AI）",
            "  - Used AI: `No` (handwritten)",
            "  - Used AI: **No**, written manually",
        ):
            res_no = cpp.evaluate_pr_policy(
                title="fix(scripts): manual fix",
                body=_code_body_with_ai(no_line),
                changed_files=["scripts/check_pr_hygiene.py"],
                policy_data=TEST_POLICY,
                repo_root=ROOT,
            )
            self.assertTrue(res_no["ok"], f"Expected PASS for {no_line}: {res_no}")
            self.assertFalse(res_no["ai_policy"]["ai_used"], no_line)

        # Inline-styled `是` with trailing explanation + valid Big-3 model & high effort
        yes_ai = (
            "  - 是否使用：`是`（已逐行审阅）\n"
            "  - 工具与具体模型名称：`Claude Code (Claude Opus 5.6, high)`"
        )
        res_yes = cpp.evaluate_pr_policy(
            title="fix(scripts): ai-assisted fix",
            body=_code_body_with_ai(yes_ai),
            changed_files=["scripts/check_pr_hygiene.py"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            today="2026-12-30",
        )
        self.assertTrue(res_yes["ok"], res_yes)
        self.assertTrue(res_yes["ai_policy"]["ai_used"])

    def test_prose_mention_in_summary_and_bold_no_and_yes_no_label(self) -> None:
        # Summary prose mentions `AI 辅助声明`, while real checklist block is at bottom with bold `**否**`
        body_prose_and_bold = """
## 变更摘要与根因 / Summary & Root Cause
- 核心改动：更新了 AI 辅助声明检查逻辑并补充单测。

## 验证级别与实证 / Verification
- [x] `host-only`
- 验证基于的基线 Commit SHA：`596ec68`

## 提交前强制检查 / Mandatory Checklist
- [x] 已阅读并遵守项目公开工作流
- [x] 单 PR 单职责
- [x] 无专有/敏感文件或隐私信息
- [x] **AI 辅助声明 / AI-Assisted Disclosure**
  - 是否使用（否/是）：**否**
"""
        res = cpp.evaluate_pr_policy(
            title="fix(ci): tighten AI disclosure parser",
            body=body_prose_and_bold,
            changed_files=["scripts/check_pr_policy.py"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
        )
        self.assertTrue(res["ok"], res)
        self.assertFalse(res["ai_policy"]["ai_used"])

        # English fork template with `(Yes/No)` in label and `*No*` in value
        fork_label_body = """
## AI-Assisted Disclosure
- Used AI (Yes/No): *No*
"""
        res_en = cpp.evaluate_pr_policy(
            title="Fix minor bug",
            body=fork_label_body,
            changed_files=["src/foo.cpp"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            ai_model_only=True,
        )
        self.assertTrue(res_en["ok"], res_en)
        self.assertFalse(res_en["ai_policy"]["ai_used"])

    def test_untrusted_pr_strings_sanitized_in_comment_and_invalid_today_cli(self) -> None:
        malicious_model = "BadModel`\n\n[click](https://evil.example)\n```" + ("x" * 200)
        body = _code_body_with_ai(
            f"  - 是否使用：`是`\n  - 工具与具体模型名称：{malicious_model}\n  - 推理/思考强度：`high`"
        )
        res = cpp.evaluate_pr_policy(
            title="fix(scripts): test",
            body=body,
            changed_files=["scripts/check_pr_hygiene.py"],
            policy_data=TEST_POLICY,
            repo_root=ROOT,
            today="2026-12-30",
        )
        self.assertFalse(res["ok"])
        md = cpp.render_markdown(res)
        self.assertNotIn("BadModel`\n", md)
        self.assertNotIn("```", md)
        self.assertLessEqual(len(md), cpp.MAX_COMMENT_CHARS)

        # CLI rejects invalid --today with exit code 2
        with tempfile.TemporaryDirectory() as td:
            meta = Path(td) / "meta.json"
            meta.write_text(json.dumps({"title": "t", "body": body}), encoding="utf-8")
            rc = cpp.main(["--meta", str(meta), "--today", "2026-02-30"])
            self.assertEqual(rc, 2)

    def test_pr_policy_and_reusable_and_sync_workflow_security_invariants(self) -> None:
        """Guard PR policy, reusable fork policy, and AA sync workflows against checkout/injection bugs."""
        # 1. pr-policy.yml
        wf = ROOT / ".github/workflows/pr-policy.yml"
        self.assertTrue(wf.is_file(), "Missing .github/workflows/pr-policy.yml")
        text = wf.read_text(encoding="utf-8")
        non_comment = "\n".join(ln for ln in text.splitlines() if not ln.lstrip().startswith("#"))
        self.assertIn("pull_request_target:", non_comment)
        self.assertIn("ref: ${{ github.event.pull_request.base.ref }}", non_comment)
        self.assertNotRegex(non_comment, r"\bref:\s*.*pull_request\.head")
        self.assertNotIn("github.event.pull_request.head", non_comment)
        self.assertNotRegex(non_comment, r"\$\{\{\s*github\.event\.pull_request\.(title|body)\s*\}\}")
        self.assertIn("PR Policy Check", non_comment)
        self.assertIn("persist-credentials: false", non_comment)
        self.assertIn("--commits", non_comment)
        self.assertIn("fs.existsSync(resultJsonPath)", non_comment)
        self.assertIn("fs.existsSync(commentMdPath)", non_comment)
        self.assertIn("=== 'github-actions[bot]'", non_comment)

        # 2. reusable-ai-model-policy.yml
        rwf = ROOT / ".github/workflows/reusable-ai-model-policy.yml"
        self.assertTrue(rwf.is_file(), "Missing .github/workflows/reusable-ai-model-policy.yml")
        rtext = rwf.read_text(encoding="utf-8")
        r_non_comment = "\n".join(ln for ln in rtext.splitlines() if not ln.lstrip().startswith("#"))
        self.assertIn("workflow_call:", r_non_comment)
        self.assertIn("repository: GuangYiDing/OPPO-Pad-Mini-macOS-Release", r_non_comment)
        self.assertIn("ref: main", r_non_comment)
        self.assertIn("persist-credentials: false", r_non_comment)
        self.assertNotRegex(r_non_comment, r"\bref:\s*.*pull_request\.head")
        self.assertNotIn("github.event.pull_request.head", r_non_comment)
        self.assertNotRegex(r_non_comment, r"\$\{\{\s*github\.event\.pull_request\.(title|body)\s*\}\}")
        self.assertIn("--ai-model-only", r_non_comment)
        self.assertIn("AI Model Policy Check", r_non_comment)
        self.assertIn("<!-- opd2515-ai-model-policy -->", r_non_comment)
        self.assertIn("fs.existsSync(resultJsonPath)", r_non_comment)
        self.assertIn("fs.existsSync(commentMdPath)", r_non_comment)
        self.assertIn("=== 'github-actions[bot]'", r_non_comment)

        # 3. sync-ai-models.yml
        swf = ROOT / ".github/workflows/sync-ai-models.yml"
        self.assertTrue(swf.is_file(), "Missing .github/workflows/sync-ai-models.yml")
        stext = swf.read_text(encoding="utf-8")
        s_non_comment = "\n".join(ln for ln in stext.splitlines() if not ln.lstrip().startswith("#"))
        self.assertIn("schedule:", s_non_comment)
        self.assertIn("workflow_dispatch:", s_non_comment)
        self.assertIn("ARTIFICIAL_ANALYSIS_API_KEY", s_non_comment)
        self.assertIn("persist-credentials: false", s_non_comment)
        self.assertIn("scripts/sync_ai_model_policy.py", s_non_comment)
        self.assertIn("tests/test_sync_ai_model_policy.py", s_non_comment)
        self.assertIn("chore/sync-aa-ai-models", s_non_comment)
        self.assertIn("::add-mask::${AUTH_HEADER}", s_non_comment)

        # Optional PyYAML validation if available in environment
        try:
            import yaml  # type: ignore
        except ImportError:
            yaml = None
        if yaml is not None:
            for p in (wf, rwf, swf):
                parsed = yaml.safe_load(p.read_text(encoding="utf-8"))
                self.assertIsInstance(parsed, dict, f"Invalid YAML in {p.name}")


if __name__ == "__main__":
    unittest.main()
