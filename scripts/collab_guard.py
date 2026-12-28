#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""OPD2515 Multi-Developer Collaboration Guard (Issue Claiming & PR File-Overlap Detection).

Pure standard-library static metadata analyzer designed to be 100% safe on
untrusted GitHub events (`issue_comment`, `pull_request_target`):
  - Never executes code from PR branches and never shells out.
  - Parses only structured JSON metadata supplied by GitHub Actions / CLI.
  - Sanitizes untrusted strings before rendering Markdown comments.

Subcommands:
  1. `parse-claim`:
       Evaluates `/claim`, `/investigate`, and `/unclaim` issue comments,
       enforcing conflict protection (no silent stealing), clean interop with
       triage-only auto-assignees (`issue-triage.yml`), maintainer override via
       explicit `/unclaim @user`, and external-contributor claim tracking via a
       trusted `github-actions[bot]` HTML marker.
  2. `check-overlap`:
       Detects exact file-path collisions (including renamed files) between a
       PR (including Draft PRs) and other currently open PRs authored by
       *different* developers, while excluding shared registration/index files
       to avoid false alarms.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any

CLAIM_STATE_MARKER_PREFIX = "<!-- opd2515-claim-state:"
CLAIM_STATE_RE = re.compile(r"<!--\s*opd2515-claim-state:\s*(\{.*?\})\s*-->")
OVERLAP_COMMENT_MARKER = "<!-- opd2515-pr-overlap -->"

LABEL_IN_PROGRESS = "status:in-progress"
LABEL_INVESTIGATING = "status:investigating"
STATUS_LABELS = frozenset({LABEL_IN_PROGRESS, LABEL_INVESTIGATING})

TRUSTED_BOT_LOGIN = "github-actions[bot]"
MAINTAINER_ASSOCIATIONS = frozenset({"OWNER", "MEMBER", "COLLABORATOR"})

# Files legitimately touched by many unrelated PRs (registration tables, indices, docs).
DEFAULT_IGNORED_SHARED_FILES = frozenset(
    {
        "scripts/preflight_audit.py",
        "docs/LESSONS_LEARNED.md",
        "README.md",
        "README_EN.md",
        "CHANGELOG.md",
        "releases/SHA256SUMS.txt",
        "releases/ota-manifest.json",
    }
)

# Standalone slash command at the beginning of a non-quoted, non-fenced line.
CLAIM_CMD_RE = re.compile(
    r"^\s*/(claim|investigate|unclaim)(?:\s+(.*))?$",
    re.IGNORECASE,
)
# Matches `@handle` at the start of `/unclaim` arguments, allowing trailing CJK/ASCII punctuation.
LEADING_AT_HANDLE_RE = re.compile(
    r"^@([A-Za-z0-9](?:[A-Za-z0-9-]{0,37}[A-Za-z0-9])?)(?:$|[\s,，:：.。;；!！?？)）\]】])"
)
SAFE_GITHUB_PR_URL_RE = re.compile(
    r"^https://github\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+/pull/\d+$"
)


def _norm_login(login: str | None) -> str:
    return (login or "").strip().lstrip("@").lower()


def _clean_str_list(values: Any) -> list[str]:
    if not isinstance(values, (list, tuple, set)):
        return []
    out: list[str] = []
    for item in values:
        if item is None:
            continue
        s = str(item).strip()
        if s:
            out.append(s)
    return out


def _dedup_logins(logins: list[str]) -> list[str]:
    out: list[str] = []
    seen: set[str] = set()
    for login in logins:
        n = _norm_login(login)
        if n and n not in seen:
            out.append(login)
            seen.add(n)
    return out


def _sanitize_md_inline(text: str, max_len: int = 120, *, neutralize_mentions: bool = False) -> str:
    """Sanitize untrusted text for safe inline Markdown & GFM table rendering."""
    cleaned = re.sub(r"[\r\n\t]+", " ", text or "").strip()
    if len(cleaned) > max_len:
        cleaned = cleaned[: max_len - 3].rstrip() + "..."
    # Escape backslashes first so literal `\|` cannot break out of GFM pipe tables.
    cleaned = cleaned.replace("\\", "\\\\")
    cleaned = cleaned.replace("`", "'").replace("<", "&lt;").replace(">", "&gt;")
    cleaned = cleaned.replace("[", "\\[").replace("]", "\\]").replace("|", "\\|")
    if neutralize_mentions:
        cleaned = re.sub(r"(?<![A-Za-z0-9_-])@([A-Za-z0-9])", "@\u200b\\1", cleaned)
    return cleaned


