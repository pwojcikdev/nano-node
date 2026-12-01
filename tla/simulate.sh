#!/usr/bin/env bash
# Lets TLC walk random runs of the scenarios listed in simulations.txt and counts how the runs end.
#
#   ./simulate.sh                          every line of the list
#   ./simulate.sh large                    the lines whose id contains "large"
#   ./simulate.sh large Boost=5            with a constant replaced in every line
#   REMOTE=piotrus-linux ./simulate.sh     the same in Docker on another machine, as check.sh does
#
# A scenario reports the outcome of a run through its MC_Record invariant, which prints <<"run", "<outcome>">> in the
# state that no step leads out of. The table has a column per outcome; the outcomes that start with "stuck" add up in
# the first one, with a 95% interval.
#
# Environment:
#   SIMULATIONS  list to run (default: simulations.txt)
#   RUNS         random runs per line, rounded up to a multiple of the workers (default: 10000)
#   SEED         seed of the random choices, the same seed repeats the same runs (default: 1)
#   JAVA, TLA2TOOLS, WORKERS, HEAP, REMOTE, CHECKPOINT, REMOTE_MEMORY, REMOTE_CPUS as for check.sh

set -u

dir=$(cd "$(dirname "$0")" && pwd)
. "$dir/common.sh"

if [ -n "${REMOTE:-}" ]; then
    remote_env=(RUNS SEED)
    remote_run simulate.sh SIMULATIONS simulations.txt "$@"
fi

filter=
replaced=
for argument in "$@"; do
    case $argument in
        *=*|*'<-'*) replaced="$replaced $argument" ;;
        *) filter=$argument ;;
    esac
done

case ${SIMULATIONS:-simulations.txt} in
    /*) list=${SIMULATIONS} ;;
    *) list=$dir/${SIMULATIONS:-simulations.txt} ;;
esac

runs=${RUNS:-10000}
seed=${SEED:-1}
# TLC takes the number of runs per worker
[ "$workers" = auto ] && workers=$(getconf _NPROCESSORS_ONLN)
per_worker=$(((runs + workers - 1) / workers))

out=$work/sim
mkdir -p "$out"

failures=0
logs=()

while IFS='|' read -r id module overrides; do
    id=$(trim "$id")
    case $id in ''|'#'*) continue ;; esac
    case $id in *"$filter"*) ;; *) continue ;; esac

    module=$(trim "$module")
    overrides="$(trim "$overrides")$replaced"

    config=$out/$id.cfg
    log=$out/$id.log
    if ! make_config "$module" "invariant MC_Record" "$overrides" "$config"; then
        failures=$((failures + 1))
        continue
    fi

    started=$(date +%s)
    # A run ends where no step is left, which -deadlock keeps TLC from reporting
    (cd "$dir" && "$java" -XX:+UseParallelGC ${HEAP:+-Xmx$HEAP} "-Djava.io.tmpdir=$work/tmp" -cp "$jar" tlc2.TLC \
        -simulate "num=$per_worker" -depth 1000000 -workers "$workers" -deadlock -noGenerateSpecTE -seed "$seed" \
        -metadir "$work/states/sim-$id" -config "$config" "$module.tla") > "$log" 2>&1
    elapsed=$(($(date +%s) - started))
    rm -rf "$work/states/sim-$id"

    if grep -q "^Error:" "$log"; then
        failures=$((failures + 1))
        printf '%-16s error after %ss\n' "$id" "$elapsed"
        grep -v '^<<"run"\|^Parsing\|^Semantic\|^Linting' "$log" | tail -15
    else
        printf '%-16s %8s runs %6ss\n' "$id" "$(grep -c '^<<"run", ' "$log")" "$elapsed"
        logs+=("$log")
    fi
done < "$list"

# The share of every outcome per line of the list
if [ ${#logs[@]} -gt 0 ]; then
    echo
    awk '
        function percent(part, whole) { return sprintf("%.3f%%", 100 * part / whole) }
        # Wilson score interval
        function interval(part, whole,    z, share, scale, centre, half) {
            z = 1.96
            share = part / whole
            scale = 1 + z * z / whole
            centre = (share + z * z / (2 * whole)) / scale
            half = z * sqrt(share * (1 - share) / whole + z * z / (4 * whole * whole)) / scale
            return sprintf("%.3f-%.3f", 100 * (centre - half < 0 ? 0 : centre - half), 100 * (centre + half))
        }
        FNR == 1 {
            name = FILENAME
            sub(/.*\//, "", name)
            sub(/\.log$/, "", name)
            names[++files] = name
        }
        /^<<"run", "/ {
            outcome = $0
            sub(/^<<"run", "/, "", outcome)
            sub(/">>$/, "", outcome)
            if (!(outcome in seen)) { seen[outcome] = 1; outcomes[++kinds] = outcome }
            count[name, outcome]++
            total[name]++
            if (outcome ~ /^stuck/) stuck[name]++
        }
        END {
            # Outcomes in alphabetical order
            for (i = 2; i <= kinds; i++) {
                for (j = i; j > 1 && outcomes[j - 1] > outcomes[j]; j--) {
                    swap = outcomes[j]; outcomes[j] = outcomes[j - 1]; outcomes[j - 1] = swap
                }
            }
            header = sprintf("%-16s %8s  %-25s", "", "runs", "stuck (95% interval)")
            for (i = 1; i <= kinds; i++) header = header sprintf("  %s", outcomes[i])
            print header
            for (f = 1; f <= files; f++) {
                name = names[f]
                if (!total[name]) { printf "%-16s no run reported\n", name; continue }
                row = sprintf("%-16s %8d  %-25s", name, total[name], percent(stuck[name], total[name]) " (" interval(stuck[name], total[name]) ")")
                for (i = 1; i <= kinds; i++) {
                    row = row sprintf("  %" length(outcomes[i]) "s", percent(count[name, outcomes[i]], total[name]))
                }
                print row
            }
        }
    ' "${logs[@]}"
fi

echo "$failures lines failed; logs in $out"
[ "$failures" = 0 ]
