------------------------ MODULE PgSlice11Concurrency ------------------------
(* Bounded concurrency, lock-ordering, ordinal-allocation, v2/v3 coexistence,
   and lost-commit recovery model for Record Format v3 Slice 11 on PostgreSQL.

   Models:
     1. Group 0 owner-scope lock symmetry:
        - v3 writers take owner_key in Shared (S) mode.
        - v2 writers take owner_key in Exclusive (X) mode.
        - One-time v2->v3 lazy seeding rolls back and retries under X (never S->X).
     2. Group 0.5 OrdinalsFirst:
        - Ordinal INSERT DO NOTHING + separate READ COMMITTED SELECT read-back
          before any *_ref lock.
        - Mutant OrdinalsFirst = FALSE acquires ordinals after holding ref locks
          and can deadlock on uncommitted unique-insert rows.
     3. Rule-6 Total Order across Groups 1 -> 2 -> 3:
        - Group 1: LineageRef (S/X), Group 2: RunRef (S/X), Group 3: RelationRef (S/X).
        - Two-round physical run resolution after LineageRef lock.
        - Takeover resolves run->lineage upfront in Round 0; retries cleanly if a
          legacy lineage association races NULL -> set.
     4. Absent-row CREATE / first-spawn budget & stale-write safety under READ COMMITTED.
     5. Lost-commit recovery (decide_lost_commit) across Terminate-and-Wait and PG's
        XactCommitted -> SyncRep -> ProcArrayEnd visibility window on CREATEs.

   Switches (clean protocol defaults: TRUE, TRUE, TRUE, TRUE, FALSE, TRUE):
     OwnerSharedLockOnV3        : v3 holds owner_key(S) vs v2 owner_key(X)
     OrdinalsFirst              : insert+read ordinals strictly before ref locks
     Rule6TotalOrder            : lock Lineage -> Run -> Relation (vs reversed Run -> Lin)
     UpfrontReadRefLocks        : spawn locks parent Lin/Run(S) before Rel(X)
     ValidatedNoParentLock      : unlocked RC predicate reads on spawn/spend (bad)
     TerminateAndWaitOnRecheck  : bounded wait for SessionGone/ProcArray on CREATE recheck
*)
EXTENDS Naturals, FiniteSets, Sequences

CONSTANTS
    OwnerSharedLockOnV3,
    OrdinalsFirst,
    Rule6TotalOrder,
    UpfrontReadRefLocks,
    ValidatedNoParentLock,
    TerminateAndWaitOnRecheck

ASSUME /\ OwnerSharedLockOnV3 \in BOOLEAN
       /\ OrdinalsFirst \in BOOLEAN
       /\ Rule6TotalOrder \in BOOLEAN
       /\ UpfrontReadRefLocks \in BOOLEAN
       /\ ValidatedNoParentLock \in BOOLEAN
       /\ TerminateAndWaitOnRecheck \in BOOLEAN

Workers == {1, 2}

(* Distinct lockable resources in Group 0 -> 0.5 -> 1 -> 2 -> 3 order:
   Ord("c") = pending unique-index row for child/run ordinal insert
   Lin("p") = parent lineage_ref
   Run("p") = parent run_ref
   Rel("p") = parent relation_ref
   Run("c") = absent CREATE / child run_ref *)
Resources == {"Owner", "OrdC", "LinP", "RunP", "RelP", "RunC"}