def _strip_code_and_quotes(body: str) -> list[str]:
    """Return non-quoted, non-fenced lines from a GitHub comment body (CommonMark-aware)."""
    lines: list[str] = []
    in_fence = False
    fence_char = ""
    fence_len = 0
    for raw in (body or "").splitlines():
        stripped = raw.lstrip()
        if not in_fence:
            open_match = re.match(r"^(`{3,}|~{3,})(.*)$", stripped)
            if open_match:
                token = open_match.group(1)
                rest = open_match.group(2)
                # CommonMark: info string for backtick fence cannot contain backticks;
                # treat single-line ```inline``` as an inline code span, not a block fence.
                if token[0] == "`" and "`" in rest:
                    continue
                in_fence = True
                fence_char = token[0]
                fence_len = len(token)
                continue
            if stripped.startswith(">"):
                continue
            lines.append(raw)
        else:
            # CommonMark: closing code fence must contain only fence chars + optional whitespace.
            close_pat = rf"^{re.escape(fence_char)}{{{fence_len},}}\s*$"
            if re.match(close_pat, stripped):
                in_fence = False
            continue
    return lines


def _extract_claimers_from_state_dict(parsed: dict[str, Any]) -> list[str]:
    claimers: list[str] = []
    raw_list = parsed.get("claimers")
    if isinstance(raw_list, list):
        claimers.extend(_clean_str_list(raw_list))
    legacy = parsed.get("claimer")
    if isinstance(legacy, str) and legacy.strip():
        claimers.append(legacy.strip())
    return _dedup_logins(claimers)


def extract_claim_state_from_comments(comments: list[dict[str, Any]]) -> dict[str, Any] | None:
    """Read the latest `opd2515-claim-state` marker from trusted `github-actions[bot]` comments."""
    latest: dict[str, Any] | None = None
    for item in comments:
        if not isinstance(item, dict):
            continue
        author = str(item.get("author") or "").strip().lower()
        if author != TRUSTED_BOT_LOGIN:
            continue
        body = str(item.get("body") or "")
        for match in CLAIM_STATE_RE.finditer(body):
            try:
                parsed = json.loads(match.group(1))
            except json.JSONDecodeError:
                continue
            if isinstance(parsed, dict):
                claimers = _extract_claimers_from_state_dict(parsed)
                assigned = _dedup_logins(_clean_str_list(parsed.get("assigned_claimers")))
                mode = str(parsed.get("mode") or "").strip()
                latest = {
                    "claimers": claimers,
                    "claimer": claimers[0] if claimers else "",
                    "assigned_claimers": assigned,
                    "mode": mode,
                }
    return latest


def format_claim_state_marker(
    claimers: list[str],
    mode: str | None,
    assigned_claimers: list[str] | None = None,
) -> str:
    deduped = _dedup_logins(claimers)
    deduped_norms = {_norm_login(c) for c in deduped}
    assigned = [
        a for a in _dedup_logins(assigned_claimers or []) if _norm_login(a) in deduped_norms
    ]
    payload = {
        "assigned_claimers": assigned,
        "claimer": deduped[0] if deduped else "",
        "claimers": deduped,
        "mode": mode or "",
    }
    return f"{CLAIM_STATE_MARKER_PREFIX} {json.dumps(payload, sort_keys=True)} -->"


def stamp_assigned_claimers_in_comment(
    comment: str,
    live_assignees: list[str],
) -> str:
    """Update `assigned_claimers` inside a rendered claim comment to match live GitHub assignees."""
    live_norms = {_norm_login(a) for a in _clean_str_list(live_assignees)}

    def _repl(match: re.Match[str]) -> str:
        try:
            parsed = json.loads(match.group(1))
        except json.JSONDecodeError:
            return match.group(0)
        if not isinstance(parsed, dict):
            return match.group(0)
        claimers = _extract_claimers_from_state_dict(parsed)
        assigned = [c for c in claimers if _norm_login(c) in live_norms]
        mode = str(parsed.get("mode") or "")
        return format_claim_state_marker(claimers, mode, assigned_claimers=assigned)

    return CLAIM_STATE_RE.sub(_repl, comment, count=1)


