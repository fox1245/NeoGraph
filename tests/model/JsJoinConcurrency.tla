------------------------ MODULE JsJoinConcurrency ------------------------
(* Bounded concurrency protocol model for parallel JavaScript join
   dispatch and settlement (`src/program/run_attempt.cpp`).

   Covers N = 3 join members across modes ("all_ff", "all_collect", "race",
   "quorum"), concurrency caps Cap \in 1..N, optional pre-settled replayed
   members and an optional resumed answered member, and optional external
   parent cancellation.

   Mechanism switches (TRUE = fixed implementation; FALSE = named mutant):
     ReserveBeforeSpawn  : mark started, active, and per-member cancel
                           handles atomically under mutex before any member
                           can complete and before initialLaunchesRegistered
                           becomes visible (eliminates deferred-launch UAF
                           and pre-launch race windows)
     CancelPreRegistered : terminal/selection cancellation cancels every
                           started non-winner including pre-registered
                           members not yet spawned onto the pool
     HoldDuringAnswered  : hold deciding completions while a resumed
                           answered member has not finished settling
     ReplaysQueuedFirst  : post every replayed member onto the FIFO
                           completion strand before spawning any live member
*)
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS
    NumMembers,          \* number of join members (3)
    Required,            \* quorum threshold (2)
    ReserveBeforeSpawn,
    CancelPreRegistered,
    HoldDuringAnswered,
    ReplaysQueuedFirst

ASSUME NumMembers = 3
    /\ Required \in 1..NumMembers
    /\ ReserveBeforeSpawn \in BOOLEAN
    /\ CancelPreRegistered \in BOOLEAN
    /\ HoldDuringAnswered \in BOOLEAN
    /\ ReplaysQueuedFirst \in BOOLEAN

Members == 1..NumMembers
Modes   == {"all_ff", "all_collect", "race", "quorum"}

Min(a, b) == IF a <= b THEN a ELSE b

\* Sorted sequence of elements from subset S \subseteq Members
RECURSIVE SortedSeq(_)
SortedSeq(S) ==
    IF S = {} THEN <<>>
    ELSE LET m == CHOOSE x \in S : \A y \in S : x <= y
         IN <<m>> \o SortedSeq(S \ {m})

\* Append elements from seq s starting from idx while keeping order
LaunchOrder(rep, ans) ==
    SortedSeq(rep)
    \o (IF ans /= 0 THEN <<ans>> ELSE <<>>)
    \o SortedSeq(Members \ (rep \cup (IF ans /= 0 THEN {ans} ELSE {})))

ReplayedSubsets == SUBSET Members

\* Initial (replayed, answered) configurations without overlapping replayed/answered
InitSchedules ==
    UNION {
        {[rep |-> r, ans |-> a] : a \in ((Members \ r) \cup {0})}
        : r \in ReplayedSubsets
    }

VARIABLES
    \* Immutable join parameters chosen at Init
    mode,
    cap,
    replayed,
    replayOutcome,
    answered,
    order,

    \* Coordinator & launch protocol state
    initPhase,                 \* "init" | "deferred" | "done"
    initialRegistered,
    nextIdx,
    active,
    completedCount,
    started,                   \* [Members -> BOOLEAN]
    spawned,                   \* [Members -> BOOLEAN]
    finished,                  \* [Members -> BOOLEAN]
    outcome,                   \* [Members -> {"None","Completed","Failed","Interrupted","Cancelled"}]
    finishOrder,               \* Seq(Members)
    quorumSuccesses,
    quorumWaiting,
    hasQuorum,
    terminal,
    paused,
    held,
    selectionScheduled,
    winner,                    \* 0 = none, else 1..NumMembers

    \* Per-member handles & concurrent queues
    tokenAllocated,            \* [Members -> BOOLEAN]
    tokenCancelled,            \* [Members -> BOOLEAN]
    parentCancelled,
    pendingReplayQ,            \* SUBSET Members reserved/queued to post replay to strand
    pendingLiveSpawn,          \* SUBSET Members reserved to spawn on pool
    deferredSet,               \* non-atomic pre-fix deferred launches (ReserveBeforeSpawn = FALSE)
    liveRunning,               \* SUBSET Members currently executing on pool threads
    strandQ,                   \* FIFO queue of events posted to completion strand
    completionSignalled,       \* buffered channel (cap 1) signal emitted
    cancelDone,                \* ghost: selection/terminal cancellation sweep ran
    waiterReturned             \* Join coroutine returned and destroyed frame