VARIABLES
    \* PostgreSQL storage state
    v2Active,         \* TRUE if legacy v2 head was written first for stream rC
    v3Active,         \* TRUE if v3 ref was written first for stream rC
    dualStreamCorrupt,\* TRUE if both v2 and v3 initialized rC independently

    parentFence,      \* parent run fence (starts 1; bumped to 2 by takeover)
    parentRem,        \* parent remaining budget (starts 1)
    relCommitted,     \* relation committed budget (starts 0)
    ordRowPresent,    \* TRUE once OrdC row is committed

    \* Lost-commit / ProcArray model for absent-row CREATE (rC)
    createSession,    \* {"idle", "in_flight", "xact_committed", "syncrep_wait", "gone", "aborted"}
    createVisible,    \* TRUE once ProcArrayEnd exposes CREATE row to new snapshots
    recheckOutcome,   \* {"none", "stored", "not_stored", "unknown", "in_progress"}

    \* Worker transaction & lock-table state
    txKind,           \* [w -> {"none", "v3_spawn", "v3_spend", "v3_takeover", "v3_create", "v2_create", "v3_ord_race"}]
    txPc,             \* [w -> {"idle", "owner", "ord", "lin", "run", "rel", "late", "ready", "aborted", "done"}]
    heldLocks,        \* [w -> [res -> {"none", "S", "X"}]]
    waitingOn,        \* [w -> res or "none"] (waiting to acquire resource -> WaitForGraph edges!)
    waitMode,         \* [w -> {"none", "S", "X"}]
    pendingOrdOwner,  \* 0 or w owning uncommitted INSERT INTO run(c) ON CONFLICT DO NOTHING

    \* Captured statement/snapshot values
    snapFence,        \* [w -> Nat]
    snapRem,          \* [w -> Nat]
    snapRelCommitted, \* [w -> Nat]
    snapOtherLayout,  \* [w -> BOOLEAN] (v2Active for v3_create / v3Active for v2_create at check time)

    \* Safety/invariant flags
    lateLockSeen,     \* TRUE if any ref/late lock taken out of planned group order
    staleWriteSeen    \* TRUE if spawn commits against superseded parent fence

vars == <<
    v2Active, v3Active, dualStreamCorrupt,
    parentFence, parentRem, relCommitted, ordRowPresent,
    createSession, createVisible, recheckOutcome,
    txKind, txPc, heldLocks, waitingOn, waitMode, pendingOrdOwner,
    snapFence, snapRem, snapRelCommitted, snapOtherLayout,
    lateLockSeen, staleWriteSeen
>>

NoLocks == [r \in Resources |-> "none"]