def parse_claim_command(body: str) -> tuple[str | None, str]:
    """Return `(command, arg_text)` for the first standalone `/claim|investigate|unclaim` line."""
    for line in _strip_code_and_quotes(body):
        m = CLAIM_CMD_RE.match(line)
        if m:
            cmd = m.group(1).lower()
            arg = (m.group(2) or "").strip()
            return cmd, arg
    return None, ""


def _parse_issue_number(raw: Any) -> int:
    try:
        val = int(raw or 0)
    except (TypeError, ValueError):
        return 0
    return val if val > 0 else 0


def evaluate_claim_comment(meta: dict[str, Any]) -> dict[str, Any]:
    """Evaluate a GitHub `issue_comment` event for `/claim`, `/investigate`, `/unclaim`.

    Active-claim contract (symmetric with `issue-triage.yml` auto-assign):
      - `issue-triage.yml` may auto-assign domain owners without adding `status:*`.
        Such assignees are treated as triage/review owners (not WIP locks) so
        contributors can still `/claim` or `/investigate` the issue.
      - Once `status:in-progress` or `status:investigating` is present:
          * If bot `marker_claimers` is non-empty, those are the active WIP holders.
          * Otherwise (manual UI claim), current `assignees` are the active WIP holders.
      - If no `status:*` label is present (e.g. manually cleared in UI or reopened),
        stale historical `marker_claimers` are ignored (preventing ghost claims).
    """
    author = str(meta.get("author") or "").strip()
    author_norm = _norm_login(author)
    assoc = str(meta.get("author_association") or "").upper()
    is_maintainer = assoc in MAINTAINER_ASSOCIATIONS
    is_pr = bool(meta.get("is_pull_request"))
    issue_state = str(meta.get("issue_state") or "open").lower()
    issue_num = _parse_issue_number(meta.get("issue_number"))
    assignees = _dedup_logins(_clean_str_list(meta.get("assignees")))
    labels = _clean_str_list(meta.get("labels"))
    has_status_label = any(l in STATUS_LABELS for l in labels)

    raw_marker_claimers = _clean_str_list(meta.get("marker_claimers"))
    legacy_marker_claimer = str(meta.get("marker_claimer") or "").strip()
    if legacy_marker_claimer:
        raw_marker_claimers.append(legacy_marker_claimer)
    marker_assigned_norms = {_norm_login(a) for a in _clean_str_list(meta.get("marker_assigned_claimers"))}
    assignee_norms = {_norm_login(a) for a in assignees}

    # Ignore historical marker claimers if no status:* label is active (prevents UI-drift ghosting).
    # Also prune claimers that WERE assigned on GitHub (`marker_assigned_claimers`) but are no
    # longer in `assignees` (proving manual UI unassignment/reassignment), while preserving
    # unassignable external contributors (who were never in `marker_assigned_claimers`).
    if has_status_label:
        active_marker_claimers = [
            c
            for c in _dedup_logins(raw_marker_claimers)
            if _norm_login(c) not in marker_assigned_norms or _norm_login(c) in assignee_norms
        ]
    else:
        active_marker_claimers = []

    base_noop: dict[str, Any] = {
        "handled": False,
        "action": "none",
        "assignees_to_add": [],
        "assignees_to_remove": [],
        "labels_to_add": [],
        "labels_to_remove": [],
        "comment": "",
        "new_marker_claimer": None,
        "new_marker_claimers": None,
        "new_marker_mode": None,
    }

    if not author or author_norm.endswith("[bot]"):
        return base_noop

    cmd, arg = parse_claim_command(str(meta.get("body") or ""))
    if cmd is None:
        return base_noop

    if is_pr:
        return {
            **base_noop,
            "handled": True,
            "action": "ignored_pr",
            "comment": (
                f"ℹ️ @{author}：`/{cmd}` 仅适用于 **Issue** 认领，PR 本身已经代表正在进行中的开发。"
            ),
        }

    if issue_state != "open":
        return {
            **base_noop,
            "handled": True,
            "action": "ignored_closed",
            "comment": f"ℹ️ @{author}：该 Issue 已关闭，无法执行 `/{cmd}`。",
        }

    # Determine active WIP holders vs triage-only assignees
    if has_status_label:
        holders = active_marker_claimers if active_marker_claimers else list(assignees)
    else:
        holders = []

    holder_norms = {_norm_login(h) for h in holders}
    other_holders = [h for h in holders if _norm_login(h) != author_norm]
    actor_is_holder = author_norm in holder_norms

    if cmd in ("claim", "investigate"):
        target_label = LABEL_IN_PROGRESS if cmd == "claim" else LABEL_INVESTIGATING
        other_label = LABEL_INVESTIGATING if cmd == "claim" else LABEL_IN_PROGRESS
        mode_name = "in-progress" if cmd == "claim" else "investigating"
        mode_zh = "开发中（In Progress）" if cmd == "claim" else "调研/逆向中（Investigating）"

        if other_holders and not actor_is_holder:
            holders_md = ", ".join(f"`@{_sanitize_md_inline(h, 40)}`" for h in other_holders)
            return {
                **base_noop,
                "handled": True,
                "action": "conflict",
                "comment": (
                    f"⚠️ @{author}：本 Issue 当前已被 {holders_md} 认领，为避免重复开发暂未覆盖指派。\n\n"
                    "- 如希望协作推进，请直接在本 Issue 评论区与当前认领人对齐分工；\n"
                    "- 如原认领已超过 7 天无 Draft PR 或进展更新，可请维护者评论 `/unclaim @原认领人` 释放后再认领。"
                ),
            }

        labels_to_add = [target_label] if target_label not in labels else []
        labels_to_remove = [other_label] if other_label in labels else []
        assignees_to_add = [author] if all(_norm_login(a) != author_norm for a in assignees) else []

        # Preserve all active WIP co-holders (manual UI or bot marker); triage-only assignees
        # are already excluded because `holders` is empty when `not has_status_label`.
        new_claimers = _dedup_logins([*holders, author])
        marker = format_claim_state_marker(new_claimers, mode_name)

        triage_owners = [a for a in assignees if _norm_login(a) != author_norm and _norm_login(a) not in holder_norms]
        triage_line = ""
        if triage_owners and not has_status_label:
            owners_md = ", ".join(f"`@{_sanitize_md_inline(o, 40)}`" for o in triage_owners)
            triage_line = f"\n- 领域跟进人：{owners_md}（自动分诊指派保留，建议在方案确定后同步对齐）"

        note_line = ""
        if arg:
            note_line = f"\n- 备注：{_sanitize_md_inline(arg, 160, neutralize_mentions=True)}"

        refs_hint = f"`Refs #{issue_num}`" if issue_num > 0 else "`Refs #<Issue编号>`"
        comment = (
            f"{marker}\n"
            f"✅ 已登记 `@{author}` 认领本 Issue，当前状态：**{mode_zh}**（`{target_label}`）。"
            f"{triage_line}{note_line}\n\n"
            f"- 建议尽快开启 **Draft PR** 并在描述中写入 {refs_hint}（如仅在调研阶段也可在评论区定期同步结论）；\n"
            "- 如需放弃或移交认领，请评论 `/unclaim`。"
        )
        return {
            "handled": True,
            "action": cmd,
            "assignees_to_add": assignees_to_add,
            "assignees_to_remove": [],
            "labels_to_add": labels_to_add,
            "labels_to_remove": labels_to_remove,
            "comment": comment,
            "new_marker_claimer": new_claimers[0],
            "new_marker_claimers": new_claimers,
            "new_marker_mode": mode_name,
        }

    # cmd == "unclaim"
    target_user: str | None = None
    if arg.startswith("@"):
        hm = LEADING_AT_HANDLE_RE.match(arg)
        if not hm:
            return {
                **base_noop,
                "handled": True,
                "action": "invalid_target",
                "comment": (
                    f"⚠️ @{author}：未能解析有效的 GitHub 用户名。释放他人认领请使用 `/unclaim @用户名`。"
                ),
            }
        target_user = hm.group(1)

    if target_user is not None and _norm_login(target_user) != author_norm:
        if not is_maintainer:
            return {
                **base_noop,
                "handled": True,
                "action": "denied_unclaim",
                "comment": (
                    f"⛔ @{author}：仅仓库维护者/协作者可以释放他人的认领（`@{_sanitize_md_inline(target_user, 40)}`）。"
                ),
            }
        target_norm = _norm_login(target_user)
        in_holders = target_norm in holder_norms
        in_assignees = any(_norm_login(a) == target_norm for a in assignees)
        if not in_holders and not in_assignees:
            return {
                **base_noop,
                "handled": True,
                "action": "not_claimed_by_target",
                "comment": f"ℹ️ @{author}：`@{_sanitize_md_inline(target_user, 40)}` 当前并未认领本 Issue。",
            }
        remove_assignees = [a for a in assignees if _norm_login(a) == target_norm]
        remaining_holders = [h for h in holders if _norm_login(h) != target_norm]
        new_marker_claimers = list(remaining_holders)
        labels_to_remove = (
            [l for l in (LABEL_IN_PROGRESS, LABEL_INVESTIGATING) if l in labels]
            if not remaining_holders
            else []
        )
        fallback_mode = (
            "in-progress"
            if LABEL_IN_PROGRESS in labels
            else ("investigating" if LABEL_INVESTIGATING in labels else "")
        )
        new_mode = (str(meta.get("marker_mode") or "").strip() or fallback_mode) if new_marker_claimers else ""
        marker = format_claim_state_marker(new_marker_claimers, new_mode)
        return {
            "handled": True,
            "action": "unclaim",
            "assignees_to_add": [],
            "assignees_to_remove": remove_assignees,
            "labels_to_add": [],
            "labels_to_remove": labels_to_remove,
            "comment": (
                f"{marker}\n"
                f"🔓 维护者 @{author} 已释放 `@{_sanitize_md_inline(target_user, 40)}` 对本 Issue 的认领。"
                + (
                    "当前已恢复为可认领状态。"
                    if not remaining_holders
                    else f"剩余负责人：{', '.join('`@' + _sanitize_md_inline(r, 40) + '`' for r in remaining_holders)}。"
                )
            ),
            "new_marker_claimer": new_marker_claimers[0] if new_marker_claimers else "",
            "new_marker_claimers": new_marker_claimers,
            "new_marker_mode": new_mode,
        }

    # Self-unclaim or maintainer cleanup of orphan status labels
    if not holders:
        orphan_status = [l for l in (LABEL_IN_PROGRESS, LABEL_INVESTIGATING) if l in labels]
        if not orphan_status:
            return {
                **base_noop,
                "handled": True,
                "action": "not_claimed",
                "comment": f"ℹ️ @{author}：本 Issue 当前无人认领。",
            }
        if not is_maintainer:
            return {
                **base_noop,
                "handled": True,
                "action": "denied_unclaim",
                "comment": (
                    f"⛔ @{author}：本 Issue 当前无显式认领人，仅仓库维护者/协作者可清理残留的进行中状态标签。"
                ),
            }
        marker = format_claim_state_marker([], "")
        return {
            "handled": True,
            "action": "unclaim",
            "assignees_to_add": [],
            "assignees_to_remove": [],
            "labels_to_add": [],
            "labels_to_remove": orphan_status,
            "comment": f"{marker}\n🔓 维护者 @{author} 已清理本 Issue 的进行中状态标签，现已恢复为可认领状态。",
            "new_marker_claimer": "",
            "new_marker_claimers": [],
            "new_marker_mode": "",
        }

    if actor_is_holder:
        remove_assignees = [a for a in assignees if _norm_login(a) == author_norm]
        remaining_holders = [h for h in holders if _norm_login(h) != author_norm]
        new_marker_claimers = list(remaining_holders)
        labels_to_remove = (
            [l for l in (LABEL_IN_PROGRESS, LABEL_INVESTIGATING) if l in labels]
            if not remaining_holders
            else []
        )
        fallback_mode = (
            "in-progress"
            if LABEL_IN_PROGRESS in labels
            else ("investigating" if LABEL_INVESTIGATING in labels else "")
        )
        new_mode = (str(meta.get("marker_mode") or "").strip() or fallback_mode) if new_marker_claimers else ""
        marker = format_claim_state_marker(new_marker_claimers, new_mode)
        return {
            "handled": True,
            "action": "unclaim",
            "assignees_to_add": [],
            "assignees_to_remove": remove_assignees,
            "labels_to_add": [],
            "labels_to_remove": labels_to_remove,
            "comment": (
                f"{marker}\n"
                f"🔓 `@{author}` 已释放对本 Issue 的认领。"
                + (
                    "欢迎其他开发者评论 `/claim` 接手。"
                    if not remaining_holders
                    else f"剩余负责人：{', '.join('`@' + _sanitize_md_inline(r, 40) + '`' for r in remaining_holders)}。"
                )
            ),
            "new_marker_claimer": new_marker_claimers[0] if new_marker_claimers else "",
            "new_marker_claimers": new_marker_claimers,
            "new_marker_mode": new_mode,
        }

    # Actor is not a holder; maintainer bare `/unclaim` requires explicit `@user` to prevent accidents
    holders_md = ", ".join(f"`@{_sanitize_md_inline(h, 40)}`" for h in holders)
    if is_maintainer:
        return {
            **base_noop,
            "handled": True,
            "action": "need_explicit_target",
            "comment": (
                f"ℹ️ @{author}：本 Issue 当前由 {holders_md} 认领。为避免误操作，如需代为释放请使用 `/unclaim @用户名`。"
            ),
        }
    return {
        **base_noop,
        "handled": True,
        "action": "denied_unclaim",
        "comment": (
            f"⛔ @{author}：本 Issue 当前由 {holders_md} 认领，你无法取消他人的认领。"
        ),
    }


