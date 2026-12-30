#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Sync Big-3 AI model baseline snapshot from Artificial Analysis API v2.

Fetches the free Artificial Analysis Intelligence Index endpoint (following API
pagination automatically):
  GET https://artificialanalysis.ai/api/v2/language/models/free
with HTTP header `x-api-key: <ARTIFICIAL_ANALYSIS_API_KEY>`, optionally probes:
  GET https://artificialanalysis.ai/api/v2/language/agents/coding
(gracefully falling back on Free-tier HTTP 401/403), selects up to 2 flagship &
sub-flagship reasoning families per Big-3 creator (Anthropic / OpenAI / Google),
preserves non-expired `manual_overrides`, validates the resulting policy fail-closed,
and atomically writes `.github/ai_model_policy.json`.

Exit codes:
  0: Success (or `--check-diff` found no semantic changes).
  1: Network, JSON parse, or fail-closed policy validation error (existing file preserved).
  2: CLI invocation / invalid argument / missing API key error.
  3: `--check-diff` detected semantic policy changes (distinct from error codes 1/2).

Pure Python standard library only (Python 3.9+, zero third-party pip packages).
"""

from __future__ import annotations

import argparse
import datetime as _dt
import json
import math
import os
import re
import sys
import tempfile
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

SCHEMA_VERSION = 1
SOURCE_URL = "https://artificialanalysis.ai/#intelligence"
DEFAULT_API_ENDPOINT = "https://artificialanalysis.ai/api/v2/language/models/free"
DEFAULT_CODING_AGENTS_ENDPOINT = "https://artificialanalysis.ai/api/v2/language/agents/coding"
DEFAULT_INDEX_VERSION = "Artificial Analysis Intelligence Index"

EXIT_DIFF_DETECTED = 3
DEFAULT_MAX_PAGES = 25

ALLOWED_CREATORS: Tuple[str, ...] = ("Anthropic", "OpenAI", "Google")
DEFAULT_MAX_FAMILIES_PER_CREATOR = 2
DEFAULT_MAX_SCORE_GAP_FROM_LEADER = 15.0

DEFAULT_ALLOWED_EFFORTS: Tuple[str, ...] = (
    "high",
    "xhigh",
    "extra-high",
    "extra_high",
    "max",
    "extended",
    "deep-think",
    "deep think",
    "deepthink",
    "ultrathink",
    "ultra-think",
    "ultra_think",
)
DEFAULT_DISALLOWED_EFFORTS: Tuple[str, ...] = (
    "none",
    "off",
    "non-reasoning",
    "no-reasoning",
    "non-thinking",
    "non thinking",
    "no-thinking",
    "minimal",
    "low",
    "medium",
    "med",
    "fast",
    "auto",
    "default",
)

# Normalized effort classification used while parsing AA model names/slugs.
# Order matters: negative forms (`non-reasoning` / `no-thinking` / `non-thinking`)
# MUST precede positive reasoning forms (`adaptive-reasoning`, `reasoning`, `thinking`).
_EFFORT_PATTERNS: Tuple[Tuple[str, str, re.Pattern[str]], ...] = (
    (
        "non-reasoning",
        "disallowed",
        re.compile(
            r"\b(?:non[\s_-]*reasoning|no[\s_-]*reasoning|non[\s_-]*thinking|no[\s_-]*thinking)\b",
            re.IGNORECASE,
        ),
    ),
    ("xhigh", "allowed", re.compile(r"\b(?:x[\s_-]*high|extra[\s_-]*high)\b", re.IGNORECASE)),
    ("deep-think", "allowed", re.compile(r"\bdeep[\s_-]*think\b", re.IGNORECASE)),
    ("ultrathink", "allowed", re.compile(r"\bultra[\s_-]*think\b", re.IGNORECASE)),
    ("extended", "allowed", re.compile(r"\bextended(?:[\s_-]*(?:thinking|reasoning))?\b", re.IGNORECASE)),
    ("minimal", "disallowed", re.compile(r"\bminimal\b", re.IGNORECASE)),
    ("medium", "disallowed", re.compile(r"\b(?:medium|med)\b", re.IGNORECASE)),
    ("low", "disallowed", re.compile(r"\blow\b", re.IGNORECASE)),
    ("none", "disallowed", re.compile(r"\b(?:none|off|fast|auto|default(?![\s_-]+fallback\b))\b", re.IGNORECASE)),
    ("max", "allowed", re.compile(r"\bmax\b", re.IGNORECASE)),
    ("high", "allowed", re.compile(r"\bhigh\b", re.IGNORECASE)),
    ("adaptive-reasoning", "allowed", re.compile(r"\badaptive[\s_-]*(?:reasoning|thinking)\b", re.IGNORECASE)),
    ("reasoning", "allowed", re.compile(r"\b(?:reasoning|thinking)\b", re.IGNORECASE)),
)

# Lightweight / non-flagship model tiers that are always excluded.
_LIGHTWEIGHT_SINGLE_TOKENS = frozenset(
    {
        "mini",
        "nano",
        "haiku",
        "lite",
        "micro",
        "tiny",
        "small",
        "spark",
    }
)
_LIGHTWEIGHT_PHRASE_RE = re.compile(r"\bflash[\s_-]+lite\b", re.IGNORECASE)

_CREATOR_ALIASES: Dict[str, str] = {
    "anthropic": "Anthropic",
    "openai": "OpenAI",
    "google": "Google",
    "google deepmind": "Google",
    "google-deepmind": "Google",
    "deepmind": "Google",
}

_PAREN_STRIP_TOKEN_RE = re.compile(
    r"(?:"
    r"\b(?:non[\s_-]*reasoning|no[\s_-]*reasoning|non[\s_-]*thinking|no[\s_-]*thinking|"
    r"adaptive[\s_-]*reasoning|adaptive[\s_-]*thinking|adaptive|reasoning|thinking|"
    r"extra[\s_-]*high|x[\s_-]*high|deep[\s_-]*think|ultra[\s_-]*think|extended|"
    r"high|max|medium|med|low|minimal|none|off|fast|auto|default[\s_-]*fallback|context[\s_-]*fallback|fallback|default|persistent|"
    r"preview|experimental|exp|beta|alpha|latest|snapshot|effort)\b"
    r"|\b20\d{2}(?:[-/]\d{2}(?:[-/]\d{2})?)?\b"
    r"|\b(?:jan|feb|mar|apr|may|jun|jul|aug|sep|sept|oct|nov|dec)\.?\s*'?\d{2,4}\b"
    r"|\b\d{2}-\d{2}\b"
    r")",
    re.IGNORECASE,
)

_TRAILING_QUALIFIER_RE = re.compile(
    r"(?:[\s/_-]+(?:"
    r"non[\s_-]*reasoning|no[\s_-]*reasoning|non[\s_-]*thinking|no[\s_-]*thinking|"
    r"adaptive[\s_-]*reasoning|adaptive[\s_-]*thinking|adaptive|"
    r"extended[\s_-]*thinking|extended[\s_-]*reasoning|"
    r"extra[\s_-]*high|x[\s_-]*high|deep[\s_-]*think|ultra[\s_-]*think|extended|"
    r"high|max|medium|med|low|minimal|none|off|fast|auto|default[\s_-]*fallback|context[\s_-]*fallback|fallback|default|persistent|"
    r"effort|reasoning|thinking|preview|experimental|exp|beta|alpha|latest|"
    r"20\d{2}-\d{2}-\d{2}|20\d{2}-\d{2}|20\d{6}"
    r"))+$",
    re.IGNORECASE,
)

_DATE_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")
_BARE_VERSION_RE = re.compile(r"^v?\d+(?:\.\d+)*$", re.IGNORECASE)


def parse_iso_date(val: Any) -> Optional[_dt.date]:
    """Strictly parse an ISO `YYYY-MM-DD` date string (rejecting e.g. `2026-02-30`)."""
    if not isinstance(val, str):
        return None
    s = val.strip()
    if len(s) != 10 or not _DATE_RE.match(s):
        return None
    try:
        return _dt.date.fromisoformat(s)
    except ValueError:
        return None


def normalize_creator(raw: Any) -> Optional[str]:
    """Map an AA model_creator dict or string to canonical Big-3 creator name."""
    if isinstance(raw, dict):
        for key in ("name", "slug", "id"):
            val = raw.get(key)
            if isinstance(val, str) and val.strip():
                hit = _CREATOR_ALIASES.get(val.strip().lower())
                if hit:
                    return hit
        return None
    if isinstance(raw, str) and raw.strip():
        return _CREATOR_ALIASES.get(raw.strip().lower())
    return None


def extract_creator(entry: Dict[str, Any]) -> Optional[str]:
    for key in ("model_creator", "creator", "organization", "provider"):
        if key in entry:
            hit = normalize_creator(entry[key])
            if hit:
                return hit
    return None


def is_lightweight_model(name: str, slug: str = "") -> bool:
    """Return True if model name/slug indicates a lightweight non-flagship tier."""
    combined = f"{name} {slug}"
    if _LIGHTWEIGHT_PHRASE_RE.search(combined):
        return True
    tokens = set(re.findall(r"[a-z0-9]+", combined.lower()))
    return bool(tokens & _LIGHTWEIGHT_SINGLE_TOKENS)


def parse_effort_from_model(name: str, slug: str = "") -> Tuple[Optional[str], Optional[str]]:
    """Extract (canonical_effort, classification['allowed'|'disallowed']) from AA name/slug.

    Inspects parenthetical groups in `name` first, then trailing qualifier tokens on
    `name` and `slug`, avoiding false matches inside base model names.
    """
    candidates: List[str] = []
    # 1. Parenthetical / bracketed segments in name (e.g. "(Max)", "(High)", "(Adaptive Reasoning)")
    for m in re.finditer(r"[\(\[]([^\)\]]+)[\)\]]", name or ""):
        candidates.append(m.group(1))
    # 2. Trailing qualifier suffixes in name and slug (e.g. "GPT-6.3 Medium Effort", "gpt-6-3-high-effort")
    for raw in (name or "", slug or ""):
        cleaned = re.sub(r"[\(\[][^\)\]]*[\)\]]", " ", raw).strip()
        m_trail = _TRAILING_QUALIFIER_RE.search(cleaned)
        if m_trail:
            candidates.append(m_trail.group(0))

    # Pattern-outer loop guarantees explicit effort levels (non-reasoning, medium, low,
    # high, xhigh, max, ...) across ALL segments beat generic adaptive-reasoning/reasoning fallbacks.
    for canon, kind, pat in _EFFORT_PATTERNS:
        for seg in candidates:
            if pat.search(seg):
                return canon, kind
    return None, None


def normalize_base_family(name: str, slug: str = "") -> Tuple[str, str]:
    """Strip effort/date/preview suffixes and return (family_id, clean_display_name)."""
    base = (name or "").strip() or (slug or "").strip()
    # Strip trailing parentheticals that describe effort/date/preview/reasoning mode
    while True:
        m = re.search(r"\s*[\(\[]([^\)\]]+)[\)\]]\s*$", base)
        if not m:
            break
        inner = m.group(1).strip()
        if _PAREN_STRIP_TOKEN_RE.search(inner):
            base = base[: m.start()].strip()
        else:
            break
    # Strip trailing non-parenthetical effort/preview/date qualifiers
    base = _TRAILING_QUALIFIER_RE.sub("", base).strip()
    base = re.sub(r"[\s/_-]+$", "", base).strip()
    base = re.sub(r"\s+", " ", base)
    family_id = re.sub(r"[^a-z0-9]+", "-", base.lower()).strip("-")
    if not family_id and slug:
        slug_clean = _TRAILING_QUALIFIER_RE.sub("", slug.strip()).strip("-_ ")
        family_id = re.sub(r"[^a-z0-9]+", "-", slug_clean.lower()).strip("-")
    if not base:
        base = family_id
    return family_id, base


def _coerce_positive_float(val: Any) -> Optional[float]:
    if isinstance(val, bool):
        return None
    if isinstance(val, (int, float)):
        fval = float(val)
        if math.isfinite(fval) and fval > 0.0:
            return round(fval, 2)
    elif isinstance(val, str):
        try:
            fval = float(val.strip())
            if math.isfinite(fval) and fval > 0.0:
                return round(fval, 2)
        except ValueError:
            return None
    return None


def extract_score(entry: Dict[str, Any], *, coding_mode: bool = False) -> Optional[float]:
    """Extract numeric benchmark score from an AA model or coding-agent entry."""
    evals = entry.get("evaluations")
    scores = entry.get("scores")
    containers: List[Dict[str, Any]] = []
    if isinstance(evals, dict):
        containers.append(evals)
    if isinstance(scores, dict):
        containers.append(scores)
    containers.append(entry)

    if coding_mode:
        keys = (
            "artificial_analysis_coding_agent_index",
            "coding_agent_index",
            "agentic_coding_index",
            "artificial_analysis_coding_index",
            "coding_index",
            "overall_score",
            "score",
            "artificial_analysis_intelligence_index",
            "intelligence_index",
        )
    else:
        keys = (
            "artificial_analysis_intelligence_index",
            "intelligence_index",
            "aa_intelligence_index",
            "overall_score",
            "score",
        )

    for container in containers:
        for key in keys:
            if key in container:
                val = _coerce_positive_float(container[key])
                if val is not None:
                    return val
    return None


def extract_entries_list(payload: Any) -> List[Dict[str, Any]]:
    """Unwrap list of model objects from AA API v2 response."""
    if isinstance(payload, list):
        return [x for x in payload if isinstance(x, dict)]
    if isinstance(payload, dict):
        for key in ("data", "models", "agents", "items", "results"):
            val = payload.get(key)
            if isinstance(val, list):
                return [x for x in val if isinstance(x, dict)]
    return []


def _format_index_version(val: Any) -> Optional[str]:
    if isinstance(val, bool) or val is None:
        return None
    if isinstance(val, (int, float)):
        if not math.isfinite(float(val)):
            return None
        s = f"{val:g}" if isinstance(val, float) else str(val)
        return f"{DEFAULT_INDEX_VERSION} v{s}"
    if isinstance(val, str):
        s = val.strip()
        if not s:
            return None
        if _BARE_VERSION_RE.match(s):
            ver = s[1:] if s.lower().startswith("v") else s
            return f"{DEFAULT_INDEX_VERSION} v{ver}"
        return s
    return None


def extract_index_version(payload: Any, fallback: str = DEFAULT_INDEX_VERSION) -> str:
    """Extract index version string from top-level fields, meta, or prompt_options."""
    if isinstance(payload, dict):
        containers: List[Dict[str, Any]] = [payload]
        for sub_key in ("meta", "prompt_options"):
            sub = payload.get(sub_key)
            if isinstance(sub, dict):
                containers.append(sub)
        for container in containers:
            for key in ("intelligence_index_version", "index_version", "benchmark_version", "version"):
                if key in container:
                    formatted = _format_index_version(container[key])
                    if formatted is not None:
                        return formatted
    return fallback


def _aggregate_families(
    entries: Sequence[Dict[str, Any]],
    allowed_creators: Sequence[str],
    *,
    coding_mode: bool = False,
) -> Dict[str, Dict[str, Dict[str, Any]]]:
    """Group valid Big-3 entries by (creator, family_id) enforcing effort qualification rules.

    Rule:
      - Exclude non-Big-3 creators and lightweight tiers (mini/nano/haiku/flash-lite/...).
      - Strip effort/date/preview suffixes so (Max) and (High) collapse into ONE family.
      - If a family has ANY explicit effort-suffixed entry in the dataset, ONLY score its
        positive reasoning / `high+` entries; medium/low/non-reasoning entries never qualify.
    """
    allowed_set = set(allowed_creators)
    raw_groups: Dict[Tuple[str, str], List[Dict[str, Any]]] = {}

    for entry in entries:
        creator = extract_creator(entry)
        if not creator or creator not in allowed_set:
            continue
        name = str(entry.get("name") or entry.get("model_name") or "").strip()
        slug = str(entry.get("slug") or entry.get("model_slug") or entry.get("id") or "").strip()
        if not name and not slug:
            continue
        if is_lightweight_model(name, slug):
            continue
        score = extract_score(entry, coding_mode=coding_mode)
        if score is None:
            continue

        effort, effort_kind = parse_effort_from_model(name, slug)
        family_id, display_name = normalize_base_family(name, slug)
        if not family_id:
            continue

        raw_groups.setdefault((creator, family_id), []).append(
            {
                "name": name,
                "slug": slug,
                "display_name": display_name,
                "score": score,
                "effort": effort,
                "effort_kind": effort_kind,
            }
        )

    result: Dict[str, Dict[str, Dict[str, Any]]] = {c: {} for c in allowed_creators}
    for (creator, family_id), items in raw_groups.items():
        has_explicit_effort = any(it["effort"] is not None for it in items)
        if has_explicit_effort:
            eligible = [it for it in items if it["effort_kind"] == "allowed"]
        else:
            eligible = list(items)
        if not eligible:
            continue

        eligible.sort(key=lambda it: (-it["score"], it["slug"], it["name"]))
        best = eligible[0]
        slugs: List[str] = [family_id]
        for it in eligible:
            s = it["slug"]
            if s and s not in slugs:
                slugs.append(s)
        result[creator][family_id] = {
            "family_id": family_id,
            "display_name": best["display_name"],
            "score": best["score"],
            "aa_slugs": slugs,
        }
    return result


def generate_aliases(
    creator: str,
    family_id: str,
    display_name: str,
    *,
    all_selected_names: Optional[Sequence[str]] = None,
) -> List[str]:
    """Generate normalized match aliases for a selected model family."""
    aliases: List[str] = []

    def _add(tok: str) -> None:
        clean = re.sub(r"\s+", " ", tok.strip().lower())
        if clean and clean not in aliases:
            aliases.append(clean)

    low_name = re.sub(r"\s+", " ", display_name.strip().lower())
    _add(low_name)
    _add(low_name.replace(" ", "-"))
    _add(family_id.lower())
    if "-" in low_name:
        _add(low_name.replace("-", " "))

    # Anthropic shorthand: "Claude Opus 5.6" -> "opus 5.6", "opus-5.6", "opus-5-6"
    m_claude = re.match(r"^claude\s+([a-z]+)\s+(\d+(?:\.\d+)?)$", low_name)
    if creator == "Anthropic" and m_claude:
        tier, ver = m_claude.group(1), m_claude.group(2)
        _add(f"{tier} {ver}")
        _add(f"{tier}-{ver}")
        _add(f"{tier}-{ver.replace('.', '-')}")
        _add(f"claude {ver} {tier}")
        _add(f"claude-{ver}-{tier}")
    m_claude_rev = re.match(r"^claude\s+(\d+(?:\.\d+)?)\s+([a-z]+)$", low_name)
    if creator == "Anthropic" and m_claude_rev:
        ver, tier = m_claude_rev.group(1), m_claude_rev.group(2)
        _add(f"claude {tier} {ver}")
        _add(f"claude-{tier}-{ver}")
        _add(f"{tier} {ver}")
        _add(f"{tier}-{ver}")
        _add(f"{tier}-{ver.replace('.', '-')}")

    # OpenAI GPT codename shorthand: "GPT-6.3 Astra" -> "gpt-6.3" ONLY if version is unique
    m_gpt = re.match(r"^gpt[-\s]+(\d+(?:\.\d+)?)\s+([a-z][a-z0-9-]*)$", low_name)
    if creator == "OpenAI" and m_gpt:
        ver = m_gpt.group(1)
        prefix_pat = re.compile(rf"^gpt[-\s]+{re.escape(ver)}(?:\b|$)", re.IGNORECASE)
        same_ver_count = sum(
            1 for n in (all_selected_names or [display_name]) if prefix_pat.search(n.strip())
        )
        if same_ver_count <= 1:
            _add(f"gpt-{ver}")
            _add(f"gpt {ver}")
            _add(f"gpt-{ver.replace('.', '-')}")

    # Google Gemini integer version alias: "Gemini 4 Neon" -> "gemini 4.0 neon"
    m_gem = re.match(r"^gemini\s+(\d+)\s+([a-z][a-z0-9\s-]*)$", low_name)
    if creator == "Google" and m_gem:
        ver, rest = m_gem.group(1), m_gem.group(2).strip()
        _add(f"gemini {ver}.0 {rest}")
        _add(f"gemini-{ver}.0-{rest.replace(' ', '-')}")

    return aliases


def _is_override_expired(override: Dict[str, Any], today_date: _dt.date) -> bool:
    exp = override.get("expires_at")
    if exp is None or (isinstance(exp, str) and not exp.strip()):
        return False
    exp_date = parse_iso_date(exp)
    if exp_date is None:
        raise ValueError(
            f"Malformed `expires_at` date in manual_override `{override.get('family_id') or override.get('display_name')}`: {exp!r} "
            "(expected valid ISO YYYY-MM-DD)"
        )
    return today_date > exp_date


def filter_manual_overrides(
    overrides: Sequence[Dict[str, Any]],
    today: str,
) -> Tuple[List[Dict[str, Any]], List[Dict[str, Any]]]:
    """Return (kept_overrides, pruned_expired_overrides). Raises ValueError on invalid dates."""
    today_date = parse_iso_date(today)
    if today_date is None:
        raise ValueError(f"Invalid `today` date: {today!r} (expected valid ISO YYYY-MM-DD)")
    kept: List[Dict[str, Any]] = []
    pruned: List[Dict[str, Any]] = []
    for ov in overrides:
        if not isinstance(ov, dict):
            raise ValueError("Each entry in `manual_overrides` must be a JSON object")
        if _is_override_expired(ov, today_date):
            pruned.append(ov)
        else:
            kept.append(ov)
    return kept, pruned


def _clone_family(fam: Dict[str, Any]) -> Dict[str, Any]:
    copied = dict(fam)
    copied["aa_slugs"] = list(fam.get("aa_slugs") or [])
    if "aliases" in fam and isinstance(fam["aliases"], list):
        copied["aliases"] = list(fam["aliases"])
    return copied


def build_policy_snapshot(
    primary_payload: Any,
    *,
    coding_agents_payload: Any = None,
    existing_policy: Optional[Dict[str, Any]] = None,
    api_endpoint: str = DEFAULT_API_ENDPOINT,
    today: Optional[str] = None,
    max_families_per_creator: int = DEFAULT_MAX_FAMILIES_PER_CREATOR,
    max_score_gap_from_leader: float = DEFAULT_MAX_SCORE_GAP_FROM_LEADER,
) -> Tuple[Dict[str, Any], List[Dict[str, Any]]]:
    """Build and validate a complete `.github/ai_model_policy.json` dict.

    Returns (policy_dict, pruned_expired_overrides).
    Raises ValueError on invalid/incomplete input (fail-closed).
    """
    today_str = today if today is not None else _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%d")
    if parse_iso_date(today_str) is None:
        raise ValueError(f"Invalid `today` date: {today_str!r} (expected valid ISO YYYY-MM-DD)")

    primary_entries = extract_entries_list(primary_payload)
    if not primary_entries:
        raise ValueError("Artificial Analysis primary payload contains no model entries")

    primary_by_creator = _aggregate_families(primary_entries, ALLOWED_CREATORS, coding_mode=False)

    coding_by_creator: Dict[str, Dict[str, Dict[str, Any]]] = {c: {} for c in ALLOWED_CREATORS}
    if coding_agents_payload is not None:
        coding_entries = extract_entries_list(coding_agents_payload)
        if coding_entries:
            coding_by_creator = _aggregate_families(coding_entries, ALLOWED_CREATORS, coding_mode=True)

    # Determine global leader scores for intelligence index and (if present) coding agents index
    top_scores: List[float] = []
    for creator in ALLOWED_CREATORS:
        fams = list(primary_by_creator[creator].values())
        if fams:
            top_scores.append(max(f["score"] for f in fams))
    if not top_scores:
        raise ValueError("No qualifying Big-3 families found in Artificial Analysis payload")
    global_leader = max(top_scores)

    coding_top_scores: List[float] = []
    for creator in ALLOWED_CREATORS:
        cfams = list(coding_by_creator[creator].values())
        if cfams:
            coding_top_scores.append(max(f["score"] for f in cfams))
    coding_leader: Optional[float] = max(coding_top_scores) if coding_top_scores else None

    selected_raw: Dict[str, List[Dict[str, Any]]] = {}
    for creator in ALLOWED_CREATORS:
        intel_sorted = sorted(
            primary_by_creator[creator].values(),
            key=lambda f: (-f["score"], f["family_id"]),
        )
        coding_sorted = sorted(
            coding_by_creator[creator].values(),
            key=lambda f: (-f["score"], f["family_id"]),
        )
        coding_fam_map = {f["family_id"]: f for f in coding_sorted}

        chosen: List[Dict[str, Any]] = []
        chosen_ids: set[str] = set()

        # Slot 1: always keep each creator's #1 flagship (if present)
        if intel_sorted:
            top_intel = _clone_family(intel_sorted[0])
            if top_intel["family_id"] in coding_fam_map:
                cf_top = coding_fam_map[top_intel["family_id"]]
                top_intel["coding_score"] = cf_top["score"]
                for s in cf_top["aa_slugs"]:
                    if s not in top_intel["aa_slugs"]:
                        top_intel["aa_slugs"].append(s)
            chosen.append(top_intel)
            chosen_ids.add(top_intel["family_id"])
        elif coding_sorted:
            top_coding = _clone_family(coding_sorted[0])
            top_coding["coding_score"] = top_coding["score"]
            top_coding["score"] = None
            chosen.append(top_coding)
            chosen_ids.add(top_coding["family_id"])

        # Slot 2..N: union coding-agents top distinct candidate (respecting coding gap guard),
        # then top intelligence families within intelligence gap guard.
        if len(chosen) < max_families_per_creator and coding_sorted:
            for cf in coding_sorted:
                if cf["family_id"] in chosen_ids:
                    continue
                if coding_leader is not None and (coding_leader - cf["score"] > max_score_gap_from_leader):
                    continue
                if cf["family_id"] in primary_by_creator[creator]:
                    merged = _clone_family(primary_by_creator[creator][cf["family_id"]])
                    merged["coding_score"] = cf["score"]
                    for s in cf["aa_slugs"]:
                        if s not in merged["aa_slugs"]:
                            merged["aa_slugs"].append(s)
                else:
                    merged = _clone_family(cf)
                    merged["coding_score"] = cf["score"]
                    merged["score"] = None
                chosen.append(merged)
                chosen_ids.add(merged["family_id"])
                if len(chosen) >= max_families_per_creator:
                    break

        if len(chosen) < max_families_per_creator:
            for cand in intel_sorted:
                if cand["family_id"] in chosen_ids:
                    continue
                if global_leader - cand["score"] > max_score_gap_from_leader:
                    continue
                item = _clone_family(cand)
                if item["family_id"] in coding_fam_map:
                    cf_item = coding_fam_map[item["family_id"]]
                    item["coding_score"] = cf_item["score"]
                    for s in cf_item["aa_slugs"]:
                        if s not in item["aa_slugs"]:
                            item["aa_slugs"].append(s)
                chosen.append(item)
                chosen_ids.add(item["family_id"])
                if len(chosen) >= max_families_per_creator:
                    break

        selected_raw[creator] = chosen

    # Collect all selected display names for collision-safe alias generation
    all_selected_names = [
        f["display_name"] for creator in ALLOWED_CREATORS for f in selected_raw[creator]
    ]

    creators_out: Dict[str, Dict[str, Any]] = {}
    for creator in ALLOWED_CREATORS:
        fams_out: List[Dict[str, Any]] = []
        for idx, fam in enumerate(selected_raw[creator]):
            tier = "flagship" if idx == 0 else "sub-flagship"
            entry_out: Dict[str, Any] = {
                "tier": tier,
                "family_id": fam["family_id"],
                "display_name": fam["display_name"],
                "score": fam["score"],
                "aa_slugs": list(fam["aa_slugs"]),
                "aliases": generate_aliases(
                    creator,
                    fam["family_id"],
                    fam["display_name"],
                    all_selected_names=all_selected_names,
                ),
            }
            if "coding_score" in fam:
                entry_out["coding_score"] = fam["coding_score"]
            fams_out.append(entry_out)
        creators_out[creator] = {"families": fams_out}

    existing_overrides = []
    if isinstance(existing_policy, dict) and isinstance(existing_policy.get("manual_overrides"), list):
        existing_overrides = existing_policy["manual_overrides"]
    kept_overrides, pruned_overrides = filter_manual_overrides(existing_overrides, today_str)

    index_version = extract_index_version(primary_payload, fallback=DEFAULT_INDEX_VERSION)
    policy: Dict[str, Any] = {
        "schema_version": SCHEMA_VERSION,
        "source_url": SOURCE_URL,
        "api_endpoint": api_endpoint,
        "index_version": index_version,
        "snapshot_date": today_str,
        "selection_rules": {
            "allowed_creators": list(ALLOWED_CREATORS),
            "max_families_per_creator": max_families_per_creator,
            "min_reasoning_effort": "high",
            "allowed_efforts": list(DEFAULT_ALLOWED_EFFORTS),
            "disallowed_efforts": list(DEFAULT_DISALLOWED_EFFORTS),
            "max_score_gap_from_leader": max_score_gap_from_leader,
        },
        "creators": creators_out,
        "manual_overrides": kept_overrides,
    }

    validate_policy(policy)
    return policy, pruned_overrides


def validate_policy(policy: Dict[str, Any]) -> None:
    """Fail-closed validation requiring all 3 Big-3 creators with >=1 valid family each and valid override dates."""
    if not isinstance(policy, dict):
        raise ValueError("Policy root must be a JSON object")
    if policy.get("schema_version") != SCHEMA_VERSION:
        raise ValueError(f"Unsupported schema_version: {policy.get('schema_version')!r}")
    snap_date = policy.get("snapshot_date")
    if parse_iso_date(snap_date) is None:
        raise ValueError(f"Invalid `snapshot_date`: {snap_date!r} (expected ISO YYYY-MM-DD)")
    creators = policy.get("creators")
    if not isinstance(creators, dict):
        raise ValueError("Policy missing `creators` mapping")
    for creator in ALLOWED_CREATORS:
        c_obj = creators.get(creator)
        if not isinstance(c_obj, dict):
            raise ValueError(f"Policy missing required creator `{creator}`")
        fams = c_obj.get("families")
        if not isinstance(fams, list) or len(fams) < 1:
            raise ValueError(f"Creator `{creator}` has 0 qualifying families (require >= 1)")
        for fam in fams:
            if not isinstance(fam, dict):
                raise ValueError(f"Creator `{creator}` family entry must be an object")
            for req in ("tier", "family_id", "display_name"):
                if not isinstance(fam.get(req), str) or not fam[req].strip():
                    raise ValueError(f"Creator `{creator}` family missing `{req}`")
            if not isinstance(fam.get("aliases"), list) or not fam["aliases"]:
                raise ValueError(f"Creator `{creator}` family `{fam['family_id']}` has no aliases")
            intel_score = _coerce_positive_float(fam.get("score"))
            coding_score = _coerce_positive_float(fam.get("coding_score"))
            if intel_score is None and coding_score is None:
                raise ValueError(
                    f"Creator `{creator}` family `{fam['family_id']}` has neither valid `score` nor `coding_score`"
                )
            if fam.get("score") is not None and intel_score is None:
                raise ValueError(f"Creator `{creator}` family `{fam['family_id']}` has invalid `score`")
            if fam.get("coding_score") is not None and coding_score is None:
                raise ValueError(f"Creator `{creator}` family `{fam['family_id']}` has invalid `coding_score`")

    overrides = policy.get("manual_overrides", [])
    if not isinstance(overrides, list):
        raise ValueError("Policy `manual_overrides` must be a list")
    for idx, ov in enumerate(overrides):
        if not isinstance(ov, dict):
            raise ValueError(f"manual_overrides[{idx}] must be an object")
        aliases = ov.get("aliases")
        if not isinstance(aliases, list) or not aliases or not all(isinstance(a, str) and a.strip() for a in aliases):
            raise ValueError(f"manual_overrides[{idx}] must define non-empty string `aliases`")
        exp = ov.get("expires_at")
        if exp is not None and (not isinstance(exp, str) or parse_iso_date(exp) is None):
            raise ValueError(
                f"manual_overrides[{idx}] has malformed `expires_at`: {exp!r} (expected ISO YYYY-MM-DD)"
            )


def _semantic_view(policy: Optional[Dict[str, Any]]) -> Optional[Dict[str, Any]]:
    """Return copy of policy excluding `snapshot_date` for change detection."""
    if not isinstance(policy, dict):
        return None
    return {k: v for k, v in policy.items() if k != "snapshot_date"}


def has_semantic_changes(old_policy: Optional[Dict[str, Any]], new_policy: Dict[str, Any]) -> bool:
    return _semantic_view(old_policy) != _semantic_view(new_policy)


def _flatten_families(policy: Optional[Dict[str, Any]]) -> Dict[Tuple[str, str], Dict[str, Any]]:
    out: Dict[Tuple[str, str], Dict[str, Any]] = {}
    if not isinstance(policy, dict):
        return out
    creators = policy.get("creators")
    if not isinstance(creators, dict):
        return out
    for creator, c_obj in creators.items():
        if not isinstance(c_obj, dict):
            continue
        for fam in c_obj.get("families") or []:
            if isinstance(fam, dict) and fam.get("family_id"):
                out[(creator, str(fam["family_id"]))] = fam
    return out


def render_sync_summary(
    old_policy: Optional[Dict[str, Any]],
    new_policy: Dict[str, Any],
    *,
    changed: bool,
    pruned_overrides: Sequence[Dict[str, Any]] = (),
    coding_agents_status: str = "not requested",
) -> str:
    """Render Markdown summary table for PR body and GITHUB_STEP_SUMMARY."""
    old_map = _flatten_families(old_policy)
    new_map = _flatten_families(new_policy)

    added_keys = [k for k in new_map if k not in old_map]
    removed_keys = [k for k in old_map if k not in new_map]
    updated_keys = [
        k for k in new_map if k in old_map and (
            old_map[k].get("score") != new_map[k].get("score")
            or old_map[k].get("coding_score") != new_map[k].get("coding_score")
            or old_map[k].get("tier") != new_map[k].get("tier")
            or old_map[k].get("display_name") != new_map[k].get("display_name")
            or old_map[k].get("aliases") != new_map[k].get("aliases")
            or old_map[k].get("aa_slugs") != new_map[k].get("aa_slugs")
        )
    ]
    meta_diffs: List[str] = []
    if isinstance(old_policy, dict):
        if old_policy.get("index_version") != new_policy.get("index_version"):
            meta_diffs.append(
                f"- **Index Version**: `{old_policy.get('index_version')}` -> `{new_policy.get('index_version')}`"
            )
        if old_policy.get("selection_rules") != new_policy.get("selection_rules"):
            meta_diffs.append("- **Selection Rules**: updated")

    lines = [
        "### Artificial Analysis Big-3 AI Model Policy Sync",
        "",
        f"- **Snapshot Date**: `{new_policy.get('snapshot_date')}`",
        f"- **Index**: `{new_policy.get('index_version')}` ([Artificial Analysis]({new_policy.get('source_url')}))",
        f"- **Coding Agents Probe**: `{coding_agents_status}`",
        f"- **Semantic Changes**: `{'YES' if changed else 'NO (policy already up-to-date)'}`",
        "",
        "#### Current Allowed Big-3 Models (`high` or higher reasoning effort required)",
        "",
        "| Creator | Tier | Model Family | Intelligence Score | Coding Score |",
        "| :--- | :--- | :--- | :---: | :---: |",
    ]
    for creator in ALLOWED_CREATORS:
        for fam in new_policy["creators"][creator]["families"]:
            i_score = f"{fam['score']}" if fam.get("score") is not None else "—"
            c_score = f"{fam['coding_score']}" if fam.get("coding_score") is not None else "—"
            lines.append(
                f"| {creator} | `{fam['tier']}` | **{fam['display_name']}** (`{fam['family_id']}`) | `{i_score}` | `{c_score}` |"
            )

    if added_keys or removed_keys or updated_keys or meta_diffs:
        lines.extend(["", "#### Diff vs Previous Snapshot", ""])
        lines.extend(meta_diffs)
        for creator, fid in added_keys:
            fam = new_map[(creator, fid)]
            score_desc = (
                f"score `{fam['score']}`"
                if fam.get("score") is not None
                else f"coding_score `{fam.get('coding_score')}`"
            )
            lines.append(f"- **Added**: {creator} — **{fam['display_name']}** (`{fam['tier']}`, {score_desc})")
        for creator, fid in removed_keys:
            fam = old_map[(creator, fid)]
            score_desc = (
                f"prev score `{fam['score']}`"
                if fam.get("score") is not None
                else f"prev coding_score `{fam.get('coding_score')}`"
            )
            lines.append(f"- **Removed**: {creator} — {fam['display_name']} (`{fam['tier']}`, {score_desc})")
        for creator, fid in updated_keys:
            o, n = old_map[(creator, fid)], new_map[(creator, fid)]
            parts: List[str] = []
            if o.get("tier") != n.get("tier"):
                parts.append(f"tier `{o.get('tier')}` -> `{n.get('tier')}`")
            if o.get("score") != n.get("score"):
                parts.append(f"score `{o.get('score')}` -> `{n.get('score')}`")
            if o.get("coding_score") != n.get("coding_score"):
                parts.append(f"coding_score `{o.get('coding_score')}` -> `{n.get('coding_score')}`")
            if o.get("display_name") != n.get("display_name"):
                parts.append(f"name `{o.get('display_name')}` -> `{n.get('display_name')}`")
            if o.get("aliases") != n.get("aliases"):
                parts.append("aliases updated")
            if o.get("aa_slugs") != n.get("aa_slugs"):
                parts.append("aa_slugs updated")
            lines.append(f"- **Updated**: {creator} — **{n['display_name']}** ({', '.join(parts)})")

    if pruned_overrides:
        lines.extend(["", "#### Pruned Expired Manual Overrides", ""])
        for ov in pruned_overrides:
            lines.append(
                f"- Removed expired override `{ov.get('display_name') or ov.get('family_id')}` "
                f"(expired `{ov.get('expires_at')}`)"
            )

    active_overrides = new_policy.get("manual_overrides") or []
    if active_overrides:
        lines.extend(["", "#### Active Manual Overrides Preserved", ""])
        for ov in active_overrides:
            exp = ov.get("expires_at") or "none"
            lines.append(
                f"- `{ov.get('creator', '?')}`: **{ov.get('display_name') or ov.get('family_id')}** (expires: `{exp}`)"
            )

    return "\n".join(lines) + "\n"


def _with_page_param(url: str, page: int) -> str:
    parts = urllib.parse.urlsplit(url)
    q = [(k, v) for k, v in urllib.parse.parse_qsl(parts.query, keep_blank_values=True) if k != "page"]
    q.append(("page", str(page)))
    return urllib.parse.urlunsplit((parts.scheme, parts.netloc, parts.path, urllib.parse.urlencode(q), parts.fragment))


def _fetch_json(url: str, api_key: str, timeout: int = 30) -> Any:
    req = urllib.request.Request(
        url,
        headers={
            "x-api-key": api_key,
            "Accept": "application/json",
            "User-Agent": "opd2515-ai-model-policy-sync/1.0",
        },
        method="GET",
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        raw = resp.read().decode("utf-8")
    return json.loads(raw)


def _has_next_page(payload: Any, current_page: int) -> bool:
    if not isinstance(payload, dict):
        return False
    containers: List[Dict[str, Any]] = []
    pag = payload.get("pagination")
    if isinstance(pag, dict):
        containers.append(pag)
    meta = payload.get("meta")
    if isinstance(meta, dict):
        if isinstance(meta.get("pagination"), dict):
            containers.append(meta["pagination"])
        containers.append(meta)
    containers.append(payload)

    for c in containers:
        if c.get("has_more") is not None:
            return bool(c["has_more"])
        if c.get("has_next") is not None:
            return bool(c["has_next"])
        total_pages = c.get("total_pages")
        if isinstance(total_pages, int) and not isinstance(total_pages, bool):
            return current_page < total_pages
    return False


def _entry_identity(entry: Dict[str, Any]) -> Tuple[str, str, str]:
    return (
        str(entry.get("id") or ""),
        str(entry.get("slug") or entry.get("model_slug") or ""),
        str(entry.get("name") or entry.get("model_name") or ""),
    )


def _fetch_all_pages(
    url: str,
    api_key: str,
    *,
    timeout: int = 30,
    max_pages: int = DEFAULT_MAX_PAGES,
) -> Any:
    """Fetch all pages of an AA v2 paginated endpoint, merging entries with loop/dup guards."""
    first_payload = _fetch_json(url, api_key, timeout=timeout)
    if not _has_next_page(first_payload, 1):
        return first_payload

    merged_entries = list(extract_entries_list(first_payload))
    seen_ids = {_entry_identity(e) for e in merged_entries}

    cur_payload = first_payload
    for page in range(2, max_pages + 1):
        if not _has_next_page(cur_payload, page - 1):
            break
        next_url = _with_page_param(url, page)
        cur_payload = _fetch_json(next_url, api_key, timeout=timeout)
        page_entries = extract_entries_list(cur_payload)
        if not page_entries:
            break
        new_count = 0
        for e in page_entries:
            ident = _entry_identity(e)
            if ident not in seen_ids:
                seen_ids.add(ident)
                merged_entries.append(e)
                new_count += 1
        if new_count == 0:
            break

    if isinstance(first_payload, dict):
        out = dict(first_payload)
        for key in ("data", "models", "agents", "items", "results"):
            if isinstance(first_payload.get(key), list):
                out[key] = merged_entries
                return out
        out["data"] = merged_entries
        return out
    return merged_entries


def _atomic_write_json(path: Path, data: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(data, indent=2, ensure_ascii=False) + "\n"
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=str(path.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(text)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        description="Sync .github/ai_model_policy.json from Artificial Analysis API v2"
    )
    ap.add_argument(
        "--out",
        type=Path,
        default=Path(".github/ai_model_policy.json"),
        help="Target policy JSON file path (default: .github/ai_model_policy.json)",
    )
    ap.add_argument(
        "--api-url",
        default=DEFAULT_API_ENDPOINT,
        help=f"Primary AA API endpoint (default: {DEFAULT_API_ENDPOINT})",
    )
    ap.add_argument(
        "--coding-agents-url",
        default=DEFAULT_CODING_AGENTS_ENDPOINT,
        help=f"Optional AA coding agents endpoint (default: {DEFAULT_CODING_AGENTS_ENDPOINT})",
    )
    ap.add_argument(
        "--try-coding-agents",
        "--include-coding-agents",
        dest="try_coding_agents",
        action="store_true",
        help="Opportunistically probe /api/v2/language/agents/coding (gracefully falls back on HTTP 401/403)",
    )
    ap.add_argument(
        "--input-json",
        type=Path,
        default=None,
        help="Offline primary AA JSON file (bypasses live HTTP fetch; useful for testing/dry-run)",
    )
    ap.add_argument(
        "--coding-agents-json",
        type=Path,
        default=None,
        help="Offline coding agents AA JSON file (bypasses live HTTP fetch)",
    )
    ap.add_argument(
        "--api-key-env",
        default="ARTIFICIAL_ANALYSIS_API_KEY",
        help="Environment variable holding the AA API key (default: ARTIFICIAL_ANALYSIS_API_KEY)",
    )
    ap.add_argument("--today", default=None, help="Override UTC date YYYY-MM-DD (for deterministic tests)")
    ap.add_argument("--dry-run", action="store_true", help="Compute and validate without writing --out")
    ap.add_argument(
        "--only-update-on-change",
        action="store_true",
        help="Do not rewrite --out (or churn snapshot_date) when semantic policy content is unchanged",
    )
    ap.add_argument(
        "--check-diff",
        action="store_true",
        help="Check whether semantic policy content differs from --out without writing (exit 0=unchanged, 3=changed)",
    )
    ap.add_argument("--summary-out", type=Path, default=None, help="Write Markdown sync summary to path")
    ap.add_argument("--json-out", type=Path, default=None, help="Write sync status JSON to path")
    ap.add_argument("--timeout", type=int, default=30, help="HTTP timeout in seconds (default: 30)")
    args = ap.parse_args(argv)

    if args.today is not None and parse_iso_date(args.today) is None:
        print(f"ERROR: invalid --today value {args.today!r}; expected valid ISO date YYYY-MM-DD.", file=sys.stderr)
        return 2

    # Load existing policy if present (for preserving manual_overrides & diffing)
    existing_policy: Optional[Dict[str, Any]] = None
    if args.out.is_file():
        try:
            existing_policy = json.loads(args.out.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            print(f"WARNING: existing policy {args.out} could not be parsed ({exc}); treating as fresh", file=sys.stderr)

    # Fetch primary AA data (following pagination)
    api_key = os.environ.get(args.api_key_env, "").strip()
    try:
        if args.input_json is not None:
            primary_payload = json.loads(args.input_json.read_text(encoding="utf-8"))
        else:
            if not api_key:
                print(
                    f"ERROR: environment variable {args.api_key_env} is not set and --input-json was not provided.",
                    file=sys.stderr,
                )
                return 2
            primary_payload = _fetch_all_pages(args.api_url, api_key, timeout=args.timeout)
    except (OSError, ValueError, urllib.error.URLError) as exc:
        print(f"ERROR: failed to load primary Artificial Analysis data: {exc}", file=sys.stderr)
        return 1

    # Optionally fetch coding agents data (graceful fallback on 401/403 Free tier)
    coding_payload: Any = None
    coding_status = "not requested"
    if args.coding_agents_json is not None:
        try:
            coding_payload = json.loads(args.coding_agents_json.read_text(encoding="utf-8"))
            coding_status = "loaded from offline JSON"
        except (OSError, ValueError) as exc:
            print(f"ERROR: failed to read --coding-agents-json: {exc}", file=sys.stderr)
            return 1
    elif args.try_coding_agents and args.input_json is None:
        try:
            coding_payload = _fetch_all_pages(args.coding_agents_url, api_key, timeout=args.timeout)
            coding_status = "merged (Pro/agents endpoint succeeded)"
        except urllib.error.HTTPError as exc:
            if exc.code in (401, 402, 403, 404):
                coding_status = f"HTTP {exc.code} (expected on Free tier; fell back to Intelligence Index)"
                print(f"INFO: coding agents probe returned HTTP {exc.code}; falling back to /models/free.", file=sys.stderr)
            else:
                coding_status = f"HTTP {exc.code} (non-fatal; fell back to Intelligence Index)"
                print(f"WARNING: coding agents probe returned HTTP {exc.code}; falling back to /models/free.", file=sys.stderr)
        except (OSError, ValueError, urllib.error.URLError) as exc:
            coding_status = f"unavailable ({exc}); fell back to Intelligence Index"
            print(f"WARNING: coding agents probe failed ({exc}); falling back to /models/free.", file=sys.stderr)

    # Build & validate new policy snapshot (fail-closed before touching disk)
    try:
        new_policy, pruned_overrides = build_policy_snapshot(
            primary_payload,
            coding_agents_payload=coding_payload,
            existing_policy=existing_policy,
            api_endpoint=args.api_url,
            today=args.today,
        )
    except ValueError as exc:
        print(f"ERROR: Artificial Analysis policy validation failed (existing file preserved): {exc}", file=sys.stderr)
        return 1

    changed = has_semantic_changes(existing_policy, new_policy)
    effective_policy = new_policy
    if not changed and args.only_update_on_change and isinstance(existing_policy, dict):
        effective_policy = dict(new_policy)
        if existing_policy.get("snapshot_date"):
            effective_policy["snapshot_date"] = existing_policy["snapshot_date"]

    summary_md = render_sync_summary(
        existing_policy,
        effective_policy,
        changed=changed,
        pruned_overrides=pruned_overrides,
        coding_agents_status=coding_status,
    )
    if args.summary_out is not None:
        args.summary_out.parent.mkdir(parents=True, exist_ok=True)
        args.summary_out.write_text(summary_md, encoding="utf-8")

    wrote = False
    if not args.dry_run and not args.check_diff:
        if changed or not args.only_update_on_change or not args.out.is_file():
            _atomic_write_json(args.out, effective_policy)
            wrote = True

    status_obj = {
        "changed": changed,
        "wrote": wrote,
        "dry_run": args.dry_run,
        "check_diff": args.check_diff,
        "out": str(args.out),
        "snapshot_date": effective_policy["snapshot_date"],
        "coding_agents_status": coding_status,
        "pruned_overrides_count": len(pruned_overrides),
    }
    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(status_obj, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    print(summary_md, end="")
    if args.check_diff:
        return EXIT_DIFF_DETECTED if changed else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