Conflicts(m1, m2) ==
    (m1 = "X" /\ m2 # "none") \/ (m2 = "X" /\ m1 # "none")

ResourceBusyFor(w, r, mode) ==
    \E other \in Workers \ {w} : Conflicts(mode, heldLocks[other][r])

WaitEdges ==
    { <<w1, w2>> \in Workers \X Workers :
        w1 # w2 /\ waitingOn[w1] # "none" /\ Conflicts(waitMode[w1], heldLocks[w2][waitingOn[w1]]) }

HasCycle ==
    \/ \E w \in Workers : <<w, w>> \in WaitEdges
    \/ \E w1, w2 \in Workers : <<w1, w2>> \in WaitEdges /\ <<w2, w1>> \in WaitEdges

TypeOK ==
    /\ v2Active \in BOOLEAN
    /\ v3Active \in BOOLEAN
    /\ dualStreamCorrupt \in BOOLEAN
    /\ parentFence \in 1..3
    /\ parentRem \in 0..2
    /\ relCommitted \in 0..2
    /\ ordRowPresent \in BOOLEAN
    /\ createSession \in {"idle", "in_flight", "xact_committed", "syncrep_wait", "gone", "aborted"}
    /\ createVisible \in BOOLEAN
    /\ recheckOutcome \in {"none", "stored", "not_stored", "unknown", "in_progress"}
    /\ pendingOrdOwner \in ({0} \cup Workers)
    /\ lateLockSeen \in BOOLEAN
    /\ staleWriteSeen \in BOOLEAN

Init ==
    /\ v2Active = FALSE
    /\ v3Active = FALSE
    /\ dualStreamCorrupt = FALSE
    /\ parentFence = 1
    /\ parentRem = 1
    /\ relCommitted = 0
    /\ ordRowPresent = FALSE
    /\ createSession = "idle"
    /\ createVisible = FALSE
    /\ recheckOutcome = "none"
    /\ txKind = [w \in Workers |-> "none"]
    /\ txPc = [w \in Workers |-> "idle"]
    /\ heldLocks = [w \in Workers |-> NoLocks]
    /\ waitingOn = [w \in Workers |-> "none"]
    /\ waitMode = [w \in Workers |-> "none"]
    /\ pendingOrdOwner = 0
    /\ snapFence = [w \in Workers |-> 0]
    /\ snapRem = [w \in Workers |-> 0]
    /\ snapRelCommitted = [w \in Workers |-> 0]
    /\ snapOtherLayout = [w \in Workers |-> FALSE]
    /\ lateLockSeen = FALSE
    /\ staleWriteSeen = FALSE

\* Helper: acquire or block on resource r in mode m, moving to nextPc when granted
TryLock(w, r, m, nextPc) ==
    IF ResourceBusyFor(w, r, m) THEN
        /\ waitingOn' = [waitingOn EXCEPT ![w] = r]
        /\ waitMode' = [waitMode EXCEPT ![w] = m]
        /\ UNCHANGED <<heldLocks, txPc>>
    ELSE
        /\ heldLocks' = [heldLocks EXCEPT ![w][r] =
                            IF @ = "X" \/ m = "X" THEN "X" ELSE "S"]
        /\ waitingOn' = [waitingOn EXCEPT ![w] = "none"]
        /\ waitMode' = [waitMode EXCEPT ![w] = "none"]
        /\ txPc' = [txPc EXCEPT ![w] = nextPc]

ClearWorker(w) ==
    /\ txKind' = [txKind EXCEPT ![w] = "none"]
    /\ txPc' = [txPc EXCEPT ![w] = "idle"]
    /\ heldLocks' = [heldLocks EXCEPT ![w] = NoLocks]
    /\ waitingOn' = [waitingOn EXCEPT ![w] = "none"]
    /\ waitMode' = [waitMode EXCEPT ![w] = "none"]
    /\ IF pendingOrdOwner = w THEN pendingOrdOwner' = 0 ELSE UNCHANGED pendingOrdOwner

\* --- Worker start actions (bounding txKinds cleanly per pair) ---
StartTx(w, kind) ==
    /\ txPc[w] = "idle"
    /\ kind \in {"v3_spawn", "v3_spend", "v3_takeover", "v3_create", "v2_create", "v3_ord_race"}
    /\ (kind = "v3_spawn" => parentRem >= 1 /\ relCommitted = 0)
    /\ (kind = "v3_spend" => parentRem >= 1)
    /\ (kind = "v3_takeover" => parentFence = 1)
    /\ (kind = "v3_create" => ~v3Active)
    /\ (kind = "v2_create" => ~v2Active)
    /\ (kind = "v3_ord_race" => ~ordRowPresent)
    /\ txKind' = [txKind EXCEPT ![w] = kind]
    /\ txPc' = [txPc EXCEPT ![w] = "owner"]
    /\ snapFence' = [snapFence EXCEPT ![w] = parentFence]
    /\ snapRem' = [snapRem EXCEPT ![w] = parentRem]
    /\ snapRelCommitted' = [snapRelCommitted EXCEPT ![w] = relCommitted]
    /\ snapOtherLayout' = [snapOtherLayout EXCEPT ![w] = FALSE]
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createSession, createVisible, recheckOutcome,
                   heldLocks, waitingOn, waitMode, pendingOrdOwner,
                   lateLockSeen, staleWriteSeen>>

\* --- Step 1: Group 0 owner_key lock + layout presence check ---
AcquireOwnerLock(w) ==
    /\ txPc[w] = "owner"
    /\ LET mode == IF txKind[w] = "v2_create" THEN "X"
                   ELSE IF OwnerSharedLockOnV3 THEN "S" ELSE "none"
           reverseTakeover == ~Rule6TotalOrder /\ txKind[w] = "v3_takeover"
           next == IF txKind[w] \in {"v3_create", "v2_create"} THEN "ready"
                   ELSE IF OrdinalsFirst THEN "ord"
                   ELSE IF txKind[w] = "v3_ord_race" THEN "ord"
                   ELSE IF reverseTakeover THEN "run" ELSE "lin"
           other == IF txKind[w] = "v3_create" THEN v2Active ELSE v3Active
       IN IF mode = "none" THEN
              /\ txPc' = [txPc EXCEPT ![w] = next]
              /\ snapOtherLayout' = [snapOtherLayout EXCEPT ![w] = other]
              /\ UNCHANGED <<heldLocks, waitingOn, waitMode>>
          ELSE IF ResourceBusyFor(w, "Owner", mode) THEN
              /\ waitingOn' = [waitingOn EXCEPT ![w] = "Owner"]
              /\ waitMode' = [waitMode EXCEPT ![w] = mode]
              /\ UNCHANGED <<heldLocks, txPc, snapOtherLayout>>
          ELSE
              /\ heldLocks' = [heldLocks EXCEPT ![w]["Owner"] =
                                  IF @ = "X" \/ mode = "X" THEN "X" ELSE "S"]
              /\ waitingOn' = [waitingOn EXCEPT ![w] = "none"]
              /\ waitMode' = [waitMode EXCEPT ![w] = "none"]
              /\ snapOtherLayout' = [snapOtherLayout EXCEPT ![w] = other]
              /\ txPc' = [txPc EXCEPT ![w] = next]
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createSession, createVisible, recheckOutcome,
                   txKind, pendingOrdOwner, snapFence, snapRem, snapRelCommitted,
                   lateLockSeen, staleWriteSeen>>

