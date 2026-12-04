#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Exercise the Git hooks: commit-msg against messages that must pass and must
# fail, then pre-commit and pre-push through installed links in a scratch
# repository, as Git runs them. A false rejection teaches --no-verify; a false
# pass is a check that is not there.

set -uo pipefail

here=$(cd -P "$(dirname "$0")" && pwd)

# Run from a hook, GIT_DIR and friends would aim the scratch repository's
# commits at the real one.
# shellcheck disable=SC2046
unset $(git rev-parse --local-env-vars 2> /dev/null)
checks=0
failures=0

bad()
{
    printf 'FAIL: %s\n' "$*" >&2
    failures=$((failures + 1))
}

# msg <0|1> <name> <message> [diagnostic substring]
msg()
{
    checks=$((checks + 1))
    local out got=0
    out=$(printf '%s' "$3" | "$here/commit-msg.hook" - 2>&1) || got=1
    if [ "$got" != "$1" ]; then
        bad "message '$2': exit $got, wanted $1: $out"
    elif [ -n "${4:-}" ] && [ "${out#*"$4"}" = "$out" ]; then
        bad "message '$2' rejected for the wrong reason: $out"
    fi
}

msg 0 'subject only' 'Add a syscall'
msg 0 'subject and body' $'Add a syscall\n\nExplain the problem.\n'
msg 0 'exactly 50' 'Reject a syscall that outlives its own page tables'
msg 0 'module prefix not counted' 'scripts: Reject a syscall that outlives its own pages'
msg 0 'docs prefix is a module' 'docs: Describe the soak census'
msg 0 'one parenthesized group' 'Route main() error paths through one label'
msg 0 'unlisted verb' 'Embed the boot manifest hash'
msg 0 'ordinary Merge subject' 'Merge the free lists into one'
msg 0 'git merge' "Merge branch 'feature-with-a-very-long-name-past-fifty-chars'"
msg 0 'fixup' 'fixup! whatever was here'
msg 0 'git reapply' 'Reapply "Reject a syscall that outlives its own page tables"'
msg 0 'URL word past 72' $'Add a link\n\nSee https://example.com/a/very/long/path/that/goes/on/and/on/and/on/forever\n'
msg 0 'indented log line' $'Add a log\n\n    [    0.123456] a console line far past seventy-two columns, quoted as is\n'
msg 0 'human co-author' $'Add a test\n\nCo-authored-by: A Person <a@example.com>\n'
msg 0 'a person named Claude' $'Add a test\n\nCo-authored-by: Claude Shannon <claude@example.com>\n'
msg 1 'leading digit' '64-bit atomics for the scheduler' 'capital letter'
msg 1 'bot co-author' $'Add a test\n\nCo-authored-by: dependabot[bot] <support@github.com>\n' 'machine attribution'

msg 1 'empty' '' 'descriptive subject'
msg 1 'single word' 'Fix' 'more than one word'
msg 1 '51 characters' 'Reject a syscall that outlives its own page tables!' 'exceeds 50'
msg 1 'lower case' 'add a syscall' 'capital letter'
msg 1 'lower case after prefix' 'scripts: add a syscall' 'capital letter'
msg 1 'period' 'Add a syscall.' 'period'
msg 1 'past tense' 'Fixed the boot' 'imperative'
msg 1 'third person' 'Fixes the boot' 'imperative'
msg 1 'conventional scope' 'feat(sched): Add a class' 'conventional-commit'
msg 1 'conventional type' 'fix: Repair the boot' 'conventional-commit'
# shellcheck disable=SC2016
msg 1 'backticks' 'Add `foo` to the boot' 'backticks'
msg 1 'parentheses' 'Add (a) and (b) to it' 'parentheses'
msg 1 'em dash' $'Add a syscall\n\nIt works \xe2\x80\x94 mostly.\n' 'printable ASCII'
msg 1 'tab' $'Add a syscall\n\nIt\tworks.\n' 'printable ASCII'
msg 1 'run together' $'Add a syscall\nwith a body' 'blank line'
msg 1 'wide body' $'Add a syscall\n\n'"$(printf 'word %.0s' {1..16})"$'\n' '72 characters'
msg 1 'how section' $'Add a syscall\n\nHow:\nIt calls foo.\n' 'what and why'
msg 1 'assistant co-author' $'Add a test\n\nCo-authored-by: Claude <noreply@anthropic.com>\n' 'machine attribution'
# A stored message is not an editor template: its '#' lines are content.
msg 1 'stored comment line' $'Add a test\n\n# Generated with Claude Code\n' 'machine attribution'
# A generated subject skips the subject rules only.
msg 1 'fixup with attribution' $'fixup! x\n\nCo-authored-by: Claude <noreply@anthropic.com>\n' 'machine attribution'