vars == <<
    mode, cap, replayed, replayOutcome, answered, order,
    initPhase, initialRegistered, nextIdx, active, completedCount,
    started, spawned, finished, outcome, finishOrder,
    quorumSuccesses, quorumWaiting, hasQuorum,
    terminal, paused, held, selectionScheduled, winner,
    tokenAllocated, tokenCancelled, parentCancelled,
    pendingReplayQ, pendingLiveSpawn, deferredSet, liveRunning,
    strandQ, completionSignalled, cancelDone, waiterReturned
>>

Collect == mode \in {"quorum", "all_collect"}

Settled(reg, act, term, selSched, compCount, isPaused) ==
    /\ reg
    /\ act = 0
    /\ (term \/ (~selSched /\ (compCount = NumMembers \/ isPaused)))

IsCompleted(m, out) == out = "Completed"
IsPaused(m, out)    == out = "Interrupted"
IsFailed(m, out)    == ~IsPaused(m, out) /\ out /= "Completed"

SeqContains(seq, x) == \E i \in 1..Len(seq) : seq[i] = x

ReplayedDecides ==
    /\ replayed # {}
    /\ \/ mode = "race"
       \/ (mode = "all_ff" /\ \E r \in replayed : replayOutcome[r] = "Failed")
       \/ (mode = "quorum" /\
           (Cardinality({r \in replayed : replayOutcome[r] = "Completed"}) >= Required
            \/ NumMembers - Cardinality({r \in replayed : replayOutcome[r] = "Failed"}) < Required))

\* Helper to compute cancel effect respecting CancelPreRegistered and ParentCancel
CancelledAfterSweep(cancelSet) ==
    [m \in Members |->
        tokenCancelled[m] \/
        (m \in cancelSet /\ started[m] /\ (CancelPreRegistered \/ spawned[m]))]

Init ==
    /\ mode \in Modes
    /\ cap \in 1..NumMembers
    /\ \E sched \in InitSchedules :
        /\ replayed = sched.rep
        /\ answered = sched.ans
        /\ order = LaunchOrder(sched.rep, sched.ans)
        /\ replayOutcome \in [sched.rep -> {"Completed", "Failed"}]
    /\ initPhase = "init"
    /\ initialRegistered = FALSE
    /\ nextIdx = 1
    /\ active = 0
    /\ completedCount = 0
    /\ started = [m \in Members |-> FALSE]
    /\ spawned = [m \in Members |-> FALSE]
    /\ finished = [m \in Members |-> FALSE]
    /\ outcome = [m \in Members |-> "None"]
    /\ finishOrder = <<>>
    /\ quorumSuccesses = 0
    /\ quorumWaiting = 0
    /\ hasQuorum = FALSE
    /\ terminal = FALSE
    /\ paused = FALSE
    /\ held = FALSE
    /\ selectionScheduled = FALSE
    /\ winner = 0
    /\ tokenAllocated = [m \in Members |-> FALSE]
    /\ tokenCancelled = [m \in Members |-> FALSE]
    /\ parentCancelled = FALSE
    /\ pendingReplayQ = {}
    /\ pendingLiveSpawn = {}
    /\ deferredSet = {}
    /\ liveRunning = {}
    /\ strandQ = <<>>
    /\ completionSignalled = FALSE
    /\ cancelDone = FALSE
    /\ waiterReturned = FALSE

(* --------------------------------------------------------------------------
   Fixed initialization (ReserveBeforeSpawn = TRUE):
   Atomically reserves every initial member (started, active, cancel token)
   and sets initialRegistered = TRUE before releasing the mutex or spawning.
   -------------------------------------------------------------------------- *)
