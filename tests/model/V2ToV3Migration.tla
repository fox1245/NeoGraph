------------------------- MODULE V2ToV3Migration -------------------------
(* Bounded design model for Record Format v3 v2-to-v3 per-stream seeding
   (design doc sections 8.2, 9.1, and 10 Slice 9b/10c).

   Models all three durable stream families seeded lazily on first v3 write:
     1. Run stream      (sequence continues at v2_seq + 1; fence check on migrate)
     2. Relation stream (epoch continues at v2_epoch + 1; attach ordinal & budget carry over)
     3. Lineage stream  (sequence = 1; head chains from v2 head id; budget & v2 gens preserved)

   Also models:
     - Concurrent racing writers (w1, w2) attempting first v3 write or fence bump
     - Stale older v2 binary protected by Slice G triggers
     - Arbitrary crash points wiping uncommitted transaction state
     - Equivalence checks between authoritative physical state and V3MixedReader

   Switches (all TRUE in the clean protocol; each FALSE defines one §9.1 mutant):
     AtomicRetire        : write segment and v3 ref (with from_v2=TRUE) in one tx, checked by CAS
     KeepV2Head          : never delete v2 head rows (preserves ON DELETE CASCADE history)
     EnforceOlderGuard   : older v2 binary writes blocked once v3 ref exists
     CheckFenceOnMigrate : validate expected_fence against v2 head fence before migrating
     SeedRelFromV2       : relation seeding initializes epoch, attach, open, and budget from v2
     SeedLinFromV2       : lineage seeding initializes budget and predecessor chain from v2
*)
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS
    AtomicRetire,
    KeepV2Head,
    EnforceOlderGuard,
    CheckFenceOnMigrate,
    SeedRelFromV2,
    SeedLinFromV2

ASSUME /\ AtomicRetire \in BOOLEAN
       /\ KeepV2Head \in BOOLEAN
       /\ EnforceOlderGuard \in BOOLEAN
       /\ CheckFenceOnMigrate \in BOOLEAN
       /\ SeedRelFromV2 \in BOOLEAN
       /\ SeedLinFromV2 \in BOOLEAN

Writers == {1, 2}
BudgetCap == 20
ChildCost == 10

VARIABLES
    \* Legacy v2 state (TRUE = head row exists; cascade removes history if deleted)
    v2RunHead,          \* [present, seq, fence, historyPresent]
    v2RelHead,          \* [present, epoch, nextAttach, openCount, committed]
    v2LinHead,          \* [present, headId, budgetSpent, gensPresent]
    v2WritesAfterV3,    \* count of illegal older-binary mutations after v3 ref existed

    \* Format v3 refs & segments
    v3RunRef,           \* [present, seq, fence, fromV2]
    v3RunSegSeqs,       \* set of written run segment sequences
    v3RelRef,           \* [present, epoch, fromV2]
    v3RelSegs,          \* sequence of deltas / snapshots: <<epoch, attach, open, committed>>
    v3LinRef,           \* [present, seq, headId, predV2HeadId, fromV2]
    v3LinSegs,          \* sequence of [headId, budgetSpent, gen]

    \* Concurrency & crash tracking
    writerPc,           \* [w \in Writers -> {"idle", "staged", "done"}]
    writerTarget,       \* [w \in Writers -> {"none", "run_takeover", "run_step", "rel_spawn", "lin_fork"}]
    writerSnap,         \* snapshot captured before tx acquire
    logicalFence,       \* highest committed fence
    logicalBudgetSpent, \* cumulative budget debited against BudgetCap (started at ChildCost = 10)
    logicalNextAttach,  \* monotonic next attach ordinal (started at 2)
    leakedPartialV3     \* TRUE if crash left partial non-atomic v3 state

vars == <<
    v2RunHead, v2RelHead, v2LinHead, v2WritesAfterV3,
    v3RunRef, v3RunSegSeqs, v3RelRef, v3RelSegs, v3LinRef, v3LinSegs,
    writerPc, writerTarget, writerSnap,
    logicalFence, logicalBudgetSpent, logicalNextAttach, leakedPartialV3
>>

