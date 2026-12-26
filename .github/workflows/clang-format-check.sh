#!/usr/bin/env bash
#
# Adapted from https://github.com/jidicula/clang-format-action

###############################################################################
#                                check.sh                                     #
###############################################################################
# USAGE: ./clang-format-check.sh [<path>] [<fallback style>] [<exclude regex>] [<include regex>]
#
# Checks all C/C++/Protobuf/CUDA files (.h, .H, .hpp, .hh, .h++, .hxx and .c,
# .C, .cpp, .cc, .c++, .cxx, .ino, .pde, .proto, .cu) in the provided repository
# path (arg1) for conforming to clang-format. If any files are incorrectly
# formatted, the script lists them in failing-files.txt and exits with 1.
#
# Define your own formatting rules in a .clang-format file at your repository
# root. Otherwise, the provided style guide (arg2) is used as a fallback.

set -uo pipefail

CHECK_PATH="${1:-.}"
FALLBACK_STYLE="${2:-llvm}"
EXCLUDE_REGEX="${3:-}"
INCLUDE_REGEX="${4:-}"

# Set the regex to an empty string regex if nothing was provided
if [[ -z $EXCLUDE_REGEX ]]; then
  EXCLUDE_REGEX="^$"
fi

# Set the filetype regex if nothing was provided.
if [[ -z $INCLUDE_REGEX ]]; then
  INCLUDE_REGEX='^.*\.((((c|C)(c|pp|xx|\+\+)?$)|((h|H)h?(pp|xx|\+\+)?$))|(ino|pde|proto|cu))$'
fi

WORKSPACE="${GITHUB_WORKSPACE:-$PWD}"
cd "$WORKSPACE" || exit 2

if [[ ! -d $CHECK_PATH ]]; then
  echo "Not a directory in the workspace, fallback to all files." >&2
  CHECK_PATH="."
fi

rm -f failing-files.txt

# Enumerate tracked files when inside a git worktree so local build directories
# and generated untracked protocol headers are never mistakenly scanned.
if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  src_files=$(git ls-files -- "$CHECK_PATH" | sed 's|^|./|' | grep -E "$INCLUDE_REGEX" || true)
else
  src_files=$(find "$CHECK_PATH" -name .git -prune -o -regextype posix-egrep -regex "$INCLUDE_REGEX" -print)
fi

filtered_files=()
while IFS= read -r file; do
  [[ -z $file ]] && continue
  if ! [[ ${file} =~ $EXCLUDE_REGEX ]] && [[ -f ${file} ]]; then
    filtered_files+=("$file")
  fi
done <<<"$src_files"

if [[ ${#filtered_files[@]} -eq 0 ]]; then
  exit 0
fi

tmpdir=$(mktemp -d)
trap 'rm -rf "$tmpdir"' EXIT

check_one() {
  local filepath="$1"
  local fallback="$2"
  local outdir="$3"
  local output
  output="$(clang-format \
    --dry-run \
    --Werror \
    --style=file \
    --fallback-style="$fallback" \
    "$filepath" 2>&1)"
  local status=$?
  if [[ $status -ne 0 ]]; then
    local hash
    hash="$(printf '%s' "$filepath" | cksum | awk '{print $1}')"
    printf '* `%s`\n' "$filepath" >"${outdir}/${hash}.fail"
    {
      echo "Failed on file: $filepath"
      echo "$output"
    } >&2
    return 1
  fi
  return 0
}

export -f check_one

jobs="$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
exit_code=0
printf '%s\0' "${filtered_files[@]}" | xargs -0 -r -P "$jobs" -I{} bash -c 'check_one "$1" "$2" "$3"' _ {} "$FALLBACK_STYLE" "$tmpdir" || exit_code=1

shopt -s nullglob
fail_markers=("$tmpdir"/*.fail)
if [[ ${#fail_markers[@]} -gt 0 ]]; then
  cat "${fail_markers[@]}" | LC_ALL=C sort >failing-files.txt
  exit_code=1
fi

exit "$exit_code"
