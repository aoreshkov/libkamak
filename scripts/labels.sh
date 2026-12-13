#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Creates or updates the issue labels that CONTRIBUTING.md#issue-triage describes: the triage labels
# of the MCP SDK tiering policy (SEP-1730), with its descriptions, plus `breaking`. Labels not
# listed here are left alone.
#
# Usage: scripts/labels.sh [--dry-run] [OWNER/REPO]
# Needs the GitHub CLI (gh), logged in with permission to manage labels. The repository defaults to
# the one gh resolves from the current directory.
set -euo pipefail

dry_run=0
if [ "${1-}" = "--dry-run" ]; then
    dry_run=1
    shift
fi
repo_args=()
if [ $# -gt 1 ]; then
    echo "usage: scripts/labels.sh [--dry-run] [OWNER/REPO]" >&2
    exit 2
fi
if [ $# -eq 1 ]; then
    repo_args=(--repo "$1")
fi

# name|colour|description
labels=(
    "bug|d73a4a|Something isn't working"
    "enhancement|a2eeef|Request for new feature"
    "question|d876e3|Further information requested"
    "needs confirmation|fbca04|Unclear if still relevant"
    "needs repro|fbca04|Insufficient information to reproduce"
    "ready for work|0e8a16|Has enough information to start"
    "good first issue|7057ff|Good for newcomers"
    "help wanted|008672|Contributions welcome from those familiar with codebase"
    "P0|b60205|Critical: core functionality failures or high-severity security"
    "P1|d93f0b|Significant bug affecting many users"
    "P2|fbca04|Moderate issues, valuable feature requests"
    "P3|c5def5|Nice to haves, rare edge cases"
    "breaking|e11d21|Breaks the API or ABI (see VERSIONING.md)"
)

for entry in "${labels[@]}"; do
    IFS='|' read -r name colour description <<<"${entry}"
    if [ "${dry_run}" -eq 1 ]; then
        printf '%-20s #%s  %s\n' "${name}" "${colour}" "${description}"
    else
        gh label create "${name}" --color "${colour}" --description "${description}" --force \
            ${repo_args[@]+"${repo_args[@]}"}
    fi
done