TypeOK ==
    /\ v2RunHead.present \in BOOLEAN
    /\ v2RunHead.seq \in 1..8
    /\ v2RunHead.fence \in 1..5
    /\ v2RunHead.historyPresent \in BOOLEAN
    /\ v2RelHead.present \in BOOLEAN
    /\ v2RelHead.epoch \in 1..6
    /\ v2RelHead.nextAttach \in 1..6
    /\ v2RelHead.openCount \in 0..5
    /\ v2RelHead.committed \in 0..40
    /\ v2LinHead.present \in BOOLEAN
    /\ v2LinHead.headId \in 1..6
    /\ v2LinHead.budgetSpent \in 0..40
    /\ v2LinHead.gensPresent \in BOOLEAN
    /\ v2WritesAfterV3 \in 0..3
    /\ v3RunRef.present \in BOOLEAN
    /\ v3RunRef.fromV2 \in BOOLEAN
    /\ v3RelRef.present \in BOOLEAN
    /\ v3RelRef.fromV2 \in BOOLEAN
    /\ v3LinRef.present \in BOOLEAN
    /\ v3LinRef.fromV2 \in BOOLEAN
    /\ logicalFence \in 1..5
    /\ logicalBudgetSpent \in 0..40
    /\ logicalNextAttach \in 1..6
    /\ leakedPartialV3 \in BOOLEAN

Init ==
    \* Stream starts purely in Format v2 with prior durable history
    /\ v2RunHead = [present |-> TRUE, seq |-> 2, fence |-> 1, historyPresent |-> TRUE]
    /\ v2RelHead = [present |-> TRUE, epoch |-> 1, nextAttach |-> 2, openCount |-> 1, committed |-> ChildCost]
    /\ v2LinHead = [present |-> TRUE, headId |-> 1, budgetSpent |-> ChildCost, gensPresent |-> TRUE]
    /\ v2WritesAfterV3 = 0
    /\ v3RunRef = [present |-> FALSE, seq |-> 0, fence |-> 0, fromV2 |-> FALSE]
    /\ v3RunSegSeqs = {}
    /\ v3RelRef = [present |-> FALSE, epoch |-> 0, fromV2 |-> FALSE]
    /\ v3RelSegs = <<>>
    /\ v3LinRef = [present |-> FALSE, seq |-> 0, headId |-> 0, predV2HeadId |-> 0, fromV2 |-> FALSE]
    /\ v3LinSegs = <<>>
    /\ writerPc = [w \in Writers |-> "idle"]
    /\ writerTarget = [w \in Writers |-> "none"]
    /\ writerSnap = [w \in Writers |->
        [runSeq |-> 0, runFence |-> 0, runIsV3 |-> FALSE,
         relEpoch |-> 0, relAttach |-> 0, relOpen |-> 0, relCommitted |-> 0, relIsV3 |-> FALSE,
         linHead |-> 0, linSpent |-> 0, linIsV3 |-> FALSE]]
    /\ logicalFence = 1
    /\ logicalBudgetSpent = ChildCost
    /\ logicalNextAttach = 2
    /\ leakedPartialV3 = FALSE

\* Helper: active reader view of each stream under mixed v2/v3 routing
EffectiveRel ==
    IF v3RelRef.present /\ Len(v3RelSegs) > 0 THEN v3RelSegs[Len(v3RelSegs)]
    ELSE [epoch |-> v2RelHead.epoch, nextAttach |-> v2RelHead.nextAttach,
          openCount |-> v2RelHead.openCount, committed |-> v2RelHead.committed]

EffectiveLinSpent ==
    IF v3LinRef.present /\ Len(v3LinSegs) > 0 THEN v3LinSegs[Len(v3LinSegs)].budgetSpent
    ELSE v2LinHead.budgetSpent

\* Pre-transaction snapshot / request captured by writer w
BeginSeedWrite(w, target) ==
    /\ writerPc[w] = "idle"
    /\ \/ (target = "run_step" /\ ~v3RunRef.present /\ v2RunHead.seq < 5)
       \/ (target = "run_takeover" /\ logicalFence < 3)
       \/ (target = "rel_spawn" /\ EffectiveRel.nextAttach < 5 /\ EffectiveRel.committed + ChildCost <= BudgetCap)
       \/ (target = "lin_fork" /\ EffectiveLinSpent + ChildCost <= BudgetCap /\ Len(v3LinSegs) < 3)
    /\ LET curFence == IF v3RunRef.present THEN v3RunRef.fence ELSE v2RunHead.fence
           curSeq == IF v3RunRef.present THEN v3RunRef.seq ELSE v2RunHead.seq
           candFences == IF target = "run_step" THEN 1..curFence ELSE {curFence}
       IN \E reqFence \in candFences :
            /\ writerPc' = [writerPc EXCEPT ![w] = "staged"]
            /\ writerTarget' = [writerTarget EXCEPT ![w] = target]
            /\ writerSnap' = [writerSnap EXCEPT ![w] =
                [runSeq |-> curSeq,
                 runFence |-> reqFence,
                 runIsV3 |-> v3RunRef.present,
                 relEpoch |-> EffectiveRel.epoch,
                 relAttach |-> EffectiveRel.nextAttach,
                 relOpen |-> EffectiveRel.openCount,
                 relCommitted |-> EffectiveRel.committed,
                 relIsV3 |-> v3RelRef.present,
                 linHead |-> IF v3LinRef.present THEN v3LinRef.headId ELSE v2LinHead.headId,
                 linSpent |-> EffectiveLinSpent,
                 linIsV3 |-> v3LinRef.present]]
    /\ UNCHANGED <<v2RunHead, v2RelHead, v2LinHead, v2WritesAfterV3,
                   v3RunRef, v3RunSegSeqs, v3RelRef, v3RelSegs, v3LinRef, v3LinSegs,
                   logicalFence, logicalBudgetSpent, logicalNextAttach, leakedPartialV3>>

