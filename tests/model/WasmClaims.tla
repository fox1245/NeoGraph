----------------------------- MODULE WasmClaims -----------------------------
(* Bounded design model for the WebAssembly Host v3 transition store claims,
   async await interleaving, and single-bridge-call batching (v3-design §6.5, §9.1).

   Models:
     1. Host authoritative store state (parent run ref + budget, parent relation ref
        + committed child reservation ledger, and latest committed journal chain).
     2. Module-side coroutines validating OUTSIDE the host transaction over async
        snapshot reads, suspending at AwaitInterleave points while another coroutine
        or second host writer mutates host refs, then queuing into pendingQueue.
     3. BridgeBoundary flushing all queued members in ONE commitBatch bridge call
        where the host checks EVERY read-set claim (both moved refs AND read-only
        refs) and applies CAS atomically per member in batch order.

   Switches (all TRUE in the clean protocol; each FALSE defines one §9.1 mutant):
     ClaimsCoverReadOnlyRefs  : claims include read-only refs (relation ref on spend,
                                run ref on child spawn) as well as moved refs
     CheckMovedRefCas         : host enforces CAS (seq, fence) on moved refs
     SingleBridgeCallPerBatch : queued members in one batch flush in 1 bridge call
*)
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS
    ClaimsCoverReadOnlyRefs,
    CheckMovedRefCas,
    SingleBridgeCallPerBatch

ASSUME /\ ClaimsCoverReadOnlyRefs \in BOOLEAN
       /\ CheckMovedRefCas \in BOOLEAN
       /\ SingleBridgeCallPerBatch \in BOOLEAN

InitialBudget == 10
SpendCost     == 6
ChildCost     == 6

Coros == {"spend", "spawn", "takeover", "retry"}

VARIABLES
    \* Host authoritative tables
    hostRunSeq,         \* sequence of parent run ref
    hostRunFence,       \* fence of parent run ref
    hostBudget,         \* remaining parent budget
    hostRelEpoch,       \* epoch of parent relation ref
    hostRelCommitted,   \* permanent child reservation aggregate
    staleWriteOccurred, \* TRUE if a write with writerFence < pre-tx hostRunFence committed
    lostUpdateOccurred, \* TRUE if a write overwrote a moved ref whose pre-tx seq/epoch moved

    \* Module-side coroutine state & async interleaving
    pc,                 \* [c \in Coros -> {"idle", "awaiting", "queued", "done"}]
    snap,               \* snapshot + claims captured during validation
    batchQueue,         \* FIFO sequence of Coros waiting for BridgeBoundary
    inFlight,           \* sequence of Coros currently crossing commitBatch
    bridgeStep,         \* 0: idle, 1: first bridge call of active batch, 2: split call
    batchBridgeCalls,   \* bridge calls emitted for the active batch

    \* History tracking for invariants
    batchesStarted,
    totalBridgeCalls

vars == <<
    hostRunSeq, hostRunFence, hostBudget, hostRelEpoch, hostRelCommitted,
    staleWriteOccurred, lostUpdateOccurred,
    pc, snap, batchQueue, inFlight, bridgeStep, batchBridgeCalls,
    batchesStarted, totalBridgeCalls
>>

TypeOK ==
    /\ hostRunSeq \in 1..6
    /\ hostRunFence \in 1..5
    /\ hostBudget \in 0..InitialBudget
    /\ hostRelEpoch \in 0..5
    /\ hostRelCommitted \in 0..(2 * ChildCost)
    /\ staleWriteOccurred \in BOOLEAN
    /\ lostUpdateOccurred \in BOOLEAN
    /\ \A c \in Coros : pc[c] \in {"idle", "awaiting", "queued", "done"}
    /\ bridgeStep \in {0, 1, 2}
    /\ batchBridgeCalls \in 0..2
    /\ batchesStarted \in 0..10
    /\ totalBridgeCalls \in 0..20

EmptySnap == [
    valid       |-> FALSE,
    op          |-> "none",
    runSeq      |-> 0,
    runFence    |-> 0,
    relEpoch    |-> 0,
    relCommitted|-> 0,
    budget      |-> 0
]

