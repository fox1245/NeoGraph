------------------------------- MODULE GroupCommitCore -------------------------------
(***************************************************************************************)
(* Core checkpoint store commit queue: pending writes and step commits of several      *)
(* threads share one transaction.                                                      *)
(*                                                                                     *)
(* Covered family: thread t1 (attempt 1 under fence 1 writes tasks a and b, a second    *)
(* write of task a, and its step commit counting a and b; attempt 2 under fence 2       *)
(* writes task a again) and thread t2 (one write and its step commit). One store       *)
(* process, one queue, one batch in flight; crash, failed COMMIT, batch-scoped error and *)
(* a write-guard refusal each at most Max* times. Constant Active picks the scenario.   *)
(*                                                                                     *)
(* Code facts modelled: the per-write fence check refuses when                         *)
(* the stored fence is above the writer's and otherwise UPSERTS the writer's fence if it *)
(* is higher (sqlite_checkpoint.cpp:461-497), then the write guard runs (it "throws to   *)
(* roll the transaction back", sqlite_checkpoint.h:81-86), then seq = MAX(seq)+1 is read *)
(* inside the transaction (:1323-1334) and the row inserted; commit_step checks the      *)
(* fence the same way and saves the checkpoint (:1446-1491); a branch's worker awaits    *)
(* its write before returning its result (graph_executor.cpp:1991-1994, 2304-2307).      *)
(* The guard's refusal is modelled member-scoped (a SAVEPOINT per member undoes the      *)
(* fence upsert before it); single-process multi-thread queue assumptions apply.       *)
(*                                                                                     *)
(* Left out: clearing the parent checkpoint's writes at commit_step, managed budget      *)
(* leases, the checkpoint payloads, resume's reading of the rows, a second process with  *)
(* its own connection (attempt 2 here shares the queue, as an in-process reconnect).     *)
(*                                                                                     *)
(* NAMED ASSUMPTIONS (threads, locks, executors are outside the model):                 *)
(*  A1 one drain per store; the queue lock makes append-and-lead and the drain's         *)
(*     empty-check-and-clear atomic;                                                    *)
(*  A2 the drain holds no store mutex while it posts, never runs a caller's continuation *)
(*     and never waits for a caller: a Deliver is one post;                             *)
(*  A3 a branch's continuation (its result's use) runs only after its completion is      *)
(*     posted; a step commit is issued only after the results it counts were used;      *)
(*  A4 weak fairness of the drain's actions.                                            *)
(***************************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets, TLC

CONSTANTS Active, MaxCrash, MaxFail, MaxBatchError, MaxGuard, MaxBatch, Mutant

Mutants == {"none", "FenceOncePerBatch", "RefusalBeforeCommit", "StepCommitWithWrites",
            "DeliverAtRelease", "NoRollbackTo", "NonPrefixBatch", "SeqFromPreBatch",
            "FenceUpsertBumps", "DrainWaitsForSecond", "RetryCommitReportOk",
            "DurableAtRelease", "BatchErrorKeepsReleased"}
ASSUME Mutant \in Mutants

Threads == {"t1", "t2"}
MRow(kind, t, task, fence, counts) == [kind |-> kind, t |-> t, task |-> task, fence |-> fence, counts |-> counts]
Table ==
     ("wa1"  :> MRow("w",  "t1", "a", 1, {}))
  @@ ("wb1"  :> MRow("w",  "t1", "b", 1, {}))
  @@ ("wa1r" :> MRow("w",  "t1", "a", 1, {}))          \* a second write of task a, same attempt
  @@ ("sc1"  :> MRow("sc", "t1", "-", 1, {"wa1", "wb1"}))
  @@ ("wa2"  :> MRow("w",  "t1", "a", 2, {}))          \* attempt 2 re-executes task a
  @@ ("wc2"  :> MRow("w",  "t2", "c", 1, {}))
  @@ ("sc2"  :> MRow("sc", "t2", "-", 1, {"wc2"}))
AllM == DOMAIN Table
ASSUME Active \subseteq AllM
D(m) == Table[m]
GuardMay == {"wa2", "wb1"}   \* members the write guard may refuse (after their fence upsert)
SameTask(m1, m2) == m1 # m2 /\ D(m1).kind = "w" /\ D(m2).kind = "w" /\ D(m1).t = D(m2).t /\ D(m1).task = D(m2).task

Typed  == {"Ok", "Fenced", "Guarded"}
Refusals == {"Fenced", "Guarded"}
Errors == {"CommitFailed", "BatchError"}

S0 == [fence |-> [t \in Threads |-> 0], rows |-> {}, ckpt |-> {}, wrote |-> {}]
NoState == S0

RECURSIVE MaxOf(_)
MaxOf(S) == IF S = {} THEN 0 ELSE LET x == CHOOSE y \in S : TRUE IN
                                  LET r == MaxOf(S \ {x}) IN IF x > r THEN x ELSE r
NextSeq(s, t) == IF \E r \in s.rows : r.t = t THEN MaxOf({r.seq : r \in {q \in s.rows : q.t = t}}) + 1 ELSE 0
FenceIsMaxAdmitted(s) == \A t \in Threads : s.fence[t] = MaxOf({D(m).fence : m \in {x \in s.wrote : D(x).t = t}})

VARIABLES dur, vol, sp, bPre, bPost, queue, bMem, bI, stageOut, bRes, bOut, bKind, bD, bPhase,
          inFlight, drainPc, status, delivered, committed, used, enqBefore,
          badFence, sameFenceRefused, fifoBroken, crashes, fails, batchErrs, guards,
          wGuardAfterRaise, wTwoSameTaskOneBatch, wCrashAfterCommit

vars == <<dur, vol, sp, bPre, bPost, queue, bMem, bI, stageOut, bRes, bOut, bKind, bD, bPhase,
          inFlight, drainPc, status, delivered, committed, used, enqBefore,
          badFence, sameFenceRefused, fifoBroken, crashes, fails, batchErrs, guards,
          wGuardAfterRaise, wTwoSameTaskOneBatch, wCrashAfterCommit>>

Members == {bMem[i] : i \in 1..Len(bMem)}

RECURSIVE Pick(_, _, _)
Pick(q, I, i) == IF i > Len(q) THEN <<>> ELSE (IF i \in I THEN <<q[i]>> ELSE <<>>) \o Pick(q, I, i + 1)
Min(a, b) == IF a < b THEN a ELSE b
Choices == IF Mutant = "NonPrefixBatch"
           THEN {I \in SUBSET (1..Len(queue)) : I # {} /\ Cardinality(I) <= MaxBatch}
           ELSE {1..Min(Len(queue), MaxBatch)}

Pre(m) == CASE D(m).kind = "sc" ->
                 IF Mutant = "StepCommitWithWrites"
                 THEN \A w \in D(m).counts : status[w] # "new"
                 ELSE D(m).counts \subseteq used
          [] m = "wa1r" -> status["wa1"] # "new"
          [] OTHER -> TRUE

Init ==
  /\ dur = S0 /\ vol = NoState /\ sp = NoState /\ bPre = NoState /\ bPost = NoState
  /\ queue = <<>> /\ bMem = <<>> /\ bI = 0 /\ stageOut = "-"
  /\ bRes = [x \in AllM |-> "-"] /\ bOut = [x \in AllM |-> "-"] /\ bKind = "none" /\ bD = 0
  /\ bPhase = "idle" /\ inFlight = FALSE /\ drainPc = "run"
  /\ status = [x \in AllM |-> "new"] /\ delivered = [x \in AllM |-> "-"]
  /\ committed = {} /\ used = {} /\ enqBefore = {}
  /\ badFence = FALSE /\ sameFenceRefused = FALSE /\ fifoBroken = FALSE
  /\ crashes = 0 /\ fails = 0 /\ batchErrs = 0 /\ guards = 0
  /\ wGuardAfterRaise = FALSE /\ wTwoSameTaskOneBatch = FALSE /\ wCrashAfterCommit = FALSE

IdleBatch ==
  /\ vol' = NoState /\ sp' = NoState /\ bPre' = NoState /\ bPost' = NoState
  /\ bMem' = <<>> /\ bI' = 0 /\ stageOut' = "-" /\ bRes' = [x \in AllM |-> "-"]
  /\ bOut' = [x \in AllM |-> "-"] /\ bKind' = "none" /\ bD' = 0 /\ bPhase' = "idle"

Enqueue(m) ==
  /\ m \in Active /\ status[m] = "new" /\ Pre(m)
  /\ queue' = Append(queue, m)
  /\ status' = [status EXCEPT ![m] = "queued"]
  /\ inFlight' = TRUE
  /\ enqBefore' = enqBefore \cup {<<x, m>> : x \in {y \in AllM : SameTask(y, m) /\ status[y] # "new"}}
  /\ used' = IF Mutant = "StepCommitWithWrites" /\ D(m).kind = "sc" THEN used \cup D(m).counts ELSE used
  /\ UNCHANGED <<dur, vol, sp, bPre, bPost, bMem, bI, stageOut, bRes, bOut, bKind, bD, bPhase, drainPc,
                 delivered, committed, badFence, sameFenceRefused, fifoBroken, crashes, fails, batchErrs,
                 guards, wGuardAfterRaise, wTwoSameTaskOneBatch, wCrashAfterCommit>>

StartBatch ==
  /\ inFlight /\ bPhase = "idle" /\ drainPc = "run" /\ queue # <<>>
  /\ Mutant = "DrainWaitsForSecond" => Len(queue) >= 2
  /\ \E I \in Choices :
       /\ bMem' = Pick(queue, I, 1)
       /\ queue' = Pick(queue, (1..Len(queue)) \ I, 1)
       /\ fifoBroken' = (fifoBroken \/ \E i \in I, j \in (1..Len(queue)) \ I :
                                         j < i /\ D(queue[i]).t = D(queue[j]).t)
       /\ status' = [x \in AllM |-> IF \E i \in I : queue[i] = x THEN "batch" ELSE status[x]]
       /\ wTwoSameTaskOneBatch' = (wTwoSameTaskOneBatch \/ \E i, j \in I : SameTask(queue[i], queue[j]))
  /\ bPhase' = "apply" /\ bI' = 1 /\ bPre' = dur /\ vol' = dur /\ sp' = dur /\ bPost' = NoState
  /\ UNCHANGED <<dur, stageOut, bRes, bOut, bKind, bD, inFlight, drainPc, delivered, committed, used,
                 enqBefore, badFence, sameFenceRefused, crashes, fails, batchErrs, guards,
                 wGuardAfterRaise, wCrashAfterCommit>>

(* SAVEPOINT m_k; check_and_upsert_fence_in_tx; the write guard; the row (or checkpoint). *)
MemberStart ==
  /\ bPhase = "apply" /\ bI <= Len(bMem) /\ stageOut = "-"
  /\ LET m == bMem[bI]
         d == D(m)
         stored == IF Mutant = "FenceOncePerBatch" THEN bPre.fence[d.t] ELSE vol.fence[d.t]
         raised == IF Mutant = "FenceUpsertBumps" THEN [vol EXCEPT !.fence[d.t] = d.fence + 1]
                   ELSE IF d.fence > vol.fence[d.t] THEN [vol EXCEPT !.fence[d.t] = d.fence]
                   ELSE vol
         base == IF Mutant = "SeqFromPreBatch" THEN bPre ELSE raised
         written == IF d.kind = "w"
                    THEN [raised EXCEPT !.rows = @ \cup {[m |-> m, t |-> d.t, task |-> d.task,
                                                          seq |-> NextSeq(base, d.t)]},
                                        !.wrote = @ \cup {m}]
                    ELSE [raised EXCEPT !.ckpt = @ \cup {m}, !.wrote = @ \cup {m}]
     IN /\ sp' = vol
        /\ IF stored > d.fence
           THEN /\ stageOut' = "Fenced" /\ vol' = vol /\ guards' = guards
                /\ wGuardAfterRaise' = wGuardAfterRaise
           ELSE \E g \in BOOLEAN :
                  /\ g => (m \in GuardMay /\ guards < MaxGuard)
                  /\ guards' = IF g THEN guards + 1 ELSE guards
                  /\ stageOut' = IF g THEN "Guarded" ELSE "Ok"
                  /\ vol' = IF g THEN raised ELSE written
                  /\ wGuardAfterRaise' = (wGuardAfterRaise \/ (g /\ raised # vol))
  /\ UNCHANGED <<dur, bPre, bPost, queue, bMem, bI, bRes, bOut, bKind, bD, bPhase, inFlight, drainPc,
                 status, delivered, committed, used, enqBefore, badFence, sameFenceRefused, fifoBroken,
                 crashes, fails, batchErrs, wTwoSameTaskOneBatch, wCrashAfterCommit>>

(* RELEASE m_k, or ROLLBACK TO m_k; RELEASE m_k. *)
MemberEnd ==
  /\ bPhase = "apply" /\ stageOut # "-"
  /\ LET m == bMem[bI]
         d == D(m)
         ok == stageOut = "Ok"
         nv == IF ok \/ Mutant = "NoRollbackTo" THEN vol ELSE sp
         early == Mutant = "DeliverAtRelease" \/ (Mutant = "RefusalBeforeCommit" /\ ~ok)
     IN /\ vol' = nv
        /\ bRes' = [bRes EXCEPT ![m] = stageOut]
        /\ badFence' = (badFence \/ (ok /\ d.fence < sp.fence[d.t]))
        /\ sameFenceRefused' = (sameFenceRefused \/
              (stageOut = "Fenced" /\ ~ \E x \in sp.wrote : D(x).t = d.t /\ D(x).fence > d.fence))
        /\ dur' = IF Mutant = "DurableAtRelease" THEN nv ELSE dur
        /\ delivered' = IF early THEN [delivered EXCEPT ![m] = stageOut] ELSE delivered
        /\ status' = IF early THEN [status EXCEPT ![m] = "done"] ELSE status
        /\ used' = IF early /\ ok /\ d.kind = "w" THEN used \cup {m} ELSE used
  /\ bI' = bI + 1 /\ stageOut' = "-"
  /\ UNCHANGED <<sp, bPre, bPost, queue, bMem, bOut, bKind, bD, bPhase, inFlight, drainPc, committed,
                 enqBefore, fifoBroken, crashes, fails, batchErrs, guards, wGuardAfterRaise,
                 wTwoSameTaskOneBatch, wCrashAfterCommit>>

AllApplied == bPhase = "apply" /\ bI > Len(bMem) /\ stageOut = "-"

CommitOK ==
  /\ AllApplied
  /\ dur' = vol /\ bPost' = vol /\ committed' = committed \cup Members
  /\ bOut' = bRes /\ bKind' = "ok" /\ bPhase' = "deliver" /\ bD' = 1
  /\ UNCHANGED <<vol, sp, bPre, queue, bMem, bI, stageOut, bRes, inFlight, drainPc, status, delivered,
                 used, enqBefore, badFence, sameFenceRefused, fifoBroken, crashes, fails, batchErrs,
                 guards, wGuardAfterRaise, wTwoSameTaskOneBatch, wCrashAfterCommit>>

(* A COMMIT error: outcome unknown, the log has the whole batch or none of it. *)
CommitFail ==
  /\ AllApplied /\ fails < MaxFail
  /\ fails' = fails + 1
  /\ \E reached \in BOOLEAN :
       LET liar == Mutant = "RetryCommitReportOk" /\ ~reached IN
       /\ dur' = IF reached THEN vol ELSE dur
       /\ bPost' = IF reached THEN vol ELSE bPre
       /\ committed' = IF liar THEN committed \cup Members ELSE committed
       /\ bOut' = IF liar THEN bRes ELSE [x \in AllM |-> IF x \in Members THEN "CommitFailed" ELSE "-"]
       /\ bKind' = IF liar THEN "ok" ELSE "commitfail"
  /\ bPhase' = "deliver" /\ bD' = 1
  /\ UNCHANGED <<vol, sp, bPre, queue, bMem, bI, stageOut, bRes, inFlight, drainPc, status, delivered,
                 used, enqBefore, badFence, sameFenceRefused, fifoBroken, crashes, batchErrs, guards,
                 wGuardAfterRaise, wTwoSameTaskOneBatch, wCrashAfterCommit>>

(* A batch-scoped error after an earlier member was released. *)
BatchError ==
  /\ bPhase = "apply" /\ bI > 1 /\ bI <= Len(bMem) /\ stageOut = "-" /\ batchErrs < MaxBatchError
  /\ batchErrs' = batchErrs + 1
  /\ IF Mutant = "BatchErrorKeepsReleased"
     THEN /\ dur' = vol /\ bPost' = vol /\ committed' = committed \cup {bMem[i] : i \in 1..(bI - 1)}
          /\ bOut' = [x \in AllM |-> IF x \notin Members THEN "-"
                                    ELSE IF \E i \in 1..(bI - 1) : bMem[i] = x THEN bRes[x] ELSE "BatchError"]
     ELSE /\ bOut' = [x \in AllM |-> IF x \in Members THEN "BatchError" ELSE "-"]
          /\ bPost' = bPre /\ UNCHANGED <<dur, committed>>
  /\ bKind' = "batcherror" /\ bPhase' = "deliver" /\ bD' = 1
  /\ UNCHANGED <<vol, sp, bPre, queue, bMem, bI, stageOut, bRes, inFlight, drainPc, status, delivered,
                 used, enqBefore, badFence, sameFenceRefused, fifoBroken, crashes, fails, guards,
                 wGuardAfterRaise, wTwoSameTaskOneBatch, wCrashAfterCommit>>

(* A completion is posted; an Ok branch write's worker then returns its result (used). *)
Deliver ==
  /\ bPhase = "deliver" /\ bD <= Len(bMem)
  /\ LET m == bMem[bD] IN
       /\ delivered' = [delivered EXCEPT ![m] = bOut[m]]
       /\ status' = [status EXCEPT ![m] = IF bOut[m] \in Errors THEN "failed" ELSE "done"]
       /\ used' = IF bOut[m] = "Ok" /\ D(m).kind = "w" THEN used \cup {m} ELSE used
  /\ bD' = bD + 1
  /\ UNCHANGED <<dur, vol, sp, bPre, bPost, queue, bMem, bI, stageOut, bRes, bOut, bKind, bPhase,
                 inFlight, drainPc, committed, enqBefore, badFence, sameFenceRefused, fifoBroken,
                 crashes, fails, batchErrs, guards, wGuardAfterRaise, wTwoSameTaskOneBatch, wCrashAfterCommit>>

EndBatch ==
  /\ bPhase = "deliver" /\ bD > Len(bMem)
  /\ IdleBatch
  /\ UNCHANGED <<dur, queue, inFlight, drainPc, status, delivered, committed, used, enqBefore, badFence,
                 sameFenceRefused, fifoBroken, crashes, fails, batchErrs, guards, wGuardAfterRaise,
                 wTwoSameTaskOneBatch, wCrashAfterCommit>>

DrainIdle ==
  /\ inFlight /\ bPhase = "idle" /\ drainPc = "run" /\ queue = <<>>
  /\ inFlight' = FALSE
  /\ UNCHANGED <<dur, vol, sp, bPre, bPost, queue, bMem, bI, stageOut, bRes, bOut, bKind, bD, bPhase,
                 drainPc, status, delivered, committed, used, enqBefore, badFence, sameFenceRefused,
                 fifoBroken, crashes, fails, batchErrs, guards, wGuardAfterRaise, wTwoSameTaskOneBatch,
                 wCrashAfterCommit>>

Crash ==
  /\ crashes < MaxCrash
  /\ crashes' = crashes + 1
  /\ queue' = <<>> /\ inFlight' = FALSE /\ drainPc' = "run"
  /\ status' = [x \in AllM |-> IF status[x] \in {"queued", "batch"} THEN "lost" ELSE status[x]]
  /\ wCrashAfterCommit' = (wCrashAfterCommit \/ (bPhase = "deliver" /\ bKind = "ok"))
  /\ IdleBatch
  /\ UNCHANGED <<dur, delivered, committed, used, enqBefore, badFence, sameFenceRefused, fifoBroken,
                 fails, batchErrs, guards, wGuardAfterRaise, wTwoSameTaskOneBatch>>

Next ==
  \/ \E m \in AllM : Enqueue(m)
  \/ StartBatch \/ MemberStart \/ MemberEnd \/ CommitOK \/ CommitFail \/ BatchError \/ Deliver
  \/ EndBatch \/ DrainIdle \/ Crash

Spec == Init /\ [][Next]_vars
        /\ WF_vars(StartBatch) /\ WF_vars(MemberStart) /\ WF_vars(MemberEnd) /\ WF_vars(CommitOK)
        /\ WF_vars(Deliver) /\ WF_vars(EndBatch) /\ WF_vars(DrainIdle)

(************************************** properties *************************************)
Cur == IF bPhase = "apply" THEN vol ELSE dur
(* D1. A branch's result is used only after its write is durable. *)
D1_ResultUsedOnlyWhenDurable == used \subseteq dur.wrote
(* D2. A refused member writes nothing and raises no fence (checked at member boundaries). *)
D2_RefusedWritesNothing ==
  (bPhase \in {"apply", "deliver"} /\ stageOut = "-") =>
    /\ \A m \in Members : bRes[m] \in Refusals => m \notin Cur.wrote \ bPre.wrote
    /\ FenceIsMaxAdmitted(Cur)
(* D3. Two writes of one task id get seqs in the order of their enqueue. *)
D3_TaskWritesInEnqueueOrder ==
  \A r1, r2 \in dur.rows : (r1.m # r2.m /\ r1.t = r2.t /\ r1.task = r2.task /\ <<r1.m, r2.m>> \in enqBefore)
                           => r1.seq < r2.seq
(* D4. A durable step commit implies every branch write it counts is durable. *)
D4_StepCommitImpliesBranchWrites == \A sc \in dur.ckpt : D(sc).counts \subseteq dur.wrote
(* D5. No verdict before a durable COMMIT: typed answers only from a successful COMMIT,  *)
(*     Ok iff this application's rows are durable at the answer, none after a failure.  *)
D5a_NoVerdictBeforeDurableCommit == \A m \in AllM : delivered[m] \in Typed => m \in committed
D5b_OkIffDurableAtAnswer ==
  bPhase = "deliver" =>
    \A i \in 1..Len(bMem) : bOut[bMem[i]] \in Typed => (bOut[bMem[i]] = "Ok" <=> bMem[i] \in dur.wrote \ bPre.wrote)
D5c_FailedBatchNoTypedVerdict ==
  (bPhase = "deliver" /\ bKind \in {"commitfail", "batcherror"}) => \A m \in Members : bOut[m] \in Errors
(* D6, as obligations, and temporal. *)
D6a_DrainOwed == Len(queue) > 0 => inFlight
D6b_DrainEnabled == (inFlight /\ bPhase = "idle" /\ drainPc = "run" /\ Len(queue) > 0) => ENABLED StartBatch
D6_DrainLiveness == \A m \in Active : (status[m] \in {"queued", "batch"}) ~> (status[m] \notin {"queued", "batch"})
(* D7 (added). No member is admitted under a fence lower than the stored one at its turn. *)
D7_NoAdmitBelowStoredFence == ~badFence
(* D8. Writes under one unchanged fence are all admitted: a member is refused by         *)
(*     the fence only if a write under a higher fence of its thread was admitted before. *)
D8_SameFenceAdmitted == ~sameFenceRefused
(* D9. The durable fence moves only to an admitted member's higher fence. *)
D9_DurableFenceIsMaxAdmitted == FenceIsMaxAdmitted(dur)
(* D10. A crash at any point leaves the durable state pre-batch or post-batch. *)
D10_CrashLeavesPreOrPost ==
  /\ bPhase = "apply" => dur = bPre
  /\ bPhase = "deliver" => dur \in {bPre, bPost}
(* D11. A batch-scoped error after released members undoes them all. *)
D11_BatchErrorUndoesAll ==
  (bPhase = "deliver" /\ bKind = "batcherror") => (dur = bPre /\ \A m \in Members : bOut[m] = "BatchError")
(* D12. The drain keeps FIFO per thread (no member goes ahead of an earlier one of its thread). *)
D12_FifoPerThread == ~fifoBroken

(******************* witnesses: each must be VIOLATED (the interleaving is reachable) ***********)
X1_NoStaleWriteFencedInBatch ==
  ~ \E i, j \in 1..Len(bMem) : i < j /\ bRes[bMem[i]] = "Ok" /\ bRes[bMem[j]] = "Fenced"
                               /\ D(bMem[i]).fence > D(bMem[j]).fence
X2_NoGuardRefusalAfterRaise == ~wGuardAfterRaise
X3_NoTwoWritesOfOneTaskInOneBatch == ~wTwoSameTaskOneBatch
X4_NoStepCommitsOfTwoThreadsInOneBatch ==
  ~ \E i, j \in 1..Len(bMem) : D(bMem[i]).kind = "sc" /\ D(bMem[j]).kind = "sc" /\ D(bMem[i]).t # D(bMem[j]).t
X5_NoDurableStepCommit == dur.ckpt = {}
X6_NoCommitReachedLog == ~ (bKind = "commitfail" /\ bPhase = "deliver" /\ dur # bPre)
X7_NoCrashAfterCommit == ~wCrashAfterCommit
X9_NoOlderAttemptRowFirst ==
  ~ \E r1, r2 \in dur.rows : r1.t = r2.t /\ r1.task = r2.task /\ D(r1.m).fence < D(r2.m).fence /\ r1.seq < r2.seq
X8_NoThreeSameFenceWritesAdmittedInOneBatch ==
  ~ \E i, j, k \in 1..Len(bMem) : i < j /\ j < k /\ bRes[bMem[i]] = "Ok" /\ bRes[bMem[j]] = "Ok" /\ bRes[bMem[k]] = "Ok"
                                 /\ D(bMem[i]).t = D(bMem[j]).t /\ D(bMem[j]).t = D(bMem[k]).t
                                 /\ D(bMem[i]).fence = D(bMem[j]).fence /\ D(bMem[j]).fence = D(bMem[k]).fence
=======================================================================================