\* Non-atomic failure mode mutant: writes v3 segment or ref without completing migration atomically
NonAtomicRunLeak(w) ==
    /\ ~AtomicRetire
    /\ writerPc[w] = "staged"
    /\ writerTarget[w] = "run_step"
    /\ ~v3RunRef.present
    /\ v3RunSegSeqs' = v3RunSegSeqs \cup {writerSnap[w].runSeq + 1}
    /\ leakedPartialV3' = TRUE
    /\ writerPc' = [writerPc EXCEPT ![w] = "idle"]
    /\ writerTarget' = [writerTarget EXCEPT ![w] = "none"]
    /\ UNCHANGED <<v2RunHead, v2RelHead, v2LinHead, v2WritesAfterV3,
                   v3RunRef, v3RelRef, v3RelSegs, v3LinRef, v3LinSegs,
                   writerSnap, logicalFence, logicalBudgetSpent, logicalNextAttach>>

\* Commit a run step (or seeding run write) under v3
CommitRunStep(w) ==
    /\ writerPc[w] = "staged"
    /\ writerTarget[w] = "run_step"
    /\ LET snap == writerSnap[w]
           curFence == IF v3RunRef.present THEN v3RunRef.fence ELSE v2RunHead.fence
           curSeq == IF v3RunRef.present THEN v3RunRef.seq ELSE v2RunHead.seq
           curIsV3 == v3RunRef.present
       IN
       /\ curIsV3 = snap.runIsV3
       /\ curSeq = snap.runSeq
       /\ IF CheckFenceOnMigrate THEN snap.runFence = curFence ELSE TRUE
       /\ v3RunRef' = [present |-> TRUE, seq |-> snap.runSeq + 1, fence |-> snap.runFence,
                       fromV2 |-> IF v3RunRef.present THEN v3RunRef.fromV2 ELSE TRUE]
       /\ v3RunSegSeqs' = v3RunSegSeqs \cup {snap.runSeq + 1}
       /\ IF KeepV2Head THEN UNCHANGED v2RunHead
          ELSE v2RunHead' = [v2RunHead EXCEPT !.present = FALSE, !.historyPresent = FALSE]
       /\ writerPc' = [writerPc EXCEPT ![w] = "done"]
       /\ writerTarget' = [writerTarget EXCEPT ![w] = "none"]
       /\ UNCHANGED <<v2RelHead, v2LinHead, v2WritesAfterV3, v3RelRef, v3RelSegs,
                      v3LinRef, v3LinSegs, writerSnap, logicalFence,
                      logicalBudgetSpent, logicalNextAttach, leakedPartialV3>>

\* Concurrent takeover bumps the active run's fence (on v2 if unseeded, or v3 if seeded)
CommitTakeover(w) ==
    /\ writerPc[w] = "staged"
    /\ writerTarget[w] = "run_takeover"
    /\ LET snap == writerSnap[w]
           curFence == IF v3RunRef.present THEN v3RunRef.fence ELSE v2RunHead.fence
       IN
       /\ snap.runFence = curFence
       /\ logicalFence' = curFence + 1
       /\ IF v3RunRef.present THEN
             /\ v3RunRef' = [v3RunRef EXCEPT !.seq = v3RunRef.seq + 1, !.fence = curFence + 1]
             /\ v3RunSegSeqs' = v3RunSegSeqs \cup {v3RunRef.seq + 1}
             /\ UNCHANGED v2RunHead
          ELSE
             \* Takeover performed before v3 migration OR migrating at takeover: model v2 takeover bumping fence
             /\ v2RunHead' = [v2RunHead EXCEPT !.seq = v2RunHead.seq + 1, !.fence = curFence + 1]
             /\ UNCHANGED <<v3RunRef, v3RunSegSeqs>>
       /\ writerPc' = [writerPc EXCEPT ![w] = "done"]
       /\ writerTarget' = [writerTarget EXCEPT ![w] = "none"]
       /\ UNCHANGED <<v2RelHead, v2LinHead, v2WritesAfterV3, v3RelRef, v3RelSegs,
                      v3LinRef, v3LinSegs, writerSnap, logicalBudgetSpent,
                      logicalNextAttach, leakedPartialV3>>