# The editor's copy, as Git hands it to the hook: comments and the diff of git
# commit -v below the scissors line are not the message.
checks=$((checks + 1))

# Canonical: on macOS the temporary directory sits behind the /var symlink,
# which would make a path comparison fail for the wrong reason.
tmp=$(cd -P "$(mktemp -d)" && pwd) || exit 1
trap 'rm -rf "$tmp"' EXIT
printf 'Add a test\n\n# a comment\n# ------------------------ >8 ------------------------\n%s\n' \
    "$(printf 'x%.0s' {1..100})" > "$tmp/MSG"
"$here/commit-msg.hook" "$tmp/MSG" 2> /dev/null || bad "editor template rejected"

# indent.sh filter succeeds whatever the last path is: find's order differs
# between file systems, and under pipefail a failing filter reads as a tool
# failure of the whole check.
checks=$((checks + 1))
printf 'kernel/a.c\0README\0' | "$here/indent.sh" filter > /dev/null \
    || bad "indent.sh filter fails when the last path is out of scope"

# 'all' must see HOOK_STAMP: a variable defined after the rule reads as empty.
checks=$((checks + 1))
grep -q '^all:.*hooks-installed' <<< "$(make -C "$here/.." -s -p -n -q all 2> /dev/null)" \
    || bad "'all' does not depend on the hook stamp"

# pre-commit and pre-push, through installed links in a scratch repository.
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@example.com GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@example.com
nohook()
{
    git -c core.hooksPath=/dev/null "$@"
}
if ! (
    set -e
    git init -q --bare "$tmp/origin.git"
    git init -q -b main "$tmp/repo"
    cd "$tmp/repo"
    mkdir -p scripts kernel
    cp "$here/../.clang-format" .
    cp "$here"/{commit-msg,pre-commit,pre-push}.hook "$here"/{install-git-hooks,indent.sh} scripts/
    printf 'check-quick:\n\t@true\n' > Makefile
    printf 'int x;\n' > kernel/a.c
    git add -A
    nohook commit -q -m 'Start the test tree'
    scripts/install-git-hooks --quiet > /dev/null
    git remote add origin ../origin.git
); then
    bad "cannot set up the scratch repository"
    exit 1
fi
cd "$tmp/repo" || exit 1
base=$(git rev-parse HEAD)

# expect <0|1> <name> <command...>; every case starts from the base commit.
expect()
{
    checks=$((checks + 1))
    local want=$1 name=$2 got=0
    shift 2
    "$@" > "$tmp/out" 2>&1 || got=$?
    [ "$got" = "$want" ] || bad "$name: exit $got, wanted $want: $(head -n 5 "$tmp/out")"
    git reset -q --hard "$base"
}

# commit <path> <content> [message]: stage one file and commit through the
# hooks.
commit()
{
    mkdir -p "$(dirname "$1")" && printf "$2" > "$1" && git add "$1" && git commit -q -m "${3:-Add a file}"
}