InitLaunchFixed ==
    /\ ReserveBeforeSpawn
    /\ initPhase = "init"
    /\ LET firstCount == Cardinality(replayed) + Min(cap, NumMembers - Cardinality(replayed))
           initSet    == {order[i] : i \in 1..firstCount}
           repInit    == initSet \cap replayed
           liveInit   == initSet \ replayed
       IN /\ started' = [m \in Members |-> IF m \in initSet THEN TRUE ELSE started[m]]
          /\ tokenAllocated' = [m \in Members |-> IF m \in initSet THEN TRUE ELSE tokenAllocated[m]]
          /\ IF parentCancelled
             THEN tokenCancelled' = [m \in Members |-> tokenCancelled[m] \/ m \in initSet]
             ELSE UNCHANGED tokenCancelled
          /\ active' = active + Cardinality(initSet)
          /\ nextIdx' = firstCount + 1
          /\ initialRegistered' = TRUE
          /\ pendingReplayQ' = pendingReplayQ \cup repInit
          /\ pendingLiveSpawn' = pendingLiveSpawn \cup liveInit
          /\ initPhase' = "done"
    /\ UNCHANGED <<
        mode, cap, replayed, replayOutcome, answered, order,
        completedCount, spawned, finished, outcome, finishOrder,
        quorumSuccesses, quorumWaiting, hasQuorum,
        terminal, paused, held, selectionScheduled, winner,
        parentCancelled, deferredSet, liveRunning,
        strandQ, completionSignalled, cancelDone, waiterReturned>>

(* --------------------------------------------------------------------------
   Pre-fix initialization (ReserveBeforeSpawn = FALSE):
   Launches members up to firstCount one-by-one while live members run
   concurrently, then locks mutex to set initialRegistered and gather
   deferredSet WITHOUT marking started/active before unlocking mutex.
   -------------------------------------------------------------------------- *)
InitStepBuggy ==
    /\ ~ReserveBeforeSpawn
    /\ initPhase = "init"
    /\ LET firstCount == Cardinality(replayed) + Min(cap, NumMembers - Cardinality(replayed))
       IN /\ nextIdx <= firstCount
          /\ LET m == order[nextIdx]
             IN /\ started' = [started EXCEPT ![m] = TRUE]
                /\ active' = active + 1
                /\ tokenAllocated' = [tokenAllocated EXCEPT ![m] = TRUE]
                /\ IF parentCancelled
                   THEN tokenCancelled' = [tokenCancelled EXCEPT ![m] = TRUE]
                   ELSE UNCHANGED tokenCancelled
                /\ IF m \in replayed
                   THEN /\ pendingReplayQ' = pendingReplayQ \cup {m}
                        /\ UNCHANGED <<spawned, liveRunning, pendingLiveSpawn>>
                   ELSE /\ spawned' = [spawned EXCEPT ![m] = TRUE]
                        /\ liveRunning' = liveRunning \cup {m}
                        /\ UNCHANGED <<pendingReplayQ, pendingLiveSpawn>>
                /\ nextIdx' = nextIdx + 1
                /\ initPhase' = (IF nextIdx + 1 > firstCount THEN "deferred" ELSE "init")
    /\ UNCHANGED <<
        mode, cap, replayed, replayOutcome, answered, order,
        initialRegistered, completedCount, finished, outcome, finishOrder,
        quorumSuccesses, quorumWaiting, hasQuorum,
        terminal, paused, held, selectionScheduled, winner,
        parentCancelled, deferredSet,
        strandQ, completionSignalled, cancelDone, waiterReturned>>

InitMarkRegisteredBuggy ==
    /\ ~ReserveBeforeSpawn
    /\ initPhase = "deferred"
    /\ initialRegistered' = TRUE
    /\ LET availSlots == IF ~terminal /\ ~paused /\ ~selectionScheduled /\ ~held /\ nextIdx <= NumMembers
                         THEN Min(cap - Min(cap, active), NumMembers - nextIdx + 1)
                         ELSE 0
           chosen == IF availSlots > 0
                     THEN {order[i] : i \in nextIdx..(nextIdx + availSlots - 1)}
                     ELSE {}
       IN /\ deferredSet' = chosen
          /\ nextIdx' = nextIdx + availSlots
          /\ IF chosen = {} /\ Settled(TRUE, active, terminal, selectionScheduled, completedCount, paused)
             THEN completionSignalled' = TRUE
             ELSE UNCHANGED completionSignalled
    /\ initPhase' = "done"
    /\ UNCHANGED <<
        mode, cap, replayed, replayOutcome, answered, order,
        active, completedCount, started, spawned, finished, outcome, finishOrder,
        quorumSuccesses, quorumWaiting, hasQuorum,
        terminal, paused, held, selectionScheduled, winner,
        tokenAllocated, tokenCancelled, parentCancelled,
        pendingReplayQ, pendingLiveSpawn, liveRunning,
        strandQ, cancelDone, waiterReturned>>

