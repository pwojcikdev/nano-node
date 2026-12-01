#!/usr/bin/env bash
# Runs the checks listed in checks.txt with TLC and compares every outcome with the expected one.
#
#   ./check.sh                           every check
#   ./check.sh fork                      the checks whose id contains "fork"
#   ./check.sh -t fork-split             also print the trace TLC found
#   CHECKS=checks-slow.txt ./check.sh    the checks that take longer
#   REMOTE=piotrus-linux ./check.sh      the same in Docker on another machine, see below
#
# Environment:
#   CHECKS      list of checks to run (default: checks.txt)
#   JAVA        java binary (default: java)
#   TLA2TOOLS   tla2tools.jar (default: .tlc/tla2tools.jar, fetched when missing)
#   WORKERS     TLC worker threads (default: auto)
#   HEAP        JVM heap size, for example 8g (default: the JVM's own, 64g with REMOTE)
#   LIMIT       seconds after which a check is stopped and reported as "timeout" (default: none)
#   CHECKPOINT  minutes between TLC checkpoints (default: TLC's 30)
#   RESUME      1 to skip the checks an interrupted run finished and continue the one it was in from its checkpoint
#
# REMOTE names a Docker context; common.sh says how such a run works. With CHECKPOINT set it outlives this shell:
#   REMOTE=piotrus-linux ./check.sh --fetch <run>
#   REMOTE_MEMORY  memory limit of the container (default: 128g)
#   REMOTE_CPUS    CPUs the container may use, for example 8-63 (default: all, at a low share)

set -u

dir=$(cd "$(dirname "$0")" && pwd)
. "$dir/common.sh"

if [ -n "${REMOTE:-}" ]; then
    remote_env=(LIMIT RESUME=1)
    remote_run check.sh CHECKS checks.txt "$@"
fi

show_trace=0
if [ "${1:-}" = "-t" ]; then
    show_trace=1
    shift
fi
filter=${1:-}

case ${CHECKS:-checks.txt} in
    /*) checks=${CHECKS} ;;
    *) checks=$dir/${CHECKS:-checks.txt} ;;
esac

# The verdict line of every check this run finished, by id, for a run that resumes
resume_file=$work/resume.txt
[ "${RESUME:-0}" = 1 ] || rm -f "$resume_file"

failures=0
ran=0

while IFS='|' read -r id module check expected overrides; do
    id=$(trim "$id")
    case $id in ''|'#'*) continue ;; esac
    case $id in *"$filter"*) ;; *) continue ;; esac

    module=$(trim "$module")
    check=$(trim "$check")
    expected=$(trim "$expected")
    overrides=$(trim "$overrides")

    finished=$(awk -F '\t' -v id="$id" '$1 == id { print $2 }' "$resume_file" 2> /dev/null)
    if [ -n "$finished" ]; then
        echo "$finished"
        ran=$((ran + 1))
        case $finished in ok*) ;; *) failures=$((failures + 1)) ;; esac
        continue
    fi

    config=$work/$id.cfg
    log=$work/$id.log
    if ! make_config "$module" "$check" "$overrides" "$config"; then
        failures=$((failures + 1))
        continue
    fi

    # A resumed check continues from the checkpoint TLC left, everything else starts over
    recover=
    if [ "${RESUME:-0}" = 1 ]; then
        for candidate in "$work/states/$id"/*/; do
            [ -f "$candidate/queue.chkpt" ] && recover=${candidate%/}
        done
    fi
    # A checkpoint is only valid with the fingerprint function and seed it was taken with
    tlc_options=(-fp 0 -seed 0)
    [ -n "${CHECKPOINT:-}" ] && tlc_options+=(-checkpoint "$CHECKPOINT")
    if [ -n "$recover" ]; then
        tlc_options+=(-recover "$recover")
        echo "--- resumed from $recover" >> "$log"
    else
        rm -rf "$work/states/$id"
        : > "$log"
    fi

    started=$(date +%s)
    # With a limit, perl turns into the JVM so that the alarm stops TLC itself
    (cd "$dir" && ${LIMIT:+perl -e 'alarm shift; exec @ARGV' "$LIMIT"} \
        "$java" -XX:+UseParallelGC ${HEAP:+-Xmx$HEAP} "-Djava.io.tmpdir=$work/tmp" -cp "$jar" tlc2.TLC \
        -workers "$workers" -deadlock -difftrace -noGenerateSpecTE "${tlc_options[@]}" \
        -metadir "$work/states/$id" -config "$config" "$module.tla") >> "$log" 2>&1
    status=$?
    elapsed=$(($(date +%s) - started))
    rm -rf "$work/states/$id"

    # A violated invariant is named, so a probe never passes because something else broke first
    violated=$(sed -n 's/^Error: Invariant \(.*\) is violated.*/\1/p' "$log" | head -1)
    if [ -n "$violated" ]; then
        outcome="violated"
        set -- $check
        if [ "$1" != invariant ] || [ "$2" != "$violated" ]; then
            outcome="violated $violated"
        fi
    elif grep -Eq "^Error: (Temporal propert(y|ies) .*violated|Action property .* is violated)" "$log"; then
        outcome="violated"
    elif grep -q "No error has been found" "$log"; then
        outcome="holds"
    elif [ "$status" = 142 ]; then
        outcome="timeout"
    else
        outcome="error"
    fi

    states=$(sed -n 's/^\([0-9,]*\) states generated, \([0-9,]*\) distinct states found.*/\2/p' "$log" | tail -1)
    ran=$((ran + 1))
    if [ "$outcome" = "$expected" ]; then
        verdict=ok
    else
        verdict=MISMATCH
        failures=$((failures + 1))
    fi
    line=$(printf '%-8s %-28s %-36s %-10s %8ss %14s states' "$verdict" "$id" "$check" "$outcome" "$elapsed" "${states:-?}")
    echo "$line"
    printf '%s\t%s\n' "$id" "$line" >> "$resume_file"

    if [ "$outcome" = error ]; then
        grep -v "^Parsing\|^Semantic\|^Linting" "$log" | tail -15
    elif [ "$show_trace" = 1 ] && [ "$outcome" != holds ]; then
        sed -n '/^Error: /,/^[0-9,]* states generated/p' "$log"
    fi
done < "$checks"

echo "$ran checks, $failures not as expected; logs in $work"
[ "$failures" = 0 ]