def detect_pr_overlaps(
    current_pr: dict[str, Any],
    other_prs: list[dict[str, Any]],
    *,
    ignored_files: frozenset[str] = DEFAULT_IGNORED_SHARED_FILES,
    include_same_author: bool = False,
) -> dict[str, Any]:
    """Find exact file-path overlaps between `current_pr` and other open PRs."""
    cur_num = _parse_issue_number(current_pr.get("number"))
    cur_author = _norm_login(str(current_pr.get("author") or ""))
    raw_cur_files = sorted(set(_clean_str_list(current_pr.get("files"))))
    ignored_in_cur = [f for f in raw_cur_files if f in ignored_files]
    cur_files = {f for f in raw_cur_files if f not in ignored_files}

    overlaps: list[dict[str, Any]] = []
    seen_other_nums: set[int] = set()
    if cur_files:
        for other in other_prs:
            if not isinstance(other, dict):
                continue
            other_num = _parse_issue_number(other.get("number"))
            if other_num <= 0 or other_num == cur_num or other_num in seen_other_nums:
                continue
            seen_other_nums.add(other_num)
            other_author_raw = str(other.get("author") or "").strip()
            other_author = _norm_login(other_author_raw)
            if not include_same_author and cur_author and other_author == cur_author:
                continue
            other_files = {
                f for f in _clean_str_list(other.get("files")) if f not in ignored_files
            }
            shared = sorted(cur_files & other_files)
            if not shared:
                continue
            overlaps.append(
                {
                    "number": other_num,
                    "author": other_author_raw,
                    "title": str(other.get("title") or ""),
                    "draft": bool(other.get("draft")),
                    "html_url": str(other.get("html_url") or ""),
                    "shared_files": shared,
                }
            )

    overlaps.sort(key=lambda item: (-len(item["shared_files"]), item["number"]))
    return {
        "pr_number": cur_num,
        "has_overlap": len(overlaps) > 0,
        "overlap_count": len(overlaps),
        "overlaps": overlaps,
        "ignored_shared_files": ignored_in_cur,
    }


