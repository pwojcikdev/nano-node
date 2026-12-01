# Nano confirmation model

A TLA+ model of how Nano nodes confirm blocks through representative votes, together with scenarios that the TLC model checker explores exhaustively. It follows the node at the head of the v29 development line (commit `c3793c96c3`).

The scenarios ask two questions of small networks under any ordering and delay of messages:

- Can two nodes cement different blocks at the same root?
- Can a released block stay undecided forever, and if so, what gets it out?

In short: under the node's rules no scenario reaches two nodes with different cemented blocks at a root while byzantine weight and weight that changes its representative while a root is contested stay below 34 of 100 together, and the nodes keep their trended weight. A root that an account forked can stay undecided forever with every representative honest and online, which gets rarer the more voters it takes to make a quorum. Where enough weight votes, roots without a fork are always decided, and so are chains that do not build on an unconfirmed block of another account. A send or a change of representative that takes more than a third of the weight out of the vote stops all confirmation until that weight is back. [Findings](#findings) has the details.

## Layout

| File | Content |
|---|---|
| `NanoConsensus.tla` | The model: state, steps, the properties checked |
| `MC_*.tla`, `MC_*.cfg` | One scenario each: accounts, blocks, weights, representatives, bounds |
| `checks.txt` | The checks: scenario, property, expected outcome |
| `checks-slow.txt` | The checks that take longer, for a dedicated runner |
| `check.sh` | Runs the checks with TLC and compares outcomes with expectations, here or in Docker on another machine |
| `simulations.txt` | The weight distributions for random runs |
| `simulate.sh` | Lets TLC walk random runs of those and counts how they end, here or on another machine |
| `common.sh` | What the two scripts share |
| `Dockerfile` | The image the scripts run in on another machine |
| `AGENTS.md` | Notes for coding agents; `CLAUDE.md` imports it |

## Running

`check.sh` needs Java 11 or later and fetches `tla2tools.jar` on first use.

```bash
./check.sh                           # every check in checks.txt
./check.sh fork                      # the checks whose id contains "fork"
./check.sh -t fork-split             # also print the trace TLC found
CHECKS=checks-slow.txt ./check.sh    # the slow ones
```

`JAVA`, `TLA2TOOLS`, `WORKERS`, `HEAP` and `LIMIT` in the environment select the Java binary, the tools jar, the worker threads, the heap size and a time limit per check. Logs and the generated configurations go to `.tlc/`. On 14 threads no check in `checks.txt` takes more than about a quarter of an hour and the whole list takes about an hour and a half. `checks-slow.txt` holds the checks that take longer and is meant for a dedicated runner.

`CHECKPOINT` sets the minutes between TLC checkpoints (30 by default). `RESUME=1` makes a run skip the checks an interrupted run of the same list finished, and continue the check it was in from its last checkpoint.

### On another machine

With `REMOTE` naming a Docker context, `check.sh` runs the checks in a container on that machine, on the files of this directory as they are on disk, uncommitted changes included:

```bash
docker context create piotrus-linux --docker host=ssh://piotrus-linux    # once
REMOTE=piotrus-linux ./check.sh fork
REMOTE=piotrus-linux CHECKPOINT=30 CHECKS=checks-slow.txt ./check.sh
REMOTE=piotrus-linux ./check.sh --fetch <run>
```

The output streams back as it is produced, the logs land in `.tlc/` and the exit status is that of the remote run. The first run builds the image on that machine from the `tla2tools.jar` in `.tlc/`, so both run the same TLC version; a new jar gets a new image.

Without `CHECKPOINT`, TLC keeps its states in memory, Ctrl-C stops the run, and the container goes when the run is collected, or by itself an hour after the run if nobody collects it. With `CHECKPOINT`, the states are on disk, the container restarts with the machine and resumes, and Ctrl-C only stops following it; `--fetch` follows it again and collects it once it ends.

The container gets at most `REMOTE_MEMORY` (128g by default) and a low CPU share, `REMOTE_CPUS` pins it to some CPUs, and the heap defaults to 64g. Its containers and images carry the label `nano-tla`. On `piotrus-linux` (64 threads) the longer checks ran 1.6 to 1.8 times as fast as on 12 threads of an M-series Mac.

### Random runs

The checks say whether something can happen, `simulate.sh` says how often it does. It lets TLC walk random runs of the lines in `simulations.txt`, where each run reports how it ended, and prints the share of every outcome:

```bash
./simulate.sh                          # every line of simulations.txt
./simulate.sh large                    # the lines whose id contains "large"
./simulate.sh large Boost=5            # with a constant replaced in every line
./simulate.sh only-4 FinalHold=8       # with one of the rules the node does not have
REMOTE=piotrus-linux ./simulate.sh     # on another machine, as check.sh does
```

