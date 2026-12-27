#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Signing identity for the tools/tablet builds and scripts/package_companions.sh. Source this file and call
#
#   opd_codesign_identity <repo root>
#
# It sets SIGN_ID (the argument for codesign --sign), SIGN_DESC (what was chosen, for the log) and SIGN_KIND (which
# rule chose it), first match wins:
#   1. explicit   OPD_CODESIGN_ID when set ("-" is ad-hoc, otherwise a SHA-1 or identity name), used as given;
#   2. team       the Developer ID Application identity of the team opd-updater accepts (expectedTeamID in
#                 tools/tablet/OPDUpdater/OPDUpdaterCore.swift), so a keychain holding several teams' identities
#                 signs with this project's team;
#   3. other      the first Developer ID Application identity;
#   4. development  the first Apple Development identity;
#   5. ad-hoc     "-".
# A keychain identity is passed to codesign as its SHA-1: during a certificate renewal two valid identities of one
# team share a name, and codesign refuses an ambiguous name.

# The team opd-updater accepts, from `static let expectedTeamID = "..."` in OPDUpdaterCore.swift; empty, with a warning
# on stderr, when the file does not hold one.
opd_expected_team_id() {
  local core="$1/tools/tablet/OPDUpdater/OPDUpdaterCore.swift" team
  team="$(sed -nE 's/^[[:space:]]*([[:alpha:]]+[[:space:]]+)*static[[:space:]]+let[[:space:]]+expectedTeamID[[:space:]]*(:[[:space:]]*String[[:space:]]*)?=[[:space:]]*"([A-Z0-9]{10})".*/\3/p' \
    "$core" 2>/dev/null | head -n 1 || true)"
  if [[ -z "$team" ]]; then
    echo "WARNING: no 'static let expectedTeamID = \"<team>\"' in $core; not preferring a team's Developer ID" >&2
  fi
  printf '%s' "$team"
}

# First identity in `security find-identity` output (stdin) whose name starts with $1 and, when $2 is set, ends with
# " ($2)". Prints "<SHA-1><TAB><name>".
_opd_pick_identity() {
  awk -v prefix="$1" -v suffix="${2:+ ($2)}" '
    match($0, /^[[:space:]]*[0-9]+\) [0-9A-Fa-f]+ "/) {
      hash = $2
      name = substr($0, RLENGTH + 1)
      sub(/"[[:space:]]*$/, "", name)
      if (length(hash) != 40 || index(name, prefix) != 1) next
      if (suffix != "" && (length(name) < length(suffix) || substr(name, length(name) - length(suffix) + 1) != suffix)) next
      print hash "\t" name
      exit
    }'
}

opd_codesign_identity() {
  local repo_root="$1" team identities picked=""
  SIGN_ID="${OPD_CODESIGN_ID:-}"
  SIGN_DESC="explicit (OPD_CODESIGN_ID)"
  SIGN_KIND="explicit"
  if [[ -n "$SIGN_ID" ]]; then
    return 0
  fi
  team="$(opd_expected_team_id "$repo_root")"
  identities="$(security find-identity -v -p codesigning 2>/dev/null || true)"
  if [[ -n "$team" ]]; then
    picked="$(_opd_pick_identity "Developer ID Application: " "$team" <<<"$identities")"
    SIGN_KIND="team"
    SIGN_DESC="Developer ID Application of team $team (stable TCC identity)"
  fi
  if [[ -z "$picked" ]]; then
    picked="$(_opd_pick_identity "Developer ID Application: " "" <<<"$identities")"
    SIGN_KIND="other"
    SIGN_DESC="Developer ID Application (stable TCC identity)"
  fi
  if [[ -z "$picked" ]]; then
    picked="$(_opd_pick_identity "Apple Development: " "" <<<"$identities")"
    SIGN_KIND="development"
    SIGN_DESC="Apple Development (stable TCC identity)"
  fi
  if [[ -z "$picked" ]]; then
    SIGN_ID="-"
    SIGN_KIND="ad-hoc"
    SIGN_DESC="ad-hoc (fallback)"
    return 0
  fi
  SIGN_ID="${picked%%$'\t'*}"
  SIGN_DESC="${picked#*$'\t'}, $SIGN_DESC"
}