Init ==
    /\ hostRunSeq = 1
    /\ hostRunFence = 1
    /\ hostBudget = InitialBudget
    /\ hostRelEpoch = 0
    /\ hostRelCommitted = 0
    /\ staleWriteOccurred = FALSE
    /\ lostUpdateOccurred = FALSE
    /\ pc = [c \in Coros |-> "idle"]
    /\ snap = [c \in Coros |-> EmptySnap]
    /\ batchQueue = <<>>
    /\ inFlight = <<>>
    /\ bridgeStep = 0
    /\ batchBridgeCalls = 0
    /\ batchesStarted = 0
    /\ totalBridgeCalls = 0

\* Module coroutine c validates outside the host transaction and suspends on async await.
ValidateAndAwait(c) ==
    /\ pc[c] = "idle"
    /\ CASE c = "spend" ->
            \* Parent spend checks remaining budget >= committed child budget + SpendCost.
            /\ hostBudget - hostRelCommitted >= SpendCost
            /\ snap' = [snap EXCEPT ![c] = [
                    valid        |-> TRUE,
                    op           |-> "spend",
                    runSeq       |-> hostRunSeq,
                    runFence     |-> hostRunFence,
                    relEpoch     |-> hostRelEpoch,
                    relCommitted |-> hostRelCommitted,
                    budget       |-> hostBudget
               ]]
         [] c = "spawn" ->
            \* Child spawn checks parent budget can cover existing committed + ChildCost.
            /\ hostRelCommitted + ChildCost <= hostBudget
            /\ snap' = [snap EXCEPT ![c] = [
                    valid        |-> TRUE,
                    op           |-> "spawn",
                    runSeq       |-> hostRunSeq,
                    runFence     |-> hostRunFence,
                    relEpoch     |-> hostRelEpoch,
                    relCommitted |-> hostRelCommitted,
                    budget       |-> hostBudget
               ]]
         [] c = "takeover" ->
            /\ hostRunFence < 3
            /\ snap' = [snap EXCEPT ![c] = [
                    valid        |-> TRUE,
                    op           |-> "takeover",
                    runSeq       |-> hostRunSeq,
                    runFence     |-> hostRunFence,
                    relEpoch     |-> hostRelEpoch,
                    relCommitted |-> hostRelCommitted,
                    budget       |-> hostBudget
               ]]
         [] c = "retry" ->
            \* Lower-fence writer racing after another attempt bumped hostRunFence.
            /\ hostRunFence > 1
            /\ snap' = [snap EXCEPT ![c] = [
                    valid        |-> TRUE,
                    op           |-> "spend",
                    runSeq       |-> hostRunSeq,
                    runFence     |-> hostRunFence - 1,
                    relEpoch     |-> hostRelEpoch,
                    relCommitted |-> hostRelCommitted,
                    budget       |-> hostBudget
               ]]
    /\ pc' = [pc EXCEPT ![c] = "awaiting"]
    /\ UNCHANGED <<hostRunSeq, hostRunFence, hostBudget, hostRelEpoch, hostRelCommitted,
                   staleWriteOccurred, lostUpdateOccurred,
                   batchQueue, inFlight, bridgeStep, batchBridgeCalls,
                   batchesStarted, totalBridgeCalls>>

\* Across the async await (AwaitInterleave), coroutine c finishes encoding and queues for commitBatch.
EnqueueAtBridge(c) ==
    /\ pc[c] = "awaiting"
    /\ pc' = [pc EXCEPT ![c] = "queued"]
    /\ batchQueue' = Append(batchQueue, c)
    /\ UNCHANGED <<hostRunSeq, hostRunFence, hostBudget, hostRelEpoch, hostRelCommitted,
                   staleWriteOccurred, lostUpdateOccurred,
                   snap, inFlight, bridgeStep, batchBridgeCalls,
                   batchesStarted, totalBridgeCalls>>