`RUNS` sets the random runs per line (10000 by default) and `SEED` the seed; the same seed repeats the same runs. Logs and generated configurations go to `.tlc/sim/`. [Random runs of a fork](#random-runs-of-a-fork-mc_weights) has the results.

A scenario's own configuration also runs as it is in the TLA+ Toolbox or the VS Code extension; it checks the properties that must hold. `checks.txt` derives the other checks from it by replacing constants and adding one property.

## What is modelled

Every node keeps a ledger and a set of cemented blocks. Blocks with the same account and the same previous block share a root and are forks of each other; a ledger holds at most one block per root, and everything that block depends on. The network is a set of released blocks and a set of votes that only grow. A node may receive any of them at any time, in any order, any number of times, which covers delay, loss with retransmission, the vote cache, rebroadcasting and solicited replies.

The rules that decide confirmation, as the node implements them:

1. Representative weights follow every block in a node's ledger, cemented or not, so two nodes can weigh the same representative differently.
2. An election holds the ledger block of its root and the forks the node knows. For every representative it keeps the latest vote, ordered by timestamp and then by block hash. A final vote ranks above every other vote. A vote for a block the election does not hold does not reach it.
3. A tally weighs the recorded votes with the node's own weights. The winner moves to the heaviest voted block once the recorded votes add up to the node's quorum delta; equal weights go to the higher hash.
4. An election has quorum when its winner leads every other voted block by the full delta, and final quorum when the final votes for the winner add up to delta.
5. A voter votes for the winner of its election when that block is in its ledger and everything the block depends on is cemented. The vote is non-final until the election has quorum. At quorum the voter asks for a final vote, which is granted unless a final vote for another block of the root is on record. The record is never removed, and with it on record the voter answers every later request to vote at that root with the recorded final vote.
6. A voter asked about a block answers with a final vote only: the one on record for the root, or one for the block it has cemented there.
7. An election confirms its winner when it has quorum and final quorum at once. The node then cements the winner and everything it depends on.
8. The quorum delta is 67% of the largest of the online weight the node observes, its trended online weight and the configured minimum.
9. A representative counts towards the online weight from the moment one of its votes reaches an election of the node, or it answers a probe, until the node has not heard from it for ten minutes. An election ends after five minutes at most, so no election holds the vote of a representative its node has stopped counting.

| Model | Node |
|---|---|
| `ReceiveBlock` | `block_processor::process_one`, `ledger_processor`, `active_elections::handle_fork`, `fork_cache` |
| `Started`, `StartElection`, `Activatable` | `active_elections::insert`, `scheduler::priority::activate`, `scheduler::hinted`, `scheduler::optimistic` |
| `ReceiveVote`, `Supersedes` | `vote_router::vote`, `election::vote`, `election_ballot::vote` |
| `TallyOf` | `election_ballot::evaluate` |
| `React` | `election::confirm_if_quorum`, `election::evaluate_locked`, `block_processor::force`, `block_processor::rollback_competitor`, `ledger::rollback`, `cementing_set::run_batch`, `ledger::cement`, `active_elections::block_cemented` |
| `Reevaluate` | `election::tick`, `election::broadcast_vote_locked` |
| `VoteNormal` | `vote_generator::process_normal`, `voting_policy::vote` |
| `ProcessFinal` | `vote_generator::process_final`, `voting_policy::vote_final`, the final vote store |
| `ReplyFinal` | `vote_replier::process`, `voting_policy::reply_final` |
| `Weight` | `ledger::weight` |
| `DeltaOf`, `Observe`, `Trim`, `Sample` | `online_reps::delta`, `online_reps::observe`, `online_reps::trim` and its wait against `election::time_to_live`, `online_reps::sample`, `rep_crawler` |
| `Expire` | The time to live in `election::tick`, `scheduler::bucket::cancel_lowest_election` |
| `EvictFork` | `fork_cache::put` |
| `Rollback` | `bounded_backlog::perform_rollbacks` |
| `Crash`, `Recover` | A node restart: the ledger, the cemented blocks, the final votes and the trended weight are stored, everything else is lost |
| `Hold`, `Restart` | None: the rules below that the node does not have |

Two constants switch on rules that the node does not have, proposed against the split of final votes. Both default to the node's behaviour, and the checks run with them off.

- `FinalHold`: a voter asks for its final vote only once the winner of its election has led by delta for that many of the voter's own steps (`Hold`). The count starts over when the lead is lost or moves to another block. A step is not a duration: how long it lasts against the delivery of a vote depends on how a random run picks its steps.
- `StickyVote`: an election keeps the block it started with until another block is decided, and its voter keeps voting for that block. An undecided election that ran its time starts again (`Restart`), from the block its tally favours and with the votes it holds. A new election of the node starts from the ledger block, which a sticky election would never leave, so the rule needs that change as well; and the node would learn the votes again rather than keep them.

Account owners are part of a scenario. An honest owner never signs two blocks at one root and receives a send only once it is cemented. An optional one does the same but may never release its blocks. A careless one receives a send as soon as it is released. A byzantine one signs anything at any time. Byzantine representatives have every vote on offer, final and non-final, and choose which node gets which.

## What is left out

- Capacity: the limits on active elections and their priorities, queue overflows and bandwidth limits. Every eligible block can have an election at every node. `Expire` stands in for an election that is dropped.
- Time: vote cooldown inside a ballot, the pacing of votes, broadcasts and requests, and the passive phase of an election. The model orders steps freely instead. The one order between timers it keeps is rule 9: `Trim` leaves a representative alone while a running election of the node holds a vote of it. The constant `StaleVotes` lifts that.
- The limit on blocks per ballot and the eviction it causes, the size and age limits of the vote cache.
- Principal representative thresholds and representative tiers.
- Wall clock vote timestamps. A voter's non-final timestamps count up from one, and a voter casts a new non-final vote only when its choice changes. `MaxTs` bounds them.
- The gap between an election asking the block processor or the cementing set for something and its completion. Both run to completion in the step that triggers them. The gap between asking for a final vote and issuing it is modelled.
- The gap between a voter issuing a vote and its own election counting it.
- The two week median behind the trended weight. `Sample` moves it to the current online weight in one step, so the model reaches in a step what takes the node more than a week.
- The conditions under which the bounded backlog leaves a block alone, other than the block having an election: cached votes for it and a place in the scheduler.
- The weight table shipped with a release. `ledger::weight` answers from it until the node has synced past a block count, so such a node ignores the weight that the blocks in its ledger move.
- Bootstrapping, pruning, epochs, signatures and work. Bootstrapping is covered by blocks being receivable at any time.

## Properties

These must hold in every reachable state:

- `Agreement`: no two nodes cement different blocks at one root.
- `FinalVotesUnique`: a voter never issues final votes for two blocks at one root.
- `WellFormed`: ledgers hold one block per root with all dependencies, cemented blocks have cemented dependencies, elections only hold what they were given.

These probe for conditions of interest; a violation comes with the shortest trace that leads there:

- `NoFinalVoteSplit`: voters never issue final votes for different blocks at one root.
- `EveryRootWinnable`: at every root some block can still gather a delta of final votes, counting every voter that has no final vote for another block there.
- `FinalQuorumConfirms`: an election whose winner has a full delta of final votes can confirm it.
- `NoDeadEnd`: the nodes never run out of steps while a released block is undecided. A block is decided at a node once it is cemented there, or once a competitor of it or of a block it builds on is.
- `HonestNeverStuck`: the same for the blocks of honest owners alone.
- `EventuallySettled`: every fair run decides every released block.

The steps are split into the ones nodes and well behaved owners take on their own (`Protocol`) and the ones left to the adversary, to operators and to the passing of time (`Environment`): node restarts, elections timing out, cache evictions, backlog rollbacks, late or byzantine releases, the delivery of byzantine votes, a running or byzantine representative dropping out of a node's online set. A dead end is a state where no `Protocol` step is possible. Fairness applies to `Protocol` only.

## Scenarios and results

Weights are out of 100 and delta is 67 unless a scenario moves it. "States" counts the distinct states TLC explored; a check that finds a violation stops at the first one. A violated probe is a result, not a failure of the check: `checks.txt` records the outcome each check is expected to have, and every check below has it.

### No forks: `MC_Baseline`

A send, its receive and a change of representative move weight between three voters (40, 30, 30) while the three blocks are confirmed. Every owner is honest.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `baseline-safety` | The properties that must hold | hold | 98,875 |
| `baseline-no-dead-end` | `NoDeadEnd` | holds | 98,875 |
| `baseline-live` | `EventuallySettled` | holds | 98,875 |
| `baseline-restart` | `NoDeadEnd`, with one node restart | holds | 1,583,508 |
| `baseline-restart-live` | `EventuallySettled`, with one node restart | holds | 1,583,508 |
| `baseline-dropped` | `NoDeadEnd`, with one election timeout and one backlog rollback | holds | 2,557,377 |

### A fork between two voters: `MC_Observer`

One account signs two blocks at a root. Two voters of 60 and 40 hold the weight, a third node only follows.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `observer-safety` | `NoFinalVoteSplit` | holds | 6,609 |
| `observer-no-dead-end` | `NoDeadEnd` | holds | 6,609 |
| `observer-live` | `EventuallySettled` | holds | 6,609 |
| `observer-restart` | `NoDeadEnd`, with one restart, election timeout and cache eviction | holds | 1,642,759 |
| `observer-restart-live` | `EventuallySettled`, with the same | holds | 1,642,759 |
| `observer-rollback` | `NoDeadEnd`, with one election timeout and one backlog rollback | violated | 235,646 |
| `observer-all-faults` | The properties that must hold, with one restart, election timeout, cache eviction and backlog rollback | hold | 10,334,731 |

### Blocks built on a fork: `MC_Successors`

The same two voters. The account signs one more block on top of each of its two blocks, and elections also start on blocks whose dependencies are not cemented.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `successors-safety` | The properties that must hold | hold | 1,665 |
| `successors-no-dead-end` | `NoDeadEnd` | holds | 1,665 |
| `successors-live` | `EventuallySettled` | holds | 1,665 |
| `successors-rollback` | The properties that must hold, with one election timeout and one backlog rollback | hold | 52,114 |

### A fork between three voters: `MC_Fork`

One account signs two blocks at a root. Three honest voters (34, 33, 33) stay online.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `fork-safety` | The properties that must hold | hold | 118,646 |
| `fork-safety-deeper` | The same with four non-final votes per voter instead of two | hold | 288,490 |
| `fork-safety-rollback` \* | The same with one election timeout and one backlog rollback | hold | 7,176,993 |
| `fork-split` | `NoFinalVoteSplit` | violated | 22,204 |
| `fork-hopeless` | `EveryRootWinnable` | violated | 59,911 |
| `fork-dead-end` | `NoDeadEnd` | violated | 93,820 |
| `fork-live` | `EventuallySettled` | violated | 221,719 |
| `fork-blocked-final` | `FinalQuorumConfirms` | violated | 6,390 |

### A fork between four voters: `MC_FourVoters`

The same fork between four honest voters of 25 each, so that quorum takes three of them.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `four-voters-split` | `NoFinalVoteSplit` | violated | 96,063 |
| `four-voters-hopeless` | `EveryRootWinnable` | violated | 2,496,867 |

### After a split: `MC_Bound`

Starts where a representative of weight k has its final vote on record for block B, a second one holding 90 - k has its final vote for block A and a third one holding 10 has not voted. Every ledger holds A and every node knows both blocks.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `bound-16-settles` | `NoDeadEnd`, k = 16 | holds | 532 |
| `bound-30-dead-end` | `NoDeadEnd`, k = 30 | violated | 868 |
| `bound-30-ordering` | No node ever cements at the root, k = 30 | violated | 210 |
| `bound-35-stuck` | No node ever cements at the root, k = 35, with restarts, election timeouts and cache evictions | holds | 111,975 |

### After a split, weight moves: `MC_BoundMove`

Starts like `MC_Bound` with two voters: one holding 35 has its final vote on record for block B, the other holding 65 has its final vote for block A. An honest account then moves part of that weight to another representative with a change block.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `bound-away-19-settles` | `NoDeadEnd`, 19 of the 35 move to the other voter | holds | 1,136 |
| `bound-away-18-dead-end` | `NoDeadEnd`, 18 move | violated | 1,119 |
| `bound-away-2-ordering` | No node ever cements at the root, 2 move | violated | 75 |
| `bound-away-1-stuck` | The same, 1 moves | holds | 625 |
| `bound-away-rollback` | `NoDeadEnd`, 20 move, with one election timeout and one backlog rollback | holds | 40,412 |
| `bound-gone-stuck` | No node ever cements at the root, all 35 move to a representative that never votes | holds | 375 |
| `bound-toward-1` | `NoDeadEnd`, 16 bound and 1 more moves to it | violated | 777 |
| `bound-toward-18` | No dead end with the root cemented at one node only, 16 bound and 18 more move to it | violated | 812 |
| `bound-three-20-settles` | `NoDeadEnd`, with the third voter of `MC_Bound`, 20 of the 35 move | holds | 1,195,764 |
| `bound-three-18-dead-end` | The same, 18 move | violated | 549,465 |

### A split, then offline weight returns: `MC_Returning`

Starts like `MC_Bound`: a representative of weight k has its final vote on record for block B and a second one holding 85 - k has its final vote for block A. A third one holding 15 was offline and comes back. The two running nodes had stopped counting it as online, so their delta is 56, which is 67% of the 85 they see.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `returning-16-settles` | `NoDeadEnd`, k = 16 | holds | 89,296 |
| `returning-16-live` | `EventuallySettled`, k = 16 | holds | 89,296 |
| `returning-30-dead-end` | `NoDeadEnd`, k = 30 | violated | 72,474 |
| `returning-30-ordering` | No node ever cements at the root, k = 30 | violated | 1,580 |
| `returning-35-stuck` | No node ever cements at the root, k = 35 | holds | 48,425 |
| `returning-35-fixed` | The same with online weight tracking off, so that delta stays at 56 | violated | 383 |

### A byzantine representative: `MC_Byzantine`

One account signs two blocks at a root. Two honest voters share the weight a byzantine representative does not hold.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `byzantine-33-safety` | The properties that must hold, byzantine weight 33 | hold | 17,030 |
| `byzantine-34-agreement` | The same, byzantine weight 34 | `Agreement` violated | 5,171 |
| `byzantine-20-dead-end` | `NoDeadEnd`, byzantine weight 20 | violated | 2,179 |
| `byzantine-20-no-fork` | `NoDeadEnd`, byzantine weight 20, a single block at the root | holds | 164 |
| `byzantine-2-split` | `NoFinalVoteSplit`, byzantine weight 2 | violated | 6,024 |

In the checks below the nodes track the online weight with a minimum of 60, and their trended weight at the start is the honest weight alone: the byzantine representative has been away for long enough to drop out of it. It shows up and falls silent as it likes.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `byzantine-33-absent` | The properties that must hold, byzantine weight 33 | hold | 98,744 |
| `byzantine-33-expiring` | The same with one election timeout | hold | 1,144,088 |
| `byzantine-14-absent` | The same, byzantine weight 14 | hold | 61,984 |
| `byzantine-14-stale` | The same, byzantine weight 14, without rule 9 | `Agreement` violated | 59,763 |
| `byzantine-13-stale` | The same, byzantine weight 13, without rule 9 | hold | 165,424 |

### A byzantine representative next to three voters: `MC_ByzantineThree`

The same fork with three honest voters. With the byzantine representative at 33% they hold 34%, 16.5% and 16.5%, so the heaviest one confirms with the byzantine weight alone and the two lighter ones cannot. Balances are in half percents, which puts delta at 134 of 200.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `byzantine-three-34` | The properties that must hold, byzantine weight 34% | `Agreement` violated | 1,331,920 |

### A partition: `MC_Partition`

One account signs two blocks at a root while two voters of 50 each may lose sight of each other. Nodes track the online weight and derive delta from it.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `partition-history` | The properties that must hold, minimum 60, trended weight 100 | hold | 1,492 |
| `partition-no-history` | The same, minimum 60, no trended weight | `Agreement` violated | 8,580 |
| `partition-high-minimum` | The same, minimum 77, no trended weight | hold | 5,968 |
| `partition-low-minimum` | The same, minimum 50, trended weight 100 | `Agreement` violated | 11,327 |

### Weight that never votes: `MC_Offline`

No forks. 40 of the weight is delegated to a representative that never votes, the trended weight still counts it.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `offline-recovers` | `NoDeadEnd`, minimum 50 | holds | 89 |
| `offline-live` | `EventuallySettled`, minimum 50 | holds | 89 |
| `offline-halts` | `NoDeadEnd`, minimum 70 | violated | 15 |

### An amount in transit: `MC_Pending`

No forks, every owner honest. An account under the first voter sends its whole balance to an account under the second voter, and the two voters share the rest. Between the send and its receive the amount counts for no representative.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `pending-33-settles` | `NoDeadEnd`, 33 sent | holds | 67 |
| `pending-33-live` | `EventuallySettled`, 33 sent | holds | 67 |
| `pending-34-halts` | `NoDeadEnd`, 34 sent | violated | 15 |
| `pending-34-careless` | `NoDeadEnd`, 34 sent, the receiver does not wait for the send to be cemented | holds | 395 |
| `pending-34-trend` | `NoDeadEnd`, 34 sent, online weight tracked, minimum 50 | holds | 262 |
| `pending-34-floor` | The same, minimum 70 | violated | 15 |
| `pending-fork-33-safety` | The properties that must hold next to a fork of another account, 33 sent and received early | hold | 217,985 |
| `pending-fork-34-early` | The same, 34 sent and received early | `Agreement` violated | 9,598 |
| `pending-fork-34-honest` | The same, 34 sent, the receiver waits | hold | 20,639 |

### Weight moving during a fork: `MC_Redelegation`

One account signs two blocks at a root while the honest owner of another account moves its balance to another representative with a change block. Unless a check says otherwise, two voters hold 34 and 33 of their own and 33 move from the first to the second.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `redelegation-33-safety` | The properties that must hold, 33 moving | hold | 42,313 |
| `redelegation-34` | The same, 34 moving between voters of 33 each | `Agreement` violated | 3,198 |
| `redelegation-rollback` | The same as the first, with one election timeout and one backlog rollback | hold | 1,759,155 |
| `redelegation-33-split` | `NoFinalVoteSplit`, 33 moving | violated | 14,384 |
| `redelegation-33-stuck` | `NoDeadEnd`, 33 moving | violated | 33,223 |
| `redelegation-33-lone` | No dead end with the root cemented at one node only, 33 moving | violated | 33,218 |
| `redelegation-9-no-split` | `NoFinalVoteSplit`, voters of 60 and 40, 9 of the 60 moving | holds | 8,025 |
| `redelegation-9-live` | `EventuallySettled`, the same | holds | 8,025 |
| `redelegation-10-split` | `NoFinalVoteSplit`, voters of 60 and 40, 10 of the 60 moving | violated | 5,239 |
| `redelegation-1-split` | `NoFinalVoteSplit`, voters of 51 and 49, 1 of the 51 moving | violated | 5,027 |

Without the fork, the balance leaves for a representative that never votes:

| Check | Asks | Outcome | States |
|---|---|---|---|
| `leaving-33-settles` | `NoDeadEnd`, 33 leaving | holds | 25 |
| `leaving-34-halts` | `NoDeadEnd`, 34 leaving | violated | 15 |
| `leaving-34-trend` | The same, online weight tracked, minimum 50 | holds | 75 |
| `leaving-34-floor` | The same, minimum 70 | violated | 15 |
| `leaving-34-undone` | `NoDeadEnd`, 34 leaving, and the owner signs a second change block that names a voter | holds | 395 |

With the fork, the balance arrives from a representative that never votes. The voters hold 31 and 14 and the trended weight is the 45 they add up to:

| Check | Asks | Outcome | States |
|---|---|---|---|
| `arriving-35-static` | The properties that must hold, 35 arriving at the second voter, delta fixed at 30 | `Agreement` violated | 2,824 |
| `arriving-35-dynamic` | The same, online weight tracked, minimum 40 | hold | 157,814 |
| `arriving-35-unseen` | The same, and a node may lose sight of a running voter | `Agreement` violated | 29,339 |
| `arriving-55-dynamic` | The same as the second, 55 arriving | `Agreement` violated | 4,145 |

### A fork that carries the balance: `MC_WeightedFork`

One account signs two change blocks at a root, each naming a different voter, and holds a balance. A node counts that balance for the voter named by the block in its ledger. Two voters, unless a check adds a third one or makes it byzantine.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `weighted-33-safety` | The properties that must hold; voters of 34 and 33, the account holds 33 | hold | 594 |
| `weighted-34-agreement` | The same; voters of 33 and 33, the account holds 34 | `Agreement` violated | 459 |
| `weighted-three-safety` | The same; voters of 17, 33 and 17, the account holds 33 | hold | 295,746 |
| `weighted-three-34` | The same; voters of 17, 33 and 16, the account holds 34 | `Agreement` violated | 16,626 |
| `weighted-5-settles` | `NoDeadEnd`; voters of 55 and 40, the account holds 5 | holds | 321 |
| `weighted-5-live` | `EventuallySettled`, the same | holds | 321 |
| `weighted-20-frozen` | A dead end comes only after a final vote; voters of 40 and 40, the account holds 20 | violated | 209 |
| `weighted-three-frozen` | The same; voters of 45, 25 and 20, the account holds 10 | violated | 35,630 |
| `weighted-20-split` | `NoFinalVoteSplit`; voters of 40 and 40, the account holds 20 | violated | 446 |
| `weighted-byz-17-16` | The properties that must hold; byzantine weight 17, the account holds 16 | hold | 15,389 |
| `weighted-byz-17-17` | The same; byzantine weight 17, the account holds 17 | `Agreement` violated | 3,572 |
| `weighted-byz-32-1` | The same; byzantine weight 32, the account holds 1 | hold | 13,511 |
| `weighted-byz-33-1` | The same; byzantine weight 33, the account holds 1 | `Agreement` violated | 3,379 |

### Around a send that cannot be confirmed: `MC_Dependencies`

Starts where the two voters have their final votes on record for different sends of one account. The destination of one send receives it before it is cemented; an unrelated honest account changes its representative.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `dependencies-safety` | The properties that must hold | hold | 2,000 |
| `dependencies-honest` | `HonestNeverStuck` | holds | 2,000 |
| `dependencies-careless` | The receive is decided at every node | violated | 2,000 |

### A forked send and its receive: `MC_ForkedSend`

Starts from nothing. One account signs two sends at a root, to different accounts, and the destination of one receives it as soon as it is released. Three honest voters (34, 33, 33) stay online. The balance sent carries no voting weight, and elections also start on blocks whose dependencies are not cemented.

| Check | Asks | Outcome | States |
|---|---|---|---|
| `forked-send-safety` | The properties that must hold | hold | 1,329,382 |
| `forked-send-receive` | The receive is decided at every node | violated | 534,500 |

\* in `checks-slow.txt`

### Random runs of a fork: `MC_Weights`

One account releases two blocks at a root at the same moment. Up to twenty honest voters stay online, and a line of `simulations.txt` sets how the weight is split between them. Twelve nodes take part unless the line says otherwise, the ones without weight included, so that the lines differ in the weights alone. Weights are in thousandths and delta is 670.

`simulate.sh` walks random runs of each line: at every state it picks one of the steps that are possible, each with the same chance. A run ends where no step is left. It counts as stuck when some node has not cemented a block by then. The second column of results makes a node's own steps (voting, issuing a final vote, re-tallying) five times as likely as the delivery of a block or a vote, so that nodes act on less of what the others sent.

| Line | Weights, in % | Voters to reach delta | Stuck | Stuck, own steps 5x likelier |
|---|---|---|---|---|
| `equal-3` | 34, 33, 33 | 2 | 0.864% (0.728-1.025) | 1.961% (1.707-2.251) |
| `equal-4` | four of 25 | 3 | 1.489% (1.308-1.696) | 2.936% (2.623-3.284) |
| `equal-6` | six of 16.7 | 5 | 0.106% (0.065-0.173) | 0.458% (0.343-0.610) |
| `equal-12` | twelve of 8.3 | 9 | 0.000% (0.000-0.026) | 0.050% (0.021-0.116) |
| `large-34` | 34 and eleven of 6 | 7 | 0.000% (0.000-0.026) | 0.010% (0.002-0.056) |
| `large-20` | 20 and eleven of 7.3 | 8 | 0.007% (0.001-0.038) | 0.040% (0.015-0.102) |
| `large-17` | 17 and eleven of 7.5 | 8 | 0.013% (0.004-0.048) | 0.080% (0.040-0.157) |
| `large-16` | 16 and eleven of 7.6 | 8 | 0.000% (0.000-0.026) | 0.020% (0.005-0.073) |
| `large-34-33` | 34, 33 and ten of 3.3 | 2 | 0.512% (0.410-0.639) | 1.423% (1.209-1.674) |
| `skewed` | 25, 18, 13, 10, 8, 7, 6, 5, 3.5, 2.5, 1.5, 0.5 | 5 | 0.066% (0.036-0.122) | 0.289% (0.201-0.414) |
| `capped-16` | six of 16 and six of 0.7 | 5 | 0.007% (0.001-0.038) | 0.199% (0.129-0.307) |
| `only-3` | 34, 33, 33, three nodes | 2 | 0.798% (0.668-0.953) | not run |
| `only-4` | four of 25, four nodes | 3 | 1.543% (1.358-1.752) | not run |
| `only-6` | six of 16.7, six nodes | 5 | 0.133% (0.086-0.205) | not run |
| `twenty-3` | 34, 33, 33, twenty nodes | 2 | 0.731% (0.607-0.881) | not run |
| `twenty-equal` | twenty of 5, twenty nodes | 14 | 0.000% (0.000-0.026) | not run |
| `twenty-skewed` | 20, 15, 11, 9, 7.5, 6, 5, 4.5, 4, 3.5, 3, 2.5, 2, 1.8, 1.5, 1.2, 1, 0.7, 0.5, 0.3, twenty nodes | 6 | 0.007% (0.001-0.038) | not run |

"Voters to reach delta" is the smallest number of voters whose weights add up to 67%. The first column of results is `RUNS=15000 ./simulate.sh` (15,040 runs per line), the second `RUNS=10000 ./simulate.sh Boost=5` over the twelve-node lines (10,048 runs per line), both with the default seed on 64 workers. The ranges are 95% intervals.

No run had two nodes cement different blocks or a voter issue two final votes at a root.

With the rules the node does not have, `FinalHold` first. Each cell is the share of stuck runs with its 95% interval; the last two columns make a node's own steps 20 times as likely as a delivery.

| `FinalHold` | `only-3` | `only-4` | `only-3`, own steps 20x | `only-4`, own steps 20x |
|---|---|---|---|---|
| 0, the node | 0.726% (0.636-0.829) | 1.489% (1.358-1.633) | 2.169% (1.924-2.445) | 3.075% (2.781-3.399) |
| 1 | 0.167% (0.126-0.220) | 0.380% (0.316-0.456) | not run | not run |
| 2 | 0.053% (0.033-0.087) | 0.150% (0.112-0.201) | 2.053% (1.814-2.322) | 3.191% (2.892-3.521) |
| 4 | 0.007% (0.002-0.024) | 0.010% (0.003-0.029) | not run | not run |
| 8 | 0.000% (0.000-0.013) | 0.000% (0.000-0.013) | 1.363% (1.171-1.586) | 2.402% (2.143-2.691) |
| 16 | not run | not run | 1.006% (0.842-1.200) | 1.438% (1.240-1.667) |

The first two columns are `RUNS=30000 ./simulate.sh only-3 FinalHold=<n>` and the same for `only-4` (30,016 runs per cell), the last two `RUNS=12000 ./simulate.sh only-3 Boost=20 FinalHold=<n>` and the same for `only-4` (12,032 runs). On twelve nodes with own steps five times as likely, `equal-4` goes from 2.936% at no hold (the table above) to 1.479% (1.204-1.817) at 4 and 0.100% (0.046-0.217) at 16 (`RUNS=6000 ./simulate.sh equal-4 Boost=5 FinalHold=<n>`, 6,016 runs).

Then `StickyVote`, with `MaxTs=9` so that voters have votes left after restarts. `Lifetime` makes the restart of an election that many times rarer than the delivery of a vote.

| `Lifetime`, `FinalHold` | `only-3` | `only-4` | `only-3`, own steps 20x | `only-4`, own steps 20x |
|---|---|---|---|---|
| 5, 0 | 0.223% (0.176-0.283) | 0.473% (0.402-0.557) | not run | not run |
| 20, 0 | 0.040% (0.023-0.070) | 0.070% (0.046-0.107) | 0.017% (0.005-0.061) | 0.058% (0.028-0.120) |
| 100, 0 | 0.003% (0.001-0.019) | 0.007% (0.002-0.024) | 0.000% (0.000-0.064) | 0.000% (0.000-0.064) |
| 100, 2 | 0.000% (0.000-0.013) | 0.000% (0.000-0.013) | not run | not run |

The first two columns are `RUNS=30000 ./simulate.sh only-3 StickyVote=TRUE MaxTs=9 Lifetime=<l> FinalHold=<n>` and the same for `only-4` (30,016 runs), the last two `RUNS=12000 ./simulate.sh only-3 Boost=20 StickyVote=TRUE MaxTs=9 Lifetime=20` (12,032 runs) and `RUNS=6000` with `Lifetime=100` (6,016 runs). With twelve nodes and own steps five times as likely, `equal-4` ends stuck in 0.050% (0.017-0.147) of the runs at `Lifetime=20` and 0.033% (0.009-0.121) with `FinalHold=4` as well (`RUNS=6000 ./simulate.sh equal-4 Boost=5 StickyVote=TRUE MaxTs=9 Lifetime=20`, 6,016 runs). Under `StickyVote` a voter changes its vote only at a restart: 75% to 77% of the `only-3` runs and 88% to 89% of the `only-4` runs settled after one.

All of these ran with the default seed on 64 workers, and no run broke `Agreement` or `FinalVotesUnique`.

### Slow checks: `checks-slow.txt`

These take longer than the checks in `checks.txt`. `fork-safety-rollback` above is one of them and has run to completion. The others have not, so their outcomes in the list are expectations; a check joins the tables above once a run of it finishes. Each was stopped where the last column says, without a violation by then.

| Check | Asks | Stopped at |
|---|---|---|
| `fork-rollback-deeper` | The properties that must hold for `MC_Fork` with one election timeout, one backlog rollback and four non-final votes per voter instead of two | 5.8 million states, 10 minutes |
| `fork-safety-restart` | The properties that must hold for `MC_Fork` with one restart, election timeout and cache eviction | 8.4 million states, 10 minutes |
| `four-voters-safety` | The properties that must hold for `MC_FourVoters` | 19.5 million states, 50 minutes |
| `byzantine-three-safety` | The properties that must hold for `MC_ByzantineThree` with the byzantine representative at 33% | 4.7 million states, 10 minutes |
| `second-fork-safety` | The properties that must hold for `MC_SecondFork`: the account of `MC_Fork` signs two more blocks on top of the first of its two. Three honest voters (34, 33, 33) stay online, and the second pair has its elections at a node once that node has cemented the block under it. | 5.7 million states, 10 minutes |

## Findings

### Agreement holds

No scenario with honest voters, an intact trended weight and less than 34 of byzantine weight and weight that two ledgers count for different representatives, taken together, reaches two nodes that cemented different blocks at one root. That covers forks under every message ordering, blocks built on either side of a fork, restarts, election timeouts, backlog rollbacks, up to 33 of the weight changing its representative during an election and blocks depending on blocks of other accounts. The one check that gets there with less, `byzantine-14-stale`, switches rule 9 off on purpose.

At 34 the byzantine representative gets there by giving a final vote for one block to half of the honest weight and one for the other block to the rest. The halves can be one voter each (`byzantine-34-agreement`) or one against two (`byzantine-three-34`). In the second trace the heavier voter first votes for A, moves to B on the byzantine vote and cements it, while the two lighter ones still count its earlier vote for A, reach quorum with the byzantine vote for A and cement that.

### Honest voters can split their final votes

Rule 5 lets a voter issue its final vote when its own election shows the winner leading by delta. That election is one node's view of non-final votes that are still moving, so two voters can each see such a lead for a different block. `fork-split` finds it with three honest voters that stay online (34, 33, 33):

| | n1 (34) | n2 (33) | n3 (33) |
|---|---|---|---|
| Blocks arrive | holds B, knows A | holds A, knows B | holds A |
| First votes | B | A | A |
| n2 tallies n1: B, n2: A | | 67 took part and B is heavier: switches to B | |
| n1 tallies n1: B, n2: A, n3: A | A is heavier: switches to A, votes A | | |
| n1 tallies its own new vote | A at 100: final vote for A | | |
| n2 votes B, its ballot still holds the first vote of n1 and nothing of n3 | | B at 67, A at 0: final vote for B | |

Once every vote has reached every node, A has 67 (n1 final, n3 non-final) and B has 33 (n2 final). All three ledgers hold A and all three elections name A the winner, but A leads by 34 where quorum needs 67, so n3 never issues a final vote and the final weight behind A stays at 34. `fork-dead-end` shows that no step is left in that state, and `fork-live` that a fair run stays there forever. Nothing in it is byzantine except the account that signed two blocks.

The account cannot get out on its own. Another block at the same root is one more fork, and by rule 5 no voter votes on a block built on either fork while that fork is not cemented.

More voters do not prevent it. Four honest voters of 25 each split as well (`four-voters-split`) and can end with two final votes on each side of the fork, after which neither block can gather a delta (`four-voters-hopeless`).

### What a split leaves behind

Rule 7 asks for quorum as well as final quorum. `fork-blocked-final` reaches an election whose winner has 67 of final weight while another block has 33, and which therefore does not confirm. While the other votes are non-final this passes, because their voters follow the heavier block. Final votes stay where they are.

Let k be the weight whose final votes are on record for blocks other than the one the rest of the weight favours, and W the weight that votes. Nothing can be confirmed when k exceeds W - delta, and the lead of rule 4 is out of reach when k exceeds half of that. With delta at 67 of 100:

| k | What follows | Checks |
|---|---|---|
| above 33 | No block can gather a delta of votes any more. Three honest voters get there with one final vote for A and two for B. Restarts, timeouts and forgotten forks change nothing. | `fork-hopeless`, `bound-35-stuck` |
| 17 to 33 | The favoured block can gather a delta of final votes, but an election that has recorded the votes of the k never has quorum again. A node issues its final vote, or confirms, only if its election tallies the other votes first; each restart of the election is another try. | `bound-30-dead-end`, `bound-30-ordering` |
| up to 16 | The favoured block leads by delta with everyone else behind it and is confirmed. | `bound-16-settles` |

The same arithmetic lets a byzantine representative with more than 16 of the weight keep a forked root unconfirmed for as long as it likes, by voting for the block the honest voters did not choose (`byzantine-20-dead-end`). Without a second block at the root it has nothing to vote for and the honest 80 confirm (`byzantine-20-no-fork`). A byzantine representative of any weight can also tip evenly divided honest voters into a split (`byzantine-2-split`).

### A voter can turn around after others issued their final votes

A non-final vote binds nothing. `Rollback` stands for the bounded backlog rolling back an uncemented block that has no election at that moment; the node may then take a competing block and vote for it. `observer-rollback` reaches a dead end with two honest voters this way:

1. The heavier voter (60) holds B and votes for it.
2. The lighter voter (40) follows, sees 100 behind B and issues its final vote for B.
3. The election of the heavier voter times out and its backlog rolls B back.
4. The heavier voter receives A first and votes for it.

A now has the 60 of the heavier voter and B the 40 of the lighter one, cast as a final vote. Neither reaches quorum, and the heavier voter never returns to B: by rule 3 its election stays with the heavier block, which its own vote makes A, although B is the only block that could still be confirmed. Without the rollback the same two voters always settle, also across restarts and election timeouts (`observer-no-dead-end`, `observer-live`, `observer-restart`, `observer-restart-live`).

The node's backlog also leaves a block alone while votes for it are cached or the scheduler holds it, which the model does not track. The step stands for a node that stayed saturated for long enough that neither applies.

### What gets a root out

- Weight moving away from the representatives bound to the other block, to representatives that can still vote for the favoured one. A node counts a change of representative as soon as the block is in its ledger, and the table for k then applies to what is left. With 35 bound, 19 or more moved away leave 16 or less and every node confirms (`bound-away-19-settles`, `bound-three-20-settles`), also across a rollback (`bound-away-rollback`). 18 moved leave 17 and the lottery (`bound-away-18-dead-end`, `bound-away-2-ordering`, `bound-three-18-dead-end`), 1 moved leaves 34 and nothing (`bound-away-1-stuck`). Weight that leaves for a representative that never votes frees nothing, however much of it goes, because the favoured block needs a delta of final votes as well as the lead (`bound-gone-stuck`).
- The order in which an election tallies votes, when k is 33 or less (`bound-30-ordering`).
- Weight that was offline coming back, when k is 16 or less. Above that it does not settle the root; the next section has the cases.
- Outside the model: the operator of a bound representative removing the final vote record of that root.

The same rule cuts the other way. Weight moving toward a bound representative stops a root that would have settled (`bound-toward-1`). It can also leave the block cemented at the node that decided before it had the change block and out of reach for the node that has it, which counts 66 of final votes at most (`bound-toward-18`).

### Weight that comes back online

`MC_Returning` adds 15 of weight that was offline during the split and returns. The two running nodes had stopped counting it as online, so before it returns their delta is 56, 67% of the 85 they see. The returning weight counts as online as soon as a node hears its vote, and delta rises to 67 in the same step.

| k | Before the return | After the return | Checks |
|---|---|---|---|
| 16 | A has 69 of final votes but leads by 53, short of 56, unless an election tallies them before the vote for B. | A reaches 84 and leads by 68 against a delta of 67. Every node confirms. | `returning-16-settles`, `returning-16-live` |
| 30 | A has 55 of final votes, one short of 56. | A can reach 70 against a delta of 67, but only in an election that has not recorded the 30 for B. In the trace of `returning-30-dead-end` the two running nodes get there and the returning one does not: it holds 70 of final votes for A and never confirms. | `returning-30-dead-end`, `returning-30-ordering` |
| 35 | A has 50 of final votes, 6 short of 56. | The returning 15 would have covered that, but delta has risen to 67 with them and A can reach only 65. Nothing is ever cemented. With delta held at 56, a node does cement A. | `returning-35-stuck`, `returning-35-fixed` |

Weight coming back online settles a split only while the weight bound to the other block is small.

### Only chains built on the unconfirmed block are affected

In `MC_Dependencies` a forked send can no longer be confirmed. The unrelated honest account is always confirmed (`dependencies-honest`). The account that received the send before it was cemented is not: its receive is rolled back at the node that held it when that node's election moves to the other send, no ledger can take it again, and it is neither cemented nor ruled out (`dependencies-careless`). An honest owner never signs that receive, so its chain keeps working.

`MC_ForkedSend` gets to the same place from nothing, with three voters and the receive released while the two sends compete. No two nodes cement different blocks on the way (`forked-send-safety`). The final votes of two voters can split between the sends; every ledger then holds the send that was not received, nothing is cemented, and no ledger can take the receive (`forked-send-receive`).

### An amount in transit votes for nobody

A send takes its amount from the sender's representative as soon as it is in a ledger, and the receive gives it to the receiver's representative later. Delta stays at 67% of the trended weight in between. With 34 in transit the ledgers that hold the send add up to 66, one short of delta: the send cannot be confirmed by the weight it leaves behind, nothing else can be confirmed either, and an honest receiver waits for the send to be cemented before it signs the receive (`pending-34-halts`). That takes seven steps, no fork and no fault, with every owner and representative honest, online and voting. With 33 in transit everything settles (`pending-33-settles`, `pending-33-live`).

Two things get it out: a receive released before the send is cemented (`pending-34-careless`), or the trended weight following the online weight down (`pending-34-trend`), which takes the node more than a week and does not happen while the online weight is under the minimum (`pending-34-floor`). The threshold is not 34 as such. A send halts confirmation when the weight that still votes after it is less than delta, so with part of the weight offline a smaller amount does it.

Next to a fork, a send and an early receive move weight the way a change block does, and 34 of it break agreement (`pending-fork-34-early`, against `pending-fork-33-safety`). With a receiver that waits no amount does (`pending-fork-34-honest`): the receive needs the send cemented, and weight that has only left a ledger cannot give two quorums. Receiving only cemented sends protects agreement, and it is also what turns a large send into a halt.

This is the model's reading of two node rules, the weights in `ledger::weight` and wallets receiving only cemented sends. It has not been tried on a node.

### The quorum delta is only as good as the trended weight

`MC_Partition` separates two voters of 50 each.

| Minimum online weight | Trended weight at the start | What follows | Check |
|---|---|---|---|
| 60 | 100 | Neither side confirms alone. | `partition-history` |
| 60 | none | Each side confirms its own block: delta falls to 67% of the minimum, 40. | `partition-no-history` |
| 77 | none | Neither side confirms alone: 67% of the minimum is more than half of the weight. | `partition-high-minimum` |
| 50 | 100 | Each side confirms its own block once its trended weight has followed its online weight down to 50. | `partition-low-minimum` |

Delta never falls below 67% of the minimum. Agreement under a partition therefore needs twice that to exceed the weight that can vote, or every node to keep a trended weight from before the partition. The model lets the trended weight move in one step; in the node it is the median of two weeks of samples.

`MC_Offline` is the other side of the same rule: with 40 of the weight delegated to a representative that never votes, the remaining 60 confirm nothing until the trended weight has followed the online weight down (`offline-recovers`, `offline-live`), and never if 60 is under the minimum (`offline-halts`).

A change block takes weight out of the voting set the same way. With 34 leaving for a representative that never votes, the change block cannot be confirmed by the weight it leaves behind and neither can anything else (`leaving-34-halts`, against `leaving-33-settles`), until the trended weight follows (`leaving-34-trend`, `leaving-34-floor`). Unlike the sender of a large amount, the owner can undo it alone: a second change block on top of the first goes into the ledgers unconfirmed and brings the weight back (`leaving-34-undone`).

Weight that arrives from a representative that never votes is where delta moving with the online weight helps. With voters of 31 and 14 and a trended weight of 45, a fixed delta of 30 lets 35 arriving at the second voter break agreement: one voter confirms alone in a ledger without the change block, the other in a ledger with it (`arriving-35-static`). With the online weight tracked, the ledger that counts the new weight also counts a higher online weight, and agreement holds (`arriving-35-dynamic`). It stops helping when a node's online set lacks the other voter (`arriving-35-unseen`) or when more arrives than was online (`arriving-55-dynamic`).

### Elections have to end before a silent representative stops counting

A tally weighs every vote an election has recorded with the ledger weight of its representative, whether or not the node still counts that representative as online. Delta comes from the weight the node does count. Rule 9 keeps the two in step: an election ends after five minutes at most (`election::time_to_live`) and a representative counts for ten minutes after its last vote reached an election (`online_reps::trim`, twice `weight_interval`), so the weight behind every recorded vote is part of delta.

`MC_Byzantine` shows what that is worth. The byzantine representative has been away for long enough that the trended weight is the honest weight alone. It returns, gives each of the two honest voters a final vote for a different block and falls silent again. With rule 9 its weight counts towards delta for as long as its votes count, and 33 of it break nothing (`byzantine-33-absent`), also when an election times out, the representative drops out and the election starts again (`byzantine-33-expiring`). Without rule 9, 14 are enough: each honest voter holds 43 and sees 57 behind its own block against a delta of 57, which is 67% of the 86 that remain online (`byzantine-14-stale`). With 13 the same adds up to 57 against 58 (`byzantine-13-stale`).

Only the order of the two timers keeps the byzantine bound at 34 here. If an election could outlive the time a silent representative stays counted, a representative with about 14.5% of the weight (34 / 2.34) could make two halves of the honest weight cement different blocks. It would have to stay away for more than a week first, since the trended weight is a median of two weeks, and the two halves would have to miss each other's votes in the meantime.

### Weight that moves during a fork

`MC_Redelegation` moves a balance from one voter to the other with a change block while another account has two blocks at a root. A node that has the change block counts the balance for the new representative, a node that has not counts it for the old one. The owner of the balance signs one valid block and nothing else.

With 34 of the weight moving, each voter reaches quorum alone in its own view and the two cement different blocks (`redelegation-34`); with 33 they cannot, also across an election timeout and a backlog rollback (`redelegation-33-safety`, `redelegation-rollback`). What matters is that the weight moves between the two decisions, not that the change block is unconfirmed: a voter that has cemented the change block and one that has not differ in the same way.

Far below 34, moving weight costs liveness. Two honest voters with fixed weights never split their final votes (`observer-safety`). With 33 moving they do (`redelegation-33-split`): one ledger weighs them 34 and 66, the other 67 and 33, so each sees the other as the heavier one and moves to the other's block. The other's first vote for that block is still in its ballot, so it sees 100 behind the block and issues its final vote. The two final votes name different blocks and the two voters reach a dead end (`redelegation-33-stuck`).

The threshold for that is the weight that makes two ledgers disagree about which voter is heavier: more than half of their difference, or exactly half where the hash order breaks the tie. Between voters of 60 and 40 it is 10 (`redelegation-10-split`, against `redelegation-9-no-split` and `redelegation-9-live`), between 51 and 49 it is 1 (`redelegation-1-split`).

One node can also decide alone and leave the other behind (`redelegation-33-lone`). The first voter holds 67 in a ledger without the change block and cements A on its own vote. The second holds 66 once it has the change block, has voted for B and stays there, because its own vote outweighs the final vote of the first. `Agreement` holds, and the second node never cements anything at the root.

### A fork whose blocks carry the balance

The cheapest way to move weight during a fork is for the forked account to hold it. In `MC_WeightedFork` one account signs two change blocks at a root, each naming a different voter. A node counts the balance for the voter named by the block in its ledger, and its weights move when its election switches to the other block.

For agreement this is `MC_Redelegation` again at a hundredth of the cost: 33 hold and 34 break it, with two voters and with three (`weighted-33-safety`, `weighted-34-agreement`, `weighted-three-safety`, `weighted-three-34`). Next to a byzantine representative the two add up. Byzantine weight plus the weight that two ledgers count for different representatives has to stay under 34: 17 and 17 break agreement and so do 33 and 1, while 17 and 16 or 32 and 1 do not (`weighted-byz-17-17`, `weighted-byz-33-1`, `weighted-byz-17-16`, `weighted-byz-32-1`).

It also gives a dead end that no final vote led to (`weighted-20-frozen`, `weighted-three-frozen`). With voters of 40 each and 20 on the account, each voter holds the block that names itself, so each ledger makes its own block the heavier one, 60 against 40. Nobody switches, nobody reaches quorum and no final vote is ever cast, so removing final vote records would not help. It takes a balance larger than the difference between the two camps: with 5 between voters of 55 and 40 the root always settles (`weighted-5-settles`, `weighted-5-live`).

When the blocks arrive the other way round, each voter starts on the block that names the other one. Each election then switches, the switch moves the balance, and each voter votes for the block it switched to. The other's first vote for that block is still in its ballot, so the voter sees 100 behind it and issues its final vote. The two final votes name different blocks (`weighted-20-split`).

### How often a fork ends stuck depends on how few voters make a quorum

`MC_Weights` puts numbers on the split of final votes: the share of random runs that end with a node that never cements, for different ways of holding the same weight.

- Few voters holding a quorum is the bad case. Where two or three voters reach delta between them, 0.5% to 1.5% of the runs end stuck (`equal-3`, `equal-4`, `large-34-33`). Where it takes seven or more, at most two runs in 15,000 do (`equal-12`, `large-34`, `large-20`, `large-17`, `large-16`).
- One large voter among small ones does little: a voter of 34% next to eleven of 6% left no run stuck (`large-34`). A second large voter changes that (`large-34-33`), and most of its stuck runs are stuck for good, with more than a third of the weight bound to each block.
- One final vote can be enough. With four voters of 25%, half of the stuck runs have final votes for one block only (`equal-4`, `only-4`): one voter issued its final vote and the other three then settled on the other block, which leads by 50 where quorum needs 67. An election in that state shows a total above delta and too few final votes.
- Small voters still split their final votes, in about 0.1% of the runs with twelve or twenty equal ones, but the smaller side stays under the 16.5% that can block and every such run settled (`equal-12`, `twenty-equal`).
- The rate follows the weights, not the number of nodes. Three voters holding everything end stuck about as often among three, twelve and twenty nodes (`only-3`, `equal-3`, `twenty-3`).
- With a node's own steps five times as likely, every line ends stuck more often: about twice as often where few voters make a quorum, and many times as often where the rate was near zero (`capped-16` goes from 1 run in 15,040 to 20 in 10,048). The order of the lines stays much the same. Twelve equal voters then end stuck in 5 runs of 10,048, so spreading the weight lowers the rate and does not remove it.

### A hold before the final vote works when it outlasts the votes in flight

`FinalHold` makes a voter wait with its final vote until the lead it saw has stood for a number of its own steps. Measured against the delivery of a vote, a hold of one step under even odds lasts about as long as one vote takes to arrive, and under own steps 20 times as likely only a twentieth of that.

- Long against the delivery of votes, the hold removes nearly all stuck runs: four voters of 25% go from 1.489% to 0.380% at 1 step, 0.010% at 4 and none in 30,016 at 8 (`only-4`), three voters from 0.726% to none (`only-3`).
- Short against it, the hold does little: with own steps 20 times as likely, 16 steps (about 0.8 of a delivery) only halve the rate, 3.075% to 1.438% for `only-4`.
- What a hold in the node would have to outlast is the time from a representative changing its vote to other nodes counting it. Today that is the wait for its next vote broadcast (`vote_broadcast_interval`, 15 seconds on the live network) and the cooldown on its next vote in each ballot (1 to 15 seconds by representative tier) on top of propagation.

### Votes that keep their block until the election starts again

`StickyVote` takes the stale view out of the question: a vote that other nodes have counted is still the voter's vote until its election starts again.

- It holds up where the hold alone does not. With elections lasting 20 times as long as a vote takes to arrive, 0.040% and 0.070% of the runs end stuck (`only-3`, `only-4`), and 0.017% and 0.058% with own steps 20 times as likely. Four voters among twelve nodes with own steps five times as likely go from 2.936% to 0.050% (`equal-4`).
- The longer elections last against the delivery of votes, the better it works: at 100 times, 1 run in 30,016 ends stuck for `only-3` and 2 for `only-4`, and with a hold of 2 as well, none.
- The cost is restarts. Both blocks are released at once, and 88% to 89% of the runs with four voters and 75% to 77% with three settled only after a voter's election started again, which in the node would come after up to five minutes. A fork where one block reaches most voters first was not measured.

Neither rule was model-checked: the random runs say how often a split happens with them, not that it cannot.

## Reading the evidence

TLC explores every reachable state of each scenario, so "holds" is a statement about that scenario and its bounds: two to four voters, one contested root, `MaxTs` non-final votes per voter and root, and the fault budget given. It is not a proof for larger networks.

The model allows every ordering of messages. A trace shows that an ordering leads somewhere, not how likely the network is to produce it.

The random runs do not close that gap. They give every possible step the same chance, which is one way of ordering messages among many and not the timing of a network: with a node's own steps made five times as likely, the same weights end stuck at least twice as often. The comparison between weight distributions holds under both; the percentages are not rates to expect from the network.

## Adding a scenario

A scenario module extends `NanoConsensus` and defines the accounts with their starting balances and representatives, how each owner behaves, and every block that can ever be signed, forks included. Its configuration binds those definitions and the bounds to the constants of the model. A scenario that starts from a state other than the empty one defines its own initial predicate, as `MC_Bound` does. Lines in `checks.txt` then name the properties to check and the outcome to expect.

A scenario for random runs also defines `MC_Record`, which prints `<<"run", "<outcome>">>` in the state that no step leads out of, as `MC_Weights` does. `simulate.sh` adds it to the configuration and counts the outcomes; those that start with "stuck" are added up.