\* --- Step 2: Ordinals allocation (Round 0 if OrdinalsFirst, else AFTER Rel/Run lock for spawn!) ---
AcquireOrdStep(w) ==
    /\ txPc[w] = "ord"
    /\ LET reverseTakeover == ~Rule6TotalOrder /\ txKind[w] = "v3_takeover"
           afterOrd == IF ~OrdinalsFirst /\ txKind[w] # "v3_ord_race" THEN "ready"
                       ELSE IF reverseTakeover THEN "run" ELSE "lin"
       IN IF txKind[w] \in {"v3_spawn", "v3_ord_race"} /\ ~ordRowPresent THEN
              IF pendingOrdOwner = 0 \/ pendingOrdOwner = w THEN
                  /\ pendingOrdOwner' = w
                  /\ heldLocks' = [heldLocks EXCEPT ![w]["OrdC"] = "X"]
                  /\ waitingOn' = [waitingOn EXCEPT ![w] = "none"]
                  /\ waitMode' = [waitMode EXCEPT ![w] = "none"]
                  /\ txPc' = [txPc EXCEPT ![w] = afterOrd]
              ELSE
                  /\ waitingOn' = [waitingOn EXCEPT ![w] = "OrdC"]
                  /\ waitMode' = [waitMode EXCEPT ![w] = "X"]
                  /\ UNCHANGED <<heldLocks, txPc, pendingOrdOwner>>
          ELSE
              /\ txPc' = [txPc EXCEPT ![w] = afterOrd]
              /\ UNCHANGED <<heldLocks, waitingOn, waitMode, pendingOrdOwner>>
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createSession, createVisible, recheckOutcome,
                   txKind, snapFence, snapRem, snapRelCommitted, snapOtherLayout,
                   lateLockSeen, staleWriteSeen>>

\* --- Step 3: Group 1 LineageRef lock ---
AcquireLinStep(w) ==
    /\ txPc[w] = "lin"
    /\ LET reverseTakeover == ~Rule6TotalOrder /\ txKind[w] = "v3_takeover"
           afterLin == IF reverseTakeover THEN "rel"
                       ELSE IF txKind[w] \in {"v3_takeover", "v3_spend", "v3_spawn"} THEN "run"
                       ELSE IF txKind[w] = "v3_ord_race" THEN "rel"
                       ELSE "ready"
       IN CASE txKind[w] = "v3_takeover" ->
               TryLock(w, "LinP", "X", IF reverseTakeover THEN "rel" ELSE "run")
            [] txKind[w] = "v3_spawn" ->
               IF ValidatedNoParentLock \/ ~UpfrontReadRefLocks THEN
                   /\ txPc' = [txPc EXCEPT ![w] = "rel"]
                   /\ UNCHANGED <<heldLocks, waitingOn, waitMode>>
               ELSE
                   TryLock(w, "LinP", "S", "run")
            [] OTHER ->
               /\ txPc' = [txPc EXCEPT ![w] = afterLin]
               /\ UNCHANGED <<heldLocks, waitingOn, waitMode>>
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createSession, createVisible, recheckOutcome,
                   txKind, pendingOrdOwner, snapFence, snapRem, snapRelCommitted, snapOtherLayout,
                   lateLockSeen, staleWriteSeen>>

