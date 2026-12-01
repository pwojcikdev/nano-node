# What check.sh and simulate.sh share: where TLC is, the configuration of one run, and runs in Docker on another machine.
# Sourced with dir set to the directory of the model.
#
# Remote runs: REMOTE names a Docker context, for example one made with
#   docker context create piotrus-linux --docker host=ssh://piotrus-linux
# The calling script then runs in a container there, on the files of this directory as they are now, with the TLC
# version used here. Output streams back and the logs land in .tlc as after a local run. With CHECKPOINT set, the run
# keeps going across restarts of that machine and Ctrl-C only stops following it; collect it later with --fetch <run>.
#   REMOTE_MEMORY  memory limit of the container (default: 128g)
#   REMOTE_CPUS    CPUs the container may use, for example 8-63 (default: all, at a low share)

java=${JAVA:-java}
work=$dir/.tlc
jar=${TLA2TOOLS:-$work/tla2tools.jar}
workers=${WORKERS:-auto}

mkdir -p "$work/tmp"

if [ ! -f "$jar" ]; then
    echo "Fetching tla2tools.jar"
    curl -sSL -o "$jar" https://github.com/tlaplus/tlaplus/releases/latest/download/tla2tools.jar || exit 2
fi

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
        echo "Stopped following $name on $REMOTE before it finished; collect it with: REMOTE=$REMOTE ./${0##*/} --fetch $name"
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
        echo "Left $follow_name running on $REMOTE; collect it with: REMOTE=$REMOTE ./${0##*/} --fetch $follow_name"
    else
        remote_docker rm -f "$follow_name" > /dev/null
        echo "Stopped $follow_name on $REMOTE"
    fi
    exit 130
}

# Runs the calling script on $REMOTE with the arguments it was given, or follows a run started earlier:
#   remote_run <script> <variable that names its list> <default list> "$@"
# The variables listed in remote_env go along.
remote_run () {
    local script=$1 list_name=$2 list_default=$3
    shift 3
    if [ "${1:-}" = "--fetch" ]; then
        remote_follow "${2:?usage: REMOTE=<context> ./$script --fetch <run>}" 1
    fi

    remote_image
    local name=nano-tla-$(date +%m%d-%H%M%S)-$$

    # The script runs once; a restart of the container only finishes what it left
    local wrapper='cd /work
if [ ! -f .tlc/exit-code ]; then
    ./"$RUN" "$@"
    echo $? > .tlc/exit-code
fi
echo "@@nano-tla-exit $(cat .tlc/exit-code)"
exec sleep "$KEEP_FOR"'

    local keep mode
    if [ -n "${CHECKPOINT:-}" ]; then
        # The states stay on disk and the container comes back after a restart of the machine
        keep=1
        mode=(--restart unless-stopped -e CHECKPOINT -e KEEP_FOR=infinity)
    else
        # The states live in memory and vanish with the container, which removes itself an hour after the run
        keep=0
        mode=(--rm --tmpfs /work/.tlc/states:size=32g --tmpfs /work/.tlc/tmp:size=4g -e CHECKPOINT=0 -e KEEP_FOR=3600)
    fi

    # A list kept outside this directory goes along under another name
    local list=${!list_name:-$list_default} list_env
    case $list in
        /*) list_env=.list.txt ;;
        *) list_env=$list ;;
    esac

    local variable
    for variable in ${remote_env[@]+"${remote_env[@]}"}; do
        mode+=(-e "$variable")
    done

    local memory=${REMOTE_MEMORY:-128g}
    remote_docker create --name "$name" --label nano-tla=1 --init \
        --memory "$memory" --memory-swap "$memory" --cpu-shares 256 ${REMOTE_CPUS:+--cpuset-cpus "$REMOTE_CPUS"} \
        "${mode[@]}" -e RUN="$script" -e "$list_name=$list_env" -e HEAP="${HEAP:-64g}" -e WORKERS \
        "$image" sh -c "$wrapper" sh ${@+"$@"} > /dev/null || exit 2

    remote_abandon () {
        remote_docker rm -f "$name" > /dev/null
        exit 2
    }

    # The files of this directory as they are now, without the extended attributes macOS adds
    COPYFILE_DISABLE=1 tar -C "$dir" -cf - --no-xattrs --exclude .tlc . | remote_docker cp - "$name:/work" || remote_abandon
    case $list in
        /*) remote_docker cp "$list" "$name:/work/.list.txt" || remote_abandon ;;
    esac

    remote_docker start "$name" > /dev/null || remote_abandon
    echo "Running on $REMOTE as $name"
    remote_follow "$name" "$keep"
}