def render_overlap_comment(result: dict[str, Any]) -> str:
    """Render an idempotent Markdown comment for PR file-overlap notifications."""
    if not result.get("has_overlap"):
        return (
            f"{OVERLAP_COMMENT_MARKER}\n"
            "✅ **并发修改检测（已解除）**：此前检测到的跨开发者 Open PR 文件重叠已不存在，当前无直接文件冲突。\n"
        )

    lines: list[str] = [
        OVERLAP_COMMENT_MARKER,
        "### ⚠️ 检测到与其他活跃 PR 修改了相同文件（防重复开发提醒）",
        "",
        "以下正在进行中的 PR（由其他开发者提交）与本 PR 修改了相同文件，建议在对应 PR 或关联 Issue 评论区提前对齐方案与边界，避免重复投入或合并冲突：",
        "",
        "| 活跃 PR | 状态 | 开发者 | 重叠文件 |",
        "| :--- | :--- | :--- | :--- |",
    ]
    for item in result["overlaps"]:
        num = _parse_issue_number(item.get("number"))
        title = _sanitize_md_inline(item.get("title") or "", max_len=70, neutralize_mentions=True)
        url = str(item.get("html_url") or "").strip()
        pr_ref = (
            f"[#{num}]({url}) {title}"
            if SAFE_GITHUB_PR_URL_RE.match(url)
            else f"#{num} {title}"
        )
        state_badge = "Draft" if item.get("draft") else "Open"
        author = _sanitize_md_inline(item.get("author") or "unknown", max_len=40)
        shared = list(item.get("shared_files") or [])
        shown = shared[:6]
        files_md = "<br>".join(f"`{_sanitize_md_inline(p, 90)}`" for p in shown)
        if len(shared) > len(shown):
            files_md += f"<br>…（共 {len(shared)} 个文件）"
        lines.append(f"| {pr_ref} | `{state_badge}` | `@{author}` | {files_md} |")

    lines.extend(
        [
            "",
            "> 本提醒仅作信息同步，**不会阻塞 CI 合入**；共享注册/索引类文件（如 `scripts/preflight_audit.py`、`docs/LESSONS_LEARNED.md`）已自动排除。",
        ]
    )
    return "\n".join(lines) + "\n"