SpawnDeferredBuggy(m) ==
    /\ ~ReserveBeforeSpawn
    /\ m \in deferredSet
    /\ deferredSet' = deferredSet \ {m}
    /\ started' = [started EXCEPT ![m] = TRUE]
    /\ spawned' = [spawned EXCEPT ![m] = TRUE]
    /\ active' = active + 1
    /\ tokenAllocated' = [tokenAllocated EXCEPT ![m] = TRUE]
    /\ IF parentCancelled
       THEN tokenCancelled' = [tokenCancelled EXCEPT ![m] = TRUE]
       ELSE UNCHANGED tokenCancelled
    /\ liveRunning' = liveRunning \cup {m}
    /\ UNCHANGED <<
        mode, cap, replayed, replayOutcome, answered, order,
        initPhase, initialRegistered, nextIdx, completedCount,
        finished, outcome, finishOrder, quorumSuccesses, quorumWaiting, hasQuorum,
        terminal, paused, held, selectionScheduled, winner,
        parentCancelled, pendingReplayQ, pendingLiveSpawn,
        strandQ, completionSignalled, cancelDone, waiterReturned>>

(* --------------------------------------------------------------------------
   Dispatching reserved replays onto the strand and reserved live members
   onto the attempt pool.
   -------------------------------------------------------------------------- *)
QueueReplay(m) ==
    /\ m \in pendingReplayQ
    /\ \A r \in pendingReplayQ : m <= r
    /\ pendingReplayQ' = pendingReplayQ \ {m}
    /\ spawned' = [spawned EXCEPT ![m] = TRUE]
    /\ strandQ' = Append(strandQ, [kind |-> "Complete", member |-> m, out |-> replayOutcome[m]])
    /\ UNCHANGED <<
        mode, cap, replayed, replayOutcome, answered, order,
        initPhase, initialRegistered, nextIdx, active, completedCount,
        started, finished, outcome, finishOrder,
        quorumSuccesses, quorumWaiting, hasQuorum,
        terminal, paused, held, selectionScheduled, winner,
        tokenAllocated, tokenCancelled, parentCancelled,
        pendingLiveSpawn, deferredSet, liveRunning,
        completionSignalled, cancelDone, waiterReturned>>

SpawnLive(m) ==
    /\ m \in pendingLiveSpawn
    /\ (ReplaysQueuedFirst => pendingReplayQ = {})
    /\ pendingLiveSpawn' = pendingLiveSpawn \ {m}
    /\ spawned' = [spawned EXCEPT ![m] = TRUE]
    /\ liveRunning' = liveRunning \cup {m}
    /\ UNCHANGED <<
        mode, cap, replayed, replayOutcome, answered, order,
        initPhase, initialRegistered, nextIdx, active, completedCount,
        started, finished, outcome, finishOrder,
        quorumSuccesses, quorumWaiting, hasQuorum,
        terminal, paused, held, selectionScheduled, winner,
        tokenAllocated, tokenCancelled, parentCancelled,
        pendingReplayQ, deferredSet,
        strandQ, completionSignalled, cancelDone, waiterReturned>>

(* --------------------------------------------------------------------------
   Live pool execution of member m: chooses outcome (Cancelled if cancelled).
   -------------------------------------------------------------------------- *)
CompleteLive(m, out) ==
    /\ m \in liveRunning
    /\ LET allowed ==
           IF tokenCancelled[m] \/ parentCancelled
           THEN {"Cancelled", "Completed", "Failed", "Interrupted"}
           ELSE {"Completed", "Failed", "Interrupted"}
       IN out \in allowed
    /\ liveRunning' = liveRunning \ {m}
    /\ strandQ' = Append(strandQ, [kind |-> "Complete", member |-> m, out |-> out])
    /\ UNCHANGED <<
        mode, cap, replayed, replayOutcome, answered, order,
        initPhase, initialRegistered, nextIdx, active, completedCount,
        started, spawned, finished, outcome, finishOrder,
        quorumSuccesses, quorumWaiting, hasQuorum,
        terminal, paused, held, selectionScheduled, winner,
        tokenAllocated, tokenCancelled, parentCancelled,
        pendingReplayQ, pendingLiveSpawn, deferredSet,
        completionSignalled, cancelDone, waiterReturned>>