expect 0 'docs-only commit' commit README 'hi\n'
expect 1 'trailing whitespace' commit notes 'a \n'
expect 1 'conflict marker' commit notes '<<<<<<< HEAD\nx\n'
expect 1 'shell syntax' commit scripts/x.sh 'if then\n'
expect 1 'non-ASCII name' commit $'caf\xc3\xa9' 'x\n'
expect 1 'bad message' commit notes 'x\n' 'added stuff.'
# Script-only commits need no .clang-format.
expect 0 'script without .clang-format' sh -c 'git rm -q .clang-format && printf "echo hi\n" > scripts/y.sh && git add scripts/y.sh && git commit -q -m "Add a script"'
if scripts/indent.sh deps 2> /dev/null; then
    expect 1 'clang-format drift' commit kernel/a.c 'int x;\nint  y;\n'
    expect 1 'commentflow drift' commit kernel/a.c 'int x;\n/* wrapped\n * short */\nint y;\n'
    # The index is judged, not the working tree.
    expect 1 'fixed only in the worktree' sh -c 'printf "int  y;\n" >> kernel/a.c && git add kernel/a.c && git show HEAD:kernel/a.c > kernel/a.c && git commit -q -m "Add y"'
    expect 0 'clean C' commit kernel/a.c 'int x;\nint y;\n'
    expect 0 'outside the indent scope' commit tests/t.c 'int  y;\n'
else
    echo "note: clang-format 20 or commentflow missing; formatting cases skipped" >&2
fi

# pre-push. A freshly added fork has no tracking refs; what origin already
# published is not this push's problem.
nohook commit -q --allow-empty -m 'old history, lower case'
nohook push -q origin main 2> /dev/null
nohook fetch -q origin
git init -q --bare "$tmp/fork.git"
git remote add fork "$tmp/fork.git"
nohook commit -q --allow-empty -m 'Add a clean commit'
base=$(git rev-parse HEAD)
expect 0 'push to a fork with no tracking refs' git push -q fork main:topic
expect 1 'push of a bad message' sh -c 'git -c core.hooksPath=/dev/null commit -q --allow-empty -m "added a bad one" && git push -q origin HEAD:topic2'
expect 1 'push over an unfetched remote tip' sh -c \
    'printf "refs/heads/main %s refs/heads/main %s\n" "$(git rev-parse HEAD)" 1111111111111111111111111111111111111111 | scripts/pre-push.hook origin'

expect 0 'uninstall' sh -c 'scripts/install-git-hooks --uninstall --quiet && ! test -e "$(git rev-parse --git-path hooks)/pre-commit"'

# The install 'make' runs respects the uninstall and a shared core.hooksPath.
# The build's recipe is exactly 'install-git-hooks --quiet' (see HOOK_STAMP).
expect 0 'uninstall survives the build install' sh -c 'scripts/install-git-hooks --quiet && ! test -e "$(git rev-parse --git-path hooks)/pre-commit"'
# shellcheck disable=SC2016
expect 0 'shared hooksPath left alone' sh -c 'git config --unset rtmux.autoHooks; git config core.hooksPath "$1" && scripts/install-git-hooks --quiet > /dev/null && git config --unset core.hooksPath && ! test -e "$1/pre-commit"' _ "$tmp/shared"
# A core.hooksPath that is the worktree itself is still this repository's.
expect 0 'hooksPath equal to the worktree' sh -c 'git config core.hooksPath . && scripts/install-git-hooks --quiet > /dev/null; git config --unset core.hooksPath; test -L pre-commit && rm -f pre-commit commit-msg pre-push'
# A relative core.hooksPath that climbs out of the repository is outside too.
# shellcheck disable=SC2016
expect 0 'hooksPath escaping by ..' sh -c 'mkdir -p "$1/escape/hooks" && git config core.hooksPath ../escape/hooks && scripts/install-git-hooks --quiet > /dev/null; git config --unset core.hooksPath; ! test -e "$1/escape/hooks/pre-commit"' _ "$tmp"

if [ "$failures" -ne 0 ]; then
    echo "test-git-hooks: $failures of $checks checks failed" >&2
    exit 1
fi
echo "test-git-hooks: ok ($checks checks)"