\* BridgeBoundary: coalesce EVERY currently queued member into ONE in-flight batch call.
StartBatch ==
    /\ bridgeStep = 0
    /\ Len(batchQueue) > 0
    /\ inFlight' = batchQueue
    /\ batchQueue' = <<>>
    /\ bridgeStep' = 1
    /\ batchBridgeCalls' = 1
    /\ batchesStarted' = batchesStarted + 1
    /\ totalBridgeCalls' = totalBridgeCalls + 1
    /\ UNCHANGED <<hostRunSeq, hostRunFence, hostBudget, hostRelEpoch, hostRelCommitted,
                   staleWriteOccurred, lostUpdateOccurred, pc, snap>>

\* Mutant behavior: splits an in-flight batch into a second bridge call before host commit completes.
SplitSecondBridgeCall ==
    /\ ~SingleBridgeCallPerBatch
    /\ bridgeStep = 1
    /\ Len(inFlight) > 1
    /\ bridgeStep' = 2
    /\ batchBridgeCalls' = 2
    /\ totalBridgeCalls' = totalBridgeCalls + 1
    /\ UNCHANGED <<hostRunSeq, hostRunFence, hostBudget, hostRelEpoch, hostRelCommitted,
                   staleWriteOccurred, lostUpdateOccurred, pc, snap, batchQueue, inFlight, batchesStarted>>

