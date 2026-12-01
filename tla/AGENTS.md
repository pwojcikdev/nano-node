# Working on the Nano confirmation model

Notes for coding agents. `README.md` explains what the model covers and what the checks found; read its "What is modelled" and "Findings" before changing either.

## Files

- `NanoConsensus.tla` is the model. Every action names the node code it mirrors; keep that mapping and the table in `README.md` in step when the node changes.
- `MC_<Scenario>.tla` and `.cfg` are scenarios. A scenario's own configuration checks only the properties that must hold (`TypeOK`, `WellFormed`, `Agreement`, `FinalVotesUnique`).
- `checks.txt` lists the checks that take up to about a quarter of an hour each; `checks-slow.txt` the longer ones. A line is `id | module | check | expected | overrides`, where check is `base`, `invariant <name>` or `property <name>`, expected is `holds`, `violated` or `violated <invariant>`, and overrides replace constants of the configuration (`Key=Value`, `Key<-Definition`).
- `check.sh` runs a list with TLC and compares every outcome with the expected one. Logs and generated configurations go to `.tlc/`, which is not tracked.
- `simulations.txt` lists weight distributions for random runs, as `id | module | overrides`. `simulate.sh` lets TLC walk random runs of each line and prints the share of every outcome; a scenario reports the outcome of a run through its `MC_Record` invariant. Its logs and configurations go to `.tlc/sim/`.
- `common.sh` holds what the two scripts share: where TLC is, the configuration of one run, and runs on another machine.

## Running checks

```bash
./check.sh fork                               # the checks whose id contains "fork"
./check.sh -t fork-split                      # with the trace TLC found
CHECKS=checks-slow.txt ./check.sh             # the slow list
LIMIT=600 ./check.sh                          # stop each check after ten minutes, reported as "timeout"
```

Use `-t` and read the trace before describing what a violation means. Check names describe the intent; the trace is the evidence.

There is no system Java on the development Mac. Point `JAVA` at a JDK 11 or later, for example the one bundled with CLion: `/Users/piotr/Applications/CLion.app/Contents/jbr/Contents/Home/bin/java`. Pass `WORKERS` and `HEAP` too; TLC is memory bound.

A check can run for a long time. On the development Mac run only what finishes within a couple of seconds; everything else, checks and random runs alike, goes to `piotrus-linux` as described below. Where a longer run does happen locally, stop it so that the JVM goes with it: a time limit belongs on the JVM itself, which is what `LIMIT` does.

## Random runs

```bash
./simulate.sh large                           # the lines of simulations.txt whose id contains "large"
./simulate.sh large Boost=5                   # with a constant replaced in every line
RUNS=15000 SEED=2 ./simulate.sh               # more runs per line, other random choices
```

The table has a column per outcome; the outcomes that start with "stuck" add up in the first one. The rates depend on how the next step is picked, so compare lines with each other and say which setting produced a number.

## Running on piotrus-linux

`piotrus-linux` (a Threadripper with 64 threads and 251 GB) runs the checks and the random runs in Docker, on the files of this directory as they are on disk:

```bash
REMOTE=piotrus-linux ./check.sh fork
REMOTE=piotrus-linux CHECKPOINT=30 CHECKS=checks-slow.txt ./check.sh
REMOTE=piotrus-linux ./check.sh --fetch <run>
REMOTE=piotrus-linux RUNS=15000 ./simulate.sh
```

`REMOTE` names a Docker context. Output streams back and the logs land in `.tlc/` as after a local run. The first run builds the image there with the `tla2tools.jar` from `.tlc/`, so both machines run the same TLC version. The container is capped at 128 GB of memory and a low CPU share, because the machine also runs a live node.

With `CHECKPOINT` set, the run survives restarts of the machine and Ctrl-C only stops following it; `--fetch` follows it again and collects the result when it ends. Without it, the run stops on Ctrl-C and leaves nothing behind.

From a Claude Code session on the Mac, the Bash tool cannot reach the local network (macOS Local Network privacy blocks that Claude Code build). Run remote checks in the app's Terminal panel instead.

Containers and images carry the label `nano-tla`. A collected run removes its container; anything left over can be listed with `docker --context piotrus-linux ps -a --filter label=nano-tla`.

## Interrupted runs

`RESUME=1` makes `check.sh` skip the checks a previous run of the same list finished, and continue the check it was in from the checkpoint TLC left (every 30 minutes by default, `CHECKPOINT` sets the interval). Run it with the same list, filter and `WORKERS` as the interrupted run.

## Changing things

- After a model change, run the whole `checks.txt` and compare outcomes and state counts with the tables in `README.md`; every row there must match a run. A changed state count without a changed outcome still needs the table updated.
- A new check goes into the list its runtime fits (up to about a quarter of an hour: `checks.txt`), with a row in the scenario's table in `README.md`. A slow check that has not finished is listed as an expectation, not a result.
- Keep findings in `README.md` tied to the check ids that show them, and rates to the lines of `simulations.txt` and the settings they were run with.
- Do not change the node's rules in the model to explore a fix without saying so; a what-if belongs behind a constant that defaults to the node's behaviour, as `StaleVotes` does.
