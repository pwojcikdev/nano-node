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
# Remote runs: REMOTE names a Docker context, for example one made with
#   docker context create piotrus-linux --docker host=ssh://piotrus-linux
# The checks then run in a container there, on the files of this directory as they are now, with the TLC version
# used here. Output streams back and the logs land in .tlc as after a local run. With CHECKPOINT set, the run keeps
# going across restarts of that machine and Ctrl-C only stops following it; collect it later with
#   REMOTE=piotrus-linux ./check.sh --fetch <run>
#   REMOTE_MEMORY  memory limit of the container (default: 128g)
#   REMOTE_CPUS    CPUs the container may use, for example 8-63 (default: all, at a low share)

set -u

dir=$(cd "$(dirname "$0")" && pwd)
java=${JAVA:-java}
work=$dir/.tlc
jar=${TLA2TOOLS:-$work/tla2tools.jar}
workers=${WORKERS:-auto}

# A remote run gets the arguments as given
fetch=
if [ "${1:-}" = "--fetch" ]; then
    fetch=${2:?usage: REMOTE=<context> ./check.sh --fetch <run>}
fi
args=("$@")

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

mkdir -p "$work/tmp"

if [ ! -f "$jar" ]; then
    echo "Fetching tla2tools.jar"
    curl -sSL -o "$jar" https://github.com/tlaplus/tlaplus/releases/latest/download/tla2tools.jar || exit 2
fi

# ---------------------------------------------------------------------------------------------------------------------
# Remote runs

remote_docker () {
    docker --context "$REMOTE" "$@"
}

# The image holds the tla2tools.jar of this machine and is built once per jar
remote_image () {
    local sum context status
    sum=$( (sha256sum "$jar" 2> /dev/null || shasum -a 256 "$jar") | cut -c1-12)
    image=nano-tla:$sum
    if ! remote_docker image inspect "$image" > /dev/null 2>&1; then
        echo "Building $image on $REMOTE"
        context=$(mktemp -d)
        cp "$dir/Dockerfile" "$context/Dockerfile"
        cp "$jar" "$context/tla2tools.jar"
        remote_docker build -q -t "$image" "$context" > /dev/null
        status=$?
        rm -rf "$context"
        [ "$status" = 0 ] || exit 2
    fi
}

# Follows a remote run until it ends, then copies its logs into .tlc and removes it. A run that may outlive this
# shell (keep=1) is left alone on Ctrl-C or when the connection drops.
remote_follow () {
    local name=$1 keep=$2 marker="@@nano-tla-exit " code= line
    fifo=$(mktemp -u)
    mkfifo "$fifo"
    remote_docker logs -f "$name" > "$fifo" 2>&1 &
    logs_pid=$!
    follow_name=$name
    follow_keep=$keep
    trap remote_interrupted INT TERM

    while IFS= read -r line; do
        case $line in
            "$marker"*) code=${line#"$marker"}; break ;;
        esac
        printf '%s\n' "${line//\/work\/.tlc/$work}"
    done < "$fifo"
    kill "$logs_pid" 2> /dev/null
    rm -f "$fifo"
    trap - INT TERM

    # The output ends early when the connection drops or the container restarts
    if [ -z "$code" ]; then
        echo "Stopped following $name on $REMOTE before it finished; collect it with: REMOTE=$REMOTE ./check.sh --fetch $name"
        exit 2
    fi
    remote_docker exec "$name" tar -C /work/.tlc -cf - --exclude=./states --exclude=./tmp --exclude=./resume.txt --exclude=./exit-code . |
        tar -xf - -C "$work"
    remote_docker rm -f "$name" > /dev/null
    exit "$code"
}

remote_interrupted () {
    kill "$logs_pid" 2> /dev/null
    rm -f "$fifo"
    if [ "$follow_keep" = 1 ]; then
        echo "Left $follow_name running on $REMOTE; collect it with: REMOTE=$REMOTE ./check.sh --fetch $follow_name"
    else
        remote_docker rm -f "$follow_name" > /dev/null
        echo "Stopped $follow_name on $REMOTE"
    fi
    exit 130
}

if [ -n "${REMOTE:-}" ] && [ -n "$fetch" ]; then
    remote_follow "$fetch" 1