(* --------------------------------------------------------------------------
   Completion strand event processing: mirrors `run_attempt.cpp`.
   -------------------------------------------------------------------------- *)
HandleComplete(ev) ==
    LET m   == ev.member
        out == ev.out
        nFinished      == [finished EXCEPT ![m] = TRUE]
        nOutcome       == [outcome EXCEPT ![m] = out]
        nFinishOrder   == Append(finishOrder, m)
        nCompleted     == completedCount + 1
        nActive        == IF active /= 0 THEN active - 1 ELSE 0
        mPaused        == IsPaused(m, out)
        mFailed        == IsFailed(m, out)
        nPaused        == paused \/ mPaused
        nQuorumWait    == quorumWaiting + (IF mPaused THEN 1 ELSE 0)
        nQuorumSucc    == quorumSuccesses + (IF out = "Completed" THEN 1 ELSE 0)
        answering      == (answered /= 0) /\ (~nFinished[answered])
        rawHold        == HoldDuringAnswered /\ answering /\ ((m \in replayed) \/ held)
        release        == HoldDuringAnswered /\ held /\ (answered /= 0) /\ (m = answered)
        heldAfterRel   == IF release THEN FALSE ELSE held
        extCancel      == parentCancelled /\ ~terminal
        quorumDecided  == mode = "quorum" /\ ~terminal /\ ~extCancel /\
                          (nQuorumSucc >= Required \/
                           (nQuorumSucc + nQuorumWait + (NumMembers - nCompleted) < Required))
        triggersSel    == ~extCancel /\ ~terminal /\
                          ( (mode = "race" /\ (~mPaused \/ release))
                         \/ (mode = "all_ff" /\ (mFailed \/ release)) )
        nextHeld       == IF extCancel THEN heldAfterRel
                          ELSE IF triggersSel /\ rawHold THEN TRUE
                          ELSE IF quorumDecided /\ rawHold THEN TRUE
                          ELSE heldAfterRel
        postSel        == ~extCancel /\ ~terminal /\ triggersSel /\ ~rawHold /\ ~selectionScheduled
        nSelSched      == selectionScheduled \/ postSel
        quorumTerm     == quorumDecided /\ ~rawHold
        nHasQuorum     == hasQuorum \/ (quorumTerm /\ nQuorumSucc >= Required)
        nTerminal      == terminal \/ extCancel \/ quorumTerm
        doCancelAll    == extCancel \/ quorumTerm
        launchCount    == IF ReserveBeforeSpawn /\ initialRegistered /\ ~nTerminal /\
                             ~nPaused /\ ~nSelSched /\ ~nextHeld /\ nextIdx <= NumMembers
                          THEN Min(cap - Min(cap, nActive), NumMembers - nextIdx + 1)
                          ELSE IF ~ReserveBeforeSpawn /\ initialRegistered /\ ~nTerminal /\
                                  ~nPaused /\ ~nSelSched /\ ~nextHeld /\ nextIdx <= NumMembers
                               THEN Min(cap - Min(cap, nActive), NumMembers - nextIdx + 1)
                               ELSE 0
        nextBatchSet   == IF launchCount > 0
                          THEN {order[i] : i \in nextIdx..(nextIdx + launchCount - 1)}
                          ELSE {}
        nActiveAfter   == IF ReserveBeforeSpawn THEN nActive + launchCount ELSE nActive
        sigNow         == (nextBatchSet = {}) /\ Settled(initialRegistered, nActiveAfter, nTerminal, nSelSched, nCompleted, nPaused)
        withSelQ       == IF postSel THEN Append(Tail(strandQ), [kind |-> "SelectWinner"]) ELSE Tail(strandQ)
    IN
    /\ finished' = nFinished
    /\ outcome' = nOutcome
    /\ finishOrder' = nFinishOrder
    /\ completedCount' = nCompleted
    /\ paused' = nPaused
    /\ quorumWaiting' = nQuorumWait
    /\ quorumSuccesses' = nQuorumSucc
    /\ held' = nextHeld
    /\ selectionScheduled' = nSelSched
    /\ hasQuorum' = nHasQuorum
    /\ terminal' = nTerminal
    /\ nextIdx' = nextIdx + launchCount
    /\ IF doCancelAll
       THEN /\ tokenCancelled' = CancelledAfterSweep(Members)
            /\ cancelDone' = TRUE
       ELSE /\ UNCHANGED <<tokenCancelled, cancelDone>>
    /\ IF ReserveBeforeSpawn
       THEN /\ active' = nActiveAfter
            /\ started' = [x \in Members |-> started[x] \/ (x \in nextBatchSet)]
            /\ tokenAllocated' = [x \in Members |-> tokenAllocated[x] \/ (x \in nextBatchSet)]
            /\ pendingReplayQ' = pendingReplayQ \cup (nextBatchSet \cap replayed)
            /\ pendingLiveSpawn' = pendingLiveSpawn \cup (nextBatchSet \ replayed)
            /\ UNCHANGED deferredSet
       ELSE /\ active' = nActive
            /\ deferredSet' = deferredSet \cup nextBatchSet
            /\ UNCHANGED <<started, tokenAllocated, pendingReplayQ, pendingLiveSpawn>>
    /\ completionSignalled' = (completionSignalled \/ sigNow)
    /\ strandQ' = withSelQ
    /\ UNCHANGED <<mode, cap, replayed, replayOutcome, answered, order,
                   initPhase, initialRegistered, spawned, winner,
                   parentCancelled, liveRunning, waiterReturned>>