\* Spawn child on relation stream (seeding v2 relation head on first v3 write)
CommitRelSpawn(w) ==
    /\ writerPc[w] = "staged"
    /\ writerTarget[w] = "rel_spawn"
    /\ LET snap == writerSnap[w]
           baseEpoch == IF SeedRelFromV2 \/ v3RelRef.present THEN snap.relEpoch ELSE 0
           baseAttach == IF SeedRelFromV2 \/ v3RelRef.present THEN snap.relAttach ELSE 1
           baseOpen == IF SeedRelFromV2 \/ v3RelRef.present THEN snap.relOpen ELSE 0
           baseComm == IF SeedRelFromV2 \/ v3RelRef.present THEN snap.relCommitted ELSE 0
           nextE == baseEpoch + 1
       IN
       \* Serialize against concurrent relation writers (ref CAS / BEGIN IMMEDIATE)
       /\ v3RelRef.present = snap.relIsV3
       /\ EffectiveRel.epoch = snap.relEpoch
       /\ v3RelRef' = [present |-> TRUE, epoch |-> nextE,
                       fromV2 |-> IF v3RelRef.present THEN v3RelRef.fromV2 ELSE TRUE]
       /\ v3RelSegs' = Append(v3RelSegs,
                              [epoch |-> nextE,
                               nextAttach |-> baseAttach + 1,
                               openCount |-> baseOpen + 1,
                               committed |-> baseComm + ChildCost])
       /\ logicalNextAttach' = logicalNextAttach + 1
       /\ IF KeepV2Head THEN UNCHANGED v2RelHead
          ELSE v2RelHead' = [v2RelHead EXCEPT !.present = FALSE]
       /\ writerPc' = [writerPc EXCEPT ![w] = "done"]
       /\ writerTarget' = [writerTarget EXCEPT ![w] = "none"]
       /\ UNCHANGED <<v2RunHead, v2LinHead, v2WritesAfterV3, v3RunRef, v3RunSegSeqs,
                      v3LinRef, v3LinSegs, writerSnap, logicalFence,
                      logicalBudgetSpent, leakedPartialV3>>

\* Fork / budget spend on lineage stream (seeding v2 lineage on first v3 write)
CommitLinFork(w) ==
    /\ writerPc[w] = "staged"
    /\ writerTarget[w] = "lin_fork"
    /\ LET snap == writerSnap[w]
           baseSpent == IF SeedLinFromV2 \/ v3LinRef.present THEN snap.linSpent ELSE 0
           nextSpent == baseSpent + ChildCost
           nextHead == snap.linHead + 1
           nextSeq == IF v3LinRef.present THEN v3LinRef.seq + 1 ELSE 1
           predV2 == IF v3LinRef.present THEN v3LinRef.predV2HeadId ELSE v2LinHead.headId
       IN
       /\ v3LinRef.present = snap.linIsV3
       /\ EffectiveLinSpent = snap.linSpent
       /\ v3LinRef' = [present |-> TRUE, seq |-> nextSeq, headId |-> nextHead,
                       predV2HeadId |-> predV2,
                       fromV2 |-> IF v3LinRef.present THEN v3LinRef.fromV2 ELSE TRUE]
       /\ v3LinSegs' = Append(v3LinSegs,
                              [headId |-> nextHead, budgetSpent |-> nextSpent, gen |-> nextSeq + 1])
       /\ logicalBudgetSpent' = logicalBudgetSpent + ChildCost
       /\ IF KeepV2Head THEN UNCHANGED v2LinHead
          ELSE v2LinHead' = [v2LinHead EXCEPT !.present = FALSE, !.gensPresent = FALSE]
       /\ writerPc' = [writerPc EXCEPT ![w] = "done"]
       /\ writerTarget' = [writerTarget EXCEPT ![w] = "none"]
       /\ UNCHANGED <<v2RunHead, v2RelHead, v2WritesAfterV3, v3RunRef, v3RunSegSeqs,
                      v3RelRef, v3RelSegs, writerSnap, logicalFence,
                      logicalNextAttach, leakedPartialV3>>

