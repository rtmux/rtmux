#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# The one definition of the C style: which files it covers, which clang-format
# applies it, and its two passes, commentflow first (comment reflow, which
# clang-format never does), then clang-format (layout). 'make indent', 'make
# check-indent' and the pre-commit hook all run this, so they cannot disagree.
#
#   indent.sh files            every file in scope, one per line
#   indent.sh filter           NUL-separated paths on stdin, those in scope out
#   indent.sh deps             exit 3 with how to install a missing tool
#   indent.sh fix [FILE...]    rewrite in place (default: every file in scope)
#   indent.sh check [FILE...]  name each file either pass would change
#
# Exit status of check: 0 clean, 1 drift, 2 a tool could not read a file, 3 a
# tool is missing. $CLANG_FORMAT names the clang-format to use.

set -uo pipefail
export LC_ALL=C

DIRS="include kernel lib servers tools userland"

in_scope()
{
    case "$1" in
        tools/kconfig/* | */build/*) return 1 ;;
    esac
    case "$1" in
        include/* | kernel/* | lib/* | servers/* | tools/* | userland/*) ;;
        *) return 1 ;;
    esac
    case "$1" in
        *.c | *.h | *.cc | *.cpp | *.cxx | *.hh | *.hpp | *.hxx) return 0 ;;
    esac
    return 1
}

filter()
{
    local f
    while IFS= read -r -d '' f; do
        if in_scope "$f"; then
            printf '%s\0' "$f"
        fi
    done
}

# clang-format 20 exactly: another major formats a few lines differently. An
# explicit $CLANG_FORMAT is the only candidate, so a wrong one is refused.
find_clang_format()
{
    local t
    if [ -n "${CLANG_FORMAT:-}" ]; then
        set -- "$CLANG_FORMAT"
    else
        set -- clang-format-20 clang-format
    fi
    for t; do
        command -v "$t" > /dev/null 2>&1 || continue
        if grep -Eq 'clang-format version 20([.]|$)' <<< "$("$t" --version 2> /dev/null)"; then
            echo "$t"
            return 0
        fi
    done
    return 1
}

deps()
{
    local missing=0
    if ! cf=$(find_clang_format); then
        echo "indent: clang-format 20 not found (CLANG_FORMAT=${CLANG_FORMAT:-})" >&2
        echo "  Debian/Ubuntu: apt install clang-format-20" >&2
        echo "  macOS:         brew install llvm@20, then set CLANG_FORMAT to its" >&2
        echo "                 bin/clang-format (keg-only, see brew --prefix llvm@20)" >&2
        echo "  pipx:          pipx install clang-format==20.1.8" >&2
        missing=1
    fi
    if ! command -v commentflow > /dev/null 2>&1; then
        echo "indent: commentflow not found; install it from https://github.com/sysprog21/commentflow" >&2
        missing=1
    fi
    [ "$missing" -eq 0 ] || exit 3
}

cmd=${1:-}
[ $# -eq 0 ] || shift

# The file list, NUL-separated: the arguments as given, or every file in scope.
list()
{
    if [ $# -gt 0 ]; then
        printf '%s\0' "$@"
    else
        # Pruned as well as filtered: the kconfig clone and build trees are big.
        # shellcheck disable=SC2086
        find $DIRS \( -path tools/kconfig -o -path '*/build' \) -prune -o -type f -print0 | filter
    fi
}

case "$cmd" in
    files)
        list | tr '\0' '\n'
        ;;
    filter)
        filter
        ;;
    deps)
        deps
        ;;
    fix)
        deps
        for _ in 1 2; do
            list "$@" | xargs -0 -P 8 -n 64 commentflow || exit 2
            list "$@" | xargs -0 -P 8 -n 64 "$cf" -i || exit 2
        done
        ;;
    check)
        deps
        out=$(mktemp) || exit 2
        trap 'rm -f "$out"' EXIT
        status=0
        # commentflow --dry-run names each file it would change.
        if ! list "$@" | xargs -0 -P 8 -n 64 commentflow --dry-run > "$out"; then
            echo "indent: commentflow failed" >&2
            status=2
        fi
        drift=$(sed -n 's/^\(.*\): .* would change .*/\1: commentflow drift/p' "$out")

        # clang-format --Werror reports drift as "file:line:col: error: code
        # should be clang-formatted"; any other failure is the tool's.
        cfrc=0
        list "$@" | xargs -0 -P 8 -n 64 "$cf" --dry-run --Werror 2> "$out" > /dev/null || cfrc=$?
        fmt=$(sed -n 's/^\(.*\):[0-9]*:[0-9]*: error: code should be clang-formatted.*/\1: clang-format drift/p' "$out")

        # Any other error, or a failure with no drift at all (a crash prints no
        # "error:"), is the tool's, even in a batch that also drifted.
        if grep -q 'error:' <<< "$(grep -v 'code should be clang-formatted' "$out")" \
            || {
                [ "$cfrc" -ne 0 ] && [ -z "$fmt" ]
            }; then
            echo "indent: clang-format failed (status $cfrc)" >&2
            grep -v 'code should be clang-formatted' "$out" >&2
            status=2
        fi
        drift=$(printf '%s\n%s\n' "$drift" "$fmt" | sed '/^$/d' | sort -u)
        [ -z "$drift" ] || printf '%s\n' "$drift"
        # A tool failure outranks drift: the drift list may be incomplete.
        [ "$status" -ne 0 ] || [ -z "$drift" ] || status=1
        exit "$status"
        ;;
    *)
        grep '^#   indent.sh' "$0" | cut -c3- >&2
        exit 2
        ;;
esac
