#!/usr/bin/env bash
# Resolve VoidShell's canonical SemVer from Git v* tags (MinVer-style).
#
# - Release tag ref (GITHUB_REF=refs/tags/v*) or HEAD on a v* tag:
#     v1.2.0      -> 1.2.0
#     v1.2.0-rc.1 -> 1.2.0-rc.1
# - Untagged commits past the latest reachable v* tag:
#     v1.2.0 + 3 commits      -> 1.2.1-alpha.0.3
#     v1.2.0-rc.1 + 2 commits -> 1.2.0-rc.1.2
# - No Git history or no reachable v* tag:
#     0.0.0-dev
#
# Optional flags (primarily for tests):
#   --ref <git-ref>          Override GITHUB_REF
#   --describe <desc-string> Override `git describe --tags --long --match 'v[0-9]*'`
set -euo pipefail

REF="${GITHUB_REF:-}"
DESCRIBE=""
DESCRIBE_SET=0

while (( $# > 0 )); do
  case "$1" in
    --ref)
      if (( $# < 2 )); then
        echo "resolve-version.sh: --ref requires an argument" >&2
        exit 2
      fi
      REF="$2"
      shift 2
      ;;
    --describe)
      if (( $# < 2 )); then
        echo "resolve-version.sh: --describe requires an argument" >&2
        exit 2
      fi
      DESCRIBE="$2"
      DESCRIBE_SET=1
      shift 2
      ;;
    *)
      echo "resolve-version.sh: unknown argument '$1'" >&2
      exit 2
      ;;
  esac
done

PRERELEASE_ID='(0|[1-9][0-9]*|[0-9]*[A-Za-z-][0-9A-Za-z-]*)'
SEMVER_RE="^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-${PRERELEASE_ID}(\.${PRERELEASE_ID})*)?$"

is_valid_semver() {
  local value="$1"
  (( ${#value} <= 97 )) && [[ "${value}" =~ ${SEMVER_RE} ]]
}

# 1. Explicit GitHub release tag ref takes precedence and must be valid SemVer 2.0.
if [[ "${REF}" == refs/tags/v* ]]; then
  TAG="${REF#refs/tags/}"
  SEMVER="${TAG#v}"
  if ! is_valid_semver "${SEMVER}"; then
    echo "Tag '${TAG}' is not a valid release SemVer tag (vMAJOR.MINOR.PATCH[-prerelease], at most 97 characters after 'v')." >&2
    exit 1
  fi
  echo "${SEMVER}"
  exit 0
fi

# 2. Otherwise derive from the nearest reachable v[0-9]* tag.
if (( DESCRIBE_SET == 0 )); then
  DESCRIBE="$(git describe --tags --long --match 'v[0-9]*' 2>/dev/null || true)"
fi

if [[ -z "${DESCRIBE}" ]]; then
  echo "0.0.0-dev"
  exit 0
fi

# `git describe --long` always ends with `-<height>-g<sha>`.
if [[ "${DESCRIBE}" != *-*-g* ]]; then
  echo "0.0.0-dev"
  exit 0
fi

WITHOUT_SHA="${DESCRIBE%-g*}"
HEIGHT="${WITHOUT_SHA##*-}"
TAG="${WITHOUT_SHA%-*}"
BASE="${TAG#v}"

if ! [[ "${HEIGHT}" =~ ^(0|[1-9][0-9]*)$ ]] || ! is_valid_semver "${BASE}"; then
  echo "0.0.0-dev"
  exit 0
fi

if [[ "${HEIGHT}" == "0" ]]; then
  echo "${BASE}"
  exit 0
fi

if [[ "${BASE}" == *-* ]]; then
  # Prerelease ancestor (e.g. 1.2.0-rc.1 + 2 -> 1.2.0-rc.1.2).
  CANDIDATE="${BASE}.${HEIGHT}"
else
  # Release ancestor (e.g. 1.2.0 + 3 -> 1.2.1-alpha.0.3), matching MinVer.
  IFS='.' read -r MAJOR MINOR PATCH <<< "${BASE}"
  CANDIDATE="${MAJOR}.${MINOR}.$((PATCH + 1))-alpha.0.${HEIGHT}"
fi

if is_valid_semver "${CANDIDATE}"; then
  echo "${CANDIDATE}"
else
  echo "0.0.0-dev"
fi