\* Evaluate claims and apply one member m against current live host state inside host tx.
\* Returns updated record [ok, runSeq, runFence, budget, relEpoch, relCommitted, stale, lost].
ApplyMember(m, rSeq, rFence, bud, rEpoch, rComm) ==
    LET s == snap[m]
        movedRunOk ==
            IF CheckMovedRefCas THEN (s.runSeq = rSeq /\ s.runFence = rFence) ELSE TRUE
        movedRelOk ==
            IF CheckMovedRefCas THEN (s.relEpoch = rEpoch) ELSE TRUE
        readOnlyRelOk ==
            IF ClaimsCoverReadOnlyRefs THEN (s.relEpoch = rEpoch) ELSE TRUE
        readOnlyRunOk ==
            IF ClaimsCoverReadOnlyRefs THEN (s.runSeq = rSeq /\ s.runFence = rFence) ELSE TRUE
    IN
    IF s.op = "spend" THEN
        IF movedRunOk /\ readOnlyRelOk /\ bud >= SpendCost THEN
            [ok           |-> TRUE,
             runSeq       |-> rSeq + 1,
             runFence     |-> s.runFence,
             budget       |-> bud - SpendCost,
             relEpoch     |-> rEpoch,
             relCommitted |-> rComm,
             stale        |-> (s.runFence < rFence),
             lost         |-> (s.runSeq # rSeq)]
        ELSE
            [ok |-> FALSE, runSeq |-> rSeq, runFence |-> rFence, budget |-> bud,
             relEpoch |-> rEpoch, relCommitted |-> rComm, stale |-> FALSE, lost |-> FALSE]
    ELSE IF s.op = "spawn" THEN
        IF movedRelOk /\ readOnlyRunOk THEN
            [ok           |-> TRUE,
             runSeq       |-> rSeq,
             runFence     |-> rFence,
             budget       |-> bud,
             relEpoch     |-> rEpoch + 1,
             relCommitted |-> rComm + ChildCost,
             stale        |-> (s.runFence < rFence),
             lost         |-> (s.relEpoch # rEpoch)]
        ELSE
            [ok |-> FALSE, runSeq |-> rSeq, runFence |-> rFence, budget |-> bud,
             relEpoch |-> rEpoch, relCommitted |-> rComm, stale |-> FALSE, lost |-> FALSE]
    ELSE IF s.op = "takeover" THEN
        IF movedRunOk THEN
            [ok           |-> TRUE,
             runSeq       |-> rSeq + 1,
             runFence     |-> rFence + 1,
             budget       |-> bud,
             relEpoch     |-> rEpoch,
             relCommitted |-> rComm,
             stale        |-> (s.runFence < rFence),
             lost         |-> (s.runSeq # rSeq)]
        ELSE
            [ok |-> FALSE, runSeq |-> rSeq, runFence |-> rFence, budget |-> bud,
             relEpoch |-> rEpoch, relCommitted |-> rComm, stale |-> FALSE, lost |-> FALSE]
    ELSE
        [ok |-> FALSE, runSeq |-> rSeq, runFence |-> rFence, budget |-> bud,
         relEpoch |-> rEpoch, relCommitted |-> rComm, stale |-> FALSE, lost |-> FALSE]

\* Commit one batch (1..Len(inFlight) applied sequentially in a single host transaction).
\* Unrolls up to 4 members sequentially (Len(Coros) = 4, so Len(inFlight) <= 4 always).
CommitBatch ==
    /\ \/ (SingleBridgeCallPerBatch /\ bridgeStep = 1)
       \/ (~SingleBridgeCallPerBatch /\ (bridgeStep = 2 \/ (bridgeStep = 1 /\ Len(inFlight) = 1)))
    /\ LET m1 == ApplyMember(inFlight[1], hostRunSeq, hostRunFence, hostBudget, hostRelEpoch, hostRelCommitted)
           m2 == IF Len(inFlight) >= 2
                 THEN ApplyMember(inFlight[2], m1.runSeq, m1.runFence, m1.budget, m1.relEpoch, m1.relCommitted)
                 ELSE [m1 EXCEPT !.stale = FALSE, !.lost = FALSE]
           m3 == IF Len(inFlight) >= 3
                 THEN ApplyMember(inFlight[3], m2.runSeq, m2.runFence, m2.budget, m2.relEpoch, m2.relCommitted)
                 ELSE [m2 EXCEPT !.stale = FALSE, !.lost = FALSE]
           m4 == IF Len(inFlight) >= 4
                 THEN ApplyMember(inFlight[4], m3.runSeq, m3.runFence, m3.budget, m3.relEpoch, m3.relCommitted)
                 ELSE [m3 EXCEPT !.stale = FALSE, !.lost = FALSE]
           final == IF Len(inFlight) = 1 THEN m1
                    ELSE IF Len(inFlight) = 2 THEN m2
                    ELSE IF Len(inFlight) = 3 THEN m3
                    ELSE m4
       IN
       /\ hostRunSeq' = final.runSeq
       /\ hostRunFence' = final.runFence
       /\ hostBudget' = final.budget
       /\ hostRelEpoch' = final.relEpoch
       /\ hostRelCommitted' = final.relCommitted
       /\ staleWriteOccurred' = (staleWriteOccurred \/ m1.stale \/ m2.stale \/ m3.stale \/ m4.stale)
       /\ lostUpdateOccurred' = (lostUpdateOccurred \/ m1.lost \/ m2.lost \/ m3.lost \/ m4.lost)
       /\ pc' = [c \in Coros |-> IF \E idx \in 1..Len(inFlight) : inFlight[idx] = c THEN "done" ELSE pc[c]]
       /\ inFlight' = <<>>
       /\ bridgeStep' = 0
       /\ batchBridgeCalls' = 0
       /\ UNCHANGED <<snap, batchQueue, batchesStarted, totalBridgeCalls>>

Next ==
    \/ \E c \in Coros : ValidateAndAwait(c)
    \/ \E c \in Coros : EnqueueAtBridge(c)
    \/ StartBatch
    \/ SplitSecondBridgeCall
    \/ CommitBatch

Spec == Init /\ [][Next]_vars

\* ---- Invariants (§9.1) ----
NoStaleWrite ==
    ~staleWriteOccurred

NoLostUpdate ==
    ~lostUpdateOccurred

FenceMonotone ==
    /\ \A c \in Coros : pc[c] \in {"idle", "awaiting", "queued", "done"}
    /\ hostRunFence >= 1

ChildrenRemainFunded ==
    /\ hostRelCommitted <= hostBudget
    /\ hostBudget <= InitialBudget

OneBridgeCallPerBatch ==
    /\ batchBridgeCalls <= 1
    /\ totalBridgeCalls = batchesStarted

=============================================================================