\* --- Step 4: Group 2 RunRef lock (parent or CREATE) ---
AcquireRunStep(w) ==
    /\ txPc[w] = "run"
    /\ LET reverseTakeover == ~Rule6TotalOrder /\ txKind[w] = "v3_takeover"
           afterRun == IF reverseTakeover THEN "lin" ELSE "rel"
       IN CASE txKind[w] \in {"v3_spend", "v3_takeover"} ->
               TryLock(w, "RunP", "X", afterRun)
            [] txKind[w] = "v3_spawn" ->
               IF ~UpfrontReadRefLocks \/ ValidatedNoParentLock THEN
                   /\ txPc' = [txPc EXCEPT ![w] = "rel"]
                   /\ UNCHANGED <<heldLocks, waitingOn, waitMode>>
               ELSE
                   TryLock(w, "RunP", "S", "rel")
            [] OTHER ->
               /\ txPc' = [txPc EXCEPT ![w] = afterRun]
               /\ UNCHANGED <<heldLocks, waitingOn, waitMode>>
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createSession, createVisible, recheckOutcome,
                   txKind, pendingOrdOwner, snapFence, snapRem, snapRelCommitted, snapOtherLayout,
                   lateLockSeen, staleWriteSeen>>

\* --- Step 5: Group 3 RelationRef lock + snapshot reads ---
AcquireRelStep(w) ==
    /\ txPc[w] = "rel"
    /\ LET lateStep == IF ~UpfrontReadRefLocks /\ txKind[w] = "v3_spawn" THEN "late"
                       ELSE IF ~OrdinalsFirst /\ txKind[w] # "v3_ord_race" THEN "ord"
                       ELSE "ready"
       IN CASE txKind[w] \in {"v3_spawn", "v3_ord_race"} ->
               TryLock(w, "RelP", "X", lateStep)
            [] txKind[w] = "v3_spend" ->
               IF ValidatedNoParentLock THEN
                   /\ txPc' = [txPc EXCEPT ![w] = lateStep]
                   /\ UNCHANGED <<heldLocks, waitingOn, waitMode>>
               ELSE
                   TryLock(w, "RelP", "S", lateStep)
            [] OTHER ->
               /\ txPc' = [txPc EXCEPT ![w] = lateStep]
               /\ UNCHANGED <<heldLocks, waitingOn, waitMode>>
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createSession, createVisible, recheckOutcome,
                   txKind, pendingOrdOwner, snapFence, snapRem, snapRelCommitted, snapOtherLayout,
                   lateLockSeen, staleWriteSeen>>

\* --- Mutant late FOR SHARE check (kExpectRunRefGuardedSql without upfront RunP lock) ---
AcquireLateRefCheck(w) ==
    /\ txPc[w] = "late"
    /\ txKind[w] = "v3_spawn"
    /\ IF ResourceBusyFor(w, "RunP", "S") THEN
           /\ waitingOn' = [waitingOn EXCEPT ![w] = "RunP"]
           /\ waitMode' = [waitMode EXCEPT ![w] = "S"]
           /\ lateLockSeen' = TRUE
           /\ UNCHANGED <<heldLocks, txPc>>
       ELSE
           /\ heldLocks' = [heldLocks EXCEPT ![w]["RunP"] =
                               IF @ = "X" THEN "X" ELSE "S"]
           /\ waitingOn' = [waitingOn EXCEPT ![w] = "none"]
           /\ waitMode' = [waitMode EXCEPT ![w] = "none"]
           /\ lateLockSeen' = TRUE
           /\ txPc' = [txPc EXCEPT ![w] = IF ~OrdinalsFirst THEN "ord" ELSE "ready"]
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createSession, createVisible, recheckOutcome,
                   txKind, pendingOrdOwner, snapFence, snapRem, snapRelCommitted, snapOtherLayout,
                   staleWriteSeen>>