def _cmd_parse_claim(args: argparse.Namespace) -> int:
    meta = json.loads(Path(args.meta).read_text(encoding="utf-8"))
    if args.comments:
        comments = json.loads(Path(args.comments).read_text(encoding="utf-8"))
        if isinstance(comments, list):
            state = extract_claim_state_from_comments(comments)
            if state:
                meta.setdefault("marker_claimers", state.get("claimers") or [])
                meta.setdefault("marker_claimer", state.get("claimer") or "")
                meta.setdefault("marker_assigned_claimers", state.get("assigned_claimers") or [])
                meta.setdefault("marker_mode", state.get("mode") or "")
    result = evaluate_claim_comment(meta)
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    else:
        print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0


def _cmd_check_overlap(args: argparse.Namespace) -> int:
    current_pr = json.loads(Path(args.current_pr).read_text(encoding="utf-8"))
    other_prs = json.loads(Path(args.other_prs).read_text(encoding="utf-8"))
    result = detect_pr_overlaps(
        current_pr,
        other_prs,
        include_same_author=bool(args.include_same_author),
    )
    comment = render_overlap_comment(result)
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    else:
        print(json.dumps(result, ensure_ascii=False, indent=2))
    if args.comment_out:
        Path(args.comment_out).write_text(comment, encoding="utf-8")
    return 0