\* Older v2 binary attempts to write v2 run head directly (Slice G guard blocks it once v3 ref exists)
OlderBinaryV2Write ==
    /\ ~EnforceOlderGuard
    /\ v3RunRef.present
    /\ v2RunHead.present
    /\ v2WritesAfterV3 < 1
    /\ v2RunHead' = [v2RunHead EXCEPT !.seq = v2RunHead.seq + 1]
    /\ v2WritesAfterV3' = v2WritesAfterV3 + 1
    /\ UNCHANGED <<v2RelHead, v2LinHead, v3RunRef, v3RunSegSeqs, v3RelRef, v3RelSegs,
                   v3LinRef, v3LinSegs, writerPc, writerTarget, writerSnap,
                   logicalFence, logicalBudgetSpent, logicalNextAttach, leakedPartialV3>>

\* Staged tx aborted / crashed before commit (v2 and v3 durable state unaffected if atomic)
CrashOrAbort(w) ==
    /\ writerPc[w] = "staged"
    /\ writerPc' = [writerPc EXCEPT ![w] = "idle"]
    /\ writerTarget' = [writerTarget EXCEPT ![w] = "none"]
    /\ UNCHANGED <<v2RunHead, v2RelHead, v2LinHead, v2WritesAfterV3,
                   v3RunRef, v3RunSegSeqs, v3RelRef, v3RelSegs, v3LinRef, v3LinSegs,
                   writerSnap, logicalFence, logicalBudgetSpent, logicalNextAttach,
                   leakedPartialV3>>

\* Writer can start another operation after finishing one
ResetDone(w) ==
    /\ writerPc[w] = "done"
    /\ writerPc' = [writerPc EXCEPT ![w] = "idle"]
    /\ UNCHANGED <<v2RunHead, v2RelHead, v2LinHead, v2WritesAfterV3,
                   v3RunRef, v3RunSegSeqs, v3RelRef, v3RelSegs, v3LinRef, v3LinSegs,
                   writerTarget, writerSnap, logicalFence, logicalBudgetSpent,
                   logicalNextAttach, leakedPartialV3>>

Next ==
    \/ \E w \in Writers :
         \/ \E t \in {"run_step", "run_takeover", "rel_spawn", "lin_fork"} : BeginSeedWrite(w, t)
         \/ NonAtomicRunLeak(w)
         \/ CommitRunStep(w)
         \/ CommitTakeover(w)
         \/ CommitRelSpawn(w)
         \/ CommitLinFork(w)
         \/ CrashOrAbort(w)
         \/ ResetDone(w)
    \/ OlderBinaryV2Write

Spec == Init /\ [][Next]_vars

\* ---------------------------------------------------------------------------
\* Safety Invariants (§9.1)
\* ---------------------------------------------------------------------------

\* No split-brain v2 writes after v3 migration AND no partial v3 segments ahead of ref
NoFork ==
    /\ v2WritesAfterV3 = 0
    /\ ~leakedPartialV3

\* Every v3 ref migrated from v2 keeps fromV2 = TRUE and has all v3 segment sequences >= first
AtomicRetirement ==
    /\ (v3RunRef.present => v3RunRef.fromV2 /\ v3RunRef.seq \in v3RunSegSeqs)
    /\ (v3RelRef.present => v3RelRef.fromV2 /\ Len(v3RelSegs) >= 1)
    /\ (v3LinRef.present => v3LinRef.fromV2 /\ Len(v3LinSegs) >= 1)

\* Deleting v2 heads cascades history away -> must never happen
HistoryIntact ==
    /\ v2RunHead.present /\ v2RunHead.historyPresent
    /\ v2RelHead.present
    /\ v2LinHead.present /\ v2LinHead.gensPresent

\* Mixed reader agrees with cumulative logical state (fences, lineage chain, relation epochs)
ReadersAgree ==
    /\ (IF v3RunRef.present THEN v3RunRef.fence ELSE v2RunHead.fence) = logicalFence
    /\ (v3LinRef.present => v3LinRef.predV2HeadId = v2LinHead.headId)
    /\ (v3RelRef.present =>
          /\ EffectiveRel.nextAttach = logicalNextAttach
          /\ EffectiveRel.committed = v2RelHead.committed + (Len(v3RelSegs) * ChildCost))

\* Attach ordinals strictly advance from v2 (never reset to 1), and lineage budget never exceeds cap
BudgetAndOrdinalsMonotone ==
    /\ EffectiveRel.nextAttach = logicalNextAttach
    /\ EffectiveRel.nextAttach >= v2RelHead.nextAttach
    /\ EffectiveLinSpent = logicalBudgetSpent
    /\ logicalBudgetSpent <= BudgetCap

=============================================================================