\* --- Step 6: Commit or conflict cleanly under READ COMMITTED ---
CommitTx(w) ==
    /\ txPc[w] = "ready"
    /\ CASE txKind[w] = "v3_create" ->
            /\ IF snapOtherLayout[w] THEN
                   \* Saw v2 active in presence check: retries under ExclusiveXact & seeds cleanly (no dual unseeded stream)
                   /\ UNCHANGED <<v3Active, dualStreamCorrupt>>
               ELSE
                   \* Inserts unseeded v3_ref: corrupts ONLY if concurrent v2_create also committed!
                   /\ dualStreamCorrupt' = (v2Active \/ dualStreamCorrupt)
                   /\ v3Active' = TRUE
            /\ ClearWorker(w)
            /\ UNCHANGED <<v2Active, parentFence, parentRem, relCommitted, ordRowPresent,
                           createSession, createVisible, recheckOutcome,
                           snapFence, snapRem, snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>
         [] txKind[w] = "v2_create" ->
            /\ IF snapOtherLayout[w] THEN
                   \* Saw v3 active in Slice 10c/G check: refused with V3StreamUnderWriteFormat2
                   /\ UNCHANGED <<v2Active, dualStreamCorrupt>>
               ELSE
                   /\ dualStreamCorrupt' = (v3Active \/ dualStreamCorrupt)
                   /\ v2Active' = TRUE
            /\ ClearWorker(w)
            /\ UNCHANGED <<v3Active, parentFence, parentRem, relCommitted, ordRowPresent,
                           createSession, createVisible, recheckOutcome,
                           snapFence, snapRem, snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>
         [] txKind[w] = "v3_takeover" ->
            /\ parentFence' = parentFence + 1
            /\ ClearWorker(w)
            /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                           parentRem, relCommitted, ordRowPresent,
                           createSession, createVisible, recheckOutcome,
                           snapFence, snapRem, snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>
         [] txKind[w] = "v3_spend" ->
            \* In READ COMMITTED, statement re-reads current relCommitted AFTER holding locks
            /\ IF ValidatedNoParentLock THEN
                   \* Reads stale unlocked snapRelCommitted
                   IF snapRem[w] - snapRelCommitted[w] >= 1 THEN
                       parentRem' = parentRem - 1
                   ELSE UNCHANGED parentRem
               ELSE
                   IF parentRem - relCommitted >= 1 THEN
                       parentRem' = parentRem - 1
                   ELSE UNCHANGED parentRem
            /\ ClearWorker(w)
            /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                           parentFence, relCommitted, ordRowPresent,
                           createSession, createVisible, recheckOutcome,
                           snapFence, snapRem, snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>
         [] txKind[w] = "v3_spawn" ->
            /\ IF ValidatedNoParentLock THEN
                   /\ IF parentFence # snapFence[w] THEN staleWriteSeen' = TRUE ELSE UNCHANGED staleWriteSeen
                   /\ relCommitted' = relCommitted + 1
               ELSE
                   \* Under RunP(S), re-reading fence & budget inside READ COMMITTED after RunP lock
                   /\ UNCHANGED staleWriteSeen
                   /\ IF parentRem - relCommitted >= 1 /\ parentFence = snapFence[w] THEN
                          relCommitted' = relCommitted + 1
                      ELSE UNCHANGED relCommitted
            /\ ordRowPresent' = TRUE
            /\ ClearWorker(w)
            /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt, parentFence, parentRem,
                           createSession, createVisible, recheckOutcome,
                           snapFence, snapRem, snapRelCommitted, snapOtherLayout, lateLockSeen>>
         [] txKind[w] = "v3_ord_race" ->
            /\ ordRowPresent' = TRUE
            /\ ClearWorker(w)
            /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                           parentFence, parentRem, relCommitted,
                           createSession, createVisible, recheckOutcome,
                           snapFence, snapRem, snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>

\* --- Lost-commit & ProcArray SyncRep window sub-model (independent of Workers) ---
SendCreateCommit ==
    /\ createSession = "idle"
    /\ createSession' = "in_flight"
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createVisible, recheckOutcome, txKind, txPc, heldLocks,
                   waitingOn, waitMode, pendingOrdOwner, snapFence, snapRem,
                   snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>