def _cmd_stamp_marker(args: argparse.Namespace) -> int:
    comment_path = Path(args.comment)
    live_assignees = json.loads(Path(args.assignees).read_text(encoding="utf-8"))
    if not isinstance(live_assignees, list):
        live_assignees = []
    updated = stamp_assigned_claimers_in_comment(
        comment_path.read_text(encoding="utf-8"),
        live_assignees,
    )
    comment_path.write_text(updated, encoding="utf-8")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="OPD2515 collaboration guard (claim & PR overlap).")
    sub = parser.add_subparsers(dest="command", required=True)

    p_claim = sub.add_parser("parse-claim", help="Evaluate /claim, /investigate, /unclaim issue comments.")
    p_claim.add_argument("--meta", required=True, help="JSON file with comment & issue metadata.")
    p_claim.add_argument("--comments", help="Optional JSON file with prior issue comments to recover claim marker.")
    p_claim.add_argument("--json-out", help="Write evaluation result JSON to path.")
    p_claim.set_defaults(func=_cmd_parse_claim)

    p_stamp = sub.add_parser("stamp-marker", help="Stamp live GitHub assignees into a rendered claim comment marker.")
    p_stamp.add_argument("--comment", required=True, help="Markdown file containing the rendered claim comment (modified in place).")
    p_stamp.add_argument("--assignees", required=True, help="JSON list of live GitHub assignee logins.")
    p_stamp.set_defaults(func=_cmd_stamp_marker)

    p_ov = sub.add_parser("check-overlap", help="Detect exact file overlaps with other open PRs.")
    p_ov.add_argument("--current-pr", required=True, help="JSON file describing the current PR and its files.")
    p_ov.add_argument("--other-prs", required=True, help="JSON file listing other open PRs and their files.")
    p_ov.add_argument("--include-same-author", action="store_true", help="Also report overlaps with same-author PRs.")
    p_ov.add_argument("--json-out", help="Write overlap result JSON to path.")
    p_ov.add_argument("--comment-out", help="Write rendered Markdown comment to path.")
    p_ov.set_defaults(func=_cmd_check_overlap)

    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