HandleSelectWinner ==
    LET picked ==
            IF terminal THEN 0
            ELSE LET eligible ==
                     {k \in 1..Len(finishOrder) :
                         LET idx == finishOrder[k]
                             o   == outcome[idx]
                         IN ~IsPaused(idx, o) /\ (mode = "race" \/ (mode = "all_ff" /\ IsFailed(idx, o)))}
                 IN IF eligible = {} THEN 0
                    ELSE finishOrder[CHOOSE k \in eligible : \A j \in eligible : k <= j]
        newWinner   == IF ~terminal /\ picked /= 0 THEN picked ELSE winner
        newTerm     == terminal \/ (picked /= 0)
        newSelSched == FALSE
        cancelTargets == IF ~terminal /\ picked /= 0 THEN Members \ {picked} ELSE {}
        sigNow == Settled(initialRegistered, active, newTerm, newSelSched, completedCount, paused)
    IN
    /\ winner' = newWinner
    /\ terminal' = newTerm
    /\ selectionScheduled' = newSelSched
    /\ IF cancelTargets /= {}
       THEN /\ tokenCancelled' = CancelledAfterSweep(cancelTargets)
            /\ cancelDone' = TRUE
       ELSE UNCHANGED <<tokenCancelled, cancelDone>>
    /\ completionSignalled' = (completionSignalled \/ sigNow)
    /\ strandQ' = Tail(strandQ)
    /\ UNCHANGED <<mode, cap, replayed, replayOutcome, answered, order,
                   initPhase, initialRegistered, nextIdx, active, completedCount,
                   started, spawned, finished, outcome, finishOrder,
                   quorumSuccesses, quorumWaiting, hasQuorum,
                   paused, held, tokenAllocated, parentCancelled,
                   pendingReplayQ, pendingLiveSpawn, deferredSet, liveRunning,
                   waiterReturned>>

HandleStrandHead ==
    /\ strandQ /= <<>>
    /\ LET ev == Head(strandQ)
       IN IF ev.kind = "Complete"
          THEN HandleComplete(ev)
          ELSE HandleSelectWinner

(* --------------------------------------------------------------------------
   Optional external parent cancellation at any step before waiter returns.
   -------------------------------------------------------------------------- *)
ParentCancel ==
    /\ ~waiterReturned
    /\ ~parentCancelled
    /\ parentCancelled' = TRUE
    /\ tokenCancelled' = [m \in Members |-> tokenCancelled[m] \/ tokenAllocated[m]]
    /\ UNCHANGED <<mode, cap, replayed, replayOutcome, answered, order,
                   initPhase, initialRegistered, nextIdx, active, completedCount,
                   started, spawned, finished, outcome, finishOrder,
                   quorumSuccesses, quorumWaiting, hasQuorum,
                   terminal, paused, held, selectionScheduled, winner,
                   tokenAllocated, pendingReplayQ, pendingLiveSpawn, deferredSet,
                   liveRunning, strandQ, completionSignalled, cancelDone, waiterReturned>>