ServerEntersXactCommit ==
    /\ createSession = "in_flight"
    /\ createSession' = "xact_committed"
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createVisible, recheckOutcome, txKind, txPc, heldLocks,
                   waitingOn, waitMode, pendingOrdOwner, snapFence, snapRem,
                   snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>

ServerWaitsSyncRep ==
    /\ createSession = "xact_committed"
    /\ createSession' = "syncrep_wait"
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createVisible, recheckOutcome, txKind, txPc, heldLocks,
                   waitingOn, waitMode, pendingOrdOwner, snapFence, snapRem,
                   snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>

ServerFinishesProcArray ==
    /\ createSession \in {"xact_committed", "syncrep_wait"}
    /\ createSession' = "gone"
    /\ createVisible' = TRUE
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   recheckOutcome, txKind, txPc, heldLocks,
                   waitingOn, waitMode, pendingOrdOwner, snapFence, snapRem,
                   snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>

ServerAbortsCreate ==
    /\ createSession = "in_flight"
    /\ createSession' = "aborted"
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createVisible, recheckOutcome, txKind, txPc, heldLocks,
                   waitingOn, waitMode, pendingOrdOwner, snapFence, snapRem,
                   snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>

RecheckCreateOutcome ==
    /\ recheckOutcome = "none"
    /\ createSession \in {"in_flight", "xact_committed", "syncrep_wait", "gone", "aborted"}
    /\ IF ~TerminateAndWaitOnRecheck THEN
           \* Signal-only recheck: absent *_ref row matches 0 rows for FOR UPDATE, so
           \* snapshots before ProcArrayEnd falsely conclude NotStored!
           /\ recheckOutcome' = IF createVisible THEN "stored" ELSE "not_stored"
       ELSE
           \* Safe Terminate-and-Wait + pg_stat_activity SyncRep/xid check:
           \* Only concludes Stored/NotStored once SessionGone or outside SyncRep/xid.
           /\ createSession \in {"gone", "aborted"}
           /\ recheckOutcome' = IF createVisible THEN "stored" ELSE "not_stored"
    /\ UNCHANGED <<v2Active, v3Active, dualStreamCorrupt,
                   parentFence, parentRem, relCommitted, ordRowPresent,
                   createSession, createVisible, txKind, txPc, heldLocks,
                   waitingOn, waitMode, pendingOrdOwner, snapFence, snapRem,
                   snapRelCommitted, snapOtherLayout, lateLockSeen, staleWriteSeen>>

Next ==
    \/ \E w \in Workers, k \in {"v3_spawn", "v3_spend", "v3_takeover", "v3_create", "v2_create", "v3_ord_race"} :
           StartTx(w, k)
    \/ \E w \in Workers : AcquireOwnerLock(w)
    \/ \E w \in Workers : AcquireOrdStep(w)
    \/ \E w \in Workers : AcquireLinStep(w)
    \/ \E w \in Workers : AcquireRunStep(w)
    \/ \E w \in Workers : AcquireRelStep(w)
    \/ \E w \in Workers : AcquireLateRefCheck(w)
    \/ \E w \in Workers : CommitTx(w)
    \/ SendCreateCommit
    \/ ServerEntersXactCommit
    \/ ServerWaitsSyncRep
    \/ ServerFinishesProcArray
    \/ ServerAbortsCreate
    \/ RecheckCreateOutcome

Spec == Init /\ [][Next]_vars

\* --- Invariants ---
NoLockCycle == ~HasCycle
LateLocksZero == ~lateLockSeen
NoDualStreamLayout == ~dualStreamCorrupt
ChildrenFunded == relCommitted <= parentRem
NoStaleWrite == ~staleWriteSeen
HeadIdDecidesOutcome ==
    /\ (recheckOutcome = "not_stored" => createSession \notin {"in_flight", "xact_committed", "syncrep_wait"} /\ ~createVisible)
    /\ (recheckOutcome = "stored" => createVisible)

=============================================================================