fi

if [ -n "${REMOTE:-}" ]; then
    remote_image
    name=nano-tla-$(date +%m%d-%H%M%S)-$$

    # check.sh runs once; a restart of the container only finishes what it left
    wrapper='cd /work
if [ ! -f .tlc/exit-code ]; then
    ./check.sh "$@"
    echo $? > .tlc/exit-code
fi
echo "@@nano-tla-exit $(cat .tlc/exit-code)"
exec sleep "$KEEP_FOR"'

    if [ -n "${CHECKPOINT:-}" ]; then
        # The states stay on disk and the container comes back after a restart of the machine
        keep=1
        mode=(--restart unless-stopped -e CHECKPOINT -e KEEP_FOR=infinity)
    else
        # The states live in memory and vanish with the container, which removes itself an hour after the run
        keep=0
        mode=(--rm --tmpfs /work/.tlc/states:size=32g --tmpfs /work/.tlc/tmp:size=4g -e CHECKPOINT=0 -e KEEP_FOR=3600)
    fi

    case ${CHECKS:-checks.txt} in
        /*) checks_env=.checks.txt ;;
        *) checks_env=${CHECKS:-checks.txt} ;;
    esac

    memory=${REMOTE_MEMORY:-128g}
    remote_docker create --name "$name" --label nano-tla=1 --init \
        --memory "$memory" --memory-swap "$memory" --cpu-shares 256 ${REMOTE_CPUS:+--cpuset-cpus "$REMOTE_CPUS"} \
        "${mode[@]}" -e CHECKS="$checks_env" -e HEAP="${HEAP:-64g}" -e WORKERS -e LIMIT -e RESUME=1 \
        "$image" sh -c "$wrapper" sh ${args[@]+"${args[@]}"} > /dev/null || exit 2

    remote_abandon () {
        remote_docker rm -f "$name" > /dev/null
        exit 2
    }

    # The files of this directory as they are now, without the extended attributes macOS adds, and a list of checks
    # kept elsewhere
    COPYFILE_DISABLE=1 tar -C "$dir" -cf - --no-xattrs --exclude .tlc . | remote_docker cp - "$name:/work" || remote_abandon
    case ${CHECKS:-} in
        /*) remote_docker cp "$CHECKS" "$name:/work/.checks.txt" || remote_abandon ;;
    esac

    remote_docker start "$name" > /dev/null || remote_abandon
    echo "Running on $REMOTE as $name"
    remote_follow "$name" "$keep"
fi

# ---------------------------------------------------------------------------------------------------------------------
# Local runs

trim () {
    local value=$1
    value=${value#"${value%%[![:space:]]*}"}
    value=${value%"${value##*[![:space:]]}"}
    printf '%s' "$value"
}

# Writes the configuration of one check: the scenario's own, with constants replaced and the checked property added
make_config () {
    local module=$1 check=$2 overrides=$3 target=$4
    cp "$dir/$module.cfg" "$target"

    local override key
    for override in $overrides; do
        case $override in
            *'<-'*) key=${override%%<-*}; line="    $key <- ${override#*<-}" ;;
            *=*) key=${override%%=*}; line="    $key = ${override#*=}" ;;
            *) echo "bad override: $override" >&2; return 1 ;;
        esac
        if ! grep -Eq "^[[:space:]]*$key[[:space:]]*(=|<-)" "$target"; then
            echo "override of unknown constant: $key" >&2
            return 1
        fi
        awk -v key="$key" -v line="$line" '$1 == key { print line; next } { print }' "$target" > "$target.new" && mv "$target.new" "$target"
    done

    set -- $check
    case $1 in
        base) ;;
        invariant) printf '\nINVARIANT %s\n' "$2" >> "$target" ;;
        property)
            # Liveness needs the fair specification and cannot use symmetry
            sed -e 's/^SPECIFICATION \(.*\)Spec$/SPECIFICATION \1FairSpec/' -e '/^SYMMETRY/d' "$target" > "$target.new" && mv "$target.new" "$target"
            printf '\nPROPERTY %s\n' "$2" >> "$target"
            ;;
        *) echo "bad check: $check" >&2; return 1 ;;
    esac
}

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