(* --------------------------------------------------------------------------
   Waiter receives the completion signal on completion_executor and returns,
   tearing down stack-local join references.
   -------------------------------------------------------------------------- *)
WaiterReceive ==
    /\ ~waiterReturned
    /\ completionSignalled
    /\ waiterReturned' = TRUE
    /\ UNCHANGED <<mode, cap, replayed, replayOutcome, answered, order,
                   initPhase, initialRegistered, nextIdx, active, completedCount,
                   started, spawned, finished, outcome, finishOrder,
                   quorumSuccesses, quorumWaiting, hasQuorum,
                   terminal, paused, held, selectionScheduled, winner,
                   tokenAllocated, tokenCancelled, parentCancelled,
                   pendingReplayQ, pendingLiveSpawn, deferredSet, liveRunning,
                   strandQ, completionSignalled, cancelDone>>

Terminated == waiterReturned /\ UNCHANGED vars

ProgressNext ==
    \/ InitLaunchFixed
    \/ InitStepBuggy
    \/ InitMarkRegisteredBuggy
    \/ \E m \in Members : SpawnDeferredBuggy(m)
    \/ \E m \in Members : QueueReplay(m)
    \/ \E m \in Members : SpawnLive(m)
    \/ \E m \in Members, o \in {"Completed", "Failed", "Interrupted", "Cancelled"} : CompleteLive(m, o)
    \/ HandleStrandHead
    \/ WaiterReceive

Next ==
    \/ ProgressNext
    \/ ParentCancel
    \/ Terminated

Spec == Init /\ [][Next]_vars /\ WF_vars(ProgressNext)

-----------------------------------------------------------------------------
(* Invariants *)

TypeOK ==
    /\ mode \in Modes
    /\ cap \in 1..NumMembers
    /\ active \in 0..NumMembers
    /\ completedCount \in 0..NumMembers
    /\ initPhase \in {"init", "deferred", "done"}
    /\ winner \in 0..NumMembers

\* No stack use-after-free: once Join returns and tears down locals, zero
\* members remain active, unspawned, deferred, or running on the pool.
I1_NoUseAfterFree ==
    waiterReturned =>
        /\ active = 0
        /\ pendingReplayQ = {}
        /\ pendingLiveSpawn = {}
        /\ deferredSet = {}
        /\ liveRunning = {}

\* Live concurrent executions stay bounded by Cap (replayed settlements do
\* not execute live work on pool threads).
I2_CapRespected ==
    Cardinality(liveRunning) <= cap

\* Once terminal cancellation sweeps non-winners, every started non-winner
\* member (including pre-registered slots not yet spawned) is cancelled.
I3_NoUncancelledLoserAfterTerminal ==
    (terminal /\ cancelDone) =>
        \A m \in Members :
            (started[m] /\ ~finished[m] /\ (winner = 0 \/ m /= winner)) => tokenCancelled[m]

\* Resumed answered-member guarantees: when replayed members carry a deciding
\* outcome in the absence of external parent cancellation, (1) the answered
\* member settles before a terminal decision ends/cancels the join, and (2)
\* a deciding replayed member wins race or fail-fast all ahead of answered.
I4_ReplayPrecedesAnsweredDecision ==
    (answered /= 0 /\ ReplayedDecides /\ ~parentCancelled) =>
        /\ (terminal => finished[answered])
        /\ (hasQuorum => finished[answered])
        /\ ((winner /= 0 /\ (mode = "race" \/ (mode = "all_ff" /\ \E r \in replayed : replayOutcome[r] = "Failed")))
                => winner \in replayed)

\* Every member finishes at most once (no duplicate launch/settlement).
I5_NoDoubleLaunch ==
    /\ \A i, j \in 1..Len(finishOrder) : i /= j => finishOrder[i] /= finishOrder[j]
    /\ Len(finishOrder) = completedCount

Termination == <>(waiterReturned)
=============================================================================
