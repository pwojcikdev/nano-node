----------------------------- MODULE MC_Weights -----------------------------
(***************************************************************************)
(* One account signs two blocks at the same root.  Up to twenty honest     *)
(* voters stay online and hold all the weight.  A check or a simulation    *)
(* sets how it is split: voter i holds Wi, or Rest where Wi is left at     *)
(* zero.  Weights are in thousandths, which keeps uneven splits whole.     *)
(*                                                                         *)
(* simulate.sh walks random runs of this scenario and MC_Record reports    *)
(* how each of them ends.  With the what-if StickyVote on, an election     *)
(* lasts about Lifetime times as long as a vote takes to arrive.           *)
(***************************************************************************)
EXTENDS NanoConsensus

CONSTANTS n1, n2, n3, n4, n5, n6, n7, n8, n9, n10,
          n11, n12, n13, n14, n15, n16, n17, n18, n19, n20,
          Count,    \* How many of the nodes take part
          W1, W2, W3, W4, W5, W6, W7, W8, W9, W10,
          W11, W12, W13, W14, W15, W16, W17, W18, W19, W20,    \* Weight of each voter, out of 1000
          Rest,     \* Weight of every voter whose own is left at zero
          Boost,    \* How many times likelier a random run picks a node's own step than a delivery
          Lifetime  \* How many times likelier a random run picks a delivery than the restart of an election

MC_AllNodes == <<n1, n2, n3, n4, n5, n6, n7, n8, n9, n10,
                 n11, n12, n13, n14, n15, n16, n17, n18, n19, n20>>
MC_OwnWeights == <<W1, W2, W3, W4, W5, W6, W7, W8, W9, W10,
                   W11, W12, W13, W14, W15, W16, W17, W18, W19, W20>>

MC_Nodes == {MC_AllNodes[i] : i \in 1..Count}
MC_Weight(i) == IF MC_OwnWeights[i] = 0 THEN Rest ELSE MC_OwnWeights[i]

\* Account 0 signs the two blocks, account i holds the weight of voter i
MC_BlockDef ==
    [A |-> [acct |-> 0, prev |-> NoBlock, kind |-> "change", link |-> NoBlock, rep |-> n1, bal |-> 0],
     B |-> [acct |-> 0, prev |-> NoBlock, kind |-> "change", link |-> NoBlock, rep |-> n2, bal |-> 0]]

MC_HashRank == [A |-> 1, B |-> 2]

MC_InitBalance == [a \in 0..Count |-> IF a = 0 THEN 0 ELSE MC_Weight(a)]
MC_InitRep == [a \in 0..Count |-> IF a = 0 THEN n1 ELSE MC_AllNodes[a]]
MC_Owner == [a \in 0..Count |-> IF a = 0 THEN "byzantine" ELSE "honest"]

MC_Faults == [expire |-> 0, crash |-> 0, rollback |-> 0, evict |-> 0]

ASSUME SumOver(1..Count, [i \in 1..Count |-> MC_Weight(i)]) = InitTrended

-----------------------------------------------------------------------------
(* Random runs *)

\* A step a node takes on its own
MC_Own(n) ==
    \/ \E b \in Blocks : StartElection(n, b) \/ ProcessFinal(n, b) \/ ReplyFinal(n, b)
    \/ \E r \in Roots : Reevaluate(n, r) \/ VoteNormal(n, r) \/ Hold(n, r)

\* A block or a vote reaches a node
MC_Delivery(n) ==
    \/ \E b \in Blocks : ReceiveBlock(n, b)
    \/ \E v \in VoteType : ReceiveHonestVote(n, v)

\* Every step this scenario has.  A random run picks evenly among the steps that are possible, so copies of a step make
\* it likelier: Boost times as many of a node's own steps as of deliveries, Lifetime times as many deliveries as restarts
MC_Next ==
    \/ \E copy \in 1..(Boost * Lifetime) : \E n \in Nodes : MC_Own(n)
    \/ \E copy \in 1..Lifetime : \E n \in Nodes : MC_Delivery(n)
    \/ \E n \in Nodes : \E r \in Roots : Restart(n, r)

MC_Spec == Init /\ [][MC_Next]_vars

\* The same steps without the copies
MC_AnyStep == \E n \in Nodes : MC_Own(n) \/ MC_Delivery(n) \/ \E r \in Roots : Restart(n, r)

\* Weight of the voters whose final vote is on record for the block
MC_Final(b) ==
    SumW({[rep |-> n, w |-> StaticWeight[n]] : n \in {m \in Voters : b \in FinalVotesOf(m, RootOf[b])}})

\* A voter cast a second non-final vote, which it does only for another block.  With StickyVote that takes a restart
MC_Changed == \E n \in Voters : Cardinality(OwnNormal(n, RootOf["A"])) > 1

\* How a run ended, once no step is left
MC_Outcome ==
    LET both == MC_Final("A") > 0 /\ MC_Final("B") > 0
        none == MC_Final("A") = 0 /\ MC_Final("B") = 0
    IN  IF AllSettled THEN (IF both THEN "settled after a split" ELSE IF MC_Changed THEN "settled, a vote changed" ELSE "settled")
        ELSE IF Exhausted THEN "cut short"
        ELSE IF ~EveryRootWinnable THEN "stuck for good"
        ELSE IF both THEN "stuck, both sides final"
        ELSE IF none THEN "stuck, no final vote"
        ELSE "stuck, one side final"

\* One line per run, printed in the state that no step leads out of
MC_Record == IF ENABLED MC_AnyStep THEN TRUE ELSE PrintT(<<"run", MC_Outcome>>)

=============================================================================
