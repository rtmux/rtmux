# SPDX-License-Identifier: Apache-2.0
#
# Log signatures that end a guest run as a failure, shared by the QEMU and the
# FU740 harnesses (POSIX sh, sourced). scripts/check-crash-signatures.sh checks
# them. It also holds case_progress_report, which reads the START and TIME
# lines syscall_testing prints around each top-level suite.
#
# Each signature is text only a crash or a fatal setup error prints, never
# errno text: a test may print any strerror() string (syscall_testing prints
# them all), and a run must not end on one.
#   RTMUX_CRASH_RE  the kernel's crash dump (every trap and crash() report is
#                   inside it) and its FATAL lines, roottask's RT:CRASH, and an
#                   LKL kernel's panic.
#   RTMUX_FATAL_RE  the part of RTMUX_CRASH_RE printed outside a crash dump
#                   (for a mode that crashes on purpose and checks its dump).
#   RTMUX_USR_RE    init's rescue banner when /usr cannot be mounted.
#   RTMUX_SYMBOL_RE the dynamic loader's unresolved symbol.
#   RTMUX_SETUP_RE  both of the above.
#   RTMUX_BAD_RE    RTMUX_CRASH_RE and RTMUX_SETUP_RE.

RTMUX_FATAL_RE='FATAL[: ]|Kernel panic|panic:|FREED-ACTIVE|__kernel_restore bad ptr'
RTMUX_CRASH_RE="=== CRASH DUMP ===|RT:CRASH|lkl-host: panic|$RTMUX_FATAL_RE"
RTMUX_USR_RE='/usr unavailable'
RTMUX_SYMBOL_RE='Undefined symbol'
RTMUX_SETUP_RE="$RTMUX_USR_RE|$RTMUX_SYMBOL_RE"
RTMUX_BAD_RE="$RTMUX_CRASH_RE|$RTMUX_SETUP_RE"

# crash_signature_report LOG RE: print the first and the last lines of LOG
# that match RE, with their line numbers, so a run ended on a signature says
# which line it was. Fails, printing nothing, when no line matches.
crash_signature_report()
{
    crash_sig_lines="$(grep -anE -- "$2" "$1")" || return 1
    crash_sig_first="${crash_sig_lines%%
*}"
    echo "  first signature, log line ${crash_sig_first%%:*}: ${crash_sig_first#*:}"
    printf '%s\n' "$crash_sig_lines" | tail -n 20 | sed 's/^/    /'
}

# case_progress_report LOG SECONDS: for a run that timed out, print the last
# "START name" line of LOG (the suite the guest was in), the last
# "TIME name N ms" line (the last suite that ended), and the elapsed SECONDS,
# each with its log line number (a mode that prints neither gets the elapsed
# time alone). A START that a later TIME already closed is not printed: the
# run stopped between suites, not inside one. The log's tail may hold only the
# last lines the guest flushed, so this names the suite that never finished.
# A suite that runs sub-cases (the exec cases of the vfs suite) flushes
# "START exec-case NAME" and "TIME exec-case NAME N ms" around each; those are
# tracked apart from the suite lines and printed after them, so a hang inside
# the suite names the case as well. A case that says how far it got with
# "MARK exec-case NAME TEXT" lines gets the last of them printed, when it is
# the open case's.
case_progress_report()
{
    awk -v secs="$2" '
        { sub(/\r$/, "") }
        /^START [^ ]+$/ { start = $2; sline = NR }
        /^TIME [^ ]+ [0-9]+ ms$/ { time = $2 " " $3 " ms"; tline = NR }
        /^START exec-case [^ ]+$/ { cstart = $2 " " $3; cname = $3; csline = NR }
        /^TIME exec-case [^ ]+ [0-9]+ ms$/ { ctime = $2 " " $3 " " $4 " ms"; ctline = NR }
        /^MARK exec-case [^ ]+ / { mark = substr($0, 6); mname = $3; mline = NR }
        END {
            if (sline > tline)
                printf "  last START  %s (log line %d)\n", start, sline
            if (csline > ctline)
                printf "  last START  %s (log line %d)\n", cstart, csline
            if (csline > ctline && mline > csline && mname == cname)
                printf "  last MARK   %s (log line %d)\n", mark, mline
            if (tline)
                printf "  last TIME   %s (log line %d)\n", time, tline
            if (ctline)
                printf "  last TIME   %s (log line %d)\n", ctime, ctline
            printf "  elapsed     %ss\n", secs
        }' "$1"
}
