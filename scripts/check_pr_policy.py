#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""OPD2515 PR Policy, Template, Conditional Gate & AI Model Baseline Checker.

Designed to be 100% safe on untrusted pull requests (including `pull_request_target`):
  - Never executes code from the PR branch and never checks out PR commits.
  - Inspects only PR metadata (title, body, labels), changed file paths, and
    commit metadata provided as static JSON/text inputs from the GitHub API or local CLI.
  - Enforces the Artificial Analysis Big-3 flagship/sub-flagship + `high`+ reasoning
    effort quality baseline on AI-assisted non-docs PRs (including PRs linking any of
    the 7 fork sub-repositories, and via `--ai-model-only` for the reusable fork workflow).
  - Produces structured JSON + an idempotent Markdown PR comment guiding
    contributors on exact missing compliance items.

Exit codes:
  0: Policy passed (or exempted by maintainer label `policy:exempt`).
  1: One or more blocking policy violations found.
  2: Invocation or input error.
"""

from __future__ import annotations

import argparse
import datetime as _dt
import json
import re
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

COMMENT_MARKER = "<!-- opd2515-pr-policy -->"
AI_MODEL_COMMENT_MARKER = "<!-- opd2515-ai-model-policy -->"
EXEMPT_LABEL = "policy:exempt"
COMPLIANCE_LABEL = "needs-compliance"
DEFAULT_POLICY_REL = Path(".github/ai_model_policy.json")
MAX_COMMENT_CHARS = 60000

DOCS_ONLY_EXACT = {
    "LICENSE",
    "NOTICE",
    "THIRD_PARTY_NOTICES.md",
    ".github/PULL_REQUEST_TEMPLATE.md",
}
DOCS_ONLY_PREFIXES = (
    "docs/",
    "assets/",
    "LICENSES/",
    ".github/ISSUE_TEMPLATE/",
)

# Firmware-sensitive subsystems (CONTRIBUTING.md §5.4)
FIRMWARE_SENSITIVE_PATTERNS: Tuple[re.Pattern[str], ...] = (
    re.compile(
        r"^board/opd2515/package/Opd2515"
        r"(Wifi|Wpa|Awdl|Bluetooth|Bt|Sensors|Orient|Rproc|Stage6|Dpu|Display|Gpu|Vpu|Audio|Power|FastChg|Usb)"
    ),
    re.compile(r"^board/opd2515/package/qcom(_iris)?/"),
    re.compile(r"^board/opd2515/configs/.*\.pins$"),
    re.compile(r"^scripts/(firmware_pins|ota_local_build|prepare_runtime_inputs|prepare_esp_upgrade)\.py$"),
)

# macOS UI / Touch / Keyboard / Lock Screen (CONTRIBUTING.md §5.3)
GUI_SENSITIVE_PATTERNS: Tuple[re.Pattern[str], ...] = (
    re.compile(r"^tools/tablet/(OPDTouchControl|OPDInputMethod|OPDUnlock)/"),
    re.compile(r"^board/opd2515/package/Opd2515(Touch|Kbd|Stylus)"),
    re.compile(r"^board/opd2515/package/.*KeyStore"),
)

# Performance / Thermal / Power / Sleep / Wi-Fi SSR / Stability (CONTRIBUTING.md §5.2)
RCA_FILE_PATTERNS: Tuple[re.Pattern[str], ...] = (
    re.compile(r"^board/opd2515/package/Opd2515(Power|Lpm|FastChg|IdleDisplay)"),
    re.compile(r"^scripts/(bench_|daily_workload)"),
)
RCA_TITLE_RE = re.compile(
    r"\b(perf|power|thermal|sleep|ulps|jank|fps|ssr|panic|hang|freeze|drain|throttl\w*|latency)\b",
    re.IGNORECASE,
)

FORK_REPOS = (
    "UniXNU",
    "DarwinBoot",
    "RamBlock",
    "ArmSmmu4K",
    "XnuPrelink",
    "AdrenoMetal",
    "gbl_root_canoe",
)
FORK_PR_RE = re.compile(
    r"(?:https?://github\.com/GuangYiDing/(" + "|".join(FORK_REPOS) + r")/pull/\d+"
    r"|GuangYiDing/(" + "|".join(FORK_REPOS) + r")(?:/pull/|#)\d+)",
    re.IGNORECASE,
)

# Conventional commit-style PR title
CONVENTIONAL_TITLE_RE = re.compile(
    r"^(feat|fix|perf|refactor|docs|test|chore|ci|build|revert|style|ota)"
    r"(\([a-zA-Z0-9,._/ -]+\))?!?: .+"
)

# Verification levels in PULL_REQUEST_TEMPLATE.md
VERIFY_CHECKBOX_RE = re.compile(
    r"^\s*-\s*\[([xX])\]\s*`?(docs-only|host-only|partial-hw|full-hw)`?\b",
    re.MULTILINE,
)

CLOSING_ISSUE_RE = re.compile(r"\b(fixes|closes|resolves)\s+#(\d+)\b", re.IGNORECASE)

# Baseline commit/version line (flexible enough for template and natural variants)
BASELINE_LINE_RE = re.compile(
    r"(?:基线|baseline|Commit\s*SHA)[^\n]*?[：:]\s*(.+)",
    re.IGNORECASE,
)
BASELINE_VALUE_RE = re.compile(
    r"(?:\b[0-9a-f]{7,40}\b|\bv\d+\.\d+(?:\.\d+)?\b|\borigin/main\b|\bmain\b)",
    re.IGNORECASE,
)

# ColorOS version & Android A/B slot lines
COLOROS_LINE_RE = re.compile(
    r"(?:原厂\s*)?ColorOS[^\n]*?[：:]\s*(.+)",
    re.IGNORECASE,
)
SLOT_LINE_RE = re.compile(
    r"(?:Android\s*A/B\s*槽位|A/B\s*槽位|槽位与\s*macOS\s*启动|Android\s*slot)[^\n]*?[：:]\s*(.+)",
    re.IGNORECASE,
)

# AI disclosure markers
AI_SECTION_RE = re.compile(
    r"(AI\s*辅助声明|AI-Assisted\s*Disclosure)",
    re.IGNORECASE,
)
AI_STRUCTURAL_SECTION_RE = re.compile(
    r"^\s*(?:#{1,6}\s+.*(?:AI\s*辅助声明|AI-Assisted\s*Disclosure)"
    r"|[-*]\s+(?:\[[ xX]\]\s+)?(?:\*\*|__)?(?:AI\s*辅助声明|AI-Assisted\s*Disclosure))",
    re.IGNORECASE,
)
AI_USED_LINE_RE = re.compile(
    r"(?:是否使用|used\s*ai|ai\s*used)[^\n]*?[：:]\s*(.+)",
    re.IGNORECASE,
)
AI_USED_PLACEHOLDER_PATTERNS: Tuple[re.Pattern[str], ...] = (
    re.compile(r"否\s*/\s*是（AI\s*已遵循"),
    re.compile(r"(?:^|[\s`*_])(?:no\s*[`*_]*\s*/\s*[`*_]*\s*yes|yes\s*[`*_]*\s*/\s*[`*_]*\s*no)\b", re.IGNORECASE),
    re.compile(r"否[`*_]*\s*/\s*[`*_]*是"),
)
AI_VALUE_PLACEHOLDER_PATTERNS: Tuple[re.Pattern[str], ...] = (
    re.compile(r"不适用\s*/\s*<[^>]+>"),
    re.compile(r"<工具与模型>"),
    re.compile(r"<high\|xhigh\|max>", re.IGNORECASE),
    re.compile(r"<tool\s*(?:and|&|/)\s*model>", re.IGNORECASE),
    re.compile(r"<(?:reasoning|thinking)?\s*effort>", re.IGNORECASE),
)
# Match leading yes/no values even with inline markdown wrappers and trailing explanation
# (e.g. `` `否`（纯人工手写） ``, `**No**, written manually`, `` `是`（已逐行审阅） ``)
AI_USED_VAL_NO_RE = re.compile(
    r"^(?:`|\*{1,2}|_{1,2})*(?:否|no|未使用|none)(?:`|\*{1,2}|_{1,2})*(?:\b|[\s（(\[.,;；，。:：\-]|$)",
    re.IGNORECASE,
)
AI_USED_VAL_YES_RE = re.compile(
    r"^(?:`|\*{1,2}|_{1,2})*(?:是|yes)(?:`|\*{1,2}|_{1,2})*(?:\b|[\s（(\[.,;；，。:：\-]|$)",
    re.IGNORECASE,
)
AI_MODEL_LINE_RE = re.compile(
    r"(?:具体模型名称|工具与\*{0,2}具体模型名称|工具与模型|tool\s*(?:&|and|/)\s*model|model(?:\s*name)?)[^\n]*?[：:]\s*(.+)",
    re.IGNORECASE,
)
AI_EFFORT_LINE_RE = re.compile(
    r"(?:推理\s*/\s*思考强度|推理强度|思考强度|reasoning(?:\s*effort|\s*level)?|thinking(?:\s*effort|\s*level)?|effort(?:\s*level)?)[^\n]*?[：:]\s*(.+)",
    re.IGNORECASE,
)

# Subscription plan prefixes that contain effort-like words (e.g. "Claude Max") and must not be read as inline effort
_SUBSCRIPTION_PLAN_PREFIX_RE = re.compile(
    r"\b(claude)\s+max\b(?=\s*[\(\[\-:,/+])",
    re.IGNORECASE,
)

# Bare tool/agent names without a specific model
BARE_TOOL_NAMES = frozenset(
    {
        "ai",
        "llm",
        "cursor",
        "copilot",
        "github copilot",
        "gh copilot",
        "claude code",
        "claude",
        "codex",
        "codex cli",
        "openai codex",
        "openai",
        "anthropic",
        "google",
        "gemini",
        "gemini cli",
        "opencode",
        "open code",
        "antigravity",
        "windsurf",
        "cline",
        "aider",
        "roo code",
        "kilo code",
        "t3 code",
        "chatgpt",
        "devin",
        "sweep",
        "trae",
        "kiro",
    }
)

# Lightweight / non-Big-3 model guardrails
_LIGHTWEIGHT_SINGLE_TOKENS = frozenset(
    {"mini", "nano", "haiku", "lite", "micro", "tiny", "small", "spark"}
)
_LIGHTWEIGHT_PHRASE_RE = re.compile(r"\bflash[\s_-]+lite\b", re.IGNORECASE)
_NON_BIG3_MODEL_RE = re.compile(
    r"\b(?:deepseek|qwen|llama|mistral|mixtral|grok|kimi|moonshot|glm|minimax|doubao|ernie|command[\s_-]*r|amazon[\s_-]*nova|yi[\s_-]*\d)\b",
    re.IGNORECASE,
)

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

# Commit trailer cross-check patterns (strictly trailer lines & author/committer identity, NEVER prose).
# Intentionally avoids bare human first names like `claude`, `devin`, `kimi`, or `sweep`.
COMMIT_TRAILER_RE = re.compile(
    r"^\s*(Co-Authored-By|Generated-By|Assisted-By|AI-Model)\s*:\s*(.+)$",
    re.IGNORECASE,
)
COMMIT_AI_SIGNATURE_RE = re.compile(
    r"(?:"
    r"@anthropic\.com|@openai\.com|@cursor\.com|copilot@github\.com|"
    r"gemini(?:-[a-z0-9-]+)?@google\.com|devin@cognition\.ai|aider@aider\.chat|"
    r"\b(?:claude|copilot|cursoragent|devin|sweep|gemini|codex)[^\s<]*\[bot\]|"
    r"\bclaude[\s_-]+(?:code|opus|sonnet|haiku|fable|\d)|"
    r"\banthropic\b|\bopenai\b|\bcodex\b|\bchatgpt\b|"
    r"\bcursor[\s_-]*(?:agent|ai|ide)\b|\bcursoragent\b|"
    r"\bgithub[\s_-]*copilot\b|\bcopilot[\s_-]*(?:swe|agent|ai|workspace)\b|"
    r"\baider\b|\bgemini[\s_-]+(?:code|pro|flash|ultra|neon|carbon|\d)|"
    r"\bdevin[\s_-]*ai\b|\bsweep[\s_-]*ai\b|\bwindsurf\b|\bopencode\b|\bantigravity\b|"
    r"\bdeepseek\b|\bqwen\b|\bllama[\s_-]*\d|\bmixtral\b|"
    r"\bmistral[\s_-]*(?:large|medium|small|nemo|codestral|\d)|"
    r"\bgrok[\s_-]*\d|\bkimi[\s_-]*(?:k\d|ai|vl)|\bmoonshot[\s_-]*ai\b|\bglm[\s_-]*\d|\bminimax\b"
    r")",
    re.IGNORECASE,
)
COMMIT_AI_BOT_IDENTITY_RE = re.compile(
    r"(?:^claude\[bot\]$|^copilot(?:-swe-agent)?(?:\[bot\])?$|^cursoragent(?:\[bot\])?$|"
    r"^devin-ai-integration\[bot\]$|^sweep-ai\[bot\]$|"
    r"noreply@anthropic\.com|copilot@github\.com|cursoragent@cursor\.com|codex@openai\.com)",
    re.IGNORECASE,
)
COMMIT_DISALLOWED_MODEL_IN_TRAILER_RE = re.compile(
    r"\b(?:haiku|mini|nano|flash[\s_-]*lite|lite|micro|tiny|small|spark|"
    r"deepseek|qwen|llama|mistral|mixtral|grok|kimi|moonshot|glm|minimax)\b",
    re.IGNORECASE,
)

_DATE_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")

CHECKLIST_HEADER_RE = re.compile(
    r"(提交前强制检查|Mandatory\s*Checklist)",
    re.IGNORECASE,
)

# Standard doc/workflow files often cited in commands/context, not drift targets
STANDARD_CONTEXT_FILES = {
    "scripts/check_pr_hygiene.py",
    "scripts/check_pr_policy.py",
    "scripts/sync_ai_model_policy.py",
    "scripts/preflight_audit.py",
    "scripts/dev_cycle.sh",
    "scripts/boot_and_probe.sh",
    "scripts/collect_logs.py",
    "scripts/report_issue.py",
    "scripts/daily_workload.py",
    "scripts/bench_stage7.sh",
    "scripts/bench_low_fps.py",
    "scripts/pad_ui.py",
    "scripts/setup_build.sh",
    "scripts/build_and_audit.sh",
    "scripts/run_touch_bench.sh",
    "board/opd2515/board.toml",
    "board/opd2515/configs/unixnu.toml.template",
}

BACKTICK_CODE_FILE_RE = re.compile(
    r"`((?:(?:board|tests|tools|scripts)/[A-Za-z0-9_./-]+\.(?:cpp|c|h|hpp|mm|m|swift|py|sh|toml|pins|patch))"
    r"|(?:Opd2515[A-Za-z0-9_]+\.(?:cpp|c|h|mm)))`"
)


def _parse_iso_date(val: Any) -> Optional[_dt.date]:
    if not isinstance(val, str):
        return None
    s = val.strip()
    if len(s) != 10 or not _DATE_RE.match(s):
        return None
    try:
        return _dt.date.fromisoformat(s)
    except ValueError:
        return None


def _sanitize_inline_code(val: str, max_len: int = 120) -> str:
    """Sanitize untrusted PR text for safe inclusion inside Markdown inline code spans."""
    cleaned = re.sub(r"[\x00-\x1f\x7f]+", " ", str(val or ""))
    cleaned = cleaned.replace("`", "'")
    cleaned = re.sub(r"\s+", " ", cleaned).strip()
    if len(cleaned) > max_len:
        return cleaned[: max_len - 3].rstrip() + "..."
    return cleaned


def _strip_comments_and_fences(text: str) -> str:
    """Remove HTML comments and fenced code blocks so template hints / logs do not trigger rules."""
    no_comments = re.sub(r"<!--[\s\S]*?-->", "", text)
    no_fences = re.sub(r"```[\s\S]*?```", "", no_comments)
    return no_fences


def _is_docs_only_file(path: str) -> bool:
    norm = path.replace("\\", "/")
    if norm in DOCS_ONLY_EXACT or norm.endswith(".md"):
        return True
    return any(norm.startswith(p) for p in DOCS_ONLY_PREFIXES)


def _extract_section(text: str, heading_re: re.Pattern[str]) -> Optional[str]:
    """Extract markdown section starting at heading_re up to next heading of same/higher level."""
    lines = text.splitlines()
    start_idx: Optional[int] = None
    start_level = 3
    for idx, line in enumerate(lines):
        if heading_re.search(line):
            m = re.match(r"^\s*(#{1,6})\s+", line)
            start_level = len(m.group(1)) if m else 3
            start_idx = idx
            break
    if start_idx is None:
        return None
    out = [lines[start_idx]]
    for line in lines[start_idx + 1 :]:
        m = re.match(r"^\s*(#{1,6})\s+", line)
        if m and len(m.group(1)) <= start_level:
            break
        out.append(line)
    return "\n".join(out)


def _section_marks_not_applicable(section: str) -> bool:
    return bool(re.search(r"^\s*-\s*\[[xX]\]\s*(不适用|N/?A)\b", section, re.MULTILINE | re.IGNORECASE))


def _section_checked_count(section: str) -> int:
    return len(re.findall(r"^\s*-\s*\[[xX]\]\s+", section, re.MULTILINE))


def _clean_field_value(raw: str) -> str:
    val = raw.strip()
    # Strip surrounding markdown bold/italic/backtick wrappers iteratively
    while len(val) >= 2:
        if val.startswith("`") and val.endswith("`"):
            val = val[1:-1].strip()
        elif (val.startswith("**") and val.endswith("**")) or (val.startswith("__") and val.endswith("__")):
            val = val[2:-2].strip()
        elif (val.startswith("*") and val.endswith("*")) or (val.startswith("_") and val.endswith("_")):
            val = val[1:-1].strip()
        else:
            break
    return val


def _is_example_paren_inner(inner: str) -> bool:
    s = inner.strip()
    low = s.lower()
    if low.startswith(("e.g.", "e.g,", "e.g ", "for example")):
        return True
    if s.startswith("例如") or "例如：" in s or "例如:" in s:
        return True
    if "非纯文档" in s and ("要求" in s or "基线" in s):
        return True
    return False


def _strip_example_parens(line: str) -> str:
    """True single-pass O(n) balanced-parenthesis stripper for template example hints.

    Handles both ASCII `(...)` and full-width `（...）` with arbitrary nesting and strict
    O(n) worst-case runtime even on adversarial unclosed or deeply nested delimiters.
    """
    matching = {"(": ")", "（": "）"}
    closing = {")", "）"}
    stack: List[Tuple[int, str]] = []
    drop_spans: List[Tuple[int, int]] = []

    for idx, ch in enumerate(line):
        if ch in matching:
            stack.append((idx, matching[ch]))
        elif ch in closing and stack and stack[-1][1] == ch:
            open_idx, _ = stack.pop()
            # Bound inspection prefix to O(1) chars so deeply nested balanced input stays O(n)
            prefix = line[open_idx + 1 : min(idx, open_idx + 97)]
            if _is_example_paren_inner(prefix):
                drop_spans.append((open_idx, idx + 1))

    if not drop_spans:
        return line

    drop_spans.sort(key=lambda sp: (sp[0], -sp[1]))
    merged: List[Tuple[int, int]] = []
    for s, e in drop_spans:
        if merged and s < merged[-1][1]:
            if e > merged[-1][1]:
                merged[-1] = (merged[-1][0], e)
        else:
            merged.append((s, e))

    parts: List[str] = []
    pos = 0
    for s, e in merged:
        if s > pos:
            parts.append(line[pos:s])
        pos = e
    if pos < len(line):
        parts.append(line[pos:])
    return "".join(parts)


def _is_placeholder_or_empty(val: str) -> bool:
    if not val:
        return True
    low = val.lower()
    if low in ("-", "—", "tbd", "todo", "xxx", "<url>", "<sha>", "<工具与模型>", "<high|xhigh|max>"):
        return True
    if val.startswith("<") and val.endswith(">"):
        return True
    if any(p.search(val) for p in AI_VALUE_PLACEHOLDER_PATTERNS):
        return True
    return False


def _is_not_applicable_val(val: str) -> bool:
    low = _clean_field_value(val).lower()
    return low in ("不适用", "n/a", "na", "none", "无", "host-only", "无真机")


def _is_effort_absent(val: str) -> bool:
    """Return True only when an effort field is absent/N/A — NEVER treats `none` or `off` as absent."""
    low = _clean_field_value(val).lower()
    return low in ("", "-", "—", "不适用", "n/a", "na", "无")


def _extract_ai_block(text: str) -> Optional[str]:
    """Extract AI disclosure block, prioritizing structural Markdown headings/bullets over prose mentions."""
    lines = text.splitlines()
    start: Optional[int] = None
    started_as_bullet = False

    # Pass 1: structural Markdown heading or checklist/bullet item
    for i, line in enumerate(lines):
        if AI_STRUCTURAL_SECTION_RE.search(line):
            start = i
            started_as_bullet = bool(re.match(r"^\s*[-*]\s+", line))
            break

    # Pass 2: fallback to first generic mention if no structural heading/bullet exists
    if start is None:
        for i, line in enumerate(lines):
            if AI_SECTION_RE.search(line):
                start = i
                started_as_bullet = bool(re.match(r"^\s*[-*]\s+", line))
                break

    if start is None:
        return None
    out = [lines[start]]
    for line in lines[start + 1 :]:
        if re.match(r"^\s*#{1,6}\s+", line):
            break
        if started_as_bullet and re.match(r"^[-*]\s+\[[ xX]\]", line):
            break
        out.append(line)
    return "\n".join(out)


def load_ai_model_policy(
    policy_file: Optional[Path] = None,
    repo_root: Optional[Path] = None,
) -> Tuple[Optional[Dict[str, Any]], Optional[str]]:
    """Load `.github/ai_model_policy.json`. Returns (policy_dict, error_message)."""
    target = policy_file
    if target is None:
        base = repo_root if repo_root is not None else Path(__file__).resolve().parent.parent
        target = base / DEFAULT_POLICY_REL
    if not target.is_file():
        return None, f"AI 模型策略快照缺失：`{target}`（请确认 `.github/ai_model_policy.json` 存在）"
    try:
        data = json.loads(target.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        return None, f"AI 模型策略快照无法解析（`{target}`）：{exc}"
    if not isinstance(data, dict) or not isinstance(data.get("creators"), dict):
        return None, f"AI 模型策略快照格式无效（`{target}`缺少 `creators` 字段）"
    return data, None


def _active_policy_families(
    policy: Dict[str, Any],
    today: Optional[str] = None,
) -> List[Dict[str, Any]]:
    """Return active allowed families from `creators` plus valid non-expired `manual_overrides`."""
    if today is not None:
        today_date = _parse_iso_date(today)
        if today_date is None:
            raise ValueError(f"Invalid `today` date: {today!r} (expected ISO YYYY-MM-DD)")
    else:
        today_date = _dt.datetime.now(_dt.timezone.utc).date()

    rules = policy.get("selection_rules") if isinstance(policy.get("selection_rules"), dict) else {}
    allowed_creators = rules.get("allowed_creators") or ["Anthropic", "OpenAI", "Google"]
    creators = policy.get("creators") if isinstance(policy.get("creators"), dict) else {}

    out: List[Dict[str, Any]] = []
    for creator in allowed_creators:
        c_obj = creators.get(creator)
        if not isinstance(c_obj, dict):
            continue
        for fam in c_obj.get("families") or []:
            if isinstance(fam, dict) and fam.get("display_name"):
                entry = dict(fam)
                entry["creator"] = creator
                entry["is_override"] = False
                out.append(entry)

    for ov in policy.get("manual_overrides") or []:
        if not isinstance(ov, dict):
            continue
        exp = ov.get("expires_at")
        if exp is not None and (not isinstance(exp, str) or exp.strip() != ""):
            exp_date = _parse_iso_date(exp)
            # Fail-closed: malformed `expires_at` is treated as expired/invalid, never eternal
            if exp_date is None or today_date > exp_date:
                continue
        if ov.get("aliases"):
            entry = dict(ov)
            entry["creator"] = str(ov.get("creator") or "Override")
            entry["is_override"] = True
            out.append(entry)

    return out


def _normalize_match_text(text: str, *, keep_dots: bool = True) -> str:
    low = text.lower()
    if keep_dots:
        # Preserve dots between digits (e.g. 5.6, 6.3, 3.1), replace other punctuation with spaces
        low = re.sub(r"(?<!\d)\.(?!\d)", " ", low)
        low = re.sub(r"[^a-z0-9.]+", " ", low)
    else:
        low = re.sub(r"[^a-z0-9]+", " ", low)
    return re.sub(r"\s+", " ", low).strip()


def _effort_token_pattern(token: str) -> re.Pattern[str]:
    parts = [re.escape(p) for p in re.split(r"[\s_-]+", token.strip()) if p]
    body = r"[\s_-]+".join(parts)
    return re.compile(rf"(?:^|[^a-z0-9])({body})(?:$|[^a-z0-9])", re.IGNORECASE)


def _classify_effort_text(
    text: str,
    allowed_efforts: Sequence[str],
    disallowed_efforts: Sequence[str],
) -> Tuple[Optional[str], Optional[str]]:
    """Return (matched_token, 'disallowed'|'allowed') from text. Checks disallowed first."""
    if not text or not text.strip():
        return None, None
    dis_set = {t.strip().lower() for t in disallowed_efforts if t.strip()}
    dis_set.update({"no-thinking", "no thinking", "non-thinking", "non thinking", "non reasoning"})
    all_set = {t.strip().lower() for t in allowed_efforts if t.strip()}
    all_set.update({"ultra-think", "ultra_think", "deepthink"})

    dis_sorted = sorted(dis_set, key=len, reverse=True)
    all_sorted = sorted(all_set, key=len, reverse=True)

    for tok in dis_sorted:
        m = _effort_token_pattern(tok).search(text)
        if m:
            return tok, "disallowed"
    for tok in all_sorted:
        m = _effort_token_pattern(tok).search(text)
        if m:
            return tok, "allowed"
    return None, None


def _strip_subscription_plan_prefixes(model_raw: str) -> str:
    """Remove plan-tier words like `Claude Max (...)` so plan names are not misread as inline effort `max`."""
    return _SUBSCRIPTION_PLAN_PREFIX_RE.sub(r"\1", model_raw)


def _strip_effort_tokens(text: str, allowed_efforts: Sequence[str], disallowed_efforts: Sequence[str]) -> str:
    cleaned = text
    all_toks = sorted(
        {
            t.strip().lower()
            for t in (*allowed_efforts, *disallowed_efforts, "ultra-think", "ultra_think", "deepthink", "non-thinking", "no-thinking")
            if t.strip()
        },
        key=len,
        reverse=True,
    )
    cleaned = re.sub(
        r"\b(?:reasoning|thinking)\s*(?:effort|level)?\s*[=:]\s*[a-z_-]+\b",
        " ",
        cleaned,
        flags=re.IGNORECASE,
    )
    for tok in all_toks:
        parts = [re.escape(p) for p in re.split(r"[\s_-]+", tok) if p]
        body = r"[\s_-]+".join(parts)
        cleaned = re.sub(rf"(?:^|(?<=[^a-z0-9])){body}(?=$|[^a-z0-9])", " ", cleaned, flags=re.IGNORECASE)
    cleaned = re.sub(r"\b(?:reasoning|thinking|effort|level|mode)\b", " ", cleaned, flags=re.IGNORECASE)
    cleaned = re.sub(r"[^a-z0-9.]+", " ", cleaned.lower())
    return re.sub(r"\s+", " ", cleaned).strip()


def _is_bare_tool_only(
    model_raw: str,
    allowed_efforts: Sequence[str],
    disallowed_efforts: Sequence[str],
) -> bool:
    stripped = _strip_effort_tokens(model_raw, allowed_efforts, disallowed_efforts)
    if not stripped:
        return True
    if stripped in BARE_TOOL_NAMES:
        return True
    # Also handle combinations like "Cursor + Copilot" or "Claude Code (high) / Cursor"
    parts = [p.strip() for p in re.split(r"[,/+&|]+", model_raw.lower()) if p.strip()]
    non_empty_parts = [
        _strip_effort_tokens(p, allowed_efforts, disallowed_efforts) for p in parts
    ]
    non_empty_parts = [p for p in non_empty_parts if p]
    if non_empty_parts and all(p in BARE_TOOL_NAMES for p in non_empty_parts):
        return True
    return False


def _has_lightweight_tier_token(model_raw: str) -> Optional[str]:
    m_phrase = _LIGHTWEIGHT_PHRASE_RE.search(model_raw)
    if m_phrase:
        return m_phrase.group(0)
    for tok in re.findall(r"[a-z0-9]+", model_raw.lower()):
        if tok in _LIGHTWEIGHT_SINGLE_TOKENS:
            return tok
    return None


def _match_allowed_family(
    model_raw: str,
    families: Sequence[Dict[str, Any]],
) -> Optional[Dict[str, Any]]:
    """Boundary-aware match of declared model string against policy aliases."""
    norm_dot = _normalize_match_text(model_raw, keep_dots=True)
    if not norm_dot:
        return None
    for fam in families:
        aliases = fam.get("aliases") or []
        for alias in aliases:
            alias_dot = _normalize_match_text(str(alias), keep_dots=True)
            if not alias_dot:
                continue
            if re.search(rf"(?:^| ){re.escape(alias_dot)}(?:$| )", norm_dot):
                return fam
    return None


def _extract_commit_message(c: Dict[str, Any]) -> str:
    """Extract commit message from either GitHub REST or GraphQL (`gh pr view --json commits`) shape."""
    commit_obj = c.get("commit") if isinstance(c.get("commit"), dict) else {}
    msg = c.get("message") or commit_obj.get("message")
    if isinstance(msg, str) and msg:
        return msg
    headline = str(c.get("messageHeadline") or "")
    body = str(c.get("messageBody") or "")
    if headline and body:
        return f"{headline}\n\n{body}"
    return headline or body


def _extract_commit_identities(c: Dict[str, Any]) -> List[str]:
    """Extract author/committer logins & emails from REST or GraphQL commit objects."""
    commit_obj = c.get("commit") if isinstance(c.get("commit"), dict) else {}
    author_obj = commit_obj.get("author") if isinstance(commit_obj.get("author"), dict) else {}
    committer_obj = commit_obj.get("committer") if isinstance(commit_obj.get("committer"), dict) else {}
    gh_author = c.get("author") if isinstance(c.get("author"), dict) else {}
    gh_committer = c.get("committer") if isinstance(c.get("committer"), dict) else {}

    identities: List[str] = [
        str(c.get("author_login") or gh_author.get("login") or ""),
        str(c.get("author_email") or author_obj.get("email") or ""),
        str(c.get("committer_login") or gh_committer.get("login") or ""),
        str(c.get("committer_email") or committer_obj.get("email") or ""),
    ]
    # GraphQL `gh pr view --json commits` puts authors in `authors: [{login, email, name}]`
    raw_authors = c.get("authors")
    if isinstance(raw_authors, list):
        for a in raw_authors:
            if isinstance(a, dict):
                identities.append(str(a.get("login") or ""))
                identities.append(str(a.get("email") or ""))
    return [x for x in identities if x]


def _check_commit_ai_trailers(
    commits: Sequence[Dict[str, Any]],
    *,
    declared_no_ai: bool,
    declared_ai_allowed: bool,
) -> Tuple[List[str], List[str]]:
    """Cross-check commit Co-Authored-By trailers & bot identities against PR AI disclosure.

    Inspects ONLY explicit trailer lines (`Co-Authored-By:`, `Generated-By:`, etc.) and
    commit author/committer identities — NEVER arbitrary commit message prose.
    """
    errors: List[str] = []
    warnings: List[str] = []
    ai_hits: List[str] = []
    disallowed_trailer_hits: List[str] = []

    for c in commits:
        if not isinstance(c, dict):
            continue
        sha = _sanitize_inline_code(str(c.get("sha") or c.get("oid") or "")[:7] or "unknown", max_len=16)
        msg = _extract_commit_message(c)

        for ident in _extract_commit_identities(c):
            if COMMIT_AI_BOT_IDENTITY_RE.search(ident):
                safe_ident = _sanitize_inline_code(ident, max_len=80)
                ai_hits.append(f"`{sha}` (author/committer `{safe_ident}`)")
                break

        for line in msg.splitlines():
            m_tr = COMMIT_TRAILER_RE.match(line)
            if not m_tr:
                continue
            trailer_key = _sanitize_inline_code(m_tr.group(1), max_len=32)
            trailer_val = m_tr.group(2).strip()
            safe_val = _sanitize_inline_code(trailer_val, max_len=100)
            if COMMIT_AI_SIGNATURE_RE.search(trailer_val):
                ai_hits.append(f"`{sha}` (`{trailer_key}: {safe_val}`)")
                if declared_ai_allowed and COMMIT_DISALLOWED_MODEL_IN_TRAILER_RE.search(trailer_val):
                    disallowed_trailer_hits.append(f"`{sha}` (`{trailer_key}: {safe_val}`)")

    if declared_no_ai and ai_hits:
        sample = "; ".join(ai_hits[:3])
        errors.append(
            f"PR 正文申报未使用 AI（`否`），但提交记录中检测到明确的 AI 协作签名：{sample}。"
            "请如实更新「AI 辅助声明」中的使用状态、具体模型名称与推理强度。"
        )
    elif declared_ai_allowed and disallowed_trailer_hits:
        sample = "; ".join(disallowed_trailer_hits[:3])
        warnings.append(
            f"提交 trailer 中出现了非基线/轻量模型标识：{sample}；请审稿人核对 PR 正文申报模型与实际提交是否一致。"
        )

    return errors, warnings


def evaluate_ai_model_policy(
    body: str,
    changed_files: Sequence[str],
    *,
    commits: Optional[Sequence[Dict[str, Any]]] = None,
    policy_file: Optional[Path] = None,
    policy_data: Optional[Dict[str, Any]] = None,
    repo_root: Optional[Path] = None,
    enforce_on_docs_only: bool = False,
    today: Optional[str] = None,
) -> Dict[str, Any]:
    """Evaluate AI disclosure, Big-3 AA model/reasoning gate, and commit trailer consistency."""
    errors: List[str] = []
    warnings: List[str] = []
    clean_body = _strip_comments_and_fences(body or "")
    norm_files = [f.replace("\\", "/") for f in changed_files]
    fork_pr_urls = FORK_PR_RE.findall(clean_body)

    # Pure docs-only PRs (only docs changed AND no linked fork code PR) are exempt from model tier gate
    is_pure_docs_only = (
        bool(norm_files)
        and all(_is_docs_only_file(f) for f in norm_files)
        and not bool(fork_pr_urls)
        and not enforce_on_docs_only
    )

    policy: Optional[Dict[str, Any]] = policy_data
    policy_err: Optional[str] = None
    if policy is None:
        policy, policy_err = load_ai_model_policy(policy_file=policy_file, repo_root=repo_root)

    rules = policy.get("selection_rules") if isinstance(policy, dict) and isinstance(policy.get("selection_rules"), dict) else {}
    allowed_efforts = tuple(rules.get("allowed_efforts") or DEFAULT_ALLOWED_EFFORTS)
    disallowed_efforts = tuple(rules.get("disallowed_efforts") or DEFAULT_DISALLOWED_EFFORTS)

    ai_info: Dict[str, Any] = {
        "ai_used": None,
        "declared_model": None,
        "matched_family": None,
        "declared_effort": None,
        "is_pure_docs_only": is_pure_docs_only,
        "fork_pr_linked": bool(fork_pr_urls),
        "model_gate_enforced": False,
        "model_gate_failed": False,
        "policy_snapshot_date": policy.get("snapshot_date") if isinstance(policy, dict) else None,
        "policy_source_url": policy.get("source_url") if isinstance(policy, dict) else None,
    }

    ai_block = _extract_ai_block(clean_body)
    if ai_block is None:
        errors.append(
            "缺少强制「AI 辅助声明 / AI-Assisted Disclosure」：请注明是否使用 AI 编程助手；"
            "若使用，必须注明工具、具体模型名称与推理/思考强度（如 `Claude Code (Claude Opus 5.6, high)`、`Codex (GPT-6.3 Astra, xhigh)`）。"
        )
        return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": policy}

    # Strip parenthetical example hints before extracting fields
    stripped_lines = [_strip_example_parens(ln) for ln in ai_block.splitlines()]

    # Inspect `是否使用` / `Used AI` field VALUE (after `:`), NOT the label (so `Used AI (Yes/No): No` passes!)
    used_vals: List[str] = []
    for ln in stripped_lines:
        if AI_STRUCTURAL_SECTION_RE.search(ln) and not AI_USED_LINE_RE.search(ln):
            continue
        m_used = AI_USED_LINE_RE.search(ln)
        if m_used:
            used_vals.append(_clean_field_value(m_used.group(1)))

    if used_vals:
        primary_used_val = used_vals[0]
        if any(p.search(primary_used_val) for p in AI_USED_PLACEHOLDER_PATTERNS):
            errors.append(
                "「AI 辅助声明」仍保留默认模板占位符（如 `否 / 是`），请如实选择具体选项。"
            )
            return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": policy}
        is_no = bool(AI_USED_VAL_NO_RE.match(primary_used_val)) and not bool(AI_USED_VAL_YES_RE.match(primary_used_val))
    else:
        # Fallback when no `是否使用:` / `Used AI:` line exists
        if any(p.search(ai_block) for p in AI_USED_PLACEHOLDER_PATTERNS):
            errors.append(
                "「AI 辅助声明」仍保留默认模板占位符（如 `否 / 是`），请如实选择具体选项。"
            )
            return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": policy}
        is_no = False

    if is_no:
        ai_info["ai_used"] = False
        tr_errs, tr_warns = _check_commit_ai_trailers(
            commits or (),
            declared_no_ai=True,
            declared_ai_allowed=False,
        )
        errors.extend(tr_errs)
        warnings.extend(tr_warns)
        return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": policy}

    # AI was used (or not explicitly "否")
    ai_info["ai_used"] = True

    model_candidates: List[str] = []
    for ln in stripped_lines:
        if AI_SECTION_RE.search(ln):
            continue
        m = AI_MODEL_LINE_RE.search(ln)
        if m:
            model_candidates.append(_clean_field_value(m.group(1)))

    effort_candidates: List[str] = []
    for ln in stripped_lines:
        if AI_SECTION_RE.search(ln):
            continue
        m = AI_EFFORT_LINE_RE.search(ln)
        if m:
            effort_candidates.append(_clean_field_value(m.group(1)))

    raw_model_val = model_candidates[0] if model_candidates else ""
    raw_effort_val = effort_candidates[0] if effort_candidates else ""

    if raw_model_val and any(p.search(raw_model_val) for p in AI_VALUE_PLACEHOLDER_PATTERNS):
        errors.append(
            "「AI 辅助声明」中的模型名称仍保留默认占位符（如 `<工具与模型>`），请如实填写具体工具与模型名称。"
        )
        ai_info["model_gate_failed"] = not is_pure_docs_only
        return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": policy}

    if raw_effort_val and any(p.search(raw_effort_val) for p in AI_VALUE_PLACEHOLDER_PATTERNS):
        errors.append(
            "「AI 辅助声明」中的推理/思考强度仍保留默认占位符（如 `<high|xhigh|max>`），请如实填写具体推理强度。"
        )
        ai_info["model_gate_failed"] = not is_pure_docs_only
        return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": policy}

    # Fallback: allow inline tool/model disclosure when contributor didn't use the sub-bullet key
    if not raw_model_val or _is_placeholder_or_empty(raw_model_val) or _is_not_applicable_val(raw_model_val):
        raw_model_val = ""
        for ln in stripped_lines:
            if AI_EFFORT_LINE_RE.search(ln):
                continue
            if re.search(
                r"\b(claude|gpt[-\s]*\d|codex|gemini|antigravity|cursor|copilot|opencode|deepseek|qwen|o[134]-|sonnet|opus|fable)\b",
                ln,
                re.IGNORECASE,
            ):
                parts = re.split(r"[：:]", ln, maxsplit=1)
                candidate = _clean_field_value(parts[1] if len(parts) > 1 else ln)
                if candidate and not _is_placeholder_or_empty(candidate) and not _is_not_applicable_val(candidate):
                    raw_model_val = candidate
                    break

    if not raw_model_val or len(raw_model_val) < 3:
        errors.append(
            "「AI 辅助声明」已声明使用 AI（或未明确填「否」），但未注明具体工具与模型名称。"
        )
        ai_info["model_gate_failed"] = not is_pure_docs_only
        return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": policy}

    safe_model_val = _sanitize_inline_code(raw_model_val)
    ai_info["declared_model"] = safe_model_val

    # Reject bare tool names without a specific model on ALL AI-assisted PRs
    if _is_bare_tool_only(raw_model_val, allowed_efforts, disallowed_efforts):
        errors.append(
            f"「AI 辅助声明」仅填写了工具名（`{safe_model_val}`），未注明**具体模型名称**"
            "（例如 `Claude Code (Claude Opus 5.6, high)`、`Codex (GPT-6.3 Astra, xhigh)`、`Antigravity (Gemini 4 Neon, high)`）。"
        )
        ai_info["model_gate_failed"] = not is_pure_docs_only
        return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": policy}

    # Pure docs-only PRs (with no linked fork PR) are exempt from the Big-3 model tier & effort baseline
    if is_pure_docs_only:
        return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": policy}

    # Enforce Big-3 Artificial Analysis flagship/sub-flagship + high+ reasoning effort gate
    ai_info["model_gate_enforced"] = True
    if policy is None:
        errors.append(policy_err or "无法加载 AI 模型质量基线策略（`.github/ai_model_policy.json`）。")
        ai_info["model_gate_failed"] = True
        return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": None}

    active_families = _active_policy_families(policy, today=today)
    model_ok = True

    lw_tok = _has_lightweight_tier_token(raw_model_val)
    non_big3_m = _NON_BIG3_MODEL_RE.search(raw_model_val)
    if lw_tok is not None:
        model_ok = False
        errors.append(
            f"所申报 AI 模型（`{safe_model_val}`）属于轻量档位（命中 `{_sanitize_inline_code(lw_tok, 40)}`），不符合非纯文档 PR 的核心质量基线要求。"
        )
    elif non_big3_m is not None:
        model_ok = False
        errors.append(
            f"所申报 AI 模型（`{safe_model_val}`）不在当前 Artificial Analysis Big-3（Anthropic / OpenAI / Google）旗舰/次旗舰白名单内（命中 `{_sanitize_inline_code(non_big3_m.group(0), 40)}`）。"
        )
    else:
        matched_fam = _match_allowed_family(raw_model_val, active_families)
        if matched_fam is None:
            model_ok = False
            errors.append(
                f"所申报 AI 模型（`{safe_model_val}`）未匹配当前 Artificial Analysis Big-3（Anthropic / OpenAI / Google）旗舰/次旗舰基线列表。"
            )
        else:
            ai_info["matched_family"] = {
                "creator": matched_fam.get("creator"),
                "tier": matched_fam.get("tier"),
                "family_id": matched_fam.get("family_id"),
                "display_name": matched_fam.get("display_name"),
            }

    # Check reasoning / thinking effort (dedicated line AND inline in model string).
    # IMPORTANT: NEVER use `_is_not_applicable_val()` here, because `"none"` is an explicit disallowed effort!
    eff_line_tok, eff_line_kind = (None, None)
    if raw_effort_val and not _is_placeholder_or_empty(raw_effort_val) and not _is_effort_absent(raw_effort_val):
        eff_line_tok, eff_line_kind = _classify_effort_text(raw_effort_val, allowed_efforts, disallowed_efforts)

    model_for_inline_effort = _strip_subscription_plan_prefixes(raw_model_val)
    eff_inline_tok, eff_inline_kind = _classify_effort_text(
        model_for_inline_effort, allowed_efforts, disallowed_efforts
    )

    safe_effort_val = _sanitize_inline_code(raw_effort_val)
    effort_ok = False
    if eff_line_kind == "disallowed":
        ai_info["declared_effort"] = eff_line_tok
        errors.append(
            f"所申报推理/思考强度为 `{eff_line_tok}`（来自 `{safe_effort_val}`），低于非纯文档 PR 要求的 `high` 及以上基线（需 `high` / `xhigh` / `max` 等）。"
        )
    elif eff_inline_kind == "disallowed":
        ai_info["declared_effort"] = eff_inline_tok
        errors.append(
            f"模型字段中包含低于基线的推理强度标识 `{eff_inline_tok}`（来自 `{safe_model_val}`），非纯文档 PR 要求 `high` 及以上（`high` / `xhigh` / `max` 等）。"
        )
    elif eff_line_kind == "allowed":
        ai_info["declared_effort"] = eff_line_tok
        effort_ok = True
    elif eff_inline_kind == "allowed":
        ai_info["declared_effort"] = eff_inline_tok
        effort_ok = True
    else:
        if raw_effort_val and not _is_effort_absent(raw_effort_val):
            errors.append(
                f"无法识别所申报的推理/思考强度（`{safe_effort_val}`）；非纯文档 PR 必须明确注明 `high` 及以上（如 `high`、`xhigh`、`max`、`extended`、`deep think`）。"
            )
        else:
            errors.append(
                "未注明推理/思考强度（Reasoning Effort）：非纯文档 AI 辅助 PR 必须在模板「推理/思考强度」栏或模型括号内明确注明 `high` 及以上（如 `Claude Code (Claude Opus 5.6, high)` 或 `推理/思考强度：xhigh`）。"
            )

    if not model_ok or not effort_ok:
        ai_info["model_gate_failed"] = True

    tr_errs, tr_warns = _check_commit_ai_trailers(
        commits or (),
        declared_no_ai=False,
        declared_ai_allowed=model_ok and effort_ok,
    )
    errors.extend(tr_errs)
    warnings.extend(tr_warns)

    return {"errors": errors, "warnings": warnings, "ai_info": ai_info, "policy": policy}


def _check_body_file_drift(
    clean_body: str,
    changed_files: List[str],
    repo_root: Optional[Path],
) -> List[str]:
    """Detect files cited in PR body that do not exist in repo or were not changed in diff."""
    warnings: List[str] = []
    changed_norm = {f.replace("\\", "/") for f in changed_files}
    changed_basenames = {Path(f).name for f in changed_norm}

    seen_tokens: set[str] = set()
    nonexistent: List[str] = []
    untouched_drivers: List[str] = []

    for m in BACKTICK_CODE_FILE_RE.finditer(clean_body):
        tok = m.group(1).replace("\\", "/")
        if tok in seen_tokens:
            continue
        seen_tokens.add(tok)

        if tok in STANDARD_CONTEXT_FILES or Path(tok).name in {Path(p).name for p in STANDARD_CONTEXT_FILES}:
            continue
        if tok in changed_norm or Path(tok).name in changed_basenames:
            continue

        if repo_root is not None:
            if "/" in tok:
                exists = (repo_root / tok).exists()
            else:
                exists = any((repo_root / "board/opd2515/package").rglob(tok))
            if not exists:
                nonexistent.append(tok)
                continue

        if tok.startswith("Opd2515"):
            bullet_re = re.compile(
                r"^\s*[-*]\s+(?:\*\*[^*]+\*\*\s*[:：]?\s*)?`" + re.escape(tok) + r"`",
                re.MULTILINE,
            )
            if bullet_re.search(clean_body):
                untouched_drivers.append(tok)

    if nonexistent:
        listed = ", ".join(f"`{_sanitize_inline_code(p, 80)}`" for p in nonexistent[:6])
        warnings.append(
            f"PR 正文提及了仓库中不存在的文件路径（可能存在正文与实际 diff 不一致）：{listed}"
        )
    if untouched_drivers:
        listed = ", ".join(f"`{_sanitize_inline_code(p, 80)}`" for p in untouched_drivers[:6])
        warnings.append(
            f"PR 正文改动条目中列出了本次 diff 未修改的驱动文件：{listed}（请核对描述准确性）"
        )
    return warnings


def evaluate_pr_policy(
    title: str,
    body: str,
    changed_files: List[str],
    labels: Optional[List[str]] = None,
    repo_root: Optional[Path] = None,
    is_draft: bool = False,
    commits: Optional[Sequence[Dict[str, Any]]] = None,
    policy_file: Optional[Path] = None,
    policy_data: Optional[Dict[str, Any]] = None,
    ai_model_only: bool = False,
    enforce_on_docs_only: bool = False,
    today: Optional[str] = None,
) -> Dict[str, Any]:
    """Evaluate PR metadata against OPD2515 contribution & quality policy."""
    errors: List[str] = []
    warnings: List[str] = []
    triggered_gates: List[str] = []

    labels_set = set(labels or [])
    norm_files = [f.replace("\\", "/") for f in changed_files]
    clean_body = _strip_comments_and_fences(body or "")

    # AI disclosure & Artificial Analysis Big-3 quality baseline (runs in both full & --ai-model-only modes)
    ai_res = evaluate_ai_model_policy(
        body=body,
        changed_files=norm_files,
        commits=commits,
        policy_file=policy_file,
        policy_data=policy_data,
        repo_root=repo_root,
        enforce_on_docs_only=enforce_on_docs_only,
        today=today,
    )
    ai_info = ai_res["ai_info"]
    loaded_policy = ai_res["policy"]
    if ai_info.get("model_gate_enforced"):
        triggered_gates.append("AI 模型质量基线 (AA Big-3 high+)")

    if ai_model_only:
        errors.extend(ai_res["errors"])
        warnings.extend(ai_res["warnings"])
        exempted = EXEMPT_LABEL in labels_set
        if exempted and errors:
            for e in errors:
                warnings.append(f"[Exempted via `{EXEMPT_LABEL}`] {e}")
            errors = []
            ai_info["model_gate_failed"] = False
        return {
            "ok": len(errors) == 0,
            "exempted": exempted,
            "is_draft": is_draft,
            "ai_model_only": True,
            "verify_level": None,
            "triggered_gates": triggered_gates,
            "errors": errors,
            "warnings": warnings,
            "changed_count": len(norm_files),
            "ai_policy": ai_info,
            "_policy_snapshot": loaded_policy,
        }

    # 1. PR Title format (Warning only)
    if not CONVENTIONAL_TITLE_RE.match((title or "").strip()):
        warnings.append(
            "PR 标题建议采用 Conventional Commits 格式，例如 `fix(wifi): ...`、`feat(display): ...`、`docs(guide): ...`。"
        )

    # 2. Verification Level (Required, exactly one)
    checked_levels = [m.group(2) for m in VERIFY_CHECKBOX_RE.finditer(clean_body)]
    verify_level: Optional[str] = None
    if len(checked_levels) == 0:
        errors.append(
            "未勾选验证级别：请套用官方 PR 模板（`.github/PULL_REQUEST_TEMPLATE.md`），"
            "从 `docs-only` / `host-only` / `partial-hw` / `full-hw` 中如实勾选一项。"
        )
    elif len(checked_levels) > 1:
        errors.append(
            f"验证级别勾选了多项（{', '.join(f'`{x}`' for x in checked_levels)}），请仅勾选实际完成的最高一项。"
        )
    else:
        verify_level = checked_levels[0]

    has_non_docs = any(not _is_docs_only_file(f) for f in norm_files) if norm_files else False
    if verify_level == "docs-only" and has_non_docs:
        errors.append("本次改动包含代码/脚本/配置，不能勾选 `docs-only`，请改选 `host-only` / `partial-hw` / `full-hw`。")

    # 3. Fixes/Closes #N consistency with verification level
    closing_hits = CLOSING_ISSUE_RE.findall(clean_body)
    if closing_hits:
        refs_str = ", ".join(f"`{kw} #{num}`" for kw, num in closing_hits[:4])
        if verify_level in ("docs-only", "host-only"):
            errors.append(
                f"当前验证级别为 `{verify_level}`（未真机确认根因消除），禁止使用 {refs_str} 自动关闭 Issue，请改为 `Refs #编号`。"
            )
        elif verify_level == "partial-hw":
            warnings.append(
                f"当前验证级别为 `partial-hw` 但使用了 {refs_str}；若仅为防御性缓解或部分验证，建议改为 `Refs #编号`。"
            )

    # 4. Baseline Commit SHA (Required when non-docs-only)
    if verify_level != "docs-only" and (has_non_docs or not norm_files):
        baseline_matches = [m.group(1) for m in BASELINE_LINE_RE.finditer(clean_body)]
        baseline_ok = any(
            not _is_placeholder_or_empty(_clean_field_value(v)) and BASELINE_VALUE_RE.search(v)
            for v in baseline_matches
        )
        if not baseline_ok:
            errors.append(
                "未填写「验证基于的基线 Commit SHA」（请注明 7+ 位 Commit SHA 或 release tag，如 `596ec68` 或 `v0.5.1`）。"
            )

    # 5. Mandatory Checklist presence
    checklist_sec = _extract_section(clean_body, CHECKLIST_HEADER_RE)
    if checklist_sec is None:
        errors.append(
            "缺少「提交前强制检查 / Mandatory Checklist」区块：请完整套用 `.github/PULL_REQUEST_TEMPLATE.md`。"
        )
    elif _section_checked_count(checklist_sec) < 3:
        warnings.append(
            "「提交前强制检查 / Mandatory Checklist」勾选数量较少，请确认已逐项自检安全红线与单 PR 单职责。"
        )

    # 6. Merge AI-Assisted Disclosure & Big-3 AA Model Gate results
    errors.extend(ai_res["errors"])
    warnings.extend(ai_res["warnings"])

    # 7. Conditional Gate C: Firmware-sensitive subsystems (CONTRIBUTING.md §5.4)
    fw_hits = [f for f in norm_files if any(p.search(f) for p in FIRMWARE_SENSITIVE_PATTERNS)]
    if fw_hits and verify_level != "docs-only":
        triggered_gates.append("Gate C (ColorOS 固件/高通子系统)")
        gate_c_sec = _extract_section(clean_body, re.compile(r"###\s*C\.", re.IGNORECASE))
        if gate_c_sec is None:
            errors.append(
                f"本 PR 触及固件敏感路径（如 `{fw_hits[0]}`），缺少「专项质量门禁 ### C.（跨 ColorOS 固件版本 / 高通子系统）」区块。"
            )
        elif _section_marks_not_applicable(gate_c_sec):
            errors.append(
                f"本 PR 触及固件敏感路径（如 `{fw_hits[0]}`），专项门禁 C 不可勾选「不适用」；请说明对主基线 `.310` 的兼容性与单测覆盖情况。"
            )

        coloros_vals = [_clean_field_value(m.group(1)) for m in COLOROS_LINE_RE.finditer(clean_body)]
        slot_vals = [_clean_field_value(m.group(1)) for m in SLOT_LINE_RE.finditer(clean_body)]
        if verify_level in ("partial-hw", "full-hw", None):
            has_coloros = any(
                not _is_placeholder_or_empty(v) and not _is_not_applicable_val(v) for v in coloros_vals
            )
            has_slot = any(
                not _is_placeholder_or_empty(v) and not _is_not_applicable_val(v) for v in slot_vals
            )
            if not has_coloros:
                errors.append(
                    "触及固件敏感子系统且包含真机验证时，必须在验证环境信息中填写「原厂 ColorOS 固件版本」（如 `OPD2515_16.0.8.310(CN01)` / `OPD2515_16.0.10.500(CN01)`）。"
                )
            if not has_slot:
                errors.append(
                    "触及固件敏感子系统且包含真机验证时，必须在验证环境信息中填写「Android A/B 槽位与 macOS 启动方式」（如 `Android _a` + `ESP active` / `RAM boot`）。"
                )

    # 8. Conditional Gate B: macOS UI / Touch / Keyboard / Lock Screen (CONTRIBUTING.md §5.3)
    gui_hits = [f for f in norm_files if any(p.search(f) for p in GUI_SENSITIVE_PATTERNS)]
    if gui_hits and verify_level != "docs-only":
        triggered_gates.append("Gate B (macOS UI / 触控 / 锁屏)")
        gate_b_sec = _extract_section(clean_body, re.compile(r"###\s*B\.", re.IGNORECASE))
        if gate_b_sec is None:
            errors.append(
                f"本 PR 触及 UI/触控/锁屏路径（如 `{gui_hits[0]}`），缺少「专项质量门禁 ### B.（opd2515-pad-gui）」区块。"
            )
        elif _section_marks_not_applicable(gate_b_sec):
            ui_app_hits = [f for f in gui_hits if f.startswith("tools/tablet/")]
            if ui_app_hits and verify_level in ("partial-hw", "full-hw"):
                errors.append(
                    f"本 PR 修改了桌面套件 UI/服务（如 `{ui_app_hits[0]}`），专项门禁 B 不可勾选「不适用」。"
                )
            else:
                warnings.append(
                    f"本 PR 触及 `{gui_hits[0]}` 但专项门禁 B 勾选了「不适用」，请审稿人确认无需 GUI Act vs Assert 验收。"
                )

    # 9. Conditional Gate A: Performance / Power / Sleep / SSR / Stability RCA (CONTRIBUTING.md §5.2)
    rca_file_hits = [f for f in norm_files if any(p.search(f) for p in RCA_FILE_PATTERNS)]
    rca_title_hit = bool(RCA_TITLE_RE.search(title or ""))
    if (rca_file_hits or rca_title_hit) and verify_level != "docs-only":
        triggered_gates.append("Gate A (性能/功耗/睡眠/稳定性 RCA)")
        gate_a_sec = _extract_section(clean_body, re.compile(r"###\s*A\.", re.IGNORECASE))
        if gate_a_sec is None:
            errors.append(
                "本 PR 涉及性能/功耗/睡眠/稳定性改动，缺少「专项质量门禁 ### A.（opd2515-rca）」区块。"
            )
        elif _section_marks_not_applicable(gate_a_sec) and rca_file_hits:
            warnings.append(
                f"本 PR 修改了功耗/睡眠/基准路径（如 `{rca_file_hits[0]}`），但专项门禁 A 勾选了「不适用」，请确认是否需要 E2/E3 闭合实证。"
            )

    # 10. 7-Fork coordination check
    touches_setup_build = "scripts/setup_build.sh" in norm_files
    fork_pr_urls = FORK_PR_RE.findall(clean_body)
    if touches_setup_build or fork_pr_urls:
        triggered_gates.append("7-Fork 协同")
        has_commit_sync_note = bool(re.search(r"(UNIXNU_COMMIT|GBL_COMMIT|setup_build\.sh)", clean_body))
        if touches_setup_build and not fork_pr_urls and not re.search(r"GuangYiDing/", clean_body):
            warnings.append(
                "本 PR 修改了 `scripts/setup_build.sh`，建议在正文注明对应 `GuangYiDing/*` Fork 仓的 PR 链接或 commit 说明。"
            )
        if fork_pr_urls and not has_commit_sync_note:
            warnings.append(
                "正文引用了独立 Fork 仓 PR，请在模板 7-Fork 协同栏注明 `scripts/setup_build.sh` 中 `UNIXNU_COMMIT`/`GBL_COMMIT` 的同步状态。"
            )

    # 11. Body vs Diff file drift check (Warning)
    warnings.extend(_check_body_file_drift(clean_body, norm_files, repo_root))

    exempted = EXEMPT_LABEL in labels_set
    if exempted and errors:
        for e in errors:
            warnings.append(f"[Exempted via `{EXEMPT_LABEL}`] {e}")
        errors = []
        ai_info["model_gate_failed"] = False

    ok = len(errors) == 0
    return {
        "ok": ok,
        "exempted": exempted,
        "is_draft": is_draft,
        "ai_model_only": False,
        "verify_level": verify_level,
        "triggered_gates": triggered_gates,
        "errors": errors,
        "warnings": warnings,
        "changed_count": len(norm_files),
        "ai_policy": ai_info,
        "_policy_snapshot": loaded_policy,
    }


def _render_ai_baseline_guidance(policy: Optional[Dict[str, Any]]) -> List[str]:
    lines: List[str] = [
        "",
        "#### 为什么有此基线（保证核心功能的质量 / Protecting Core Stability）",
        "",
        "本项目非纯文档 PR 直接涉及 SM8845P 底层硬件寄存器、SMMU/DMA 内存安全、XNU 内核 ABI、固件 `.pins`/OTA 签名及 7 个独立 Fork 仓。"
        "能力较弱或低推理强度的 AI 模型生成的补丁往往在表观上合理，却容易在初审后引入隐蔽的硬件回归与高昂的返工排查成本。"
        "采用客观、自动同步的第三方榜单（Artificial Analysis）作为统一基线，旨在保护核心功能质量；"
        "同时，**纯人工编写 PR（`是否使用：否`）**、**纯文档 PR（`docs-only`）** 以及经维护者评估的 **`policy:exempt`** 例外均完全欢迎。",
    ]

    if isinstance(policy, dict) and isinstance(policy.get("creators"), dict):
        snap_date = _sanitize_inline_code(str(policy.get("snapshot_date") or "unknown"), 32)
        src_url = policy.get("source_url") or "https://artificialanalysis.ai/#intelligence"
        rules = policy.get("selection_rules") if isinstance(policy.get("selection_rules"), dict) else {}
        creators = rules.get("allowed_creators") or ["Anthropic", "OpenAI", "Google"]
        lines.extend(
            [
                "",
                f"**当前自动同步基线允许的 Big-3 旗舰 / 次旗舰模型**（快照日期：`{snap_date}`，来源：[Artificial Analysis]({src_url})，要求推理强度 **`high` 及以上**，如 `high` / `xhigh` / `max`）：",
                "",
            ]
        )
        for creator in creators:
            c_obj = policy["creators"].get(creator)
            if not isinstance(c_obj, dict):
                continue
            fams = c_obj.get("families") or []
            if not fams:
                continue
            fam_strs = [
                f"**{f['display_name']}** (`{f.get('tier', 'flagship')}`)"
                for f in fams
                if isinstance(f, dict) and f.get("display_name")
            ]
            if fam_strs:
                lines.append(f"- **{creator}**：{' / '.join(fam_strs)}")

    lines.extend(
        [
            "",
            "**可选处理方式：**",
            "1. 使用上述允许的 Big-3 旗舰/次旗舰模型并开启 `high` / `xhigh` / `max` 推理强度重新审查或完善改动，随后更新本 PR 的「AI 辅助声明」即可自动重检；",
            "2. 若本 PR 实际只需修改文档，请拆分掉非文档文件使其满足纯 `docs-only`；",
            f"3. 若为紧急回滚或特殊情况，请联系维护者评估并添加 `{EXEMPT_LABEL}` 标签。",
        ]
    )
    return lines


def _cap_comment_length(text: str, max_chars: int = MAX_COMMENT_CHARS) -> str:
    if len(text) <= max_chars:
        return text
    suffix = "\n\n_(输出已截断以符合 GitHub 评论长度限制)_\n"
    return text[: max_chars - len(suffix)].rstrip() + suffix


def render_markdown(result: Dict[str, Any], pr_number: Optional[int] = None) -> str:
    """Render idempotent Markdown summary suitable for PR comment and GITHUB_STEP_SUMMARY."""
    ok = result["ok"]
    exempted = result["exempted"]
    errors: List[str] = result["errors"]
    warnings: List[str] = result["warnings"]
    gates: List[str] = result["triggered_gates"]
    ai_only = bool(result.get("ai_model_only"))
    ai_policy = result.get("ai_policy") or {}
    policy_snap = result.get("_policy_snapshot")

    if ok and exempted:
        badge = f"PASS（已由维护者通过 `{EXEMPT_LABEL}` 豁免）"
    elif ok:
        badge = "PASS"
    else:
        badge = "ACTION REQUIRED（未通过规范门禁）"

    if ai_only:
        lines = [
            AI_MODEL_COMMENT_MARKER,
            f"### AI 模型质量基线自动门禁：**{badge}**",
            "",
            f"- 改动文件数：`{result['changed_count']}` | 纯文档豁免：`{'是' if ai_policy.get('is_pure_docs_only') else '否'}`",
        ]
        if ai_policy.get("declared_model"):
            safe_model = _sanitize_inline_code(str(ai_policy["declared_model"]))
            safe_eff = _sanitize_inline_code(str(ai_policy.get("declared_effort") or "未注明"), 40)
            lines.append(f"- 申报模型：`{safe_model}` | 推理强度：`{safe_eff}`")
        if errors:
            lines.extend(["", "#### 需要补齐的阻塞项（编辑本 PR 正文后会自动重检）"])
            for err in errors:
                lines.append(f"- [FAIL] {err}")
            if ai_policy.get("model_gate_failed"):
                lines.extend(_render_ai_baseline_guidance(policy_snap))
        if warnings:
            lines.extend(["", "#### 提醒与人工复核关注点（非阻塞）"])
            for w in warnings:
                lines.append(f"- [WARN] {w}")
        if ok and not warnings:
            lines.extend(["", "AI 辅助披露与 Big-3 核心质量基线检查已通过。"])
        return _cap_comment_length("\n".join(lines) + "\n")

    verify_level = result.get("verify_level") or "未勾选"
    lines = [
        COMMENT_MARKER,
        f"### PR 规范与模板自动门禁：**{badge}**",
        "",
        f"- 申报验证级别：`{verify_level}` | 改动文件数：`{result['changed_count']}`",
    ]
    if gates:
        lines.append(f"- 命中的专项门禁：{', '.join(f'`{g}`' for g in gates)}")

    if errors:
        lines.extend(["", "#### 需要补齐的阻塞项（修完后编辑本 PR 正文即可自动重检）"])
        for err in errors:
            lines.append(f"- [FAIL] {err}")
        if ai_policy.get("model_gate_failed"):
            lines.extend(_render_ai_baseline_guidance(policy_snap))
        lines.extend(
            [
                "",
                "> 请对照 [`.github/PULL_REQUEST_TEMPLATE.md`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/blob/main/.github/PULL_REQUEST_TEMPLATE.md) 与 "
                "[`CONTRIBUTING.md`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/blob/main/CONTRIBUTING.md) 补齐上述条目。编辑 PR 描述后本检查会在数秒内自动重跑，"
                "无需重新推送 commit。",
            ]
        )

    if warnings:
        lines.extend(["", "#### 提醒与人工复核关注点（非阻塞）"])
        for w in warnings:
            lines.append(f"- [WARN] {w}")

    if ok and not warnings:
        lines.extend(["", "所有模板必填项、AI 辅助披露与条件门禁检查均已通过。"])

    return _cap_comment_length("\n".join(lines) + "\n")


def _strip_internal_fields(result: Dict[str, Any]) -> Dict[str, Any]:
    return {k: v for k, v in result.items() if not k.startswith("_")}


def _unwrap_commits(raw_commits: Any) -> List[Dict[str, Any]]:
    if isinstance(raw_commits, list):
        return [c for c in raw_commits if isinstance(c, dict)]
    if isinstance(raw_commits, dict) and isinstance(raw_commits.get("nodes"), list):
        return [c for c in raw_commits["nodes"] if isinstance(c, dict)]
    return []


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="OPD2515 PR policy, template & AI model baseline checker")
    ap.add_argument("--meta", type=Path, help="JSON file with PR metadata {title, body, labels, draft, number}")
    ap.add_argument("--files", type=Path, help="JSON file with list of changed file paths or GitHub files objects")
    ap.add_argument("--commits", type=Path, default=None, help="JSON file with list of PR commits from GitHub API")
    ap.add_argument("--pr-json", type=Path, help="Combined JSON from `gh pr view --json number,title,body,files,labels,isDraft,commits`")
    ap.add_argument("--repo", type=Path, default=None, help="Optional repo root (trusted base branch) for path existence checks")
    ap.add_argument("--policy-file", type=Path, default=None, help="Path to ai_model_policy.json (default: <repo>/.github/ai_model_policy.json)")
    ap.add_argument("--today", default=None, help="Optional override UTC date YYYY-MM-DD (for deterministic tests)")
    ap.add_argument("--ai-model-only", action="store_true", help="Run only AI disclosure & Big-3 AA model baseline check (used by 7-fork reusable workflow)")
    ap.add_argument("--enforce-on-docs-only", action="store_true", help="Enforce Big-3 AI model baseline even on docs-only PRs")
    ap.add_argument("--json-out", type=Path, default=None, help="Write JSON result to file")
    ap.add_argument("--comment-out", type=Path, default=None, help="Write Markdown comment to file")
    ap.add_argument("--markdown", action="store_true", help="Print Markdown summary to stdout")
    args = ap.parse_args(argv)

    if args.today is not None and _parse_iso_date(args.today) is None:
        print(f"ERROR: invalid --today value {args.today!r}; expected valid ISO date YYYY-MM-DD.", file=sys.stderr)
        return 2

    title = ""
    body = ""
    labels: List[str] = []
    changed_files: List[str] = []
    commits: List[Dict[str, Any]] = []
    is_draft = False
    pr_number: Optional[int] = None

    if args.pr_json is not None:
        data = json.loads(args.pr_json.read_text(encoding="utf-8"))
        title = data.get("title") or ""
        body = data.get("body") or ""
        pr_number = data.get("number")
        is_draft = bool(data.get("isDraft") or data.get("draft"))
        raw_labels = data.get("labels") or []
        labels = [l["name"] if isinstance(l, dict) else str(l) for l in raw_labels]
        raw_files = data.get("files") or []
        changed_files = [
            (f.get("path") or f.get("filename") or "") if isinstance(f, dict) else str(f)
            for f in raw_files
        ]
        commits = _unwrap_commits(data.get("commits"))
    elif args.meta is not None:
        meta = json.loads(args.meta.read_text(encoding="utf-8"))
        title = meta.get("title") or ""
        body = meta.get("body") or ""
        pr_number = meta.get("number")
        is_draft = bool(meta.get("draft") or meta.get("isDraft"))
        raw_labels = meta.get("labels") or []
        labels = [l["name"] if isinstance(l, dict) else str(l) for l in raw_labels]
        if args.files is not None:
            raw_files = json.loads(args.files.read_text(encoding="utf-8"))
            changed_files = [
                (f.get("filename") or f.get("path") or "") if isinstance(f, dict) else str(f)
                for f in raw_files
            ]
    else:
        print("ERROR: provide either --pr-json or --meta", file=sys.stderr)
        return 2

    if args.commits is not None:
        commits = _unwrap_commits(json.loads(args.commits.read_text(encoding="utf-8")))

    changed_files = [f for f in changed_files if f]
    result = evaluate_pr_policy(
        title=title,
        body=body,
        changed_files=changed_files,
        labels=labels,
        repo_root=args.repo,
        is_draft=is_draft,
        commits=commits,
        policy_file=args.policy_file,
        ai_model_only=args.ai_model_only,
        enforce_on_docs_only=args.enforce_on_docs_only,
        today=args.today,
    )
    md = render_markdown(result, pr_number=pr_number)
    public_result = _strip_internal_fields(result)

    if args.json_out is not None:
        args.json_out.write_text(json.dumps(public_result, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    if args.comment_out is not None:
        args.comment_out.write_text(md, encoding="utf-8")

    if args.markdown:
        print(md, end="")
    else:
        print(json.dumps(public_result, indent=2, ensure_ascii=False))

    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
